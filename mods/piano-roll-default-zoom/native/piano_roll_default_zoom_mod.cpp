#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace rmf::mods {
namespace {

constexpr int kZoomInVert = 40111;
constexpr int kZoomOutVert = 40112;
constexpr int kZoomToLoop = 40726;
constexpr int kZoomToContent = 40466;
constexpr int kOpenMidiEditor = 40153;
std::atomic<bool> g_enabled{true};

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

// 仅在 REAPER 主线程响应打开事件。切换共编活动轨、刷新可见性和编辑音符均不重新适配。
struct EditorSession {
    HWND view = nullptr;
    MediaItem_Take* active = nullptr;
    std::vector<MediaItem_Take*> visible;
};
std::unordered_map<HWND, EditorSession> g_sessions;
uint64_t g_fitTimer = 0;
HWND g_pendingEditor = nullptr;

struct Bounds {
    double start = std::numeric_limits<double>::infinity();
    double end = -std::numeric_limits<double>::infinity();
    int low = 128;
    int high = -1;
};

double LoopLengthPpq(MediaItem_Take* take, MediaItem* item) {
    if (!GetMediaItemInfo_Value(item, "B_LOOPSRC") || !GetMediaItemTake_Source ||
        !GetMediaSourceLength || !MIDI_GetProjQNFromPPQPos || !TimeMap2_QNToTime) return 0;
    auto* source = GetMediaItemTake_Source(take);
    if (!source) return 0;
    bool inQn = false;
    const double length = GetMediaSourceLength(source, &inQn);
    if (!inQn || !(length > 0)) return 0;
    const double endQn = MIDI_GetProjQNFromPPQPos(take, 0) + length;
    const double ticks = MIDI_GetPPQPosFromProjTime(take, TimeMap2_QNToTime(nullptr, endQn));
    // 避免时间换算误差把恰好在 Item 末尾的下一轮首音算进音域。
    return std::round(ticks);
}

void IncludeTake(Bounds& bounds, MediaItem_Take* take) {
    if (!take || !TakeIsMIDI(take)) return;
    auto* item = GetMediaItemTake_Item(take);
    if (!item) return;
    const double start = GetMediaItemInfo_Value(item, "D_POSITION");
    const double end = start + GetMediaItemInfo_Value(item, "D_LENGTH");
    if (!std::isfinite(start) || !std::isfinite(end) || end <= start) return;
    bounds.start = std::min(bounds.start, start);
    bounds.end = std::max(bounds.end, end);

    int notes = 0, cc = 0, text = 0;
    MIDI_CountEvts(take, &notes, &cc, &text);
    if (notes == 0) return;
    constexpr double tickEpsilon = 1e-6;
    const double left = MIDI_GetPPQPosFromProjTime(take, start) + tickEpsilon;
    const double right = MIDI_GetPPQPosFromProjTime(take, end) - tickEpsilon;
    const double loop = LoopLengthPpq(take, item);
    for (int i = 0; i < notes; ++i) {
        double on, off;
        int pitch, channel, velocity;
        bool selected, muted;
        if (!MIDI_GetNote(take, i, &selected, &muted, &on, &off, &channel, &pitch, &velocity)) continue;
        // 将循环音符移到第一个可能与片段相交的周期，包含跨裁剪边界的延音。
        if (loop > 0) {
            const double shift = (std::floor((left - off) / loop) + 1) * loop;
            on += shift;
            off += shift;
        }
        if (off <= left || on >= right || pitch < 0 || pitch > 127) continue;
        bounds.low = std::min(bounds.low, pitch);
        bounds.high = std::max(bounds.high, pitch);
    }
}

// 原生 40726 按工程循环区定位并缩放，自带少量边距。临时范围不触发播放跳转。
void FitTime(HWND editor, const Bounds& bounds) {
    if (!GetSet_LoopTimeRange2 || !GetCursorPositionEx || !SetEditCurPos2) return;
    ReaProject* project = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    double loopStart, loopEnd, timeStart, timeEnd;
    GetSet_LoopTimeRange2(project, false, true, &loopStart, &loopEnd, false);
    GetSet_LoopTimeRange2(project, false, false, &timeStart, &timeEnd, false);
    const double cursor = GetCursorPositionEx(project);
    const double padding = (bounds.end - bounds.start) * 0.025;
    double left = bounds.start - padding;
    double right = bounds.end + padding;
    if (bounds.start >= 0) left = std::max(0.0, left);

    ScopedUndoBlock undo("RMF：适配钢琴卷帘视图", project, 0);
    GetSet_LoopTimeRange2(project, true, true, &left, &right, false);
    MIDIEditor_OnCommand(editor, kZoomToLoop);
    GetSet_LoopTimeRange2(project, true, true, &loopStart, &loopEnd, false);
    double currentStart, currentEnd;
    GetSet_LoopTimeRange2(project, false, false, &currentStart, &currentEnd, false);
    if (currentStart != timeStart || currentEnd != timeEnd)
        GetSet_LoopTimeRange2(project, true, false, &timeStart, &timeEnd, false);
    if (GetCursorPositionEx(project) != cursor) SetEditCurPos2(project, cursor, false, false);
}

struct PianoLayout {
    int top = 127;
    int row = 0;
    int lanes = 0;
};

// 按完整行首字段查找，跳过大段 MIDI 事件及 TAKEFX 等同前缀字段。
size_t FindField(std::string_view data, std::string_view key) {
    for (auto pos = data.find(key); pos != data.npos; pos = data.find(key, pos + key.size())) {
        const auto end = pos + key.size();
        if (end < data.size() && data[end] != ' ' && data[end] != '\n' && data[end] != '\r') continue;
        size_t start = pos;
        while (start && (data[start - 1] == ' ' || data[start - 1] == '\t')) --start;
        if (!start || data[start - 1] == '\n') return pos;
    }
    return data.npos;
}

int ReadInt(std::string_view line, int column) {
    line = line.substr(0, line.find_first_of("\r\n"));
    for (int i = 0; i < column; ++i) {
        const auto next = line.find_first_not_of(" \t", line.find_first_of(" \t"));
        if (next == line.npos) return -1;
        line.remove_prefix(next);
    }
    int value;
    const auto result = std::from_chars(line.data(), line.data() + line.size(), value);
    return result.ec == std::errc{} ? value : -1;
}

// SDK 没有行高查询。仅在打开时读取活动 Take 的视图参数，不回写 Item Chunk。
PianoLayout ReadLayout(MediaItem* item, int takeIndex, std::string& buffer, bool readLanes) {
    size_t length;
    for (;;) {
        if (GetItemStateChunk(item, buffer.data(), static_cast<int>(buffer.size()), false) &&
            (length = buffer.find('\0')) < buffer.size() - 1) break;
        if (buffer.size() >= 16 * 1024 * 1024) return {};
        buffer.resize(buffer.size() * 2);
    }
    std::string_view data(buffer.data(), length);
    for (int i = 0; i < takeIndex; ++i) {
        const auto pos = FindField(data, "TAKE");
        if (pos == data.npos) return {};
        data.remove_prefix(pos + 4);
    }
    if (CountTakes(item) > takeIndex + 1) data = data.substr(0, FindField(data, "TAKE"));
    const auto view = FindField(data, "CFGEDITVIEW");
    if (view == data.npos) return {};
    const auto fields = data.substr(view);
    const int offset = ReadInt(fields, 3);
    const int row = ReadInt(fields, 4);
    if (offset < 0 || offset > 127 || row <= 0) return {};
    PianoLayout layout;
    layout.top = 127 - offset;
    layout.row = row;
    if (!readLanes) return layout;
    for (auto pos = FindField(data, "VELLANE"); pos != data.npos; pos = FindField(data, "VELLANE")) {
        data.remove_prefix(pos);
        const int height = ReadInt(data, 2);
        if (height > 0 && height <= 65535 - layout.lanes) layout.lanes += height;
        data.remove_prefix(7);
    }
    return layout;
}

void FitPitch(const MidiEditorSnapshot& ms, const Bounds& bounds, int viewHeight) {
    if (!GetItemStateChunk || !CountTakes || !GetMediaItemTakeInfo_Value || !MIDIEditor_GetSetting_int ||
        !MIDIEditor_SetSetting_int) return;
    const HWND editor = ms.editorHwnd;
    // 隐藏未使用音高时行号与 MIDI 音高不再一一对应，交给宿主按当前布局适配。
    if (GetToggleCommandStateEx && (GetToggleCommandStateEx(32060, 40453) == 1 ||
                                    GetToggleCommandStateEx(32060, 40454) == 1)) {
        MIDIEditor_OnCommand(editor, kZoomToContent);
        return;
    }
    const int saved = MIDIEditor_GetSetting_int(editor, "active_note_row");
    if (saved < 0 || saved > 127) return;
    const int index = static_cast<int>(GetMediaItemTakeInfo_Value(ms.activeTake, "IP_TAKENUMBER"));
    std::string buffer(65536, '\0');
    PianoLayout layout = ReadLayout(ms.activeItem, index, buffer, true);
    if (!layout.row) {
        MIDIEditor_OnCommand(editor, kZoomToContent);
        layout = ReadLayout(ms.activeItem, index, buffer, true);
        if (!layout.row) return;
    }

    const int dpi = static_cast<int>(QueryWindowDpi(editor));
    // midiview 包含顶部标尺和底部 CC 区，不能用整个客户区高度计算音符行高。
    const int pixels = viewHeight - MulDiv(64, dpi, 96) - layout.lanes;
    if (pixels <= 0) return;
    const bool empty = bounds.high < bounds.low;
    const int center = empty ? saved : (bounds.low + bounds.high + 1) / 2;
    const int span = empty ? 20 : bounds.high - bounds.low + 1 + 6;
    const int cap = MulDiv(empty ? 22 : 32, dpi, 96);
    const int target = std::clamp(pixels / span, 4, cap);

    // REAPER 围绕可见的活动音高缩放。目标在屏外时先以最近的可见行向外缩放。
    int lastAnchor = -1;
    int lastRow = 0;
    for (int step = 0; step < 64; ++step) {
        const int rows = std::max(1, pixels / layout.row);
        const int bottom = std::max(0, layout.top - rows + 1);
        const int anchor = std::clamp(center, bottom, layout.top);
        // 原生缩放步长离散，跨过目标时保留能容纳全部音符的较小行高。
        if (lastAnchor == center && layout.row <= target &&
            (layout.row == target || lastRow > target)) break;
        const bool zoomOut = layout.row > target || (anchor != center && layout.row > 4);
        const int command = zoomOut ? kZoomOutVert : kZoomInVert;
        if (anchor != lastAnchor && !MIDIEditor_SetSetting_int(editor, "active_note_row", anchor)) break;
        if (!MIDIEditor_OnCommand(editor, command)) break;
        const auto next = ReadLayout(ms.activeItem, index, buffer, false);
        if (!next.row || (next.row == layout.row && next.top == layout.top)) break;
        lastRow = layout.row;
        lastAnchor = anchor;
        layout = next;
    }
    MIDIEditor_SetSetting_int(editor, "active_note_row", saved);
}

void FitOnOpen() {
    ReaperBridge::RemoveTimerCallback(g_fitTimer);
    g_fitTimer = 0;
    const HWND editor = g_pendingEditor;
    g_pendingEditor = nullptr;
    if (!g_enabled.load() || !editor || !IsWindow(editor) || !MIDIEditor_GetActive ||
        MIDIEditor_GetActive() != editor || !MIDIEditor_GetTake || !MIDIEditor_OnCommand ||
        !GetMediaItemTake_Item || !GetMediaItemInfo_Value || !TakeIsMIDI ||
        !MIDI_GetPPQPosFromProjTime || !MIDI_CountEvts || !MIDI_GetNote) return;
    const auto ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd != editor || ms.mode != MidiViewMode::PianoRoll ||
        !ms.activeTake || !ms.activeItem || MIDIEditor_GetTake(editor) != ms.activeTake) return;
    RECT rect{};
    if (!ms.midiViewHwnd || !GetClientRect(ms.midiViewHwnd, &rect) || rect.bottom <= 0 || rect.right <= 0) return;

    Bounds bounds;
    IncludeTake(bounds, ms.activeTake);
    if (MIDIEditor_EnumTakes && !ms.activeItemOnlyFocus) {
        for (int i = 0; auto* take = MIDIEditor_EnumTakes(editor, i, true); ++i) {
            if (take != ms.activeTake) IncludeTake(bounds, take);
        }
    }
    if (!(bounds.end > bounds.start)) return;
    struct UiGuard {
        UiGuard() { if (PreventUIRefresh) PreventUIRefresh(1); }
        ~UiGuard() { if (PreventUIRefresh) PreventUIRefresh(-1); }
    } guard;
    FitPitch(ms, bounds, rect.bottom);
    FitTime(editor, bounds);
}

// 框架先排空 UI 任务（包括多轨可编辑集合的同步），再执行一次性回调。
void QueueFit(HWND editor) {
    if (!editor || !g_enabled.load()) return;
    g_pendingEditor = editor;
    if (!g_fitTimer) g_fitTimer = ReaperBridge::AddTimerCallback(FitOnOpen);
}

void ObserveEditor(const EventPayload&) {
    const auto ms = MidiEditorContext::Snapshot();
    std::erase_if(g_sessions, [&](const auto& entry) {
        return entry.first != ms.editorHwnd && !IsWindowVisible(entry.first);
    });
    if (!ms.editorHwnd) return;
    if (ms.mode != MidiViewMode::PianoRoll || !ms.midiViewHwnd || !ms.activeTake) {
        g_sessions.erase(ms.editorHwnd);
        return;
    }
    auto& session = g_sessions[ms.editorHwnd];
    const bool opened = session.view != ms.midiViewHwnd ||
        (session.active != ms.activeTake &&
         std::find(session.visible.begin(), session.visible.end(), ms.activeTake) == session.visible.end());
    session = {ms.midiViewHwnd, ms.activeTake, MidiEditorContext::VisibleTakes()};
    if (opened) QueueFit(ms.editorHwnd);
}

void OnPostCommand(KbdSectionInfo* section, int command, int, int, int, HWND, ReaProject*) {
    if (MidiEditorContext::IsInInternalSync()) return;
    // 同一个窗口再次打开同一组片段时，共享快照可能完全不变。
    if ((!section || section->uniqueID == 0) && command == kOpenMidiEditor && MIDIEditor_GetActive)
        QueueFit(MIDIEditor_GetActive());
}

class PianoRollDefaultZoomMod final : public IMod {
public:
    const char* Id() const noexcept override { return "piano-roll-default-zoom"; }
    const char* DisplayName() const noexcept override { return "打开钢琴卷帘时自动缩放"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 40; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        g_enabled.store(StateStore::GetBool("mod_piano_roll_default_zoom_enabled", true), std::memory_order_release);

        int actions = 0;
        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_PR_DEFAULT_ZOOM_TOGGLE",
                "RMF：打开钢琴卷帘时自动缩放",
                []() {
                    const bool next = !StateStore::GetBool("mod_piano_roll_default_zoom_enabled", true);
                    StateStore::SetBool("mod_piano_roll_default_zoom_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🔍  打开钢琴卷帘时自动缩放",
                "🎹  钢琴卷帘",
                0,
                []() -> int { return g_enabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        editorEvtToken_ = EventBus::Subscribe("midi_editor.changed", ObserveEditor);
        modeEvtToken_ = EventBus::Subscribe("midi_editor.mode_changed", ObserveEditor);
        takesEvtToken_ = EventBus::Subscribe("midi_editor.takes_changed", ObserveEditor);
        if (plugin_register)
            postHook_ = plugin_register("hookpostcommand2", reinterpret_cast<void*>(&OnPostCommand)) != 0;

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "打开钢琴卷帘时自动缩放",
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
        res.detail = "Fit editable MIDI items and note pitches on piano roll open";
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
        EventBus::Unsubscribe(takesEvtToken_);
        takesEvtToken_ = 0;
        if (postHook_ && plugin_register)
            plugin_register("-hookpostcommand2", reinterpret_cast<void*>(&OnPostCommand));
        postHook_ = false;
        ReaperBridge::RemoveTimerCallback(g_fitTimer);
        g_fitTimer = 0;
        g_pendingEditor = nullptr;
        g_sessions.clear();
    }

private:
    bool postHook_ = false;
    EventBus::Token takesEvtToken_ = 0;
    EventBus::Token editorEvtToken_ = 0;
    EventBus::Token modeEvtToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::PianoRollDefaultZoomMod)
