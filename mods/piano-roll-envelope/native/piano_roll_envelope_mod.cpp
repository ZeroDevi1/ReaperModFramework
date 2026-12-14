#include "rmf/mod_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rmf::mods {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr UINT_PTR kMidiViewSubclassId = 0x524D4645u;    // 'RMFE'
constexpr UINT_PTR kEditorFrameSubclassId = 0x524D4646u; // 'RMFF' (MIDI 编辑器顶栏居中与背景补齐)
constexpr UINT_PTR kToolbarSubclassId = 0x524D4647u;     // 'RMFG' (停靠顶部工具栏水平居中)
constexpr size_t kEditorRingSize = 12;

// REAPER Windows x64 LICE_pixel 内存布局为 0xAARRGGBB
constexpr uint32_t LiceRgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

enum class EnvTool : int {
    Select = 0,   // 1: 对象选择 / 拖点 / 拖线段曲率 / 框选
    Pencil = 1,   // 2: 画笔（松手自动 RDP 抽稀）
    Line = 2,     // 3: 线（2 点）
    Parabola = 3, // 4: 抛物线（2 点原生 Bezier shape=5 + tension）
    Sine = 4,     // 5: 正弦波（原生 Slow Start/End shape=2，每周期 2 点）
    Triangle = 5, // 6: 三角波（每周期 2 点）
    Square = 6,   // 7: 方波（原生 Square shape=1，每周期 2 点）
    Erase = 7,    // 8: 擦除
};

enum class EnvValueKind : int {
    Normalized = 0,
    Volume = 1,
    Bipolar = 2,
};

struct EnvelopeDomain {
    TrackEnvelope* env = nullptr;
    std::string name;
    EnvValueKind kind = EnvValueKind::Normalized;
    int scalingMode = 0;
    double minVal = 0.0;
    double maxVal = 1.0;
    ULONGLONG inspectMs = 0;
};

struct EnvPointData {
    int index = 0;
    double time = 0.0;
    double rawValue = 0.0;
    double norm = 0.5;
    int shape = 0;
    double tension = 0.0;
    bool selected = false;
};

struct GeneratedNode {
    double time = 0.0;
    double norm = 0.5;
    int shape = 0;
    double tension = 0.0;
};

// ============================================================================
// REAPER LICE 与 reaper_midi.dll 原生 CC 通道 ABI
// ============================================================================
using LiceFillRectFn = void (*)(void* dest, int x, int y, int w, int h, uint32_t color, float alpha, int mode);
using LiceLineIntFn = void (*)(void* dest, int x1, int y1, int x2, int y2, uint32_t color, float alpha, int mode, bool aa);
using LiceCreateFontFn = void* (*)();
using LiceDestroyFontFn = void (*)(void* font);
using LiceSetFromHFontFn = void (*)(void* font, HFONT hfont, int flags);
using LiceSetTextColorFn = uint32_t (*)(void* font, uint32_t color);
using LiceDrawTextFn = int (*)(void* font, void* bm, const char* str, int strcnt, RECT* rect, UINT dtFlags);

using DrawAllEventsFn = void*(__fastcall*)(
    void* editor, void* liceBmp, int x, int y, int w, int h, unsigned char isInline, void* extra);
using GetCCLaneNameFn = const char*(__fastcall*)(
    void* editor, int laneType, int channel, char* outBuf, int outBufSize, char includeNum);
using ShowCCLaneMenuFn = int64_t(__fastcall*)(
    void* editor, HWND pianoViewHwnd, HWND midiViewHwnd, void* ccLanePtr,
    uint32_t laneIdx, uint32_t inlineH, int64_t packedXY, char isSimpleMenu);
using TrackPopupMenuFn = BOOL(WINAPI*)(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect);

using GetNumVelLanesFn = int(__fastcall*)(void* editor, int inlineH);
using GetVelLaneTopAndHFn = int(__fastcall*)(void* editor, int laneIdx, int* outTopY, int inlineH);
using HitTestVelLaneFn = int(__fastcall*)(void* editor, int mouseY, int* outTopY, int* outHeight, int inlineH);
using ProjTimeToPixelXFn = double(__fastcall*)(void* editor, double projSec);
using ProjTimeToPpqFn = double(__fastcall*)(void* editor, double projSec);
using PpqToProjTimeFn = double(__fastcall*)(void* editor, double ppq);

struct LiceApi {
    LiceFillRectFn fillRect = nullptr;
    LiceLineIntFn lineInt = nullptr;
    LiceCreateFontFn createFont = nullptr;
    LiceDestroyFontFn destroyFont = nullptr;
    LiceSetFromHFontFn setFromHFont = nullptr;
    LiceSetTextColorFn setTextColor = nullptr;
    LiceDrawTextFn drawText = nullptr;

    bool Ready() const noexcept { return fillRect != nullptr && lineInt != nullptr; }
    bool TextReady() const noexcept { return setTextColor != nullptr && drawText != nullptr && createFont && destroyFont && setFromHFont; }
};

struct MidiLaneAbi {
    bool valid = false;
    void* drawAllEventsAddr = nullptr;
    void* getCCLaneNameAddr = nullptr;
    void* showCCLaneMenuAddr = nullptr;

    GetNumVelLanesFn getNumVelLanes = nullptr;
    GetVelLaneTopAndHFn getVelLaneTopAndH = nullptr;
    HitTestVelLaneFn hitTestVelLane = nullptr;
    ProjTimeToPixelXFn projTimeToPixelX = nullptr;
    ProjTimeToPpqFn projTimeToPpq = nullptr;
    PpqToProjTimeFn ppqToProjTime = nullptr;

    int32_t dpiScaleOff = 0;      // MIDIPianoWindow::dpiScale256 (0x0C24)
    int32_t editorHwndOff = 0;    // MIDIPianoWindow::hwnd (0x0798)
    int32_t laneListBufOff = 0;   // MIDIPianoWindow::velLanes.m_buf (0x02D8)
    int32_t laneListSizeOff = 0;  // MIDIPianoWindow::velLanes.m_size (0x02E4)
    int32_t laneTypeOff = 0x38;   // CCLane::laneType (0x38)
    int32_t timebaseOff = 0;      // MIDIPianoWindow::timebase (0x08B8)
    int32_t leftEdgeOff = 0;      // MIDIPianoWindow::leftEdge (0x0890)
    int32_t pxPerUnitOff = 0;     // MIDIPianoWindow::pxPerUnit (0x0898)

    std::string statusDetail;
};

// ============================================================================
// 每条 (TrackGUID, laneType) 的原生包络绑定表
// ============================================================================
struct LaneKey {
    std::string trackGuid;
    int laneType = -1;

    bool operator==(const LaneKey& o) const noexcept {
        return laneType == o.laneType && trackGuid == o.trackGuid;
    }
    bool operator<(const LaneKey& o) const noexcept {
        if (trackGuid != o.trackGuid) return trackGuid < o.trackGuid;
        return laneType < o.laneType;
    }
};

struct ExplicitLaneBinding {
    std::string envName; // 按轨道内包络名持久化，重启工程仍可自动重连
    TrackEnvelope* cachedEnv = nullptr;
};

struct ResolvedLaneEnv {
    bool isEnvelopeLane = false;    // 本通道是否处于原生包络模式
    bool isExplicitBinding = false; // 手动显式绑定到任意轨道/FX包络
    bool isAutoCcMode = false;      // CC0..127 自动映射为稀疏 ReaControlMIDI 包络
    int ccNum = -1;                 // 若为 CC 通道则为 0..127
    TrackEnvelope* env = nullptr;   // 已激活的包络（自动 CC 模式未绘制前可能为 nullptr，首次绘制时惰性挂载）
    std::string displayName;        // 左侧原生下拉框与角标展示名
};

struct EditorRecord {
    void* editor = nullptr;
    HWND editorHwnd = nullptr;
    HWND midiViewHwnd = nullptr;
    HWND pianoViewHwnd = nullptr;
    HWND topToolbarHwnd = nullptr;
    bool subclassed = false;
    bool frameSubclassed = false;
    bool toolbarSubclassed = false;
    int lastPlayX = -10000;
    int lastEditX = -10000;
};

struct DragState {
    bool active = false;
    bool rightButtonDrag = false;
    bool movedPastThreshold = false;
    void* editor = nullptr;
    HWND midiViewHwnd = nullptr;
    HWND pianoViewHwnd = nullptr;
    MediaTrack* track = nullptr;
    int laneIdx = -1;
    int laneType = -1;
    RECT laneInnerRc = {};
    TrackEnvelope* env = nullptr;
    EnvelopeDomain domain;

    EnvTool tool = EnvTool::Select;
    int hitPointIdx = -1;
    int hitSegIdx = -1;
    bool segBendMode = false;
    double segOrigTension = 0.0;
    double segOrigNorm0 = 0.5;
    double segOrigNorm1 = 0.5;
    double dragMinDt = -1e9;
    double dragMaxDt = 1e9;
    bool marqueeSelecting = false;
    bool additiveMarquee = false;
    bool blockMoving = false;
    bool blockMoveVerticalOnly = false;
    bool copyDragging = false;
    POINT startPt = {};
    POINT curPt = {};
    double startTime = 0.0;
    double startNorm = 0.5;
    double curTime = 0.0;
    double curNorm = 0.5;

    std::vector<std::pair<double, double>> pencilStroke;
    std::vector<EnvPointData> dragOrigPoints;
    std::vector<EnvPointData> copyOrigPoints;
};

struct SelectedSpan {
    int count = 0;
    int minX = 0;
    int maxX = 0;
    double minT = 0.0;
    double maxT = 0.0;
    std::vector<EnvPointData> points;
};

struct NativeMenuInjectionCtx {
    void* editor = nullptr;
    HWND pianoViewHwnd = nullptr;
    HWND midiViewHwnd = nullptr;
    void* ccLanePtr = nullptr;
    uint32_t laneIdx = 0;
    int origLaneType = -1;
    bool handledByMod = false;
};

struct MenuEntryAction {
    enum class Kind : int {
        None = 0,
        BindTrackEnv,
        BindFxParam,
        BindCommonCcEnv,
        UnbindToRawCc,
        ToggleAutoCcEnv,
        SetTool,
        SetSnap,
        SetTension,
        SetWavePeriod,
        SimplifyEnv,
        ConvertTakeCc,
        DeleteSelectedPts,
        ClearVisiblePts,
    };
    Kind kind = Kind::None;
    TrackEnvelope* env = nullptr;
    int fxIdx = -1;
    int paramIdx = -1;
    int intVal = 0;
    double dblVal = 0.0;
    std::string label;
};

// ============================================================================
// 全局状态（均运行在 REAPER 主 UI 线程，读写安全且绘制热路径零阻塞）
// ============================================================================
LiceApi g_lice;
MidiLaneAbi g_abi;
HookHandle g_drawAllEventsHook;
HookHandle g_getLaneNameHook;
HookHandle g_showLaneMenuHook;
HookHandle g_trackPopupMenuHook;

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_hooksUnavailable{false};
std::atomic<bool> g_probeStarted{false};
std::atomic<bool> g_probeDone{false};
std::atomic<bool> g_probeSucceeded{false};
MidiLaneAbi g_probedAbi;
std::thread g_probeThread;
bool g_modEnabled = true;
bool g_autoMapCcToEnvelope = true; // 默认开启：点 + 选 CC 通道即以稀疏轨道包络显示编辑

EnvTool g_activeTool = EnvTool::Select;
double g_snapQN = 0.25;          // 0=自由, 0.25=1/16, 0.5=1/8, 1.0=1/4, 2.0=1/2, 4.0=1小节
double g_parabolaTension = 0.55; // [-0.95, +0.95]
double g_wavePeriodQN = 1.0;     // [0.25, 8.0]

std::map<LaneKey, ExplicitLaneBinding> g_explicitBindings;
std::set<LaneKey> g_optedOutRawCcLanes; // 显式切回普通 MIDI CC 显示的通道
std::unordered_map<TrackEnvelope*, EnvelopeDomain> g_domainCache;

std::array<EditorRecord, kEditorRingSize> g_editors = {};
size_t g_editorNext = 0;

DragState g_drag;
void* g_hoverEditor = nullptr;
int g_hoverLaneIdx = -1;
int g_hoverPointIdx = -1;
int g_hoverSegIdx = -1;
int g_hoverSelZone = 0; // 0=无, 1=选中带内部(整体移动/Alt复制), 2=顶部居中手柄(纯垂直整体移动)
std::string g_toastText;
ULONGLONG g_toastExpireMs = 0;

ReaProject* g_lastProject = nullptr;
ULONGLONG g_lastTickMs = 0;

void* g_badgeFont = nullptr;
int g_badgeFontPx = 0;

thread_local NativeMenuInjectionCtx* g_tlsMenuCtx = nullptr;
std::unordered_map<UINT, MenuEntryAction> g_menuActions;

// ============================================================================
// 基础辅助：UTF-8 / 字体 / 轨道 GUID / CC 名称 / 刷新
// ============================================================================
std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), out.data(), n);
    return out;
}

void* EnsureBadgeFont(int desiredPx) noexcept {
    if (!g_lice.TextReady()) return nullptr;
    desiredPx = std::clamp(desiredPx, 10, 22);
    if (g_badgeFont && g_badgeFontPx == desiredPx) return g_badgeFont;
    if (!g_badgeFont) {
        g_badgeFont = g_lice.createFont();
        if (!g_badgeFont) return nullptr;
    }
    LOGFONTA lf = {};
    lf.lfHeight = -desiredPx;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    strcpy_s(lf.lfFaceName, sizeof(lf.lfFaceName), "Microsoft YaHei UI");
    if (HFONT hf = CreateFontIndirectA(&lf)) {
        g_lice.setFromHFont(g_badgeFont, hf, 512); // LICE_FONT_FLAG_OWNS_HFONT
        g_badgeFontPx = desiredPx;
    }
    return g_badgeFont;
}

void ReleaseBadgeFont() noexcept {
    if (g_badgeFont && g_lice.destroyFont) {
        g_lice.destroyFont(g_badgeFont);
    }
    g_badgeFont = nullptr;
    g_badgeFontPx = 0;
}

std::string GetTrackGuidStr(MediaTrack* track) {
    if (!track || !GetTrackGUID || !guidToString) return {};
    GUID* g = GetTrackGUID(track);
    if (!g) return {};
    char buf[64] = {};
    guidToString(g, buf);
    return std::string(buf);
}

const char* CommonCcChineseName(int cc) noexcept {
    switch (cc) {
        case 1: return "CC1 调制轮";
        case 2: return "CC2 呼吸";
        case 7: return "CC7 音量";
        case 10: return "CC10 声像";
        case 11: return "CC11 表情";
        case 64: return "CC64 延音";
        case 71: return "CC71 共振";
        case 74: return "CC74 亮度";
        default: return nullptr;
    }
}

std::string FormatCcShortName(int cc) {
    if (const char* cn = CommonCcChineseName(cc)) return cn;
    char buf[32] = {};
    sprintf_s(buf, sizeof(buf), "CC%d", cc);
    return buf;
}

const char* ToolDisplayName(EnvTool t) noexcept {
    switch (t) {
        case EnvTool::Select: return "选择";
        case EnvTool::Pencil: return "画笔(抽稀)";
        case EnvTool::Line: return "线";
        case EnvTool::Parabola: return "抛物线";
        case EnvTool::Sine: return "正弦";
        case EnvTool::Triangle: return "三角波";
        case EnvTool::Square: return "方波";
        case EnvTool::Erase: return "擦除";
    }
    return "选择";
}

const char* SnapDisplayName(double snapQN) noexcept {
    if (snapQN <= 0.0) return "自由";
    if (snapQN <= 0.13) return "1/32";
    if (snapQN <= 0.26) return "1/16";
    if (snapQN <= 0.51) return "1/8";
    if (snapQN <= 1.01) return "1/4";
    if (snapQN <= 2.01) return "1/2";
    return "1小节";
}

HWND GetEditorHwnd(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.editorHwndOff <= 0) return nullptr;
    return *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(editor) + g_abi.editorHwndOff);
}

int GetEditorDpiScale256(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.dpiScaleOff <= 0) return 256;
    const int v = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(editor) + g_abi.dpiScaleOff);
    return (v >= 128 && v <= 1024) ? v : 256;
}

int GetLaneDividerHeight(void* editor) noexcept {
    return (std::max)(6, 9 * GetEditorDpiScale256(editor) / 256);
}

void* GetCCLanePtr(void* editor, int laneIdx) noexcept {
    if (!editor || laneIdx < 0 || !g_abi.valid) return nullptr;
    const auto* base = reinterpret_cast<const uint8_t*>(editor);
    const uint32_t sizeBytes = *reinterpret_cast<const uint32_t*>(base + g_abi.laneListSizeOff);
    const uint32_t count = sizeBytes >> 3;
    if (static_cast<uint32_t>(laneIdx) >= count) return nullptr;
    void* const* buf = *reinterpret_cast<void* const* const*>(base + g_abi.laneListBufOff);
    if (!buf) return nullptr;
    return buf[laneIdx];
}

int GetCCLaneType(void* editor, int laneIdx) noexcept {
    void* lane = GetCCLanePtr(editor, laneIdx);
    if (!lane) return -999;
    return *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(lane) + g_abi.laneTypeOff);
}

bool GetEditorContext(void* editor, MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTrack) noexcept {
    outTake = nullptr;
    outItem = nullptr;
    outTrack = nullptr;
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !MIDIEditor_GetTake) return false;
    outTake = MIDIEditor_GetTake(edHwnd);
    if (!outTake) return false;
    outItem = GetMediaItemTake_Item ? GetMediaItemTake_Item(outTake) : nullptr;
    outTrack = GetMediaItemTake_Track ? GetMediaItemTake_Track(outTake) : nullptr;
    return outTrack != nullptr;
}

void InvalidateEditorLanes(void* editor) noexcept {
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !IsWindow(edHwnd)) return;
    if (HWND mv = GetDlgItem(edHwnd, 1001)) InvalidateRect(mv, nullptr, FALSE);
    if (HWND pv = GetDlgItem(edHwnd, 1003)) InvalidateRect(pv, nullptr, FALSE);
}

void InvalidateAllKnownEditors() noexcept {
    for (const auto& rec : g_editors) {
        if (rec.midiViewHwnd && IsWindow(rec.midiViewHwnd)) InvalidateRect(rec.midiViewHwnd, nullptr, FALSE);
        if (rec.pianoViewHwnd && IsWindow(rec.pianoViewHwnd)) InvalidateRect(rec.pianoViewHwnd, nullptr, FALSE);
    }
    if (MIDIEditor_GetActive) {
        if (HWND ed = MIDIEditor_GetActive(); ed && IsWindow(ed)) {
            if (HWND mv = GetDlgItem(ed, 1001)) InvalidateRect(mv, nullptr, FALSE);
            if (HWND pv = GetDlgItem(ed, 1003)) InvalidateRect(pv, nullptr, FALSE);
        }
    }
}

void SetToast(const std::string& msg, void* editor = nullptr) {
    g_toastText = msg;
    g_toastExpireMs = GetTickCount64() + 3600;
    if (editor) InvalidateEditorLanes(editor);
    else InvalidateAllKnownEditors();
}

// ============================================================================
// 精确原生像素 <-> 工程时间换算（100% 复用 reaper_midi.dll 内部公式，单像素对齐）
// ============================================================================
double EditorProjTimeToX(void* editor, double projSec) noexcept {
    if (!editor || !g_abi.valid || !g_abi.projTimeToPixelX) return 0.0;
    return g_abi.projTimeToPixelX(editor, projSec);
}

double EditorXToProjTime(void* editor, double x) noexcept {
    if (!editor || !g_abi.valid || !g_abi.ppqToProjTime) return 0.0;
    const auto* base = reinterpret_cast<const uint8_t*>(editor);
    const int timebase = *reinterpret_cast<const int*>(base + g_abi.timebaseOff);
    const double leftEdge = *reinterpret_cast<const double*>(base + g_abi.leftEdgeOff);
    const double pxPerUnit = (std::max)(*reinterpret_cast<const double*>(base + g_abi.pxPerUnitOff), 1e-6);
    if (timebase == 0 || timebase == 4) {
        const double ppq = leftEdge + x / pxPerUnit;
        return (std::max)(0.0, g_abi.ppqToProjTime(editor, ppq));
    }
    const double leftSec = g_abi.ppqToProjTime(editor, leftEdge);
    return (std::max)(0.0, leftSec + x / pxPerUnit);
}

double SnapTimeIfEnabled(double projSec, bool bypassSnap) noexcept {
    if (bypassSnap || g_snapQN <= 0.0 || !TimeMap2_timeToQN || !TimeMap2_QNToTime) {
        return (std::max)(0.0, projSec);
    }
    const double qn = TimeMap2_timeToQN(nullptr, projSec);
    const double snappedQN = std::round(qn / g_snapQN) * g_snapQN;
    return (std::max)(0.0, TimeMap2_QNToTime(nullptr, (std::max)(0.0, snappedQN)));
}

double NormToLaneY(double norm, const RECT& rc) noexcept {
    const double pad = 7.0;
    const double usable = (std::max)(8.0, static_cast<double>(rc.bottom - rc.top) - pad * 2.0);
    return static_cast<double>(rc.bottom) - pad - std::clamp(norm, 0.0, 1.0) * usable;
}

double LaneYToNorm(double y, const RECT& rc) noexcept {
    const double pad = 7.0;
    const double usable = (std::max)(8.0, static_cast<double>(rc.bottom - rc.top) - pad * 2.0);
    return std::clamp((static_cast<double>(rc.bottom) - pad - y) / usable, 0.0, 1.0);
}

// ============================================================================
// 包络值域检查（带缓存，绘制热路径绝不调用 GetEnvelopeStateChunk）
// ============================================================================
double RawToNorm(const EnvelopeDomain& dom, double raw) noexcept {
    if (dom.kind == EnvValueKind::Volume) {
        const double amp = ScaleFromEnvelopeMode ? ScaleFromEnvelopeMode(dom.scalingMode, raw) : raw;
        return std::clamp(std::sqrt((std::max)(0.0, amp) / 2.0), 0.0, 1.0);
    }
    if (dom.kind == EnvValueKind::Bipolar) {
        return std::clamp((raw + 1.0) * 0.5, 0.0, 1.0);
    }
    const double span = dom.maxVal - dom.minVal;
    if (std::abs(span) < 1e-9) return 0.5;
    return std::clamp((raw - dom.minVal) / span, 0.0, 1.0);
}

double NormToRaw(const EnvelopeDomain& dom, double norm) noexcept {
    const double n = std::clamp(norm, 0.0, 1.0);
    if (dom.kind == EnvValueKind::Volume) {
        const double amp = 2.0 * n * n;
        return ScaleToEnvelopeMode ? ScaleToEnvelopeMode(dom.scalingMode, amp) : amp;
    }
    if (dom.kind == EnvValueKind::Bipolar) {
        return n * 2.0 - 1.0;
    }
    return dom.minVal + n * (dom.maxVal - dom.minVal);
}

EnvelopeDomain GetEnvelopeDomainCached(TrackEnvelope* env, bool allowChunkInspect = false) {
    if (!env) return {};
    const ULONGLONG now = GetTickCount64();
    auto it = g_domainCache.find(env);
    if (it != g_domainCache.end() && (!allowChunkInspect || (now - it->second.inspectMs < 3000))) {
        return it->second;
    }

    EnvelopeDomain out;
    out.env = env;
    out.inspectMs = now;
    char nameBuf[256] = {};
    if (GetEnvelopeName && GetEnvelopeName(env, nameBuf, static_cast<int>(sizeof(nameBuf)))) {
        out.name = nameBuf;
    } else {
        out.name = "未命名包络";
    }

    if (out.name == "Volume" || out.name == "Volume (Pre-FX)") {
        out.kind = EnvValueKind::Volume;
        out.scalingMode = GetEnvelopeScalingMode ? GetEnvelopeScalingMode(env) : 0;
        out.minVal = 0.0;
        out.maxVal = 2.0;
    } else if (out.name == "Pan" || out.name == "Pan (Pre-FX)" || out.name == "Width" || out.name == "Width (Pre-FX)") {
        out.kind = EnvValueKind::Bipolar;
        out.minVal = -1.0;
        out.maxVal = 1.0;
    } else {
        out.kind = EnvValueKind::Normalized;
        out.minVal = 0.0;
        out.maxVal = 1.0;
        // 首次缓存未命中时仅解析一次 <PARMENV min max>，确保 0..127 JSFX/VST 参数首帧即精确缩放，后续绘制热路径零 Chunk 读取
        if (GetEnvelopeStateChunk) {
            std::string chunk(4096, '\0');
            if (GetEnvelopeStateChunk(env, chunk.data(), static_cast<int>(chunk.size()), false)) {
                chunk.resize(std::strlen(chunk.c_str()));
                const size_t p = chunk.find("<PARMENV ");
                if (p != std::string::npos) {
                    char paramTok[64] = {};
                    double mn = 0.0, mx = 1.0, md = 0.5;
                    if (sscanf_s(chunk.c_str() + p + 9, "%63s %lf %lf %lf",
                                 paramTok, static_cast<unsigned>(sizeof(paramTok)), &mn, &mx, &md) >= 3) {
                        if (mx > mn + 1e-6) {
                            out.minVal = mn;
                            out.maxVal = mx;
                        }
                    }
                }
            }
        }
    }

    g_domainCache[env] = out;
    return out;
}

bool ValidateEnvelopeOnTrack(MediaTrack* track, TrackEnvelope* env) {
    if (!track || !env || !CountTrackEnvelopes || !GetTrackEnvelope) return false;
    const int cnt = CountTrackEnvelopes(track);
    for (int i = 0; i < cnt; ++i) {
        if (GetTrackEnvelope(track, i) == env) return true;
    }
    return false;
}

TrackEnvelope* FindEnvelopeByNameOnTrack(MediaTrack* track, const std::string& targetName) {
    if (!track || targetName.empty() || !CountTrackEnvelopes || !GetTrackEnvelope || !GetEnvelopeName) return nullptr;
    const int cnt = CountTrackEnvelopes(track);
    for (int i = 0; i < cnt; ++i) {
        TrackEnvelope* e = GetTrackEnvelope(track, i);
        if (!e) continue;
        char nm[256] = {};
        if (GetEnvelopeName(e, nm, static_cast<int>(sizeof(nm))) && targetName == nm) {
            return e;
        }
    }
    return nullptr;
}

// ============================================================================
// 全量 128 CC 稀疏包络桥接（双 64 滑块 JSFX：Lo=CC0..63 / Hi=CC64..127）
// 严格遵守 JSFX 经典 64 滑块上限，并支持播放起跳追赶与停播踏板自动释放
// ============================================================================
constexpr bool IsSwitchPedalCc(int ccNum) noexcept {
    return ccNum >= 64 && ccNum <= 69;
}

bool WriteSingle64CcJsfx(const std::filesystem::path& jsfxPath, int ccBase) {
    static constexpr const char* kVersionTag = "// rmf-sparse-cc-v2";
    std::error_code ec;
    if (std::filesystem::exists(jsfxPath, ec) && std::filesystem::file_size(jsfxPath, ec) > 800) {
        std::ifstream ifs(jsfxPath, std::ios::binary);
        std::string head(256, '\0');
        ifs.read(head.data(), static_cast<std::streamsize>(head.size()));
        if (head.find(kVersionTag) != std::string::npos) {
            return true;
        }
    }

    std::ofstream ofs(jsfxPath, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    const char* bankTag = (ccBase == 0) ? "Lo (CC0-CC63)" : "Hi (CC64-CC127)";
    ofs << "desc:RMF Sparse CC Bridge " << bankTag << "\n";
    ofs << kVersionTag << "\n";
    ofs << "options:no_meter\n";
    for (int k = 0; k < 64; ++k) {
        const int cc = ccBase + k;
        const char* suffix = "";
        switch (cc) {
            case 0: suffix = " Bank Select MSB"; break;
            case 1: suffix = " Mod Wheel"; break;
            case 2: suffix = " Breath"; break;
            case 4: suffix = " Foot Pedal"; break;
            case 5: suffix = " Portamento Time"; break;
            case 7: suffix = " Volume"; break;
            case 10: suffix = " Pan"; break;
            case 11: suffix = " Expression"; break;
            case 32: suffix = " Bank Select LSB"; break;
            case 64: suffix = " Sustain"; break;
            case 65: suffix = " Portamento"; break;
            case 66: suffix = " Sostenuto"; break;
            case 67: suffix = " Soft Pedal"; break;
            case 68: suffix = " Legato"; break;
            case 69: suffix = " Hold 2"; break;
            case 71: suffix = " Resonance"; break;
            case 72: suffix = " Release"; break;
            case 73: suffix = " Attack"; break;
            case 74: suffix = " Cutoff"; break;
            case 91: suffix = " Reverb"; break;
            case 93: suffix = " Chorus"; break;
            default: break;
        }
        ofs << "slider" << (k + 1) << ":0<0,127,1>CC" << cc << suffix << "\n";
    }
    ofs << "\n@init\n";
    ofs << "last_play = -1;\n";
    ofs << "last_pos = -100;\n";
    ofs << "i = 0;\n";
    ofs << "loop(64,\n";
    ofs << "  prev[i] = -1;\n";
    ofs << "  i += 1;\n";
    ofs << ");\n\n";
    ofs << "@block\n";
    ofs << "while (midirecv(offset, msg1, msg2, msg3)) (\n";
    ofs << "  midisend(offset, msg1, msg2, msg3);\n";
    ofs << ");\n";
    ofs << "playing = (play_state & 1);\n";
    ofs << "seeked = (playing && (last_play != 1 || abs(play_position - last_pos) > 0.15));\n";
    ofs << "stopped = (!playing && last_play == 1);\n";
    ofs << "last_play = playing;\n";
    ofs << "last_pos = play_position;\n";
    ofs << "i = 0;\n";
    ofs << "loop(64,\n";
    ofs << "  v = floor(slider(i + 1) + 0.5);\n";
    ofs << "  v = max(0, min(127, v));\n";
    ofs << "  cc = " << ccBase << " + i;\n";
    ofs << "  stopped && cc >= 64 && cc <= 69 && prev[i] >= 64 ? (\n";
    ofs << "    midisend(0, $xB0, cc, 0);\n";
    ofs << "    prev[i] = 0;\n";
    ofs << "  ) : prev[i] < 0 ? (\n";
    ofs << "    v > 0 ? midisend(0, $xB0, cc, v);\n";
    ofs << "    prev[i] = v;\n";
    ofs << "  ) : (v != prev[i] || (seeked && v > 0)) ? (\n";
    ofs << "    midisend(0, $xB0, cc, v);\n";
    ofs << "    prev[i] = v;\n";
    ofs << "  );\n";
    ofs << "  i += 1;\n";
    ofs << ");\n";
    ofs.flush();
    return ofs.good();
}

bool EnsureSparseCcJsfxInstalled() {
    static bool s_checked = false;
    static bool s_ok = false;
    if (s_checked && s_ok) return true;
    s_checked = true;

    if (!GetResourcePath) return false;
    const char* resPath = GetResourcePath();
    if (!resPath || !*resPath) return false;

    std::error_code ec;
    const std::filesystem::path dir = std::filesystem::path(Utf8ToWide(resPath)) / L"Effects" / L"RMF";
    std::filesystem::create_directories(dir, ec);
    const bool okLo = WriteSingle64CcJsfx(dir / L"RMF_SparseCC_Lo.jsfx", 0);
    const bool okHi = WriteSingle64CcJsfx(dir / L"RMF_SparseCC_Hi.jsfx", 64);
    s_ok = okLo && okHi;
    return s_ok;
}

int FindSparseCcBridgeFx(MediaTrack* track, bool hiBank) {
    if (!track || !TrackFX_GetCount || !TrackFX_GetFXName) return -1;
    const int fxCount = TrackFX_GetCount(track);
    for (int i = 0; i < fxCount; ++i) {
        char nm[256] = {};
        if (TrackFX_GetFXName(track, i, nm, static_cast<int>(sizeof(nm)))) {
            if (hiBank) {
                if (std::strstr(nm, "RMF Sparse CC Bridge Hi") != nullptr ||
                    std::strstr(nm, "RMF_SparseCC_Hi") != nullptr) {
                    return i;
                }
            } else {
                if (std::strstr(nm, "RMF Sparse CC Bridge Lo") != nullptr ||
                    std::strstr(nm, "RMF_SparseCC_Lo") != nullptr ||
                    std::strstr(nm, "RMF Sparse CC Envelope Bridge") != nullptr ||
                    std::strstr(nm, "RMF_SparseCC.jsfx") != nullptr) {
                    return i;
                }
            }
        }
    }
    return -1;
}

int FindReaControlMidiFx(MediaTrack* track) {
    if (!track || !TrackFX_GetCount || !TrackFX_GetFXName) return -1;
    const int fxCount = TrackFX_GetCount(track);
    for (int i = 0; i < fxCount; ++i) {
        char nm[256] = {};
        if (TrackFX_GetFXName(track, i, nm, static_cast<int>(sizeof(nm)))) {
            if (std::strstr(nm, "ReaControlMIDI") != nullptr) {
                return i;
            }
        }
    }
    return -1;
}

bool ParamNameMatchesCc(const char* pName, int ccNum) {
    if (!pName || !*pName) return false;
    char tag1[24] = {};
    char tag2[24] = {};
    sprintf_s(tag1, sizeof(tag1), "CC%d", ccNum);
    sprintf_s(tag2, sizeof(tag2), "CC %d", ccNum);
    auto hasWholeTag = [&](const char* tag) -> bool {
        const char* p = std::strstr(pName, tag);
        if (!p) return false;
        const char next = p[std::strlen(tag)];
        return next < '0' || next > '9';
    };
    if (hasWholeTag(tag1) || hasWholeTag(tag2)) return true;
    if (ccNum == 1 && std::strstr(pName, "Mod Wheel")) return true;
    if (ccNum == 2 && std::strstr(pName, "Breath")) return true;
    if (ccNum == 7 && std::strstr(pName, "Volume")) return true;
    if (ccNum == 10 && std::strstr(pName, "Pan")) return true;
    if (ccNum == 11 && std::strstr(pName, "Expression")) return true;
    return false;
}

int FindReaControlMidiParamForCc(MediaTrack* track, int fxIdx, int ccNum, bool allowFallbackSlot) {
    if (!track || fxIdx < 0 || !TrackFX_GetNumParams || !TrackFX_GetParamName) return -1;
    const int numParams = TrackFX_GetNumParams(track, fxIdx);
    for (int p = 0; p < numParams && p < 24; ++p) {
        char pName[128] = {};
        if (TrackFX_GetParamName(track, fxIdx, p, pName, static_cast<int>(sizeof(pName)))) {
            if (std::strstr(pName, "Enable") || std::strstr(pName, "Bypass") || std::strstr(pName, "Wet")) continue;
            if (ParamNameMatchesCc(pName, ccNum)) return p;
        }
    }
    if (!allowFallbackSlot) return -1;
    if (ccNum == 7 && numParams > 3) return 3;
    if (ccNum == 10 && numParams > 4) return 4;
    if (ccNum == 1 && numParams > 5) return 5;
    if (ccNum == 2 && numParams > 6) return 6;
    if (ccNum == 11 && numParams > 7) return 7;
    return (numParams > 5) ? 5 : 0;
}

TrackEnvelope* FindExistingCcEnvelopeOnTrack(MediaTrack* track, int ccNum) {
    if (!track || ccNum < 0 || ccNum > 127 || !GetFXEnvelope) return nullptr;
    const bool hiBank = (ccNum >= 64);
    const int paramIdx = hiBank ? (ccNum - 64) : ccNum;
    const int jsFx = FindSparseCcBridgeFx(track, hiBank);
    if (jsFx >= 0) {
        const int totalP = TrackFX_GetNumParams ? TrackFX_GetNumParams(track, jsFx) : 67;
        if (paramIdx >= 0 && paramIdx < totalP - 3) {
            if (TrackEnvelope* e = GetFXEnvelope(track, jsFx, paramIdx, false)) {
                return e;
            }
        }
    }
    // 兼容已手动挂载的 ReaControlMIDI
    const int rcmFx = FindReaControlMidiFx(track);
    if (rcmFx >= 0) {
        const int rcmParam = FindReaControlMidiParamForCc(track, rcmFx, ccNum, false);
        if (rcmParam >= 0) {
            return GetFXEnvelope(track, rcmFx, rcmParam, false);
        }
    }
    return nullptr;
}

void EnsureReaControlMidiCcEnabled(MediaTrack* track, int fxIdx) {
    if (!track || fxIdx < 0 || !TrackFX_GetNumParams || !TrackFX_GetParamName || !TrackFX_SetParamNormalized) return;
    const int numParams = TrackFX_GetNumParams(track, fxIdx);
    for (int p = 0; p < numParams && p < 24; ++p) {
        char pName[128] = {};
        if (TrackFX_GetParamName(track, fxIdx, p, pName, static_cast<int>(sizeof(pName)))) {
            if (std::strcmp(pName, "CC Enable") == 0 || std::strstr(pName, "Control Change") != nullptr) {
                TrackFX_SetParamNormalized(track, fxIdx, p, 1.0);
                break;
            }
        }
    }
}

int EnsureFxBeforeInstrument(MediaTrack* track, int fxIdx) {
    if (!track || fxIdx < 0 || !TrackFX_GetInstrument || !TrackFX_CopyToTrack) return fxIdx;
    const int instIdx = TrackFX_GetInstrument(track);
    if (instIdx >= 0 && fxIdx > instIdx) {
        TrackFX_CopyToTrack(track, fxIdx, track, instIdx, true);
        return instIdx;
    }
    return fxIdx;
}

TrackEnvelope* EnsureReaControlMidiEnvelopeForCc(MediaTrack* track, int ccNum) {
    if (!track || ccNum < 0 || ccNum > 127 || !GetFXEnvelope) return nullptr;

    // 1. 优先使用双 64 滑块 JSFX 桥接（Lo: CC0..63, Hi: CC64..127），并强制置顶于 VSTi 之前确保音源必然收到 CC
    const bool hiBank = (ccNum >= 64);
    const int jsParamIdx = hiBank ? (ccNum - 64) : ccNum;
    const char* relName = hiBank ? "RMF/RMF_SparseCC_Hi.jsfx" : "RMF/RMF_SparseCC_Lo.jsfx";
    const char* jsName = hiBank ? "JS:RMF/RMF_SparseCC_Hi.jsfx" : "JS:RMF/RMF_SparseCC_Lo.jsfx";

    int jsFx = FindSparseCcBridgeFx(track, hiBank);
    if (jsFx < 0 && TrackFX_AddByName && EnsureSparseCcJsfxInstalled()) {
        jsFx = TrackFX_AddByName(track, relName, false, -1000);
        if (jsFx < 0) {
            jsFx = TrackFX_AddByName(track, jsName, false, -1000);
        }
    }
    if (jsFx >= 0) {
        jsFx = EnsureFxBeforeInstrument(track, jsFx);
        const int totalP = TrackFX_GetNumParams ? TrackFX_GetNumParams(track, jsFx) : 67;
        if (jsParamIdx >= 0 && jsParamIdx < totalP - 3) {
            TrackEnvelope* env = GetFXEnvelope(track, jsFx, jsParamIdx, true);
            if (env) {
                EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
                dom.minVal = 0.0;
                dom.maxVal = 127.0;
                if (TrackFX_GetParamEx) {
                    double mn = 0.0, mx = 127.0, md = 64.0;
                    TrackFX_GetParamEx(track, jsFx, jsParamIdx, &mn, &mx, &md);
                    if (mx > mn + 1e-6) {
                        dom.minVal = mn;
                        dom.maxVal = mx;
                    }
                }
                g_domainCache[env] = dom;
                return env;
            }
        }
    }

    // 2. 兜底回落：ReaControlMIDI（同样确保位于 VSTi 之前）
    int fxIdx = FindReaControlMidiFx(track);
    if (fxIdx < 0) {
        if (!TrackFX_AddByName) return nullptr;
        fxIdx = TrackFX_AddByName(track, "ReaControlMIDI (Cockos)", false, -1000);
        if (fxIdx < 0) return nullptr;
    }
    fxIdx = EnsureFxBeforeInstrument(track, fxIdx);
    EnsureReaControlMidiCcEnabled(track, fxIdx);
    const int paramIdx = FindReaControlMidiParamForCc(track, fxIdx, ccNum, true);
    if (paramIdx < 0) return nullptr;
    TrackEnvelope* env = GetFXEnvelope(track, fxIdx, paramIdx, true);
    if (env) {
        GetEnvelopeDomainCached(env, true);
    }
    return env;
}

// ============================================================================
// 通道解析：判断某 (track, laneType) 是普通原生通道还是原生包络通道
// ============================================================================
struct RawCcCacheEntry {
    MediaItem_Take* take = nullptr;
    int ccTotalCount = -1;
    std::array<uint8_t, 128> hasCc{};
};
RawCcCacheEntry g_rawCcCache;

bool TakeHasRawCcEvents(MediaItem_Take* take, int ccNum) noexcept {
    if (!take || ccNum < 0 || ccNum > 127 || !MIDI_CountEvts || !MIDI_GetCC) return false;
    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (ccCnt <= 0) return false;
    if (g_rawCcCache.take != take || g_rawCcCache.ccTotalCount != ccCnt) {
        g_rawCcCache.take = take;
        g_rawCcCache.ccTotalCount = ccCnt;
        g_rawCcCache.hasCc.fill(0);
        const int cap = (std::min)(ccCnt, 20000);
        for (int i = 0; i < cap; ++i) {
            bool sel = false, muted = false;
            double ppq = 0.0;
            int chanmsg = 0, chan = 0, msg2 = 0, msg3 = 0;
            if (MIDI_GetCC(take, i, &sel, &muted, &ppq, &chanmsg, &chan, &msg2, &msg3)) {
                if (!muted && chanmsg == 0xB0 && msg2 >= 0 && msg2 <= 127) {
                    g_rawCcCache.hasCc[static_cast<size_t>(msg2)] = 1;
                }
            }
        }
    }
    return g_rawCcCache.hasCc[static_cast<size_t>(ccNum)] != 0;
}

ResolvedLaneEnv ResolveLaneEnvelope(MediaTrack* track, int laneType, MediaItem_Take* take = nullptr) {
    ResolvedLaneEnv res;
    if (!g_modEnabled || !track) return res;

    const std::string guid = GetTrackGuidStr(track);
    const LaneKey key{guid, laneType};

    // 1. 显式绑定优先（支持 Volume / Pan / 任意 FX 参数 / ReaControlMIDI）
    auto it = g_explicitBindings.find(key);
    if (it != g_explicitBindings.end()) {
        TrackEnvelope* env = it->second.cachedEnv;
        if (!env || !ValidateEnvelopeOnTrack(track, env)) {
            env = FindEnvelopeByNameOnTrack(track, it->second.envName);
            it->second.cachedEnv = env;
        }
        if (env) {
            res.isEnvelopeLane = true;
            res.isExplicitBinding = true;
            res.env = env;
            res.ccNum = (laneType >= 0 && laneType <= 127) ? laneType : -1;
            const EnvelopeDomain dom = GetEnvelopeDomainCached(env, false);
            res.displayName = "包络: " + dom.name;
            return res;
        }
    }

    // 2. 自动 CC -> 稀疏包络模式（仅作用于标准 CC0..127，绝不干扰 力度Velocity(-1) / 文本 / 记谱等通道）
    if (g_autoMapCcToEnvelope && laneType >= 0 && laneType <= 127 &&
        g_optedOutRawCcLanes.find(key) == g_optedOutRawCcLanes.end()) {
        TrackEnvelope* existingEnv = FindExistingCcEnvelopeOnTrack(track, laneType);
        // 若轨道尚未建立该 CC 的稀疏包络，但当前 MIDI Take 已经自带原生 MIDI CC（如外部导入的 CC64 延音踏板），
        // 绝不画空白包络将其盖住，直接透传 REAPER 原生 CC 显示与编辑（仍可随时右键一键转稀疏包络）！
        if (!existingEnv && take && TakeHasRawCcEvents(take, laneType)) {
            return res;
        }
        res.isEnvelopeLane = true;
        res.isAutoCcMode = true;
        res.ccNum = laneType;
        res.env = existingEnv;
        res.displayName = "包络: " + FormatCcShortName(laneType);
        return res;
    }

    return res;
}

// ============================================================================
// 工程状态持久化（SetProjExtState / GetProjExtState）
// ============================================================================
void SaveProjectBindings() {
    if (!SetProjExtState) return;
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "auto_cc", g_autoMapCcToEnvelope ? "1" : "0");
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "tool", std::to_string(static_cast<int>(g_activeTool)).c_str());

    char numBuf[64] = {};
    sprintf_s(numBuf, sizeof(numBuf), "%.4f", g_snapQN);
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "snap_qn", numBuf);
    sprintf_s(numBuf, sizeof(numBuf), "%.4f", g_parabolaTension);
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "tension", numBuf);
    sprintf_s(numBuf, sizeof(numBuf), "%.4f", g_wavePeriodQN);
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "period_qn", numBuf);

    std::ostringstream bindOut;
    for (const auto& [k, v] : g_explicitBindings) {
        if (k.trackGuid.empty() || v.envName.empty()) continue;
        bindOut << k.trackGuid << '\t' << k.laneType << '\t' << v.envName << '\n';
    }
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "bindings", bindOut.str().c_str());

    std::ostringstream optOut;
    for (const auto& k : g_optedOutRawCcLanes) {
        if (k.trackGuid.empty()) continue;
        optOut << k.trackGuid << '\t' << k.laneType << '\n';
    }
    SetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "raw_cc_lanes", optOut.str().c_str());
}

void LoadProjectBindings() {
    g_explicitBindings.clear();
    g_optedOutRawCcLanes.clear();
    g_domainCache.clear();
    if (!GetProjExtState) return;

    char buf[256] = {};
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "auto_cc", buf, static_cast<int>(sizeof(buf))) > 0) {
        g_autoMapCcToEnvelope = (buf[0] != '0');
    }
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "tool", buf, static_cast<int>(sizeof(buf))) > 0) {
        const int t = std::atoi(buf);
        if (t >= 0 && t <= 7) g_activeTool = static_cast<EnvTool>(t);
    }
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "snap_qn", buf, static_cast<int>(sizeof(buf))) > 0) {
        g_snapQN = std::clamp(std::atof(buf), 0.0, 4.0);
    }
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "tension", buf, static_cast<int>(sizeof(buf))) > 0) {
        g_parabolaTension = std::clamp(std::atof(buf), -0.95, 0.95);
    }
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "period_qn", buf, static_cast<int>(sizeof(buf))) > 0) {
        g_wavePeriodQN = std::clamp(std::atof(buf), 0.25, 8.0);
    }

    std::string big(16384, '\0');
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "bindings", big.data(), static_cast<int>(big.size())) > 0) {
        big.resize(std::strlen(big.c_str()));
        std::istringstream iss(big);
        std::string line;
        while (std::getline(iss, line)) {
            const size_t t1 = line.find('\t');
            const size_t t2 = (t1 != std::string::npos) ? line.find('\t', t1 + 1) : std::string::npos;
            if (t1 == std::string::npos || t2 == std::string::npos) continue;
            LaneKey k{line.substr(0, t1), std::atoi(line.substr(t1 + 1, t2 - t1 - 1).c_str())};
            ExplicitLaneBinding b;
            b.envName = line.substr(t2 + 1);
            if (!k.trackGuid.empty() && !b.envName.empty()) {
                g_explicitBindings[k] = std::move(b);
            }
        }
    }

    big.assign(8192, '\0');
    if (GetProjExtState(nullptr, "RMF_PIANO_ROLL_ENV", "raw_cc_lanes", big.data(), static_cast<int>(big.size())) > 0) {
        big.resize(std::strlen(big.c_str()));
        std::istringstream iss(big);
        std::string line;
        while (std::getline(iss, line)) {
            const size_t t1 = line.find('\t');
            if (t1 == std::string::npos) continue;
            LaneKey k{line.substr(0, t1), std::atoi(line.substr(t1 + 1).c_str())};
            if (!k.trackGuid.empty()) g_optedOutRawCcLanes.insert(std::move(k));
        }
    }
}

void BindLaneExplicitEnvelope(MediaTrack* track, int laneType, TrackEnvelope* env) {
    if (!track || !env) return;
    const EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
    const LaneKey key{GetTrackGuidStr(track), laneType};
    if (key.trackGuid.empty()) return;
    g_optedOutRawCcLanes.erase(key);
    g_explicitBindings[key] = ExplicitLaneBinding{dom.name, env};
    SaveProjectBindings();
}

void UnbindLaneToRawCc(MediaTrack* track, int laneType) {
    if (!track) return;
    const LaneKey key{GetTrackGuidStr(track), laneType};
    if (key.trackGuid.empty()) return;
    g_explicitBindings.erase(key);
    if (laneType >= 0 && laneType <= 127) {
        g_optedOutRawCcLanes.insert(key);
    }
    SaveProjectBindings();
}

// ============================================================================
// RDP 矢量抽稀 + Cubase 曲线/波形生成器（与原版核心算法一致，极简稀疏点数）
// ============================================================================
double PointToSegmentDistNorm(
    double t, double v,
    double t1, double v1,
    double t2, double v2,
    double timeScale) noexcept {
    const double dx = (t2 - t1) * timeScale;
    const double dy = v2 - v1;
    const double len2 = dx * dx + dy * dy;
    if (len2 < 1e-12) {
        const double px = (t - t1) * timeScale;
        const double py = v - v1;
        return std::sqrt(px * px + py * py);
    }
    const double u = std::clamp(((t - t1) * timeScale * dx + (v - v1) * dy) / len2, 0.0, 1.0);
    const double rx = (t - t1) * timeScale - u * dx;
    const double ry = (v - v1) - u * dy;
    return std::sqrt(rx * rx + ry * ry);
}

void RdpRecurse(
    const std::vector<std::pair<double, double>>& pts,
    size_t first,
    size_t last,
    double eps,
    double timeScale,
    std::vector<bool>& keep) {
    if (last <= first + 1) return;
    double maxDist = -1.0;
    size_t maxIdx = first;
    for (size_t i = first + 1; i < last; ++i) {
        const double d = PointToSegmentDistNorm(
            pts[i].first, pts[i].second,
            pts[first].first, pts[first].second,
            pts[last].first, pts[last].second,
            timeScale);
        if (d > maxDist) {
            maxDist = d;
            maxIdx = i;
        }
    }
    if (maxDist > eps) {
        keep[maxIdx] = true;
        RdpRecurse(pts, first, maxIdx, eps, timeScale, keep);
        RdpRecurse(pts, maxIdx, last, eps, timeScale, keep);
    }
}

std::vector<std::pair<double, double>> SimplifyCurveRdp(
    const std::vector<std::pair<double, double>>& rawPts,
    double eps = 0.014) {
    if (rawPts.size() <= 2) return rawPts;
    const double spanT = (std::max)(0.05, rawPts.back().first - rawPts.front().first);
    const double timeScale = 1.0 / spanT;
    std::vector<bool> keep(rawPts.size(), false);
    keep.front() = true;
    keep.back() = true;
    RdpRecurse(rawPts, 0, rawPts.size() - 1, eps, timeScale, keep);

    std::vector<std::pair<double, double>> out;
    out.reserve(rawPts.size());
    for (size_t i = 0; i < rawPts.size(); ++i) {
        if (keep[i]) out.push_back(rawPts[i]);
    }
    return out;
}

std::vector<GeneratedNode> BuildToolNodes(
    EnvTool tool,
    double t0, double v0,
    double t1, double v1,
    const std::vector<std::pair<double, double>>& pencilStroke,
    int defaultShape = 0) {
    std::vector<GeneratedNode> nodes;
    if (tool == EnvTool::Pencil) {
        if (pencilStroke.empty()) return nodes;
        if (pencilStroke.size() == 1) {
            nodes.push_back(GeneratedNode{pencilStroke[0].first, pencilStroke[0].second, defaultShape, 0.0});
            return nodes;
        }
        // 原生 REAPER 单调手绘擦除：手势回撤时覆写已划过区间，杜绝锯齿往返折线
        std::vector<std::pair<double, double>> clean;
        clean.reserve(pencilStroke.size());
        const bool drawRight = (pencilStroke.back().first >= pencilStroke.front().first);
        for (const auto& p : pencilStroke) {
            if (drawRight) {
                while (!clean.empty() && clean.back().first >= p.first - 0.003) {
                    clean.pop_back();
                }
            } else {
                while (!clean.empty() && clean.back().first <= p.first + 0.003) {
                    clean.pop_back();
                }
            }
            clean.push_back(p);
        }
        if (!drawRight) {
            std::reverse(clean.begin(), clean.end());
        }
        auto simp = SimplifyCurveRdp(clean, 0.016);
        for (const auto& p : simp) {
            nodes.push_back(GeneratedNode{p.first, p.second, defaultShape, 0.0});
        }
        return nodes;
    }

    if (t1 < t0) {
        std::swap(t0, t1);
        std::swap(v0, v1);
    }
    if (t1 - t0 < 0.002) {
        nodes.push_back(GeneratedNode{t0, v0, defaultShape, 0.0});
        return nodes;
    }
    if (tool == EnvTool::Line) {
        nodes.push_back(GeneratedNode{t0, v0, defaultShape, 0.0});
        nodes.push_back(GeneratedNode{t1, v1, defaultShape, 0.0});
        return nodes;
    }
    if (tool == EnvTool::Parabola) {
        // 仅写入 2 个点 + REAPER 原生 Bezier shape=5 & tension，零工程膨胀！
        nodes.push_back(GeneratedNode{t0, v0, 5, std::clamp(g_parabolaTension, -0.95, 0.95)});
        nodes.push_back(GeneratedNode{t1, v1, 0, 0.0});
        return nodes;
    }

    const double qn0 = TimeMap2_timeToQN ? TimeMap2_timeToQN(nullptr, t0) : t0 * 2.0;
    const double qn1 = TimeMap2_timeToQN ? TimeMap2_timeToQN(nullptr, t1) : t1 * 2.0;
    const double halfPeriodQN = (std::max)(0.125, g_wavePeriodQN * 0.5);
    const double hi = (std::max)(v0, v1);
    const double lo = (std::min)(v0, v1);
    const bool startHigh = (v0 >= v1);

    int step = 0;
    for (double q = qn0; q <= qn1 + 1e-6 && step < 256; q += halfPeriodQN, ++step) {
        const double qt = (std::min)(q, qn1);
        const double sec = TimeMap2_QNToTime ? TimeMap2_QNToTime(nullptr, qt) : (qt * 0.5);
        const bool isHi = ((step % 2 == 0) == startHigh);
        const double val = isHi ? hi : lo;
        int shape = 0;
        if (tool == EnvTool::Sine) shape = 2;       // Slow start/end 余弦曲线
        else if (tool == EnvTool::Square) shape = 1; // Square 阶梯
        nodes.push_back(GeneratedNode{sec, val, shape, 0.0});
        if (qt >= qn1 - 1e-6) break;
    }
    return nodes;
}

std::vector<EnvPointData> ReadEnvelopePoints(TrackEnvelope* env, const EnvelopeDomain& dom) {
    std::vector<EnvPointData> pts;
    if (!env || !CountEnvelopePoints || !GetEnvelopePoint) return pts;
    const int n = CountEnvelopePoints(env);
    pts.reserve(static_cast<size_t>((std::max)(0, n)));
    for (int i = 0; i < n; ++i) {
        EnvPointData pt;
        pt.index = i;
        if (GetEnvelopePoint(env, i, &pt.time, &pt.rawValue, &pt.shape, &pt.tension, &pt.selected)) {
            pt.norm = RawToNorm(dom, pt.rawValue);
            pts.push_back(pt);
        }
    }
    return pts;
}

void CommitGeneratedNodes(
    TrackEnvelope* env,
    const EnvelopeDomain& dom,
    const std::vector<GeneratedNode>& nodes,
    const char* undoDesc) {
    if (!env || nodes.empty() || !InsertEnvelopePoint || !DeleteEnvelopePointRange || !Envelope_SortPoints) return;

    double minT = nodes.front().time;
    double maxT = nodes.back().time;
    for (const auto& n : nodes) {
        minT = (std::min)(minT, n.time);
        maxT = (std::max)(maxT, n.time);
    }

    ScopedUndoBlock undo(undoDesc);
    DeleteEnvelopePointRange(env, minT - 0.0005, maxT + 0.0005);
    bool noSort = true;
    for (const auto& n : nodes) {
        InsertEnvelopePoint(env, n.time, NormToRaw(dom, n.norm), n.shape, n.tension, false, &noSort);
    }
    Envelope_SortPoints(env);
    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();
}

void SimplifyEnvelopePoints(void* editor, TrackEnvelope* env) {
    if (!env || !CountEnvelopePoints || !GetEnvelopePoint || !DeleteEnvelopePointRange || !InsertEnvelopePoint || !Envelope_SortPoints) {
        SetToast("当前通道尚未绑定可压缩的包络", editor);
        return;
    }
    const EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
    const auto pts = ReadEnvelopePoints(env, dom);
    if (pts.size() <= 3) {
        SetToast("当前包络已非常精简，无需抽稀", editor);
        return;
    }

    bool allSquare = true;
    for (const auto& p : pts) {
        if (p.shape != 1) {
            allSquare = false;
            break;
        }
    }

    std::vector<std::pair<double, double>> simp;
    if (allSquare) {
        simp.reserve(pts.size());
        for (const auto& p : pts) {
            if (!simp.empty() && std::abs(simp.back().first - p.time) < 1e-4) {
                simp.back().second = p.norm;
            } else if (!simp.empty() && std::abs(simp.back().second - p.norm) < 1e-4) {
                continue;
            } else {
                simp.emplace_back(p.time, p.norm);
            }
        }
    } else {
        std::vector<std::pair<double, double>> src;
        src.reserve(pts.size());
        for (const auto& p : pts) src.emplace_back(p.time, p.norm);
        simp = SimplifyCurveRdp(src, 0.015);
    }
    if (simp.size() >= pts.size()) {
        SetToast("未检测到可合并的冗余点", editor);
        return;
    }

    ScopedUndoBlock undo("RMF：包络抽稀瘦身");
    DeleteEnvelopePointRange(env, pts.front().time - 0.001, pts.back().time + 0.001);
    bool noSort = true;
    const int outShape = allSquare ? 1 : 0;
    for (const auto& p : simp) {
        InsertEnvelopePoint(env, p.first, NormToRaw(dom, p.second), outShape, 0.0, false, &noSort);
    }
    Envelope_SortPoints(env);
    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();

    const int pct = static_cast<int>(std::round(100.0 * (1.0 - static_cast<double>(simp.size()) / static_cast<double>(pts.size()))));
    char buf[128] = {};
    sprintf_s(buf, sizeof(buf), "抽稀完成：%zu -> %zu 点（精简 %d%%）", pts.size(), simp.size(), pct);
    SetToast(buf, editor);
}

void ConvertTakeCcToSparseEnvelope(void* editor, int ccNum) {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!GetEditorContext(editor, take, item, track) || !take || !track ||
        !MIDI_CountEvts || !MIDI_GetCC || !MIDI_GetProjTimeFromPPQPos) {
        SetToast("未找到活动的 MIDI 片段", editor);
        return;
    }

    int noteCnt = 0, ccCnt = 0, txtCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &txtCnt);
    if (ccCnt <= 0) {
        SetToast("当前 MIDI 片段内无 CC 事件可转换", editor);
        return;
    }

    std::vector<std::pair<double, double>> ccPts;
    std::vector<int> matched;
    for (int i = 0; i < ccCnt; ++i) {
        bool sel = false, muted = false;
        double ppq = 0.0;
        int chanmsg = 0, chan = 0, msg2 = 0, msg3 = 0;
        if (MIDI_GetCC(take, i, &sel, &muted, &ppq, &chanmsg, &chan, &msg2, &msg3)) {
            if (chanmsg == 0xB0 && msg2 == ccNum) {
                ccPts.emplace_back(MIDI_GetProjTimeFromPPQPos(take, ppq), static_cast<double>(msg3) / 127.0);
                matched.push_back(i);
            }
        }
    }
    if (ccPts.empty()) {
        SetToast("当前片段未包含 " + FormatCcShortName(ccNum) + " 数据", editor);
        return;
    }

    ScopedUndoBlock undo("RMF：将密集 MIDI CC 转为稀疏轨道包络");
    TrackEnvelope* env = EnsureReaControlMidiEnvelopeForCc(track, ccNum);
    if (!env) {
        SetToast("未能挂载 ReaControlMIDI，请检查内置插件", editor);
        return;
    }
    const EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
    std::stable_sort(ccPts.begin(), ccPts.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    const bool isPedal = IsSwitchPedalCc(ccNum);
    std::vector<std::pair<double, double>> sparse;
    if (isPedal) {
        // 踏板开关 CC64..69：合并同时间戳双点并剔除连续同值，保持方波阶跃 100% 精准
        std::vector<std::pair<double, double>> collapsed;
        collapsed.reserve(ccPts.size());
        for (const auto& p : ccPts) {
            if (!collapsed.empty() && std::abs(collapsed.back().first - p.first) < 1e-4) {
                collapsed.back().second = p.second;
            } else {
                collapsed.push_back(p);
            }
        }
        for (const auto& p : collapsed) {
            if (!sparse.empty() && std::abs(sparse.back().second - p.second) < 1e-4) continue;
            sparse.push_back(p);
        }
    } else {
        sparse = SimplifyCurveRdp(ccPts, 0.015);
    }

    DeleteEnvelopePointRange(env, ccPts.front().first - 0.001, ccPts.back().first + 0.001);
    bool noSort = true;
    const int ptShape = isPedal ? 1 : 0;
    if (isPedal && !sparse.empty() && sparse.front().second > 0.01 && sparse.front().first > 0.002 &&
        CountEnvelopePoints && CountEnvelopePoints(env) == 0) {
        InsertEnvelopePoint(env, (std::max)(0.0, sparse.front().first - 0.002), NormToRaw(dom, 0.0), 1, 0.0, false, &noSort);
    }
    for (const auto& p : sparse) {
        InsertEnvelopePoint(env, p.first, NormToRaw(dom, p.second), ptShape, 0.0, false, &noSort);
    }
    Envelope_SortPoints(env);

    if (MIDI_DeleteCC) {
        for (auto it = matched.rbegin(); it != matched.rend(); ++it) {
            MIDI_DeleteCC(take, *it);
        }
        if (MIDI_Sort) MIDI_Sort(take);
    }
    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();

    BindLaneExplicitEnvelope(track, ccNum, env);
    char buf[128] = {};
    sprintf_s(buf, sizeof(buf), "%s 已转稀疏包络：%zu CC -> %zu 矢量点",
              FormatCcShortName(ccNum).c_str(), matched.size(), sparse.size());
    SetToast(buf, editor);
}

// ============================================================================
// 曲线预览采样辅助（LICE 绘制抛物线/正弦/三角/方波实时预览）
// ============================================================================
double EvalPreviewSegment(double u, double v0, double v1, int shape, double tension) noexcept {
    u = std::clamp(u, 0.0, 1.0);
    if (shape == 1) return (u < 1.0) ? v0 : v1;
    if (shape == 2) {
        const double s = 0.5 - 0.5 * std::cos(u * kPi);
        return v0 + (v1 - v0) * s;
    }
    if (shape == 5) {
        const double t = std::clamp(tension, -0.95, 0.95);
        const double mid = (v0 + v1) * 0.5 + t * (v1 - v0) * 0.5;
        const double omt = 1.0 - u;
        return omt * omt * v0 + 2.0 * omt * u * mid + u * u * v1;
    }
    return v0 + (v1 - v0) * u;
}

void DrawLiceRectOutline(void* bmp, int x, int y, int w, int h, uint32_t color, float alpha = 1.0f) noexcept {
    if (w <= 0 || h <= 0) return;
    g_lice.lineInt(bmp, x, y, x + w - 1, y, color, alpha, 0, false);
    g_lice.lineInt(bmp, x + w - 1, y, x + w - 1, y + h - 1, color, alpha, 0, false);
    g_lice.lineInt(bmp, x + w - 1, y + h - 1, x, y + h - 1, color, alpha, 0, false);
    g_lice.lineInt(bmp, x, y + h - 1, x, y, color, alpha, 0, false);
}

SelectedSpan ComputeSelectedSpan(void* editor, const std::vector<EnvPointData>& pts) {
    SelectedSpan span;
    for (const auto& p : pts) {
        if (!p.selected) continue;
        if (span.count == 0) {
            span.minT = p.time;
            span.maxT = p.time;
        } else {
            span.minT = (std::min)(span.minT, p.time);
            span.maxT = (std::max)(span.maxT, p.time);
        }
        span.points.push_back(p);
        ++span.count;
    }
    if (span.count > 0) {
        span.minX = static_cast<int>(std::round(EditorProjTimeToX(editor, span.minT)));
        span.maxX = static_cast<int>(std::round(EditorProjTimeToX(editor, span.maxT)));
        if (span.maxX - span.minX < 16) {
            const int mid = (span.minX + span.maxX) / 2;
            span.minX = mid - 8;
            span.maxX = mid + 8;
        }
    }
    return span;
}

// ============================================================================
// 原生 LICE 离屏绘制：将包络曲线直接绘制进 REAPER 自己的原生 CC 通道内
// ============================================================================
void RenderNativeEnvelopeLane(
    void* editor,
    void* liceBmp,
    int viewW,
    int laneIdx,
    int laneTopY,
    int laneH,
    MediaItem* item,
    const ResolvedLaneEnv& laneEnv) {
    if (!g_lice.Ready() || !liceBmp || viewW <= 4) return;
    const int divH = GetLaneDividerHeight(editor);
    const int y0 = laneTopY + divH;
    const int y1 = laneTopY + laneH;
    const int innerH = y1 - y0;
    if (innerH < 12) return;

    const RECT rc{0, y0, viewW, y1};

    // 1. 干净浅灰纸质感背景（与 scale-assistant 的钢琴卷帘 & CC 通道配色严格统一）
    int itemX0 = 0;
    int itemX1 = viewW;
    if (item && GetMediaItemInfo_Value) {
        const double st = GetMediaItemInfo_Value(item, "D_POSITION");
        const double en = st + GetMediaItemInfo_Value(item, "D_LENGTH");
        itemX0 = static_cast<int>(std::round(EditorProjTimeToX(editor, st)));
        itemX1 = static_cast<int>(std::round(EditorProjTimeToX(editor, en)));
    }
    const int clampX0 = std::clamp(itemX0, 0, viewW);
    const int clampX1 = std::clamp(itemX1, 0, viewW);

    const uint32_t colBgOut = LiceRgb(198, 198, 198);
    const uint32_t colBgIn = LiceRgb(230, 230, 230);
    g_lice.fillRect(liceBmp, 0, y0, viewW, innerH, colBgOut, 1.0f, 0);
    if (clampX1 > clampX0) {
        g_lice.fillRect(liceBmp, clampX0, y0, clampX1 - clampX0, innerH, colBgIn, 1.0f, 0);
    }

    // 2. 极简中线参考（与原生 CC 通道和主界面包络一致，不画多余横线）
    {
        const int midY = static_cast<int>(std::round(NormToLaneY(0.5, rc)));
        if (midY > y0 + 2 && midY < y1 - 2) {
            g_lice.lineInt(liceBmp, 0, midY, viewW - 1, midY, LiceRgb(194, 198, 204), 1.0f, 0, false);
        }
    }

    // 3. 垂直小节线 / 拍线（严格对齐 REAPER 时间轴，单像素无漂移）
    const double tLeft = EditorXToProjTime(editor, 0.0);
    const double tRight = EditorXToProjTime(editor, static_cast<double>(viewW));
    if (tRight > tLeft + 1e-4 && TimeMap2_timeToBeats && TimeMap2_beatsToTime) {
        int mStart = 0, mEnd = 0;
        TimeMap2_timeToBeats(nullptr, tLeft, &mStart, nullptr, nullptr, nullptr);
        TimeMap2_timeToBeats(nullptr, tRight, &mEnd, nullptr, nullptr, nullptr);

        const uint32_t colBar = LiceRgb(160, 165, 173);
        const uint32_t colBeat = LiceRgb(204, 207, 212);
        const int maxMeasures = (std::min)(mEnd + 1, mStart + 256);
        for (int m = (std::max)(0, mStart - 1); m <= maxMeasures; ++m) {
            const double tBar = TimeMap2_beatsToTime(nullptr, 0.0, &m);
            const int bx = static_cast<int>(std::round(EditorProjTimeToX(editor, tBar)));
            if (bx >= 0 && bx < viewW) {
                g_lice.lineInt(liceBmp, bx, y0, bx, y1 - 1, colBar, 1.0f, 0, false);
            }
            int nextM = m + 1;
            const double tNext = TimeMap2_beatsToTime(nullptr, 0.0, &nextM);
            const int nx = static_cast<int>(std::round(EditorProjTimeToX(editor, tNext)));
            if (nx - bx >= 44) {
                int cml = 4;
                TimeMap2_timeToBeats(nullptr, tBar + 1e-4, nullptr, &cml, nullptr, nullptr);
                cml = std::clamp(cml, 1, 16);
                for (int b = 1; b < cml; ++b) {
                    const double tBeat = TimeMap2_beatsToTime(nullptr, static_cast<double>(b), &m);
                    const int px = static_cast<int>(std::round(EditorProjTimeToX(editor, tBeat)));
                    if (px >= 0 && px < viewW) {
                        g_lice.lineInt(liceBmp, px, y0, px, y1 - 1, colBeat, 1.0f, 0, false);
                    }
                }
            }
        }
    }

    // 4. 绘制原生 REAPER 风格包络曲线（主界面包络同系绿 + Cubase 选中高亮带与顶部手柄 + 干净控制点）
    if (laneEnv.env && Envelope_Evaluate) {
        const EnvelopeDomain dom = GetEnvelopeDomainCached(laneEnv.env, false);

        // 4a. Cubase 风格选中点高亮垂直带 + 顶部居中垂直移动手柄（选区清晰醒目，带内任意处可整体拖动或 Alt+拖复制）
        if (CountEnvelopePoints && GetEnvelopePoint) {
            const auto allPts = ReadEnvelopePoints(laneEnv.env, dom);
            const SelectedSpan sel = ComputeSelectedSpan(editor, allPts);
            if (sel.count >= 2) {
                const int bx0 = std::clamp(sel.minX - 2, 0, viewW - 1);
                const int bx1 = std::clamp(sel.maxX + 2, 0, viewW - 1);
                if (bx1 > bx0 + 2) {
                    g_lice.fillRect(liceBmp, bx0, y0, bx1 - bx0, innerH, LiceRgb(255, 255, 255), 0.42f, 0);
                    g_lice.lineInt(liceBmp, bx0, y0, bx0, y1 - 1, LiceRgb(255, 255, 255), 0.90f, 0, false);
                    g_lice.lineInt(liceBmp, bx1, y0, bx1, y1 - 1, LiceRgb(255, 255, 255), 0.90f, 0, false);
                    // 顶部居中手柄（仿 Cubase `- - - -` 抓手：拖拽即可纯垂直整体抬升/压低选中区间）
                    const int midX = (bx0 + bx1) / 2;
                    const int hx0 = std::clamp(midX - 15, bx0 + 2, viewW - 2);
                    const int hx1 = std::clamp(midX + 15, hx0 + 4, (std::min)(bx1 - 2, viewW - 1));
                    g_lice.fillRect(liceBmp, hx0, y0 + 1, hx1 - hx0, 5, LiceRgb(58, 66, 78), 0.92f, 0);
                    for (int gx = hx0 + 4; gx <= hx1 - 5; gx += 6) {
                        g_lice.fillRect(liceBmp, gx, y0 + 3, 3, 2, LiceRgb(242, 246, 250), 0.95f, 0);
                    }
                }
            }
        }

        const uint32_t colFill = LiceRgb(34, 166, 98);   // 与 REAPER 主界面包络同系绿
        const uint32_t colCurve = LiceRgb(25, 135, 84);  // 清晰主曲线
        const int baseY = static_cast<int>(std::round(NormToLaneY(0.0, rc)));

        const int stepPx = 2;
        int prevX = -1;
        int prevY = -1;
        for (int x = 0; x <= viewW; x += stepPx) {
            const int sx = (std::min)(x, viewW - 1);
            const double t = EditorXToProjTime(editor, static_cast<double>(sx));
            double val = 0.0, d1 = 0.0, d2 = 0.0, d3 = 0.0;
            Envelope_Evaluate(laneEnv.env, t, 48000.0, 0, &val, &d1, &d2, &d3);
            const double norm = RawToNorm(dom, val);
            const int py = std::clamp(static_cast<int>(std::round(NormToLaneY(norm, rc))), y0 + 2, y1 - 2);

            if (baseY > py) {
                g_lice.fillRect(liceBmp, sx, py, stepPx, baseY - py, colFill, 0.13f, 0);
            }
            if (prevX >= 0) {
                g_lice.lineInt(liceBmp, prevX, prevY, sx, py, colCurve, 1.0f, 0, true);
                if (py + 1 < y1 - 1 && prevY + 1 < y1 - 1) {
                    g_lice.lineInt(liceBmp, prevX, prevY + 1, sx, py + 1, colCurve, 0.55f, 0, true);
                }
            }
            prevX = sx;
            prevY = py;
        }

        // 悬停线段高亮（原生 REAPER 反馈：提示可直接上下拖拽线段或 Alt+拖弯曲）
        if (g_hoverEditor == editor && g_hoverLaneIdx == laneIdx && g_hoverSegIdx >= 0 &&
            CountEnvelopePoints && GetEnvelopePoint) {
            const int ptCount = CountEnvelopePoints(laneEnv.env);
            if (g_hoverSegIdx + 1 < ptCount) {
                double tA = 0, vA = 0, tnA = 0, tB = 0, vB = 0, tnB = 0;
                int shA = 0, shB = 0;
                bool sA = false, sB = false;
                if (GetEnvelopePoint(laneEnv.env, g_hoverSegIdx, &tA, &vA, &shA, &tnA, &sA) &&
                    GetEnvelopePoint(laneEnv.env, g_hoverSegIdx + 1, &tB, &vB, &shB, &tnB, &sB)) {
                    const int xA = static_cast<int>(std::round(EditorProjTimeToX(editor, tA)));
                    const int xB = static_cast<int>(std::round(EditorProjTimeToX(editor, tB)));
                    const int segs = std::clamp(std::abs(xB - xA) / 4, 2, 48);
                    const double nA = RawToNorm(dom, vA);
                    const double nB = RawToNorm(dom, vB);
                    int pX = xA;
                    int pY = std::clamp(static_cast<int>(std::round(NormToLaneY(nA, rc))), y0 + 2, y1 - 2);
                    const uint32_t colSegHi = LiceRgb(16, 178, 108);
                    for (int s = 1; s <= segs; ++s) {
                        const double u = static_cast<double>(s) / static_cast<double>(segs);
                        const double t = tA + (tB - tA) * u;
                        const double nv = EvalPreviewSegment(u, nA, nB, shA, tnA);
                        const int cX = static_cast<int>(std::round(EditorProjTimeToX(editor, t)));
                        const int cY = std::clamp(static_cast<int>(std::round(NormToLaneY(nv, rc))), y0 + 2, y1 - 2);
                        g_lice.lineInt(liceBmp, pX, pY, cX, cY, colSegHi, 1.0f, 0, true);
                        g_lice.lineInt(liceBmp, pX, pY - 1, cX, cY - 1, colSegHi, 0.70f, 0, true);
                        pX = cX;
                        pY = cY;
                    }
                }
            }
        }

        if (CountEnvelopePoints && GetEnvelopePoint) {
            const int ptCount = CountEnvelopePoints(laneEnv.env);
            for (int i = 0; i < ptCount; ++i) {
                double ptTime = 0.0, rawVal = 0.0, tension = 0.0;
                int shape = 0;
                bool selected = false;
                if (!GetEnvelopePoint(laneEnv.env, i, &ptTime, &rawVal, &shape, &tension, &selected)) continue;
                const int px = static_cast<int>(std::round(EditorProjTimeToX(editor, ptTime)));
                if (px < -6 || px > viewW + 6) continue;
                const int py = std::clamp(static_cast<int>(std::round(NormToLaneY(RawToNorm(dom, rawVal), rc))), y0 + 3, y1 - 3);
                const bool hovered = (g_hoverEditor == editor && g_hoverLaneIdx == laneIdx && g_hoverPointIdx == i);
                // 原生 REAPER 圆润节点风格（未选中实心绿点，选中/悬停白心亮环）
                const uint32_t edgeCol = (selected || hovered) ? LiceRgb(16, 128, 78) : LiceRgb(20, 112, 68);
                const uint32_t fillCol = selected ? LiceRgb(255, 255, 255) : (hovered ? LiceRgb(236, 253, 245) : LiceRgb(32, 160, 96));
                if (selected || hovered) {
                    g_lice.fillRect(liceBmp, px - 3, py - 2, 7, 5, edgeCol, 1.0f, 0);
                    g_lice.fillRect(liceBmp, px - 2, py - 3, 5, 7, edgeCol, 1.0f, 0);
                    g_lice.fillRect(liceBmp, px - 2, py - 1, 5, 3, fillCol, 1.0f, 0);
                    g_lice.fillRect(liceBmp, px - 1, py - 2, 3, 5, fillCol, 1.0f, 0);
                } else {
                    g_lice.fillRect(liceBmp, px - 2, py - 1, 5, 3, edgeCol, 1.0f, 0);
                    g_lice.fillRect(liceBmp, px - 1, py - 2, 3, 5, edgeCol, 1.0f, 0);
                    g_lice.fillRect(liceBmp, px - 1, py - 1, 3, 3, fillCol, 1.0f, 0);
                }
            }
        }
    } else {
        // 尚未绘制前仅显示一条极简静音基线，保持与原生 CC 通道一样的干净画布
        const int baseY = static_cast<int>(std::round(NormToLaneY(0.0, rc)));
        g_lice.lineInt(liceBmp, 0, baseY, viewW - 1, baseY, LiceRgb(34, 166, 98), 0.45f, 0, false);
    }

    // 5. 若当前通道正在拖拽框选、Alt复制或曲线工具，绘制实时预览
    if (g_drag.active && g_drag.editor == editor && g_drag.laneIdx == laneIdx) {
        if (g_drag.copyDragging && !g_drag.copyOrigPoints.empty() && g_drag.movedPastThreshold) {
            const double dt = g_drag.curTime - g_drag.startTime;
            const double dn = g_drag.curNorm - g_drag.startNorm;
            const uint32_t colCopy = LiceRgb(14, 148, 126);
            int cMinX = viewW, cMaxX = 0;
            for (const auto& p : g_drag.copyOrigPoints) {
                const int cx = static_cast<int>(std::round(EditorProjTimeToX(editor, (std::max)(0.0, p.time + dt))));
                cMinX = (std::min)(cMinX, cx);
                cMaxX = (std::max)(cMaxX, cx);
            }
            const int rx0 = std::clamp(cMinX - 2, 0, viewW - 1);
            const int rx1 = std::clamp(cMaxX + 2, 0, viewW - 1);
            if (rx1 > rx0 + 2) {
                g_lice.fillRect(liceBmp, rx0, y0, rx1 - rx0, innerH, LiceRgb(20, 184, 166), 0.14f, 0);
                g_lice.lineInt(liceBmp, rx0, y0, rx0, y1 - 1, colCopy, 0.80f, 0, false);
                g_lice.lineInt(liceBmp, rx1, y0, rx1, y1 - 1, colCopy, 0.80f, 0, false);
            }
            for (size_t i = 0; i + 1 < g_drag.copyOrigPoints.size(); ++i) {
                const auto& a = g_drag.copyOrigPoints[i];
                const auto& b = g_drag.copyOrigPoints[i + 1];
                const double tA = (std::max)(0.0, a.time + dt);
                const double tB = (std::max)(0.0, b.time + dt);
                const double nA = std::clamp(a.norm + dn, 0.0, 1.0);
                const double nB = std::clamp(b.norm + dn, 0.0, 1.0);
                const int xA = static_cast<int>(std::round(EditorProjTimeToX(editor, tA)));
                const int xB = static_cast<int>(std::round(EditorProjTimeToX(editor, tB)));
                const int segs = std::clamp(std::abs(xB - xA) / 3, 2, 48);
                int pX = xA;
                int pY = std::clamp(static_cast<int>(std::round(NormToLaneY(nA, rc))), y0 + 2, y1 - 2);
                for (int s = 1; s <= segs; ++s) {
                    const double u = static_cast<double>(s) / static_cast<double>(segs);
                    const double t = tA + (tB - tA) * u;
                    const double nv = EvalPreviewSegment(u, nA, nB, a.shape, a.tension);
                    const int cX = static_cast<int>(std::round(EditorProjTimeToX(editor, t)));
                    const int cY = std::clamp(static_cast<int>(std::round(NormToLaneY(nv, rc))), y0 + 2, y1 - 2);
                    g_lice.lineInt(liceBmp, pX, pY, cX, cY, colCopy, 1.0f, 0, true);
                    g_lice.lineInt(liceBmp, pX, pY + 1, cX, cY + 1, colCopy, 0.55f, 0, true);
                    pX = cX;
                    pY = cY;
                }
            }
            for (const auto& p : g_drag.copyOrigPoints) {
                const int nx = static_cast<int>(std::round(EditorProjTimeToX(editor, (std::max)(0.0, p.time + dt))));
                const int ny = std::clamp(static_cast<int>(std::round(NormToLaneY(std::clamp(p.norm + dn, 0.0, 1.0), rc))), y0 + 3, y1 - 3);
                g_lice.fillRect(liceBmp, nx - 2, ny - 2, 5, 5, LiceRgb(240, 253, 250), 1.0f, 0);
                DrawLiceRectOutline(liceBmp, nx - 2, ny - 2, 5, 5, colCopy, 1.0f);
            }
        } else if (g_drag.marqueeSelecting) {
            if (!g_drag.rightButtonDrag || g_drag.movedPastThreshold) {
                const int rx0 = static_cast<int>((std::min)(g_drag.startPt.x, g_drag.curPt.x));
                const int ry0 = std::clamp(static_cast<int>((std::min)(g_drag.startPt.y, g_drag.curPt.y)), y0, y1 - 1);
                const int rx1 = static_cast<int>((std::max)(g_drag.startPt.x, g_drag.curPt.x));
                const int ry1 = std::clamp(static_cast<int>((std::max)(g_drag.startPt.y, g_drag.curPt.y)), y0, y1 - 1);
                g_lice.fillRect(liceBmp, rx0, ry0, rx1 - rx0, ry1 - ry0, LiceRgb(36, 44, 56), 0.14f, 0);
                DrawLiceRectOutline(liceBmp, rx0, ry0, rx1 - rx0, ry1 - ry0, LiceRgb(68, 80, 98), 0.90f);
            }
        } else if (g_drag.tool == EnvTool::Erase) {
            const int rx0 = std::clamp(static_cast<int>((std::min)(g_drag.startPt.x, g_drag.curPt.x)), 0, viewW - 1);
            const int rx1 = std::clamp(static_cast<int>((std::max)(g_drag.startPt.x, g_drag.curPt.x)), 0, viewW - 1);
            g_lice.fillRect(liceBmp, rx0, y0, (std::max)(2, rx1 - rx0), innerH, LiceRgb(220, 38, 38), 0.16f, 0);
            DrawLiceRectOutline(liceBmp, rx0, y0, (std::max)(2, rx1 - rx0), innerH, LiceRgb(220, 38, 38), 0.8f);
        } else if (g_drag.tool != EnvTool::Select) {
            const auto preview = BuildToolNodes(
                g_drag.tool, g_drag.startTime, g_drag.startNorm,
                g_drag.curTime, g_drag.curNorm, g_drag.pencilStroke,
                IsSwitchPedalCc(g_drag.laneType) ? 1 : 0);
            // 与原生包络同色系青绿实时预览（松手即 1:1 落盘，消除突兀橙线割裂感）
            const uint32_t colPrev = LiceRgb(16, 148, 92);
            if (preview.size() >= 2) {
                for (size_t i = 0; i + 1 < preview.size(); ++i) {
                    const auto& a = preview[i];
                    const auto& b = preview[i + 1];
                    const int xA = static_cast<int>(std::round(EditorProjTimeToX(editor, a.time)));
                    const int xB = static_cast<int>(std::round(EditorProjTimeToX(editor, b.time)));
                    const int segs = std::clamp(std::abs(xB - xA) / 3, 2, 48);
                    int pX = xA;
                    int pY = std::clamp(static_cast<int>(std::round(NormToLaneY(a.norm, rc))), y0 + 2, y1 - 2);
                    for (int s = 1; s <= segs; ++s) {
                        const double u = static_cast<double>(s) / static_cast<double>(segs);
                        const double t = a.time + (b.time - a.time) * u;
                        const double nv = EvalPreviewSegment(u, a.norm, b.norm, a.shape, a.tension);
                        const int cX = static_cast<int>(std::round(EditorProjTimeToX(editor, t)));
                        const int cY = std::clamp(static_cast<int>(std::round(NormToLaneY(nv, rc))), y0 + 2, y1 - 2);
                        g_lice.lineInt(liceBmp, pX, pY, cX, cY, colPrev, 1.0f, 0, true);
                        g_lice.lineInt(liceBmp, pX, pY + 1, cX, cY + 1, colPrev, 0.55f, 0, true);
                        pX = cX;
                        pY = cY;
                    }
                }
            }
            for (const auto& n : preview) {
                const int nx = static_cast<int>(std::round(EditorProjTimeToX(editor, n.time)));
                const int ny = std::clamp(static_cast<int>(std::round(NormToLaneY(n.norm, rc))), y0 + 3, y1 - 3);
                g_lice.fillRect(liceBmp, nx - 2, ny - 2, 5, 5, LiceRgb(240, 253, 244), 1.0f, 0);
                DrawLiceRectOutline(liceBmp, nx - 2, ny - 2, 5, 5, colPrev, 1.0f);
            }
        }

        // 拖拽节点/线段/绘制时，在光标旁显示紧凑原生数值读数
        if (!g_drag.marqueeSelecting && innerH >= 24 && g_lice.TextReady()) {
            const int fontPx = std::clamp(11 * GetEditorDpiScale256(editor) / 256, 11, 13);
            if (void* font = EnsureBadgeFont(fontPx)) {
                char valBuf[64] = {};
                if (g_drag.copyDragging) {
                    const int dPct = static_cast<int>(std::round((g_drag.curNorm - g_drag.startNorm) * 100.0));
                    sprintf_s(valBuf, sizeof(valBuf), "复制 %zu 点 (%+d%%)", g_drag.copyOrigPoints.size(), dPct);
                } else if (g_drag.blockMoving) {
                    const int dPct = static_cast<int>(std::round((g_drag.curNorm - g_drag.startNorm) * 100.0));
                    sprintf_s(valBuf, sizeof(valBuf), g_drag.blockMoveVerticalOnly ? "垂直 %+d%%" : "移动 %+d%%", dPct);
                } else if (g_drag.hitSegIdx >= 0 && g_drag.segBendMode) {
                    const double dy = static_cast<double>(g_drag.startPt.y - g_drag.curPt.y);
                    const double tn = std::clamp(g_drag.segOrigTension + dy / 90.0, -0.95, 0.95);
                    sprintf_s(valBuf, sizeof(valBuf), "曲率 %+.2f", tn);
                } else if (laneEnv.ccNum >= 0 && laneEnv.ccNum <= 127) {
                    const int ccVal = std::clamp(static_cast<int>(std::round(g_drag.curNorm * 127.0)), 0, 127);
                    sprintf_s(valBuf, sizeof(valBuf), "CC%d: %d", laneEnv.ccNum, ccVal);
                } else {
                    const int pct = std::clamp(static_cast<int>(std::round(g_drag.curNorm * 100.0)), 0, 100);
                    sprintf_s(valBuf, sizeof(valBuf), "%d%%", pct);
                }
                const int tx = std::clamp(static_cast<int>(g_drag.curPt.x) + 10, 6, (std::max)(6, viewW - 76));
                const int ty = std::clamp(static_cast<int>(g_drag.curPt.y) - fontPx - 6, y0 + 2, (std::max)(y0 + 2, y1 - fontPx - 4));
                g_lice.fillRect(liceBmp, tx - 3, ty - 1, 68, fontPx + 4, LiceRgb(38, 42, 48), 0.86f, 0);
                RECT tr{tx, ty, tx + 64, ty + fontPx + 3};
                g_lice.setTextColor(font, LiceRgb(235, 240, 245));
                g_lice.drawText(font, liceBmp, valBuf, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
            }
        }
    }

    // 6. 极简无干扰提示：仅在切换工具/抽稀后短暂闪现提示，或悬停本通道时轻淡显示当前工具名
    if (innerH >= 22 && g_lice.TextReady()) {
        const ULONGLONG now = GetTickCount64();
        const bool showToast = (!g_toastText.empty() && now < g_toastExpireMs);
        const bool isActiveLane = (g_hoverEditor == editor && g_hoverLaneIdx == laneIdx) ||
                                  (g_drag.active && g_drag.editor == editor && g_drag.laneIdx == laneIdx);
        if (showToast || isActiveLane) {
            const int fontPx = std::clamp(11 * GetEditorDpiScale256(editor) / 256, 11, 14);
            if (void* font = EnsureBadgeFont(fontPx)) {
                const std::string tag = showToast ? g_toastText : std::string(ToolDisplayName(g_activeTool));
                RECT tr{8, y0 + 2, viewW - 8, (std::min)(y0 + fontPx + 6, y1 - 2)};
                g_lice.setTextColor(font, showToast ? LiceRgb(21, 115, 71) : LiceRgb(108, 117, 125));
                g_lice.drawText(font, liceBmp, tag.c_str(), -1, &tr, DT_RIGHT | DT_TOP | DT_SINGLELINE | DT_NOPREFIX);
            }
        }
    }
}

// ============================================================================
// 原生 Win32 菜单构建器（用于左侧原生通道下拉菜单注入 & 通道内右键菜单）
// ============================================================================
UINT RegisterMenuAction(UINT& nextId, MenuEntryAction act) {
    const UINT id = nextId++;
    g_menuActions[id] = std::move(act);
    return id;
}

void AppendMenuTextW(HMENU menu, UINT flags, UINT_PTR idOrSub, const std::string& utf8) {
    const std::wstring w = Utf8ToWide(utf8);
    AppendMenuW(menu, flags, idOrSub, w.c_str());
}

HMENU BuildEnvelopeBindingSubmenu(MediaTrack* track, int laneType, const ResolvedLaneEnv& cur, UINT& nextId) {
    HMENU sub = CreatePopupMenu();
    if (!sub) return nullptr;

    // 0. 最近触碰的本轨 VST/FX 旋钮（在音源界面拧一下任意参数即可一键绑定，省去翻找！）
    if (track && GetLastTouchedFX && GetTrack && TrackFX_GetFXName && TrackFX_GetParamName) {
        int trNum = 0, fxNum = -1, pNum = -1;
        if (GetLastTouchedFX(&trNum, &fxNum, &pNum) && trNum > 0 && fxNum >= 0 && pNum >= 0) {
            if (GetTrack(nullptr, trNum - 1) == track) {
                char fxName[128] = {};
                char pName[128] = {};
                if (TrackFX_GetFXName(track, fxNum, fxName, static_cast<int>(sizeof(fxName))) &&
                    TrackFX_GetParamName(track, fxNum, pNum, pName, static_cast<int>(sizeof(pName)))) {
                    MenuEntryAction act;
                    act.kind = MenuEntryAction::Kind::BindFxParam;
                    act.fxIdx = fxNum;
                    act.paramIdx = pNum;
                    const UINT id = RegisterMenuAction(nextId, std::move(act));
                    AppendMenuTextW(sub, MF_STRING, id, std::string("⚡  最近触碰: ") + fxName + " · " + pName);
                    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
                }
            }
        }
    }

    // 1. 现有已激活的轨道包络列表
    int envCount = (track && CountTrackEnvelopes && GetTrackEnvelope) ? CountTrackEnvelopes(track) : 0;
    if (envCount > 0) {
        for (int i = 0; i < envCount; ++i) {
            TrackEnvelope* e = GetTrackEnvelope(track, i);
            if (!e) continue;
            const EnvelopeDomain dom = GetEnvelopeDomainCached(e, false);
            const int ptN = CountEnvelopePoints ? CountEnvelopePoints(e) : 0;
            char label[256] = {};
            sprintf_s(label, sizeof(label), "%s  (%d 点)", dom.name.c_str(), ptN);
            MenuEntryAction act;
            act.kind = MenuEntryAction::Kind::BindTrackEnv;
            act.env = e;
            const UINT id = RegisterMenuAction(nextId, std::move(act));
            const UINT flags = MF_STRING | ((cur.env == e) ? MF_CHECKED : 0);
            AppendMenuTextW(sub, flags, id, label);
        }
        AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
    }

    // 2. 全部 128 个 MIDI CC 稀疏包络（常用 CC + CC0..127 全覆盖）
    {
        HMENU ccRoot = CreatePopupMenu();
        constexpr int kCommonCcs[] = {1, 11, 7, 10, 2, 64, 71, 74};
        for (int cc : kCommonCcs) {
            MenuEntryAction act;
            act.kind = MenuEntryAction::Kind::BindCommonCcEnv;
            act.intVal = cc;
            AppendMenuTextW(ccRoot, MF_STRING, RegisterMenuAction(nextId, std::move(act)), FormatCcShortName(cc));
        }
        AppendMenuW(ccRoot, MF_SEPARATOR, 0, nullptr);
        for (int grp = 0; grp < 4; ++grp) {
            const int ccStart = grp * 32;
            const int ccEnd = ccStart + 31;
            HMENU grpSub = CreatePopupMenu();
            for (int cc = ccStart; cc <= ccEnd; ++cc) {
                MenuEntryAction act;
                act.kind = MenuEntryAction::Kind::BindCommonCcEnv;
                act.intVal = cc;
                AppendMenuTextW(grpSub, MF_STRING, RegisterMenuAction(nextId, std::move(act)), FormatCcShortName(cc));
            }
            char title[32] = {};
            sprintf_s(title, sizeof(title), "CC %02d - %02d", ccStart, ccEnd);
            AppendMenuTextW(ccRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(grpSub), title);
        }
        AppendMenuTextW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(ccRoot), "🎚️  MIDI CC 稀疏包络（全部 CC 0-127）");
    }

    // 3. 当前轨所有 VST 音源 / FX 插件完整参数列表（无 48 个截断限制，超出 36 个自动分组分页）
    if (track && TrackFX_GetCount && TrackFX_GetFXName && TrackFX_GetNumParams && TrackFX_GetParamName) {
        const int fxCnt = TrackFX_GetCount(track);
        HMENU fxRoot = CreatePopupMenu();
        int shownFx = 0;
        for (int fx = 0; fx < fxCnt; ++fx) {
            char fxName[256] = {};
            TrackFX_GetFXName(track, fx, fxName, static_cast<int>(sizeof(fxName)));
            // 内部 CC 桥接已在上方 CC0-127 菜单中统一暴露，避免污染 VST 音源参数列表
            if (std::strstr(fxName, "RMF Sparse CC") != nullptr || std::strstr(fxName, "RMF_SparseCC") != nullptr) {
                continue;
            }
            const int totalParams = (std::min)(TrackFX_GetNumParams(track, fx), 1024);
            if (totalParams <= 0) continue;

            HMENU paramSub = CreatePopupMenu();
            if (totalParams <= 36) {
                for (int p = 0; p < totalParams; ++p) {
                    char pName[128] = {};
                    if (!TrackFX_GetParamName(track, fx, p, pName, static_cast<int>(sizeof(pName)))) continue;
                    MenuEntryAction act;
                    act.kind = MenuEntryAction::Kind::BindFxParam;
                    act.fxIdx = fx;
                    act.paramIdx = p;
                    AppendMenuTextW(paramSub, MF_STRING, RegisterMenuAction(nextId, std::move(act)), pName);
                }
            } else {
                constexpr int kPage = 32;
                for (int start = 0; start < totalParams; start += kPage) {
                    const int end = (std::min)(totalParams, start + kPage);
                    HMENU pageSub = CreatePopupMenu();
                    for (int p = start; p < end; ++p) {
                        char pName[128] = {};
                        if (!TrackFX_GetParamName(track, fx, p, pName, static_cast<int>(sizeof(pName)))) continue;
                        MenuEntryAction act;
                        act.kind = MenuEntryAction::Kind::BindFxParam;
                        act.fxIdx = fx;
                        act.paramIdx = p;
                        char itemLabel[160] = {};
                        sprintf_s(itemLabel, sizeof(itemLabel), "%03d. %s", p + 1, pName);
                        AppendMenuTextW(pageSub, MF_STRING, RegisterMenuAction(nextId, std::move(act)), itemLabel);
                    }
                    char pgTitle[64] = {};
                    sprintf_s(pgTitle, sizeof(pgTitle), "参数 %d - %d", start + 1, end);
                    AppendMenuTextW(paramSub, MF_POPUP, reinterpret_cast<UINT_PTR>(pageSub), pgTitle);
                }
            }
            AppendMenuTextW(fxRoot, MF_POPUP, reinterpret_cast<UINT_PTR>(paramSub), fxName);
            ++shownFx;
        }
        if (shownFx > 0) {
            AppendMenuTextW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(fxRoot), "⚙️  VST 音源 / FX 插件参数");
        } else {
            DestroyMenu(fxRoot);
        }
    }

    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);

    // 4. CC 自动显示为稀疏包络总开关 + 单通道回退原版 MIDI CC
    {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::ToggleAutoCcEnv;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        AppendMenuTextW(sub, MF_STRING | (g_autoMapCcToEnvelope ? MF_CHECKED : 0), id,
                        "🎛️  CC 通道默认以稀疏包络显示");
    }
    if (cur.isEnvelopeLane) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::UnbindToRawCc;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        AppendMenuTextW(sub, MF_STRING, id, "↩️  本通道恢复为普通 MIDI CC / 力度");
    }
    if (laneType >= 0 && laneType <= 127) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::ConvertTakeCc;
        act.intVal = laneType;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        AppendMenuTextW(sub, MF_STRING, id, "🔄  转换片段 " + FormatCcShortName(laneType) + " 为稀疏包络并清空原 CC");
    }
    return sub;
}

HMENU BuildCubaseToolsSubmenu(UINT& nextId) {
    HMENU sub = CreatePopupMenu();
    if (!sub) return nullptr;
    struct ToolItem { EnvTool tool; const char* text; };
    constexpr ToolItem kItems[] = {
        {EnvTool::Select, "🖱️  对象选择 / 框选 / 拖点 / 拖线段\t1"},
        {EnvTool::Pencil, "✏️  画笔（单调手绘 + 自动抽稀）\t2"},
        {EnvTool::Line, "📏  线（2 点直线）\t3"},
        {EnvTool::Parabola, "〰️  抛物线（2 点原生 Bezier）\t4"},
        {EnvTool::Sine, "📈  正弦波（Slow Start/End）\t5"},
        {EnvTool::Triangle, "📐  三角波\t6"},
        {EnvTool::Square, "📶  方波（Square 阶梯）\t7"},
        {EnvTool::Erase, "🧹  擦除工具\t8"},
    };
    for (const auto& it : kItems) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::SetTool;
        act.intVal = static_cast<int>(it.tool);
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        AppendMenuTextW(sub, MF_STRING | (g_activeTool == it.tool ? MF_CHECKED : 0), id, it.text);
    }

    AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);

    // 网格吸附子菜单
    HMENU snapSub = CreatePopupMenu();
    struct SnapItem { double qn; const char* text; };
    constexpr SnapItem kSnaps[] = {
        {0.0, "自由（不吸附）"},
        {0.125, "1/32 音符"},
        {0.25, "1/16 音符"},
        {0.5, "1/8 音符"},
        {1.0, "1/4 音符（1 拍）"},
        {2.0, "1/2 音符"},
        {4.0, "1 小节"},
    };
    for (const auto& s : kSnaps) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::SetSnap;
        act.dblVal = s.qn;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        const bool chk = std::abs(g_snapQN - s.qn) < 0.01;
        AppendMenuTextW(snapSub, MF_STRING | (chk ? MF_CHECKED : 0), id, s.text);
    }
    AppendMenuTextW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(snapSub), "🧲  网格吸附精度");

    // 抛物线弯曲度预设
    HMENU tensSub = CreatePopupMenu();
    struct TensItem { double v; const char* text; };
    constexpr TensItem kTens[] = {
        {-0.75, "强上凸 (-0.75)"},
        {-0.45, "柔和上凸 (-0.45)"},
        {0.0, "线性 (0.00)"},
        {0.55, "柔和下凹 (+0.55，默认)"},
        {0.85, "强指数下凹 (+0.85)"},
    };
    for (const auto& t : kTens) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::SetTension;
        act.dblVal = t.v;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        const bool chk = std::abs(g_parabolaTension - t.v) < 0.05;
        AppendMenuTextW(tensSub, MF_STRING | (chk ? MF_CHECKED : 0), id, t.text);
    }
    AppendMenuTextW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(tensSub), "〰️  抛物线弯曲度（或 Alt+滚轮）");

    // 波形周期预设
    HMENU perSub = CreatePopupMenu();
    struct PerItem { double qn; const char* text; };
    constexpr PerItem kPers[] = {
        {0.25, "1/16 拍"},
        {0.5, "1/8 拍"},
        {1.0, "1 拍（默认）"},
        {2.0, "2 拍"},
        {4.0, "1 小节"},
    };
    for (const auto& p : kPers) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::SetWavePeriod;
        act.dblVal = p.qn;
        const UINT id = RegisterMenuAction(nextId, std::move(act));
        const bool chk = std::abs(g_wavePeriodQN - p.qn) < 0.05;
        AppendMenuTextW(perSub, MF_STRING | (chk ? MF_CHECKED : 0), id, p.text);
    }
    AppendMenuTextW(sub, MF_POPUP, reinterpret_cast<UINT_PTR>(perSub), "📈  正弦/三角/方波周期（或 Alt+滚轮）");

    return sub;
}

bool ExecuteMenuAction(void* editor, int laneType, TrackEnvelope* curEnv, UINT cmd) {
    auto it = g_menuActions.find(cmd);
    if (it == g_menuActions.end()) return false;
    const MenuEntryAction act = it->second;

    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    GetEditorContext(editor, take, item, track);

    switch (act.kind) {
        case MenuEntryAction::Kind::BindTrackEnv:
            if (track && act.env) {
                BindLaneExplicitEnvelope(track, laneType, act.env);
                SetToast("通道已切换为包络：" + GetEnvelopeDomainCached(act.env, true).name, editor);
            }
            return true;
        case MenuEntryAction::Kind::BindFxParam:
            if (track && GetFXEnvelope && act.fxIdx >= 0 && act.paramIdx >= 0) {
                ScopedUndoBlock undo("RMF：在钢琴卷帘绑定 FX 参数包络");
                if (TrackEnvelope* e = GetFXEnvelope(track, act.fxIdx, act.paramIdx, true)) {
                    BindLaneExplicitEnvelope(track, laneType, e);
                    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
                    if (UpdateArrange) UpdateArrange();
                    SetToast("已绑定 FX 包络：" + GetEnvelopeDomainCached(e, true).name, editor);
                }
            }
            return true;
        case MenuEntryAction::Kind::BindCommonCcEnv:
            if (track) {
                ScopedUndoBlock undo("RMF：绑定 ReaControlMIDI 稀疏 CC 包络");
                if (TrackEnvelope* e = EnsureReaControlMidiEnvelopeForCc(track, act.intVal)) {
                    BindLaneExplicitEnvelope(track, laneType, e);
                    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
                    if (UpdateArrange) UpdateArrange();
                    SetToast("已绑定 " + FormatCcShortName(act.intVal) + " 稀疏包络", editor);
                }
            }
            return true;
        case MenuEntryAction::Kind::UnbindToRawCc:
            if (track) {
                UnbindLaneToRawCc(track, laneType);
                SetToast("本通道已恢复为普通 MIDI CC / 力度显示", editor);
            }
            return true;
        case MenuEntryAction::Kind::ToggleAutoCcEnv:
            g_autoMapCcToEnvelope = !g_autoMapCcToEnvelope;
            SaveProjectBindings();
            SetToast(g_autoMapCcToEnvelope ? "已开启：CC 通道默认显示为稀疏包络" : "已关闭：CC 通道默认显示普通 MIDI CC", editor);
            return true;
        case MenuEntryAction::Kind::SetTool:
            g_activeTool = static_cast<EnvTool>(std::clamp(act.intVal, 0, 7));
            SaveProjectBindings();
            SetToast(std::string("包络工具：") + ToolDisplayName(g_activeTool), editor);
            return true;
        case MenuEntryAction::Kind::SetSnap:
            g_snapQN = act.dblVal;
            SaveProjectBindings();
            SetToast(std::string("吸附精度：") + SnapDisplayName(g_snapQN), editor);
            return true;
        case MenuEntryAction::Kind::SetTension:
            g_parabolaTension = act.dblVal;
            SaveProjectBindings();
            InvalidateEditorLanes(editor);
            return true;
        case MenuEntryAction::Kind::SetWavePeriod:
            g_wavePeriodQN = act.dblVal;
            SaveProjectBindings();
            InvalidateEditorLanes(editor);
            return true;
        case MenuEntryAction::Kind::SimplifyEnv:
            SimplifyEnvelopePoints(editor, curEnv);
            return true;
        case MenuEntryAction::Kind::ConvertTakeCc:
            ConvertTakeCcToSparseEnvelope(editor, act.intVal);
            return true;
        case MenuEntryAction::Kind::DeleteSelectedPts:
            if (curEnv && CountEnvelopePoints && GetEnvelopePoint && DeleteEnvelopePointEx && Envelope_SortPoints) {
                const int n = CountEnvelopePoints(curEnv);
                std::vector<int> del;
                for (int i = 0; i < n; ++i) {
                    double t = 0, v = 0, tn = 0;
                    int sh = 0;
                    bool sel = false;
                    if (GetEnvelopePoint(curEnv, i, &t, &v, &sh, &tn, &sel) && sel) del.push_back(i);
                }
                if (!del.empty()) {
                    ScopedUndoBlock undo("RMF：删除选中包络点");
                    for (auto rit = del.rbegin(); rit != del.rend(); ++rit) {
                        DeleteEnvelopePointEx(curEnv, -1, *rit);
                    }
                    Envelope_SortPoints(curEnv);
                    if (UpdateArrange) UpdateArrange();
                    InvalidateEditorLanes(editor);
                }
            }
            return true;
        case MenuEntryAction::Kind::ClearVisiblePts:
            if (curEnv && DeleteEnvelopePointRange && Envelope_SortPoints) {
                HWND edHwnd = GetEditorHwnd(editor);
                RECT mvRc = {};
                if (HWND mv = edHwnd ? GetDlgItem(edHwnd, 1001) : nullptr) {
                    GetClientRect(mv, &mvRc);
                    const double t0 = EditorXToProjTime(editor, 0.0);
                    const double t1 = EditorXToProjTime(editor, static_cast<double>(mvRc.right));
                    ScopedUndoBlock undo("RMF：清空可见范围内包络点");
                    DeleteEnvelopePointRange(curEnv, t0, t1);
                    Envelope_SortPoints(curEnv);
                    if (UpdateArrange) UpdateArrange();
                    InvalidateEditorLanes(editor);
                }
            }
            return true;
        case MenuEntryAction::Kind::None:
            break;
    }
    return false;
}

void ShowEnvelopeLaneContextMenu(void* editor, HWND midiViewHwnd, int laneType, const ResolvedLaneEnv& laneEnv, POINT screenPt) {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    GetEditorContext(editor, take, item, track);

    g_menuActions.clear();
    UINT nextId = 50000;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    // 顶层直接给出包络工具与参数绑定（与用户 Emoji Menu 语言包完全统一）
    if (HMENU toolsSub = BuildCubaseToolsSubmenu(nextId)) {
        AppendMenuTextW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(toolsSub), "✏️  工具（包络绘制工具）");
    }
    if (HMENU envSub = BuildEnvelopeBindingSubmenu(track, laneType, laneEnv, nextId)) {
        AppendMenuTextW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(envSub), "🎛️  切换本通道包络 / FX 参数");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    if (laneEnv.env) {
        {
            MenuEntryAction act;
            act.kind = MenuEntryAction::Kind::SimplifyEnv;
            AppendMenuTextW(menu, MF_STRING, RegisterMenuAction(nextId, std::move(act)), "✨  抽稀瘦身当前包络（合并冗余点）");
        }
        {
            MenuEntryAction act;
            act.kind = MenuEntryAction::Kind::DeleteSelectedPts;
            AppendMenuTextW(menu, MF_STRING, RegisterMenuAction(nextId, std::move(act)), "🗑️  删除选中包络点\tDel");
        }
        {
            MenuEntryAction act;
            act.kind = MenuEntryAction::Kind::ClearVisiblePts;
            AppendMenuTextW(menu, MF_STRING, RegisterMenuAction(nextId, std::move(act)), "🧹  清空当前视图范围内包络点");
        }
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    }

    if (laneType >= 0 && laneType <= 127) {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::ConvertTakeCc;
        act.intVal = laneType;
        AppendMenuTextW(menu, MF_STRING, RegisterMenuAction(nextId, std::move(act)),
                        "🔄  一键将片段 " + FormatCcShortName(laneType) + " 转为稀疏包络并清空原 CC");
    }
    {
        MenuEntryAction act;
        act.kind = MenuEntryAction::Kind::UnbindToRawCc;
        AppendMenuTextW(menu, MF_STRING, RegisterMenuAction(nextId, std::move(act)), "↩️  本通道恢复为普通 MIDI CC 显示");
    }

    const UINT cmd = static_cast<UINT>(TrackPopupMenu(
        menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
        screenPt.x, screenPt.y, 0, midiViewHwnd, nullptr));
    DestroyMenu(menu);

    if (cmd != 0) {
        ExecuteMenuAction(editor, laneType, laneEnv.env, cmd);
    }
    g_menuActions.clear();
}

// ============================================================================
// midiview 子类化：仅在包络绑定通道内部拦截鼠标，音符区/分隔条/普通CC 100% 透传
// ============================================================================
int HitTestEnvelopePointPx(void* editor, const std::vector<EnvPointData>& pts, const RECT& rc, POINT pt) noexcept {
    int best = -1;
    double bestDist2 = 81.0; // 9px 命中半径
    for (const auto& p : pts) {
        const double px = EditorProjTimeToX(editor, p.time);
        const double py = NormToLaneY(p.norm, rc);
        const double dx = static_cast<double>(pt.x) - px;
        const double dy = static_cast<double>(pt.y) - py;
        const double d2 = dx * dx + dy * dy;
        if (d2 < bestDist2) {
            bestDist2 = d2;
            best = p.index;
        }
    }
    return best;
}

int HitTestEnvelopeSegmentPx(void* editor, const std::vector<EnvPointData>& pts, const RECT& rc, POINT pt) noexcept {
    if (pts.size() < 2) return -1;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        const double x0 = EditorProjTimeToX(editor, pts[i].time);
        const double x1 = EditorProjTimeToX(editor, pts[i + 1].time);
        if (pt.x < x0 + 6.0 || pt.x > x1 - 6.0 || x1 - x0 < 14.0) continue;
        const double u = (static_cast<double>(pt.x) - x0) / (x1 - x0);
        const double nv = EvalPreviewSegment(u, pts[i].norm, pts[i + 1].norm, pts[i].shape, pts[i].tension);
        const double cy = NormToLaneY(nv, rc);
        if (std::abs(static_cast<double>(pt.y) - cy) <= 10.0) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool HitTestEnvelopeLaneAtPoint(
    void* editor,
    HWND midiViewHwnd,
    POINT pt,
    int& outLaneIdx,
    int& outLaneType,
    RECT& outInnerRc,
    MediaTrack*& outTrack,
    ResolvedLaneEnv& outResolved) {
    outLaneIdx = -1;
    outLaneType = -999;
    outTrack = nullptr;
    outResolved = {};
    if (!g_modEnabled || !editor || !g_abi.valid || !g_abi.hitTestVelLane) return false;

    int laneTopY = 0, laneH = 0;
    const int laneIdx = g_abi.hitTestVelLane(editor, pt.y, &laneTopY, &laneH, 0);
    if (laneIdx < 0) return false;

    // 关键：顶部 9px 通道分隔条完全留给 REAPER 原生拖拽高度，绝不拦截！
    const int divH = GetLaneDividerHeight(editor);
    if (pt.y < laneTopY + divH) return false;

    const int laneType = GetCCLaneType(editor, laneIdx);
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    if (!GetEditorContext(editor, take, item, outTrack) || !outTrack) return false;

    outResolved = ResolveLaneEnvelope(outTrack, laneType, take);
    if (!outResolved.isEnvelopeLane) return false;

    RECT mvRc = {};
    GetClientRect(midiViewHwnd, &mvRc);
    outLaneIdx = laneIdx;
    outLaneType = laneType;
    outInnerRc = RECT{0, laneTopY + divH, mvRc.right, laneTopY + laneH};
    return true;
}

void RenderGlobalChordAndMarkerStrip(void* editor, void* liceBmp, int viewW) {
    if (!g_lice.Ready() || !g_lice.TextReady() || !liceBmp || viewW < 40) return;
    const int dpi = GetEditorDpiScale256(editor);
    const int rulerH = (dpi << 6) / 256;
    if (rulerH < 44) return;

    const int fontPx = std::clamp(11 * dpi / 256, 11, 14);
    void* font = EnsureBadgeFont(fontPx);
    if (!font) return;

    // 1. 在顶部暗色标尺最上方的空白区 (y = 2..20) 绘制全局 RMF Chord Track 和弦块
    if (CountTracks && GetTrack && GetSetMediaTrackInfo_String && CountTrackMediaItems &&
        GetTrackMediaItem && GetMediaItemInfo_Value && GetSetMediaItemInfo_String) {
        MediaTrack* chordTr = nullptr;
        const int tc = CountTracks(nullptr);
        for (int i = 0; i < tc; ++i) {
            MediaTrack* tr = GetTrack(nullptr, i);
            if (!tr) continue;
            char tag[32] = {};
            if (GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", tag, false) && tag[0] == '1') {
                chordTr = tr;
                break;
            }
            char nm[128] = {};
            if (GetSetMediaTrackInfo_String(tr, "P_NAME", nm, false) && std::strcmp(nm, "RMF Chord Track") == 0) {
                chordTr = tr;
                break;
            }
        }
        if (chordTr) {
            const int ic = CountTrackMediaItems(chordTr);
            const int bandY = 2;
            const int bandH = (std::max)(16, (rulerH - 26) / 2);
            for (int i = 0; i < ic; ++i) {
                MediaItem* it = GetTrackMediaItem(chordTr, i);
                if (!it) continue;
                const double pos = GetMediaItemInfo_Value(it, "D_POSITION");
                const double len = GetMediaItemInfo_Value(it, "D_LENGTH");
                if (len <= 0.01) continue;
                const int x0 = static_cast<int>(std::round(EditorProjTimeToX(editor, pos)));
                const int x1 = static_cast<int>(std::round(EditorProjTimeToX(editor, pos + len)));
                if (x1 < 0 || x0 > viewW) continue;
                const int cx0 = std::clamp(x0, 0, viewW - 1);
                const int cx1 = std::clamp(x1, 0, viewW - 1);
                const int cw = cx1 - cx0;
                if (cw < 6) continue;

                char chordTxt[96] = {};
                if (!GetSetMediaItemInfo_String(it, "P_NOTES", chordTxt, false) || chordTxt[0] == '\0') continue;

                g_lice.fillRect(liceBmp, cx0 + 1, bandY, (std::max)(2, cw - 2), bandH, LiceRgb(46, 82, 128), 0.88f, 0);
                DrawLiceRectOutline(liceBmp, cx0 + 1, bandY, (std::max)(2, cw - 2), bandH, LiceRgb(96, 152, 224), 0.9f);
                if (cw >= 18) {
                    RECT tr{cx0 + 5, bandY, cx1 - 3, bandY + bandH};
                    g_lice.setTextColor(font, LiceRgb(242, 247, 255));
                    g_lice.drawText(font, liceBmp, chordTxt, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
            }
        }
    }

    // 2. 在标尺第二行 (y = 21..37) 绘制全局工程标记与区域名称
    if (EnumProjectMarkers3) {
        const int bandY = 2 + (std::max)(16, (rulerH - 26) / 2) + 1;
        const int bandH = (std::max)(14, rulerH - 24 - bandY);
        if (bandH >= 12) {
            int idx = 0;
            bool isRgn = false;
            double pos = 0.0, rgnEnd = 0.0;
            const char* name = nullptr;
            int num = 0, col = 0;
            while (EnumProjectMarkers3(nullptr, idx, &isRgn, &pos, &rgnEnd, &name, &num, &col) > 0) {
                ++idx;
                const int x0 = static_cast<int>(std::round(EditorProjTimeToX(editor, pos)));
                if (isRgn) {
                    const int x1 = static_cast<int>(std::round(EditorProjTimeToX(editor, rgnEnd)));
                    if (x1 < 0 || x0 > viewW) continue;
                    const int cx0 = std::clamp(x0, 0, viewW - 1);
                    const int cx1 = std::clamp(x1, 0, viewW - 1);
                    if (cx1 - cx0 >= 6) {
                        g_lice.fillRect(liceBmp, cx0 + 1, bandY, cx1 - cx0 - 2, bandH, LiceRgb(48, 108, 86), 0.80f, 0);
                        char label[128] = {};
                        sprintf_s(label, sizeof(label), "%d:%s", num, (name && *name) ? name : "");
                        RECT tr{cx0 + 4, bandY, cx1 - 2, bandY + bandH};
                        g_lice.setTextColor(font, LiceRgb(230, 246, 238));
                        g_lice.drawText(font, liceBmp, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                } else {
                    if (x0 < -4 || x0 > viewW + 4) continue;
                    g_lice.lineInt(liceBmp, x0, bandY, x0, rulerH - 1, LiceRgb(235, 162, 54), 0.9f, 0, false);
                    char label[128] = {};
                    sprintf_s(label, sizeof(label), "M%d %s", num, (name && *name) ? name : "");
                    RECT tr{x0 + 3, bandY, (std::min)(viewW - 2, x0 + 120), bandY + bandH};
                    g_lice.setTextColor(font, LiceRgb(245, 206, 134));
                    g_lice.drawText(font, liceBmp, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
            }
        }
    }
}

TrackEnvelope* EnsureLaneEnvelopeForWrite(MediaTrack* track, int laneType, const ResolvedLaneEnv& resolved) {
    if (resolved.env) return resolved.env;
    if (resolved.isAutoCcMode && laneType >= 0 && laneType <= 127) {
        ScopedUndoBlock undo("RMF：自动挂载 ReaControlMIDI 稀疏 CC 包络");
        TrackEnvelope* env = EnsureReaControlMidiEnvelopeForCc(track, laneType);
        if (env) {
            BindLaneExplicitEnvelope(track, laneType, env);
            if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
        }
        return env;
    }
    return nullptr;
}

void CommitAndFinishDrag(HWND hwnd, void* editor, bool allowRightClickMenu) {
    if (!g_drag.active || g_drag.midiViewHwnd != hwnd) return;

    // 关键：先整体移出并清空 g_drag，再调用 ReleaseCapture()！
    // Windows 的 ReleaseCapture() 会同步触发 WM_CAPTURECHANGED，若先释放捕获会导致 g_drag 被提前清空而无法落盘。
    DragState drag = std::move(g_drag);
    g_drag = {};

    if (GetCapture() == hwnd) {
        ReleaseCapture();
    }

    if (drag.rightButtonDrag) {
        if (!drag.movedPastThreshold) {
            if (allowRightClickMenu) {
                MediaItem_Take* take = nullptr;
                MediaItem* item = nullptr;
                MediaTrack* tr = nullptr;
                if (GetEditorContext(editor, take, item, tr) && tr) {
                    const ResolvedLaneEnv res = ResolveLaneEnvelope(tr, drag.laneType, take);
                    if (res.isEnvelopeLane) {
                        POINT sp = drag.curPt;
                        ClientToScreen(hwnd, &sp);
                        ShowEnvelopeLaneContextMenu(editor, hwnd, drag.laneType, res, sp);
                    }
                }
            }
            InvalidateEditorLanes(editor);
            return;
        }
        // 右键框选（100% 对齐 REAPER 主窗口包络右键框选逻辑）
        if (drag.env && SetEnvelopePoint) {
            const int rx0 = (std::min)(drag.startPt.x, drag.curPt.x);
            const int rx1 = (std::max)(drag.startPt.x, drag.curPt.x);
            const int ry0 = (std::min)(drag.startPt.y, drag.curPt.y);
            const int ry1 = (std::max)(drag.startPt.y, drag.curPt.y);
            const auto pts = ReadEnvelopePoints(drag.env, drag.domain);
            bool noSort = true;
            for (const auto& p : pts) {
                const int px = static_cast<int>(std::round(EditorProjTimeToX(editor, p.time)));
                const int py = static_cast<int>(std::round(NormToLaneY(p.norm, drag.laneInnerRc)));
                const bool inside = (px >= rx0 && px <= rx1 && py >= ry0 && py <= ry1);
                bool sel = drag.additiveMarquee ? (p.selected || inside) : inside;
                SetEnvelopePoint(drag.env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
            }
            if (UpdateArrange) UpdateArrange();
        }
        InvalidateEditorLanes(editor);
        return;
    }

    if (drag.env) {
        if (drag.tool == EnvTool::Select) {
            if (drag.copyDragging) {
                if (!drag.movedPastThreshold) {
                    // Alt + 单击选中节点（未拖动）：保持 REAPER 原生删除该节点习惯
                    if (drag.hitPointIdx >= 0 && DeleteEnvelopePointEx && Envelope_SortPoints) {
                        ScopedUndoBlock undo("RMF：Alt+单击删除包络点");
                        DeleteEnvelopePointEx(drag.env, -1, drag.hitPointIdx);
                        Envelope_SortPoints(drag.env);
                        if (UpdateArrange) UpdateArrange();
                    }
                } else if (!drag.copyOrigPoints.empty() && InsertEnvelopePoint && DeleteEnvelopePointRange && Envelope_SortPoints) {
                    // Cubase 风格 Alt + 拖动复制选中曲线：保留原曲线，在目标位置落盘并自动选中新副本
                    const double dt = drag.curTime - drag.startTime;
                    const double dn = drag.curNorm - drag.startNorm;
                    double minT = 1e18, maxT = -1e18;
                    std::vector<EnvPointData> pasted;
                    pasted.reserve(drag.copyOrigPoints.size());
                    for (const auto& op : drag.copyOrigPoints) {
                        EnvPointData cp = op;
                        cp.time = (std::max)(0.0, op.time + dt);
                        cp.norm = std::clamp(op.norm + dn, 0.0, 1.0);
                        minT = (std::min)(minT, cp.time);
                        maxT = (std::max)(maxT, cp.time);
                        pasted.push_back(cp);
                    }

                    ScopedUndoBlock undo("RMF：Alt+拖动复制包络曲线");
                    if (SetEnvelopePoint && CountEnvelopePoints) {
                        const int curN = CountEnvelopePoints(drag.env);
                        bool noSort = true;
                        for (int i = 0; i < curN; ++i) {
                            bool selFalse = false;
                            SetEnvelopePoint(drag.env, i, nullptr, nullptr, nullptr, nullptr, &selFalse, &noSort);
                        }
                    }
                    if (maxT >= minT) {
                        DeleteEnvelopePointRange(drag.env, minT - 0.0005, maxT + 0.0005);
                    }
                    bool noSort = true;
                    for (const auto& cp : pasted) {
                        InsertEnvelopePoint(drag.env, cp.time, NormToRaw(drag.domain, cp.norm), cp.shape, cp.tension, true, &noSort);
                    }
                    Envelope_SortPoints(drag.env);
                    if (UpdateArrange) UpdateArrange();
                    char msgBuf[96] = {};
                    sprintf_s(msgBuf, sizeof(msgBuf), "已复制 %zu 个包络点", pasted.size());
                    SetToast(msgBuf, editor);
                }
            } else if (drag.blockMoving) {
                if (!drag.movedPastThreshold && !drag.blockMoveVerticalOnly && SetEnvelopePoint) {
                    // 选中带空白处单击（未拖动）：清除选中
                    const auto pts = ReadEnvelopePoints(drag.env, drag.domain);
                    bool noSort = true;
                    for (const auto& p : pts) {
                        if (p.selected) {
                            bool sel = false;
                            SetEnvelopePoint(drag.env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                        }
                    }
                    if (UpdateArrange) UpdateArrange();
                } else if (drag.movedPastThreshold) {
                    ScopedUndoBlock undo("RMF：整体移动选中包络区间");
                    if (Envelope_SortPoints) Envelope_SortPoints(drag.env);
                    if (UpdateArrange) UpdateArrange();
                }
            } else if (drag.marqueeSelecting && SetEnvelopePoint) {
                const auto pts = ReadEnvelopePoints(drag.env, drag.domain);
                bool noSort = true;
                if (!drag.movedPastThreshold) {
                    // 单击空白处：清除所有选中点（若未按 Shift）
                    if (!drag.additiveMarquee) {
                        for (const auto& p : pts) {
                            if (p.selected) {
                                bool sel = false;
                                SetEnvelopePoint(drag.env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                            }
                        }
                    }
                } else {
                    const int rx0 = (std::min)(drag.startPt.x, drag.curPt.x);
                    const int rx1 = (std::max)(drag.startPt.x, drag.curPt.x);
                    const int ry0 = (std::min)(drag.startPt.y, drag.curPt.y);
                    const int ry1 = (std::max)(drag.startPt.y, drag.curPt.y);
                    for (const auto& p : pts) {
                        const int px = static_cast<int>(std::round(EditorProjTimeToX(editor, p.time)));
                        const int py = static_cast<int>(std::round(NormToLaneY(p.norm, drag.laneInnerRc)));
                        const bool inside = (px >= rx0 && px <= rx1 && py >= ry0 && py <= ry1);
                        bool sel = drag.additiveMarquee ? (p.selected || inside) : inside;
                        SetEnvelopePoint(drag.env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                    }
                }
                if (UpdateArrange) UpdateArrange();
            } else if (drag.hitPointIdx >= 0 || drag.hitSegIdx >= 0) {
                ScopedUndoBlock undo("RMF：编辑包络点/线段");
                if (Envelope_SortPoints) Envelope_SortPoints(drag.env);
                if (UpdateArrange) UpdateArrange();
            }
        } else if (drag.tool == EnvTool::Erase) {
            if (DeleteEnvelopePointRange && Envelope_SortPoints) {
                const double t0 = (std::min)(drag.startTime, drag.curTime);
                const double t1 = (std::max)(drag.startTime, drag.curTime);
                ScopedUndoBlock undo("RMF：擦除区间包络点");
                DeleteEnvelopePointRange(drag.env, t0 - 0.01, t1 + 0.01);
                Envelope_SortPoints(drag.env);
                if (UpdateArrange) UpdateArrange();
            }
        } else {
            const auto nodes = BuildToolNodes(
                drag.tool, drag.startTime, drag.startNorm,
                drag.curTime, drag.curNorm, drag.pencilStroke,
                IsSwitchPedalCc(drag.laneType) ? 1 : 0);
            if (!nodes.empty()) {
                std::string undoDesc = std::string("RMF：") + ToolDisplayName(drag.tool) + " 绘制稀疏包络";
                CommitGeneratedNodes(drag.env, drag.domain, nodes, undoDesc.c_str());
                char msgBuf[128] = {};
                sprintf_s(msgBuf, sizeof(msgBuf), "已写入 %zu 个矢量点（%s）", nodes.size(), ToolDisplayName(drag.tool));
                SetToast(msgBuf, editor);
            }
        }
    }

    InvalidateEditorLanes(editor);
}

void ComputeDragTimeBounds(const std::vector<EnvPointData>& pts, int hitIdx, double& outMinDt, double& outMaxDt) noexcept {
    // 计算选中点组可安全移动的时间偏移范围 [outMinDt, outMaxDt]，杜绝拖拽越界导致 REAPER 内部点索引错乱跳动
    outMinDt = -1e9;
    outMaxDt = 1e9;
    const size_t n = pts.size();
    for (size_t i = 0; i < n; ++i) {
        const bool isMoving = (pts[i].selected || pts[i].index == hitIdx);
        if (!isMoving) continue;
        outMinDt = (std::max)(outMinDt, -pts[i].time);
        // 向左查找最近的未选中点
        for (size_t l = i; l > 0; --l) {
            if (!pts[l - 1].selected && pts[l - 1].index != hitIdx) {
                outMinDt = (std::max)(outMinDt, (pts[l - 1].time + 0.002) - pts[i].time);
                break;
            }
        }
        // 向右查找最近的未选中点
        for (size_t r = i + 1; r < n; ++r) {
            if (!pts[r].selected && pts[r].index != hitIdx) {
                outMaxDt = (std::min)(outMaxDt, (pts[r].time - 0.002) - pts[i].time);
                break;
            }
        }
    }
    if (outMinDt > outMaxDt) {
        outMinDt = 0.0;
        outMaxDt = 0.0;
    }
}

void DrawBoldPianoRollCursors(HWND hwnd, void* editor) noexcept {
    if (!hwnd || !editor || !g_abi.valid) return;
    RECT rc = {};
    if (!GetClientRect(hwnd, &rc) || rc.right <= 4 || rc.bottom <= 4) return;
    const int rulerH = (GetEditorDpiScale256(editor) << 6) / 256;
    const int topY = (std::min)(rulerH, static_cast<int>(rc.bottom));

    int editX = -10000;
    if (GetCursorPositionEx) {
        editX = static_cast<int>(std::round(EditorProjTimeToX(editor, GetCursorPositionEx(nullptr))));
    }
    int playX = -10000;
    const bool playing = GetPlayStateEx && ((GetPlayStateEx(nullptr) & 1) != 0);
    if (playing && (GetPlayPosition2Ex || GetPlayPositionEx)) {
        const double playSec = GetPlayPosition2Ex ? GetPlayPosition2Ex(nullptr) : GetPlayPositionEx(nullptr);
        playX = static_cast<int>(std::round(EditorProjTimeToX(editor, playSec)));
    }

    for (auto& rec : g_editors) {
        if (rec.midiViewHwnd == hwnd) {
            rec.lastEditX = editX;
            rec.lastPlayX = playX;
            break;
        }
    }

    HDC hdc = GetDC(hwnd);
    if (!hdc) return;

    // 1. 清晰 2px 编辑光标（深炭黑，浅色纸面钢琴卷帘上清晰醒目）
    const int clientW = static_cast<int>(rc.right);
    if (editX >= 0 && editX < clientW) {
        HBRUSH editBr = CreateSolidBrush(RGB(22, 28, 38));
        RECT er{editX, topY, (std::min)(clientW, editX + 2), rc.bottom};
        FillRect(hdc, &er, editBr);
        DeleteObject(editBr);
    }

    // 2. 醒目 3px 播放线（亮琥珀橙芯 + 清晰边界，一眼锁定播放进度）
    if (playing && playX >= 0 && playX < clientW) {
        HBRUSH edgeBr = CreateSolidBrush(RGB(205, 98, 0));
        HBRUSH coreBr = CreateSolidBrush(RGB(255, 152, 16));
        RECT outer{(std::max)(0, playX - 1), topY, (std::min)(clientW, playX + 2), rc.bottom};
        FillRect(hdc, &outer, edgeBr);
        RECT inner{playX, topY, (std::min)(clientW, playX + 1), rc.bottom};
        FillRect(hdc, &inner, coreBr);
        DeleteObject(coreBr);
        DeleteObject(edgeBr);
    }

    ReleaseDC(hwnd, hdc);
}

void RefreshPlayingMidiViewCursors() noexcept {
    if (!g_abi.valid || !GetPlayStateEx || (!GetPlayPosition2Ex && !GetPlayPositionEx)) return;
    const bool playing = ((GetPlayStateEx(nullptr) & 1) != 0);
    const double playSec = playing ? (GetPlayPosition2Ex ? GetPlayPosition2Ex(nullptr) : GetPlayPositionEx(nullptr)) : -1.0;
    const double editSec = GetCursorPositionEx ? GetCursorPositionEx(nullptr) : -1.0;

    for (auto& rec : g_editors) {
        if (!rec.subclassed || !rec.editor || !rec.midiViewHwnd || !IsWindow(rec.midiViewHwnd) || !IsWindowVisible(rec.midiViewHwnd)) {
            continue;
        }
        RECT rc = {};
        if (!GetClientRect(rec.midiViewHwnd, &rc) || rc.right <= 4) continue;
        const int rulerH = (GetEditorDpiScale256(rec.editor) << 6) / 256;

        const int newPlayX = playing ? static_cast<int>(std::round(EditorProjTimeToX(rec.editor, playSec))) : -10000;
        const int newEditX = (editSec >= 0.0) ? static_cast<int>(std::round(EditorProjTimeToX(rec.editor, editSec))) : -10000;

        auto invalidateStrip = [&](int cx) {
            if (cx >= -6 && cx <= rc.right + 6) {
                RECT sr{(std::max)(0L, static_cast<LONG>(cx - 4)), static_cast<LONG>(rulerH),
                        (std::min)(rc.right, static_cast<LONG>(cx + 5)), rc.bottom};
                InvalidateRect(rec.midiViewHwnd, &sr, FALSE);
            }
        };

        if (newPlayX != rec.lastPlayX) {
            invalidateStrip(rec.lastPlayX);
            invalidateStrip(newPlayX);
            rec.lastPlayX = newPlayX;
        }
        if (newEditX != rec.lastEditX) {
            invalidateStrip(rec.lastEditX);
            invalidateStrip(newEditX);
            rec.lastEditX = newEditX;
        }
    }
}

LRESULT CALLBACK MidiViewEnvelopeSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR /*uIdSubclass*/,
    DWORD_PTR dwRefData) {
    void* editor = reinterpret_cast<void*>(dwRefData);

    if (msg == WM_NCDESTROY) {
        if (g_drag.active && g_drag.midiViewHwnd == hwnd) g_drag = {};
        for (auto& rec : g_editors) {
            if (rec.midiViewHwnd == hwnd) {
                rec.subclassed = false;
                rec.midiViewHwnd = nullptr;
            }
        }
        RemoveWindowSubclass(hwnd, MidiViewEnvelopeSubclassProc, kMidiViewSubclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_PAINT) {
        LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (g_modEnabled && g_abi.valid) {
            DrawBoldPianoRollCursors(hwnd, editor);
        }
        return res;
    }

    if (msg == WM_CAPTURECHANGED) {
        if (g_drag.active && g_drag.midiViewHwnd == hwnd) {
            g_drag = {};
            InvalidateEditorLanes(editor);
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (!g_modEnabled || !g_abi.valid) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT sp = {};
                GetCursorPos(&sp);
                ScreenToClient(hwnd, &sp);
                int laneIdx = -1, laneType = -999;
                RECT innerRc = {};
                MediaTrack* tr = nullptr;
                ResolvedLaneEnv res;
                if (HitTestEnvelopeLaneAtPoint(editor, hwnd, sp, laneIdx, laneType, innerRc, tr, res)) {
                    LPCWSTR cur = IDC_ARROW;
                    if (g_activeTool != EnvTool::Select && g_activeTool != EnvTool::Erase) {
                        cur = IDC_CROSS;
                    } else if (g_hoverEditor == editor && g_hoverLaneIdx == laneIdx) {
                        if (g_hoverPointIdx >= 0 || g_hoverSelZone == 1) {
                            cur = IDC_SIZEALL;
                        } else if (g_hoverSelZone == 2) {
                            cur = IDC_SIZENS;
                        } else if (g_hoverSegIdx >= 0) {
                            cur = ((GetKeyState(VK_MENU) & 0x8000) != 0) ? IDC_HAND : IDC_SIZENS;
                        }
                    }
                    SetCursor(LoadCursorW(nullptr, cur));
                    return TRUE;
                }
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_MOUSEWHEEL: {
            if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
                POINT sp{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                ScreenToClient(hwnd, &sp);
                int laneIdx = -1, laneType = -999;
                RECT innerRc = {};
                MediaTrack* tr = nullptr;
                ResolvedLaneEnv res;
                if (HitTestEnvelopeLaneAtPoint(editor, hwnd, sp, laneIdx, laneType, innerRc, tr, res)) {
                    const short delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    if (g_activeTool == EnvTool::Parabola) {
                        g_parabolaTension = std::clamp(g_parabolaTension + (delta > 0 ? 0.10 : -0.10), -0.95, 0.95);
                    } else if (g_activeTool == EnvTool::Sine || g_activeTool == EnvTool::Triangle || g_activeTool == EnvTool::Square) {
                        constexpr double kPeriods[] = {0.25, 0.5, 1.0, 2.0, 4.0};
                        int idx = 2;
                        for (int i = 0; i < 5; ++i) {
                            if (std::abs(g_wavePeriodQN - kPeriods[i]) < 0.05) idx = i;
                        }
                        idx = std::clamp(idx + (delta > 0 ? -1 : 1), 0, 4);
                        g_wavePeriodQN = kPeriods[idx];
                    }
                    SaveProjectBindings();
                    InvalidateEditorLanes(editor);
                    return 0;
                }
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE) {
                if (g_drag.active && g_drag.midiViewHwnd == hwnd) {
                    g_drag = {};
                    if (GetCapture() == hwnd) ReleaseCapture();
                    InvalidateEditorLanes(editor);
                    return 0;
                }
                if (g_activeTool != EnvTool::Select && g_hoverEditor == editor && g_hoverLaneIdx >= 0) {
                    g_activeTool = EnvTool::Select;
                    SaveProjectBindings();
                    SetToast("包络工具：对象选择", editor);
                    return 0;
                }
            }
            if ((wParam == VK_DELETE || wParam == VK_BACK) && g_hoverEditor == editor && g_hoverLaneIdx >= 0) {
                const int laneType = GetCCLaneType(editor, g_hoverLaneIdx);
                MediaItem_Take* take = nullptr;
                MediaItem* item = nullptr;
                MediaTrack* tr = nullptr;
                if (GetEditorContext(editor, take, item, tr)) {
                    const ResolvedLaneEnv res = ResolveLaneEnvelope(tr, laneType, take);
                    if (res.isEnvelopeLane && res.env && CountEnvelopePoints && GetEnvelopePoint && DeleteEnvelopePointEx && Envelope_SortPoints) {
                        const int n = CountEnvelopePoints(res.env);
                        std::vector<int> del;
                        for (int i = 0; i < n; ++i) {
                            double t = 0, v = 0, tn = 0;
                            int sh = 0;
                            bool sel = false;
                            if (GetEnvelopePoint(res.env, i, &t, &v, &sh, &tn, &sel) && sel) del.push_back(i);
                        }
                        if (!del.empty()) {
                            ScopedUndoBlock undo("RMF：删除选中包络点");
                            for (auto rit = del.rbegin(); rit != del.rend(); ++rit) {
                                DeleteEnvelopePointEx(res.env, -1, *rit);
                            }
                            Envelope_SortPoints(res.env);
                            if (UpdateArrange) UpdateArrange();
                            InvalidateEditorLanes(editor);
                            return 0;
                        }
                    }
                }
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_RBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int laneIdx = -1, laneType = -999;
            RECT innerRc = {};
            MediaTrack* tr = nullptr;
            ResolvedLaneEnv res;
            if (HitTestEnvelopeLaneAtPoint(editor, hwnd, pt, laneIdx, laneType, innerRc, tr, res)) {
                // 原生 REAPER 逻辑：右键拖动 = 框选包络点，右键单击(<5px) = 弹出原生右键菜单！
                SetFocus(hwnd);
                g_drag = {};
                g_drag.active = true;
                g_drag.rightButtonDrag = true;
                g_drag.movedPastThreshold = false;
                g_drag.marqueeSelecting = true;
                g_drag.additiveMarquee = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                g_drag.editor = editor;
                g_drag.midiViewHwnd = hwnd;
                if (HWND edHwnd = GetEditorHwnd(editor)) g_drag.pianoViewHwnd = GetDlgItem(edHwnd, 1003);
                g_drag.track = tr;
                g_drag.laneIdx = laneIdx;
                g_drag.laneType = laneType;
                g_drag.laneInnerRc = innerRc;
                g_drag.env = res.env;
                if (res.env) g_drag.domain = GetEnvelopeDomainCached(res.env, false);
                g_drag.tool = EnvTool::Select;
                g_drag.startPt = pt;
                g_drag.curPt = pt;
                SetCapture(hwnd);
                return 0;
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_RBUTTONUP: {
            if (g_drag.active && g_drag.rightButtonDrag && g_drag.midiViewHwnd == hwnd) {
                g_drag.curPt = POINT{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
                CommitAndFinishDrag(hwnd, editor, true);
                return 0;
            }
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int laneIdx = -1, laneType = -999;
            RECT innerRc = {};
            MediaTrack* tr = nullptr;
            ResolvedLaneEnv res;
            if (HitTestEnvelopeLaneAtPoint(editor, hwnd, pt, laneIdx, laneType, innerRc, tr, res)) {
                POINT sp = pt;
                ClientToScreen(hwnd, &sp);
                ShowEnvelopeLaneContextMenu(editor, hwnd, laneType, res, sp);
                return 0;
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_LBUTTONDBLCLK: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int laneIdx = -1, laneType = -999;
            RECT innerRc = {};
            MediaTrack* tr = nullptr;
            ResolvedLaneEnv res;
            if (!HitTestEnvelopeLaneAtPoint(editor, hwnd, pt, laneIdx, laneType, innerRc, tr, res)) {
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }
            TrackEnvelope* env = EnsureLaneEnvelopeForWrite(tr, laneType, res);
            if (!env || !InsertEnvelopePoint || !DeleteEnvelopePointEx || !Envelope_SortPoints) return 0;

            const EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
            const auto pts = ReadEnvelopePoints(env, dom);
            const int hit = HitTestEnvelopePointPx(editor, pts, innerRc, pt);
            if (hit >= 0) {
                ScopedUndoBlock undo("RMF：双击删除包络点");
                DeleteEnvelopePointEx(env, -1, hit);
                Envelope_SortPoints(env);
            } else {
                const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                const double t = SnapTimeIfEnabled(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);
                const double nv = LaneYToNorm(static_cast<double>(pt.y), innerRc);
                ScopedUndoBlock undo("RMF：双击插入包络点");
                bool noSort = false;
                InsertEnvelopePoint(env, t, NormToRaw(dom, nv), IsSwitchPedalCc(laneType) ? 1 : 0, 0.0, true, &noSort);
            }
            if (UpdateArrange) UpdateArrange();
            InvalidateEditorLanes(editor);
            return 0;
        }

        case WM_LBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int laneIdx = -1, laneType = -999;
            RECT innerRc = {};
            MediaTrack* tr = nullptr;
            ResolvedLaneEnv res;
            if (!HitTestEnvelopeLaneAtPoint(editor, hwnd, pt, laneIdx, laneType, innerRc, tr, res)) {
                // 非包络通道（含原生力度栏 Velocity(-1) / 音符区 / 分隔条）100% 透传给原生 REAPER！
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }

            SetFocus(hwnd);
            TrackEnvelope* env = EnsureLaneEnvelopeForWrite(tr, laneType, res);
            if (!env) return 0;

            const EnvelopeDomain dom = GetEnvelopeDomainCached(env, true);
            const auto pts = ReadEnvelopePoints(env, dom);
            const bool ctrlHeld = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const double t = SnapTimeIfEnabled(EditorXToProjTime(editor, static_cast<double>(pt.x)), shiftHeld);
            const double nv = LaneYToNorm(static_cast<double>(pt.y), innerRc);

            // Cubase + REAPER 融合修饰键快捷操作（在默认选择模式下无缝生效）：
            // - Alt + 左键拖动选中点/选中高亮带 = 复制整段选中包络曲线（保留原曲线，自动选中新副本）
            // - Alt + 左键单击未选中节点 = 立即删除节点
            // - 选中高亮带顶部手柄左键拖动 = 纯垂直整体抬升/压低选中区间
            // - 选中高亮带内部左键拖动 = 整体上下/左右移动选中区间
            // - Shift + 左键单击空白 = 立即插入节点并进入拖动
            // - Ctrl + 左键拖动空白 = 直接稀疏手绘（Pencil）
            // - Ctrl + Alt + 左键拖动 = 直接两点抛物线/直线
            const SelectedSpan selSpan = ComputeSelectedSpan(editor, pts);
            const bool inSelBand = (selSpan.count >= 2 && pt.x >= selSpan.minX - 6 && pt.x <= selSpan.maxX + 6);
            const int selMidX = (selSpan.minX + selSpan.maxX) / 2;
            const bool hitSelTopHandle = (selSpan.count >= 2 && pt.y <= innerRc.top + 12 &&
                                          pt.x >= selMidX - 24 && pt.x <= selMidX + 24);

            EnvTool effTool = g_activeTool;
            if (g_activeTool == EnvTool::Select) {
                const int hitPt = HitTestEnvelopePointPx(editor, pts, innerRc, pt);
                const bool hitSelectedPt = (hitPt >= 0 && hitPt < static_cast<int>(pts.size()) && pts[hitPt].selected);
                if (altHeld && !ctrlHeld && hitPt >= 0 && !hitSelectedPt && DeleteEnvelopePointEx && Envelope_SortPoints) {
                    ScopedUndoBlock undo("RMF：Alt+单击删除包络点");
                    DeleteEnvelopePointEx(env, -1, hitPt);
                    Envelope_SortPoints(env);
                    if (UpdateArrange) UpdateArrange();
                    InvalidateEditorLanes(editor);
                    return 0;
                }
                if (ctrlHeld && hitPt < 0) {
                    effTool = altHeld ? EnvTool::Parabola : EnvTool::Pencil;
                }
            }

            g_drag = {};
            g_drag.active = true;
            g_drag.rightButtonDrag = false;
            g_drag.movedPastThreshold = false;
            g_drag.editor = editor;
            g_drag.midiViewHwnd = hwnd;
            if (HWND edHwnd = GetEditorHwnd(editor)) g_drag.pianoViewHwnd = GetDlgItem(edHwnd, 1003);
            g_drag.track = tr;
            g_drag.laneIdx = laneIdx;
            g_drag.laneType = laneType;
            g_drag.laneInnerRc = innerRc;
            g_drag.env = env;
            g_drag.domain = dom;
            g_drag.tool = effTool;
            g_drag.additiveMarquee = shiftHeld;
            g_drag.startPt = pt;
            g_drag.curPt = pt;
            g_drag.startTime = t;
            g_drag.startNorm = nv;
            g_drag.curTime = t;
            g_drag.curNorm = nv;

            if (effTool == EnvTool::Select) {
                const int hitPt = HitTestEnvelopePointPx(editor, pts, innerRc, pt);
                const bool hitSelectedPt = (hitPt >= 0 && hitPt < static_cast<int>(pts.size()) && pts[hitPt].selected);
                if (altHeld && !ctrlHeld && (hitSelectedPt || inSelBand) && selSpan.count >= 1) {
                    // Cubase 风格 Alt + 拖动复制整个选中包络块
                    g_drag.copyDragging = true;
                    g_drag.hitPointIdx = hitPt;
                    g_drag.copyOrigPoints = selSpan.points;
                } else if (hitPt >= 0) {
                    g_drag.hitPointIdx = hitPt;
                    g_drag.dragOrigPoints = pts;
                    if (SetEnvelopePoint) {
                        if (ctrlHeld) {
                            bool sel = !(hitPt < static_cast<int>(pts.size()) && pts[hitPt].selected);
                            bool noSort = true;
                            SetEnvelopePoint(env, hitPt, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                            g_drag.dragOrigPoints = ReadEnvelopePoints(env, dom);
                        } else {
                            if (!hitSelectedPt) {
                                bool noSort = true;
                                for (const auto& p : pts) {
                                    bool sel = (p.index == hitPt);
                                    SetEnvelopePoint(env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                                }
                                g_drag.dragOrigPoints = ReadEnvelopePoints(env, dom);
                            }
                        }
                    }
                    ComputeDragTimeBounds(g_drag.dragOrigPoints, hitPt, g_drag.dragMinDt, g_drag.dragMaxDt);
                } else if (!shiftHeld && !altHeld && (hitSelTopHandle || inSelBand)) {
                    // Cubase 风格：拖拽顶部手柄（纯垂直整体移动）或选中高亮带内部（整体上下/左右移动）
                    g_drag.blockMoving = true;
                    g_drag.blockMoveVerticalOnly = hitSelTopHandle;
                    g_drag.dragOrigPoints = pts;
                    ComputeDragTimeBounds(g_drag.dragOrigPoints, -1, g_drag.dragMinDt, g_drag.dragMaxDt);
                } else {
                    const int hitSeg = HitTestEnvelopeSegmentPx(editor, pts, innerRc, pt);
                    if (shiftHeld && !altHeld && InsertEnvelopePoint && Envelope_SortPoints) {
                        // Shift+左键单击空白或线段：插入新点并直接拖动（原生 REAPER 习惯）
                        if (SetEnvelopePoint) {
                            bool noSort = true;
                            for (const auto& p : pts) {
                                if (p.selected) {
                                    bool sel = false;
                                    SetEnvelopePoint(env, p.index, nullptr, nullptr, nullptr, nullptr, &sel, &noSort);
                                }
                            }
                        }
                        bool noSort = false;
                        InsertEnvelopePoint(env, t, NormToRaw(dom, nv), IsSwitchPedalCc(laneType) ? 1 : 0, 0.0, true, &noSort);
                        const auto afterPts = ReadEnvelopePoints(env, dom);
                        int newIdx = HitTestEnvelopePointPx(editor, afterPts, innerRc, pt);
                        g_drag.hitPointIdx = newIdx;
                        g_drag.dragOrigPoints = afterPts;
                        ComputeDragTimeBounds(g_drag.dragOrigPoints, newIdx, g_drag.dragMinDt, g_drag.dragMaxDt);
                        if (UpdateArrange) UpdateArrange();
                    } else if (hitSeg >= 0 && hitSeg + 1 < static_cast<int>(pts.size())) {
                        // 原生 REAPER 线段编辑：直接拖动 = 整体上下移动线段，Alt+拖动 = 弯曲 Bezier 曲率
                        g_drag.hitSegIdx = hitSeg;
                        g_drag.segBendMode = altHeld;
                        g_drag.segOrigTension = pts[hitSeg].tension;
                        g_drag.segOrigNorm0 = pts[hitSeg].norm;
                        g_drag.segOrigNorm1 = pts[hitSeg + 1].norm;
                    } else {
                        g_drag.marqueeSelecting = true;
                    }
                }
            } else if (effTool == EnvTool::Pencil) {
                g_drag.pencilStroke.emplace_back(EditorXToProjTime(editor, static_cast<double>(pt.x)), nv);
            }

            SetCapture(hwnd);
            InvalidateEditorLanes(editor);
            return 0;
        }

        case WM_MOUSEMOVE: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            if (g_drag.active && g_drag.midiViewHwnd == hwnd) {
                // 防呆保护：若外部窗口抢占导致松开消息丢失，检测到按键已松开即自动提交，永不卡死预览线！
                const bool btnStillDown = g_drag.rightButtonDrag ? ((wParam & MK_RBUTTON) != 0) : ((wParam & MK_LBUTTON) != 0);
                if (!btnStillDown) {
                    g_drag.curPt = pt;
                    CommitAndFinishDrag(hwnd, editor, false);
                    return 0;
                }

                const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                g_drag.curPt = pt;
                if (!g_drag.movedPastThreshold) {
                    const int dx = std::abs(pt.x - g_drag.startPt.x);
                    const int dy = std::abs(pt.y - g_drag.startPt.y);
                    if (dx >= 4 || dy >= 4) g_drag.movedPastThreshold = true;
                }
                g_drag.curTime = SnapTimeIfEnabled(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);
                g_drag.curNorm = LaneYToNorm(static_cast<double>(pt.y), g_drag.laneInnerRc);

                if (!g_drag.rightButtonDrag) {
                    if (g_drag.tool == EnvTool::Select && g_drag.env) {
                        if (g_drag.copyDragging) {
                            // Alt+拖动复制模式：原包络保持不变，仅实时重绘副本幽灵预览
                        } else if ((g_drag.blockMoving || g_drag.hitPointIdx >= 0) && SetEnvelopePoint) {
                            // 钳制 dt 在相邻未选中点安全区间内，保证索引零错乱、拖动丝滑跟手
                            const double rawDt = g_drag.blockMoveVerticalOnly ? 0.0 : (g_drag.curTime - g_drag.startTime);
                            const double dt = std::clamp(rawDt, g_drag.dragMinDt, g_drag.dragMaxDt);
                            const double dn = g_drag.curNorm - g_drag.startNorm;
                            bool noSort = true;
                            for (const auto& op : g_drag.dragOrigPoints) {
                                if (!op.selected && op.index != g_drag.hitPointIdx) continue;
                                double nt = (std::max)(0.0, op.time + dt);
                                double nv = NormToRaw(g_drag.domain, std::clamp(op.norm + dn, 0.0, 1.0));
                                SetEnvelopePoint(g_drag.env, op.index, &nt, &nv, nullptr, nullptr, nullptr, &noSort);
                            }
                            if (UpdateArrange) UpdateArrange();
                        } else if (g_drag.hitSegIdx >= 0 && SetEnvelopePoint) {
                            if (g_drag.segBendMode) {
                                const double dy = static_cast<double>(g_drag.startPt.y - pt.y);
                                double newTension = std::clamp(g_drag.segOrigTension + dy / 90.0, -0.95, 0.95);
                                int bezShape = 5;
                                bool noSort = true;
                                SetEnvelopePoint(g_drag.env, g_drag.hitSegIdx, nullptr, nullptr, &bezShape, &newTension, nullptr, &noSort);
                            } else {
                                // 原生 REAPER 线段整体上下拖拽
                                const double dn = g_drag.curNorm - g_drag.startNorm;
                                double nv0 = NormToRaw(g_drag.domain, std::clamp(g_drag.segOrigNorm0 + dn, 0.0, 1.0));
                                double nv1 = NormToRaw(g_drag.domain, std::clamp(g_drag.segOrigNorm1 + dn, 0.0, 1.0));
                                bool noSort = true;
                                SetEnvelopePoint(g_drag.env, g_drag.hitSegIdx, nullptr, &nv0, nullptr, nullptr, nullptr, &noSort);
                                SetEnvelopePoint(g_drag.env, g_drag.hitSegIdx + 1, nullptr, &nv1, nullptr, nullptr, nullptr, &noSort);
                            }
                            if (UpdateArrange) UpdateArrange();
                        }
                    } else if (g_drag.tool == EnvTool::Pencil) {
                        g_drag.pencilStroke.emplace_back(EditorXToProjTime(editor, static_cast<double>(pt.x)), g_drag.curNorm);
                    }
                }

                InvalidateEditorLanes(editor);
                return 0;
            }

            // 非拖拽悬停：仅更新高亮节点/线段，且仅在命中状态改变时重绘（杜绝鼠标移动触发无意义重绘！）
            int laneIdx = -1, laneType = -999;
            RECT innerRc = {};
            MediaTrack* tr = nullptr;
            ResolvedLaneEnv res;
            int newHoverPt = -1;
            int newHoverSeg = -1;
            int newHoverSelZone = 0;
            int newHoverLane = -1;
            if (HitTestEnvelopeLaneAtPoint(editor, hwnd, pt, laneIdx, laneType, innerRc, tr, res)) {
                newHoverLane = laneIdx;
                if (res.env && g_activeTool == EnvTool::Select) {
                    const EnvelopeDomain dom = GetEnvelopeDomainCached(res.env, false);
                    const auto pts = ReadEnvelopePoints(res.env, dom);
                    newHoverPt = HitTestEnvelopePointPx(editor, pts, innerRc, pt);
                    if (newHoverPt < 0) {
                        const SelectedSpan sel = ComputeSelectedSpan(editor, pts);
                        if (sel.count >= 2 && pt.x >= sel.minX - 6 && pt.x <= sel.maxX + 6) {
                            const int midX = (sel.minX + sel.maxX) / 2;
                            newHoverSelZone = (pt.y <= innerRc.top + 12 && pt.x >= midX - 24 && pt.x <= midX + 24) ? 2 : 1;
                        } else {
                            newHoverSeg = HitTestEnvelopeSegmentPx(editor, pts, innerRc, pt);
                        }
                    }
                }
            }
            if (g_hoverEditor != editor || g_hoverLaneIdx != newHoverLane ||
                g_hoverPointIdx != newHoverPt || g_hoverSegIdx != newHoverSeg || g_hoverSelZone != newHoverSelZone) {
                const bool needRepaint = (g_hoverPointIdx != newHoverPt) || (g_hoverSegIdx != newHoverSeg);
                g_hoverEditor = (newHoverLane >= 0) ? editor : nullptr;
                g_hoverLaneIdx = newHoverLane;
                g_hoverPointIdx = newHoverPt;
                g_hoverSegIdx = newHoverSeg;
                g_hoverSelZone = newHoverSelZone;
                if (needRepaint) InvalidateEditorLanes(editor);
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_LBUTTONUP: {
            if (!g_drag.active || g_drag.rightButtonDrag || g_drag.midiViewHwnd != hwnd) {
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }
            g_drag.curPt = POINT{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            g_drag.curTime = SnapTimeIfEnabled(EditorXToProjTime(editor, static_cast<double>(g_drag.curPt.x)), bypassSnap);
            g_drag.curNorm = LaneYToNorm(static_cast<double>(g_drag.curPt.y), g_drag.laneInnerRc);
            CommitAndFinishDrag(hwnd, editor, false);
            return 0;
        }
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

COLORREF g_toolbarBgColor = RGB(62, 62, 62);
ULONGLONG g_toolbarColorSampleMs = 0;
int g_midiTbBtnCount = 18;
int g_midiTbSepCount = 3;
bool g_midiTbMetricsLoaded = false;

void LoadMidiToolbarMetricsOnce() {
    if (g_midiTbMetricsLoaded) return;
    g_midiTbMetricsLoaded = true;
    const char* resPath = GetResourcePath ? GetResourcePath() : nullptr;
    if (!resPath || !*resPath) return;
    std::ifstream ifs(std::filesystem::path(resPath) / "reaper-menu.ini");
    if (!ifs.is_open()) return;
    bool inSection = false;
    int btns = 0;
    int seps = 0;
    std::string line;
    while (std::getline(ifs, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '\t')) line.pop_back();
        if (line.empty()) continue;
        if (line.front() == '[' && line.back() == ']') {
            inSection = (line == "[Floating MIDI toolbar 1]");
            continue;
        }
        if (!inSection) continue;
        if (line.rfind("item_", 0) == 0) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos) {
                const std::string rhs = line.substr(eq + 1);
                if (rhs == "-1" || rhs.rfind("-1 ", 0) == 0) {
                    ++seps;
                } else if (!rhs.empty()) {
                    ++btns;
                }
            }
        }
    }
    if (btns > 0) {
        g_midiTbBtnCount = btns;
        g_midiTbSepCount = seps;
    }
}

int EstimateMidiToolbarContentWidth(int tbHeight) noexcept {
    LoadMidiToolbarMetricsOnce();
    const double h = static_cast<double>(std::clamp(tbHeight, 22, 84));
    // REAPER 图标按钮按正方形渲染（宽≈高），保留左右余量确保 100%~200% DPI 末尾按钮永不被裁切
    const double btnW = h * 1.01;
    const double sepW = h * 0.46;
    return static_cast<int>(std::lround(g_midiTbBtnCount * btnW + g_midiTbSepCount * sepW)) + 32;
}

HWND FindDockedTopToolbarChild(HWND edHwnd, HWND mv, HWND pv) noexcept {
    if (!edHwnd || !IsWindow(edHwnd)) return nullptr;
    struct Finder {
        HWND parent = nullptr;
        HWND mv = nullptr;
        HWND pv = nullptr;
        HWND best = nullptr;
    } ctx{edHwnd, mv, pv, nullptr};

    EnumChildWindows(
        edHwnd,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* f = reinterpret_cast<Finder*>(lp);
            if (!child || child == f->mv || child == f->pv) return TRUE;
            if (GetParent(child) != f->parent) return TRUE;
            if (!IsWindowVisible(child)) return TRUE;

            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 64);
            if (_wcsicmp(cls, L"ScrollBar") == 0 || _wcsicmp(cls, L"Button") == 0 ||
                _wcsicmp(cls, L"Static") == 0 || _wcsicmp(cls, L"ComboBox") == 0 ||
                _wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"SysListView32") == 0) {
                return TRUE;
            }

            RECT rc{};
            GetWindowRect(child, &rc);
            POINT tl{rc.left, rc.top};
            POINT br{rc.right, rc.bottom};
            ScreenToClient(f->parent, &tl);
            ScreenToClient(f->parent, &br);
            const int h = br.y - tl.y;
            const int w = br.x - tl.x;
            if (tl.y >= -2 && tl.y <= 6 && h >= 22 && h <= 76 && w >= 160) {
                f->best = child;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.best;
}

LRESULT CALLBACK MidiToolbarCenterSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, MidiToolbarCenterSubclassProc, subclassId);
        for (auto& rec : g_editors) {
            if (rec.topToolbarHwnd == hwnd) {
                rec.topToolbarHwnd = nullptr;
                rec.toolbarSubclassed = false;
            }
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_WINDOWPOSCHANGING && lParam != 0) {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        HWND parent = GetParent(hwnd);
        if (parent && IsWindow(parent) && !(wp->flags & SWP_HIDEWINDOW)) {
            RECT parentRc{};
            GetClientRect(parent, &parentRc);
            const int parentW = static_cast<int>(parentRc.right - parentRc.left);

            RECT curWinRc{};
            GetWindowRect(hwnd, &curWinRc);
            POINT tl{curWinRc.left, curWinRc.top};
            ScreenToClient(parent, &tl);
            const int curH = static_cast<int>(curWinRc.bottom - curWinRc.top);

            const int targetY = (wp->flags & SWP_NOMOVE) ? static_cast<int>(tl.y) : wp->y;
            const int targetH = (wp->flags & SWP_NOSIZE) ? curH : wp->cy;

            if (targetY >= -2 && targetY <= 6 && targetH >= 22 && targetH <= 76 && parentW > 160) {
                const int contentW = EstimateMidiToolbarContentWidth(targetH);
                if (parentW > contentW + 24) {
                    const int desiredX = (parentW - contentW) / 2;
                    wp->x = desiredX;
                    wp->y = targetY;
                    wp->cx = contentW;
                    wp->cy = targetH;
                    wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                } else {
                    wp->x = 0;
                    wp->y = targetY;
                    wp->cx = parentW;
                    wp->cy = targetH;
                    wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                }
            }
        }
    } else if (msg == WM_PAINT) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        const ULONGLONG now = GetTickCount64();
        if (g_toolbarColorSampleMs == 0 || now - g_toolbarColorSampleMs > 3000) {
            g_toolbarColorSampleMs = now;
            RECT rc{};
            GetClientRect(hwnd, &rc);
            if (rc.right > 6 && rc.bottom > 6) {
                if (HDC dc = GetDC(hwnd)) {
                    const COLORREF px = GetPixel(dc, rc.right - 2, rc.bottom / 2);
                    ReleaseDC(hwnd, dc);
                    if (px != CLR_INVALID && px != g_toolbarBgColor) {
                        g_toolbarBgColor = px;
                        if (HWND parent = GetParent(hwnd)) {
                            RECT band{0, 0, 4096, rc.bottom + 2};
                            InvalidateRect(parent, &band, TRUE);
                        }
                    }
                }
            }
        }
        return res;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK MidiEditorFrameSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, MidiEditorFrameSubclassProc, subclassId);
        for (auto& rec : g_editors) {
            if (rec.editorHwnd == hwnd) {
                rec.frameSubclassed = false;
            }
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_ERASEBKGND) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        HWND tb = nullptr;
        for (const auto& rec : g_editors) {
            if (rec.editorHwnd == hwnd && rec.topToolbarHwnd && IsWindow(rec.topToolbarHwnd) &&
                IsWindowVisible(rec.topToolbarHwnd)) {
                tb = rec.topToolbarHwnd;
                break;
            }
        }
        if (tb) {
            RECT tbRc{};
            GetWindowRect(tb, &tbRc);
            POINT tl{tbRc.left, tbRc.top};
            POINT br{tbRc.right, tbRc.bottom};
            ScreenToClient(hwnd, &tl);
            ScreenToClient(hwnd, &br);
            const int tbH = br.y - tl.y;
            if (tl.y >= -2 && tl.y <= 6 && tbH >= 22 && tbH <= 76) {
                RECT edRc{};
                GetClientRect(hwnd, &edRc);
                HDC dc = reinterpret_cast<HDC>(wParam);
                if (dc) {
                    HBRUSH bgBrush = CreateSolidBrush(g_toolbarBgColor);
                    RECT leftStrip{0, tl.y, tl.x, br.y};
                    RECT rightStrip{br.x, tl.y, edRc.right, br.y};
                    if (leftStrip.right > leftStrip.left) FillRect(dc, &leftStrip, bgBrush);
                    if (rightStrip.right > rightStrip.left) FillRect(dc, &rightStrip, bgBrush);
                    DeleteObject(bgBrush);

                    // 1px 底部细分隔线，与居中工具栏下沿自然衔接
                    const int r = (std::max)(0, static_cast<int>(GetRValue(g_toolbarBgColor)) - 22);
                    const int g = (std::max)(0, static_cast<int>(GetGValue(g_toolbarBgColor)) - 22);
                    const int b = (std::max)(0, static_cast<int>(GetBValue(g_toolbarBgColor)) - 22);
                    HBRUSH lineBr = CreateSolidBrush(RGB(r, g, b));
                    RECT leftLine{0, br.y - 1, tl.x, br.y};
                    RECT rightLine{br.x, br.y - 1, edRc.right, br.y};
                    if (leftLine.right > leftLine.left) FillRect(dc, &leftLine, lineBr);
                    if (rightLine.right > rightLine.left) FillRect(dc, &rightLine, lineBr);
                    DeleteObject(lineBr);
                }
            }
        }
        return res;
    }

    if (msg == WM_SIZE) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        for (const auto& rec : g_editors) {
            if (rec.editorHwnd == hwnd && rec.topToolbarHwnd && IsWindow(rec.topToolbarHwnd)) {
                RECT tbRc{};
                GetWindowRect(rec.topToolbarHwnd, &tbRc);
                const int tbH = static_cast<int>(tbRc.bottom - tbRc.top);
                if (tbH >= 22 && tbH <= 76) {
                    RECT edRc{};
                    GetClientRect(hwnd, &edRc);
                    const int edW = static_cast<int>(edRc.right - edRc.left);
                    const int contentW = EstimateMidiToolbarContentWidth(tbH);
                    const int x = (edW > contentW + 24) ? (edW - contentW) / 2 : 0;
                    const int w = (edW > contentW + 24) ? contentW : edW;
                    SetWindowPos(rec.topToolbarHwnd, nullptr, x, 0, w, tbH,
                                 SWP_NOZORDER | SWP_NOACTIVATE);
                    RECT band{0, 0, edW, tbH + 2};
                    InvalidateRect(hwnd, &band, TRUE);
                }
                break;
            }
        }
        return res;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void EnsureTopToolbarCentered(EditorRecord& rec) noexcept {
    if (!rec.editorHwnd || !IsWindow(rec.editorHwnd)) return;
    if (!rec.frameSubclassed) {
        if (SetWindowSubclass(rec.editorHwnd, MidiEditorFrameSubclassProc, kEditorFrameSubclassId, 0)) {
            rec.frameSubclassed = true;
        }
    }
    if (!rec.topToolbarHwnd || !IsWindow(rec.topToolbarHwnd)) {
        rec.topToolbarHwnd = FindDockedTopToolbarChild(rec.editorHwnd, rec.midiViewHwnd, rec.pianoViewHwnd);
        rec.toolbarSubclassed = false;
    }
    if (rec.topToolbarHwnd && IsWindow(rec.topToolbarHwnd) && !rec.toolbarSubclassed) {
        if (SetWindowSubclass(rec.topToolbarHwnd, MidiToolbarCenterSubclassProc, kToolbarSubclassId, 0)) {
            rec.toolbarSubclassed = true;
            RECT edRc{}, tbRc{};
            GetClientRect(rec.editorHwnd, &edRc);
            GetWindowRect(rec.topToolbarHwnd, &tbRc);
            const int edW = static_cast<int>(edRc.right - edRc.left);
            const int tbH = static_cast<int>(tbRc.bottom - tbRc.top);
            if (edW > 160 && tbH >= 22 && tbH <= 76) {
                const int contentW = EstimateMidiToolbarContentWidth(tbH);
                const int x = (edW > contentW + 24) ? (edW - contentW) / 2 : 0;
                const int w = (edW > contentW + 24) ? contentW : edW;
                SetWindowPos(rec.topToolbarHwnd, nullptr, x, 0, w, tbH,
                             SWP_NOZORDER | SWP_NOACTIVATE);
                RECT band{0, 0, edW, tbH + 2};
                InvalidateRect(rec.editorHwnd, &band, TRUE);
            }
        }
    }
}

void EnsureEditorTrackedAndSubclassed(void* editor) noexcept {
    if (!editor || !g_abi.valid) return;
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !IsWindow(edHwnd)) return;
    HWND mv = GetDlgItem(edHwnd, 1001);
    HWND pv = GetDlgItem(edHwnd, 1003);
    if (!mv || !IsWindow(mv)) return;

    for (auto& rec : g_editors) {
        if (rec.editor == editor && rec.midiViewHwnd == mv && rec.subclassed) {
            if (!rec.toolbarSubclassed || !rec.topToolbarHwnd || !IsWindow(rec.topToolbarHwnd)) {
                EnsureTopToolbarCentered(rec);
            }
            return;
        }
    }

    EditorRecord* target = nullptr;
    for (auto& rec : g_editors) {
        if (rec.editor == editor || rec.midiViewHwnd == mv) {
            target = &rec;
            break;
        }
    }
    if (!target) {
        target = &g_editors[g_editorNext % kEditorRingSize];
        ++g_editorNext;
        if (target->subclassed && target->midiViewHwnd && IsWindow(target->midiViewHwnd)) {
            RemoveWindowSubclass(target->midiViewHwnd, MidiViewEnvelopeSubclassProc, kMidiViewSubclassId);
        }
        if (target->toolbarSubclassed && target->topToolbarHwnd && IsWindow(target->topToolbarHwnd)) {
            RemoveWindowSubclass(target->topToolbarHwnd, MidiToolbarCenterSubclassProc, kToolbarSubclassId);
        }
        if (target->frameSubclassed && target->editorHwnd && IsWindow(target->editorHwnd)) {
            RemoveWindowSubclass(target->editorHwnd, MidiEditorFrameSubclassProc, kEditorFrameSubclassId);
        }
        *target = EditorRecord{};
    }

    target->editor = editor;
    target->editorHwnd = edHwnd;
    target->midiViewHwnd = mv;
    target->pianoViewHwnd = pv;
    if (!target->subclassed) {
        if (SetWindowSubclass(mv, MidiViewEnvelopeSubclassProc, kMidiViewSubclassId, reinterpret_cast<DWORD_PTR>(editor))) {
            target->subclassed = true;
        }
    }
    EnsureTopToolbarCentered(*target);
}

// ============================================================================
// Hook 1: DrawAllEvents (0x1800080B0) — 在 REAPER 原生绘制收尾后，直接于 LICE 位图上渲染包络通道
// ============================================================================
void* __fastcall Hook_DrawAllEvents(
    void* editor, void* liceBmp, int x, int y, int w, int h, unsigned char isInline, void* extra) {
    ScopedHookCall guard(g_drawAllEventsHook);
    auto orig = g_drawAllEventsHook.Next<DrawAllEventsFn>();
    void* ret = orig ? orig(editor, liceBmp, x, y, w, h, isInline, extra) : nullptr;

    if (!guard.ShouldRun() || !g_modEnabled || isInline != 0 || !editor || !liceBmp || !g_abi.valid || !g_lice.Ready()) {
        return ret;
    }

    EnsureEditorTrackedAndSubclassed(editor);

    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!GetEditorContext(editor, take, item, track) || !track) {
        return ret;
    }

    const int laneCount = g_abi.getNumVelLanes ? g_abi.getNumVelLanes(editor, 0) : 0;
    for (int i = 0; i < laneCount; ++i) {
        const int laneType = GetCCLaneType(editor, i);
        const ResolvedLaneEnv laneEnv = ResolveLaneEnvelope(track, laneType, take);
        if (!laneEnv.isEnvelopeLane) continue;

        int laneTopY = 0;
        const int laneH = g_abi.getVelLaneTopAndH ? g_abi.getVelLaneTopAndH(editor, i, &laneTopY, 0) : 0;
        if (laneH <= 0) continue;

        RenderNativeEnvelopeLane(editor, liceBmp, w, i, laneTopY, laneH, item, laneEnv);
    }

    // 钢琴卷帘顶部标尺空余区原生绘制全局和弦轨 + 工程标记/区域
    RenderGlobalChordAndMarkerStrip(editor, liceBmp, w);
    return ret;
}

// ============================================================================
// Hook 2: GetCCLaneDisplayName (0x180007C00) — 让 REAPER 原生左侧下拉框显示真实包络名
// ============================================================================
const char* __fastcall Hook_GetCCLaneDisplayName(
    void* editor, int laneType, int channel, char* outBuf, int outBufSize, char includeNum) {
    ScopedHookCall guard(g_getLaneNameHook);
    auto orig = g_getLaneNameHook.Next<GetCCLaneNameFn>();

    if (guard.ShouldRun() && g_modEnabled && editor && outBuf && outBufSize > 8 && g_abi.valid) {
        MediaItem_Take* take = nullptr;
        MediaItem* item = nullptr;
        MediaTrack* track = nullptr;
        if (GetEditorContext(editor, take, item, track) && track) {
            const ResolvedLaneEnv res = ResolveLaneEnvelope(track, laneType, take);
            if (res.isEnvelopeLane && !res.displayName.empty()) {
                snprintf(outBuf, static_cast<size_t>(outBufSize), "%s", res.displayName.c_str());
                return outBuf;
            }
        }
    }
    return orig ? orig(editor, laneType, channel, outBuf, outBufSize, includeNum) : "";
}

// ============================================================================
// Hook 3 + 4: ShowCCLaneMenu (0x1800B9378) + 作用域限定 TrackPopupMenu
// 在 REAPER 原生通道下拉菜单顶部无缝注入“轨道/FX 原生包络”与“Cubase 工具”
// ============================================================================
BOOL WINAPI Hook_TrackPopupMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_trackPopupMenuHook);
    auto orig = g_trackPopupMenuHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;

    // 99.999% 场景不处于 CC 通道下拉菜单，单次 TLS 判空直接零开销透传！
    NativeMenuInjectionCtx* ctx = g_tlsMenuCtx;
    if (!guard.ShouldRun() || !ctx || !g_modEnabled || !hMenu) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    GetEditorContext(ctx->editor, take, item, track);
    const ResolvedLaneEnv cur = ResolveLaneEnvelope(track, ctx->origLaneType, take);

    g_menuActions.clear();
    UINT nextId = 50000;
    HMENU envSub = BuildEnvelopeBindingSubmenu(track, ctx->origLaneType, cur, nextId);
    HMENU toolSub = BuildCubaseToolsSubmenu(nextId);

    // 插入到 REAPER 原生菜单最上方（位置 0, 1, 2），与用户 Emoji Menu 语言包完全统一
    UINT pos = 0;
    if (envSub) {
        const std::wstring w = Utf8ToWide("🎛️  轨道/FX 原生包络（稀疏零膨胀）");
        InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(envSub), w.c_str());
    }
    if (toolSub) {
        const std::wstring w = Utf8ToWide("✏️  包络绘制工具（Cubase 风格）");
        InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(toolSub), w.c_str());
    }
    if (pos > 0) {
        InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
    }

    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    const UINT cmd = static_cast<UINT>(ret);
    if (cmd >= 50000 && cmd < 55000 && g_menuActions.find(cmd) != g_menuActions.end()) {
        ctx->handledByMod = ExecuteMenuAction(ctx->editor, ctx->origLaneType, cur.env, cmd);
        g_menuActions.clear();
        // 返回 0 给 REAPER 原生菜单函数，让 REAPER 正常销毁 hMenu 并安全退出
        return 0;
    }

    g_menuActions.clear();
    return ret;
}

int64_t __fastcall Hook_ShowCCLaneMenu(
    void* editor, HWND pianoViewHwnd, HWND midiViewHwnd, void* ccLanePtr,
    uint32_t laneIdx, uint32_t inlineH, int64_t packedXY, char isSimpleMenu) {
    ScopedHookCall guard(g_showLaneMenuHook);
    auto orig = g_showLaneMenuHook.Next<ShowCCLaneMenuFn>();
    if (!orig) return 0;

    if (!guard.ShouldRun() || !g_modEnabled || inlineH != 0 || !editor || !ccLanePtr) {
        return orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    }

    const int beforeLaneType = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(ccLanePtr) + g_abi.laneTypeOff);

    NativeMenuInjectionCtx ctx;
    ctx.editor = editor;
    ctx.pianoViewHwnd = pianoViewHwnd;
    ctx.midiViewHwnd = midiViewHwnd;
    ctx.ccLanePtr = ccLanePtr;
    ctx.laneIdx = laneIdx;
    ctx.origLaneType = beforeLaneType;

    NativeMenuInjectionCtx* prev = g_tlsMenuCtx;
    g_tlsMenuCtx = &ctx;
    const int64_t ret = orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    g_tlsMenuCtx = prev;

    // 若用户点击了 REAPER 原生列表项（如显式切回 Velocity 或某个 CC），清理旧的冲突显式覆写
    if (!ctx.handledByMod && g_abi.valid) {
        void* afterLane = GetCCLanePtr(editor, static_cast<int>(laneIdx));
        if (afterLane) {
            const int afterType = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(afterLane) + g_abi.laneTypeOff);
            if (afterType != beforeLaneType || afterType == -1) {
                MediaItem_Take* take = nullptr;
                MediaItem* item = nullptr;
                MediaTrack* tr = nullptr;
                if (GetEditorContext(editor, take, item, tr) && tr) {
                    const LaneKey k{GetTrackGuidStr(tr), afterType};
                    if (afterType < 0 || afterType > 127) {
                        // 选中 力度Velocity(-1) / 弯音(128) / 表达映射(131) / 文本(132) / 14-bit CC 等非标准 CC 通道时，解除任何残留显式包络覆写
                        if (g_explicitBindings.erase(k) > 0) SaveProjectBindings();
                    }
                }
            }
        }
    }

    InvalidateEditorLanes(editor);
    return ret;
}

// ============================================================================
// 动态 AOB 特征扫描与 ABI 自检（零硬编码地址，版本变化自动安全降级）
// ============================================================================
void LoadLiceApi() noexcept {
    g_lice.fillRect = reinterpret_cast<LiceFillRectFn>(ReaperBridge::GetReaperFunc("LICE_FillRect"));
    g_lice.lineInt = reinterpret_cast<LiceLineIntFn>(ReaperBridge::GetReaperFunc("LICE_LineInt"));
    g_lice.createFont = reinterpret_cast<LiceCreateFontFn>(ReaperBridge::GetReaperFunc("LICE_CreateFont"));
    g_lice.destroyFont = reinterpret_cast<LiceDestroyFontFn>(ReaperBridge::GetReaperFunc("LICE__DestroyFont"));
    g_lice.setFromHFont = reinterpret_cast<LiceSetFromHFontFn>(ReaperBridge::GetReaperFunc("LICE__SetFromHFont"));
    g_lice.setTextColor = reinterpret_cast<LiceSetTextColorFn>(ReaperBridge::GetReaperFunc("LICE__SetTextColor"));
    g_lice.drawText = reinterpret_cast<LiceDrawTextFn>(ReaperBridge::GetReaperFunc("LICE__DrawText"));
}

bool ProbeMidiLaneAbi(HMODULE mod, MidiLaneAbi& out) {
    out = {};
    if (!mod) {
        out.statusDetail = "reaper_midi.dll 句柄为空";
        return false;
    }

    auto resolveCallTarget = [](const uint8_t* callInsn) noexcept -> const uint8_t* {
        if (!callInsn || callInsn[0] != 0xE8) return nullptr;
        return SignatureResolver::ResolveRel32(callInsn + 5, SignatureResolver::ReadI32(callInsn + 1));
    };

    // 1. DrawAllEvents 调用点 -> 提取 dpiScaleOff 与 DrawAllEvents 地址
    const uint8_t* drawCallSite = SignatureResolver::FindUniqueInText(
        mod,
        "8B 86 ?? ?? 00 00 8B 73 08 44 8B 57 0C C6 44 24 30 00 89 74 24 20 "
        "C1 E0 06 4C 89 5C 24 38 41 89 C1 41 C1 F9 07 41 C1 E9 18 44 03 C8 "
        "41 C1 F9 08 45 2B D1 44 89 54 24 28 4C 89 F1 4C 89 E2 45 33 C0 E8");
    if (!drawCallSite) {
        out.statusDetail = "未匹配 DrawAllEvents 调用特征";
        return false;
    }
    out.dpiScaleOff = SignatureResolver::ReadI32(drawCallSite + 2);
    out.drawAllEventsAddr = const_cast<uint8_t*>(resolveCallTarget(drawCallSite + 65));

    // 2. GetCCLaneDisplayName 入口
    const uint8_t* getNameAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 55 48 83 EC 50 4D 89 CF 45 89 C5 41 89 D4 "
        "49 89 CE 44 89 E1 E8 ?? ?? ?? ?? 89 C5 85 ED 0F 8C ?? ?? ?? ?? 83 FD 09 "
        "0F 8F ?? ?? ?? ?? 41 81 FC A8 00 00 00");
    if (!getNameAddr) {
        out.statusDetail = "未匹配 GetCCLaneDisplayName 特征";
        return false;
    }
    out.getCCLaneNameAddr = const_cast<uint8_t*>(getNameAddr);

    // 3. ShowCCLaneMenu 入口
    const uint8_t* showMenuAddr = SignatureResolver::FindUniqueInText(
        mod,
        "55 48 81 EC 70 03 00 00 48 8D 6C 24 40 48 C7 85 00 01 00 00 FE FF FF FF "
        "4C 89 BD ?? ?? ?? ?? 4C 89 B5 ?? ?? ?? ?? 4C 89 AD");
    if (!showMenuAddr) {
        out.statusDetail = "未匹配 ShowCCLaneMenu 特征";
        return false;
    }
    out.showCCLaneMenuAddr = const_cast<uint8_t*>(showMenuAddr);

    // 4. ProjTimeToPixelX + timebaseOff / leftEdgeOff / pxPerUnitOff + ProjTimeToPPQ / PPQToProjTime
    const uint8_t* p2xAddr = SignatureResolver::FindUniqueInText(
        mod,
        "57 48 83 EC 30 44 0F 29 7C 24 20 44 0F 28 F9 48 89 CF 8B 87 ?? ?? 00 00 "
        "83 F8 04 74 04 85 C0 75 1B 41 0F 28 CF 48 89 F9 E8 ?? ?? ?? ?? 44 0F 28 F8 "
        "F2 44 0F 5C BF ?? ?? 00 00");
    if (!p2xAddr || p2xAddr[71] != 0xE8 || p2xAddr[81] != 0xF2 || p2xAddr[82] != 0x0F || p2xAddr[83] != 0x10) {
        out.statusDetail = "未匹配 ProjTimeToPixelX 特征";
        return false;
    }
    out.projTimeToPixelX = reinterpret_cast<ProjTimeToPixelXFn>(const_cast<uint8_t*>(p2xAddr));
    out.timebaseOff = SignatureResolver::ReadI32(p2xAddr + 20);
    out.projTimeToPpq = reinterpret_cast<ProjTimeToPpqFn>(const_cast<uint8_t*>(resolveCallTarget(p2xAddr + 40)));
    out.leftEdgeOff = SignatureResolver::ReadI32(p2xAddr + 54);
    out.ppqToProjTime = reinterpret_cast<PpqToProjTimeFn>(const_cast<uint8_t*>(resolveCallTarget(p2xAddr + 71)));
    out.pxPerUnitOff = SignatureResolver::ReadI32(p2xAddr + 85);

    // 5. GetVelLaneTopAndHeight + editorHwndOff
    const uint8_t* topHAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 57 56 55 53 48 83 EC 78 44 0F 29 7C 24 50 "
        "44 0F 29 74 24 60 45 89 CF 4C 89 C7 41 89 D4 49 89 CD 45 85 FF 75 0E 49 8B 85");
    if (!topHAddr) {
        out.statusDetail = "未匹配 GetVelLaneTopAndHeight 特征";
        return false;
    }
    out.getVelLaneTopAndH = reinterpret_cast<GetVelLaneTopAndHFn>(const_cast<uint8_t*>(topHAddr));
    out.editorHwndOff = SignatureResolver::ReadI32(topHAddr + 48);

    // 6. HitTestVelLaneByY
    const uint8_t* hitAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 57 56 55 53 48 83 EC 48 44 0F 29 7C 24 30 "
        "4C 89 CD 4C 89 C6 89 D7 49 89 CF 44 8B A4 24 B0 00 00 00 45 85 E4 74 48");
    if (!hitAddr) {
        out.statusDetail = "未匹配 HitTestVelLaneByY 特征";
        return false;
    }
    out.hitTestVelLane = reinterpret_cast<HitTestVelLaneFn>(const_cast<uint8_t*>(hitAddr));

    // 7. GetNumVelLanes + laneListSizeOff / laneListBufOff
    const uint8_t* numLanesCall = SignatureResolver::FindUniqueInText(
        mod,
        "E8 ?? ?? ?? ?? 89 84 24 ?? ?? 00 00 33 D2 41 83 FC 00 0F 45 D7 4C 89 E9 E8");
    if (!numLanesCall) {
        out.statusDetail = "未匹配 GetNumVelLanes 调用特征";
        return false;
    }
    const uint8_t* numLanesFn = resolveCallTarget(numLanesCall + 24);
    if (!numLanesFn) {
        out.statusDetail = "无法解析 GetNumVelLanes 地址";
        return false;
    }
    out.getNumVelLanes = reinterpret_cast<GetNumVelLanesFn>(const_cast<uint8_t*>(numLanesFn));

    // 从 GetNumVelLanes 内提取 mov eax, [rcx+disp32]; shr eax, 3
    const uint8_t* sizeLoad = SignatureResolver::FindFirstInRange(numLanesFn, 48, "8B 81 ?? ?? 00 00 C1 E8 03");
    if (!sizeLoad) {
        out.statusDetail = "未匹配 velLanes.m_size 偏移";
        return false;
    }
    out.laneListSizeOff = SignatureResolver::ReadI32(sizeLoad + 2);
    out.laneListBufOff = out.laneListSizeOff - 12; // WDL_HeapBuf { void* m_buf(+0), int m_alloc(+8), int m_size(+12) }
    out.laneTypeOff = 0x38;

    // 合理性校验
    if (!out.drawAllEventsAddr || !out.getCCLaneNameAddr || !out.showCCLaneMenuAddr ||
        !out.projTimeToPixelX || !out.projTimeToPpq || !out.ppqToProjTime ||
        out.editorHwndOff < 0x100 || out.editorHwndOff > 0x2000 ||
        out.dpiScaleOff < 0x100 || out.dpiScaleOff > 0x2000 ||
        out.laneListBufOff < 0x100 || out.laneListBufOff > 0x2000) {
        out.statusDetail = "ABI 偏移校验未通过";
        return false;
    }

    out.valid = true;
    out.statusDetail = "原生 CC 通道 LICE 渲染与下拉菜单 ABI 就绪";
    return true;
}

bool TryInstallNativeHooks() {
    if (g_hooksInstalled.load(std::memory_order_acquire)) return true;
    if (g_hooksUnavailable.load(std::memory_order_acquire)) return false;

    HMODULE midiMod = GetModuleHandleW(L"reaper_midi.dll");
    if (!midiMod) return false; // 尚未打开 MIDI 编辑器时 reaper_midi.dll 可能尚未加载，稍后惰性挂载

    // 后台线程执行 PE .text 特征扫描，UI 主线程 0ms 阻塞！
    if (!g_probeStarted.exchange(true, std::memory_order_acq_rel)) {
        g_probeThread = std::thread([midiMod]() {
            MidiLaneAbi abi;
            const bool ok = ProbeMidiLaneAbi(midiMod, abi);
            g_probedAbi = std::move(abi);
            g_probeSucceeded.store(ok, std::memory_order_release);
            g_probeDone.store(true, std::memory_order_release);
        });
        return false;
    }
    if (!g_probeDone.load(std::memory_order_acquire)) return false;
    if (g_probeThread.joinable()) g_probeThread.join();

    LoadLiceApi();
    if (!g_lice.Ready()) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("piano-roll-envelope: 未解析到 REAPER LICE_FillRect/LICE_LineInt，原生包络通道已降级");
        return false;
    }

    if (!g_probeSucceeded.load(std::memory_order_acquire)) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::LogFormat("piano-roll-envelope: %s，已安全降级", g_probedAbi.statusDetail.c_str());
        return false;
    }
    g_abi = g_probedAbi;

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* tpmAddr = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu")) : nullptr;

    // 使用 HookPolicy::Chainable + 批量原子启用，允许 expression-map 等同级通道 Mod 无缝串联，同时消除多次线程冻结
    const bool ok1 = HookRegistry::RegisterHook(
        "piano-roll-envelope", "DrawAllEvents", g_abi.drawAllEventsAddr,
        reinterpret_cast<void*>(&Hook_DrawAllEvents), g_drawAllEventsHook, HookPolicy::Chainable, false);
    const bool ok2 = HookRegistry::RegisterHook(
        "piano-roll-envelope", "GetCCLaneDisplayName", g_abi.getCCLaneNameAddr,
        reinterpret_cast<void*>(&Hook_GetCCLaneDisplayName), g_getLaneNameHook, HookPolicy::Chainable, false);
    const bool ok3 = HookRegistry::RegisterHook(
        "piano-roll-envelope", "ShowCCLaneMenu", g_abi.showCCLaneMenuAddr,
        reinterpret_cast<void*>(&Hook_ShowCCLaneMenu), g_showLaneMenuHook, HookPolicy::Chainable, false);
    const bool ok4 = tpmAddr && HookRegistry::RegisterHook(
        "piano-roll-envelope", "TrackPopupMenu", tpmAddr,
        reinterpret_cast<void*>(&Hook_TrackPopupMenu), g_trackPopupMenuHook, HookPolicy::Chainable, false);

    if (!ok1 || !ok2 || !ok3 || !ok4 || !HookRegistry::EnableModHooksBatched("piano-roll-envelope")) {
        HookRegistry::DisableModHooks("piano-roll-envelope", true, 300);
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("piano-roll-envelope: 原生 Hook 批量启用失败，已安全回滚");
        return false;
    }

    g_hooksInstalled.store(true, std::memory_order_release);
    Diagnostics::Log("piano-roll-envelope: 原生同级包络通道已挂载（后台扫描 + 批量原子启用）");
    InvalidateAllKnownEditors();
    return true;
}

void SelectToolAndNotify(EnvTool tool) {
    g_activeTool = tool;
    SaveProjectBindings();
    SetToast(std::string("包络工具：") + ToolDisplayName(tool));
}

void OnLightweightTimerTick() {
    // 播放中按帧刷新钢琴卷帘加粗播放线的 9px 局部脏条带（零拖影、零整屏重绘开销）
    RefreshPlayingMidiViewCursors();

    const ULONGLONG now = GetTickCount64();
    if (g_lastTickMs != 0 && now - g_lastTickMs < 250) return;
    g_lastTickMs = now;

    if (!g_hooksInstalled.load(std::memory_order_acquire) &&
        !g_hooksUnavailable.load(std::memory_order_acquire)) {
        TryInstallNativeHooks();
    }

    if (EnumProjects) {
        ReaProject* proj = EnumProjects(-1, nullptr, 0);
        if (proj != g_lastProject) {
            g_lastProject = proj;
            LoadProjectBindings();
            InvalidateAllKnownEditors();
        }
    }
}

// ============================================================================
// Mod 类实现与自注册
// ============================================================================
class PianoRollEnvelopeMod final : public IMod {
public:
    const char* Id() const noexcept override { return "piano-roll-envelope"; }
    const char* DisplayName() const noexcept override { return "钢琴卷帘原生包络通道（Cubase 工具）"; }
    int Priority() const noexcept override { return 25; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        g_lastProject = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
        LoadProjectBindings();
        // 延迟 AOB 扫描与 JSFX 磁盘写入到首帧空闲定时器 / 首次写入，彻底消除 REAPER 启动卡顿！
        const bool hookedNow = false;

        if (ReaperBridge::RegisterAction(
                "RMF_PRE_TOGGLE_AUTO_CC_ENV",
                "RMF：开关 CC 通道默认显示为稀疏包络（ReaControlMIDI）",
                []() {
                    g_autoMapCcToEnvelope = !g_autoMapCcToEnvelope;
                    SaveProjectBindings();
                    SetToast(g_autoMapCcToEnvelope ? "已开启：CC 通道默认显示为稀疏包络" : "已关闭：CC 通道默认显示普通 MIDI CC");
                },
                "🎛️  CC 通道默认显示为稀疏包络",
                "钢琴卷帘原生包络通道",
                0,
                []() -> int { return g_autoMapCcToEnvelope ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (ReaperBridge::RegisterAction(
                "RMF_PRE_TOGGLE_MOD",
                "RMF：启用/暂停钢琴卷帘原生包络通道",
                []() {
                    const bool next = !StateStore::GetBool("mod_piano_roll_envelope_enabled", true);
                    StateStore::SetBool("mod_piano_roll_envelope_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "📈  启用原生包络通道",
                "钢琴卷帘原生包络通道",
                0,
                []() -> int { return g_modEnabled ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (ReaperBridge::RegisterAction(
                "RMF_PRE_SIMPLIFY",
                "RMF：稀疏化抽稀当前活动包络通道冗余点",
                []() {
                    if (g_hoverEditor && g_hoverLaneIdx >= 0) {
                        MediaItem_Take* take = nullptr;
                        MediaItem* item = nullptr;
                        MediaTrack* tr = nullptr;
                        if (GetEditorContext(g_hoverEditor, take, item, tr) && tr) {
                            const int lt = GetCCLaneType(g_hoverEditor, g_hoverLaneIdx);
                            const auto resolved = ResolveLaneEnvelope(tr, lt);
                            if (resolved.env) {
                                SimplifyEnvelopePoints(g_hoverEditor, resolved.env);
                                return;
                            }
                        }
                    }
                    SetToast("请先将鼠标悬停或右键点击目标包络通道执行抽稀");
                },
                "✨  抽稀当前包络冗余点",
                "钢琴卷帘原生包络通道",
                0) > 0) {
            ++actions;
        }

        // MIDI 编辑器快捷键与顶栏工具按钮（section 32060）：支持 1..8 切换并在工具栏自动高亮激活状态
        auto regMidiTool = [&](const char* id, const char* desc, EnvTool tool) {
            if (ReaperBridge::RegisterAction(
                    id, desc, [tool]() { SelectToolAndNotify(tool); }, "", "", 32060,
                    [tool]() -> int { return g_activeTool == tool ? 1 : 0; }) > 0) {
                ++actions;
            }
        };
        regMidiTool("RMF_PRE_MIDI_TOOL_SELECT", "RMF 原生包络：工具 - 对象选择", EnvTool::Select);
        regMidiTool("RMF_PRE_MIDI_TOOL_PENCIL", "RMF 原生包络：工具 - 画笔（自动抽稀）", EnvTool::Pencil);
        regMidiTool("RMF_PRE_MIDI_TOOL_LINE", "RMF 原生包络：工具 - 线", EnvTool::Line);
        regMidiTool("RMF_PRE_MIDI_TOOL_PARABOLA", "RMF 原生包络：工具 - 抛物线（2点Bezier）", EnvTool::Parabola);
        regMidiTool("RMF_PRE_MIDI_TOOL_SINE", "RMF 原生包络：工具 - 正弦波", EnvTool::Sine);
        regMidiTool("RMF_PRE_MIDI_TOOL_TRIANGLE", "RMF 原生包络：工具 - 三角波", EnvTool::Triangle);
        regMidiTool("RMF_PRE_MIDI_TOOL_SQUARE", "RMF 原生包络：工具 - 方波", EnvTool::Square);
        regMidiTool("RMF_PRE_MIDI_TOOL_ERASE", "RMF 原生包络：工具 - 擦除", EnvTool::Erase);

        timerToken_ = ReaperBridge::AddTimerCallback([]() {
            OnLightweightTimerTick();
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "钢琴卷帘原生包络通道",
            "与原生力度/CC 通道平级共存：点击原生 + 添加通道并选择 CC 或轨道/FX 参数，即可直接在原位用 LICE 零闪烁绘制稀疏矢量包络（内置 Cubase 抛物线/正弦/三角/方波/自动抽稀画笔工具）。",
            []() {
                g_autoMapCcToEnvelope = !g_autoMapCcToEnvelope;
                SaveProjectBindings();
                InvalidateAllKnownEditors();
            },
            "切换 CC 默认以稀疏包络显示",
        });

        res.status = g_hooksUnavailable.load(std::memory_order_acquire)
                         ? ModHealthStatus::Degraded
                         : ModHealthStatus::Active;
        res.installedHooks = hookedNow ? 4 : 0;
        res.registeredActions = actions;
        res.detail = hookedNow
                         ? "Native Peer Envelope Lanes active (LICE + LaneName + NativeMenu)"
                         : (g_hooksUnavailable.load(std::memory_order_acquire)
                                ? ("Degraded: " + g_abi.statusDetail)
                                : "Waiting for reaper_midi.dll lazy hook");
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_modEnabled = IsEnabledInState(state);
        InvalidateAllKnownEditors();
    }

    void Shutdown(bool isProcessTerminating) override {
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        for (auto& rec : g_editors) {
            if (rec.subclassed && rec.midiViewHwnd && IsWindow(rec.midiViewHwnd)) {
                RemoveWindowSubclass(rec.midiViewHwnd, MidiViewEnvelopeSubclassProc, kMidiViewSubclassId);
            }
            if (rec.toolbarSubclassed && rec.topToolbarHwnd && IsWindow(rec.topToolbarHwnd)) {
                RemoveWindowSubclass(rec.topToolbarHwnd, MidiToolbarCenterSubclassProc, kToolbarSubclassId);
            }
            if (rec.frameSubclassed && rec.editorHwnd && IsWindow(rec.editorHwnd)) {
                RemoveWindowSubclass(rec.editorHwnd, MidiEditorFrameSubclassProc, kEditorFrameSubclassId);
            }
            rec = {};
        }
        g_drag = {};
        if (g_probeThread.joinable()) {
            g_probeThread.join();
        }
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 400);
        g_hooksInstalled.store(false, std::memory_order_release);
        if (!isProcessTerminating) {
            ReleaseBadgeFont();
        }
        g_explicitBindings.clear();
        g_optedOutRawCcLanes.clear();
        g_domainCache.clear();
    }

private:
    uint64_t timerToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::PianoRollEnvelopeMod)
