#include "rmf/context_services.h"
#include "rmf/diagnostics.h"
#include "rmf/hook_registry.h"
#include "rmf/signature_resolver.h"
#include "rmf/native_midi_lane_registry.h"
#include <atomic>
#include <algorithm>
#include <commctrl.h>
#include <map>
#include <thread>

namespace rmf::NativeMidiLaneRegistry {
static LiceApi lice;
static MidiLaneAbi abiData;
const LiceApi& g_lice = lice;
const MidiLaneAbi& g_abi = abiData;
int GetEditorDpiScale256(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.dpiScaleOff <= 0) return 256;
    const int v = *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(editor) + g_abi.dpiScaleOff);
    return (v >= 128 && v <= 1024) ? v : 256;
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

void MenuContext::SetType(int type) const noexcept {
    if (ccLanePtr && g_abi.valid && GetCCLanePtr(editor, int(laneIdx)) == ccLanePtr)
        *reinterpret_cast<int*>(static_cast<uint8_t*>(ccLanePtr) + g_abi.laneTypeOff) = type;
}

int GetCCLaneType(void* editor, int laneIdx) noexcept {
    void* lane = GetCCLanePtr(editor, laneIdx);
    if (!lane) return -999;
    return *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(lane) + g_abi.laneTypeOff);
}
double EditorProjTimeToX(void* editor, double projSec) noexcept {
    if (!editor || !g_abi.valid || !g_abi.projTimeToPixelX) return 0.0;
    return g_abi.projTimeToPixelX(editor, projSec);
}

HWND GetEditorHwnd(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.editorHwndOff <= 0) return nullptr;
    return *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(editor) + g_abi.editorHwndOff);
}

namespace {
// 同次 LICE 派发的所有通道共用一次宿主查询，嵌套绘制返回后恢复外层现场。
struct LaneDispatch;
thread_local LaneDispatch* currentDispatch = nullptr;
struct LaneDispatch {
    LaneDispatch* previous = currentDispatch;
    void* editor;
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    bool resolved = false;
    explicit LaneDispatch(void* ed) : editor(ed) { currentDispatch = this; }
    ~LaneDispatch() { currentDispatch = previous; }
};
}

bool GetEditorContext(void* editor, MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTrack) noexcept {
    auto* frame = currentDispatch;
    if (frame && frame->editor == editor && frame->resolved) {
        outTake = frame->take;
        outItem = frame->item;
        outTrack = frame->track;
        return outTrack != nullptr;
    }
    outTake = nullptr;
    outItem = nullptr;
    outTrack = nullptr;
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !MIDIEditor_GetTake) return false;
    outTake = MIDIEditor_GetTake(edHwnd);
    if (!outTake) return false;
    outItem = GetMediaItemTake_Item ? GetMediaItemTake_Item(outTake) : nullptr;
    outTrack = GetMediaItemTake_Track ? GetMediaItemTake_Track(outTake) : nullptr;
    if (frame && frame->editor == editor) {
        frame->take = outTake;
        frame->item = outItem;
        frame->track = outTrack;
        frame->resolved = true;
    }
    return outTrack != nullptr;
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

namespace {
// 等待宿主绘制时仅保存窗口句柄与数值，不保留宿主内部对象地址。
struct Measurement {
    HWND editor;
    double start, end;
    PianoViewport result;
};
thread_local std::optional<Measurement> measurement;
}

void BeginViewportMeasurement(HWND editor, double start, double end) {
    measurement = Measurement{editor, start, end, {}};
}

PianoViewport EndViewportMeasurement(HWND editor) {
    if (!measurement || measurement->editor != editor) return {};
    const auto result = measurement->result;
    measurement.reset();
    return result;
}

void ReportNoteRows(void* editor, int height, int rowHeight, PitchAtY pitchAtY) noexcept {
    if (!measurement || !pitchAtY || rowHeight <= 0 || height < rowHeight ||
        GetEditorHwnd(editor) != measurement->editor) return;
    auto& result = measurement->result;
    if (height <= result.noteHeight) return;
    result.noteHeight = height;
    result.rowHeight = rowHeight;
    result.topPitch = static_cast<int>(pitchAtY(editor, 0, nullptr, 0));
    // 排除分隔条上方仅露出一部分的最后一行。
    result.bottomPitch = static_cast<int>(pitchAtY(editor, height - rowHeight, nullptr, 0));
}

namespace {
constexpr UINT_PTR viewId = 0x524D464E;
struct View {
    void* editor = nullptr;
    std::vector<Input> handlers;
};
std::map<HWND, View> views;

LRESULT CALLBACK Dispatch(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    auto it = views.find(hwnd);
    if (it != views.end()) {
        auto& view = it->second;
        for (size_t i = view.handlers.size(); i > 0; --i) {
            auto result = view.handlers[i - 1](hwnd, msg, wp, lp, view.editor);
            if (result) return *result;
            if (!views.contains(hwnd) || i > view.handlers.size()) break;
        }
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, Dispatch, viewId);
            views.erase(hwnd);
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}
}

bool AttachInput(HWND view, Input handler, void* editor) {
    if (!SetWindowSubclass(view, Dispatch, viewId, 0)) return false;
    auto& state = views[view];
    state.editor = editor;
    if (std::find(state.handlers.begin(), state.handlers.end(), handler) == state.handlers.end())
        state.handlers.push_back(handler);
    return true;
}

void DetachInput(HWND view, Input handler) {
    auto it = views.find(view);
    if (it == views.end()) return;
    std::erase(it->second.handlers, handler);
    if (it->second.handlers.empty()) {
        RemoveWindowSubclass(view, Dispatch, viewId);
        views.erase(it);
    }
}

int HitTest(void* editor, int y, int* top, int* height) noexcept {
    return editor && g_abi.valid ? g_abi.hitTestVelLane(editor, y, top, height, 0) : -1;
}

namespace {
std::vector<Client> clients;
uint64_t timer = 0;
thread_local MenuContext* g_tlsMenuCtx = nullptr;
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
void* __fastcall Hook_DrawAllEvents(
    void* editor, void* liceBmp, int x, int y, int w, int h, unsigned char isInline, void* extra) {
    ScopedHookCall guard(g_drawAllEventsHook);
    auto orig = g_drawAllEventsHook.Next<DrawAllEventsFn>();
    void* ret = orig ? orig(editor, liceBmp, x, y, w, h, isInline, extra) : nullptr;

    if (!guard.ShouldRun() || clients.empty() || isInline != 0 || !editor || !liceBmp || !g_abi.valid || !g_lice.Ready()) {
        return ret;
    }


    std::vector<Lane> lanes;
    const int count = g_abi.getNumVelLanes(editor, 0);
    if (count > 0) lanes.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i) {
        int top = 0;
        int height = g_abi.getVelLaneTopAndH(editor, i, &top, 0);
        if (height > 0) lanes.push_back({i, GetCCLaneType(editor, i), top, height});
    }
    if (measurement && GetEditorHwnd(editor) == measurement->editor) {
        auto& result = measurement->result;
        result.startX = EditorProjTimeToX(editor, measurement->start);
        result.endX = EditorProjTimeToX(editor, measurement->end);
        result.firstLaneY = -1;
        for (const auto& lane : lanes)
            if (result.firstLaneY < 0 || lane.top < result.firstLaneY) result.firstLaneY = lane.top;
    }
    LaneDispatch frame(editor);
    for (auto& c : clients)
        if (*c.enabled) c.draw(editor, liceBmp, w, lanes);
    return ret;
}

const char* __fastcall Hook_GetCCLaneDisplayName(
    void* editor, int laneType, int channel, char* outBuf, int outBufSize, char includeNum) {
    ScopedHookCall guard(g_getLaneNameHook);
    auto orig = g_getLaneNameHook.Next<GetCCLaneNameFn>();


    const char* label = orig ? orig(editor, laneType, channel, outBuf, outBufSize, includeNum) : "";
    if (guard.ShouldRun() && editor && outBuf && outBufSize > 8) {
        LaneDispatch frame(editor);
        for (auto& c : clients)
            if (*c.enabled && c.name) label = c.name(editor, laneType, outBuf, outBufSize, label);
    }
    return label;
}

BOOL WINAPI Hook_TrackPopupMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_trackPopupMenuHook);
    auto orig = g_trackPopupMenuHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;

    auto ctx = g_tlsMenuCtx;
    if (!guard.ShouldRun() || !ctx || !hMenu || !(uFlags & TPM_RETURNCMD))
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);

    // 嵌套弹窗不继承通道菜单上下文。
    g_tlsMenuCtx = nullptr;
    std::vector<MenuHandler> handlers;
    for (auto& c : clients)
        if (*c.enabled && c.menu) handlers.push_back(c.menu(hMenu, ctx));
    NativeUi::PreparePopup(hWnd, hMenu);
    BOOL result = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    for (auto& handler : handlers) {
        if (handler && handler(result)) {
            ctx->handledByMod = true;
            result = 0;
        }
    }
    g_tlsMenuCtx = ctx;
    return result;
}

int64_t __fastcall Hook_ShowCCLaneMenu(
    void* editor, HWND pianoViewHwnd, HWND midiViewHwnd, void* ccLanePtr,
    uint32_t laneIdx, uint32_t inlineH, int64_t packedXY, char isSimpleMenu) {
    ScopedHookCall guard(g_showLaneMenuHook);
    auto orig = g_showLaneMenuHook.Next<ShowCCLaneMenuFn>();
    if (!orig) return 0;

    if (!guard.ShouldRun() || inlineH != 0 || !editor || !ccLanePtr) {
        return orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    }

    const int beforeLaneType = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(ccLanePtr) + g_abi.laneTypeOff);

    MenuContext ctx;
    ctx.editor = editor;
    ctx.pianoViewHwnd = pianoViewHwnd;
    ctx.midiViewHwnd = midiViewHwnd;
    ctx.ccLanePtr = ccLanePtr;
    ctx.laneIdx = laneIdx;
    ctx.origLaneType = beforeLaneType;

    MenuContext* prev = g_tlsMenuCtx;
    g_tlsMenuCtx = &ctx;
    const int64_t ret = orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    g_tlsMenuCtx = prev;

    for (auto& c : clients)
        if (*c.enabled && c.afterMenu) c.afterMenu(ctx);
    return ret;
}

void LoadLiceApi() noexcept {
    lice.fillRect = reinterpret_cast<LiceFillRectFn>(ReaperBridge::GetReaperFunc("LICE_FillRect"));
    lice.getPixel = reinterpret_cast<LiceGetPixelFn>(ReaperBridge::GetReaperFunc("LICE_GetPixel"));
    lice.lineInt = reinterpret_cast<LiceLineIntFn>(ReaperBridge::GetReaperFunc("LICE_LineInt"));
    lice.createFont = reinterpret_cast<LiceCreateFontFn>(ReaperBridge::GetReaperFunc("LICE_CreateFont"));
    lice.destroyFont = reinterpret_cast<LiceDestroyFontFn>(ReaperBridge::GetReaperFunc("LICE__DestroyFont"));
    lice.setFromHFont = reinterpret_cast<LiceSetFromHFontFn>(ReaperBridge::GetReaperFunc("LICE__SetFromHFont"));
    lice.setTextColor = reinterpret_cast<LiceSetTextColorFn>(ReaperBridge::GetReaperFunc("LICE__SetTextColor"));
    lice.drawText = reinterpret_cast<LiceDrawTextFn>(ReaperBridge::GetReaperFunc("LICE__DrawText"));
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
    if (!out.getNumVelLanes || !out.getVelLaneTopAndH || !out.hitTestVelLane ||
        !out.drawAllEventsAddr || !out.getCCLaneNameAddr || !out.showCCLaneMenuAddr ||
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
    if (!lice.Ready()) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("native-midi-lanes: 未解析到 REAPER LICE_FillRect/LICE_LineInt，原生包络通道已降级");
        return false;
    }

    if (!g_probeSucceeded.load(std::memory_order_acquire)) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::LogFormat("native-midi-lanes: %s，已安全降级", g_probedAbi.statusDetail.c_str());
        return false;
    }
    abiData = g_probedAbi;

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* tpmAddr = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu")) : nullptr;

    // 使用 HookPolicy::Chainable + 批量原子启用，允许 expression-map 等同级通道 Mod 无缝串联，同时消除多次线程冻结
    const bool ok1 = HookRegistry::RegisterHook(
        "native-midi-lanes", "DrawAllEvents", g_abi.drawAllEventsAddr,
        reinterpret_cast<void*>(&Hook_DrawAllEvents), g_drawAllEventsHook, HookPolicy::Chainable, false);
    const bool ok2 = HookRegistry::RegisterHook(
        "native-midi-lanes", "GetCCLaneDisplayName", g_abi.getCCLaneNameAddr,
        reinterpret_cast<void*>(&Hook_GetCCLaneDisplayName), g_getLaneNameHook, HookPolicy::Chainable, false);
    const bool ok3 = HookRegistry::RegisterHook(
        "native-midi-lanes", "ShowCCLaneMenu", g_abi.showCCLaneMenuAddr,
        reinterpret_cast<void*>(&Hook_ShowCCLaneMenu), g_showLaneMenuHook, HookPolicy::Chainable, false);
    const bool ok4 = tpmAddr && HookRegistry::RegisterHook(
        "native-midi-lanes", "TrackPopupMenu", tpmAddr,
        reinterpret_cast<void*>(&Hook_TrackPopupMenu), g_trackPopupMenuHook, HookPolicy::Chainable, false);

    if (!ok1 || !ok2 || !ok3 || !ok4 || !HookRegistry::EnableModHooksBatched("native-midi-lanes")) {
        HookRegistry::DisableModHooks("native-midi-lanes", true, 300);
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("native-midi-lanes: 原生 Hook 批量启用失败，已安全回滚");
        return false;
    }

    g_hooksInstalled.store(true, std::memory_order_release);
    Diagnostics::Log("native-midi-lanes: 共享 MIDI 通道已挂载");
    if (auto view = MidiEditorContext::Snapshot().midiViewHwnd) InvalidateRect(view, nullptr, FALSE);
    return true;
}

}

void Register(Client client) {
    clients.push_back(client);
    if (!timer) timer = ReaperBridge::AddTimerCallback([] {
        if (!g_hooksInstalled && !g_hooksUnavailable) TryInstallNativeHooks();
        if (g_hooksInstalled || g_hooksUnavailable) {
            ReaperBridge::RemoveTimerCallback(timer);
            timer = 0;
        }
    });
}

void Shutdown(bool terminating) {
    measurement.reset();
    if (timer) ReaperBridge::RemoveTimerCallback(timer);
    timer = 0;
    if (g_probeThread.joinable()) g_probeThread.join();
    if (g_hooksInstalled) HookRegistry::DisableModHooks("native-midi-lanes", !terminating, 400);
    for (auto& [hwnd, state] : views) RemoveWindowSubclass(hwnd, Dispatch, viewId);
    views.clear();
    clients.clear();
    g_hooksInstalled = false;
    g_hooksUnavailable = false;
    g_probeStarted = false;
    g_probeDone = false;
    g_probeSucceeded = false;
    abiData = {};
}
}
