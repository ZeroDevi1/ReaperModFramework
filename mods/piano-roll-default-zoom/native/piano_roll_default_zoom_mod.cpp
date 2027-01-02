#include "rmf/mod_api.h"
#include "rmf/native_midi_lane_registry.h"
#include <commctrl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rmf::mods {
namespace {

constexpr int kZoomInVert = 40111;
constexpr int kZoomOutVert = 40112;
constexpr int kZoomToLoop = 40726;
constexpr int kZoomToContent = 40466;
constexpr int kShowNoteNames = 40045;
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

struct Bounds {
    double start = std::numeric_limits<double>::infinity();
    double end = -std::numeric_limits<double>::infinity();
    int low = 128;
    int high = -1;
    std::array<int, 128> pitches{};
    double shortQn = 0;
    double shortSeconds = 0;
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

// 每个源音符只取离编辑位置最近的一次，避免展开很长的循环片段。
template <typename Visitor>
void VisitNotes(MediaItem_Take* take, double start, double end, double focus, Visitor visit) {
    int notes = 0, cc = 0, text = 0;
    MIDI_CountEvts(take, &notes, &cc, &text);
    if (notes <= 0) return;
    constexpr double epsilon = 1e-6;
    const double left = MIDI_GetPPQPosFromProjTime(take, start);
    const double right = MIDI_GetPPQPosFromProjTime(take, end);
    const double cursor = MIDI_GetPPQPosFromProjTime(take, focus);
    const double loop = LoopLengthPpq(take, GetMediaItemTake_Item(take));
    for (int i = 0; i < notes; ++i) {
        double on, off;
        int pitch, channel, velocity;
        bool selected, muted;
        if (!MIDI_GetNote(take, i, &selected, &muted, &on, &off, &channel, &pitch, &velocity) ||
            pitch < 0 || pitch > 127 || !(off > on)) continue;
        if (loop > 0) {
            const double first = std::floor((left + epsilon - off) / loop) + 1;
            const double last = std::ceil((right - epsilon - on) / loop) - 1;
            if (first > last) continue;
            const double cycle = std::round((cursor - (on + off) / 2) / loop);
            const double shift = std::clamp(cycle, first, last) * loop;
            on += shift;
            off += shift;
        }
        on = std::max(on, left);
        off = std::min(off, right);
        if (off > on + epsilon) visit(on, off, pitch);
    }
}

bool ItemRange(MediaItem_Take* take, double& start, double& end) {
    if (!take || !TakeIsMIDI(take)) return false;
    auto* item = GetMediaItemTake_Item(take);
    if (!item) return false;
    start = GetMediaItemInfo_Value(item, "D_POSITION");
    end = start + GetMediaItemInfo_Value(item, "D_LENGTH");
    return std::isfinite(start) && std::isfinite(end) && end > start;
}

// 原生 40726 按工程循环区定位并缩放，自带少量边距。临时范围不触发播放跳转。
void ZoomToRange(HWND editor, double left, double right) {
    if (!GetSet_LoopTimeRange2 || !GetCursorPositionEx || !SetEditCurPos2) return;
    ReaProject* project = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    double loopStart, loopEnd, timeStart, timeEnd;
    GetSet_LoopTimeRange2(project, false, true, &loopStart, &loopEnd, false);
    GetSet_LoopTimeRange2(project, false, false, &timeStart, &timeEnd, false);
    const double cursor = GetCursorPositionEx(project);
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
    double leftPpq = std::numeric_limits<double>::quiet_NaN();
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
    if (buffer.empty()) buffer.resize(65536);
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
    const auto first = fields.find_first_not_of(" \t", sizeof("CFGEDITVIEW") - 1);
    if (first != fields.npos)
        std::from_chars(fields.data() + first, fields.data() + fields.size(), layout.leftPpq);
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

using NativeMidiLaneRegistry::PianoViewport;

struct LayoutKey {
    HWND view = nullptr;
    MediaItem_Take* active = nullptr;
    int width = 0, height = 0, dpi = 0;
    std::vector<MediaItem_Take*> editable, references;
    bool operator==(const LayoutKey&) const = default;
};

LayoutKey CurrentLayout(const MidiEditorSnapshot& ms, const RECT& rect) {
    LayoutKey key{ms.midiViewHwnd, ms.activeTake, rect.right, rect.bottom,
                  static_cast<int>(QueryWindowDpi(ms.editorHwnd)), {ms.activeTake}, {}};
    if (ms.visibleTakeCount <= 1 && ms.editableTakeCount <= 1) return key;
    std::unordered_set<MediaItem_Take*> included{ms.activeTake};
    for (auto* take : MidiEditorContext::EditableTakes()) {
        if (included.insert(take).second) key.editable.push_back(take);
    }
    for (auto* take : MidiEditorContext::VisibleTakes()) {
        if (included.insert(take).second) key.references.push_back(take);
    }
    return key;
}

// 以编辑时可辨认的音符尺寸决定视野，片段长度只限定定位范围。
constexpr int kRowDip = 20;
constexpr int kMinRowDip = 14;

Bounds EditingWindow(const LayoutKey& key) {
    Bounds bounds;
    for (auto* take : key.editable) {
        double start, end;
        if (!ItemRange(take, start, end)) continue;
        bounds.start = std::min(bounds.start, start);
        bounds.end = std::max(bounds.end, end);
    }
    if (!(bounds.end > bounds.start)) return bounds;

    auto qn = [](double t) { return TimeMap2_timeToQN(nullptr, t); };
    auto time = [](double q) { return TimeMap2_QNToTime(nullptr, q); };
    const double first = qn(bounds.start), last = qn(bounds.end);
    const double cursor = GetCursorPositionEx(nullptr);
    const double focus = cursor >= bounds.start && cursor < bounds.end ? cursor : bounds.start;
    const double focusQn = qn(focus);
    double anchor = focusQn, nearest = std::numeric_limits<double>::infinity();
    std::vector<double> durations, local;
    for (auto* take : key.editable) {
        double start, end;
        if (!ItemRange(take, start, end)) continue;
        VisitNotes(take, start, end, focus, [&](double on, double off, int) {
            const double a = MIDI_GetProjQNFromPPQPos(take, on);
            const double b = MIDI_GetProjQNFromPPQPos(take, off);
            if (!std::isfinite(a) || !std::isfinite(b) || b <= a) return;
            const double point = std::clamp(focusQn, a, b);
            const double distance = std::abs(point - focusQn);
            if (distance < nearest) {
                nearest = distance;
                anchor = point;
            }
            durations.push_back(b - a);
            if (distance <= 16) local.push_back(b - a);
        });
    }

    // 下四分位兼顾密集短音和延音，避免单个装饰音把整句放得过大。
    auto& values = local.size() >= 4 ? local : durations;
    double pxPerQn = 48;
    if (!values.empty()) {
        const auto shortNote = values.begin() + values.size() / 4;
        std::nth_element(values.begin(), shortNote, values.end());
        bounds.shortQn = *shortNote;
        bounds.shortSeconds = time(anchor + *shortNote) - time(anchor);
        pxPerQn = std::clamp(24.0 / *shortNote, 48.0, 192.0);
    }
    // 为 40726 的左右留白预留空间，超宽屏也只打开约 12 个 4/4 小节。
    double width = std::min(44.0, key.width * 96.0 / (pxPerQn * key.dpi));
    const double length = last - first;
    // 接近一屏的短句允许少量调整，超短片段也不会被放大成巨型音符。
    if (length >= 0.80 * width && length <= 1.08 * width) width = length;
    if (nearest <= width * 0.12) anchor = focusQn;
    const double left = std::clamp(anchor - width * 0.18, first, std::max(first, last - width));
    bounds.start = time(left);
    bounds.end = time(left + width);

    // 只统计当前乐句内可见的声部，参考轨参与音域计算，不改变节奏密度或时间定位。
    auto include = [&](MediaItem_Take* take) {
        double start, end;
        if (!ItemRange(take, start, end)) return;
        start = std::max(start, bounds.start);
        end = std::min(end, bounds.end);
        if (end <= start) return;
        VisitNotes(take, start, end, focus, [&](double, double, int pitch) {
            bounds.low = std::min(bounds.low, pitch);
            bounds.high = std::max(bounds.high, pitch);
            ++bounds.pitches[pitch];
        });
    };
    for (auto* take : key.editable) include(take);
    for (auto* take : key.references) include(take);
    return bounds;
}

// 如果完整音域会把行高压到难以点选，优先覆盖音符最密集的连续音区。
std::pair<int, int> PitchWindow(const Bounds& bounds, int capacity) {
    const int span = bounds.high - bounds.low + 1;
    if (span <= capacity) return {bounds.low, bounds.high};
    int best = bounds.low, score = -1, count = 0;
    for (int hi = bounds.low; hi <= bounds.high; ++hi) {
        count += bounds.pitches[hi];
        const int lo = hi - capacity + 1;
        if (lo < bounds.low) continue;
        if (count > score || (count == score &&
            std::abs(lo + hi - bounds.low - bounds.high) <
            std::abs(2 * best + capacity - 1 - bounds.low - bounds.high))) {
            best = lo;
            score = count;
        }
        count -= bounds.pitches[lo];
    }
    return {best, best + capacity - 1};
}

struct Opening {
    HWND editor = nullptr, view = nullptr, piano = nullptr;
    ULONGLONG started = 0, stableSince = 0, nextCheck = 0;
    LayoutKey key;
    std::string chunkBuffer;
    Bounds bounds;
    int passes = 0, fittedRow = 0, attempts = 0;
    bool cancelled = false, preparing = false, paintDeferred = false, manual = false;
};
Opening g_open;
bool g_applying = false;

// 原生 40045 以整个编辑器为单位。只有原本显示音名的视图才需要临时收起。
struct LabelDensity {
    HWND editor = nullptr, view = nullptr;
    double qn = 0, seconds = 0;
    bool hidden = false, manual = false;
    uint64_t pending = 0;
};
LabelDensity g_labels;
bool g_settingLabels = false;
constexpr UINT_PTR kLabelSubclass = 0x524D464C;

void UpdateLabels(bool restore = false) {
    auto& s = g_labels;
    if (s.manual || !s.editor || !IsWindow(s.editor) || !GetToggleCommandStateEx ||
        !MIDIEditor_GetActive || MIDIEditor_GetActive() != s.editor || !MIDIEditor_OnCommand ||
        !MIDIEditor_GetSetting_int || g_settingLabels) return;
    const int shown = GetToggleCommandStateEx(32060, kShowNoteNames);
    if (shown < 0 || (!s.hidden && !shown)) return;
    if (s.hidden && shown) {
        s.hidden = false;
        s.manual = true;
        return;
    }
    if (!restore) {
        const int scale = MIDIEditor_GetSetting_int(s.editor, "pixels_per_timebase_unit");
        const int unit = MIDIEditor_GetSetting_int(s.editor, "timebase_unit");
        if (scale <= 0 || unit < 0) return;
        const double dip = (unit == 1 ? s.qn : s.seconds) * scale / 1024.0 * 96 / QueryWindowDpi(s.editor);
        // 回差避免在两个相邻缩放档位之间反复开关。
        if (s.hidden ? dip < 20 : dip >= 15) return;
    } else if (!s.hidden) return;
    g_settingLabels = true;
    if (MIDIEditor_OnCommand(s.editor, kShowNoteNames)) s.hidden = !s.hidden;
    g_settingLabels = false;
}

void QueueLabels() {
    if (!g_labels.editor || g_labels.manual || g_labels.pending) return;
    g_labels.pending = ReaperBridge::ScheduleUiTask(35, [] {
        g_labels.pending = 0;
        UpdateLabels();
    });
}

void ReleaseLabels();
LRESULT CALLBACK WatchLabels(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_CLOSE || msg == WM_DESTROY) ReleaseLabels();
    else if (msg == WM_ACTIVATE && LOWORD(wp) == WA_INACTIVE) UpdateLabels(true);
    else if (msg == WM_ACTIVATE || msg == WM_MOUSEWHEEL || msg == WM_GESTURE || msg == WM_SIZE) QueueLabels();
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void ReleaseLabels() {
    if (!g_labels.editor) return;
    if (g_labels.pending) ReaperBridge::RemoveTimerCallback(g_labels.pending);
    for (HWND hwnd : {g_labels.editor, g_labels.view})
        if (IsWindow(hwnd)) RemoveWindowSubclass(hwnd, WatchLabels, kLabelSubclass);
    UpdateLabels(true);
    g_labels = {};
}

void TrackLabels(const Opening& request) {
    if (!g_enabled.load() || request.bounds.shortQn <= 0 || request.bounds.shortSeconds <= 0) {
        ReleaseLabels();
        return;
    }
    if (g_labels.editor != request.editor || g_labels.view != request.view) {
        ReleaseLabels();
        if (!SetWindowSubclass(request.editor, WatchLabels, kLabelSubclass, 0)) return;
        SetWindowSubclass(request.view, WatchLabels, kLabelSubclass, 0);
        g_labels.editor = request.editor;
        g_labels.view = request.view;
    }
    g_labels.qn = request.bounds.shortQn;
    g_labels.seconds = request.bounds.shortSeconds;
    QueueLabels();
}

// 支持按秒和按四分音符的时间基准。优先使用原生绘制坐标，独立构建时从 SDK 与视图参数还原。
bool FitTime(HWND editor, MediaItem_Take* take, const Opening& request,
             const PianoViewport& live, const PianoLayout& layout) {
    const auto& bounds = request.bounds;
    const double width = request.key.width;
    const int scale = MIDIEditor_GetSetting_int(editor, "pixels_per_timebase_unit");
    const bool beats = MIDIEditor_GetSetting_int(editor, "timebase_unit") == 1 &&
                       TimeMap2_timeToQN && TimeMap2_QNToTime;
    auto unit = [beats](double t) { return beats ? TimeMap2_timeToQN(nullptr, t) : t; };
    auto time = [beats](double u) { return beats ? TimeMap2_QNToTime(nullptr, u) : u; };
    const double start = unit(bounds.start), end = unit(bounds.end);
    const double span = end - start;
    if (!(span > 0)) return false;
    double x0 = live.startX, x1 = live.endX;
    if (!(x1 > x0) && scale > 0 && std::isfinite(layout.leftPpq) && MIDI_GetProjTimeFromPPQPos) {
        const double origin = unit(MIDI_GetProjTimeFromPPQPos(take, layout.leftPpq));
        x0 = (start - origin) * scale / 1024.0;
        x1 = (end - origin) * scale / 1024.0;
    }
    const double coverage = (x1 - x0) / width;
    const bool measured = std::isfinite(coverage) && coverage > 0;
    const bool contained = measured && x0 >= -0.5 && x1 <= width + 0.5;
    if (contained && coverage >= 0.86 && coverage <= 0.97)
        return false;

    // 首次用循环区定位。若宿主恢复了全曲比例，即便目标在屏外或尚无绘制样本也校正缩放。
    if (request.passes == 1 && scale > 0 && (!measured || coverage < 0.86 || coverage > 0.97)) {
        const double adjusted = std::clamp(1024.0 * width * 0.92 / span, 1.0, 2147483647.0);
        if (MIDIEditor_SetSetting_int(editor, "pixels_per_timebase_unit",
                                      static_cast<int>(std::round(adjusted)))) return true;
    }
    if (request.passes >= 2 && !measured) return false;
    const double center = start + span / 2;
    double half = span * 0.525;
    // 校正的是编辑窗口，长片段的其余部分保留在屏外。
    if (request.passes && measured && coverage > 0.97)
        half *= std::clamp(coverage / 0.90, 1.0, 2.0);
    const double left = time(center - half);
    ZoomToRange(editor, bounds.start >= 0 ? std::max(0.0, left) : left, time(center + half));
    return true;
}

int NoteHeight(const LayoutKey& key, const PianoViewport& live, const PianoLayout& layout) {
    if (live.noteHeight > 0 && live.noteHeight <= key.height) return live.noteHeight;
    const int bottom = live.firstLaneY > 0 ? live.firstLaneY - MulDiv(9, key.dpi, 96)
                                           : key.height - layout.lanes;
    return bottom - MulDiv(64, key.dpi, 96);
}

bool FitPitch(const MidiEditorSnapshot& ms, Opening& request, const PianoViewport& live,
              PianoLayout layout, int index, std::string& buffer) {
    const HWND editor = ms.editorHwnd;
    const auto& bounds = request.bounds;
    const int pixels = NoteHeight(request.key, live, layout);
    const int saved = MIDIEditor_GetSetting_int(editor, "active_note_row");
    if (pixels <= 0 || saved < 0 || saved > 127) return false;
    if (live.rowHeight > 0 && live.topPitch >= 0 && live.topPitch <= 127) {
        layout.top = live.topPitch;
        layout.row = live.rowHeight;
    }
    // 尚未取得行高时等首帧回读，避免先缩到全曲再放大。
    if (!layout.row) return false;

    const bool empty = bounds.high < bounds.low;
    const int minRow = MulDiv(kMinRowDip, request.key.dpi, 96);
    const int capacity = std::max(1, pixels / minRow - 6);
    const auto [lowPitch, highPitch] = PitchWindow(bounds, capacity);
    const int center = empty ? saved : (lowPitch + highPitch + 1) / 2;
    const int rows = pixels / layout.row;
    const int bottom = live.bottomPitch >= 0 ? live.bottomPitch : std::max(0, layout.top - rows + 1);
    const bool clipped = !empty && (lowPitch < bottom || highPitch > layout.top);
    if (GetToggleCommandStateEx && (GetToggleCommandStateEx(32060, 40453) == 1 ||
                                    GetToggleCommandStateEx(32060, 40454) == 1)) {
        // 折叠音高时行距与半音数不等，保持用户的行显示模式。
        return clipped && MIDIEditor_OnCommand(editor, kZoomOutVert);
    }

    const int span = empty ? 20 : highPitch - lowPitch + 1 + 6;
    const int cap = MulDiv(kRowDip, request.key.dpi, 96);
    int target = std::clamp(pixels / span, minRow, cap);
    const bool padded = empty || (bottom <= std::max(0, lowPitch - 2) &&
                                   layout.top >= std::min(127, highPitch + 2));
    if (padded && layout.row <= target && (layout.row == request.fittedRow || layout.row >= target - 1))
        return false;
    if (request.passes && clipped) target = std::max(minRow, std::min(target, layout.row - 1));

    // 原生缩放以可见的活动行作锚点。先把目标移入视野，再选择能容纳音域的最大档位。
    int lastAnchor = -1, lastRow = 0;
    bool changed = false;
    for (int step = 0; step < 64; ++step) {
        const int count = std::max(1, pixels / layout.row);
        const int low = std::max(0, layout.top - count + 1);
        const int anchor = std::clamp(center, low, layout.top);
        if (lastAnchor == center && layout.row <= target &&
            (layout.row == target || lastRow > target)) {
            request.fittedRow = layout.row;
            break;
        }
        const bool zoomOut = layout.row > target || (anchor != center && layout.row > 4);
        if (anchor != lastAnchor && !MIDIEditor_SetSetting_int(editor, "active_note_row", anchor)) break;
        if (!MIDIEditor_OnCommand(editor, zoomOut ? kZoomOutVert : kZoomInVert)) break;
        changed = true;
        const auto next = ReadLayout(ms.activeItem, index, buffer, false);
        if (!next.row || (next.row == layout.row && next.top == layout.top)) break;
        lastRow = layout.row;
        lastAnchor = anchor;
        layout = next;
    }
    MIDIEditor_SetSetting_int(editor, "active_note_row", saved);
    return changed;
}

constexpr UINT_PTR kInputSubclass = 0x524D465A;
constexpr UINT kPrepareView = WM_APP + 0x52A;
void FitOnOpen();

void ReleaseFirstPaint() {
    g_open.preparing = false;
    if (!g_open.paintDeferred) return;
    g_open.paintDeferred = false;
    if (g_open.view) InvalidateRect(g_open.view, nullptr, FALSE);
    if (g_open.piano) InvalidateRect(g_open.piano, nullptr, FALSE);
}

LRESULT CALLBACK WatchInput(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == kPrepareView && wp == kInputSubclass && hwnd == g_open.editor) {
        ReleaseFirstPaint();
        // 在打开命令返回后、排队的 WM_PAINT 之前准备首帧。不要在绘制回调里扫描 MIDI。
        if (!g_applying && !g_open.cancelled && !g_open.passes && !MidiEditorContext::IsInInternalSync() &&
            MIDIEditor_GetActive && MIDIEditor_GetActive() == hwnd) {
            const auto ms = MidiEditorContext::Snapshot();
            if (ms.editorHwnd != hwnd || !ms.midiViewHwnd ||
                (MIDIEditor_GetTake && ms.activeTake != MIDIEditor_GetTake(hwnd)))
                MidiEditorContext::RefreshNow();
            if (g_open.editor == hwnd) FitOnOpen();
        }
        return 0;
    }
    // 宿主可能在激活时同步刷新旧比例。只延迟到准备消息或下一次定时回调，超时直接放行。
    const bool preparing = g_open.preparing && !g_open.cancelled && GetTickCount64() - g_open.started < 40;
    if ((g_applying || preparing) && (hwnd == g_open.view || hwnd == g_open.piano)) {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            if (preparing) g_open.paintDeferred = true;
            PAINTSTRUCT paint{};
            BeginPaint(hwnd, &paint);
            EndPaint(hwnd, &paint);
            return 0;
        }
    }
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, WatchInput, kInputSubclass);
        if (hwnd == g_open.editor || hwnd == g_open.view) g_open.cancelled = true;
    } else if (!g_applying) {
        switch (msg) {
            case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
            case WM_LBUTTONDOWN: case WM_MBUTTONDOWN: case WM_RBUTTONDOWN:
            case WM_KEYDOWN: case WM_SYSKEYDOWN: case WM_GESTURE:
            case WM_HSCROLL: case WM_VSCROLL:
                g_open.cancelled = true;
                break;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void StopFit() {
    ReleaseFirstPaint();
    NativeMidiLaneRegistry::EndViewportMeasurement(g_open.editor);
    ReaperBridge::RemoveTimerCallback(g_fitTimer);
    g_fitTimer = 0;
    for (HWND hwnd : {g_open.editor, g_open.view, g_open.piano})
        if (hwnd && IsWindow(hwnd)) RemoveWindowSubclass(hwnd, WatchInput, kInputSubclass);
    g_open = {};
}

void WatchWindow(HWND& watched, HWND hwnd) {
    if (watched == hwnd) return;
    if (watched) RemoveWindowSubclass(watched, WatchInput, kInputSubclass);
    watched = hwnd;
    if (hwnd) SetWindowSubclass(hwnd, WatchInput, kInputSubclass, 0);
}

// 只在打开后的有限时间内采样。任何用户输入都优先于尚未执行的自动校正。
void FitOnOpen() {
    if (g_applying) return;
    ReleaseFirstPaint();
    const ULONGLONG now = GetTickCount64();
    const HWND editor = g_open.editor;
    if ((!g_enabled.load() && !g_open.manual) || g_open.cancelled || !IsWindow(editor) || now - g_open.started > 1200 ||
        !MIDIEditor_GetActive || MIDIEditor_GetActive() != editor || !MIDIEditor_GetTake ||
        !MIDIEditor_OnCommand || !MIDIEditor_GetSetting_int || !MIDIEditor_SetSetting_int ||
        !GetItemStateChunk || !CountTakes || !GetMediaItemTakeInfo_Value ||
        !GetMediaItemTake_Item || !GetMediaItemInfo_Value || !TakeIsMIDI ||
        !MIDI_GetPPQPosFromProjTime || !MIDI_CountEvts || !MIDI_GetNote || !GetCursorPositionEx ||
        !MIDI_GetProjQNFromPPQPos || !TimeMap2_timeToQN || !TimeMap2_QNToTime) return StopFit();
    if (now < g_open.nextCheck || MidiEditorContext::IsInInternalSync()) return;

    const auto project = ProjectContext::Snapshot();
    if (!ProjectContext::IsCurrent(project)) return;
    if (g_open.passes || MidiEditorContext::Snapshot().projectVersion != project.version)
        MidiEditorContext::RefreshTakes();
    if (g_open.editor != editor || g_open.cancelled) return;
    const auto ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd != editor || ms.mode != MidiViewMode::PianoRoll || !ms.activeTake ||
        !ms.activeItem || MIDIEditor_GetTake(editor) != ms.activeTake) return;
    WatchWindow(g_open.view, ms.midiViewHwnd);
    WatchWindow(g_open.piano, ms.pianoViewHwnd);
    RECT rect{};
    if (IsIconic(editor) || !IsWindowVisible(ms.midiViewHwnd) || !GetClientRect(ms.midiViewHwnd, &rect) ||
        rect.bottom <= 0 || rect.right <= 0) return;

    auto key = CurrentLayout(ms, rect);
    if (key != g_open.key) {
        // 多轨打开时，宿主可能先交付临时 Take 和停靠前尺寸。用户输入已由 WatchInput 取消。
        g_open.passes = 0;
        g_open.key = std::move(key);
        g_open.stableSince = now;
        NativeMidiLaneRegistry::EndViewportMeasurement(editor);
        g_open.fittedRow = 0;
        g_open.bounds = {};
    }
    // 首次有有效尺寸就直接定位；仅后续回读等待检查器、轨道列表和共编集合稳定。
    if (g_open.passes && now - g_open.stableSince < 65) return;
    auto& bounds = g_open.bounds;
    if (!(bounds.end > bounds.start)) {
        bounds = EditingWindow(g_open.key);
        if (!(bounds.end > bounds.start)) return StopFit();
    }

    const auto live = NativeMidiLaneRegistry::EndViewportMeasurement(editor);
    if (g_open.cancelled || MIDIEditor_GetTake(editor) != ms.activeTake) return StopFit();
    const int index = static_cast<int>(GetMediaItemTakeInfo_Value(ms.activeTake, "IP_TAKENUMBER"));
    auto& buffer = g_open.chunkBuffer;
    const bool haveRows = live.rowHeight > 0 && live.topPitch >= 0 && live.topPitch <= 127;
    const auto layout = haveRows && live.endX > live.startX
        ? PianoLayout{} : ReadLayout(ms.activeItem, index, buffer, true);
    struct UiGuard {
        UiGuard() { g_applying = true; if (PreventUIRefresh) PreventUIRefresh(1); }
        ~UiGuard() {
            if (PreventUIRefresh) PreventUIRefresh(-1);
            g_applying = false;
        }
    };
    bool changed;
    {
        UiGuard guard;
        changed = FitPitch(ms, g_open, live, layout, index, buffer);
        changed |= FitTime(editor, ms.activeTake, g_open, live, layout);
    }
    TrackLabels(g_open);
    if (!changed && g_open.passes) return StopFit();
    ++g_open.attempts;
    ++g_open.passes;
    if (g_open.passes < 3)
        NativeMidiLaneRegistry::BeginViewportMeasurement(editor, bounds.start, bounds.end);
    if (g_open.view) InvalidateRect(g_open.view, nullptr, FALSE);
    if (g_open.piano) InvalidateRect(g_open.piano, nullptr, FALSE);
    if (g_open.passes >= 3 || g_open.attempts >= 5) return StopFit();
    g_open.nextCheck = GetTickCount64() + (g_open.passes == 1 ? 160 : 65);
}

void QueueFit(HWND editor, bool manual = false) {
    if (!editor || (!manual && !g_enabled.load()) || g_applying) return;
    if (!manual && g_fitTimer && g_open.editor == editor && !g_open.cancelled) return;
    StopFit();
    g_open.manual = manual;
    WatchWindow(g_open.editor, editor);
    const auto ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd == editor) {
        WatchWindow(g_open.view, ms.midiViewHwnd);
        WatchWindow(g_open.piano, ms.pianoViewHwnd);
    } else {
        HWND view = GetDlgItem(editor, 1001);
        if (view && _wcsicmp(ReaperBridge::GetWindowTextWStr(view).c_str(), L"midiview") == 0) {
            WatchWindow(g_open.view, view);
            WatchWindow(g_open.piano, GetDlgItem(editor, 1003));
        }
    }
    g_open.started = GetTickCount64();
    g_fitTimer = ReaperBridge::AddTimerCallback(FitOnOpen);
    g_open.preparing = PostMessageW(editor, kPrepareView, kInputSubclass, 0) != FALSE;
}

// 双击打开浮动编辑器时，窗口激活通常早于共享上下文的下次刷新。
void ObserveWindow(const WindowEvent& event) {
    if (event.kind == WindowEventKind::Destroyed) {
        g_sessions.erase(event.hwnd);
        return;
    }
    if (!g_enabled.load() || g_sessions.contains(event.hwnd) || g_open.editor == event.hwnd ||
        MidiEditorContext::IsInInternalSync()) return;
    HWND view = GetDlgItem(event.hwnd, 1001);
    if (view && _wcsicmp(ReaperBridge::GetWindowTextWStr(view).c_str(), L"midiview") == 0)
        QueueFit(event.hwnd);
}

void ObserveEditor(const EventPayload&) {
    const auto ms = MidiEditorContext::Snapshot();
    if (g_labels.editor != ms.editorHwnd || ms.mode != MidiViewMode::PianoRoll) ReleaseLabels();
    std::erase_if(g_sessions, [&](const auto& entry) {
        return entry.first != ms.editorHwnd && !IsWindowVisible(entry.first);
    });
    if (!ms.editorHwnd) return;
    if (ms.mode != MidiViewMode::PianoRoll || !ms.midiViewHwnd || !ms.activeTake) {
        g_sessions.erase(ms.editorHwnd);
        if (ms.editorHwnd == g_open.editor && ms.mode != MidiViewMode::PianoRoll) StopFit();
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
    if (g_applying || MidiEditorContext::IsInInternalSync()) return;
    if (section && section->uniqueID == 32060 && !g_settingLabels && g_labels.editor) {
        if (command == kShowNoteNames) g_labels.manual = true;
        else QueueLabels();
    }
    if (g_fitTimer && section && section->uniqueID == 32060 &&
        (command == kZoomInVert || command == kZoomOutVert || command == kZoomToContent ||
         command == kZoomToLoop || command == 1011 || command == 1012)) g_open.cancelled = true;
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
        auto fit = [] { QueueFit(MidiEditorContext::ActiveEditorHwnd(), true); };
        const char* fitName = "RMF：钢琴卷帘聚焦当前乐句";
        if (CommandRegistry::Register(Domain(), "RMF_PR_FOCUS_PHRASE", fitName, fit,
                                      "聚焦当前乐句", "🎹  钢琴卷帘") > 0) ++actions;
        if (CommandRegistry::Register(Domain(), "RMF_PR_FOCUS_PHRASE_MIDI", fitName, fit,
                                      {}, {}, 32060) > 0) ++actions;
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

        windowToken_ = Win32DialogObserver::Subscribe(ObserveWindow);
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
        res.detail = "Size piano roll notes by local duration and pitch density on open";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool previous = g_enabled.exchange(next);
        if (previous && !next) {
            ReleaseLabels();
            StopFit();
            g_sessions.clear();
        } else if (next && (!previous || g_sessions.empty())) {
            // 共享上下文可能在 Mod 订阅前已经发现恢复的编辑器。
            ObserveEditor({});
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        Win32DialogObserver::Unsubscribe(windowToken_);
        windowToken_ = 0;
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
        ReleaseLabels();
        StopFit();
        g_sessions.clear();
    }

private:
    Win32DialogObserver::Token windowToken_ = 0;
    bool postHook_ = false;
    EventBus::Token takesEvtToken_ = 0;
    EventBus::Token editorEvtToken_ = 0;
    EventBus::Token modeEvtToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::PianoRollDefaultZoomMod)
