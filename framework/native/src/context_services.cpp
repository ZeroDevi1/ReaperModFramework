#include "rmf/context_services.h"

#include "rmf/diagnostics.h"
#include "rmf/music_theory.h"
#include "rmf/state_store.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <dwmapi.h>
#include <mutex>
#include <unordered_map>

namespace rmf {
namespace {

constexpr int kMainCmdUnselectAllItems = 40289;     // Item: Unselect all items
constexpr int kMainCmdOpenInMidiEditor = 40153;     // Item: Open in built-in MIDI editor
constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdModePianoRoll = 40042;
constexpr int kMidiCmdModeNamedNotes = 40043;
constexpr int kMidiCmdModeEventList = 40056;
constexpr int kMidiCmdModeNotation = 40954;
constexpr int kMidiCmdColorByVelocity = 40738;      // View: Color notes by velocity
constexpr int kMidiCmdColorByTrack = 40768;         // View: Color notes by track
constexpr int kMidiCmdActiveFollowsItemSel = 40826; // Active MIDI item follows media item selection
constexpr int kMidiCmdTrackListLinkEdit = 40891;    // Selection is linked to editability
constexpr int kMidiCmdTrackListLinkVis = 40892;     // Selection is linked to visibility
constexpr int kMidiCmdAvoidOtherTrackEdit = 40901;  // Avoid setting MIDI items on other tracks editable
constexpr int kMidiCmdActiveOnlyNoteNames = 40956;  // Show velocity and names only on the active media item
constexpr int kMidiCmdSecondaryEditableDef = 42430; // Make secondary items editable by default
constexpr int kMidiCmdNoCCNonEditable = 42468;      // Do not show CC events in non-editable contexts
constexpr int kMidiCmdNoCCSecondary = 42475;        // Do not show CC events in secondary contexts
constexpr UINT_PTR kDarkLvHeaderSubclassId = 0x524D4844u;

std::mutex g_projMutex;
ProjectSnapshot g_proj;
std::vector<ProjectMarkerItem> g_projMarkers;

std::mutex g_harmMutex;
HarmonySnapshot g_harm;
std::vector<TimedChord> g_chordTimeline;

std::mutex g_artMutex;
std::unordered_map<std::string, std::vector<TimedArticulation>> g_trackArticulations;
std::atomic<uint64_t> g_artVersion{0};

std::mutex g_midiDevMutex;
MidiDeviceSnapshot g_midiDev;

std::mutex g_midiMutex;
MidiEditorSnapshot g_midi;
std::vector<MediaItem_Take*> g_visibleTakes;
std::vector<MediaItem_Take*> g_editableTakes;
std::atomic<bool> g_activeItemOnlyFocus{true};
std::atomic<bool> g_inMidiSync{false};
std::atomic<bool> g_autoSwitchedToTrackColor{false};
std::atomic<bool> g_userPinnedColorMode{false};

std::mutex g_cmdMutex;
std::vector<RegisteredCommand> g_commands;
std::unordered_map<std::string, int> g_cmdById;

uint64_t g_timerToken = 0;
std::atomic<bool> g_servicesActive{false};
ULONGLONG g_lastSlowPollMs = 0;

struct ChildSearchCtx {
    HWND midiView = nullptr;
    HWND pianoView = nullptr;
    HWND scoreView = nullptr;
};

BOOL CALLBACK EnumMidiChildrenProc(HWND child, LPARAM lp) {
    auto* ctx = reinterpret_cast<ChildSearchCtx*>(lp);
    const std::wstring txt = ReaperBridge::GetWindowTextWStr(child);
    if (!ctx->midiView && _wcsicmp(txt.c_str(), L"midiview") == 0) {
        ctx->midiView = child;
    } else if (!ctx->pianoView && _wcsicmp(txt.c_str(), L"midipianoview") == 0) {
        ctx->pianoView = child;
    } else if (!ctx->scoreView) {
        if (_wcsicmp(txt.c_str(), L"midiscoreview") == 0) {
            ctx->scoreView = child;
        } else {
            const std::wstring cls = ReaperBridge::GetWindowClassWStr(child);
            if (_wcsicmp(cls.c_str(), L"MIDIScoreWindow") == 0) {
                ctx->scoreView = child;
            }
        }
    }
    return (ctx->midiView && ctx->pianoView && ctx->scoreView) ? FALSE : TRUE;
}

MidiViewMode QueryMidiViewMode(HWND ed, HWND scoreViewHwnd) noexcept {
    if (!ed || !IsWindow(ed)) return MidiViewMode::None;

    // REAPER 乐谱模式会隐藏 midiview 并显示独立子窗口 MIDIScoreWindow (midiscoreview)，
    // 其可见性是按编辑器实例精确区分乐谱模式的最可靠依据。
    if (scoreViewHwnd && IsWindow(scoreViewHwnd) && IsWindowVisible(scoreViewHwnd)) {
        return MidiViewMode::Notation;
    }

    int rawMode = -2;
    if (MIDIEditor_GetMode) {
        rawMode = MIDIEditor_GetMode(ed);
        if (rawMode == -1) return MidiViewMode::None;
        if (rawMode == 4) return MidiViewMode::Notation;
    }

    if (GetToggleCommandStateEx) {
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeNotation) == 1) {
            return MidiViewMode::Notation;
        }
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeEventList) == 1) {
            return MidiViewMode::EventList;
        }
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeNamedNotes) == 1) {
            return MidiViewMode::NamedNotes;
        }
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModePianoRoll) == 1) {
            return MidiViewMode::PianoRoll;
        }
    }

    if (rawMode == 1 || rawMode == 2) return MidiViewMode::EventList;
    return MidiViewMode::PianoRoll;
}

bool SetMidiToggle(HWND ed, int cmd, bool wantOn) noexcept {
    if (!ed || !IsWindow(ed) || !GetToggleCommandStateEx || !MIDIEditor_OnCommand) return false;
    const int cur = GetToggleCommandStateEx(kMidiSectionId, cmd);
    if (cur == -1) return false;
    if ((cur == 1) != wantOn) {
        return MIDIEditor_OnCommand(ed, cmd);
    }
    return true;
}

std::vector<MediaItem*> SaveSelectedItems(ReaProject* proj) {
    std::vector<MediaItem*> saved;
    if (!CountSelectedMediaItems || !GetSelectedMediaItem) return saved;
    const int n = CountSelectedMediaItems(proj);
    saved.reserve(static_cast<size_t>((std::max)(0, n)));
    for (int i = 0; i < n; ++i) {
        if (MediaItem* it = GetSelectedMediaItem(proj, i)) {
            saved.push_back(it);
        }
    }
    return saved;
}

void RestoreSelectedItems(ReaProject* proj, const std::vector<MediaItem*>& items) {
    if (Main_OnCommandEx) {
        Main_OnCommandEx(kMainCmdUnselectAllItems, 0, proj);
    }
    if (!SetMediaItemSelected) return;
    for (MediaItem* it : items) {
        if (it) SetMediaItemSelected(it, true);
    }
}

void RefreshMidiEditorSnapshot(bool fullTakeEnum);

int CountDistinctTracks(const std::vector<MediaItem_Take*>& takes) noexcept {
    if (!GetMediaItemTake_Track || takes.empty()) return 0;
    std::vector<MediaTrack*> tracks;
    tracks.reserve(takes.size());
    for (MediaItem_Take* tk : takes) {
        if (!tk) continue;
        if (MediaTrack* tr = GetMediaItemTake_Track(tk)) {
            if (std::find(tracks.begin(), tracks.end(), tr) == tracks.end()) {
                tracks.push_back(tr);
            }
        }
    }
    return static_cast<int>(tracks.size());
}

void SyncMultiTrackVisualClarity(HWND ed, int visibleTrackCount) {
    if (!ed || !IsWindow(ed) || !GetToggleCommandStateEx || !MIDIEditor_OnCommand) return;

    const bool multi = visibleTrackCount > 1;
    // 始终隔离次要/不可编辑轨道的 CC 与力度栏，避免多轨叠加糊成一团
    SetMidiToggle(ed, kMidiCmdNoCCNonEditable, true);
    SetMidiToggle(ed, kMidiCmdNoCCSecondary, true);

    if (multi && !StateStore::GetBool("sa_multitrack_note_names", false)) {
        SetMidiToggle(ed, kMidiCmdActiveOnlyNoteNames, true);
    }

    if (!g_userPinnedColorMode.load(std::memory_order_acquire) &&
        StateStore::GetBool("midi_auto_color_by_track_multitrack", true)) {
        const bool isTrackColor = (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdColorByTrack) == 1);
        if (multi && !isTrackColor) {
            if (MIDIEditor_OnCommand(ed, kMidiCmdColorByTrack)) {
                g_autoSwitchedToTrackColor.store(true, std::memory_order_release);
            }
        } else if (!multi && g_autoSwitchedToTrackColor.load(std::memory_order_acquire) && isTrackColor) {
            if (MIDIEditor_OnCommand(ed, kMidiCmdColorByVelocity)) {
                g_autoSwitchedToTrackColor.store(false, std::memory_order_release);
            }
        }
    }
}

void EnforceActiveItemOnlyOnEditor(HWND ed, MidiViewMode mode, bool lockExistingOthers) {
    if (!ed || !IsWindow(ed) || !GetToggleCommandStateEx || !MIDIEditor_OnCommand) return;
    if (g_inMidiSync.load(std::memory_order_acquire)) return;

    // 1. 避免自动将其他轨道设为可编辑
    SetMidiToggle(ed, kMidiCmdAvoidOtherTrackEdit, true);
    // 2. 默认不让次要对象可编辑
    SetMidiToggle(ed, kMidiCmdSecondaryEditableDef, false);
    // 3. 关闭选择与可编辑性联动（40891）
    SetMidiToggle(ed, kMidiCmdTrackListLinkEdit, false);
    // 4. 关闭选择与可见性联动（40892），防止切轨隐藏参考轨
    SetMidiToggle(ed, kMidiCmdTrackListLinkVis, false);
    // 5. 仅在活动轨道显示 CC/力度
    SetMidiToggle(ed, kMidiCmdNoCCNonEditable, true);
    SetMidiToggle(ed, kMidiCmdNoCCSecondary, true);

    if (lockExistingOthers && mode == MidiViewMode::PianoRoll) {
        MidiEditorContext::LockOtherTracksReadOnly(ed, true);
    }
}

void RefreshProjectSnapshot() {
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const int scc = GetProjectStateChangeCount ? GetProjectStateChangeCount(proj) : 0;
    const int ps = GetPlayStateEx ? GetPlayStateEx(proj) : 0;
    const bool playing = (ps & 1) != 0;
    const bool paused = (ps & 2) != 0;
    const bool recording = (ps & 4) != 0;
    const double playPos = GetPlayPositionEx ? GetPlayPositionEx(proj) : 0.0;
    const double editPos = GetCursorPositionEx ? GetCursorPositionEx(proj) : 0.0;
    const double refPos = playing ? playPos : editPos;

    int tsNum = 4;
    int tsDen = 4;
    double bpm = 120.0;
    if (TimeMap_GetTimeSigAtTime) {
        TimeMap_GetTimeSigAtTime(proj, refPos, &tsNum, &tsDen, &bpm);
        if (tsNum <= 0) tsNum = 4;
        if (tsDen <= 0) tsDen = 4;
        if (bpm <= 1.0) bpm = 120.0;
    } else if (Master_GetTempo) {
        bpm = Master_GetTempo();
        if (bpm <= 1.0) bpm = 120.0;
    }

    const int trkCnt = CountTracks ? CountTracks(proj) : 0;

    // 集中采集当前活动轨道上下文（优先主选中轨 -> 最后触碰轨 -> 第一轨 -> Master）
    const int selTrkCnt = CountSelectedTracks ? CountSelectedTracks(proj) : 0;
    MediaTrack* activeTrk = nullptr;
    if (selTrkCnt > 0 && GetSelectedTrack) {
        activeTrk = GetSelectedTrack(proj, 0);
    } else if (GetLastTouchedTrack) {
        activeTrk = GetLastTouchedTrack();
    }
    if (!activeTrk && trkCnt > 0 && GetTrack) {
        activeTrk = GetTrack(proj, 0);
    }
    if (!activeTrk && GetMasterTrack) {
        activeTrk = GetMasterTrack(proj);
    }

    std::string activeGuid;
    std::string activeName;
    int activeColor = 0;
    int activeFxCnt = 0;
    if (activeTrk) {
        activeGuid = ProjectContext::TrackGuid(activeTrk);
        if (GetTrackName) {
            char nb[128]{};
            GetTrackName(activeTrk, nb, sizeof(nb));
            activeName = nb;
        }
        if (GetTrackColor) activeColor = GetTrackColor(activeTrk);
        if (TrackFX_GetCount) activeFxCnt = TrackFX_GetCount(activeTrk);
    }

    bool stateChanged = false;
    bool projectSwitched = false;
    bool transportChanged = false;
    bool activeTrackChanged = false;
    bool activeFxChanged = false;
    std::string projName;
    uint64_t newVersion = 0;
    uint64_t newSelVersion = 0;

    {
        std::lock_guard<std::mutex> lock(g_projMutex);
        if (proj != g_proj.project) {
            projectSwitched = true;
        }
        if (proj != g_proj.project || scc != g_proj.stateChangeCount || trkCnt != g_proj.trackCount) {
            stateChanged = true;
            if (GetProjectName) {
                char buf[512] = {};
                GetProjectName(proj, buf, static_cast<int>(sizeof(buf)));
                projName = buf;
            }
            g_proj.projectName = projName;
            ++g_proj.version;
        }
        if (ps != g_proj.playState) {
            transportChanged = true;
        }
        if (activeTrk != g_proj.activeTrack || activeGuid != g_proj.activeTrackGuid ||
            selTrkCnt != g_proj.selectedTrackCount || activeName != g_proj.activeTrackName ||
            activeColor != g_proj.activeTrackColorNative) {
            activeTrackChanged = true;
            ++g_proj.selectionVersion;
        }
        if (activeTrk == g_proj.activeTrack && activeFxCnt != g_proj.activeTrackFxCount) {
            activeFxChanged = true;
        }
        g_proj.project = proj;
        g_proj.stateChangeCount = scc;
        g_proj.playState = ps;
        g_proj.isPlaying = playing;
        g_proj.isPaused = paused;
        g_proj.isRecording = recording;
        g_proj.playPosSec = playPos;
        g_proj.editCursorSec = editPos;
        g_proj.bpm = bpm;
        g_proj.timeSigNum = tsNum;
        g_proj.timeSigDen = tsDen;
        g_proj.trackCount = trkCnt;
        g_proj.activeTrack = activeTrk;
        g_proj.activeTrackGuid = activeGuid;
        g_proj.activeTrackName = activeName;
        g_proj.activeTrackColorNative = activeColor;
        g_proj.activeTrackFxCount = activeFxCnt;
        g_proj.selectedTrackCount = selTrkCnt;
        newVersion = g_proj.version;
        newSelVersion = g_proj.selectionVersion;
    }

    if (stateChanged) {
        std::vector<ProjectMarkerItem> markers;
        if (EnumProjectMarkers3) {
            int idx = 0;
            bool isRgn = false;
            double pos = 0.0, rgnEnd = 0.0;
            const char* name = nullptr;
            int num = 0, col = 0;
            while (EnumProjectMarkers3(proj, idx, &isRgn, &pos, &rgnEnd, &name, &num, &col) > 0) {
                ++idx;
                ProjectMarkerItem item;
                item.isRegion = isRgn;
                item.startSec = pos;
                item.endSec = isRgn ? rgnEnd : pos;
                item.number = num;
                item.colorNative = col;
                if (name && *name) item.name = name;
                markers.push_back(std::move(item));
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_projMutex);
            g_projMarkers = std::move(markers);
            ++g_proj.markersVersion;
        }
        if (projectSwitched) {
            ArticulationContext::ClearAll();
        }
        EventBus::Publish("project.state_changed", {
            {"state_count", std::to_string(scc)},
            {"track_count", std::to_string(trkCnt)},
            {"version", std::to_string(newVersion)},
            {"project_switched", projectSwitched ? "1" : "0"},
        });
    }
    if (transportChanged) {
        EventBus::Publish("project.transport_changed", {
            {"play_state", std::to_string(ps)},
            {"playing", playing ? "1" : "0"},
        });
    }
    if (activeTrackChanged) {
        EventBus::Publish("project.active_track_changed", {
            {"track_guid", activeGuid},
            {"track_name", activeName},
            {"selected_count", std::to_string(selTrkCnt)},
            {"fx_count", std::to_string(activeFxCnt)},
            {"version", std::to_string(newSelVersion)},
        });
    }
    if (activeFxChanged) {
        EventBus::Publish("project.track_fx_changed", {
            {"track_guid", activeGuid},
            {"fx_count", std::to_string(activeFxCnt)},
        });
    }
}

void RefreshMidiEditorSnapshot(bool fullTakeEnum) {
    if (g_inMidiSync.load(std::memory_order_acquire)) return;
    HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr;
    if (ed && !IsWindow(ed)) ed = nullptr;

    ChildSearchCtx children;
    if (ed) {
        EnumChildWindows(ed, EnumMidiChildrenProc, reinterpret_cast<LPARAM>(&children));
    }

    const MidiViewMode mode = ed ? QueryMidiViewMode(ed, children.scoreView) : MidiViewMode::None;
    MediaItem_Take* activeTake = (ed && MIDIEditor_GetTake) ? MIDIEditor_GetTake(ed) : nullptr;
    MediaItem* activeItem = (activeTake && GetMediaItemTake_Item) ? GetMediaItemTake_Item(activeTake) : nullptr;
    MediaTrack* activeTrack = (activeTake && GetMediaItemTake_Track) ? GetMediaItemTake_Track(activeTake) : nullptr;

    bool prevChanged = false;
    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        prevChanged = (ed != g_midi.editorHwnd) ||
                      (children.midiView != g_midi.midiViewHwnd) ||
                      (children.scoreView != g_midi.scoreViewHwnd) ||
                      (mode != g_midi.mode) ||
                      (activeTake != g_midi.activeTake);
    }

    const bool doTakeEnum = fullTakeEnum || prevChanged;
    std::vector<MediaItem_Take*> visTakes;
    std::vector<MediaItem_Take*> editTakes;
    if (ed && doTakeEnum && MIDIEditor_EnumTakes) {
        for (int i = 0; i < 256; ++i) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(ed, i, false);
            if (!tk) break;
            visTakes.push_back(tk);
        }
        for (int i = 0; i < 256; ++i) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(ed, i, true);
            if (!tk) break;
            editTakes.push_back(tk);
        }
    }

    bool editorChanged = false;
    bool modeChanged = false;
    bool activeTakeChanged = false;
    bool visibleTakesChanged = false;
    int visCount = 0;
    MidiViewMode prevMode = MidiViewMode::None;

    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        prevMode = g_midi.mode;
        if (ed != g_midi.editorHwnd ||
            children.midiView != g_midi.midiViewHwnd ||
            children.scoreView != g_midi.scoreViewHwnd) {
            editorChanged = true;
        }
        if (mode != g_midi.mode) {
            modeChanged = true;
        }
        if (activeTake != g_midi.activeTake) {
            activeTakeChanged = true;
        }

        g_midi.editorHwnd = ed;
        g_midi.midiViewHwnd = children.midiView;
        g_midi.pianoViewHwnd = children.pianoView;
        g_midi.scoreViewHwnd = children.scoreView;
        g_midi.mode = mode;
        g_midi.activeTake = activeTake;
        g_midi.activeItem = activeItem;
        g_midi.activeTrack = activeTrack;
        g_midi.activeItemOnlyFocus = g_activeItemOnlyFocus.load(std::memory_order_acquire);
        if (ed && doTakeEnum) {
            auto prevSorted = g_visibleTakes;
            auto nextSorted = visTakes;
            std::sort(prevSorted.begin(), prevSorted.end());
            prevSorted.erase(std::unique(prevSorted.begin(), prevSorted.end()), prevSorted.end());
            std::sort(nextSorted.begin(), nextSorted.end());
            nextSorted.erase(std::unique(nextSorted.begin(), nextSorted.end()), nextSorted.end());
            if (prevSorted != nextSorted) {
                visibleTakesChanged = true;
                ++g_midi.visibleTakesVersion;
            }
            g_visibleTakes = std::move(visTakes);
            g_editableTakes = std::move(editTakes);
            g_midi.visibleTakeCount = static_cast<int>(g_visibleTakes.size());
            g_midi.editableTakeCount = static_cast<int>(g_editableTakes.size());
        } else if (!ed) {
            if (!g_visibleTakes.empty()) {
                visibleTakesChanged = true;
                ++g_midi.visibleTakesVersion;
            }
            g_visibleTakes.clear();
            g_editableTakes.clear();
            g_midi.visibleTakeCount = 0;
            g_midi.editableTakeCount = 0;
        }

        visCount = g_midi.visibleTakeCount;
        if (editorChanged || modeChanged || activeTakeChanged || visibleTakesChanged) {
            ++g_midi.version;
        }
    }

    int visTrackCount = 0;
    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        visTrackCount = CountDistinctTracks(g_visibleTakes);
    }

    if (ed && (editorChanged || activeTakeChanged)) {
        if (g_activeItemOnlyFocus.load(std::memory_order_acquire)) {
            EnforceActiveItemOnlyOnEditor(ed, mode, true);
        } else {
            // 即使关闭专注模式，也保持 40892 关闭以避免切轨丢失参考轨
            SetMidiToggle(ed, kMidiCmdTrackListLinkVis, false);
        }
    }
    if (ed && mode == MidiViewMode::PianoRoll && (editorChanged || visibleTakesChanged || activeTakeChanged)) {
        SyncMultiTrackVisualClarity(ed, visTrackCount);
    }

    if (modeChanged) {
        EventBus::Publish("midi_editor.mode_changed", {
            {"mode", std::to_string(static_cast<int>(mode))},
            {"prev_mode", std::to_string(static_cast<int>(prevMode))},
        });
    }
    if (visibleTakesChanged) {
        EventBus::Publish("midi_editor.takes_changed", {
            {"has_editor", ed ? "1" : "0"},
            {"visible_count", std::to_string(visCount)},
        });
    }
    if (editorChanged || activeTakeChanged) {
        EventBus::Publish("midi_editor.changed", {
            {"has_editor", ed ? "1" : "0"},
            {"mode", std::to_string(static_cast<int>(mode))},
        });
    }
}

void OnContextTick() {
    if (!g_servicesActive.load(std::memory_order_acquire)) return;
    const ULONGLONG now = GetTickCount64();
    MidiViewMode curMode = MidiViewMode::None;
    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        curMode = g_midi.mode;
    }
    const ULONGLONG pollIntervalMs = (curMode == MidiViewMode::Notation) ? 80 : 200;
    const bool slowPoll = (now - g_lastSlowPollMs >= pollIntervalMs);
    if (slowPoll) {
        g_lastSlowPollMs = now;
    }
    RefreshProjectSnapshot();
    RefreshMidiEditorSnapshot(slowPoll);
}

LRESULT CALLBACK SharedDarkLvHeaderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
    if (msg == WM_NOTIFY) {
        auto* nm = reinterpret_cast<NMHDR*>(lp);
        if (nm && nm->code == NM_CUSTOMDRAW && nm->hwndFrom == ListView_GetHeader(hwnd)) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lp);
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                HBRUSH bg = CreateSolidBrush(RGB(44, 46, 50));
                FillRect(cd->hdc, &cd->rc, bg);
                DeleteObject(bg);
                HPEN sep = CreatePen(PS_SOLID, 1, RGB(64, 66, 72));
                HGDIOBJ oldP = SelectObject(cd->hdc, sep);
                MoveToEx(cd->hdc, cd->rc.right - 1, cd->rc.top + 3, nullptr);
                LineTo(cd->hdc, cd->rc.right - 1, cd->rc.bottom - 3);
                MoveToEx(cd->hdc, cd->rc.left, cd->rc.bottom - 1, nullptr);
                LineTo(cd->hdc, cd->rc.right, cd->rc.bottom - 1);
                SelectObject(cd->hdc, oldP);
                DeleteObject(sep);

                wchar_t txt[128] = {};
                HDITEMW hdi{};
                hdi.mask = HDI_TEXT;
                hdi.pszText = txt;
                hdi.cchTextMax = 128;
                Header_GetItem(nm->hwndFrom, static_cast<int>(cd->dwItemSpec), &hdi);
                RECT tr = cd->rc;
                tr.left += 8;
                tr.right -= 6;
                SetBkMode(cd->hdc, TRANSPARENT);
                SetTextColor(cd->hdc, RGB(212, 216, 224));
                DrawTextW(cd->hdc, txt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
                return CDRF_SKIPDEFAULT;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

} // namespace

const char* ModDomainName(ModDomain domain) noexcept {
    switch (domain) {
        case ModDomain::Harmony: return "Harmony";
        case ModDomain::MidiEditing: return "MIDI Editing";
        case ModDomain::Orchestration: return "Orchestration";
        case ModDomain::Workflow: return "Workflow";
        case ModDomain::Mixing: return "Mixing";
        case ModDomain::NativeUi: return "Native UI";
    }
    return "Workflow";
}

// ============================================================================
// ProjectContext
// ============================================================================
ProjectSnapshot ProjectContext::Snapshot() {
    std::lock_guard<std::mutex> lock(g_projMutex);
    return g_proj;
}

std::vector<ProjectMarkerItem> ProjectContext::Markers() {
    std::lock_guard<std::mutex> lock(g_projMutex);
    return g_projMarkers;
}

void ProjectContext::RefreshNow() {
    RefreshProjectSnapshot();
}

int ProjectContext::LivePlayState(ReaProject* proj) noexcept {
    return GetPlayStateEx ? GetPlayStateEx(proj) : 0;
}

double ProjectContext::LivePlayPosSec(ReaProject* proj) noexcept {
    return GetPlayPositionEx ? GetPlayPositionEx(proj) : 0.0;
}

double ProjectContext::LiveEditCursorSec(ReaProject* proj) noexcept {
    return GetCursorPositionEx ? GetCursorPositionEx(proj) : 0.0;
}

int ProjectContext::ArrangeTimeToX(HWND trackView,
                                   double sec,
                                   double* outStartSec,
                                   double* outSpanSec) noexcept {
    if (!trackView || !GetSet_ArrangeView2) return -10000;
    RECT rc = {};
    if (!GetClientRect(trackView, &rc) || rc.right <= 4) return -10000;
    double startT = 0.0, endT = 0.0;
    GetSet_ArrangeView2(nullptr, false, 0, 0, &startT, &endT);
    const double span = endT - startT;
    if (outStartSec) *outStartSec = startT;
    if (outSpanSec) *outSpanSec = span;

    const double hzoom = GetHZoomLevel ? GetHZoomLevel() : 0.0;
    double rawX = 0.0;
    if (hzoom > 1e-6) {
        rawX = (sec - startT) * hzoom;
    } else if (span > 1e-6) {
        rawX = (sec - startT) / span * static_cast<double>(rc.right);
    } else {
        return -10000;
    }
    rawX = std::clamp(rawX, -100000.0, 100000.0);
    return static_cast<int>(std::floor(rawX + 0.5));
}

std::string ProjectContext::TrackGuid(MediaTrack* track) {
    if (!track || !GetTrackGUID || !guidToString) return {};
    const GUID* g = GetTrackGUID(track);
    if (!g) return {};
    char buf[64] = {};
    guidToString(g, buf);
    return std::string(buf);
}

// ============================================================================
// HarmonyContext
// ============================================================================
HarmonySnapshot HarmonyContext::Snapshot() {
    std::lock_guard<std::mutex> lock(g_harmMutex);
    return g_harm;
}

std::vector<TimedChord> HarmonyContext::ChordTimeline() {
    std::lock_guard<std::mutex> lock(g_harmMutex);
    return g_chordTimeline;
}

bool HarmonyContext::ChordAtTime(double sec, TimedChord& out) {
    std::lock_guard<std::mutex> lock(g_harmMutex);
    if (g_chordTimeline.empty()) return false;
    auto it = std::upper_bound(g_chordTimeline.begin(), g_chordTimeline.end(), sec,
                               [](double t, const TimedChord& c) { return t < c.startSec; });
    if (it == g_chordTimeline.begin()) return false;
    --it;
    if (sec >= it->startSec - 1e-4 && sec <= it->endSec + 1e-4) {
        out = *it;
        return true;
    }
    return false;
}

void HarmonyContext::ResolveEffectiveScale(int& outRootPc, uint16_t& outMask, std::string* outScaleId) {
    std::lock_guard<std::mutex> lock(g_harmMutex);
    if (g_harm.followChordTrack && g_harm.hasActiveChord) {
        outRootPc = ((g_harm.activeChordRoot % 12) + 12) % 12;
        const std::string& scId = g_harm.activeChordScaleId.empty() ? g_harm.scaleId : g_harm.activeChordScaleId;
        const auto* sc = theory::FindScaleById(scId);
        outMask = sc ? sc->mask : g_harm.scaleMask;
        if (outScaleId) *outScaleId = scId;
        return;
    }
    outRootPc = ((g_harm.keyRoot % 12) + 12) % 12;
    outMask = g_harm.scaleMask;
    if (outScaleId) *outScaleId = g_harm.scaleId;
}

void HarmonyContext::SetKeyScale(int rootPc,
                                 const std::string& scaleId,
                                 uint16_t scaleMask,
                                 const std::string& source) {
    const int normRoot = ((rootPc % 12) + 12) % 12;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_harmMutex);
        if (g_harm.keyRoot != normRoot || g_harm.scaleId != scaleId || g_harm.scaleMask != scaleMask) {
            g_harm.keyRoot = normRoot;
            g_harm.scaleId = scaleId;
            g_harm.scaleMask = scaleMask;
            ++g_harm.version;
            changed = true;
        }
    }
    if (changed) {
        EventBus::Publish("harmony.scale_changed", {
            {"root", std::to_string(normRoot)},
            {"scale_id", scaleId},
            {"mask", std::to_string(scaleMask)},
            {"source", source},
        });
    }
}

void HarmonyContext::SetFollowChordTrack(bool follow, const std::string& source) {
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_harmMutex);
        if (g_harm.followChordTrack != follow) {
            g_harm.followChordTrack = follow;
            ++g_harm.version;
            changed = true;
        }
    }
    if (changed) {
        EventBus::Publish("harmony.follow_changed", {
            {"follow", follow ? "1" : "0"},
            {"source", source},
        });
    }
}

void HarmonyContext::SetActiveChord(bool active,
                                    const std::string& label,
                                    int rootPc,
                                    uint16_t chordMask,
                                    const std::string& scaleId,
                                    double startSec,
                                    double endSec,
                                    const std::string& source) {
    const int normRoot = ((rootPc % 12) + 12) % 12;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_harmMutex);
        if (g_harm.hasActiveChord != active ||
            g_harm.activeChordLabel != label ||
            g_harm.activeChordRoot != normRoot ||
            g_harm.activeChordMask != chordMask ||
            g_harm.activeChordScaleId != scaleId ||
            std::fabs(g_harm.activeChordStartSec - startSec) > 1e-4 ||
            std::fabs(g_harm.activeChordEndSec - endSec) > 1e-4) {
            g_harm.hasActiveChord = active;
            g_harm.activeChordLabel = label;
            g_harm.activeChordRoot = normRoot;
            g_harm.activeChordMask = chordMask;
            g_harm.activeChordScaleId = scaleId;
            g_harm.activeChordStartSec = startSec;
            g_harm.activeChordEndSec = endSec;
            ++g_harm.version;
            changed = true;
        }
    }
    if (changed) {
        EventBus::Publish("harmony.chord_changed", {
            {"active", active ? "1" : "0"},
            {"label", label},
            {"root", std::to_string(normRoot)},
            {"chord_mask", std::to_string(chordMask)},
            {"scale_id", scaleId},
            {"source", source},
        });
    }
}

void HarmonyContext::SetChordTimeline(std::vector<TimedChord> timeline, const std::string& source) {
    std::sort(timeline.begin(), timeline.end(),
              [](const TimedChord& a, const TimedChord& b) { return a.startSec < b.startSec; });
    size_t count = timeline.size();
    uint64_t ver = 0;
    {
        std::lock_guard<std::mutex> lock(g_harmMutex);
        g_chordTimeline = std::move(timeline);
        ++g_harm.timelineVersion;
        ++g_harm.version;
        ver = g_harm.timelineVersion;
    }
    EventBus::Publish("harmony.timeline_changed", {
        {"count", std::to_string(count)},
        {"version", std::to_string(ver)},
        {"source", source},
    });
}

// ============================================================================
// MidiEditorContext
// ============================================================================
MidiEditorSnapshot MidiEditorContext::Snapshot() {
    std::lock_guard<std::mutex> lock(g_midiMutex);
    return g_midi;
}

std::vector<MediaItem_Take*> MidiEditorContext::VisibleTakes() {
    std::lock_guard<std::mutex> lock(g_midiMutex);
    return g_visibleTakes;
}

std::vector<MediaItem_Take*> MidiEditorContext::EditableTakes() {
    std::lock_guard<std::mutex> lock(g_midiMutex);
    return g_editableTakes;
}

bool MidiEditorContext::IsActiveItemOnlyFocus() noexcept {
    return g_activeItemOnlyFocus.load(std::memory_order_acquire);
}

void MidiEditorContext::SetActiveItemOnlyFocus(bool enabled, bool applyNow) {
    g_activeItemOnlyFocus.store(enabled, std::memory_order_release);
    StateStore::SetBool("midi_active_item_only_focus", enabled, true);
    HWND ed = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        g_midi.activeItemOnlyFocus = enabled;
        ed = g_midi.editorHwnd;
    }
    if (applyNow && enabled) {
        if (!ed && MIDIEditor_GetActive) ed = MIDIEditor_GetActive();
        ApplyActiveItemOnlyFocus(ed);
    }
    EventBus::Publish("midi_editor.focus_mode_changed", {
        {"active_item_only", enabled ? "1" : "0"},
    });
}

void MidiEditorContext::ApplyActiveItemOnlyFocus(HWND editorHwnd) {
    if (!editorHwnd && MIDIEditor_GetActive) editorHwnd = MIDIEditor_GetActive();
    if (editorHwnd && IsWindow(editorHwnd)) {
        const MidiEditorSnapshot snap = Snapshot();
        EnforceActiveItemOnlyOnEditor(editorHwnd, snap.mode, true);
    }
}

bool MidiEditorContext::SyncVisibleItems(HWND editorHwnd, const std::vector<MediaItem*>& items) {
    if (!editorHwnd && MIDIEditor_GetActive) editorHwnd = MIDIEditor_GetActive();
    if (!editorHwnd || !IsWindow(editorHwnd) || !SetMediaItemSelected || !MIDIEditor_OnCommand) return false;
    if (items.empty()) return false;
    if (g_inMidiSync.exchange(true, std::memory_order_acq_rel)) return false;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const auto savedSel = SaveSelectedItems(proj);
    const bool prevFollow = GetToggleCommandStateEx &&
                            GetToggleCommandStateEx(kMidiSectionId, kMidiCmdActiveFollowsItemSel) == 1;

    if (PreventUIRefresh) PreventUIRefresh(1);
    SetMidiToggle(editorHwnd, kMidiCmdAvoidOtherTrackEdit, true);
    SetMidiToggle(editorHwnd, kMidiCmdSecondaryEditableDef, false);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkEdit, false);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkVis, false);
    SetMidiToggle(editorHwnd, kMidiCmdActiveFollowsItemSel, false);

    if (Main_OnCommandEx) Main_OnCommandEx(kMainCmdUnselectAllItems, 0, proj);
    for (MediaItem* it : items) {
        if (it) SetMediaItemSelected(it, true);
    }
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkVis, true);
    if (UpdateArrange) UpdateArrange();
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkVis, false);

    RestoreSelectedItems(proj, savedSel);
    SetMidiToggle(editorHwnd, kMidiCmdActiveFollowsItemSel, prevFollow);
    if (PreventUIRefresh) PreventUIRefresh(-1);

    g_inMidiSync.store(false, std::memory_order_release);
    RefreshNow();
    return true;
}

bool MidiEditorContext::SyncEditableItems(HWND editorHwnd, const std::vector<MediaItem*>& items) {
    if (!editorHwnd && MIDIEditor_GetActive) editorHwnd = MIDIEditor_GetActive();
    if (!editorHwnd || !IsWindow(editorHwnd) || !SetMediaItemSelected || !MIDIEditor_OnCommand) return false;
    if (items.empty()) return false;
    if (g_inMidiSync.exchange(true, std::memory_order_acq_rel)) return false;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const auto savedSel = SaveSelectedItems(proj);
    const bool prevFollow = GetToggleCommandStateEx &&
                            GetToggleCommandStateEx(kMidiSectionId, kMidiCmdActiveFollowsItemSel) == 1;

    if (PreventUIRefresh) PreventUIRefresh(1);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkVis, false);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkEdit, false);
    SetMidiToggle(editorHwnd, kMidiCmdActiveFollowsItemSel, false);

    if (Main_OnCommandEx) Main_OnCommandEx(kMainCmdUnselectAllItems, 0, proj);
    for (MediaItem* it : items) {
        if (it) SetMediaItemSelected(it, true);
    }
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkEdit, true);
    if (UpdateArrange) UpdateArrange();
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkEdit, false);

    RestoreSelectedItems(proj, savedSel);
    SetMidiToggle(editorHwnd, kMidiCmdActiveFollowsItemSel, prevFollow);
    if (PreventUIRefresh) PreventUIRefresh(-1);

    g_inMidiSync.store(false, std::memory_order_release);
    RefreshNow();
    return true;
}

bool MidiEditorContext::LockOtherTracksReadOnly(HWND editorHwnd, bool includeSameTrackItems) {
    if (!editorHwnd && MIDIEditor_GetActive) editorHwnd = MIDIEditor_GetActive();
    if (!editorHwnd || !IsWindow(editorHwnd) || !MIDIEditor_GetTake || !MIDIEditor_EnumTakes) return false;
    if (!GetMediaItemTake_Item || !GetMediaItemTake_Track) return false;

    MediaItem_Take* activeTake = MIDIEditor_GetTake(editorHwnd);
    if (!activeTake) return false;
    MediaItem* activeItem = GetMediaItemTake_Item(activeTake);
    MediaTrack* activeTrack = GetMediaItemTake_Track(activeTake);
    if (!activeItem || !activeTrack) return false;

    bool hasOtherEditable = false;
    std::vector<MediaItem*> keepEditable;
    keepEditable.push_back(activeItem);

    for (int i = 0; i < 256; ++i) {
        MediaItem_Take* tk = MIDIEditor_EnumTakes(editorHwnd, i, true);
        if (!tk) break;
        MediaTrack* tr = GetMediaItemTake_Track(tk);
        MediaItem* it = GetMediaItemTake_Item(tk);
        if (!tr || !it) continue;
        if (tr != activeTrack) {
            hasOtherEditable = true;
        } else if (includeSameTrackItems && std::find(keepEditable.begin(), keepEditable.end(), it) == keepEditable.end()) {
            keepEditable.push_back(it);
        }
    }

    if (!hasOtherEditable) return true;
    return SyncEditableItems(editorHwnd, keepEditable);
}

bool MidiEditorContext::ActivateTrackInEditor(HWND editorHwnd, MediaTrack* track) {
    if (!track || !CountTrackMediaItems || !GetTrackMediaItem || !GetActiveTake || !TakeIsMIDI) return false;
    if (!editorHwnd && MIDIEditor_GetActive) editorHwnd = MIDIEditor_GetActive();
    if (!editorHwnd || !IsWindow(editorHwnd)) return false;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const double curSec = GetCursorPositionEx ? GetCursorPositionEx(proj) : 0.0;

    MediaItem* bestItem = nullptr;
    double bestDist = 1e30;
    const int n = CountTrackMediaItems(track);
    for (int i = 0; i < n; ++i) {
        MediaItem* it = GetTrackMediaItem(track, i);
        if (!it) continue;
        MediaItem_Take* tk = GetActiveTake(it);
        if (!tk || !TakeIsMIDI(tk)) continue;
        const double pos = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(it, "D_POSITION") : 0.0;
        const double len = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(it, "D_LENGTH") : 0.0;
        double dist = 0.0;
        if (curSec < pos) dist = pos - curSec;
        else if (curSec > pos + len) dist = curSec - (pos + len);
        if (!bestItem || dist < bestDist) {
            bestItem = it;
            bestDist = dist;
        }
    }
    if (!bestItem) return false;

    // 保留现有全部可见项，确保目标项也在可见集合内
    std::vector<MediaItem*> desiredVisible;
    if (MIDIEditor_EnumTakes && GetMediaItemTake_Item) {
        for (int i = 0; i < 256; ++i) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(editorHwnd, i, false);
            if (!tk) break;
            if (MediaItem* it = GetMediaItemTake_Item(tk)) {
                if (std::find(desiredVisible.begin(), desiredVisible.end(), it) == desiredVisible.end()) {
                    desiredVisible.push_back(it);
                }
            }
        }
    }
    if (std::find(desiredVisible.begin(), desiredVisible.end(), bestItem) == desiredVisible.end()) {
        desiredVisible.push_back(bestItem);
    }

    SyncVisibleItems(editorHwnd, desiredVisible);

    g_inMidiSync.store(true, std::memory_order_release);
    if (PreventUIRefresh) PreventUIRefresh(1);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkVis, false);
    SetMidiToggle(editorHwnd, kMidiCmdTrackListLinkEdit, false);
    SetMidiToggle(editorHwnd, kMidiCmdAvoidOtherTrackEdit, true);
    SetMidiToggle(editorHwnd, kMidiCmdSecondaryEditableDef, false);
    SetMidiToggle(editorHwnd, kMidiCmdActiveFollowsItemSel, true);

    if (Main_OnCommandEx) Main_OnCommandEx(kMainCmdUnselectAllItems, 0, proj);
    if (SetMediaItemSelected) SetMediaItemSelected(bestItem, true);
    if (UpdateArrange) UpdateArrange();
    if (MIDIEditor_GetTake && GetActiveTake && MIDIEditor_GetTake(editorHwnd) != GetActiveTake(bestItem)) {
        if (Main_OnCommandEx) Main_OnCommandEx(kMainCmdOpenInMidiEditor, 0, proj);
    }
    if (SetOnlyTrackSelected) SetOnlyTrackSelected(track);
    if (PreventUIRefresh) PreventUIRefresh(-1);
    g_inMidiSync.store(false, std::memory_order_release);

    if (IsActiveItemOnlyFocus()) {
        LockOtherTracksReadOnly(editorHwnd, true);
    }
    RefreshNow();
    if (IsWindow(editorHwnd)) SetFocus(editorHwnd);
    return true;
}

void MidiEditorContext::NotifyManualColorModeChange() noexcept {
    g_userPinnedColorMode.store(true, std::memory_order_release);
    g_autoSwitchedToTrackColor.store(false, std::memory_order_release);
}

void MidiEditorContext::RefreshNow() {
    RefreshMidiEditorSnapshot(true);
}

// ============================================================================
// CommandRegistry
// ============================================================================
int CommandRegistry::Register(ModDomain domain,
                              const std::string& idStr,
                              const std::string& description,
                              std::function<void()> callback,
                              const std::string& menuLabel,
                              const std::string& menuGroup,
                              int sectionId,
                              std::function<int()> toggleState) {
    const int cmdId = ReaperBridge::RegisterAction(
        idStr, description, std::move(callback), menuLabel, menuGroup, sectionId, std::move(toggleState));
    if (cmdId > 0) {
        std::lock_guard<std::mutex> lock(g_cmdMutex);
        g_commands.push_back(RegisteredCommand{domain, idStr, cmdId, sectionId});
        g_cmdById[idStr] = cmdId;
    }
    return cmdId;
}

int CommandRegistry::LookupCommandId(const std::string& idStr) {
    std::lock_guard<std::mutex> lock(g_cmdMutex);
    auto it = g_cmdById.find(idStr);
    return it == g_cmdById.end() ? 0 : it->second;
}

std::vector<RegisteredCommand> CommandRegistry::ListByDomain(ModDomain domain) {
    std::lock_guard<std::mutex> lock(g_cmdMutex);
    std::vector<RegisteredCommand> out;
    for (const auto& c : g_commands) {
        if (c.domain == domain) out.push_back(c);
    }
    return out;
}

void CommandRegistry::Clear() {
    std::lock_guard<std::mutex> lock(g_cmdMutex);
    g_commands.clear();
    g_cmdById.clear();
}

// ============================================================================
// ArticulationContext
// ============================================================================
void ArticulationContext::SetTrackArticulations(const std::string& trackGuid,
                                                std::vector<TimedArticulation> items,
                                                const std::string& source) {
    if (trackGuid.empty()) return;
    std::sort(items.begin(), items.end(), [](const TimedArticulation& a, const TimedArticulation& b) {
        if (std::fabs(a.startSec - b.startSec) > 1e-6) return a.startSec < b.startSec;
        return a.name < b.name;
    });

    bool changed = false;
    uint64_t nextVer = 0;
    {
        std::lock_guard<std::mutex> lock(g_artMutex);
        auto it = g_trackArticulations.find(trackGuid);
        if (items.empty()) {
            if (it != g_trackArticulations.end()) {
                g_trackArticulations.erase(it);
                changed = true;
            }
        } else {
            auto sameList = [](const std::vector<TimedArticulation>& a, const std::vector<TimedArticulation>& b) {
                if (a.size() != b.size()) return false;
                for (size_t i = 0; i < a.size(); ++i) {
                    if (std::fabs(a[i].startSec - b[i].startSec) > 1e-4 ||
                        std::fabs(a[i].endSec - b[i].endSec) > 1e-4 ||
                        a[i].name != b[i].name ||
                        a[i].shortName != b[i].shortName ||
                        a[i].colorRgb != b[i].colorRgb) {
                        return false;
                    }
                }
                return true;
            };
            if (it == g_trackArticulations.end() || !sameList(it->second, items)) {
                g_trackArticulations[trackGuid] = std::move(items);
                changed = true;
            }
        }
        if (changed) {
            nextVer = g_artVersion.fetch_add(1, std::memory_order_acq_rel) + 1;
        }
    }

    if (changed) {
        EventBus::Publish("articulation.changed", {
            {"track_guid", trackGuid},
            {"version", std::to_string(nextVer)},
            {"source", source},
        });
    }
}

std::vector<TimedArticulation> ArticulationContext::TrackArticulations(const std::string& trackGuid) {
    if (trackGuid.empty()) return {};
    std::lock_guard<std::mutex> lock(g_artMutex);
    auto it = g_trackArticulations.find(trackGuid);
    if (it == g_trackArticulations.end()) return {};
    return it->second;
}

void ArticulationContext::ClearAll() {
    bool hadAny = false;
    {
        std::lock_guard<std::mutex> lock(g_artMutex);
        hadAny = !g_trackArticulations.empty();
        g_trackArticulations.clear();
        if (hadAny) {
            g_artVersion.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    if (hadAny) {
        EventBus::Publish("articulation.changed", {{"cleared", "1"}});
    }
}

uint64_t ArticulationContext::Version() noexcept {
    return g_artVersion.load(std::memory_order_acquire);
}

// ============================================================================
// MidiDeviceContext
// ============================================================================
MidiDeviceSnapshot MidiDeviceContext::Snapshot() {
    std::lock_guard<std::mutex> lock(g_midiDevMutex);
    return g_midiDev;
}

void MidiDeviceContext::Update(int onlineIn,
                               int enabledIn,
                               int onlineOut,
                               int enabledOut,
                               const std::string& lastEvent,
                               const std::string& reason,
                               bool publishEvent) {
    uint64_t nextVer = 0;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lock(g_midiDevMutex);
        if (onlineIn != g_midiDev.onlineInputs ||
            enabledIn != g_midiDev.enabledInputs ||
            onlineOut != g_midiDev.onlineOutputs ||
            enabledOut != g_midiDev.enabledOutputs ||
            lastEvent != g_midiDev.lastEventSummary ||
            reason != g_midiDev.lastStatusReason) {
            changed = true;
            g_midiDev.onlineInputs = onlineIn;
            g_midiDev.enabledInputs = enabledIn;
            g_midiDev.onlineOutputs = onlineOut;
            g_midiDev.enabledOutputs = enabledOut;
            g_midiDev.lastEventSummary = lastEvent;
            g_midiDev.lastStatusReason = reason;
            nextVer = ++g_midiDev.version;
        } else {
            nextVer = g_midiDev.version;
        }
    }
    if (publishEvent || changed) {
        EventBus::Publish("midi.devices_changed", {
            {"online_in", std::to_string(onlineIn)},
            {"enabled_in", std::to_string(enabledIn)},
            {"online_out", std::to_string(onlineOut)},
            {"enabled_out", std::to_string(enabledOut)},
            {"reason", reason},
            {"version", std::to_string(nextVer)},
        });
    }
}

void MidiDeviceContext::Clear() {
    std::lock_guard<std::mutex> lock(g_midiDevMutex);
    g_midiDev = {};
}

// ============================================================================
// NativeUi
// ============================================================================
void NativeUi::ApplyDarkTheme(HWND h, const wchar_t* themeName) noexcept {
    if (!h) return;
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) fn(h, themeName, nullptr);
}

void NativeUi::ApplyDarkTitleBar(HWND hwnd) noexcept {
    if (!hwnd) return;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20, &dark, sizeof(dark));
    COLORREF cap = RGB(34, 34, 36);
    COLORREF txt = RGB(230, 232, 236);
    COLORREF border = RGB(66, 68, 74);
    DwmSetWindowAttribute(hwnd, 35, &cap, sizeof(cap));
    DwmSetWindowAttribute(hwnd, 36, &txt, sizeof(txt));
    DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
}

static NativeUi::PopupHandler popupHandler = nullptr;

void NativeUi::SetPopupHandler(PopupHandler handler) noexcept {
    popupHandler = handler;
}

void NativeUi::PreparePopup(HWND owner, HMENU menu) {
    if (popupHandler && menu) popupHandler(owner, menu);
}

double NativeUi::GetDpiScale(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 96 && dpi <= 384) return static_cast<double>(dpi) / 96.0;
    }
    return 1.0;
}

HICON NativeUi::ResolveAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) {
            return ic;
        }
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) {
            return ic;
        }
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

void NativeUi::ApplyDarkListViewHeader(HWND listView) noexcept {
    if (!listView || !IsWindow(listView)) return;
    if (HWND hdr = ListView_GetHeader(listView)) {
        ApplyDarkTheme(hdr, L"DarkMode_ItemsView");
    }
    SetWindowSubclass(listView, SharedDarkLvHeaderProc, kDarkLvHeaderSubclassId, 0);
}

// ============================================================================
// ContextServices lifecycle
// ============================================================================
void ContextServices::Initialize() {
    if (g_servicesActive.exchange(true, std::memory_order_acq_rel)) return;
    g_activeItemOnlyFocus.store(StateStore::GetBool("midi_active_item_only_focus", true), std::memory_order_release);
    RefreshProjectSnapshot();
    RefreshMidiEditorSnapshot(true);
    g_timerToken = ReaperBridge::AddTimerCallback(OnContextTick);
}

void ContextServices::Shutdown() {
    if (!g_servicesActive.exchange(false, std::memory_order_acq_rel)) return;
    if (g_timerToken != 0) {
        ReaperBridge::RemoveTimerCallback(g_timerToken);
        g_timerToken = 0;
    }
    CommandRegistry::Clear();
    {
        std::lock_guard<std::mutex> lock(g_projMutex);
        g_projMarkers.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_harmMutex);
        g_chordTimeline.clear();
    }
    {
        std::lock_guard<std::mutex> lock(g_artMutex);
        g_trackArticulations.clear();
    }
    MidiDeviceContext::Clear();
    {
        std::lock_guard<std::mutex> lock(g_midiMutex);
        g_visibleTakes.clear();
        g_editableTakes.clear();
        g_midi = {};
    }
}

} // namespace rmf
