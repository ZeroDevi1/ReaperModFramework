#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include "musescore_backend.h"
#include "score_model.h"
#include "score_parsers.h"
#include "vertical_score_view.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstdio>
#include <cstdlib>
#include <dwmapi.h>
#include <map>
#include <memory>
#include <shellapi.h>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

namespace rmf::mods {
namespace {

using namespace rmf::score;

// REAPER 原生命令常量（经 reaper_midi.dll 核实）
constexpr int kMainCmdPlayStop = 40044;              // Transport: Play/stop
constexpr int kMainCmdOpenMidiEditor = 40153;        // Item: Open in built-in MIDI editor
constexpr int kMainCmdUnselectAllItems = 40289;      // Item: Unselect (clear selection of) all items
constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdModeNotation = 40954;          // Mode: Notation (REAPER 原生乐谱视图)
constexpr int kMidiCmdToggleTrackList = 40818;       // Contents: Show/hide track list

// ============================================================================
// 基础 Win32 主题 / DPI 工具
// ============================================================================
using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
void ApplyDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept {
    if (!h) return;
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) fn(h, themeName, nullptr);
}

void ApplyDarkTitleBar(HWND hwnd) noexcept {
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

double GetDpiScale(HWND hwnd) noexcept {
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

HICON ResolveAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) return ic;
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) return ic;
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

int MakeReaperColor(uint32_t rgb) noexcept {
    const int r = static_cast<int>((rgb >> 16) & 0xFF);
    const int g = static_cast<int>((rgb >> 8) & 0xFF);
    const int b = static_cast<int>(rgb & 0xFF);
    const int native = ColorToNative ? ColorToNative(r, g, b) : static_cast<int>(RGB(r, g, b));
    return native | 0x01000000;
}

// ============================================================================
// REAPER 原生乐谱记号 (0xFF 0x0F / type = 15) 编码工具
// ============================================================================
void InsertNotationEvt(MediaItem_Take* take, double ppq, const std::string& payload) {
    if (!take || !MIDI_InsertTextSysexEvt || payload.empty()) return;
    MIDI_InsertTextSysexEvt(take, false, false, ppq, 15, payload.c_str(), static_cast<int>(payload.size()));
}

std::string QuoteNotationToken(const std::string& raw) {
    std::string clean;
    clean.reserve(raw.size());
    for (char c : raw) {
        if (c == '"' || c == '\r' || c == '\n') continue;
        clean.push_back(c);
    }
    if (clean.find(' ') != std::string::npos) {
        return "\"" + clean + "\"";
    }
    return clean;
}

std::string ResolveReaperClefName(const ScorePartTrack& pt) {
    if (pt.staffCount >= 2 || pt.isPiano) return "treble+bass";
    const std::string& c = pt.clef;
    if (c == "F" || c == "F4" || c == "bass") return "bass";
    if (c == "F8vb") return "bass-8";
    if (c == "G8vb" || c == "G-8") return "treble-8";
    if (c == "G8va" || c == "G+8") return "treble+8";
    if (c == "C3" || c == "alto") return "alto";
    if (c == "C4" || c == "tenor") return "tenor";
    if (c == "PERC" || c == "percussion") return "percussion";
    return "treble";
}

// 将五度圈调号 (-7..+7) 编码为 REAPER 原生 KSIG 事件：KSIG root <pc> dir <-1|0|1> notes 0xAB5
std::string BuildReaperKsigPayload(int keyFifths) {
    const int clamped = std::clamp(keyFifths, -7, 7);
    const int rootPc = KeyFifthsToRootPc(clamped);
    const int dir = (clamped > 0) ? 1 : ((clamped < 0) ? -1 : 0);
    char buf[96] = {};
    if (dir != 0) {
        std::snprintf(buf, sizeof(buf), "KSIG root %d dir %d notes 0xAB5", rootPc, dir);
    } else {
        std::snprintf(buf, sizeof(buf), "KSIG root %d notes 0xAB5", rootPc);
    }
    return buf;
}

// ============================================================================
// 打开并切换至 REAPER 原生乐谱视图（零自绘开销、零后台定时轮询）
// ============================================================================
void OpenItemsInNativeNotationView(const std::vector<MediaItem*>& items, bool showTrackListIfMulti, bool autoStartPlayback) {
    struct ScopedUiGuard {
        bool active = false;
        ScopedUiGuard() {
            if (PreventUIRefresh) {
                PreventUIRefresh(1);
                active = true;
            }
        }
        ~ScopedUiGuard() {
            if (active && PreventUIRefresh) PreventUIRefresh(-1);
        }
    } uiGuard;

    NativeNotationVerticalHook::AllowNextNotationOpen(1500);

    if (!items.empty() && Main_OnCommandEx && SetMediaItemSelected) {
        Main_OnCommandEx(kMainCmdUnselectAllItems, 0, nullptr);
        for (MediaItem* it : items) {
            if (it) SetMediaItemSelected(it, true);
        }
        if (UpdateArrange) UpdateArrange();
        Main_OnCommandEx(kMainCmdOpenMidiEditor, 0, nullptr);
    } else if (MIDIEditor_GetActive && !MIDIEditor_GetActive() && Main_OnCommandEx) {
        Main_OnCommandEx(kMainCmdOpenMidiEditor, 0, nullptr);
    }

    if (MIDIEditor_GetActive && MIDIEditor_OnCommand) {
        if (HWND ed = MIDIEditor_GetActive(); ed && IsWindow(ed)) {
            MIDIEditor_OnCommand(ed, kMidiCmdModeNotation);

            // 多声部总谱自动展开 REAPER 原生轨道列表，便于同时查看/切换全部声部谱表
            if (showTrackListIfMulti && items.size() >= 2 && GetToggleCommandStateEx) {
                const int tlState = GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleTrackList);
                if (tlState == 0) {
                    MIDIEditor_OnCommand(ed, kMidiCmdToggleTrackList);
                }
            }
        }
    }

    if (!items.empty() && SetEditCurPos2) {
        SetEditCurPos2(nullptr, 0.0, true, false);
    }

    // 同步刷新上下文并立即接管 midiscoreview，消除打开瞬间先闪 midiview / 水平乐谱的现象
    MidiEditorContext::RefreshNow();
    NativeNotationVerticalHook::SyncNow();

    if (autoStartPlayback && Main_OnCommandEx) {
        const bool playing = (GetPlayStateEx && (GetPlayStateEx(nullptr) & 1) != 0);
        if (!playing) {
            Main_OnCommandEx(kMainCmdPlayStop, 0, nullptr);
        }
    }
}

// ============================================================================
// 导入乐谱到 REAPER 工程并写入完整原生乐谱记号
// ============================================================================
struct ScoreImportOptions {
    bool importTempoAndTimeSig = true;
    bool importMidiAndNotation = true;
    bool importSustainPedal = true;
    bool importChords = true;
    bool openChordWorkbench = false;
    bool importMarkers = true;
    bool importLyricsTrack = true;
    bool syncScaleKey = true;
    bool openNativeNotation = true;
    bool autoPlayAfterOpen = false;
    bool clearExistingMarkersAndTempo = false;
};

struct ScoreImportReport {
    int tempoPts = 0;
    int midiTracks = 0;
    int notes = 0;
    int notationEvents = 0;
    int pedalEvents = 0;
    int chords = 0;
    int markers = 0;
    int lyricPhrases = 0;
    std::vector<MediaItem*> createdMidiItems;
};

MediaTrack* InsertNamedTrack(int idx, const std::string& name, int colorNative) {
    if (!InsertTrackAtIndex || !GetTrack) return nullptr;
    InsertTrackAtIndex(idx, true);
    MediaTrack* tr = GetTrack(nullptr, idx);
    if (!tr) return nullptr;
    if (GetSetMediaTrackInfo_String) {
        std::string nm = name;
        GetSetMediaTrackInfo_String(tr, "P_NAME", nm.data(), true);
    }
    if (SetMediaTrackInfo_Value && colorNative != 0) {
        SetMediaTrackInfo_Value(tr, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
    }
    return tr;
}

void MarkScoreTrackProtected(MediaTrack* tr, const char* extraExtKey = nullptr) {
    if (!tr) return;
    if (SetMediaTrackInfo_Value) {
        SetMediaTrackInfo_Value(tr, "C_BEATATTACHMODE", 1.0);
    }
    if (GetSetMediaTrackInfo_String) {
        char one[4] = "1";
        GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_SCORE_TRACK", one, true);
        if (extraExtKey && *extraExtKey) {
            char extraOne[4] = "1";
            GetSetMediaTrackInfo_String(tr, extraExtKey, extraOne, true);
        }
    }
}

void MarkScoreItemProtected(MediaItem* item) {
    if (!item) return;
    if (SetMediaItemInfo_Value) {
        // 锁定节拍时间基准并关闭自动拉伸，避免变速时被音频拉伸误改或与小节脱节
        SetMediaItemInfo_Value(item, "C_BEATATTACHMODE", 1.0);
        SetMediaItemInfo_Value(item, "C_AUTOSTRETCH", 0.0);
    }
    if (GetSetMediaItemInfo_String) {
        char one[4] = "1";
        GetSetMediaItemInfo_String(item, "P_EXT:RMF_SCORE_ITEM", one, true);
    }
}

MediaItem* CreateTextBlockItem(MediaTrack* tr, double posSec, double lenSec, const std::string& text, int colorNative) {
    if (!tr || !AddMediaItemToTrack) return nullptr;
    MediaItem* item = AddMediaItemToTrack(tr);
    if (!item) return nullptr;
    if (SetMediaItemInfo_Value) {
        SetMediaItemInfo_Value(item, "D_POSITION", (std::max)(0.0, posSec));
        SetMediaItemInfo_Value(item, "D_LENGTH", (std::max)(0.1, lenSec));
        if (colorNative != 0) SetMediaItemInfo_Value(item, "I_CUSTOMCOLOR", static_cast<double>(colorNative));
    }
    if (GetSetMediaItemInfo_String) {
        std::string notes = text;
        GetSetMediaItemInfo_String(item, "P_NOTES", notes.data(), true);
    }
    return item;
}

MediaTrack* FindOrCreateRmfChordTrack(bool clearExistingItems) {
    if (!CountTracks || !GetTrack) return nullptr;
    MediaTrack* existing = nullptr;
    const int n = CountTracks(nullptr);
    for (int i = 0; i < n; ++i) {
        MediaTrack* tr = GetTrack(nullptr, i);
        if (!tr || !GetSetMediaTrackInfo_String) continue;
        char ext[32] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", ext, false) && ext[0] == '1') {
            existing = tr;
            break;
        }
        char nm[128] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_NAME", nm, false) &&
            (std::string(nm) == "RMF Chord Track" || std::string(nm) == "和弦轨")) {
            existing = tr;
            break;
        }
    }
    if (existing) {
        if (clearExistingItems && CountTrackMediaItems && GetTrackMediaItem && DeleteTrackMediaItem) {
            for (int i = CountTrackMediaItems(existing) - 1; i >= 0; --i) {
                if (MediaItem* it = GetTrackMediaItem(existing, i)) DeleteTrackMediaItem(existing, it);
            }
        }
        return existing;
    }
    MediaTrack* tr = InsertNamedTrack(0, "RMF Chord Track", MakeReaperColor(0x3D6E8C));
    if (tr && GetSetMediaTrackInfo_String) {
        char one[4] = "1";
        GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", one, true);
    }
    if (tr && SetMediaTrackInfo_Value) {
        SetMediaTrackInfo_Value(tr, "B_MUTE", 1.0);
        SetMediaTrackInfo_Value(tr, "I_HEIGHTOVERRIDE", 34.0);
        SetMediaTrackInfo_Value(tr, "C_BEATATTACHMODE", 1.0);
    }
    return tr;
}

ScoreImportReport ExecuteImportScoreIntoReaper(const ScoreDocument& doc, const ScoreImportOptions& opt) {
    ScoreImportReport rep;
    if (doc.Empty()) return rep;

    {
        struct ScopedUiRefreshGuard {
            bool active = false;
            ScopedUiRefreshGuard() {
                if (PreventUIRefresh) {
                    PreventUIRefresh(1);
                    active = true;
                }
            }
            ~ScopedUiRefreshGuard() {
                if (active && PreventUIRefresh) PreventUIRefresh(-1);
            }
        } uiGuard;

        ScopedUndoBlock undo("RMF：导入乐谱");
        const int tpq = (std::max)(1, doc.ticksPerQuarter);

        // 1. 速度与拍号变化
        if (opt.importTempoAndTimeSig && SetTempoTimeSigMarker) {
            if (opt.clearExistingMarkersAndTempo && CountTempoTimeSigMarkers && DeleteTempoTimeSigMarker) {
                for (int i = CountTempoTimeSigMarkers(nullptr) - 1; i >= 0; --i) {
                    DeleteTempoTimeSigMarker(nullptr, i);
                }
            }
            std::map<int, std::pair<double, std::pair<int, int>>> ttByTick;
            for (const auto& t : doc.tempoPoints) ttByTick[t.tick].first = t.bpm;
            for (const auto& ts : doc.timeSigPoints) ttByTick[ts.tick].second = {ts.beats, ts.beatType};

            double curBpm = doc.tempoPoints.empty() ? 100.0 : doc.tempoPoints.front().bpm;
            for (const auto& [tk, val] : ttByTick) {
                if (val.first > 1.0) curBpm = val.first;
                const double sec = doc.TickToSec(tk);
                const int num = (val.second.first > 0) ? val.second.first : -1;
                const int den = (val.second.second > 0) ? val.second.second : -1;
                if (SetTempoTimeSigMarker(nullptr, -1, sec, -1, -1.0, curBpm, num, den, false)) {
                    ++rep.tempoPts;
                }
            }
            if (UpdateTimeline) UpdateTimeline();
        }

        auto tickToProjSec = [&](int tick) -> double {
            const double qn = static_cast<double>(tick) / static_cast<double>(tpq);
            if (TimeMap2_QNToTime) return TimeMap2_QNToTime(nullptr, qn);
            return doc.TickToSec(tick);
        };

        // 2. 段落标记
        if (opt.importMarkers && AddProjectMarker2) {
            if (opt.clearExistingMarkersAndTempo && CountProjectMarkers && DeleteProjectMarkerByIndex) {
                int nm = 0, nr = 0;
                CountProjectMarkers(nullptr, &nm, &nr);
                for (int i = nm + nr - 1; i >= 0; --i) DeleteProjectMarkerByIndex(nullptr, i);
            }
            static constexpr uint32_t kMarkerCols[6] = {0x4C8AC4, 0x4EA37E, 0xC88A3B, 0x9B6CC4, 0xC45D6A, 0x4CA6A8};
            for (size_t i = 0; i < doc.markers.size(); ++i) {
                const auto& mk = doc.markers[i];
                AddProjectMarker2(nullptr, false, tickToProjSec(mk.tick), 0.0, mk.name.c_str(), -1,
                                  MakeReaperColor(kMarkerCols[i % 6]));
                ++rep.markers;
            }
        }

        // 3. RMF 原生和弦轨（联动和弦工作台与钢琴卷帘音阶助理）
        std::string firstChordLabel;
        if (opt.importChords && !doc.chordSymbols.empty()) {
            const int refRoot = KeyFifthsToRootPc(doc.keyFifths);
            MediaTrack* chordTr = FindOrCreateRmfChordTrack(opt.clearExistingMarkersAndTempo);
            if (chordTr) {
                for (size_t i = 0; i < doc.chordSymbols.size(); ++i) {
                    const auto& c = doc.chordSymbols[i];
                    const int endTick = (i + 1 < doc.chordSymbols.size()) ? doc.chordSymbols[i + 1].tick : doc.totalTicks;
                    const double s1 = tickToProjSec(c.tick);
                    const double s2 = tickToProjSec((std::max)(c.tick + tpq / 2, endTick));
                    // 重复导入未清空旧内容时，覆盖同位置旧和弦块，防止叠印出重复和弦（如 Cm Cm Cm）
                    if (!opt.clearExistingMarkersAndTempo && CountTrackMediaItems && GetTrackMediaItem &&
                        GetMediaItemInfo_Value && DeleteTrackMediaItem) {
                        for (int ci = CountTrackMediaItems(chordTr) - 1; ci >= 0; --ci) {
                            MediaItem* oldIt = GetTrackMediaItem(chordTr, ci);
                            if (!oldIt) continue;
                            const double oldPos = GetMediaItemInfo_Value(oldIt, "D_POSITION");
                            if (std::abs(oldPos - s1) <= 0.04) {
                                DeleteTrackMediaItem(chordTr, oldIt);
                            }
                        }
                    }
                    const theory::ChordSpec spec = theory::ChordSpecFromSymbol(c.symbol);
                    std::string lbl = spec.FormatLabel(false);
                    if (lbl.empty()) lbl = c.symbol;
                    if (firstChordLabel.empty()) firstChordLabel = lbl;

                    const auto colInfo = theory::AnalyzeChordColor(lbl, refRoot, false);
                    const int itemCol = MakeReaperColor(theory::TierBadgeRgb(colInfo.colorTier));
                    MediaItem* item = CreateTextBlockItem(chordTr, s1, (std::max)(0.15, s2 - s1), lbl, itemCol);
                    MarkScoreItemProtected(item);
                    if (item && GetSetMediaItemInfo_String) {
                        std::string ser = spec.Serialize();
                        GetSetMediaItemInfo_String(item, "P_EXT:RMF_CHORD_DATA", ser.data(), true);
                    }
                    ++rep.chords;
                }
            }
        }

        int nextTrackIdx = CountTracks ? CountTracks(nullptr) : 0;

        // 4. 独立歌词轨（时间轴空 Item 便于总览）
        if (opt.importLyricsTrack) {
            std::vector<std::pair<int, std::string>> lyrics;
            if (doc.hasGuideMelody) {
                for (const auto& gn : doc.guideMelody.notes) {
                    if (!gn.lyric.empty()) lyrics.emplace_back(gn.onsetTick, gn.lyric);
                }
            }
            if (lyrics.empty()) {
                for (const auto& pt : doc.parts) {
                    for (const auto& n : pt.notes) {
                        if (!n.lyric.empty()) lyrics.emplace_back(n.onsetTick, n.lyric);
                    }
                }
            }
            std::sort(lyrics.begin(), lyrics.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
            if (!lyrics.empty()) {
                MediaTrack* lyrTr = InsertNamedTrack(nextTrackIdx++, "歌词", MakeReaperColor(0x488B8F));
                if (lyrTr) {
                    MarkScoreTrackProtected(lyrTr, "P_EXT:RMF_LYRIC_TRACK");
                    const int itemCol = MakeReaperColor(0x5D9BA0);
                    size_t i = 0;
                    while (i < lyrics.size()) {
                        const int startTk = lyrics[i].first;
                        int lastTk = startTk;
                        std::string phrase = lyrics[i].second;
                        size_t j = i + 1;
                        int cnt = 1;
                        while (j < lyrics.size() && cnt < 18) {
                            const double gapQ = static_cast<double>(lyrics[j].first - lastTk) / static_cast<double>(tpq);
                            if (gapQ > 1.75) break;
                            const std::string& t = lyrics[j].second;
                            if (!phrase.empty() && !t.empty() &&
                                static_cast<unsigned char>(phrase.back()) < 0x80 &&
                                static_cast<unsigned char>(t.front()) < 0x80 &&
                                phrase.back() != '-' && phrase.back() != ' ') {
                                phrase.push_back(' ');
                            }
                            phrase += t;
                            lastTk = lyrics[j].first;
                            ++cnt;
                            ++j;
                        }
                        const int endTk = (j < lyrics.size())
                                              ? (std::min)(lastTk + static_cast<int>(tpq * 1.5), lyrics[j].first - tpq / 16)
                                              : (lastTk + tpq * 2);
                        const double s1 = tickToProjSec(startTk);
                        const double s2 = tickToProjSec((std::max)(startTk + tpq / 2, endTk));
                        MarkScoreItemProtected(CreateTextBlockItem(lyrTr, s1, (std::max)(0.2, s2 - s1), phrase, itemCol));
                        ++rep.lyricPhrases;
                        i = j;
                    }
                }
            }
        }

        // 5. 各声部 MIDI 轨道 + REAPER 原生乐谱记号（TRAC 谱号 / KSIG 调号 / NOTE 分谱·指法·倚音 / 力度 / 和弦文本 / 歌词 / CC64 踏板）
        if (opt.importMidiAndNotation && CreateNewMIDIItemInProj && GetActiveTake && MIDI_InsertNote && MIDI_GetPPQPosFromProjTime) {
            static constexpr uint32_t kTrackCols[6] = {0x4E89B8, 0x529B7B, 0xB87E4E, 0x8B66B8, 0xB85D78, 0x4E9BA0};
            const double projEndSec = tickToProjSec((std::max)(tpq * 4, doc.totalTicks));
            const std::string ksigPayload = BuildReaperKsigPayload(doc.keyFifths);

            for (size_t pIdx = 0; pIdx < doc.parts.size(); ++pIdx) {
                const auto& pt = doc.parts[pIdx];
                if (pt.notes.empty()) continue;

                MediaTrack* rTr = InsertNamedTrack(nextTrackIdx++, pt.name, MakeReaperColor(kTrackCols[pIdx % 6]));
                if (!rTr) continue;
                MarkScoreTrackProtected(rTr);

                MediaItem* item = CreateNewMIDIItemInProj(rTr, 0.0, (std::max)(1.0, projEndSec), nullptr);
                if (!item) continue;
                MarkScoreItemProtected(item);
                MediaItem_Take* take = GetActiveTake(item);
                if (!take) continue;

                if (GetSetMediaItemTakeInfo_String) {
                    std::string tn = pt.name;
                    GetSetMediaItemTakeInfo_String(take, "P_NAME", tn.data(), true);
                }

                // 批量写入前关闭实时 MIDI 排序，避免成千上万条音符与记号引发 O(N^2) 排序开销
                if (MIDI_DisableSort) MIDI_DisableSort(take);

                // 写入轨道原生谱号（单谱表或钢琴大谱表 treble+bass）与调号（KSIG）
                const bool isGrand = (pt.staffCount >= 2 || pt.isPiano);
                InsertNotationEvt(take, 0.0, "TRAC clef " + ResolveReaperClefName(pt));
                InsertNotationEvt(take, 0.0, ksigPayload);
                rep.notationEvents += 2;

                // 计算每条延音链的总末端 tick，避免 MIDI 重复起音
                std::unordered_map<int, int> tieEndByRoot;
                for (const auto& n : pt.notes) {
                    const int rootUid = (n.tieChainRootUid >= 0) ? n.tieChainRootUid : n.uid;
                    const int endT = n.onsetTick + (std::max)(tpq / 16, n.durationTick);
                    auto it = tieEndByRoot.find(rootUid);
                    if (it == tieEndByRoot.end() || endT > it->second) tieEndByRoot[rootUid] = endT;
                }

                bool noSort = true;
                for (const auto& n : pt.notes) {
                    if (n.isTieStop) continue;
                    const int durTick = n.isGrace
                                            ? (std::max)(1, tpq / 8)
                                            : (tieEndByRoot.count(n.uid) ? (tieEndByRoot[n.uid] - n.onsetTick) : (std::max)(tpq / 16, n.durationTick));
                    const int startTick = n.isGrace ? (std::max)(0, n.onsetTick - tpq / 8) : n.onsetTick;
                    const double sSec = tickToProjSec(startTick);
                    const double eSec = tickToProjSec(startTick + (std::max)(1, durTick));
                    const double ppqS = MIDI_GetPPQPosFromProjTime(take, sSec);
                    const double ppqE = (std::max)(ppqS + 10.0, MIDI_GetPPQPosFromProjTime(take, eSec));
                    const int pitch = std::clamp(n.midi, 0, 127);
                    const int vel = std::clamp(n.velocity, 16, 127);

                    MIDI_InsertNote(take, false, false, ppqS, ppqE, 0, pitch, vel, &noSort);
                    ++rep.notes;

                    // 写入 REAPER 原生 NOTE 记号（精准指定大谱表左右手分谱 staff 1/2、倚音、指法）
                    std::string noteMeta;
                    if (isGrand) {
                        noteMeta += (n.hand == Hand::LH) ? " staff 2" : " staff 1";
                    }
                    if (n.isGrace) {
                        noteMeta += " ornament gracenote";
                    }
                    if (n.anchorFinger >= 1 && n.anchorFinger <= 5) {
                        noteMeta += " text " + std::to_string(n.anchorFinger);
                    }
                    if (!noteMeta.empty()) {
                        char hdr[32] = {};
                        std::snprintf(hdr, sizeof(hdr), "NOTE 0 %d", pitch);
                        InsertNotationEvt(take, ppqS, std::string(hdr) + noteMeta);
                        ++rep.notationEvents;
                    }

                    // 写入标准 MIDI 歌词 Meta (type = 5)，REAPER 原生乐谱视图自动排在音符下方
                    if (!n.lyric.empty() && MIDI_InsertTextSysexEvt) {
                        MIDI_InsertTextSysexEvt(take, false, false, ppqS, 5, n.lyric.c_str(), static_cast<int>(n.lyric.size()));
                    }
                }

                // 在首条乐器轨写入原生力度记号与和弦文本（直接在 REAPER 乐谱页显示）
                const bool isPrimaryTrack = (doc.primaryPianoPartIdx >= 0)
                                                ? (static_cast<int>(pIdx) == doc.primaryPianoPartIdx)
                                                : (pIdx == 0);
                if (isPrimaryTrack) {
                    for (const auto& dy : doc.dynamics) {
                        if (dy.text.empty()) continue;
                        const double ppq = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(dy.tick));
                        InsertNotationEvt(take, ppq, "TRAC dynamic " + QuoteNotationToken(dy.text));
                        ++rep.notationEvents;
                    }
                }
                if (pIdx == 0 && !doc.chordSymbols.empty()) {
                    for (const auto& ch : doc.chordSymbols) {
                        if (ch.symbol.empty()) continue;
                        const double ppq = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(ch.tick));
                        InsertNotationEvt(take, ppq, "TRAC text " + QuoteNotationToken(ch.symbol));
                        ++rep.notationEvents;
                    }
                }

                // 写入 CC64 延音踏板（REAPER 原生乐谱视图自动识别为 Ped. / * 踏板记号）
                if (opt.importSustainPedal && !pt.pedals.empty() && MIDI_InsertCC) {
                    for (const auto& ped : pt.pedals) {
                        const double ppqOn = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(ped.startTick));
                        const double ppqOff = MIDI_GetPPQPosFromProjTime(take, tickToProjSec(ped.endTick));
                        MIDI_InsertCC(take, false, false, ppqOn, 0xB0, 0, 64, 127);
                        MIDI_InsertCC(take, false, false, (std::max)(ppqOn + 5.0, ppqOff), 0xB0, 0, 64, 0);
                        rep.pedalEvents += 2;
                    }
                }

                if (MIDI_Sort) MIDI_Sort(take);
                rep.createdMidiItems.push_back(item);
                ++rep.midiTracks;
            }
        }

        if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
        if (UpdateArrange) UpdateArrange();
        if (UpdateTimeline) UpdateTimeline();
        ProjectContext::RefreshNow();

        if (rep.chords > 0) {
            EventBus::Publish("chord_track.refresh", {
                {"source", "score-sync"},
                {"song", doc.title},
                {"first_chord", firstChordLabel},
                {"chord_count", std::to_string(rep.chords)},
            });
            if (opt.openChordWorkbench) {
                EventBus::Publish("chord_track.open_workbench", {
                    {"source", "score-sync"},
                    {"first_chord", firstChordLabel},
                });
            }
        }
        if (opt.syncScaleKey) {
            const int rootPc = KeyFifthsToRootPc(doc.keyFifths);
            HarmonyContext::SetKeyScale(rootPc, "major", 0x0AB5, "score-sync");
            HarmonyContext::SetFollowChordTrack(false, "score-sync");
            EventBus::Publish("scale_assistant.lock_scale", {
                {"root", std::to_string(rootPc)},
                {"scale_id", "major"},
            });
        }
    }

    if (!doc.sourcePath.empty()) {
        NativeNotationVerticalHook::NotifyScoreImported(doc.sourcePath);
    }

    if (opt.openNativeNotation && !rep.createdMidiItems.empty()) {
        OpenItemsInNativeNotationView(rep.createdMidiItems, true, opt.autoPlayAfterOpen);
    }
    NativeNotationVerticalHook::RequestRebuild();

    return rep;
}

// ============================================================================
// 自解释原生 REAPER 暗色导入确认弹窗（支持拖放文件直接切换解析）
// ============================================================================
struct ScoreImportDialogState {
    HWND hwnd = nullptr;
    bool clsReg = false;
    HFONT fontNorm = nullptr;
    HFONT fontBold = nullptr;
    HBRUSH brBg = nullptr;

    HWND lblHeader = nullptr;
    HWND lvSummary = nullptr;
    HWND chkTempo = nullptr;
    HWND chkMidiNotation = nullptr;
    HWND chkPedal = nullptr;
    HWND chkChords = nullptr;
    HWND chkChordWb = nullptr;
    HWND chkMarkers = nullptr;
    HWND chkLyrics = nullptr;
    HWND chkScale = nullptr;
    HWND chkOpenNotation = nullptr;
    HWND chkAutoPlay = nullptr;
    HWND chkClearOld = nullptr;
    int footerY = 0;

    std::unique_ptr<ScoreDocument> parsedDoc;
};

ScoreImportDialogState g_dlg;

void OpenScorePickerAndShowDialog();

LRESULT CALLBACK DarkLvHeaderProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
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

void PopulateDialogFromScore(const ScoreDocument& doc) {
    if (!g_dlg.hwnd || !IsWindow(g_dlg.hwnd)) return;

    const std::wstring hdr = ReaperBridge::Utf8ToWide(doc.title + "  (." + doc.sourceFormat + ")");
    if (g_dlg.lblHeader) SetWindowTextW(g_dlg.lblHeader, hdr.c_str());

    HWND lv = g_dlg.lvSummary;
    if (!lv || !IsWindow(lv)) return;
    ListView_DeleteAllItems(lv);

    const double bpm = doc.tempoPoints.empty() ? 100.0 : doc.tempoPoints.front().bpm;
    const int num = doc.measureTimelines.empty() ? 4 : doc.measureTimelines.front().timeBeats;
    const int den = doc.measureTimelines.empty() ? 4 : doc.measureTimelines.front().timeBeatType;
    char tempoBuf[128] = {};
    std::snprintf(tempoBuf, sizeof(tempoBuf), "%s · %d/%d · %.1f BPM · 共 %d 小节",
                  KeyFifthsToLabel(doc.keyFifths).c_str(), num, den, bpm, doc.MeasureCount());

    size_t totalNotes = 0;
    size_t totalLyrics = 0;
    std::string partNames;
    for (size_t i = 0; i < doc.parts.size(); ++i) {
        totalNotes += doc.parts[i].notes.size();
        for (const auto& n : doc.parts[i].notes) if (!n.lyric.empty()) ++totalLyrics;
        if (i < 4) {
            if (i > 0) partNames += "、";
            partNames += doc.parts[i].name;
            if (doc.parts[i].staffCount >= 2 || doc.parts[i].isPiano) partNames += "(大谱表)";
        }
    }
    if (doc.parts.size() > 4) partNames += "...";
    if (totalLyrics == 0 && doc.hasGuideMelody) {
        for (const auto& gn : doc.guideMelody.notes) if (!gn.lyric.empty()) ++totalLyrics;
    }

    auto addRow = [&](int row, const wchar_t* k, const std::string& v) {
        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = row;
        lvi.pszText = const_cast<wchar_t*>(k);
        ListView_InsertItem(lv, &lvi);
        std::wstring wv = ReaperBridge::Utf8ToWide(v);
        ListView_SetItemText(lv, row, 1, wv.data());
    };

    int r = 0;
    addRow(r++, L"调性 / 速度", tempoBuf);
    addRow(r++, L"声部 / 音符", std::to_string(doc.parts.size()) + " 声部 (" + partNames + ") · " + std::to_string(totalNotes) + " 音符");
    addRow(r++, L"和弦 / 标记", std::to_string(doc.chordSymbols.size()) + " 个和弦 · " + std::to_string(doc.markers.size()) + " 个段落标记");
    addRow(r++, L"歌词 / 踏板", std::to_string(totalLyrics) + " 个歌词音节 · " + std::to_string(doc.pedalIntervals.size()) + " 段延音踏板");
}

void LoadAndShowScoreDialog(const std::wstring& path);

LRESULT CALLBACK ScoreImportDlgProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            HINSTANCE hi = GetModuleHandleW(nullptr);
            const double dpi = GetDpiScale(hwnd);
            auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

            g_dlg.fontNorm = CreateFontW(-sc(13), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_dlg.fontBold = CreateFontW(-sc(14), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                         DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                         CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
            g_dlg.brBg = CreateSolidBrush(RGB(40, 41, 44));

            auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int id, int x, int y, int w, int h, DWORD ex = 0, bool bold = false) -> HWND {
                HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                         sc(x), sc(y), sc(w), sc(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
                if (c) {
                    SendMessageW(c, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_dlg.fontBold : g_dlg.fontNorm), TRUE);
                    ApplyDarkTheme(c, L"DarkMode_Explorer");
                }
                return c;
            };

            g_dlg.lblHeader = mk(L"STATIC", L"导入乐谱", SS_LEFT | SS_ENDELLIPSIS, 3001, 16, 14, 508, 22, 0, true);
            g_dlg.lvSummary = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_NOSORTHEADER, 3002, 16, 42, 508, 118, WS_EX_CLIENTEDGE);
            ListView_SetExtendedListViewStyle(g_dlg.lvSummary, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            ListView_SetBkColor(g_dlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextBkColor(g_dlg.lvSummary, RGB(30, 31, 34));
            ListView_SetTextColor(g_dlg.lvSummary, RGB(224, 226, 232));
            if (HWND hdr = ListView_GetHeader(g_dlg.lvSummary)) ApplyDarkTheme(hdr, L"DarkMode_ItemsView");
            SetWindowSubclass(g_dlg.lvSummary, DarkLvHeaderProc, 0x524D534Eu, 0);
            {
                LVCOLUMNW col{};
                col.mask = LVCF_TEXT | LVCF_WIDTH;
                col.pszText = const_cast<wchar_t*>(L"项目");
                col.cx = sc(102);
                ListView_InsertColumn(g_dlg.lvSummary, 0, &col);
                col.pszText = const_cast<wchar_t*>(L"内容");
                col.cx = sc(390);
                ListView_InsertColumn(g_dlg.lvSummary, 1, &col);
            }

            auto mkChk = [&](const wchar_t* txt, int id, int x, int y, int w, bool checked) -> HWND {
                HWND c = mk(L"BUTTON", txt, BS_AUTOCHECKBOX | WS_TABSTOP, id, x, y, w, 22);
                SendMessageW(c, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
                return c;
            };

            g_dlg.chkTempo        = mkChk(L"速度与拍号", 3101, 18, 174, 236, true);
            g_dlg.chkMidiNotation = mkChk(L"MIDI 与乐谱记号", 3102, 268, 174, 256, true);
            g_dlg.chkChords       = mkChk(L"和弦轨道", 3103, 18, 200, 236, true);
            g_dlg.chkPedal        = mkChk(L"延音踏板", 3104, 268, 200, 256, true);
            g_dlg.chkMarkers      = mkChk(L"段落标记", 3105, 18, 226, 236, true);
            g_dlg.chkLyrics       = mkChk(L"歌词轨道", 3106, 268, 226, 256, true);
            g_dlg.chkOpenNotation = mkChk(L"打开乐谱视图", 3107, 18, 252, 236, true);
            g_dlg.chkAutoPlay     = mkChk(L"导入后自动播放", 3108, 268, 252, 256, false);
            g_dlg.chkScale        = mkChk(L"同步音阶调性", 3109, 18, 278, 236, true);
            g_dlg.chkChordWb      = mkChk(L"打开和弦工作台", 3110, 268, 278, 256, false);
            g_dlg.chkClearOld     = mkChk(L"清空现有标记、速度与和弦", 3111, 18, 308, 496, false);

            g_dlg.footerY = sc(340);
            mk(L"BUTTON", L"选择文件...", BS_PUSHBUTTON | WS_TABSTOP, 3201, 16, 352, 104, 28);
            mk(L"BUTTON", L"导入", BS_DEFPUSHBUTTON | WS_TABSTOP, 3202, 342, 352, 88, 28, 0, true);
            mk(L"BUTTON", L"取消", BS_PUSHBUTTON | WS_TABSTOP, 3203, 438, 352, 86, 28);

            DragAcceptFiles(hwnd, TRUE);
            return 0;
        }
        case WM_DROPFILES: {
            HDROP hDrop = reinterpret_cast<HDROP>(wp);
            wchar_t pathBuf[MAX_PATH * 4] = {};
            if (DragQueryFileW(hDrop, 0, pathBuf, static_cast<UINT>(std::size(pathBuf))) > 0) {
                LoadAndShowScoreDialog(pathBuf);
            }
            DragFinish(hDrop);
            return 0;
        }
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wp);
            SetTextColor(dc, RGB(224, 226, 232));
            SetBkColor(dc, RGB(40, 41, 44));
            return reinterpret_cast<LRESULT>(g_dlg.brBg);
        }
        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wp);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_dlg.brBg);
            return 1;
        }
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_dlg.brBg);
            if (g_dlg.footerY > 0) {
                HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 62, 68));
                HGDIOBJ oldP = SelectObject(dc, pen);
                MoveToEx(dc, 14, g_dlg.footerY, nullptr);
                LineTo(dc, rc.right - 14, g_dlg.footerY);
                SelectObject(dc, oldP);
                DeleteObject(pen);
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_COMMAND: {
            const int id = LOWORD(wp);
            if (id == 3201) {
                OpenScorePickerAndShowDialog();
                return 0;
            }
            if (id == 3202 && g_dlg.parsedDoc && !g_dlg.parsedDoc->Empty()) {
                ScoreImportOptions opt;
                opt.importTempoAndTimeSig = (SendMessageW(g_dlg.chkTempo, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importMidiAndNotation = (SendMessageW(g_dlg.chkMidiNotation, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importSustainPedal = (SendMessageW(g_dlg.chkPedal, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importChords = (SendMessageW(g_dlg.chkChords, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.openChordWorkbench = (SendMessageW(g_dlg.chkChordWb, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importMarkers = (SendMessageW(g_dlg.chkMarkers, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.importLyricsTrack = (SendMessageW(g_dlg.chkLyrics, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.syncScaleKey = (SendMessageW(g_dlg.chkScale, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.openNativeNotation = (SendMessageW(g_dlg.chkOpenNotation, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.autoPlayAfterOpen = (SendMessageW(g_dlg.chkAutoPlay, BM_GETCHECK, 0, 0) == BST_CHECKED);
                opt.clearExistingMarkersAndTempo = (SendMessageW(g_dlg.chkClearOld, BM_GETCHECK, 0, 0) == BST_CHECKED);

                ShowWindow(hwnd, SW_HIDE);
                ExecuteImportScoreIntoReaper(*g_dlg.parsedDoc, opt);
                return 0;
            }
            if (id == 3203) {
                ShowWindow(hwnd, SW_HIDE);
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        case WM_DESTROY:
            if (g_dlg.fontNorm) { DeleteObject(g_dlg.fontNorm); g_dlg.fontNorm = nullptr; }
            if (g_dlg.fontBold) { DeleteObject(g_dlg.fontBold); g_dlg.fontBold = nullptr; }
            if (g_dlg.brBg) { DeleteObject(g_dlg.brBg); g_dlg.brBg = nullptr; }
            g_dlg.hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void LoadAndShowScoreDialog(const std::wstring& path) {
    auto parsed = std::make_unique<ScoreDocument>();
    std::string err;
    if (!ParseScoreFile(path, *parsed, err)) {
        if (ShowMessageBox) ShowMessageBox(err.c_str(), "乐谱解析失败", 0);
        return;
    }
    const size_t slash = path.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        StateStore::SetString("score_last_dir", ReaperBridge::WideToUtf8(path.substr(0, slash)), true);
    }
    // 趁用户浏览导入确认弹窗时静默预热 MuseScore 4 出版级缓存，点击「导入」即可复用在途结果
    MuseScoreBackend::PrewarmFile(path);
    g_dlg.parsedDoc = std::move(parsed);

    if (!g_dlg.hwnd || !IsWindow(g_dlg.hwnd)) {
        HINSTANCE hi = GetModuleHandleW(nullptr);
        if (!g_dlg.clsReg) {
            WNDCLASSEXW wc{};
            wc.cbSize = sizeof(wc);
            wc.lpfnWndProc = ScoreImportDlgProc;
            wc.hInstance = hi;
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            wc.hIcon = ResolveAppIcon(false);
            wc.hIconSm = ResolveAppIcon(true);
            wc.lpszClassName = L"RMF_ScoreNativeImportDlg";
            if (RegisterClassExW(&wc)) g_dlg.clsReg = true;
        }
        HWND owner = ReaperBridge::MainHwnd();
        const double dpi = GetDpiScale(owner);
        RECT rc{0, 0, static_cast<LONG>(std::lround(540.0 * dpi)), static_cast<LONG>(std::lround(394.0 * dpi))};
        AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
        g_dlg.hwnd = CreateWindowExW(
            0, L"RMF_ScoreNativeImportDlg", L"导入乐谱",
            WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top,
            owner, nullptr, hi, nullptr);
        if (g_dlg.hwnd) ApplyDarkTitleBar(g_dlg.hwnd);
    }

    if (g_dlg.hwnd) {
        PopulateDialogFromScore(*g_dlg.parsedDoc);
        ShowWindow(g_dlg.hwnd, SW_SHOW);
        SetForegroundWindow(g_dlg.hwnd);
    }
}

void OpenScorePickerAndShowDialog() {
    const std::wstring initDir = ReaperBridge::Utf8ToWide(StateStore::GetString("score_last_dir"));
    wchar_t buf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (g_dlg.hwnd && IsWindowVisible(g_dlg.hwnd)) ? g_dlg.hwnd : ReaperBridge::MainHwnd();
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    if (!initDir.empty()) ofn.lpstrInitialDir = initDir.c_str();
    ofn.lpstrFilter =
        L"乐谱文件 (*.mscz; *.mscx; *.musicxml; *.xml; *.mxl)\0*.mscz;*.mscx;*.musicxml;*.xml;*.mxl\0"
        L"MuseScore (*.mscz; *.mscx)\0*.mscz;*.mscx\0"
        L"MusicXML (*.musicxml; *.xml; *.mxl)\0*.musicxml;*.xml;*.mxl\0"
        L"所有文件 (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrTitle = L"导入乐谱";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    LoadAndShowScoreDialog(buf);
}

// ============================================================================
// Mod 类与自注册（零常驻定时器、零自绘窗口、100% REAPER 原生乐谱视图）
// ============================================================================
class ScoreSyncMod final : public IMod {
public:
    const char* Id() const noexcept override { return "score-sync"; }
    const char* DisplayName() const noexcept override { return "多轨垂直乐谱"; }
    ModDomain Domain() const noexcept override { return ModDomain::Orchestration; }
    int Priority() const noexcept override { return 34; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        NativeNotationVerticalHook::SetImportCallback([]() { OpenScorePickerAndShowDialog(); });
        NativeNotationVerticalHook::Initialize();

        auto regBoth = [&](const std::string& idMain,
                           const std::string& idMidi,
                           const std::string& desc,
                           std::function<void()> cb,
                           const std::string& menuLabel,
                           std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(ModDomain::Orchestration, idMain, desc, cb, menuLabel, "🎼  多轨乐谱", 0, toggle) > 0) {
                ++actions;
            }
            if (CommandRegistry::Register(ModDomain::Orchestration, idMidi, desc, cb, "", "", 32060, toggle) > 0) {
                ++actions;
            }
        };

        regBoth(
            "RMF_SCORE_VERTICAL_TOGGLE",
            "RMF_SCORE_MIDI_VERTICAL_TOGGLE",
            "RMF：多轨垂直乐谱视图",
            []() { NativeNotationVerticalHook::SetEnabled(!NativeNotationVerticalHook::IsEnabled()); },
            "📄  垂直总谱视图",
            []() -> int { return NativeNotationVerticalHook::IsEnabled() ? 1 : 0; });

        regBoth(
            "RMF_SCORE_IMPORT_NATIVE",
            "RMF_SCORE_MIDI_IMPORT_NATIVE",
            "RMF：导入 MuseScore / MusicXML 乐谱",
            []() { OpenScorePickerAndShowDialog(); },
            "📂  导入 MuseScore / MusicXML...");

        regBoth(
            "RMF_SCORE_LINK_SOURCE",
            "RMF_SCORE_MIDI_LINK_SOURCE",
            "RMF：关联原谱（出版级视图）",
            []() { NativeNotationVerticalHook::PickAndLinkSourceScoreFile(); },
            "📎  关联原谱...");

        regBoth(
            "RMF_SCORE_RERENDER_MIDI",
            "RMF_SCORE_MIDI_RERENDER_MIDI",
            "RMF：从当前轨道重排出版级总谱",
            []() { NativeNotationVerticalHook::RerenderFromReaperMidi(true); },
            "🎹  从当前轨道重排");

        regBoth(
            "RMF_SCORE_OPEN_NATIVE_NOTATION",
            "RMF_SCORE_MIDI_OPEN_NATIVE_NOTATION",
            "RMF：打开乐谱视图",
            []() { OpenItemsInNativeNotationView({}, false, false); },
            "🎼  打开乐谱视图");

        regBoth(
            "RMF_SCORE_NATIVE_PLAY_TOGGLE",
            "RMF_SCORE_MIDI_NATIVE_PLAY_TOGGLE",
            "RMF：乐谱播放 / 暂停",
            []() {
                if (MIDIEditor_GetActive && MIDIEditor_OnCommand) {
                    if (HWND ed = MIDIEditor_GetActive(); ed && IsWindow(ed)) {
                        NativeNotationVerticalHook::AllowNextNotationOpen(1000);
                        MIDIEditor_OnCommand(ed, kMidiCmdModeNotation);
                    }
                }
                if (Main_OnCommandEx) Main_OnCommandEx(kMainCmdPlayStop, 0, nullptr);
            },
            "⏯️  乐谱播放 / 暂停");

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "多轨垂直乐谱",
            "",
            []() { OpenScorePickerAndShowDialog(); },
            "导入...",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native Notation Editor vertical multi-track score hook + MuseScore/MusicXML importer";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool en = IsEnabledInState(state);
        if (!en && g_dlg.hwnd && IsWindow(g_dlg.hwnd)) {
            ShowWindow(g_dlg.hwnd, SW_HIDE);
        }
        if (!en && NativeNotationVerticalHook::IsEnabled()) {
            NativeNotationVerticalHook::SetEnabled(false);
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        NativeNotationVerticalHook::Shutdown(isProcessTerminating);
        if (!isProcessTerminating && g_dlg.hwnd && IsWindow(g_dlg.hwnd)) {
            DestroyWindow(g_dlg.hwnd);
            g_dlg.hwnd = nullptr;
        }
        g_dlg.parsedDoc.reset();
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ScoreSyncMod)
