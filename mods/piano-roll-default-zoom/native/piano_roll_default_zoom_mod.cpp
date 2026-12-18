#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_set>

namespace rmf::mods {
namespace {

constexpr int kMidiCmdZoomInVert = 40111; // View: Zoom in vertically
constexpr int kMaxZoomSteps = 16;
constexpr int kMaxEmptyNonNoteEvts = 16;
constexpr size_t kEmptyChunkBufBytes = 16384;

std::atomic<bool> g_enabled{true};
std::mutex g_seenMutex;
std::unordered_set<std::string> g_seenTakes;

UINT QueryWindowDpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd && IsWindow(hwnd)) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 72 && dpi <= 480) return dpi;
    }
    return 96;
}

std::string MakeTakeKey(MediaItem_Take* take) {
    if (!take) return {};
    if (GetSetMediaItemTakeInfo_String) {
        char guid[128] = {};
        if (GetSetMediaItemTakeInfo_String(take, "GUID", guid, false) && guid[0] != '\0') {
            return std::string(guid);
        }
    }
    char ptrBuf[32] = {};
    std::snprintf(ptrBuf, sizeof(ptrBuf), "ptr:%p", static_cast<const void*>(take));
    return std::string(ptrBuf);
}

// 仅用于空白 MIDI Item（约几百字节）；返回 CFGEDITVIEW 第 4 字段 row_height（像素），缺失返回 0
int ReadMidiItemRowHeight(MediaItem* item) {
    if (!item || !GetItemStateChunk) return 0;
    std::string chunk(kEmptyChunkBufBytes, '\0');
    if (!GetItemStateChunk(item, chunk.data(), static_cast<int>(chunk.size()), true)) {
        return 0;
    }
    const char* p = chunk.c_str();
    while ((p = std::strstr(p, "CFGEDITVIEW ")) != nullptr) {
        const bool atLineStart = (p == chunk.c_str() || p[-1] == '\n' || p[-1] == '\r' || p[-1] == ' ' || p[-1] == '\t');
        if (atLineStart) {
            int rowH = 0;
            if (std::sscanf(p, "CFGEDITVIEW %*s %*s %*d %d", &rowH) == 1 && rowH > 0) {
                return rowH;
            }
        }
        p += 12;
    }
    return 0;
}

void ApplyDefaultZoomIfNeeded() {
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (!MIDIEditor_OnCommand || !TakeIsMIDI || !MIDI_CountEvts) return;

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode != MidiViewMode::PianoRoll) return;
    if (!ms.editorHwnd || !IsWindow(ms.editorHwnd) || !ms.activeTake || !ms.activeItem) return;
    if (!TakeIsMIDI(ms.activeTake)) return;

    const std::string key = MakeTakeKey(ms.activeTake);
    if (key.empty()) return;
    {
        std::lock_guard<std::mutex> lock(g_seenMutex);
        if (g_seenTakes.find(key) != g_seenTakes.end()) return;
        if (g_seenTakes.size() > 4096) g_seenTakes.clear();
        g_seenTakes.insert(key);
    }

    // 仅处理新建空白单片段 MIDI Item，避免覆盖已有音符或用户手动调整过的缩放
    if (CountTakes && CountTakes(ms.activeItem) != 1) return;
    int noteCnt = 0;
    int ccCnt = 0;
    int sysexCnt = 0;
    MIDI_CountEvts(ms.activeTake, &noteCnt, &ccCnt, &sysexCnt);
    if (noteCnt > 0 || (ccCnt + sysexCnt) > kMaxEmptyNonNoteEvts) return;

    const UINT dpi = QueryWindowDpi(ms.editorHwnd);
    int targetRowH = std::clamp(MulDiv(22, static_cast<int>(dpi), 96), 20, 44);
    if (ms.midiViewHwnd && IsWindow(ms.midiViewHwnd)) {
        RECT rc{};
        if (GetClientRect(ms.midiViewHwnd, &rc)) {
            const int viewH = static_cast<int>(rc.bottom - rc.top);
            if (viewH > 0 && viewH < 480) {
                targetRowH = (std::min)(targetRowH, (std::max)(16, viewH / 20));
            }
        }
    }

    const int initialRowH = ReadMidiItemRowHeight(ms.activeItem);
    if (initialRowH >= targetRowH) return;

    const int fallbackSteps = (dpi >= 168) ? 7 : ((dpi >= 120) ? 5 : 3);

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

    if (initialRowH <= 0) {
        for (int i = 0; i < fallbackSteps; ++i) {
            MIDIEditor_OnCommand(ms.editorHwnd, kMidiCmdZoomInVert);
        }
        return;
    }

    int curRowH = initialRowH;
    for (int step = 0; step < kMaxZoomSteps; ++step) {
        MIDIEditor_OnCommand(ms.editorHwnd, kMidiCmdZoomInVert);
        const int nextRowH = ReadMidiItemRowHeight(ms.activeItem);
        if (nextRowH >= targetRowH) break;
        if (step == 0 && nextRowH <= initialRowH) {
            // 若 REAPER 未在编辑器打开期间实时刷新 Chunk，则按 DPI 补足保守步数
            for (int extra = 1; extra < fallbackSteps; ++extra) {
                MIDIEditor_OnCommand(ms.editorHwnd, kMidiCmdZoomInVert);
            }
            break;
        }
        if (nextRowH <= curRowH) break;
        curRowH = nextRowH;
    }
}

class PianoRollDefaultZoomMod final : public IMod {
public:
    const char* Id() const noexcept override { return "piano-roll-default-zoom"; }
    const char* DisplayName() const noexcept override { return "新建钢琴卷帘默认缩放"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 40; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        g_enabled.store(StateStore::GetBool("mod_piano_roll_default_zoom_enabled", true), std::memory_order_release);

        int actions = 0;
        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_PR_DEFAULT_ZOOM_TOGGLE",
                "RMF：新建钢琴卷帘自动垂直缩放",
                []() {
                    const bool next = !StateStore::GetBool("mod_piano_roll_default_zoom_enabled", true);
                    StateStore::SetBool("mod_piano_roll_default_zoom_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🔍  新建钢琴卷帘自动缩放",
                "🎹  钢琴卷帘",
                0,
                []() -> int { return g_enabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        auto schedule = [](const EventPayload&) {
            ReaperBridge::PostUiTask([]() { ApplyDefaultZoomIfNeeded(); });
        };
        editorEvtToken_ = EventBus::Subscribe("midi_editor.changed", schedule);
        modeEvtToken_ = EventBus::Subscribe("midi_editor.mode_changed", schedule);

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "新建钢琴卷帘缩放",
            "",
            []() {
                const bool next = !StateStore::GetBool("mod_piano_roll_default_zoom_enabled", true);
                StateStore::SetBool("mod_piano_roll_default_zoom_enabled", next, true);
                StateStore::NotifyListeners();
            },
            "切换开关",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "DPI-aware default vertical zoom for newly opened empty MIDI items";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_enabled.store(state.GetBool("mod_piano_roll_default_zoom_enabled", true), std::memory_order_release);
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (editorEvtToken_) {
            EventBus::Unsubscribe(editorEvtToken_);
            editorEvtToken_ = 0;
        }
        if (modeEvtToken_) {
            EventBus::Unsubscribe(modeEvtToken_);
            modeEvtToken_ = 0;
        }
        std::lock_guard<std::mutex> lock(g_seenMutex);
        g_seenTakes.clear();
    }

private:
    EventBus::Token editorEvtToken_ = 0;
    EventBus::Token modeEvtToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::PianoRollDefaultZoomMod)
