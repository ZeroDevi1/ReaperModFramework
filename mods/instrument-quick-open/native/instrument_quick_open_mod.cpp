#include "rmf/mod_api.h"

#include <cctype>
#include <cstring>
#include <set>
#include <string>
#include <vector>

namespace rmf::mods {
namespace {

struct InstrumentSlot {
    MediaTrack* track = nullptr;
    int fxIndex = -1;
    std::string fxName;
    std::string trackName;
    std::string routeHint; // "", "MIDI Send", "父文件夹轨"
};

bool g_modEnabled = true;
bool g_singleFocusMode = true; // 切换轨道打开新音源时，自动关闭上一轨通过本功能打开的旧音源浮窗
MediaTrack* g_lastAutoTrack = nullptr;
int g_lastAutoFx = -1;
GUID g_lastAutoGuid{};

void RememberInstrument(MediaTrack* track, int index) {
    const GUID* guid = TrackFX_GetFXGUID ? TrackFX_GetFXGUID(track, index) : nullptr;
    g_lastAutoTrack = guid ? track : nullptr;
    g_lastAutoFx = guid ? index : -1;
    if (guid) g_lastAutoGuid = *guid;
}

// 工具栏会连续查询主窗口和 MIDI 动作的勾选状态。只缓存发现结果，浮窗状态始终实时读取。
struct InstrumentQuery {
    MediaTrack* target = nullptr;
    uint64_t version = 0;
    uint64_t routingVersion = 0;
    ULONGLONG checkedAt = 0;
    int fxCount = 0;
    std::vector<InstrumentSlot> slots;
};
InstrumentQuery g_queries[2];

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

bool StartsWithCaseInsensitive(const std::string& s, const char* prefix) {
    const size_t n = std::strlen(prefix);
    if (s.size() < n) return false;
    for (size_t i = 0; i < n; ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) {
            return false;
        }
    }
    return true;
}

bool ContainsCaseInsensitive(const std::string& s, const char* needle) {
    const size_t n = std::strlen(needle);
    if (n == 0 || s.size() < n) return false;
    for (size_t i = 0; i + n <= s.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < n; ++j) {
            if (std::tolower(static_cast<unsigned char>(s[i + j])) != std::tolower(static_cast<unsigned char>(needle[j]))) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

std::string GetTrackDisplayName(MediaTrack* tr) {
    if (!tr || !GetSetMediaTrackInfo_String) return "未命名轨道";
    char buf[256] = {};
    if (GetSetMediaTrackInfo_String(tr, "P_NAME", buf, false) && buf[0] != '\0') {
        return buf;
    }
    return "未命名轨道";
}

// 严格剔除 MIDI 工具与效果器，只保留真正的乐器音源插件
bool IsExcludedNonInstrument(const std::string& fxName) {
    if (ContainsCaseInsensitive(fxName, "ReaControlMIDI")) return true;
    if (ContainsCaseInsensitive(fxName, "RMF Sparse CC")) return true;
    if (ContainsCaseInsensitive(fxName, "RMF_SparseCC")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaEQ")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaComp")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaLimit")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaGate")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaDelay")) return true;
    if (ContainsCaseInsensitive(fxName, "ReaVerb")) return true;
    return false;
}

bool IsInstrumentFx(MediaTrack* tr, int fxIndex, int primaryInstIdx, std::string& outName) {
    outName.clear();
    if (!tr || fxIndex < 0 || !TrackFX_GetFXName) return false;
    char nm[256] = {};
    if (!TrackFX_GetFXName(tr, fxIndex, nm, static_cast<int>(sizeof(nm)))) return false;
    outName = nm;
    if (IsExcludedNonInstrument(outName)) return false;

    if (fxIndex == primaryInstIdx) return true;
    if (StartsWithCaseInsensitive(outName, "VSTi:") ||
        StartsWithCaseInsensitive(outName, "VST3i:") ||
        StartsWithCaseInsensitive(outName, "AUi:") ||
        StartsWithCaseInsensitive(outName, "CLAPi:") ||
        StartsWithCaseInsensitive(outName, "LV2i:") ||
        StartsWithCaseInsensitive(outName, "DXi:") ||
        ContainsCaseInsensitive(outName, "ReaSynth") ||
        ContainsCaseInsensitive(outName, "ReaSamplOmatic")) {
        return true;
    }
    return false;
}

void CollectTrackInstruments(MediaTrack* tr, const char* routeHint, std::vector<InstrumentSlot>& out) {
    if (!tr || !TrackFX_GetCount) return;
    const int primaryInst = TrackFX_GetInstrument ? TrackFX_GetInstrument(tr) : -1;
    const int cnt = TrackFX_GetCount(tr);
    const std::string trName = GetTrackDisplayName(tr);
    for (int i = 0; i < cnt; ++i) {
        std::string fxName;
        if (IsInstrumentFx(tr, i, primaryInst, fxName)) {
            out.push_back(InstrumentSlot{tr, i, std::move(fxName), trName, routeHint ? routeHint : ""});
        }
    }
}

// 解析当前应操作的轨道：钢琴卷帘触发或处于前台时优先追踪当前编辑 MIDI Take 所在轨
MediaTrack* ResolveActiveTargetTrack(bool fromMidiEditor, HWND activeMidi) {
    HWND fg = GetForegroundWindow();
    const bool midiIsContext = fromMidiEditor ||
                               (activeMidi && fg && (fg == activeMidi || IsChild(activeMidi, fg)));
    if (midiIsContext) {
        if (activeMidi && MIDIEditor_GetTake && GetMediaItemTake_Track) {
            if (MediaItem_Take* take = MIDIEditor_GetTake(activeMidi)) {
                if (MediaTrack* tr = GetMediaItemTake_Track(take)) {
                    return tr;
                }
            }
        }
    }
    if (GetSelectedTrack) {
        if (MediaTrack* tr = GetSelectedTrack(nullptr, 0)) {
            return tr;
        }
    }
    if (GetLastTouchedTrack) {
        return GetLastTouchedTrack();
    }
    return nullptr;
}

// 多级路由发现：本轨 -> MIDI Send 目标轨（适配 Kontakt 多轨模板） -> 父文件夹轨
std::vector<InstrumentSlot> DiscoverInstrumentsForTrack(MediaTrack* startTrack) {
    std::vector<InstrumentSlot> found;
    if (!startTrack) return found;

    // 1. 直接查找本轨音源
    CollectTrackInstruments(startTrack, "", found);
    if (!found.empty()) return found;

    // 2. 沿 MIDI Send 查找目标音源轨（跳过音频纯 Send：I_MIDIFLAGS == 31 表示不发 MIDI）
    std::set<MediaTrack*> visited;
    visited.insert(startTrack);
    if (GetTrackNumSends && GetTrackSendInfo_Value && GetSetTrackSendInfo) {
        const int sendCount = GetTrackNumSends(startTrack, 0);
        for (int s = 0; s < sendCount; ++s) {
            const int midiFlags = static_cast<int>(GetTrackSendInfo_Value(startTrack, 0, s, "I_MIDIFLAGS"));
            if ((midiFlags & 0x1F) == 31) continue; // MIDI 发送已关闭
            auto* dest = reinterpret_cast<MediaTrack*>(GetSetTrackSendInfo(startTrack, 0, s, "P_DESTTRACK", nullptr));
            if (!dest || !visited.insert(dest).second) continue;
            CollectTrackInstruments(dest, "MIDI Send", found);
        }
        if (!found.empty()) return found;
    }

    // 3. 沿父文件夹轨向上查找
    if (GetParentTrack) {
        MediaTrack* p = GetParentTrack(startTrack);
        for (int depth = 0; p && depth < 8; ++depth, p = GetParentTrack(p)) {
            if (!visited.insert(p).second) break;
            CollectTrackInstruments(p, "父文件夹轨", found);
            if (!found.empty()) return found;
        }
    }
    return found;
}

bool ValidateTrackExists(MediaTrack* target) {
    if (!target || !CountTracks || !GetTrack) return false;
    const int n = CountTracks(nullptr);
    for (int i = 0; i < n; ++i) {
        if (GetTrack(nullptr, i) == target) return true;
    }
    return false;
}

void CloseLastAutoOpenedIfDifferent(MediaTrack* newTrack, int newFx) {
    if (!g_singleFocusMode || !g_lastAutoTrack || g_lastAutoFx < 0) return;
    if (!ValidateTrackExists(g_lastAutoTrack) || !TrackFX_GetCount || !TrackFX_Show || !TrackFX_GetFloatingWindow) {
        g_lastAutoTrack = nullptr;
        g_lastAutoFx = -1;
        return;
    }
    // 重排后同一索引可能指向另一插件，只关闭原先打开的实例。
    const int count = TrackFX_GetCount(g_lastAutoTrack);
    for (int i = 0; i < count && TrackFX_GetFXGUID; ++i) {
        const GUID* guid = TrackFX_GetFXGUID(g_lastAutoTrack, i);
        if (!guid || !IsEqualGUID(*guid, g_lastAutoGuid)) continue;
        if (g_lastAutoTrack == newTrack && i == newFx) return;
        if (TrackFX_GetFloatingWindow(g_lastAutoTrack, i)) TrackFX_Show(g_lastAutoTrack, i, 2);
        break;
    }
    g_lastAutoTrack = nullptr;
    g_lastAutoFx = -1;
}

void OpenOrRaiseInstrument(MediaTrack* tr, int fxIdx) {
    if (!tr || fxIdx < 0 || !TrackFX_Show) return;
    CloseLastAutoOpenedIfDifferent(tr, fxIdx);
    TrackFX_Show(tr, fxIdx, 3); // 3 = show floating window
    if (TrackFX_GetFloatingWindow) {
        if (HWND fw = TrackFX_GetFloatingWindow(tr, fxIdx)) {
            if (IsIconic(fw)) ShowWindow(fw, SW_RESTORE);
            SetForegroundWindow(fw);
        }
    }
    RememberInstrument(tr, fxIdx);
}

void ToggleSingleInstrument(const InstrumentSlot& slot, HWND returnFocusHwnd) {
    if (!slot.track || slot.fxIndex < 0 || !TrackFX_Show || !TrackFX_GetFloatingWindow) return;
    HWND fw = TrackFX_GetFloatingWindow(slot.track, slot.fxIndex);
    if (!fw) {
        OpenOrRaiseInstrument(slot.track, slot.fxIndex);
        return;
    }

    // 若浮窗已打开但被遮挡在后台，优先置顶；若已在前台则关闭并把焦点还给主界面/钢琴卷帘
    HWND fg = GetForegroundWindow();
    const bool isAlreadyFront = (fg == fw) || (fg && IsChild(fw, fg)) || (GetAncestor(fg, GA_ROOTOWNER) == fw);
    if (isAlreadyFront) {
        TrackFX_Show(slot.track, slot.fxIndex, 2); // 2 = hide floating window
        if (g_lastAutoTrack == slot.track && g_lastAutoFx == slot.fxIndex) {
            g_lastAutoTrack = nullptr;
            g_lastAutoFx = -1;
        }
        if (returnFocusHwnd && IsWindow(returnFocusHwnd)) {
            SetForegroundWindow(returnFocusHwnd);
        }
    } else {
        if (IsIconic(fw)) ShowWindow(fw, SW_RESTORE);
        SetForegroundWindow(fw);
        RememberInstrument(slot.track, slot.fxIndex);
    }
}

void AppendMenuTextW(HMENU menu, UINT flags, UINT_PTR id, const std::string& utf8) {
    const std::wstring w = Utf8ToWide(utf8);
    AppendMenuW(menu, flags, id, w.c_str());
}

void ShowMultiInstrumentMenu(
    MediaTrack* targetTrack,
    const std::vector<InstrumentSlot>& slots,
    HWND ownerHwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    for (size_t i = 0; i < slots.size() && i < 32; ++i) {
        const auto& s = slots[i];
        const bool isOpen = TrackFX_GetFloatingWindow && (TrackFX_GetFloatingWindow(s.track, s.fxIndex) != nullptr);
        std::string label = "🎹  " + s.fxName;
        if (!s.routeHint.empty()) {
            label += "  [" + s.routeHint + ": " + s.trackName + "]";
        }
        AppendMenuTextW(menu, MF_STRING | (isOpen ? MF_CHECKED : 0), 1000 + i, label);
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuTextW(menu, MF_STRING, 2001, "🎹  全部打开");
    AppendMenuTextW(menu, MF_STRING, 2002, "❌  全部关闭");
    if (targetTrack) {
        AppendMenuTextW(menu, MF_STRING, 2003, "⚙️  FX 链");
    }

    POINT pt = {};
    GetCursorPos(&pt);
    HWND host = (ownerHwnd && IsWindow(ownerHwnd)) ? ownerHwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
    NativeUi::PreparePopup(host, menu);
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_LEFTBUTTON | TPM_RIGHTBUTTON | TPM_NONOTIFY,
        pt.x, pt.y, 0, host, nullptr));
    DestroyMenu(menu);

    if (cmd >= 1000 && cmd < 1000 + slots.size()) {
        ToggleSingleInstrument(slots[cmd - 1000], host);
    } else if (cmd == 2001 && TrackFX_Show) {
        for (const auto& s : slots) TrackFX_Show(s.track, s.fxIndex, 3);
    } else if (cmd == 2002 && TrackFX_Show) {
        for (const auto& s : slots) TrackFX_Show(s.track, s.fxIndex, 2);
    } else if (cmd == 2003 && targetTrack && TrackFX_Show) {
        TrackFX_Show(targetTrack, 0, 1);
    }
}

void ShowNoInstrumentMenu(MediaTrack* targetTrack, HWND ownerHwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    AppendMenuTextW(menu, MF_STRING, 3001, "➕  添加音源...");
    if (targetTrack) {
        AppendMenuTextW(menu, MF_STRING, 3002, "⚙️  FX 链");
    }

    std::vector<InstrumentSlot> projInsts;
    if (CountTracks && GetTrack) {
        const int tc = CountTracks(nullptr);
        for (int i = 0; i < tc && projInsts.size() < 24; ++i) {
            MediaTrack* tr = GetTrack(nullptr, i);
            if (!tr || tr == targetTrack) continue;
            CollectTrackInstruments(tr, nullptr, projInsts);
        }
    }
    if (!projInsts.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        HMENU otherSub = CreatePopupMenu();
        for (size_t i = 0; i < projInsts.size(); ++i) {
            const auto& s = projInsts[i];
            const bool isOpen = TrackFX_GetFloatingWindow && (TrackFX_GetFloatingWindow(s.track, s.fxIndex) != nullptr);
            AppendMenuTextW(otherSub, MF_STRING | (isOpen ? MF_CHECKED : 0), 4000 + i,
                            s.trackName + "  —  " + s.fxName);
        }
        AppendMenuTextW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(otherSub), "🎹  其他轨道音源");
    }

    POINT pt = {};
    GetCursorPos(&pt);
    HWND host = (ownerHwnd && IsWindow(ownerHwnd)) ? ownerHwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
    NativeUi::PreparePopup(host, menu);
    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_LEFTBUTTON | TPM_RIGHTBUTTON | TPM_NONOTIFY,
        pt.x, pt.y, 0, host, nullptr));
    DestroyMenu(menu);

    if (cmd == 3001 && Main_OnCommandEx) {
        Main_OnCommandEx(40271, 0, nullptr); // View: Show FX browser window
    } else if (cmd == 3002 && targetTrack && TrackFX_Show) {
        TrackFX_Show(targetTrack, 0, 1);
    } else if (cmd >= 4000 && cmd < 4000 + projInsts.size()) {
        ToggleSingleInstrument(projInsts[cmd - 4000], host);
    }
}

void ExecuteSmartToggleInstrument(bool fromMidiEditor) {
    if (!g_modEnabled) return;
    HWND activeMidi = MIDIEditor_GetActive ? MIDIEditor_GetActive() : MidiEditorContext::ActiveEditorHwnd();
    HWND returnHwnd = (fromMidiEditor && activeMidi)
                          ? activeMidi
                          : (GetMainHwnd ? GetMainHwnd() : nullptr);
    MediaTrack* target = ResolveActiveTargetTrack(fromMidiEditor, activeMidi);
    if (!target) {
        ShowNoInstrumentMenu(nullptr, returnHwnd);
        return;
    }

    const auto slots = DiscoverInstrumentsForTrack(target);
    if (slots.empty()) {
        ShowNoInstrumentMenu(target, returnHwnd);
    } else if (slots.size() == 1) {
        ToggleSingleInstrument(slots[0], returnHwnd);
    } else {
        ShowMultiInstrumentMenu(target, slots, returnHwnd);
    }
}

int QueryInstrumentToggleState(bool fromMidiEditor) {
    if (!g_modEnabled || !TrackFX_GetFloatingWindow) return 0;
    const auto project = ProjectContext::Snapshot();
    const auto ms = MidiEditorContext::Snapshot();
    if (!ProjectContext::IsCurrent(project) || ms.projectVersion != project.version) {
        HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr;
        const auto live = DiscoverInstrumentsForTrack(ResolveActiveTargetTrack(fromMidiEditor, ed));
        for (const auto& slot : live)
            if (TrackFX_GetFloatingWindow(slot.track, slot.fxIndex)) return 1;
        return 0;
    }
    const HWND fg = GetForegroundWindow();
    const bool preferMidi = fromMidiEditor || (ms.editorHwnd && (fg == ms.editorHwnd || IsChild(ms.editorHwnd, fg)));
    MediaTrack* target = preferMidi ? ms.activeTrack : nullptr;
    if (!target) target = project.selectedTrackCount > 0 ? project.activeTrack :
                          (GetLastTouchedTrack ? GetLastTouchedTrack() : nullptr);
    if (!target) return 0;
    auto& query = g_queries[fromMidiEditor ? 1 : 0];
    const int count = target == project.activeTrack ? project.activeTrackFxCount :
                      (TrackFX_GetCount ? TrackFX_GetCount(target) : 0);
    const auto now = GetTickCount64();
    if (query.target != target || query.version != project.version ||
        query.routingVersion != project.routingVersion || query.fxCount != count ||
        now - query.checkedAt >= 1000) {
        query = {target, project.version, project.routingVersion, now, count, DiscoverInstrumentsForTrack(target)};
    }
    for (const auto& s : query.slots) {
        if (ValidatePtr2 && !ValidatePtr2(project.project, s.track, "MediaTrack*")) {
            query.checkedAt = 0;
            continue;
        }
        if (TrackFX_GetFloatingWindow(s.track, s.fxIndex) != nullptr) {
            return 1;
        }
    }
    return 0;
}

class InstrumentQuickOpenMod final : public IMod {
public:
    const char* Id() const noexcept override { return "instrument-quick-open"; }
    const char* DisplayName() const noexcept override { return "音源快捷开关"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 28; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_INST_TOGGLE_MAIN",
                "RMF：开关当前轨音源界面",
                []() { ExecuteSmartToggleInstrument(false); },
                "🎹  开关当前轨音源",
                "🎹  音源开关",
                0,
                []() -> int { return QueryInstrumentToggleState(false); }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_INST_TOGGLE_MIDI",
                "RMF：开关当前轨音源界面",
                []() { ExecuteSmartToggleInstrument(true); },
                "",
                "",
                32060,
                []() -> int { return QueryInstrumentToggleState(true); }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_INST_SINGLE_MODE",
                "RMF：音源独显模式",
                []() {
                    const bool next = !StateStore::GetBool("inst_single_focus_mode", true);
                    StateStore::SetBool("inst_single_focus_mode", next, true);
                    StateStore::NotifyListeners();
                },
                "🎯  音源独显模式",
                "🎹  音源开关",
                0,
                []() -> int { return g_singleFocusMode ? 1 : 0; }) > 0) {
            ++actions;
        }

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "音源快捷开关",
            "",
            []() { ExecuteSmartToggleInstrument(false); },
            "开关音源",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Official SDK smart VSTi/VST3i/CLAPi/AUi toggle + MIDI Send/Parent routing active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_modEnabled = IsEnabledInState(state);
        g_singleFocusMode = state.GetBool("inst_single_focus_mode", true);
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        for (auto& query : g_queries) query = {};
        g_lastAutoTrack = nullptr;
        g_lastAutoFx = -1;
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::InstrumentQuickOpenMod)
