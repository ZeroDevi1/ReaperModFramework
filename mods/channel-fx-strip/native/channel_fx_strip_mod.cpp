#include "fx_semantic_engine.h"
#include "fx_splitter_engine.h"
#include "rmf/hook_registry.h"
#include "rmf/mod_api.h"
#include "rmf/native_theme.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <objidl.h>
#include <gdiplus.h>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

using namespace rmf::fxstrip;

constexpr wchar_t kWndClass[] = L"RMF_ChannelFxStripWnd";
constexpr int kCmdToggleMixer = 40078;
constexpr UINT_PTR kMixerDlgSubclassId = 0x524D464Du;  // 'RMFM'
constexpr UINT_PTR kMcpDisplaySubclassId = 0x524D4654u; // 'RMFT'
constexpr UINT_PTR kAnimTimerId = 1001u;
constexpr ULONGLONG kAnimDurationMs = 135u;
constexpr double kPi = 3.14159265358979323846;

enum class ViewTab : uint8_t {
    MiniChain = 0, // 横向硬件微视图效果链
    Routing = 1,   // 原生拆分器与路由拓扑图
};

enum class HitKind : uint8_t {
    None = 0,
    TabMini,
    TabRouting,
    BtnTrackFxBypass,
    BtnToggleSends,
    BtnAddFx,
    BtnAddSplitter,
    BtnAddSend,
    BtnClose,
    TopChip,
    SendSlot,
    CardBypass,
    CardTitle,
    CardPrevPreset,
    CardNextPreset,
    CardOpenSplitter,
    CardKnob,
    CardParamToggle,
    CardEqNode,
    CardDynKnee,
    CardSpaceGraph,
    // 路由视图交互区
    SplitCountBtn,
    SplitModeRadio,
    SplitBranchGain,
    SplitBranchMute,
    SplitXoverSlider,
    GraphNode,
    GraphNodeBypass,
    GraphBranchAdd,
    GraphBranchMiniGain,
    ScrollBarHTrack,
    ScrollBarHThumb,
    ScrollBarVTrack,
    ScrollBarVThumb,
};

struct HitZone {
    RECT rc{};
    HitKind kind = HitKind::None;
    int a = 0; // fxIdx 或 containerIdx
    int b = 0; // paramIdx / bandIdx / branchIdx / encodedFxIdx
    int c = 0; // extra
    double aux = 0.0;
};

struct GdiPlusGuard {
    ULONG_PTR token = 0;
    void Ensure() {
        if (token) return;
        Gdiplus::GdiplusStartupInput in{};
        Gdiplus::GdiplusStartup(&token, &in, nullptr);
    }
    void Shutdown() {
        if (token) {
            Gdiplus::GdiplusShutdown(token);
            token = 0;
        }
    }
};

GdiPlusGuard g_gdip;

double GetDpiScale(HWND hwnd) noexcept {
    return NativeUi::GetDpiScale(hwnd);
}

int S(double v, double dpi) noexcept {
    return static_cast<int>(std::lround(v * dpi));
}

Gdiplus::Color RgbCol(uint32_t rgb, uint8_t a = 255) noexcept {
    return Gdiplus::Color(a,
                          static_cast<BYTE>((rgb >> 16) & 0xFF),
                          static_cast<BYTE>((rgb >> 8) & 0xFF),
                          static_cast<BYTE>(rgb & 0xFF));
}

Gdiplus::Color PalCol(rmf::theme::ColorRgb c, uint8_t a = 255) noexcept {
    return Gdiplus::Color(a, c.r, c.g, c.b);
}

MediaTrack* ResolveActiveTrack() noexcept {
    // 统一消费框架共享 ProjectContext 解析活动轨道
    return ProjectContext::ResolveActiveTrack(false);
}

double VolLinearToDb(double lin) noexcept {
    if (lin <= 1e-6) return -120.0;
    return 20.0 * std::log10(lin);
}

double DbToVolLinear(double db) noexcept {
    if (db <= -119.5) return 0.0;
    return std::pow(10.0, db / 20.0);
}

double VolToFaderNorm(double lin) noexcept {
    const double db = std::clamp(VolLinearToDb(lin), -60.0, 12.0);
    return (db + 60.0) / 72.0;
}

double FaderNormToVol(double norm) noexcept {
    const double db = -60.0 + std::clamp(norm, 0.0, 1.0) * 72.0;
    if (db <= -59.6) return 0.0;
    return DbToVolLinear(db);
}

// 绘制圆角矩形路径
void AddRoundRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float d = (std::min)(r * 2.0f, (std::min)(w, h));
    if (d <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Brush& br) {
    Gdiplus::GraphicsPath path;
    AddRoundRect(path, x, y, w, h, r);
    g.FillPath(&br, &path);
}

void DrawRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Pen& pen) {
    Gdiplus::GraphicsPath path;
    AddRoundRect(path, x, y, w, h, r);
    g.DrawPath(&pen, &path);
}

void DrawTextUtf8(Gdiplus::Graphics& g,
                  const std::string& text,
                  const Gdiplus::Font& font,
                  const Gdiplus::RectF& rect,
                  const Gdiplus::Brush& br,
                  Gdiplus::StringAlignment hAlign = Gdiplus::StringAlignmentNear,
                  Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    const std::wstring wtext = ReaperBridge::Utf8ToWide(text);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    g.DrawString(wtext.c_str(), -1, &font, rect, &fmt, &br);
}

struct GainMeter {
    int fx;
    Gdiplus::RectF bounds;
    RECT interior;
    Gdiplus::Color background, grid, fill;
};

struct StripState {
    HWND hwnd = nullptr;
    // F3 调音台内嵌贴轨滑出抽屉状态（零多余 Docker 标签，底部保留原生轨号切换条，随 F3 同步收起）
    HWND mixerDlgHwnd = nullptr;
    HWND tracksDisplay = nullptr;
    HWND masterDisplay = nullptr;
    bool mixerDlgSubclassed = false;
    bool tracksSubclassed = false;
    bool masterSubclassed = false;
    bool drawerOpen = false;
    bool expandRight = true;
    bool customWidth = false;
    int drawerWidthDip = 0; // 0 = 自动铺满目标轨外侧工作区
    bool showSendsCol = true;
    bool pendingOpen = false;
    MediaTrack* pendingOpenTrack = nullptr;
    int pendingOpenTab = -1;

    // 滑出动画与锚点跟踪
    bool animating = false;
    ULONGLONG animStartMs = 0;
    int lastAnchorX = -1;
    int lastAnchorTop = -1;
    int lastAnchorH = -1;

    // 右侧轨道物理推挤视口状态（tracksDisplay 内 splitX 右侧所有轨按 +drawerW 移位绘制与交互）
    bool pushShiftActive = false;
    int pushSplitX = 0;   // tracksDisplay 客户区 X：左侧原位绘制，右侧向右推开 pushDrawerW
    int pushDrawerW = 0;  // 当前推开像素宽度
    bool mcpPushCapture = false;
    HDC mcpBackDc = nullptr;
    HBITMAP mcpBackBmp = nullptr;
    HBITMAP mcpBackOldBmp = nullptr;
    int mcpBackW = 0;
    int mcpBackH = 0;

    // 外侧分隔条拖拽与悬停态
    bool resizingSplitter = false;
    int splitStartScreenX = 0;
    int splitStartWidthPx = 0;
    HitKind hoverKind = HitKind::None;
    int hoverA = -1;

    // 手动双击兜底状态（仅在窗口类未带 CS_DBLCLKS 时启用）
    ULONGLONG lastMcpClickMs = 0;
    POINT lastMcpClickPt{0, 0};
    HWND lastMcpClickHwnd = nullptr;
    uint64_t attachTask = 0;
    HWND pendingDisplay = nullptr;

    ViewTab tab = ViewTab::MiniChain;

    MediaTrack* track = nullptr;
    MediaTrack* lastObservedSelectedTrack = nullptr;
    std::string trackName;
    int trackNumber = 0;
    uint32_t trackRgb = 0x5A88C8;
    bool hasCustomTrackColor = false;
    int selectedSplitterFx = -1;
    int focusedFxIdx = -1;

    // 滚动状态与卡片位置索引
    int scrollX = 0;
    int maxScrollX = 0;
    int scrollY = 0;
    int maxScrollY = 0;
    std::vector<float> cardXOffsets;

    // 动态插件实时 GR 平滑
    std::unordered_map<int, double> smoothedGrDb;
    std::vector<GainMeter> visibleMeters;
    uint64_t meterTimer = 0;
    uint64_t syncTask = 0;

    // 交互命中的热点表（每次 Paint 重建）
    std::vector<HitZone> hits;

    // 正在拖拽的目标
    bool dragging = false;
    HitZone dragHit{};
    POINT dragStartPt{};
    double dragStartNorm = 0.0;
    double dragStartNorm2 = 0.0;
    bool dragMoved = false;
    bool dragShiftAtDown = false;
    double activeSendDragDb = 0.0;
    std::optional<ScopedUndoBlock> sendDragUndo;

    // 脏标记/节流
    uint64_t lastProjectVersion = 0;
    uint64_t lastSendsVersion = 0;
    MediaTrack* lastTrackPtr = nullptr;
    int lastFxCount = -1;
    int sendScrollOffset = 0;
};

StripState g_st;
std::atomic<bool> g_modEnabled{true};

// Win32 系统 API 链式 Hook（用于 REAPERMCPDisplay 零侵入分屏移位：左侧原位 + 中间抽屉 + 右侧推开后续轨）
HookHandle g_hookBeginPaint{};
HookHandle g_hookEndPaint{};
HookHandle g_hookInvalidateRect{};
HookHandle g_hookGetCursorPos{};

struct McpPaintRedirect {
    bool active = false;
    bool hookedBegin = false;
    HWND targetHwnd = nullptr;
    HDC realScreenDc = nullptr;
    int splitX = 0;
    int drawerW = 0;
    int clientW = 0;
    int clientH = 0;
};

thread_local McpPaintRedirect t_mcpPaint{};
thread_local int t_shiftCursorX = 0;

struct ScopedCursorShiftX {
    int prev = 0;
    explicit ScopedCursorShiftX(int dx) noexcept : prev(t_shiftCursorX) { t_shiftCursorX = dx; }
    ~ScopedCursorShiftX() noexcept { t_shiftCursorX = prev; }
};

void ReleaseMcpBackBuffer() noexcept {
    if (g_st.mcpBackDc) {
        if (g_st.mcpBackOldBmp) SelectObject(g_st.mcpBackDc, g_st.mcpBackOldBmp);
        if (g_st.mcpBackBmp) DeleteObject(g_st.mcpBackBmp);
        DeleteDC(g_st.mcpBackDc);
    }
    g_st.mcpBackDc = nullptr;
    g_st.mcpBackBmp = nullptr;
    g_st.mcpBackOldBmp = nullptr;
    g_st.mcpBackW = 0;
    g_st.mcpBackH = 0;
}

bool EnsureMcpBackBuffer(HWND hwnd, int w, int h) noexcept {
    if (w <= 0 || h <= 0) return false;
    if (g_st.mcpBackDc && g_st.mcpBackBmp && g_st.mcpBackW == w && g_st.mcpBackH == h) {
        return true;
    }
    ReleaseMcpBackBuffer();
    HDC screenDc = GetDC(hwnd);
    if (!screenDc) return false;
    g_st.mcpBackDc = CreateCompatibleDC(screenDc);
    if (g_st.mcpBackDc) {
        g_st.mcpBackBmp = CreateCompatibleBitmap(screenDc, w, h);
        if (g_st.mcpBackBmp) {
            g_st.mcpBackOldBmp = static_cast<HBITMAP>(SelectObject(g_st.mcpBackDc, g_st.mcpBackBmp));
            g_st.mcpBackW = w;
            g_st.mcpBackH = h;
        } else {
            DeleteDC(g_st.mcpBackDc);
            g_st.mcpBackDc = nullptr;
        }
    }
    ReleaseDC(hwnd, screenDc);
    return g_st.mcpBackDc != nullptr && g_st.mcpBackBmp != nullptr;
}

bool IsPushShiftActive() noexcept {
    return g_st.drawerOpen && g_st.pushShiftActive && g_st.pushDrawerW > 0 &&
           g_st.tracksDisplay && IsWindow(g_st.tracksDisplay);
}

HDC WINAPI HookedBeginPaint(HWND hwnd, LPPAINTSTRUCT lpPaint) {
    ScopedHookCall guard(g_hookBeginPaint);
    auto orig = g_hookBeginPaint.Next<decltype(&BeginPaint)>();
    HDC realDc = orig ? orig(hwnd, lpPaint) : nullptr;
    if (guard.ShouldRun() && realDc && lpPaint &&
        t_mcpPaint.active && hwnd == t_mcpPaint.targetHwnd &&
        g_st.mcpBackDc && g_st.mcpBackW >= t_mcpPaint.clientW && g_st.mcpBackH >= t_mcpPaint.clientH) {
        t_mcpPaint.realScreenDc = realDc;
        t_mcpPaint.hookedBegin = true;
        // 展开源绘制矩形以覆盖左侧原位轨与被抽屉覆盖的右侧源轨道区
        const int srcRight = (std::max)(t_mcpPaint.splitX, t_mcpPaint.clientW - t_mcpPaint.drawerW);
        lpPaint->rcPaint.left = 0;
        lpPaint->rcPaint.top = 0;
        lpPaint->rcPaint.right = std::clamp(srcRight, 0, t_mcpPaint.clientW);
        lpPaint->rcPaint.bottom = t_mcpPaint.clientH;
        lpPaint->hdc = g_st.mcpBackDc;
        return g_st.mcpBackDc;
    }
    return realDc;
}

BOOL WINAPI HookedEndPaint(HWND hwnd, const PAINTSTRUCT* lpPaint) {
    ScopedHookCall guard(g_hookEndPaint);
    auto orig = g_hookEndPaint.Next<decltype(&EndPaint)>();
    if (guard.ShouldRun() && lpPaint &&
        t_mcpPaint.active && t_mcpPaint.hookedBegin && hwnd == t_mcpPaint.targetHwnd &&
        t_mcpPaint.realScreenDc && g_st.mcpBackDc) {
        HDC screenDc = t_mcpPaint.realScreenDc;
        t_mcpPaint.hookedBegin = false;

        // 1. 左侧 [0, splitX)：当前目标轨及其左侧轨道原位显示
        if (t_mcpPaint.splitX > 0) {
            BitBlt(screenDc, 0, 0, t_mcpPaint.splitX, t_mcpPaint.clientH,
                   g_st.mcpBackDc, 0, 0, SRCCOPY);
        }
        // 2. 右侧 [splitX + drawerW, clientW)：把原本紧跟目标轨的后续轨物理推挤到抽屉右侧展示
        const int rightDstX = t_mcpPaint.splitX + t_mcpPaint.drawerW;
        const int rightW = t_mcpPaint.clientW - rightDstX;
        if (rightW > 0) {
            BitBlt(screenDc, rightDstX, 0, rightW, t_mcpPaint.clientH,
                   g_st.mcpBackDc, t_mcpPaint.splitX, 0, SRCCOPY);
        }

        PAINTSTRUCT restored = *lpPaint;
        restored.hdc = screenDc;
        return orig ? orig(hwnd, &restored) : TRUE;
    }
    return orig ? orig(hwnd, lpPaint) : FALSE;
}

BOOL WINAPI HookedInvalidateRect(HWND hwnd, const RECT* lpRect, BOOL bErase) {
    ScopedHookCall guard(g_hookInvalidateRect);
    auto orig = g_hookInvalidateRect.Next<decltype(&InvalidateRect)>();
    if (!orig) return FALSE;
    if (guard.ShouldRun() && lpRect && hwnd == g_st.tracksDisplay && IsPushShiftActive()) {
        // 当 REAPER 刷新被抽屉位置覆盖的右侧源轨道（如 30Hz VU 表/静音/推子拖动）时，同步映射到右侧推挤显示区
        if (lpRect->right > g_st.pushSplitX) {
            RECT shifted{};
            shifted.left = (std::max)(static_cast<int>(lpRect->left), g_st.pushSplitX) + g_st.pushDrawerW;
            shifted.top = lpRect->top;
            shifted.right = static_cast<int>(lpRect->right) + g_st.pushDrawerW;
            shifted.bottom = lpRect->bottom;
            orig(hwnd, &shifted, FALSE);
        }
        if (lpRect->left < g_st.pushSplitX) {
            RECT leftPart = *lpRect;
            if (leftPart.right > g_st.pushSplitX) leftPart.right = g_st.pushSplitX;
            return orig(hwnd, &leftPart, FALSE);
        }
        return TRUE;
    }
    return orig(hwnd, lpRect, bErase);
}

BOOL WINAPI HookedGetCursorPos(LPPOINT lpPoint) {
    ScopedHookCall guard(g_hookGetCursorPos);
    auto orig = g_hookGetCursorPos.Next<decltype(&GetCursorPos)>();
    const BOOL ok = orig ? orig(lpPoint) : FALSE;
    if (ok && lpPoint && guard.ShouldRun() && t_shiftCursorX != 0) {
        lpPoint->x += t_shiftCursorX;
    }
    return ok;
}

// 前向声明
void SyncMixerDrawer();
void QueueDrawerSync() {
    if (g_st.syncTask || !g_st.drawerOpen || !g_modEnabled.load()) return;
    g_st.syncTask = ReaperBridge::ScheduleUiTask(1, [] {
        g_st.syncTask = 0;
        if (g_st.drawerOpen) SyncMixerDrawer();
    });
}

void StopMeters() {
    ReaperBridge::RemoveTimerCallback(g_st.meterTimer);
    g_st.meterTimer = 0;
    g_st.visibleMeters.clear();
}

// 表头需要响应停播时的实时输入。只采集上次绘制中实际可见的增益衰减表。
void SampleVisibleMeters() {
    if (!g_modEnabled.load() || !g_st.drawerOpen || g_st.tab != ViewTab::MiniChain ||
        !g_st.hwnd || !IsWindowVisible(g_st.hwnd) || !g_st.track || g_st.visibleMeters.empty()) {
        StopMeters();
        return;
    }
    if (g_st.track != g_st.lastTrackPtr || g_st.lastProjectVersion != ProjectContext::Snapshot().version) return;
    for (const auto& meter : g_st.visibleMeters) {
        if (meter.fx >= g_st.lastFxCount) continue;
        const double gr = QueryFxGainReductionDb(g_st.track, meter.fx);
        double& prev = g_st.smoothedGrDb[meter.fx];
        // 衰减到当前读数即停止，避免恒定输入在实际读数和释放曲线之间来回跳动。
        double next = (std::min)(gr, prev * 0.82);
        if (std::fabs(next) < 0.05) next = 0.0;
        const auto height = [&](double db) {
            return std::lround(std::clamp(-db / 24.0, 0.0, 1.0) * meter.bounds.Height);
        };
        if (height(next) != height(prev)) InvalidateRect(g_st.hwnd, &meter.interior, FALSE);
        prev = next;
    }
}

void LayoutMixerDrawer();
void QueueMixerAttach(HWND display = nullptr);
void OpenDrawer(MediaTrack* targetTrack = nullptr, int forceTab = -1);
void CloseDrawer(bool restoreMixer = true);
void DetachMixerSubclasses(bool restoreMixer = true);

void PushHit(const RECT& rc, HitKind kind, int a = 0, int b = 0, int c = 0, double aux = 0.0) {
    g_st.hits.push_back({rc, kind, a, b, c, aux});
}

RECT MakeRect(float x, float y, float w, float h) noexcept {
    return {
        static_cast<LONG>(std::floor(x)),
        static_cast<LONG>(std::floor(y)),
        static_cast<LONG>(std::ceil(x + w)),
        static_cast<LONG>(std::ceil(y + h)),
    };
}

// 基于当前 REAPER 主题派生深凹仪表井底色（暗色主题微偏冷深炭蓝，亮色主题保持中性深槽）
rmf::theme::ColorRgb InstrumentWellColor(const rmf::theme::NativePalette& pal) noexcept {
    if (!pal.isDark) {
        return rmf::theme::AdjustLuma(pal.wellBg, -8);
    }
    const auto base = rmf::theme::AdjustLuma(pal.wellBg, -12);
    return {
        static_cast<uint8_t>((std::max)(8, static_cast<int>(base.r) - 2)),
        static_cast<uint8_t>((std::max)(11, static_cast<int>(base.g) - 1)),
        static_cast<uint8_t>((std::min)(255, static_cast<int>(base.b) + 4)),
    };
}

rmf::theme::ColorRgb DrawerFrameColor(const rmf::theme::NativePalette& pal) noexcept {
    if (g_st.hasCustomTrackColor) {
        return rmf::theme::FromRgb24(g_st.trackRgb);
    }
    return rmf::theme::MixRgb(pal.accent, pal.borderFocus, 0.55f);
}

void DrawPowerIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& col, float strokeW) {
    Gdiplus::Pen pen(col, strokeW);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&pen, cx - r, cy - r, r * 2.0f, r * 2.0f, -52.0f, 284.0f);
    g.DrawLine(&pen, cx, cy - r * 1.12f, cx, cy - r * 0.08f);
}

void DrawPopoutIcon(Gdiplus::Graphics& g, float x, float y, float sz, const Gdiplus::Color& col, float strokeW) {
    Gdiplus::Pen pen(col, strokeW);
    g.DrawRectangle(&pen, x + 1.0f, y + 1.0f, sz - 2.0f, sz - 2.0f);
    Gdiplus::SolidBrush hdr(col);
    g.FillRectangle(&hdr, x + 1.0f, y + 1.0f, sz - 2.0f, (std::max)(2.0f, sz * 0.28f));
}

void DrawSplitterIcon(Gdiplus::Graphics& g, float cx, float cy, float r, const Gdiplus::Color& col, float strokeW) {
    Gdiplus::Pen pen(col, strokeW);
    pen.SetStartCap(Gdiplus::LineCapRound);
    pen.SetEndCap(Gdiplus::LineCapRound);
    const float topY = cy - r * 0.68f;
    const float midY = cy - r * 0.06f;
    const float botY = cy + r * 0.56f;
    const float spread = r * 0.58f;
    g.DrawLine(&pen, cx, topY, cx, midY);
    g.DrawLine(&pen, cx - spread, midY, cx + spread, midY);
    g.DrawLine(&pen, cx - spread, midY, cx - spread, botY);
    g.DrawLine(&pen, cx, midY, cx, botY);
    g.DrawLine(&pen, cx + spread, midY, cx + spread, botY);

    Gdiplus::SolidBrush br(col);
    const float boxW = r * 0.36f;
    const float boxH = r * 0.28f;
    g.FillRectangle(&br, cx - boxW * 0.5f, topY - boxH * 0.35f, boxW, boxH);
    g.FillRectangle(&br, cx - spread - boxW * 0.5f, botY - boxH * 0.2f, boxW, boxH);
    g.FillRectangle(&br, cx - boxW * 0.5f, botY - boxH * 0.2f, boxW, boxH);
    g.FillRectangle(&br, cx + spread - boxW * 0.5f, botY - boxH * 0.2f, boxW, boxH);
}

bool IsBinaryParamText(const std::string& raw) noexcept {
    std::string lo;
    lo.reserve(raw.size());
    for (unsigned char c : raw) {
        if (!std::isspace(c)) lo.push_back(static_cast<char>(std::tolower(c)));
    }
    return lo == "on" || lo == "off" || lo == "yes" || lo == "no" ||
           lo == "enabled" || lo == "disabled" || lo == "bypassed" || lo == "active" ||
           lo == "inverted" || lo == "normal" || lo == "mono" || lo == "stereo" ||
           lo == "swapped" || lo == "true" || lo == "false";
}

// 绘制 REAPER 原生主题驱动的立体拉丝旋钮（暗底投影 + 270° 发光弧 + 微渐变金属帽 + 高对比指针）
void DrawKnob(Gdiplus::Graphics& g,
              float cx,
              float cy,
              float radius,
              double normVal,
              uint32_t accentRgb,
              const std::string& topLabel,
              const std::string& botValue,
              const Gdiplus::Font& labelFont,
              const Gdiplus::Font& valFont,
              double dpi,
              int fxIdx,
              int paramIdx) {
    const auto& pal = rmf::theme::CurrentPalette();
    normVal = std::clamp(normVal, 0.0, 1.0);
    const float r = radius;
    const float arcR = r + static_cast<float>(3.2 * dpi);

    // 顶部参数短名
    Gdiplus::SolidBrush lblBr(PalCol(pal.textSecondary));
    DrawTextUtf8(g, topLabel, labelFont,
                 Gdiplus::RectF(cx - r * 2.1f, cy - r - static_cast<float>(19.5 * dpi), r * 4.2f, static_cast<float>(14.5 * dpi)),
                 lblBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentFar);

    // 背景凹槽轨道弧（270°）
    const auto grooveCol = rmf::theme::AdjustLuma(pal.wellBg, pal.isDark ? -6 : -14);
    Gdiplus::Pen trackPen(PalCol(grooveCol), static_cast<float>(2.4 * dpi));
    trackPen.SetStartCap(Gdiplus::LineCapRound);
    trackPen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawArc(&trackPen, cx - arcR, cy - arcR, arcR * 2.0f, arcR * 2.0f, 135.0f, 270.0f);

    // 主题融合发光进度弧
    const float sweep = static_cast<float>(normVal * 270.0);
    if (sweep > 1.0f) {
        const auto mixed = rmf::theme::MixRgb(rmf::theme::FromRgb24(accentRgb), pal.accent, 0.50f);
        if (pal.isDark) {
            Gdiplus::Pen glowPen(PalCol(mixed, 58), static_cast<float>(4.4 * dpi));
            glowPen.SetStartCap(Gdiplus::LineCapRound);
            glowPen.SetEndCap(Gdiplus::LineCapRound);
            g.DrawArc(&glowPen, cx - arcR, cy - arcR, arcR * 2.0f, arcR * 2.0f, 135.0f, sweep);
        }
        Gdiplus::Pen valPen(PalCol(mixed), static_cast<float>(2.4 * dpi));
        valPen.SetStartCap(Gdiplus::LineCapRound);
        valPen.SetEndCap(Gdiplus::LineCapRound);
        g.DrawArc(&valPen, cx - arcR, cy - arcR, arcR * 2.0f, arcR * 2.0f, 135.0f, sweep);
    }

    // 旋钮底部柔和暗影底座
    Gdiplus::SolidBrush shadowBr(Gdiplus::Color(pal.isDark ? 95 : 42, 0, 0, 0));
    g.FillEllipse(&shadowBr, cx - r + 0.5f, cy - r + static_cast<float>(1.6 * dpi), r * 2.0f, r * 2.0f);

    // 垂直微渐变金属拉丝帽（严格基于当前 REAPER 主题明暗派生，保留原生质感）
    const auto capTop = rmf::theme::AdjustLuma(pal.btnActiveBg, pal.isDark ? 16 : 8);
    const auto capBot = rmf::theme::AdjustLuma(pal.wellBg, pal.isDark ? -2 : -10);
    Gdiplus::LinearGradientBrush capBr(
        Gdiplus::PointF(cx, cy - r),
        Gdiplus::PointF(cx, cy + r),
        PalCol(capTop),
        PalCol(capBot));
    g.FillEllipse(&capBr, cx - r, cy - r, r * 2.0f, r * 2.0f);

    // 旋钮外圈细描边 + 顶部细微金属高光弧
    Gdiplus::Pen rimPen(PalCol(rmf::theme::AdjustLuma(pal.wellBg, pal.isDark ? -14 : -20)), static_cast<float>(1.15 * dpi));
    g.DrawEllipse(&rimPen, cx - r, cy - r, r * 2.0f, r * 2.0f);
    if (pal.isDark) {
        Gdiplus::Pen bevelPen(Gdiplus::Color(44, 255, 255, 255), static_cast<float>(1.0 * dpi));
        g.DrawArc(&bevelPen, cx - r + 1.2f, cy - r + 1.2f, (r - 1.2f) * 2.0f, (r - 1.2f) * 2.0f, 205.0f, 130.0f);
    }

    // 高对比指针线 + 指示端圆点
    const double angleRad = (135.0 + normVal * 270.0) * (kPi / 180.0);
    const float cosA = static_cast<float>(std::cos(angleRad));
    const float sinA = static_cast<float>(std::sin(angleRad));
    const float px0 = cx + cosA * (r * 0.18f);
    const float py0 = cy + sinA * (r * 0.18f);
    const float px1 = cx + cosA * (r * 0.80f);
    const float py1 = cy + sinA * (r * 0.80f);
    Gdiplus::Pen ptrPen(PalCol(pal.textPrimary), static_cast<float>(1.8 * dpi));
    ptrPen.SetStartCap(Gdiplus::LineCapRound);
    ptrPen.SetEndCap(Gdiplus::LineCapRound);
    g.DrawLine(&ptrPen, px0, py0, px1, py1);

    // 底部精确读数
    Gdiplus::SolidBrush valBr(PalCol(pal.textPrimary));
    DrawTextUtf8(g, botValue, valFont,
                 Gdiplus::RectF(cx - r * 2.2f, cy + r + static_cast<float>(4.8 * dpi), r * 4.4f, static_cast<float>(14.5 * dpi)),
                 valBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentNear);

    PushHit(MakeRect(cx - r - 6.0f, cy - r - 6.0f, (r + 6.0f) * 2.0f, (r + 6.0f) * 2.0f),
            HitKind::CardKnob, fxIdx, paramIdx, 0, normVal);
}

// 计算单段 EQ 在频率 f 处的近似 dB 响应（用于高精度实时频响曲线绘制）
double EvalEqBandDb(int bandType, double freqHz, double gainDb, double q, double f) noexcept {
    freqHz = std::clamp(freqHz, 20.0, 20000.0);
    q = std::clamp(q, 0.25, 12.0);
    const double oct = std::log2((std::max)(10.0, f) / freqHz);
    switch (bandType) {
        case 1: { // HighPass
            if (f >= freqHz * 1.4) return 0.0;
            const double ratio = freqHz / (std::max)(10.0, f);
            return -20.0 * std::log10(std::sqrt(1.0 + std::pow(ratio, 4.0)));
        }
        case 0: { // LowPass
            if (f <= freqHz * 0.7) return 0.0;
            const double ratio = f / freqHz;
            return -20.0 * std::log10(std::sqrt(1.0 + std::pow(ratio, 4.0)));
        }
        case 3: { // LowShelf
            const double t = 1.0 / (1.0 + std::exp(oct * 3.2));
            return gainDb * t;
        }
        case 4: { // HighShelf
            const double t = 1.0 / (1.0 + std::exp(-oct * 3.2));
            return gainDb * t;
        }
        case 5: { // Notch
            const double w = 0.25 / q;
            return -24.0 * std::exp(-(oct * oct) / (2.0 * w * w));
        }
        default: { // Peak / Bell
            const double w = 0.85 / q;
            return gainDb * std::exp(-(oct * oct) / (2.0 * w * w));
        }
    }
}

void DrawEqGraph(Gdiplus::Graphics& g,
                 const Gdiplus::RectF& plot,
                 MediaTrack* track,
                 int fxIdx,
                 const FxSemanticProfile& prof,
                 const Gdiplus::Font& tinyFont,
                 double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    const auto wellCol = InstrumentWellColor(pal);
    Gdiplus::SolidBrush bgBr(PalCol(wellCol));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(rmf::theme::AdjustLuma(pal.border, pal.isDark ? -6 : 0)), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), borderPen);

    // 对数频率网格与 dB 水平网格
    const auto fineGridCol = rmf::theme::AdjustLuma(wellCol, pal.isDark ? 14 : -14);
    const auto majorGridCol = rmf::theme::AdjustLuma(wellCol, pal.isDark ? 24 : -24);
    Gdiplus::Pen gridPen(PalCol(fineGridCol), 1.0f);
    Gdiplus::Pen zeroPen(PalCol(majorGridCol), 1.0f);
    static constexpr double kGridFreqs[8] = {50, 100, 200, 500, 1000, 2000, 5000, 10000};
    for (double gf : kGridFreqs) {
        const float tx = static_cast<float>((std::log10(gf) - std::log10(20.0)) / (std::log10(20000.0) - std::log10(20.0)));
        const float x = plot.X + tx * plot.Width;
        g.DrawLine(&gridPen, x, plot.Y + 2, x, plot.Y + plot.Height - 2);
    }
    const float midY = plot.Y + plot.Height * 0.5f;
    g.DrawLine(&zeroPen, plot.X + 2, midY, plot.X + plot.Width - 2, midY);
    for (int step : {-2, -1, 1, 2}) {
        const float gy = midY - static_cast<float>(step) * (plot.Height * 0.153f);
        if (gy > plot.Y + 4 && gy < plot.Y + plot.Height - 4) {
            g.DrawLine(&gridPen, plot.X + 2, gy, plot.X + plot.Width - 2, gy);
        }
    }

    // 左侧紧凑 dB 刻度（+12 / 0 / -12）
    Gdiplus::SolidBrush tickBr(PalCol(pal.textMuted, 190));
    const float tickW = static_cast<float>(26.0 * dpi);
    const float tickH = static_cast<float>(11.0 * dpi);
    DrawTextUtf8(g, "+12", tinyFont, Gdiplus::RectF(plot.X + 3, midY - plot.Height * 0.306f - tickH * 0.5f, tickW, tickH), tickBr);
    DrawTextUtf8(g, "0 dB", tinyFont, Gdiplus::RectF(plot.X + 3, midY - tickH * 0.5f, tickW + 6, tickH), tickBr);
    DrawTextUtf8(g, "-12", tinyFont, Gdiplus::RectF(plot.X + 3, midY + plot.Height * 0.306f - tickH * 0.5f, tickW, tickH), tickBr);

    // 解析各频段实时值（严格过滤未建/禁用频段，实时读取真实滤波形状 Shape）
    struct LiveBand {
        int bandVecIdx = 0;
        int type = 2;
        double freqHz = 1000.0;
        double gainDb = 0.0;
        double q = 1.0;
        uint32_t color = 0x56A8FF;
        int freqParam = -1;
        int gainParam = -1;
        int qParam = -1;
        bool active = true;
    };
    std::vector<LiveBand> live;
    live.reserve(prof.eqBands.size());

    auto parseShapeType = [](const std::string& raw, int fallback) -> int {
        std::string lo = raw;
        for (char& ch : lo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lo.find("low cut") != std::string::npos || lo.find("high pass") != std::string::npos || lo.find("high-pass") != std::string::npos || lo == "hp") return 1;
        if (lo.find("high cut") != std::string::npos || lo.find("low pass") != std::string::npos || lo.find("low-pass") != std::string::npos || lo == "lp") return 0;
        if (lo.find("low shelf") != std::string::npos || lo.find("low-shelf") != std::string::npos) return 3;
        if (lo.find("high shelf") != std::string::npos || lo.find("high-shelf") != std::string::npos) return 4;
        if (lo.find("notch") != std::string::npos) return 5;
        if (lo.find("bell") != std::string::npos || lo.find("peak") != std::string::npos || lo.find("band") != std::string::npos) return 2;
        return fallback;
    };

    for (size_t bi = 0; bi < prof.eqBands.size(); ++bi) {
        const auto& b = prof.eqBands[bi];
        // 1. 过滤未创建/未使用的动态槽位（如 FabFilter Pro-Q 的 Band N Used == 0）
        if (b.usedParam >= 0 && TrackFX_GetParamNormalized) {
            if (TrackFX_GetParamNormalized(track, fxIdx, b.usedParam) < 0.5) continue;
        }
        // 2. 过滤被禁用/旁通的频段
        if (b.isReaEq && b.reaEqRawType >= 0 && TrackFX_GetEQBandEnabled) {
            if (!TrackFX_GetEQBandEnabled(track, fxIdx, b.reaEqRawType, b.bandIndex)) continue;
        } else if (b.enableParam >= 0 && TrackFX_GetParamNormalized) {
            const bool v = TrackFX_GetParamNormalized(track, fxIdx, b.enableParam) >= 0.5;
            const bool isOn = b.enableIsBypass ? !v : v;
            if (!isOn) continue;
        }

        LiveBand lb{};
        lb.bandVecIdx = static_cast<int>(bi);
        lb.type = b.bandType;
        lb.color = b.colorRgb;
        lb.freqParam = b.freqParam;
        lb.gainParam = b.gainParam;
        lb.qParam = b.qParam;

        if (b.shapeParam >= 0) {
            lb.type = parseShapeType(FormatFxParamValue(track, fxIdx, b.shapeParam), lb.type);
        }
        if (b.freqParam >= 0) {
            const std::string fStr = FormatFxParamValue(track, fxIdx, b.freqParam);
            double hz = ParseLeadingNumber(fStr, -1.0);
            if (fStr.find("kHz") != std::string::npos || fStr.find("khz") != std::string::npos ||
                fStr.find("KHz") != std::string::npos || fStr.find("k") != std::string::npos) {
                hz *= 1000.0;
            }
            if (hz < 15.0 && TrackFX_GetParamNormalized) {
                const double n = TrackFX_GetParamNormalized(track, fxIdx, b.freqParam);
                hz = 20.0 * std::pow(1000.0, n);
            }
            lb.freqHz = std::clamp(hz, 20.0, 20000.0);
        }
        if (b.gainParam >= 0) {
            const std::string gStr = FormatFxParamValue(track, fxIdx, b.gainParam);
            double db = ParseLeadingNumber(gStr, 999.0);
            if (db > 100.0 && TrackFX_GetParamNormalized) {
                const double n = TrackFX_GetParamNormalized(track, fxIdx, b.gainParam);
                db = (n - 0.5) * 36.0;
            }
            lb.gainDb = std::clamp(db, -24.0, 24.0);
        }
        if (b.qParam >= 0 && TrackFX_GetParamNormalized) {
            const std::string qStr = FormatFxParamValue(track, fxIdx, b.qParam);
            double qv = ParseLeadingNumber(qStr, -1.0);
            if (qv <= 0.05) {
                qv = 0.4 + TrackFX_GetParamNormalized(track, fxIdx, b.qParam) * 4.0;
            }
            lb.q = std::clamp(qv, 0.3, 10.0);
        }
        live.push_back(lb);
    }

    // 合成连续频响曲线并半透明填充
    constexpr double kMaxDispDb = 18.0;
    constexpr int kSamples = 72;
    std::vector<Gdiplus::PointF> curvePts;
    curvePts.reserve(kSamples);
    for (int i = 0; i < kSamples; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(kSamples - 1);
        const double f = 20.0 * std::pow(1000.0, t);
        double totalDb = 0.0;
        for (const auto& lb : live) {
            if (!lb.active) continue;
            totalDb += EvalEqBandDb(lb.type, lb.freqHz, lb.gainDb, lb.q, f);
        }
        totalDb = std::clamp(totalDb, -kMaxDispDb, kMaxDispDb);
        const float px = plot.X + static_cast<float>(t) * plot.Width;
        const float py = midY - static_cast<float>(totalDb / kMaxDispDb) * (plot.Height * 0.46f);
        curvePts.push_back({px, py});
    }

    if (curvePts.size() >= 2) {
        Gdiplus::GraphicsPath fillPath;
        fillPath.AddLine(curvePts.front().X, midY, curvePts.front().X, curvePts.front().Y);
        fillPath.AddLines(curvePts.data(), static_cast<INT>(curvePts.size()));
        fillPath.AddLine(curvePts.back().X, curvePts.back().Y, curvePts.back().X, midY);
        fillPath.CloseFigure();

        Gdiplus::LinearGradientBrush fillBr(
            Gdiplus::PointF(plot.X, plot.Y),
            Gdiplus::PointF(plot.X, plot.Y + plot.Height),
            PalCol(pal.accent, pal.isDark ? 68 : 48),
            PalCol(pal.accent, 14));
        g.FillPath(&fillBr, &fillPath);

        if (pal.isDark) {
            Gdiplus::Pen glowPen(PalCol(pal.accent, 64), static_cast<float>(3.6 * dpi));
            g.DrawLines(&glowPen, curvePts.data(), static_cast<INT>(curvePts.size()));
        }
        Gdiplus::Pen curvePen(PalCol(rmf::theme::MixRgb(pal.textPrimary, pal.accent, 0.28f)), static_cast<float>(1.7 * dpi));
        g.DrawLines(&curvePen, curvePts.data(), static_cast<INT>(curvePts.size()));
    }

    // 彩色可拖拽频段节点（拖节点改 Freq/Gain，滚轮改 Q）
    const float nodeR = static_cast<float>(4.5 * dpi);
    for (const auto& lb : live) {
        const double tx = (std::log10(lb.freqHz) - std::log10(20.0)) / (std::log10(20000.0) - std::log10(20.0));
        const float nx = plot.X + static_cast<float>(std::clamp(tx, 0.02, 0.98)) * plot.Width;
        const float ny = std::clamp(midY - static_cast<float>(lb.gainDb / kMaxDispDb) * (plot.Height * 0.46f),
                                    plot.Y + nodeR + 1, plot.Y + plot.Height - nodeR - 1);

        Gdiplus::SolidBrush glowBr(RgbCol(lb.color, 65));
        g.FillEllipse(&glowBr, nx - nodeR * 1.7f, ny - nodeR * 1.7f, nodeR * 3.4f, nodeR * 3.4f);
        Gdiplus::SolidBrush dotBr(RgbCol(lb.color));
        g.FillEllipse(&dotBr, nx - nodeR, ny - nodeR, nodeR * 2.0f, nodeR * 2.0f);
        Gdiplus::Pen ringPen(RgbCol(0xFFFFFF, 220), 1.0f);
        g.DrawEllipse(&ringPen, nx - nodeR, ny - nodeR, nodeR * 2.0f, nodeR * 2.0f);

        PushHit(MakeRect(nx - nodeR * 2.4f, ny - nodeR * 2.4f, nodeR * 4.8f, nodeR * 4.8f),
                HitKind::CardEqNode, fxIdx, lb.bandVecIdx, lb.freqParam, static_cast<double>(lb.gainParam));
    }

    // 底部对数频标（50 / 100 / 500 / 1k / 5k / 10k）
    struct FreqMark { double hz; const char* lbl; };
    static constexpr FreqMark kMarks[] = {
        {50, "50"}, {100, "100"}, {500, "500"}, {1000, "1k"}, {5000, "5k"}, {10000, "10k"}
    };
    const float fLblY = plot.Y + plot.Height - static_cast<float>(12.5 * dpi);
    for (const auto& m : kMarks) {
        const float tx = static_cast<float>((std::log10(m.hz) - std::log10(20.0)) / (std::log10(20000.0) - std::log10(20.0)));
        const float lx = plot.X + tx * plot.Width;
        if (lx > plot.X + 26.0f * dpi && lx < plot.X + plot.Width - 16.0f * dpi) {
            DrawTextUtf8(g, m.lbl, tinyFont,
                         Gdiplus::RectF(lx - static_cast<float>(14 * dpi), fLblY, static_cast<float>(28 * dpi), static_cast<float>(11.5 * dpi)),
                         tickBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        }
    }
}

void DrawGainMeter(Gdiplus::Graphics& g, const GainMeter& meter) {
    const auto& r = meter.bounds;
    Gdiplus::SolidBrush bg(meter.background);
    g.FillRectangle(&bg, r);
    Gdiplus::Pen border(meter.grid, 1.0f);
    g.DrawRectangle(&border, r);
    for (int i = 1; i < 4; ++i) {
        const float y = r.Y + r.Height * (i * 0.25f);
        g.DrawLine(&border, r.X, y, r.X + r.Width, y);
    }
    const auto it = g_st.smoothedGrDb.find(meter.fx);
    if (it == g_st.smoothedGrDb.end()) return;
    const double level = std::clamp(-it->second / 24.0, 0.0, 1.0);
    if (level > 0.005) {
        Gdiplus::SolidBrush fill(meter.fill);
        const float height = static_cast<float>(level) * r.Height;
        g.FillRectangle(&fill, r.X + 1.0f, r.Y + 1.0f, r.Width - 2.0f, (std::max)(1.0f, height - 1.0f));
    }
}

void DrawDynamicsGraph(Gdiplus::Graphics& g,
                       const Gdiplus::RectF& plot,
                       MediaTrack* track,
                       int fxIdx,
                       const FxSemanticProfile& prof,
                       const Gdiplus::Font& tinyFont,
                       double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    const auto wellCol = InstrumentWellColor(pal);
    Gdiplus::SolidBrush bgBr(PalCol(wellCol));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(rmf::theme::AdjustLuma(pal.border, pal.isDark ? -6 : 0)), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), borderPen);

    const float grBarW = static_cast<float>(10.0 * dpi);
    const Gdiplus::RectF curveRc(plot.X + static_cast<float>(5 * dpi), plot.Y + static_cast<float>(5 * dpi),
                                 (std::max)(24.0f, plot.Width - grBarW - static_cast<float>(14 * dpi)),
                                 (std::max)(24.0f, plot.Height - static_cast<float>(14 * dpi)));

    // 5x5 网格 + 1:1 参考对角线 + -36/-24/-12 刻度
    const auto fineGridCol = rmf::theme::AdjustLuma(wellCol, pal.isDark ? 15 : -15);
    const auto majorGridCol = rmf::theme::AdjustLuma(wellCol, pal.isDark ? 26 : -26);
    Gdiplus::Pen gridPen(PalCol(fineGridCol), 1.0f);
    for (int i = 1; i < 5; ++i) {
        const float gx = curveRc.X + curveRc.Width * (i * 0.2f);
        const float gy = curveRc.Y + curveRc.Height * (i * 0.2f);
        g.DrawLine(&gridPen, gx, curveRc.Y, gx, curveRc.Y + curveRc.Height);
        g.DrawLine(&gridPen, curveRc.X, gy, curveRc.X + curveRc.Width, gy);
    }
    Gdiplus::Pen refPen(PalCol(majorGridCol), 1.0f);
    refPen.SetDashStyle(Gdiplus::DashStyleDash);
    g.DrawLine(&refPen, curveRc.X, curveRc.Y + curveRc.Height, curveRc.X + curveRc.Width, curveRc.Y);

    Gdiplus::SolidBrush tickBr(PalCol(pal.textMuted, 185));
    const float th = static_cast<float>(10.0 * dpi);
    DrawTextUtf8(g, "-36", tinyFont, Gdiplus::RectF(curveRc.X + curveRc.Width * 0.36f - 10, curveRc.Y + curveRc.Height, static_cast<float>(22 * dpi), th), tickBr, Gdiplus::StringAlignmentCenter);
    DrawTextUtf8(g, "-12", tinyFont, Gdiplus::RectF(curveRc.X + curveRc.Width * 0.78f - 10, curveRc.Y + curveRc.Height, static_cast<float>(22 * dpi), th), tickBr, Gdiplus::StringAlignmentCenter);
    DrawTextUtf8(g, "-12", tinyFont, Gdiplus::RectF(curveRc.X + 2, curveRc.Y + curveRc.Height * 0.2f - th * 0.5f, static_cast<float>(24 * dpi), th), tickBr);
    DrawTextUtf8(g, "-36", tinyFont, Gdiplus::RectF(curveRc.X + 2, curveRc.Y + curveRc.Height * 0.6f - th * 0.5f, static_cast<float>(24 * dpi), th), tickBr);

    // 读取实时阈值/驱动增益、上限与比率
    const bool isLimiter = (prof.category == FxCategory::Limiter);
    const bool isGate = (prof.category == FxCategory::ExpanderGate);

    double ceilingDb = 0.0;
    if (isLimiter && prof.idxCeiling >= 0) {
        const std::string cs = FormatFxParamValue(track, fxIdx, prof.idxCeiling);
        const double parsed = ParseLeadingNumber(cs, 999.0);
        if (parsed <= 0.5 && parsed >= -48.0) ceilingDb = std::clamp(parsed, -48.0, 0.0);
        else if (TrackFX_GetParamNormalized) ceilingDb = -30.0 + TrackFX_GetParamNormalized(track, fxIdx, prof.idxCeiling) * 30.0;
    }

    double threshDb = -18.0;
    double limiterDriveDb = 0.0;
    bool limiterUsesPositiveGain = false;
    if (prof.idxThresh >= 0) {
        const std::string ts = FormatFxParamValue(track, fxIdx, prof.idxThresh);
        const double parsed = ParseLeadingNumber(ts, 999.0);
        if (isLimiter) {
            char pNameBuf[64]{};
            if (TrackFX_GetParamName) TrackFX_GetParamName(track, fxIdx, prof.idxThresh, pNameBuf, sizeof(pNameBuf));
            std::string pLo = pNameBuf;
            for (char& ch : pLo) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            limiterUsesPositiveGain = (parsed > 0.01) || (pLo.find("gain") != std::string::npos) || (pLo.find("drive") != std::string::npos);
            if (limiterUsesPositiveGain) {
                limiterDriveDb = (parsed >= 0.0 && parsed <= 48.0)
                                     ? parsed
                                     : (TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxThresh) * 30.0 : 0.0);
                threshDb = std::clamp(ceilingDb - limiterDriveDb, -60.0, 0.0);
            } else if (parsed <= 0.0 && parsed >= -90.0) {
                threshDb = parsed;
            } else if (TrackFX_GetParamNormalized) {
                threshDb = -60.0 + TrackFX_GetParamNormalized(track, fxIdx, prof.idxThresh) * 60.0;
            }
        } else {
            if (parsed <= 0.0 && parsed >= -90.0) threshDb = parsed;
            else if (TrackFX_GetParamNormalized) threshDb = -60.0 + TrackFX_GetParamNormalized(track, fxIdx, prof.idxThresh) * 60.0;
        }
    }
    double ratio = isLimiter ? 20.0 : 3.0;
    if (prof.idxRatio >= 0) {
        const std::string rs = FormatFxParamValue(track, fxIdx, prof.idxRatio);
        const double parsed = ParseLeadingNumber(rs, -1.0);
        if (parsed >= 1.0 && parsed <= 100.0) ratio = parsed;
        else if (TrackFX_GetParamNormalized) ratio = 1.0 + TrackFX_GetParamNormalized(track, fxIdx, prof.idxRatio) * 15.0;
    }

    auto dbToX = [&](double db) {
        return curveRc.X + static_cast<float>(std::clamp((db + 60.0) / 60.0, 0.0, 1.0)) * curveRc.Width;
    };
    auto dbToY = [&](double db) {
        return curveRc.Y + curveRc.Height - static_cast<float>(std::clamp((db + 60.0) / 60.0, 0.0, 1.0)) * curveRc.Height;
    };

    std::vector<Gdiplus::PointF> pts;
    for (int i = 0; i <= 48; ++i) {
        const double inDb = -60.0 + (static_cast<double>(i) / 48.0) * 60.0;
        double outDb = inDb;
        if (isGate) {
            if (inDb < threshDb) {
                outDb = threshDb - (threshDb - inDb) * ratio;
            }
        } else if (isLimiter) {
            if (limiterUsesPositiveGain) {
                outDb = (std::min)(ceilingDb, inDb + limiterDriveDb);
            } else {
                const double base = (inDb > threshDb) ? (threshDb + (inDb - threshDb) / 20.0) : inDb;
                outDb = (std::min)(ceilingDb, base);
            }
        } else {
            if (inDb > threshDb) {
                outDb = threshDb + (inDb - threshDb) / (std::max)(1.0, ratio);
            }
        }
        pts.push_back({dbToX(inDb), dbToY(outDb)});
    }
    const auto lineCol = rmf::theme::MixRgb(rmf::theme::FromRgb24(CategoryAccentRgb(prof.category)), pal.accent, 0.45f);
    if (pal.isDark) {
        Gdiplus::Pen glowPen(PalCol(lineCol, 65), static_cast<float>(3.8 * dpi));
        g.DrawLines(&glowPen, pts.data(), static_cast<INT>(pts.size()));
    }
    Gdiplus::Pen curvePen(PalCol(lineCol), static_cast<float>(1.9 * dpi));
    g.DrawLines(&curvePen, pts.data(), static_cast<INT>(pts.size()));

    // 拐点圆球 + 注册整块动态曲线画布直接拖拽（横拖调 Threshold/Gain，纵拖调 Ratio/Ceiling）
    const float kx = dbToX(threshDb);
    const float ky = dbToY(isLimiter ? (limiterUsesPositiveGain ? ceilingDb : (std::min)(threshDb, ceilingDb)) : threshDb);
    const float kr = static_cast<float>(4.2 * dpi);
    Gdiplus::SolidBrush kGlow(PalCol(lineCol, 65));
    g.FillEllipse(&kGlow, kx - kr * 1.7f, ky - kr * 1.7f, kr * 3.4f, kr * 3.4f);
    Gdiplus::SolidBrush kBr(PalCol(lineCol));
    g.FillEllipse(&kBr, kx - kr, ky - kr, kr * 2.0f, kr * 2.0f);
    Gdiplus::Pen kRing(Gdiplus::Color(220, 255, 255, 255), 1.0f);
    g.DrawEllipse(&kRing, kx - kr, ky - kr, kr * 2.0f, kr * 2.0f);

    const int dynXParam = prof.idxThresh;
    const int dynYParam = (prof.category == FxCategory::Limiter) ? prof.idxCeiling : prof.idxRatio;
    if (dynXParam >= 0 || dynYParam >= 0) {
        PushHit(MakeRect(curveRc.X, curveRc.Y, curveRc.Width, curveRc.Height),
                HitKind::CardDynKnee, fxIdx, dynXParam, dynYParam);
    }

    // 右侧分段实时 GR（增益衰减）表
    const float gx = plot.X + plot.Width - grBarW - static_cast<float>(4.0 * dpi);
    const float gy = plot.Y + static_cast<float>(5.0 * dpi);
    const float gh = (std::max)(20.0f, plot.Height - static_cast<float>(10.0 * dpi));
    Gdiplus::RectF clip;
    g.GetVisibleClipBounds(&clip);
    RECT interior{
        static_cast<LONG>(std::ceil((std::max)(gx, clip.X))),
        static_cast<LONG>(std::ceil((std::max)(gy, clip.Y))),
        static_cast<LONG>(std::floor((std::min)(gx + grBarW, clip.X + clip.Width))),
        static_cast<LONG>(std::floor((std::min)(gy + gh, clip.Y + clip.Height)))};
    const GainMeter meter{fxIdx, {gx, gy, grBarW, gh}, interior,
                          PalCol(rmf::theme::AdjustLuma(wellCol, pal.isDark ? -4 : -8)),
                          PalCol(fineGridCol), prof.category == FxCategory::Limiter ? PalCol(pal.vuHigh) : PalCol(lineCol)};
    DrawGainMeter(g, meter);
    if (prof.hasGainReduction && !IsRectEmpty(&interior)) g_st.visibleMeters.push_back(meter);
}

void DrawSpaceEnvelopeGraph(Gdiplus::Graphics& g,
                            const Gdiplus::RectF& plot,
                            MediaTrack* track,
                            int fxIdx,
                            const FxSemanticProfile& prof,
                            double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    const auto wellCol = InstrumentWellColor(pal);
    Gdiplus::SolidBrush bgBr(PalCol(wellCol));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(rmf::theme::AdjustLuma(pal.border, pal.isDark ? -6 : 0)), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(3.0 * dpi), borderPen);
    Gdiplus::Pen gridPen(PalCol(rmf::theme::AdjustLuma(wellCol, pal.isDark ? 14 : -14)), 1.0f);
    for (int i = 1; i < 4; ++i) {
        const float gx = plot.X + plot.Width * (i * 0.25f);
        g.DrawLine(&gridPen, gx, plot.Y + 2, gx, plot.Y + plot.Height - 2);
    }

    const uint32_t acc = CategoryAccentRgb(prof.category);
    if (prof.category == FxCategory::Delay) {
        const double timeN = (prof.idxTime >= 0 && TrackFX_GetParamNormalized) ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxTime) : 0.35;
        const double fbN = (prof.idxFeedback >= 0 && TrackFX_GetParamNormalized) ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxFeedback) : 0.45;
        const float spacing = static_cast<float>(10.0 * dpi + timeN * 26.0 * dpi);
        float amp = 0.88f;
        float x = plot.X + static_cast<float>(12.0 * dpi);
        const float baseY = plot.Y + plot.Height - static_cast<float>(6.0 * dpi);
        const float maxH = plot.Height - static_cast<float>(14.0 * dpi);
        while (x < plot.X + plot.Width - 6.0f && amp > 0.04f) {
            const float bh = amp * maxH;
            Gdiplus::SolidBrush bBr(RgbCol(acc, static_cast<BYTE>(std::clamp(amp * 235.0f, 45.0f, 235.0f))));
            g.FillRectangle(&bBr, x, baseY - bh, static_cast<float>(4.0 * dpi), bh);
            x += spacing;
            amp *= static_cast<float>(0.32 + fbN * 0.56);
        }
    } else {
        // 混响声学尾音衰减包络
        const double decayN = (prof.idxDecay >= 0 && TrackFX_GetParamNormalized) ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxDecay) :
                              ((prof.idxSize >= 0 && TrackFX_GetParamNormalized) ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxSize) : 0.48);
        const double preN = (prof.idxPreDelay >= 0 && TrackFX_GetParamNormalized) ? TrackFX_GetParamNormalized(track, fxIdx, prof.idxPreDelay) : 0.08;
        const float x0 = plot.X + static_cast<float>(6.0 * dpi + preN * plot.Width * 0.25);
        const float baseY = plot.Y + plot.Height - static_cast<float>(5.0 * dpi);
        const float maxH = plot.Height - static_cast<float>(12.0 * dpi);
        const float decayRate = static_cast<float>(1.6 + (1.0 - decayN) * 5.2);

        Gdiplus::GraphicsPath path;
        path.AddLine(x0, baseY, x0, baseY - maxH * 0.88f);
        constexpr int kSteps = 32;
        for (int i = 1; i <= kSteps; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kSteps);
            const float px = x0 + t * (plot.X + plot.Width - 6.0f - x0);
            const float py = baseY - maxH * 0.88f * std::exp(-decayRate * t);
            path.AddLine(px, py, px, py);
        }
        path.AddLine(plot.X + plot.Width - 6.0f, baseY, x0, baseY);
        path.CloseFigure();

        Gdiplus::SolidBrush fillBr(RgbCol(acc, 55));
        g.FillPath(&fillBr, &path);
        Gdiplus::Pen edgePen(RgbCol(acc, 220), static_cast<float>(1.6 * dpi));
        g.DrawPath(&edgePen, &path);
    }

    // 注册空间画布直接拖拽（Delay：横拖 Time / 纵拖 Feedback；Reverb：横拖 Decay/Size / 纵拖 Mix/Damping）
    const int sxParam = (prof.category == FxCategory::Delay)
                            ? prof.idxTime
                            : (prof.idxDecay >= 0 ? prof.idxDecay : prof.idxSize);
    const int syParam = (prof.category == FxCategory::Delay)
                            ? prof.idxFeedback
                            : (prof.idxMix >= 0 ? prof.idxMix : prof.idxDamping);
    if (sxParam >= 0 || syParam >= 0) {
        PushHit(MakeRect(plot.X, plot.Y, plot.Width, plot.Height),
                HitKind::CardSpaceGraph, fxIdx, sxParam, syParam);
    }
}

// Pro Tools 风格 REAPER 原生纵向发送槽（支持竖拖实时调电平、Shift+单击静音、双击开目标 FX）
void DrawLeftSendsStrip(Gdiplus::Graphics& g,
                        const Gdiplus::RectF& rc,
                        MediaTrack* track,
                        const Gdiplus::Font& titleFont,
                        const Gdiplus::Font& smallFont,
                        const Gdiplus::Font& tinyFont,
                        double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    Gdiplus::SolidBrush bgBr(PalCol(pal.panelBg));
    g.FillRectangle(&bgBr, rc);
    Gdiplus::Pen divPen(PalCol(pal.border), 1.0f);
    g.DrawLine(&divPen, rc.X + rc.Width - 1, rc.Y, rc.X + rc.Width - 1, rc.Y + rc.Height);

    const float pad = static_cast<float>(5.0 * dpi);
    const float hdrH = static_cast<float>(18.0 * dpi);
    float y = rc.Y + pad;

    // 顶栏：SENDS 标题 + 紧凑 `+` 新建 Aux 发送按钮
    Gdiplus::SolidBrush hdrBr(PalCol(pal.textSecondary));
    DrawTextUtf8(g, "SENDS", tinyFont, Gdiplus::RectF(rc.X + pad, y, rc.Width - pad * 2 - static_cast<float>(20 * dpi), hdrH),
                 hdrBr, Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);

    const float addSz = static_cast<float>(16.0 * dpi);
    const float addX = rc.X + rc.Width - pad - addSz;
    const float addY = y + (hdrH - addSz) * 0.5f;
    Gdiplus::SolidBrush addBg(PalCol(pal.btnBg));
    FillRoundRect(g, addX, addY, addSz, addSz, static_cast<float>(2.0 * dpi), addBg);
    Gdiplus::Pen addEdge(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, addX, addY, addSz, addSz, static_cast<float>(2.0 * dpi), addEdge);
    Gdiplus::SolidBrush addTxt(PalCol(pal.textPrimary));
    DrawTextUtf8(g, "+", smallFont, Gdiplus::RectF(addX, addY - 0.5f, addSz, addSz), addTxt,
                 Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
    PushHit(MakeRect(addX, addY, addSz, addSz), HitKind::BtnAddSend);

    y += hdrH + static_cast<float>(4.0 * dpi);
    if (!track) return;

    const auto sends = track == ProjectContext::Snapshot().activeTrack
                           ? ProjectContext::ActiveTrackSends()
                           : ProjectContext::QueryTrackSends(track);
    const float slotH = static_cast<float>(21.0 * dpi);
    const float slotGap = static_cast<float>(3.0 * dpi);
    const float availH = (std::max)(slotH, rc.Y + rc.Height - y - pad);
    const int visibleRows = (std::max)(5, static_cast<int>(std::floor((availH + slotGap) / (slotH + slotGap))));
    const int totalRows = (std::max)(visibleRows, static_cast<int>(sends.size()));
    const int maxScroll = (std::max)(0, totalRows - visibleRows);
    g_st.sendScrollOffset = std::clamp(g_st.sendScrollOffset, 0, maxScroll);

    const float slotW = rc.Width - pad * 2;
    const bool isDraggingSend = g_st.dragging && g_st.dragHit.kind == HitKind::SendSlot;
    Gdiplus::RectF activeDragRc{};
    bool hasActiveDragRc = false;

    for (int row = 0; row < visibleRows; ++row) {
        const float sy = y + row * (slotH + slotGap);
        if (sy + slotH > rc.Y + rc.Height - pad + 1.0f) break;
        const int idx = g_st.sendScrollOffset + row;

        if (idx < static_cast<int>(sends.size())) {
            const TrackSendInfo& s = sends[static_cast<size_t>(idx)];
            const bool draggingThis = isDraggingSend && g_st.dragHit.a == s.sendIndex;
            const double norm = VolToFaderNorm(s.volume);
            const double db = VolLinearToDb(s.volume);
            const rmf::theme::ColorRgb destCol = rmf::theme::FromNativeReaperColor(s.destTrackColorNative, pal.accent);

            Gdiplus::SolidBrush sBg(PalCol(draggingThis ? pal.btnActiveBg : (s.muted ? pal.panelBg : pal.wellBg)));
            g.FillRectangle(&sBg, rc.X + pad, sy, slotW, slotH);
            Gdiplus::Pen sEdge(PalCol(draggingThis ? pal.borderFocus : pal.borderSubtle), 1.0f);
            g.DrawRectangle(&sEdge, rc.X + pad, sy, slotW, slotH);

            // 左侧状态指示竖条
            Gdiplus::SolidBrush ledBr(PalCol(s.muted ? pal.textMuted : destCol));
            g.FillRectangle(&ledBr, rc.X + pad + 1.0f, sy + 2.0f, static_cast<float>(2.5 * dpi), slotH - 4.0f);

            // 底部电平比例细条
            if (!s.muted && norm > 0.005) {
                Gdiplus::SolidBrush barBr(PalCol(draggingThis ? pal.accent : destCol, draggingThis ? 230 : 170));
                g.FillRectangle(&barBr, rc.X + pad + static_cast<float>(4.5 * dpi),
                                sy + slotH - static_cast<float>(2.5 * dpi),
                                (slotW - static_cast<float>(5.5 * dpi)) * static_cast<float>(norm),
                                static_cast<float>(2.0 * dpi));
            }

            // 文本与 dB 读数
            const float dbW = static_cast<float>(34.0 * dpi);
            const float nameX = rc.X + pad + static_cast<float>(6.0 * dpi);
            const float nameW = (std::max)(16.0f, slotW - static_cast<float>(8.0 * dpi) - dbW);
            const std::string label = "> " + s.destTrackName;
            Gdiplus::SolidBrush nameBr(PalCol(s.muted ? pal.textMuted : pal.textPrimary));
            DrawTextUtf8(g, label, tinyFont, Gdiplus::RectF(nameX, sy, nameW, slotH - 2.0f), nameBr,
                         Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);

            char dbBuf[24]{};
            if (s.muted) std::snprintf(dbBuf, sizeof(dbBuf), "M");
            else if (db <= -59.5) std::snprintf(dbBuf, sizeof(dbBuf), "-inf");
            else std::snprintf(dbBuf, sizeof(dbBuf), "%.1f", db);
            Gdiplus::SolidBrush dbBr(PalCol(draggingThis ? pal.textPrimary : (s.muted ? pal.muteRed : pal.textSecondary)));
            DrawTextUtf8(g, dbBuf, tinyFont, Gdiplus::RectF(rc.X + pad + slotW - dbW - 2.0f, sy, dbW, slotH - 2.0f),
                         dbBr, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

            PushHit(MakeRect(rc.X + pad, sy, slotW, slotH), HitKind::SendSlot, s.sendIndex, 0, 0, norm);
            if (draggingThis) {
                activeDragRc = Gdiplus::RectF(rc.X + pad, sy, slotW, slotH);
                hasActiveDragRc = true;
            }
        } else {
            // Pro Tools 风格空发送槽占位（点击直接新建 Aux 发送）
            Gdiplus::SolidBrush eBg(PalCol(pal.wellBg, 150));
            g.FillRectangle(&eBg, rc.X + pad, sy, slotW, slotH);
            Gdiplus::Pen eEdge(PalCol(pal.borderSubtle, 160), 1.0f);
            g.DrawRectangle(&eEdge, rc.X + pad, sy, slotW, slotH);
            Gdiplus::SolidBrush dotBr(PalCol(pal.textMuted, 130));
            g.FillEllipse(&dotBr, rc.X + pad + static_cast<float>(5.0 * dpi),
                          sy + (slotH - static_cast<float>(3.0 * dpi)) * 0.5f,
                          static_cast<float>(3.0 * dpi), static_cast<float>(3.0 * dpi));
            PushHit(MakeRect(rc.X + pad, sy, slotW, slotH), HitKind::BtnAddSend);
        }
    }

    // 竖向拖拽发送槽时在槽上方绘制紧凑原生 dB 读数徽章（对齐 Pro Tools 交互反馈）
    if (hasActiveDragRc) {
        char badgeTxt[32]{};
        if (g_st.activeSendDragDb <= -59.5) std::snprintf(badgeTxt, sizeof(badgeTxt), "-inf dB");
        else std::snprintf(badgeTxt, sizeof(badgeTxt), "%+.1f dB", g_st.activeSendDragDb);
        const float bw = static_cast<float>(62.0 * dpi);
        const float bh = static_cast<float>(18.0 * dpi);
        const float bx = activeDragRc.X + (activeDragRc.Width - bw) * 0.5f;
        const float by = (activeDragRc.Y - bh - 3.0f >= rc.Y + 2.0f)
                             ? (activeDragRc.Y - bh - 3.0f)
                             : (activeDragRc.Y + activeDragRc.Height + 3.0f);
        Gdiplus::SolidBrush bBg(PalCol(pal.toolbarBg));
        FillRoundRect(g, bx, by, bw, bh, static_cast<float>(2.0 * dpi), bBg);
        Gdiplus::Pen bEd(PalCol(pal.accent), 1.0f);
        DrawRoundRect(g, bx, by, bw, bh, static_cast<float>(2.0 * dpi), bEd);
        Gdiplus::SolidBrush bTxt(PalCol(pal.textPrimary));
        DrawTextUtf8(g, badgeTxt, titleFont, Gdiplus::RectF(bx, by, bw, bh), bTxt,
                     Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
    }
}

void DrawMiniFxChainView(Gdiplus::Graphics& g,
                         const Gdiplus::RectF& area,
                         MediaTrack* track,
                         const Gdiplus::Font& titleFont,
                         const Gdiplus::Font& smallFont,
                         const Gdiplus::Font& tinyFont,
                         double dpi) {
    if (!track || !TrackFX_GetCount) return;

    const auto& pal = rmf::theme::CurrentPalette();
    // 机架底托微沉，令硬件效果器卡片自然浮起并保留 REAPER 原生灰调
    Gdiplus::SolidBrush trayBg(PalCol(rmf::theme::AdjustLuma(pal.panelBg, pal.isDark ? -4 : -3)));
    g.FillRectangle(&trayBg, area);

    const int fxCount = TrackFX_GetCount(track);
    g_st.cardXOffsets.assign(static_cast<size_t>(fxCount), 0.0f);

    const float pad = static_cast<float>(8.0 * dpi);
    const float cardGap = static_cast<float>(7.0 * dpi);
    const float sbBarH = static_cast<float>(10.0 * dpi);
    const float cardH = (std::max)(118.0f, area.Height - pad * 2.0f - sbBarH);
    const float headerH = static_cast<float>(27.0 * dpi);

    // 设置剪裁区，仅绘制可见范围内的卡片
    g.SetClip(area);

    // 空效果链时展示紧凑自解释硬件空槽（零说明文案，拒绝大片死灰空白）
    if (fxCount == 0) {
        const float slotW = (std::min)(static_cast<float>(168.0 * dpi), (area.Width - pad * 2.0f - cardGap) * 0.5f);
        const float slotH = (std::min)(cardH, static_cast<float>(240.0 * dpi));
        const float slotY = area.Y + pad;
        auto drawEmptySlot = [&](float sx, const char* label, bool isSplitter, HitKind hk) {
            if (slotW < static_cast<float>(80 * dpi)) return;
            const bool hov = (g_st.hoverKind == hk);
            Gdiplus::SolidBrush sBg(PalCol(hov ? pal.btnBg : pal.wellBg, hov ? 245 : 165));
            FillRoundRect(g, sx, slotY, slotW, slotH, static_cast<float>(4.5 * dpi), sBg);
            Gdiplus::Pen dashPen(PalCol(hov ? pal.borderFocus : pal.border), 1.0f);
            dashPen.SetDashStyle(Gdiplus::DashStyleDash);
            DrawRoundRect(g, sx, slotY, slotW, slotH, static_cast<float>(4.5 * dpi), dashPen);

            const float cx = sx + slotW * 0.5f;
            const float cy = slotY + slotH * 0.44f;
            const float medR = static_cast<float>(22.0 * dpi);
            Gdiplus::SolidBrush medBg(PalCol(rmf::theme::AdjustLuma(pal.surfaceBg, pal.isDark ? -4 : -4)));
            g.FillEllipse(&medBg, cx - medR, cy - medR, medR * 2.0f, medR * 2.0f);
            Gdiplus::Pen medEd(PalCol(hov ? pal.accent : pal.borderSubtle), 1.0f);
            g.DrawEllipse(&medEd, cx - medR, cy - medR, medR * 2.0f, medR * 2.0f);

            const Gdiplus::Color iconCol = PalCol(hov ? pal.textPrimary : pal.textSecondary);
            if (isSplitter) {
                DrawSplitterIcon(g, cx, cy, static_cast<float>(12.0 * dpi), iconCol, static_cast<float>(1.6 * dpi));
            } else {
                Gdiplus::Pen plusPen(iconCol, static_cast<float>(1.8 * dpi));
                plusPen.SetStartCap(Gdiplus::LineCapRound);
                plusPen.SetEndCap(Gdiplus::LineCapRound);
                const float pr = static_cast<float>(8.0 * dpi);
                g.DrawLine(&plusPen, cx - pr, cy, cx + pr, cy);
                g.DrawLine(&plusPen, cx, cy - pr, cx, cy + pr);
            }

            Gdiplus::SolidBrush lblBr(PalCol(hov ? pal.textPrimary : pal.textSecondary));
            DrawTextUtf8(g, label, smallFont,
                         Gdiplus::RectF(sx + 6, cy + medR + static_cast<float>(10 * dpi), slotW - 12, static_cast<float>(20 * dpi)),
                         lblBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRect(sx, slotY, slotW, slotH), hk);
        };
        drawEmptySlot(area.X + pad, "插入效果器", false, HitKind::BtnAddFx);
        drawEmptySlot(area.X + pad + slotW + cardGap, "插入拆分器", true, HitKind::BtnAddSplitter);
        g_st.maxScrollX = 0;
        g_st.scrollX = 0;
        g.ResetClip();
        return;
    }

    float contentX = pad;
    float curX = area.X + pad - static_cast<float>(g_st.scrollX);
    float totalWidth = pad * 2.0f;

    for (int fx = 0; fx < fxCount; ++fx) {
        const FxSemanticProfile& prof = AnalyzeTrackFxCached(track, fx);
        const bool enabled = TrackFX_GetEnabled ? TrackFX_GetEnabled(track, fx) : true;

        float cardW = static_cast<float>(244.0 * dpi);
        if (prof.category == FxCategory::Eq) cardW = static_cast<float>(342.0 * dpi);
        else if (prof.category == FxCategory::Compressor || prof.category == FxCategory::ExpanderGate || prof.category == FxCategory::Limiter)
            cardW = static_cast<float>(346.0 * dpi);
        else if (prof.category == FxCategory::Reverb || prof.category == FxCategory::Delay)
            cardW = static_cast<float>(272.0 * dpi);
        else if (prof.category == FxCategory::SplitterContainer)
            cardW = static_cast<float>(138.0 * dpi); // Studio One 同款紧凑竖卡
        else if (prof.knobs.empty())
            cardW = static_cast<float>(152.0 * dpi);

        g_st.cardXOffsets[static_cast<size_t>(fx)] = contentX;
        contentX += cardW + cardGap;
        totalWidth += cardW + cardGap;

        const float cardY = area.Y + pad;
        if (curX + cardW >= area.X && curX <= area.X + area.Width) {
            const float rad = static_cast<float>(4.5 * dpi);
            const bool isFocused = (g_st.focusedFxIdx == fx);

            // 分层硬件机架卡片壳体（主题原生灰底微渐变 + 顶边 1px 金属高光 + 清晰外框）
            const auto baseTop = rmf::theme::AdjustLuma(enabled ? pal.surfaceBg : pal.panelBg, pal.isDark ? 4 : 2);
            const auto baseBot = rmf::theme::AdjustLuma(enabled ? pal.surfaceBg : pal.panelBg, pal.isDark ? -4 : -3);
            Gdiplus::LinearGradientBrush cardBg(
                Gdiplus::PointF(curX, cardY),
                Gdiplus::PointF(curX, cardY + cardH),
                PalCol(baseTop),
                PalCol(baseBot));
            FillRoundRect(g, curX, cardY, cardW, cardH, rad, cardBg);

            // 顶栏微暗分色区
            Gdiplus::SolidBrush hdrBg(PalCol(rmf::theme::AdjustLuma(pal.toolbarBg, pal.isDark ? 1 : -1)));
            FillRoundRect(g, curX + 1.0f, cardY + 1.0f, cardW - 2.0f, headerH, rad - 0.5f, hdrBg);
            g.FillRectangle(&hdrBg, curX + 1.0f, cardY + headerH * 0.55f, cardW - 2.0f, headerH * 0.45f + 1.0f);
            Gdiplus::Pen hdrDiv(PalCol(pal.borderSubtle), 1.0f);
            g.DrawLine(&hdrDiv, curX + 1.0f, cardY + headerH, curX + cardW - 1.0f, cardY + headerH);

            if (pal.isDark) {
                Gdiplus::Pen hiPen(Gdiplus::Color(22, 255, 255, 255), 1.0f);
                g.DrawLine(&hiPen, curX + rad, cardY + 1.0f, curX + cardW - rad, cardY + 1.0f);
            }

            Gdiplus::Pen cardEdge(PalCol(isFocused ? pal.borderFocus : (enabled ? pal.border : pal.borderSubtle)),
                                  isFocused ? static_cast<float>(1.4 * dpi) : 1.0f);
            DrawRoundRect(g, curX, cardY, cardW, cardH, rad, cardEdge);

            // 卡片顶栏左侧：矢量 ⏻ 电源启停图标
            const float pwrCx = curX + static_cast<float>(13.5 * dpi);
            const float pwrCy = cardY + headerH * 0.5f;
            const auto pwrCol = enabled ? rmf::theme::MixRgb(rmf::theme::FromRgb24(CategoryAccentRgb(prof.category)), pal.accent, 0.55f)
                                        : pal.textMuted;
            DrawPowerIcon(g, pwrCx, pwrCy, static_cast<float>(5.2 * dpi), PalCol(pwrCol), static_cast<float>(1.45 * dpi));
            PushHit(MakeRect(curX + 2.0f, cardY + 1.0f, static_cast<float>(22.0 * dpi), headerH - 2.0f),
                    HitKind::CardBypass, fx);

            // 卡片顶栏最右侧：◫ 打开原插件浮窗按钮
            const float popSz = static_cast<float>(12.0 * dpi);
            const float popX = curX + cardW - popSz - static_cast<float>(8.0 * dpi);
            const float popY = cardY + (headerH - popSz) * 0.5f;
            DrawPopoutIcon(g, popX, popY, popSz, PalCol(enabled ? pal.textSecondary : pal.textMuted), static_cast<float>(1.15 * dpi));
            PushHit(MakeRect(popX - 4.0f, cardY + 1.0f, popSz + 8.0f, headerH - 2.0f), HitKind::CardTitle, fx);

            // 中间凹陷预设切换胶囊（宽卡启用，对齐 Studio One 卡片顶栏预设框质感）
            float titleMaxX = popX - static_cast<float>(6.0 * dpi);
            if (cardW >= static_cast<float>(220.0 * dpi)) {
                const float presetW = (std::min)(static_cast<float>(128.0 * dpi), cardW * 0.42f);
                const float presetH = headerH - static_cast<float>(8.0 * dpi);
                const float presetX = popX - presetW - static_cast<float>(8.0 * dpi);
                const float presetY = cardY + (headerH - presetH) * 0.5f;

                Gdiplus::SolidBrush preBg(PalCol(rmf::theme::AdjustLuma(pal.wellBg, pal.isDark ? -3 : -2)));
                FillRoundRect(g, presetX, presetY, presetW, presetH, static_cast<float>(2.5 * dpi), preBg);
                Gdiplus::Pen preEd(PalCol(pal.borderSubtle), 1.0f);
                DrawRoundRect(g, presetX, presetY, presetW, presetH, static_cast<float>(2.5 * dpi), preEd);

                const float navW = static_cast<float>(14.0 * dpi);
                Gdiplus::SolidBrush navTxt(PalCol(pal.textSecondary));
                DrawTextUtf8(g, "<", tinyFont, Gdiplus::RectF(presetX + 1.0f, presetY, navW, presetH), navTxt,
                             Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                DrawTextUtf8(g, ">", tinyFont, Gdiplus::RectF(presetX + presetW - navW - 1.0f, presetY, navW, presetH), navTxt,
                             Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(presetX, presetY - 1.0f, navW + 2.0f, presetH + 2.0f), HitKind::CardPrevPreset, fx);
                PushHit(MakeRect(presetX + presetW - navW - 2.0f, presetY - 1.0f, navW + 2.0f, presetH + 2.0f), HitKind::CardNextPreset, fx);

                char preBuf[128]{};
                if (TrackFX_GetPreset) TrackFX_GetPreset(track, fx, preBuf, sizeof(preBuf));
                const std::string preLbl = preBuf[0] ? std::string(preBuf) : prof.shortTitle;
                Gdiplus::SolidBrush preTxt(PalCol(enabled ? pal.textSecondary : pal.textMuted));
                DrawTextUtf8(g, preLbl, tinyFont,
                             Gdiplus::RectF(presetX + navW, presetY, (std::max)(16.0f, presetW - navW * 2.0f), presetH),
                             preTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                titleMaxX = presetX - static_cast<float>(6.0 * dpi);
            }

            // 插件标题（单击开浮窗）
            Gdiplus::SolidBrush titleBr(PalCol(enabled ? pal.textPrimary : pal.textMuted));
            const float titleX = curX + static_cast<float>(24.0 * dpi);
            const float titleW = (std::max)(20.0f, titleMaxX - titleX);
            DrawTextUtf8(g, prof.shortTitle, titleFont,
                         Gdiplus::RectF(titleX, cardY + 1.0f, titleW, headerH - 2.0f), titleBr);
            PushHit(MakeRect(titleX, cardY + 1.0f, titleW, headerH - 2.0f), HitKind::CardTitle, fx);

            // 卡片主体区域
            const Gdiplus::RectF body(curX + static_cast<float>(9.0 * dpi),
                                      cardY + headerH + static_cast<float>(7.0 * dpi),
                                      cardW - static_cast<float>(18.0 * dpi),
                                      cardH - headerH - static_cast<float>(14.0 * dpi));

            if (prof.category == FxCategory::SplitterContainer) {
                SplitterInfo sp{};
                const bool hasSp = InspectSplitterContainer(track, fx, sp);
                // Studio One 同款紧凑竖卡：居中深凹圆环 + 矢量分支拓扑图标，点击即刻切入拆分路由视图
                const float medCx = body.X + body.Width * 0.5f;
                const float medCy = body.Y + body.Height * 0.45f;
                const float medR = (std::min)(body.Width * 0.38f, (std::min)(body.Height * 0.32f, static_cast<float>(34.0 * dpi)));
                const bool hovSp = (g_st.hoverKind == HitKind::CardOpenSplitter && g_st.hoverA == fx);

                Gdiplus::SolidBrush wellBr(PalCol(InstrumentWellColor(pal)));
                g.FillEllipse(&wellBr, medCx - medR, medCy - medR, medR * 2.0f, medR * 2.0f);
                Gdiplus::Pen ringPen(PalCol(hovSp ? pal.accent : pal.border), static_cast<float>(2.0 * dpi));
                g.DrawEllipse(&ringPen, medCx - medR, medCy - medR, medR * 2.0f, medR * 2.0f);
                DrawSplitterIcon(g, medCx, medCy, medR * 0.54f,
                                 PalCol(hovSp ? pal.accent : (enabled ? pal.textSecondary : pal.textMuted)),
                                 static_cast<float>(2.0 * dpi));

                char summary[48]{};
                if (hasSp) {
                    const char* modeLbl = sp.mode == SplitterMode::NormalParallel ? "并行" :
                                          (sp.mode == SplitterMode::ChannelLR ? "L/R" : "分频");
                    std::snprintf(summary, sizeof(summary), "%s · %d 路", modeLbl, sp.splitCount);
                } else {
                    std::snprintf(summary, sizeof(summary), "路由视图");
                }
                const float chipH = static_cast<float>(22.0 * dpi);
                const float chipY = body.Y + body.Height - chipH - 2.0f;
                Gdiplus::SolidBrush cBg(PalCol(hovSp ? pal.btnActiveBg : pal.btnBg));
                FillRoundRect(g, body.X + 2.0f, chipY, body.Width - 4.0f, chipH, static_cast<float>(3.0 * dpi), cBg);
                Gdiplus::Pen cEd(PalCol(hovSp ? pal.borderFocus : pal.borderSubtle), 1.0f);
                DrawRoundRect(g, body.X + 2.0f, chipY, body.Width - 4.0f, chipH, static_cast<float>(3.0 * dpi), cEd);
                Gdiplus::SolidBrush cTxt(PalCol(enabled ? pal.textPrimary : pal.textMuted));
                DrawTextUtf8(g, summary, tinyFont, Gdiplus::RectF(body.X + 2.0f, chipY, body.Width - 4.0f, chipH),
                             cTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(body.X, body.Y, body.Width, body.Height), HitKind::CardOpenSplitter, fx);
            } else if (prof.category == FxCategory::Eq) {
                const bool hasKnobs = !prof.knobs.empty();
                const float knobRowH = hasKnobs ? static_cast<float>(66.0 * dpi) : 0.0f;
                const Gdiplus::RectF plot(body.X, body.Y, body.Width, (std::max)(66.0f, body.Height - knobRowH - 5.0f));
                DrawEqGraph(g, plot, track, fx, prof, tinyFont, dpi);

                if (hasKnobs) {
                    const size_t n = (std::min)(prof.knobs.size(), static_cast<size_t>(4));
                    const float cellW = body.Width / static_cast<float>(n);
                    const float r = static_cast<float>(14.0 * dpi);
                    const float cy = plot.Y + plot.Height + knobRowH * 0.54f;
                    for (size_t i = 0; i < n; ++i) {
                        const auto& k = prof.knobs[i];
                        const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.5;
                        DrawKnob(g, body.X + cellW * (static_cast<float>(i) + 0.5f), cy, r, nv, k.accentRgb,
                                 k.label, FormatFxParamValue(track, fx, k.paramIdx), tinyFont, tinyFont, dpi, fx, k.paramIdx);
                    }
                }
            } else if (prof.category == FxCategory::Compressor ||
                       prof.category == FxCategory::ExpanderGate ||
                       prof.category == FxCategory::Limiter) {
                // Studio One 经典三段式布局：左 2 旋钮 + 中央深凹转移曲线与分段 GR 表 + 右 2~4 旋钮
                const float sideW = static_cast<float>(72.0 * dpi);
                const float rightW = prof.knobs.size() > 4 ? static_cast<float>(124.0 * dpi) : sideW;
                const float plotW = (std::max)(92.0f, body.Width - sideW - rightW - static_cast<float>(14.0 * dpi));
                const Gdiplus::RectF plot(body.X + sideW + static_cast<float>(7.0 * dpi), body.Y + 2.0f, plotW, body.Height - 4.0f);
                DrawDynamicsGraph(g, plot, track, fx, prof, tinyFont, dpi);

                const float r = static_cast<float>(15.5 * dpi);
                const float row1Y = body.Y + body.Height * 0.28f;
                const float row2Y = body.Y + body.Height * 0.76f;

                auto drawAt = [&](size_t idx, float kx, float ky) {
                    if (idx >= prof.knobs.size()) return;
                    const auto& k = prof.knobs[idx];
                    const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.5;
                    DrawKnob(g, kx, ky, r, nv, k.accentRgb, k.label,
                             FormatFxParamValue(track, fx, k.paramIdx), tinyFont, tinyFont, dpi, fx, k.paramIdx);
                };

                drawAt(0, body.X + sideW * 0.5f, row1Y);
                drawAt(1, body.X + sideW * 0.5f, row2Y);

                const float rx0 = plot.X + plot.Width + static_cast<float>(7.0 * dpi);
                if (prof.knobs.size() <= 4) {
                    drawAt(2, rx0 + rightW * 0.5f, row1Y);
                    drawAt(3, rx0 + rightW * 0.5f, row2Y);
                } else {
                    drawAt(2, rx0 + rightW * 0.26f, row1Y);
                    drawAt(3, rx0 + rightW * 0.74f, row1Y);
                    drawAt(4, rx0 + rightW * 0.26f, row2Y);
                    drawAt(5, rx0 + rightW * 0.74f, row2Y);
                }
            } else if (prof.category == FxCategory::Reverb || prof.category == FxCategory::Delay) {
                const float graphH = static_cast<float>(62.0 * dpi);
                const Gdiplus::RectF plot(body.X, body.Y, body.Width, graphH);
                DrawSpaceEnvelopeGraph(g, plot, track, fx, prof, dpi);

                const size_t n = (std::min)(prof.knobs.size(), static_cast<size_t>(6));
                const int cols = (n <= 4) ? 2 : 3;
                const int rows = (n <= 2) ? 1 : 2;
                const float gridTop = body.Y + graphH + static_cast<float>(7.0 * dpi);
                const float gridH = (std::max)(46.0f, body.Height - graphH - static_cast<float>(7.0 * dpi));
                const float cellW = body.Width / static_cast<float>(cols);
                const float cellH = gridH / static_cast<float>(rows);
                const float r = static_cast<float>(14.0 * dpi);

                for (size_t i = 0; i < n; ++i) {
                    const int col = static_cast<int>(i) % cols;
                    const int row = static_cast<int>(i) / cols;
                    const auto& k = prof.knobs[i];
                    const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.5;
                    DrawKnob(g, body.X + cellW * (col + 0.5f), gridTop + cellH * (row + 0.52f), r, nv,
                             k.accentRgb, k.label, FormatFxParamValue(track, fx, k.paramIdx),
                             tinyFont, tinyFont, dpi, fx, k.paramIdx);
                }
            } else if (prof.knobs.empty()) {
                // ARA / 无暴露参数插件：紧凑直达按钮
                const float btnH = static_cast<float>(26.0 * dpi);
                const float btnY = body.Y + (body.Height - btnH) * 0.5f;
                Gdiplus::SolidBrush bBg(PalCol(pal.btnBg));
                FillRoundRect(g, body.X + 4, btnY, body.Width - 8, btnH, static_cast<float>(3.0 * dpi), bBg);
                Gdiplus::Pen bEd(PalCol(pal.border), 1.0f);
                DrawRoundRect(g, body.X + 4, btnY, body.Width - 8, btnH, static_cast<float>(3.0 * dpi), bEd);
                Gdiplus::SolidBrush bTxt(PalCol(pal.textPrimary));
                DrawTextUtf8(g, "打开界面", smallFont, Gdiplus::RectF(body.X + 4, btnY, body.Width - 8, btnH),
                             bTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(body.X + 4, btnY, body.Width - 8, btnH), HitKind::CardTitle, fx);
            } else {
                // 通用 / 工具卡片（参照 Studio One Mixtool：连续参数绘金属旋钮，开关参数绘扁平状态键）
                std::vector<size_t> contIdx;
                std::vector<size_t> toggleIdx;
                for (size_t i = 0; i < prof.knobs.size() && i < 6; ++i) {
                    const std::string fv = FormatFxParamValue(track, fx, prof.knobs[i].paramIdx);
                    if (IsBinaryParamText(fv)) toggleIdx.push_back(i);
                    else contIdx.push_back(i);
                }

                if (!toggleIdx.empty() && !contIdx.empty()) {
                    const float leftW = body.Width * 0.42f;
                    const float rightX = body.X + leftW + static_cast<float>(8.0 * dpi);
                    const float rightW = (std::max)(60.0f, body.Width - leftW - static_cast<float>(8.0 * dpi));
                    const float cellH = body.Height / static_cast<float>(contIdx.size());
                    const float r = static_cast<float>(15.5 * dpi);
                    for (size_t ci = 0; ci < contIdx.size(); ++ci) {
                        const auto& k = prof.knobs[contIdx[ci]];
                        const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.5;
                        DrawKnob(g, body.X + leftW * 0.5f, body.Y + cellH * (static_cast<float>(ci) + 0.52f), r, nv,
                                 k.accentRgb, k.label, FormatFxParamValue(track, fx, k.paramIdx),
                                 tinyFont, tinyFont, dpi, fx, k.paramIdx);
                    }
                    const float tBtnH = static_cast<float>(24.0 * dpi);
                    const float tGap = static_cast<float>(6.0 * dpi);
                    const float totalTH = static_cast<float>(toggleIdx.size()) * tBtnH + static_cast<float>(toggleIdx.size() - 1) * tGap;
                    float ty = body.Y + (std::max)(4.0f, (body.Height - totalTH) * 0.5f);
                    for (size_t ti : toggleIdx) {
                        const auto& k = prof.knobs[ti];
                        const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.0;
                        const bool isOn = nv >= 0.5;
                        Gdiplus::SolidBrush tbBg(PalCol(isOn ? pal.btnActiveBg : pal.btnBg));
                        FillRoundRect(g, rightX, ty, rightW, tBtnH, static_cast<float>(3.0 * dpi), tbBg);
                        Gdiplus::Pen tbEd(PalCol(isOn ? pal.borderFocus : pal.border), 1.0f);
                        DrawRoundRect(g, rightX, ty, rightW, tBtnH, static_cast<float>(3.0 * dpi), tbEd);
                        Gdiplus::SolidBrush dotBr(PalCol(isOn ? pal.accent : pal.textMuted));
                        g.FillRectangle(&dotBr, rightX + 2.0f, ty + 3.0f, static_cast<float>(2.5 * dpi), tBtnH - 6.0f);
                        Gdiplus::SolidBrush tbTxt(PalCol(isOn ? pal.textPrimary : pal.textSecondary));
                        DrawTextUtf8(g, k.label, tinyFont,
                                     Gdiplus::RectF(rightX + static_cast<float>(8 * dpi), ty, rightW - static_cast<float>(12 * dpi), tBtnH),
                                     tbTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                        PushHit(MakeRect(rightX, ty, rightW, tBtnH), HitKind::CardParamToggle, fx, k.paramIdx, 0, nv);
                        ty += tBtnH + tGap;
                    }
                } else {
                    const size_t n = (std::min)(prof.knobs.size(), static_cast<size_t>(6));
                    const int cols = (n <= 4) ? 2 : 3;
                    const int rows = (n <= 2) ? 1 : 2;
                    const float cellW = body.Width / static_cast<float>(cols);
                    const float cellH = body.Height / static_cast<float>(rows);
                    const float r = static_cast<float>(16.0 * dpi);
                    for (size_t i = 0; i < n; ++i) {
                        const int col = static_cast<int>(i) % cols;
                        const int row = static_cast<int>(i) / cols;
                        const auto& k = prof.knobs[i];
                        const double nv = TrackFX_GetParamNormalized ? TrackFX_GetParamNormalized(track, fx, k.paramIdx) : 0.5;
                        DrawKnob(g, body.X + cellW * (col + 0.5f), body.Y + cellH * (row + 0.52f), r, nv,
                                 k.accentRgb, k.label, FormatFxParamValue(track, fx, k.paramIdx),
                                 tinyFont, tinyFont, dpi, fx, k.paramIdx);
                    }
                }
            }
        }

        curX += cardW + cardGap;
    }

    g_st.maxScrollX = (std::max)(0, static_cast<int>(std::ceil(totalWidth - area.Width)));
    g_st.scrollX = std::clamp(g_st.scrollX, 0, g_st.maxScrollX);

    // 底部原生可拖拽横向滚动条（支持滑块左键拖拽与点击槽位跳转）
    if (g_st.maxScrollX > 0) {
        const float sbY = area.Y + area.Height - sbBarH;
        const float trackX = area.X + 2.0f;
        const float trackW = (std::max)(40.0f, area.Width - 4.0f);

        Gdiplus::SolidBrush trackBr(PalCol(pal.wellBg));
        g.FillRectangle(&trackBr, area.X, sbY, area.Width, sbBarH);
        Gdiplus::Pen topLine(PalCol(pal.borderSubtle), 1.0f);
        g.DrawLine(&topLine, area.X, sbY, area.X + area.Width, sbY);

        const float ratio = area.Width / (std::max)(area.Width + 1.0f, totalWidth);
        const float thumbW = (std::max)(static_cast<float>(36.0 * dpi), trackW * ratio);
        const float usableW = (std::max)(1.0f, trackW - thumbW);
        const float thumbX = trackX + (static_cast<float>(g_st.scrollX) / static_cast<float>(g_st.maxScrollX)) * usableW;
        const bool isDragH = g_st.dragging && (g_st.dragHit.kind == HitKind::ScrollBarHThumb || g_st.dragHit.kind == HitKind::ScrollBarHTrack);

        Gdiplus::SolidBrush thumbBr(PalCol(isDragH ? pal.borderFocus : pal.btnActiveBg));
        FillRoundRect(g, thumbX, sbY + 1.5f, thumbW, sbBarH - 3.0f, static_cast<float>(2.0 * dpi), thumbBr);
        Gdiplus::Pen thumbEd(PalCol(isDragH ? pal.accent : pal.border), 1.0f);
        DrawRoundRect(g, thumbX, sbY + 1.5f, thumbW, sbBarH - 3.0f, static_cast<float>(2.0 * dpi), thumbEd);

        // 先放轨道命中，再放滑块命中（命中检测逆序遍历，滑块优先）
        PushHit(MakeRect(trackX, sbY, trackW, sbBarH),
                HitKind::ScrollBarHTrack, static_cast<int>(std::lround(trackW)), static_cast<int>(std::lround(thumbW)),
                static_cast<int>(std::lround(trackX)), static_cast<double>(g_st.scrollX));
        PushHit(MakeRect(thumbX, sbY, thumbW, sbBarH),
                HitKind::ScrollBarHThumb, static_cast<int>(std::lround(trackW)), static_cast<int>(std::lround(thumbW)),
                static_cast<int>(std::lround(trackX)), static_cast<double>(g_st.scrollX));
    }

    g.ResetClip();
}

void DrawRoutingSplitterView(Gdiplus::Graphics& g,
                             const Gdiplus::RectF& area,
                             MediaTrack* track,
                             const Gdiplus::Font& titleFont,
                             const Gdiplus::Font& smallFont,
                             const Gdiplus::Font& tinyFont,
                             double dpi) {
    if (!track || !TrackFX_GetCount) return;

    const float propW = static_cast<float>(224.0 * dpi);
    const Gdiplus::RectF leftRc(area.X, area.Y, propW, area.Height);
    const Gdiplus::RectF graphRc(area.X + propW, area.Y, (std::max)(120.0f, area.Width - propW), area.Height);

    // 扫描轨道全部顶层 FX 与拆分器
    const int fxCount = TrackFX_GetCount(track);
    std::unordered_map<int, SplitterInfo> splitters;
    int firstSplitter = -1;
    for (int fx = 0; fx < fxCount; ++fx) {
        SplitterInfo sp{};
        if (InspectSplitterContainer(track, fx, sp)) {
            if (firstSplitter < 0) firstSplitter = fx;
            splitters.emplace(fx, std::move(sp));
        }
    }
    if (!splitters.count(g_st.selectedSplitterFx)) {
        g_st.selectedSplitterFx = firstSplitter;
    }

    const auto& pal = rmf::theme::CurrentPalette();
    // 1. 左侧属性面板（REAPER 原生紧凑平直风格）
    Gdiplus::SolidBrush leftBg(PalCol(pal.panelBg));
    g.FillRectangle(&leftBg, leftRc);
    Gdiplus::Pen divPen(PalCol(pal.border), 1.0f);
    g.DrawLine(&divPen, leftRc.X + leftRc.Width - 1, leftRc.Y, leftRc.X + leftRc.Width - 1, leftRc.Y + leftRc.Height);

    const float pad = static_cast<float>(10.0 * dpi);
    float y = leftRc.Y + pad;

    if (splitters.count(g_st.selectedSplitterFx)) {
        const SplitterInfo& sp = splitters[g_st.selectedSplitterFx];

        Gdiplus::SolidBrush hdrTxt(PalCol(pal.textPrimary));
        DrawTextUtf8(g, sp.title, titleFont, Gdiplus::RectF(leftRc.X + pad, y, propW - pad * 2, static_cast<float>(18 * dpi)), hdrTxt);
        y += static_cast<float>(22 * dpi);

        // 拆分数量 2 / 3 / 4（原生扁平 2px 分段条 + 顶部 2px 亮线）
        Gdiplus::SolidBrush subTxt(PalCol(pal.textSecondary));
        DrawTextUtf8(g, "拆分数量", smallFont, Gdiplus::RectF(leftRc.X + pad, y, static_cast<float>(62 * dpi), static_cast<float>(20 * dpi)), subTxt);
        const float segX = leftRc.X + pad + static_cast<float>(66 * dpi);
        const float segW = (propW - pad * 2 - static_cast<float>(66 * dpi)) / 3.0f;
        for (int n = 2; n <= 4; ++n) {
            const float bx = segX + static_cast<float>(n - 2) * segW;
            const bool active = (sp.splitCount == n);
            const bool disabled = (sp.mode == SplitterMode::ChannelLR && n > 2);
            Gdiplus::SolidBrush bBr(PalCol(active ? pal.btnActiveBg : pal.btnBg));
            g.FillRectangle(&bBr, bx + 1, y, segW - 2, static_cast<float>(20 * dpi));
            Gdiplus::Pen bEdge(PalCol(active ? pal.borderFocus : pal.border), 1.0f);
            g.DrawRectangle(&bEdge, bx + 1, y, segW - 2, static_cast<float>(20 * dpi));
            if (active) {
                Gdiplus::SolidBrush topBar(PalCol(pal.accent));
                g.FillRectangle(&topBar, bx + 2, y + 1, segW - 4, static_cast<float>(2 * dpi));
            }
            Gdiplus::SolidBrush tBr(PalCol(disabled ? pal.textMuted : pal.textPrimary));
            DrawTextUtf8(g, std::to_string(n), smallFont, Gdiplus::RectF(bx, y, segW, static_cast<float>(20 * dpi)),
                         tBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            if (!disabled) {
                PushHit(MakeRect(bx + 1, y, segW - 2, static_cast<float>(20 * dpi)),
                        HitKind::SplitCountBtn, sp.containerFxIdx, n);
            }
        }
        y += static_cast<float>(26 * dpi);

        // 电平 + 静音表头
        DrawTextUtf8(g, "电平", smallFont, Gdiplus::RectF(leftRc.X + pad, y, static_cast<float>(80 * dpi), static_cast<float>(15 * dpi)), subTxt);
        DrawTextUtf8(g, "M", smallFont, Gdiplus::RectF(leftRc.X + propW - pad - static_cast<float>(18 * dpi), y, static_cast<float>(18 * dpi), static_cast<float>(15 * dpi)),
                     subTxt, Gdiplus::StringAlignmentCenter);
        y += static_cast<float>(18 * dpi);

        // 各分支电平条 + dB + 原生方形静音小格
        const float muteBox = static_cast<float>(16 * dpi);
        const float dbColW = static_cast<float>(46 * dpi);
        const float barW = propW - pad * 2 - muteBox - dbColW - static_cast<float>(8 * dpi);
        for (int b = 0; b < sp.splitCount; ++b) {
            const float rowH = static_cast<float>(19 * dpi);
            Gdiplus::SolidBrush bg(PalCol(pal.wellBg));
            g.FillRectangle(&bg, leftRc.X + pad, y, barW, rowH);
            Gdiplus::Pen rowEdge(PalCol(pal.borderSubtle), 1.0f);
            g.DrawRectangle(&rowEdge, leftRc.X + pad, y, barW, rowH);

            const double norm = std::clamp((sp.branchGainDb[b] + 60.0) / 72.0, 0.0, 1.0);
            Gdiplus::SolidBrush fg(PalCol(sp.branchMute[b] ? pal.textMuted : pal.accent));
            g.FillRectangle(&fg, leftRc.X + pad + 1, y + rowH - static_cast<float>(3 * dpi), (barW - 2) * static_cast<float>(norm), static_cast<float>(2.5 * dpi));

            Gdiplus::SolidBrush nBr(PalCol(pal.textPrimary));
            DrawTextUtf8(g, std::to_string(b + 1), smallFont, Gdiplus::RectF(leftRc.X + pad + 5, y, barW - 8, rowH - 2), nBr);
            PushHit(MakeRect(leftRc.X + pad, y, barW, rowH), HitKind::SplitBranchGain, sp.containerFxIdx, b, 0, norm);

            char dbBuf[24]{};
            std::snprintf(dbBuf, sizeof(dbBuf), "%.1f dB", sp.branchGainDb[b]);
            DrawTextUtf8(g, dbBuf, tinyFont, Gdiplus::RectF(leftRc.X + pad + barW + 3, y, dbColW, rowH), nBr, Gdiplus::StringAlignmentFar);

            const float mx = leftRc.X + propW - pad - muteBox;
            const float my = y + (rowH - muteBox) * 0.5f;
            Gdiplus::SolidBrush mBg(PalCol(sp.branchMute[b] ? pal.muteRed : pal.btnBg));
            g.FillRectangle(&mBg, mx, my, muteBox, muteBox);
            Gdiplus::Pen mEdge(PalCol(pal.border), 1.0f);
            g.DrawRectangle(&mEdge, mx, my, muteBox, muteBox);
            Gdiplus::SolidBrush mTxt(sp.branchMute[b] ? Gdiplus::Color(255, 245, 245, 245) : PalCol(pal.textMuted));
            DrawTextUtf8(g, "M", tinyFont, Gdiplus::RectF(mx, my, muteBox, muteBox), mTxt,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRect(mx - 2, my - 2, muteBox + 4, muteBox + 4), HitKind::SplitBranchMute, sp.containerFxIdx, b);

            y += rowH + static_cast<float>(5 * dpi);
        }

        y += static_cast<float>(6 * dpi);
        DrawTextUtf8(g, "拆分模式", smallFont, Gdiplus::RectF(leftRc.X + pad, y, propW - pad * 2, static_cast<float>(16 * dpi)), subTxt);
        y += static_cast<float>(20 * dpi);

        static constexpr const char* kModeLabels[3] = {"正常（平均拆分）", "通道拆分", "按频率拆分"};
        for (int m = 0; m < 3; ++m) {
            const float rowH = static_cast<float>(20 * dpi);
            const bool checked = (static_cast<int>(sp.mode) == m);
            const float r = static_cast<float>(5.0 * dpi);
            const float cx = leftRc.X + pad + r + 1;
            const float cy = y + rowH * 0.5f;
            Gdiplus::Pen radPen(PalCol(checked ? pal.accent : pal.border), static_cast<float>(1.2 * dpi));
            g.DrawEllipse(&radPen, cx - r, cy - r, r * 2, r * 2);
            if (checked) {
                Gdiplus::SolidBrush dot(PalCol(pal.accent));
                g.FillEllipse(&dot, cx - r * 0.5f, cy - r * 0.5f, r, r);
            }
            Gdiplus::SolidBrush tBr(PalCol(checked ? pal.textPrimary : pal.textSecondary));
            DrawTextUtf8(g, kModeLabels[m], smallFont,
                         Gdiplus::RectF(leftRc.X + pad + r * 2 + 8, y, propW - pad * 2 - 20, rowH), tBr);
            PushHit(MakeRect(leftRc.X + pad, y, propW - pad * 2, rowH),
                    HitKind::SplitModeRadio, sp.containerFxIdx, m);
            y += rowH + static_cast<float>(2 * dpi);
        }

        // 分频模式显示分频点滑条
        if (sp.mode == SplitterMode::FrequencyBands) {
            y += static_cast<float>(6 * dpi);
            const int xCount = sp.splitCount - 1;
            static constexpr double kMin[3] = {30.0, 200.0, 1000.0};
            static constexpr double kMax[3] = {2000.0, 8000.0, 16000.0};
            for (int xi = 0; xi < xCount; ++xi) {
                const float rowH = static_cast<float>(18 * dpi);
                const double norm = std::clamp((sp.xoverHz[xi] - kMin[xi]) / (kMax[xi] - kMin[xi]), 0.0, 1.0);
                Gdiplus::SolidBrush bg(PalCol(pal.wellBg));
                g.FillRectangle(&bg, leftRc.X + pad, y, propW - pad * 2, rowH);
                Gdiplus::SolidBrush fg(PalCol(pal.accent, 95));
                g.FillRectangle(&fg, leftRc.X + pad + 1, y + 1, (propW - pad * 2 - 2) * static_cast<float>(norm), rowH - 2);
                Gdiplus::Pen ed(PalCol(pal.borderSubtle), 1.0f);
                g.DrawRectangle(&ed, leftRc.X + pad, y, propW - pad * 2, rowH);

                char hzTxt[32]{};
                if (sp.xoverHz[xi] >= 1000.0) std::snprintf(hzTxt, sizeof(hzTxt), "X%d  %.2f kHz", xi + 1, sp.xoverHz[xi] / 1000.0);
                else std::snprintf(hzTxt, sizeof(hzTxt), "X%d  %.0f Hz", xi + 1, sp.xoverHz[xi]);
                Gdiplus::SolidBrush tBr(PalCol(pal.textPrimary));
                DrawTextUtf8(g, hzTxt, tinyFont, Gdiplus::RectF(leftRc.X + pad + 6, y, propW - pad * 2 - 12, rowH), tBr);
                PushHit(MakeRect(leftRc.X + pad, y, propW - pad * 2, rowH),
                        HitKind::SplitXoverSlider, sp.containerFxIdx, xi, 0, norm);
                y += rowH + static_cast<float>(4 * dpi);
            }
        }
    } else {
        // 无拆分器时采用 REAPER 原生克制扁平按钮（无高饱和蓝块）
        const float btnH = static_cast<float>(24 * dpi);
        Gdiplus::SolidBrush addBr(PalCol(pal.btnBg));
        FillRoundRect(g, leftRc.X + pad, y, propW - pad * 2, btnH, static_cast<float>(2 * dpi), addBr);
        Gdiplus::Pen addEdge(PalCol(pal.border), 1.0f);
        DrawRoundRect(g, leftRc.X + pad, y, propW - pad * 2, btnH, static_cast<float>(2 * dpi), addEdge);
        Gdiplus::SolidBrush txtBr(PalCol(pal.textPrimary));
        DrawTextUtf8(g, "+ 插入拆分器", smallFont, Gdiplus::RectF(leftRc.X + pad, y, propW - pad * 2, btnH),
                     txtBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        PushHit(MakeRect(leftRc.X + pad, y, propW - pad * 2, btnH), HitKind::BtnAddSplitter);
    }

    // 2. 右侧有向信号拓扑画布（REAPER Track Wiring 正交线风格）
    Gdiplus::SolidBrush gBg(PalCol(pal.wellBg));
    g.FillRectangle(&gBg, graphRc);
    g.SetClip(graphRc);

    const float centerX = graphRc.X + graphRc.Width * 0.5f;
    const float nodeW = static_cast<float>(138.0 * dpi);
    const float nodeH = static_cast<float>(28.0 * dpi);
    const float vGap = static_cast<float>(20.0 * dpi);
    Gdiplus::Pen wirePen(PalCol(pal.border), static_cast<float>(1.2 * dpi));

    float curY = graphRc.Y + static_cast<float>(14.0 * dpi) - static_cast<float>(g_st.scrollY);
    float lastOutY = graphRc.Y - static_cast<float>(g_st.scrollY);

    auto drawNodeBox = [&](float nx, float ny, float nw, float nh, const std::string& label,
                           bool enabled, bool selected, int fxIndex, bool isSplitter) {
        Gdiplus::SolidBrush bg(PalCol(selected ? pal.btnActiveBg : (isSplitter ? pal.btnBg : pal.surfaceBg)));
        FillRoundRect(g, nx, ny, nw, nh, static_cast<float>(2.0 * dpi), bg);
        Gdiplus::Pen edge(PalCol(selected ? pal.borderFocus : pal.border), 1.0f);
        DrawRoundRect(g, nx, ny, nw, nh, static_cast<float>(2.0 * dpi), edge);

        // 左侧 3px REAPER 原生启停竖条
        const float stripW = static_cast<float>(3.5 * dpi);
        Gdiplus::SolidBrush pBr(PalCol(enabled ? pal.accent : pal.textMuted));
        g.FillRectangle(&pBr, nx + 2, ny + 3, stripW, nh - 6);
        PushHit(MakeRect(nx, ny, static_cast<float>(16 * dpi), nh), HitKind::GraphNodeBypass, fxIndex);

        Gdiplus::SolidBrush tBr(PalCol(enabled ? pal.textPrimary : pal.textMuted));
        DrawTextUtf8(g, label, smallFont,
                     Gdiplus::RectF(nx + static_cast<float>(12 * dpi), ny, nw - static_cast<float>(16 * dpi), nh),
                     tBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);

        PushHit(MakeRect(nx, ny, nw, nh), HitKind::GraphNode, fxIndex, isSplitter ? 1 : 0);
    };

    for (int fx = 0; fx < fxCount; ++fx) {
        g.DrawLine(&wirePen, centerX, lastOutY, centerX, curY);

        if (splitters.count(fx)) {
            const SplitterInfo& sp = splitters[fx];
            const bool isSel = (g_st.selectedSplitterFx == fx);
            drawNodeBox(centerX - nodeW * 0.5f, curY, nodeW, nodeH, sp.title,
                        TrackFX_GetEnabled ? TrackFX_GetEnabled(track, fx) : true, isSel, fx, true);

            const float branchTopY = curY + nodeH;
            const int nB = sp.splitCount;
            const float branchSpacing = (std::min)(static_cast<float>(156.0 * dpi),
                                                   (graphRc.Width - static_cast<float>(40.0 * dpi)) / static_cast<float>(nB));
            const float totalSpan = branchSpacing * static_cast<float>(nB - 1);
            const float firstBx = centerX - totalSpan * 0.5f;

            // 计算最高支路深度
            int maxChildren = 0;
            std::vector<std::vector<SplitterChildFx>> perBranch(static_cast<size_t>(nB));
            for (const auto& c : sp.children) {
                const int bi = std::clamp(c.branchIdx, 0, nB - 1);
                perBranch[bi].push_back(c);
                maxChildren = (std::max)(maxChildren, static_cast<int>(perBranch[bi].size()));
            }

            const float childH = static_cast<float>(28.0 * dpi);
            const float childGap = static_cast<float>(10.0 * dpi);
            const float addBtnH = static_cast<float>(20.0 * dpi);
            const float gainRowH = static_cast<float>(22.0 * dpi);
            const float branchContentH =
                static_cast<float>(16.0 * dpi) +
                static_cast<float>(maxChildren) * (childH + childGap) +
                addBtnH + gainRowH + static_cast<float>(18.0 * dpi);
            const float mergeY = branchTopY + branchContentH;

            // 顶部水平分叉线与底部汇合线
            const float splitLineY = branchTopY + static_cast<float>(10.0 * dpi);
            g.DrawLine(&wirePen, centerX, branchTopY, centerX, splitLineY);
            g.DrawLine(&wirePen, firstBx, splitLineY, firstBx + totalSpan, splitLineY);
            g.DrawLine(&wirePen, firstBx, mergeY, firstBx + totalSpan, mergeY);

            const float childW = (std::min)(static_cast<float>(124.0 * dpi), branchSpacing - static_cast<float>(14.0 * dpi));
            for (int b = 0; b < nB; ++b) {
                const float bx = firstBx + static_cast<float>(b) * branchSpacing;
                g.DrawLine(&wirePen, bx, splitLineY, bx, mergeY);

                float cy = splitLineY + static_cast<float>(10.0 * dpi);
                for (const auto& c : perBranch[b]) {
                    std::string shortNm = c.name;
                    if (const size_t pos = shortNm.find(": "); pos != std::string::npos && pos < 10) shortNm = shortNm.substr(pos + 2);
                    drawNodeBox(bx - childW * 0.5f, cy, childW, childH, shortNm, c.enabled, false, c.encodedFxIdx, false);
                    cy += childH + childGap;
                }

                // 支路 `+` 插入效果器按钮
                const float plusW = static_cast<float>(24.0 * dpi);
                Gdiplus::SolidBrush pBg(RgbCol(0x283242));
                FillRoundRect(g, bx - plusW * 0.5f, cy, plusW, addBtnH, static_cast<float>(4.0 * dpi), pBg);
                Gdiplus::SolidBrush pTxt(RgbCol(0x9AC4FF));
                DrawTextUtf8(g, "+", smallFont, Gdiplus::RectF(bx - plusW * 0.5f, cy, plusW, addBtnH),
                             pTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(bx - plusW * 0.5f, cy, plusW, addBtnH),
                        HitKind::GraphBranchAdd, sp.containerFxIdx, b);

                // 支路底端迷你推子与 dB 标签（图 3 分支底部样式）
                const float fy = mergeY - gainRowH - static_cast<float>(4.0 * dpi);
                const float fKnobW = static_cast<float>(10.0 * dpi);
                const float fKnobH = static_cast<float>(14.0 * dpi);
                Gdiplus::SolidBrush fBr(RgbCol(sp.branchMute[b] ? 0x623A3A : 0x566276));
                FillRoundRect(g, bx - fKnobW * 0.5f, fy + 3, fKnobW, fKnobH, 2.0f, fBr);
                char gLbl[20]{};
                std::snprintf(gLbl, sizeof(gLbl), "%.1f dB", sp.branchGainDb[b]);
                Gdiplus::SolidBrush gTxt(RgbCol(sp.branchMute[b] ? 0xD06A6A : 0x9CA6B6));
                DrawTextUtf8(g, gLbl, tinyFont,
                             Gdiplus::RectF(bx + fKnobW * 0.5f + 4, fy + 2, static_cast<float>(48 * dpi), fKnobH + 2), gTxt);
                PushHit(MakeRect(bx - fKnobW, fy, fKnobW * 2 + static_cast<float>(44 * dpi), gainRowH),
                        HitKind::GraphBranchMiniGain, sp.containerFxIdx, b, 0,
                        std::clamp((sp.branchGainDb[b] + 60.0) / 72.0, 0.0, 1.0));
            }

            lastOutY = mergeY;
            curY = mergeY + vGap;
        } else {
            const FxSemanticProfile& prof = AnalyzeTrackFxCached(track, fx);
            const bool en = TrackFX_GetEnabled ? TrackFX_GetEnabled(track, fx) : true;
            drawNodeBox(centerX - nodeW * 0.5f, curY, nodeW, nodeH, prof.shortTitle, en, false, fx, false);
            lastOutY = curY + nodeH;
            curY = lastOutY + vGap;
        }
    }

    // 底部输出线
    g.DrawLine(&wirePen, centerX, lastOutY, centerX, (std::max)(lastOutY + static_cast<float>(30 * dpi), graphRc.Y + graphRc.Height));

    const float totalContentH = (curY + static_cast<float>(g_st.scrollY)) - graphRc.Y + static_cast<float>(32.0 * dpi);
    g_st.maxScrollY = (std::max)(0, static_cast<int>(std::ceil(totalContentH - graphRc.Height)));
    g_st.scrollY = std::clamp(g_st.scrollY, 0, g_st.maxScrollY);

    // 右侧原生可拖拽纵向滚动条
    if (g_st.maxScrollY > 0) {
        const float sbW = static_cast<float>(10.0 * dpi);
        const float sbX = graphRc.X + graphRc.Width - sbW;
        const float trackY = graphRc.Y + 2.0f;
        const float trackH = (std::max)(40.0f, graphRc.Height - 4.0f);
        Gdiplus::SolidBrush trBr(PalCol(pal.wellBg));
        g.FillRectangle(&trBr, sbX, graphRc.Y, sbW, graphRc.Height);
        Gdiplus::Pen sep(PalCol(pal.borderSubtle), 1.0f);
        g.DrawLine(&sep, sbX, graphRc.Y, sbX, graphRc.Y + graphRc.Height);

        const float ratio = graphRc.Height / (std::max)(graphRc.Height + 1.0f, totalContentH);
        const float thumbH = (std::max)(static_cast<float>(28.0 * dpi), trackH * ratio);
        const float usableH = (std::max)(1.0f, trackH - thumbH);
        const float thumbY = trackY + (static_cast<float>(g_st.scrollY) / static_cast<float>(g_st.maxScrollY)) * usableH;
        const bool isDragV = g_st.dragging && (g_st.dragHit.kind == HitKind::ScrollBarVThumb || g_st.dragHit.kind == HitKind::ScrollBarVTrack);

        Gdiplus::SolidBrush thBr(PalCol(isDragV ? pal.borderFocus : pal.btnActiveBg));
        FillRoundRect(g, sbX + 1.5f, thumbY, sbW - 3.0f, thumbH, static_cast<float>(2.0 * dpi), thBr);
        Gdiplus::Pen thEd(PalCol(isDragV ? pal.accent : pal.border), 1.0f);
        DrawRoundRect(g, sbX + 1.5f, thumbY, sbW - 3.0f, thumbH, static_cast<float>(2.0 * dpi), thEd);

        PushHit(MakeRect(sbX, trackY, sbW, trackH),
                HitKind::ScrollBarVTrack, static_cast<int>(std::lround(trackH)), static_cast<int>(std::lround(thumbH)),
                static_cast<int>(std::lround(trackY)), static_cast<double>(g_st.scrollY));
        PushHit(MakeRect(sbX, thumbY, sbW, thumbH),
                HitKind::ScrollBarVThumb, static_cast<int>(std::lround(trackH)), static_cast<int>(std::lround(thumbH)),
                static_cast<int>(std::lround(trackY)), static_cast<double>(g_st.scrollY));
    }

    g.ResetClip();
}

void PaintStripWindow(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    // 只有一个表头失效时保留卡片和命中区域。滚动、布局或多个更新合并时仍走完整绘制。
    if (!g_st.animating && !g_st.resizingSplitter && g_st.tab == ViewTab::MiniChain) {
        for (const auto& meter : g_st.visibleMeters) {
            if (!EqualRect(&ps.rcPaint, &meter.interior)) continue;
            {
                Gdiplus::Graphics g(hdc);
                g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
                const auto& r = meter.interior;
                g.SetClip(Gdiplus::Rect(r.left, r.top, r.right - r.left, r.bottom - r.top));
                DrawGainMeter(g, meter);
            }
            EndPaint(hwnd, &ps);
            return;
        }
    }

    g_gdip.Ensure();
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, memBmp));

    g_st.hits.clear();
    g_st.visibleMeters.clear();
    const double dpi = GetDpiScale(hwnd);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        const auto& pal = rmf::theme::CurrentPalette();
        const auto frameCol = DrawerFrameColor(pal);
        Gdiplus::SolidBrush rootBg(PalCol(pal.panelBg));
        g.FillRectangle(&rootBg, 0, 0, w, h);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font titleFont(&fam, static_cast<Gdiplus::REAL>(12.2 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font smallFont(&fam, static_cast<Gdiplus::REAL>(12.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font tinyFont(&fam, static_cast<Gdiplus::REAL>(11.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        const float borderW = static_cast<float>(2.0 * dpi);
        const float gripW = static_cast<float>(6.0 * dpi);
        const float innerLeft = g_st.expandRight ? (borderW + 1.0f) : (gripW + 1.0f);
        const float innerRight = g_st.expandRight ? (static_cast<float>(w) - gripW - 1.0f) : (static_cast<float>(w) - borderW - 1.0f);
        const float innerW = (std::max)(20.0f, innerRight - innerLeft);

        // 紧凑顶栏（高 32px * dpi）：REAPER 原生工具栏底 + Studio One 同款插入链胶囊导航条
        const float topY = borderW;
        const float topH = static_cast<float>(32.0 * dpi);
        Gdiplus::SolidBrush topBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&topBg, innerLeft, topY, innerW, topH);
        Gdiplus::Pen topDiv(PalCol(pal.border), 1.0f);
        g.DrawLine(&topDiv, innerLeft, topY + topH - 1.0f, innerRight, topY + topH - 1.0f);

        float tx = innerLeft + static_cast<float>(6.0 * dpi);
        const float btnY = topY + static_cast<float>(5.0 * dpi);
        const float btnH = topH - static_cast<float>(10.0 * dpi);

        // 顶栏右侧：× 收起按钮 + 紧凑轨道标识芯片
        const float closeW = static_cast<float>(24.0 * dpi);
        const float closeX = innerRight - static_cast<float>(6.0 * dpi) - closeW;
        const bool hovClose = (g_st.hoverKind == HitKind::BtnClose);
        if (hovClose) {
            Gdiplus::SolidBrush hBg(PalCol(rmf::theme::AdjustLuma(pal.btnBg, pal.isDark ? 12 : -10)));
            FillRoundRect(g, closeX, btnY, closeW, btnH, static_cast<float>(2.5 * dpi), hBg);
        }
        Gdiplus::Pen closePen(PalCol(hovClose ? pal.textPrimary : pal.textSecondary), static_cast<float>(1.45 * dpi));
        const float ccx = closeX + closeW * 0.5f;
        const float ccy = btnY + btnH * 0.5f;
        const float ccr = static_cast<float>(4.2 * dpi);
        g.DrawLine(&closePen, ccx - ccr, ccy - ccr, ccx + ccr, ccy + ccr);
        g.DrawLine(&closePen, ccx + ccr, ccy - ccr, ccx - ccr, ccy + ccr);
        PushHit(MakeRect(closeX, btnY, closeW, btnH), HitKind::BtnClose);

        // 紧凑轨道徽标（右侧紧邻 ×，不抢左端 FX 操作区焦点）
        std::string trBadge = g_st.trackName.empty() ? "Track" : g_st.trackName;
        if (g_st.trackNumber > 0) {
            trBadge = std::to_string(g_st.trackNumber) + " · " + trBadge;
        }
        const float trW = (std::min)(static_cast<float>(116.0 * dpi), innerW * 0.24f);
        const float trX = closeX - static_cast<float>(6.0 * dpi) - trW;
        if (trX > innerLeft + static_cast<float>(180.0 * dpi)) {
            Gdiplus::SolidBrush trBg(PalCol(pal.wellBg));
            FillRoundRect(g, trX, btnY, trW, btnH, static_cast<float>(2.5 * dpi), trBg);
            Gdiplus::Pen trEdge(PalCol(pal.borderSubtle), 1.0f);
            DrawRoundRect(g, trX, btnY, trW, btnH, static_cast<float>(2.5 * dpi), trEdge);
            Gdiplus::SolidBrush trPip(PalCol(frameCol));
            g.FillRectangle(&trPip, trX + 1.5f, btnY + 2.0f, static_cast<float>(3.0 * dpi), btnH - 4.0f);
            Gdiplus::SolidBrush trTxt(PalCol(pal.textPrimary));
            DrawTextUtf8(g, trBadge, tinyFont,
                         Gdiplus::RectF(trX + static_cast<float>(7.0 * dpi), btnY, trW - static_cast<float>(10.0 * dpi), btnH), trTxt);
        }
        const float rightLimitX = (trX > innerLeft + static_cast<float>(180.0 * dpi))
                                      ? (trX - static_cast<float>(8.0 * dpi))
                                      : (closeX - static_cast<float>(8.0 * dpi));

        // 左端：⏻ 整轨 FX 总开关按钮
        const bool trackFxOn = (!g_st.track || !GetMediaTrackInfo_Value) ? true : (GetMediaTrackInfo_Value(g_st.track, "I_FXEN") != 0.0);
        const float pwrBtnW = static_cast<float>(24.0 * dpi);
        {
            Gdiplus::SolidBrush pBg(PalCol(trackFxOn ? pal.btnBg : pal.wellBg));
            FillRoundRect(g, tx, btnY, pwrBtnW, btnH, static_cast<float>(2.5 * dpi), pBg);
            Gdiplus::Pen pEd(PalCol(pal.border), 1.0f);
            DrawRoundRect(g, tx, btnY, pwrBtnW, btnH, static_cast<float>(2.5 * dpi), pEd);
            DrawPowerIcon(g, tx + pwrBtnW * 0.5f, btnY + btnH * 0.5f, static_cast<float>(5.0 * dpi),
                          PalCol(trackFxOn ? pal.accent : pal.textMuted), static_cast<float>(1.45 * dpi));
            PushHit(MakeRect(tx, btnY, pwrBtnW, btnH), HitKind::BtnTrackFxBypass);
            tx += pwrBtnW + static_cast<float>(4.0 * dpi);
        }

        // 原生扁平工具栏按钮（激活态 2px 底部主题细条）
        auto drawTopBtn = [&](const char* label, float bw, bool active, HitKind hk, int a = 0) {
            if (tx + bw > rightLimitX) return;
            const bool hov = (g_st.hoverKind == hk);
            Gdiplus::SolidBrush br(PalCol(active ? pal.btnActiveBg : (hov ? rmf::theme::AdjustLuma(pal.btnBg, pal.isDark ? 8 : -6) : pal.btnBg)));
            FillRoundRect(g, tx, btnY, bw, btnH, static_cast<float>(2.5 * dpi), br);
            Gdiplus::Pen ed(PalCol(active ? pal.borderFocus : pal.border), 1.0f);
            DrawRoundRect(g, tx, btnY, bw, btnH, static_cast<float>(2.5 * dpi), ed);
            if (active) {
                Gdiplus::SolidBrush bar(PalCol(pal.accent));
                g.FillRectangle(&bar, tx + 2.0f, btnY + btnH - static_cast<float>(2.0 * dpi), bw - 4.0f, static_cast<float>(2.0 * dpi));
            }
            Gdiplus::SolidBrush tbr(PalCol(active ? pal.textPrimary : pal.textSecondary));
            DrawTextUtf8(g, label, smallFont, Gdiplus::RectF(tx, btnY, bw, btnH), tbr,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRect(tx, btnY, bw, btnH), hk, a);
            tx += bw + static_cast<float>(4.0 * dpi);
        };
        drawTopBtn("插入 ▾", static_cast<float>(54 * dpi), false, HitKind::BtnAddFx);
        drawTopBtn("拆分路由", static_cast<float>(62 * dpi), g_st.tab == ViewTab::Routing, HitKind::TabRouting);
        drawTopBtn("发送", static_cast<float>(44 * dpi), g_st.showSendsCol && g_st.tab == ViewTab::MiniChain, HitKind::BtnToggleSends);

        // 中部：Studio One 同款 FX 链胶囊导航条（点击即刻滚到对应效果器卡并聚焦）
        if (g_st.track && TrackFX_GetCount) {
            const int fxCount = TrackFX_GetCount(g_st.track);
            if (fxCount > 0) {
                tx += static_cast<float>(5.0 * dpi);
                Gdiplus::Pen sepPen(PalCol(pal.borderSubtle), 1.0f);
                g.DrawLine(&sepPen, tx - static_cast<float>(3.0 * dpi), btnY + 2.0f,
                           tx - static_cast<float>(3.0 * dpi), btnY + btnH - 2.0f);
            }
            for (int fx = 0; fx < fxCount && tx + static_cast<float>(46 * dpi) < rightLimitX; ++fx) {
                const auto& prof = AnalyzeTrackFxCached(g_st.track, fx);
                const bool en = TrackFX_GetEnabled ? TrackFX_GetEnabled(g_st.track, fx) : true;
                const bool isFoc = (g_st.focusedFxIdx == fx);
                const bool hovChip = (g_st.hoverKind == HitKind::TopChip && g_st.hoverA == fx);
                const float maxRem = (std::max)(24.0f, rightLimitX - tx);
                const float chipW = (std::min)(maxRem,
                                               (std::min)(static_cast<float>(104.0 * dpi),
                                                          static_cast<float>(24.0 * dpi + prof.shortTitle.size() * 6.0 * dpi)));
                Gdiplus::SolidBrush cBr(PalCol(isFoc ? pal.btnActiveBg : (hovChip ? pal.btnBg : (en ? pal.wellBg : pal.panelBg))));
                FillRoundRect(g, tx, btnY, chipW, btnH, static_cast<float>(3.0 * dpi), cBr);
                Gdiplus::Pen cEd(PalCol(isFoc ? pal.borderFocus : pal.borderSubtle), 1.0f);
                DrawRoundRect(g, tx, btnY, chipW, btnH, static_cast<float>(3.0 * dpi), cEd);
                const auto pipCol = en ? rmf::theme::MixRgb(rmf::theme::FromRgb24(CategoryAccentRgb(prof.category)), pal.accent, 0.55f)
                                       : pal.textMuted;
                Gdiplus::SolidBrush cLed(PalCol(pipCol));
                g.FillRectangle(&cLed, tx + 2.0f, btnY + 3.0f, static_cast<float>(2.5 * dpi), btnH - 6.0f);
                Gdiplus::SolidBrush ctBr(PalCol(en ? pal.textPrimary : pal.textMuted));
                DrawTextUtf8(g, prof.shortTitle, tinyFont,
                             Gdiplus::RectF(tx + static_cast<float>(7.0 * dpi), btnY, chipW - static_cast<float>(10.0 * dpi), btnH),
                             ctBr, Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(tx, btnY, chipW, btnH), HitKind::TopChip, fx);
                tx += chipW + static_cast<float>(4.0 * dpi);
            }
        }

        // 主体区域（保留底部 2px 轨色外框空间）
        const float bodyY = topY + topH;
        const float bodyH = (std::max)(10.0f, static_cast<float>(h) - bodyY - borderW);
        const Gdiplus::RectF bodyRc(innerLeft, bodyY, innerW, bodyH);
        if (g_st.tab == ViewTab::MiniChain) {
            float leftUsed = 0.0f;
            if (g_st.showSendsCol && bodyRc.Width >= static_cast<float>(260.0 * dpi)) {
                const float sendsW = static_cast<float>(124.0 * dpi);
                DrawLeftSendsStrip(g, Gdiplus::RectF(bodyRc.X, bodyRc.Y, sendsW, bodyRc.Height),
                                   g_st.track, titleFont, smallFont, tinyFont, dpi);
                leftUsed = sendsW;
            }
            DrawMiniFxChainView(g, Gdiplus::RectF(bodyRc.X + leftUsed, bodyRc.Y, (std::max)(10.0f, bodyRc.Width - leftUsed), bodyRc.Height),
                                g_st.track, titleFont, smallFont, tinyFont, dpi);
        } else {
            DrawRoutingSplitterView(g, bodyRc, g_st.track, titleFont, smallFont, tinyFont, dpi);
        }

        // 外侧可拖拽调宽抓手（向右展开时位于最右缘，向左翻转时位于最左缘）
        const float gripX = g_st.expandRight ? (static_cast<float>(w) - gripW) : 0.0f;
        Gdiplus::SolidBrush gripBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&gripBg, gripX, borderW, gripW, static_cast<float>(h) - borderW * 2.0f);
        Gdiplus::Pen gripLine(PalCol(pal.borderSubtle), 1.0f);
        const float sepLineX = g_st.expandRight ? gripX : (gripW - 1.0f);
        g.DrawLine(&gripLine, sepLineX, borderW, sepLineX, static_cast<float>(h) - borderW);
        Gdiplus::SolidBrush dotBr(PalCol(pal.textMuted, 200));
        const float dotSz = static_cast<float>(2.0 * dpi);
        const float midY = static_cast<float>(h) * 0.5f;
        for (int di = -1; di <= 1; ++di) {
            g.FillEllipse(&dotBr, gripX + (gripW - dotSz) * 0.5f,
                          midY + di * static_cast<float>(6.0 * dpi) - dotSz * 0.5f, dotSz, dotSz);
        }

        // 抽屉外框：Studio One 风格轨色细框（克制 1.6px，与左侧原生轨条浑然一体）+ 贴轨侧 3px 轨色连接带
        const float connX = g_st.expandRight ? 0.0f : (static_cast<float>(w) - static_cast<float>(3.0 * dpi));
        Gdiplus::SolidBrush connBr(PalCol(frameCol));
        g.FillRectangle(&connBr, connX, 0.0f, static_cast<float>(3.0 * dpi), static_cast<float>(h));

        Gdiplus::Pen framePen(PalCol(frameCol, 225), static_cast<float>(1.6 * dpi));
        g.DrawRectangle(&framePen, 0.8f, 0.8f, static_cast<float>(w) - 1.6f, static_cast<float>(h) - 1.6f);
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
    if (g_st.visibleMeters.empty()) {
        if (g_st.meterTimer) StopMeters();
    } else if (!g_st.meterTimer && g_st.drawerOpen) {
        g_st.meterTimer = ReaperBridge::AddTimerCallback(SampleVisibleMeters);
    }
}

const HitZone* FindHitAt(int x, int y) noexcept {
    for (auto it = g_st.hits.rbegin(); it != g_st.hits.rend(); ++it) {
        if (x >= it->rc.left && x <= it->rc.right && y >= it->rc.top && y <= it->rc.bottom) {
            return &(*it);
        }
    }
    return nullptr;
}

void ShowBranchAddMenu(HWND hwnd, MediaTrack* track, int containerFx, int branchIdx, int sx, int sy) {
    SplitterInfo sp{};
    if (!InspectSplitterContainer(track, containerFx, sp)) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    static constexpr const char* kQuickFx[] = {
        "ReaEQ", "ReaComp", "ReaGate", "ReaLimit", "ReaDelay", "ReaVerbate"
    };
    for (int i = 0; i < 6; ++i) {
        AppendMenuW(menu, MF_STRING, 100 + i, ReaperBridge::Utf8ToWide(kQuickFx[i]).c_str());
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 200, L"输入插件名添加…");

    // 列出轨道上现有其它顶层效果器，允许直接一键移入该分支
    std::vector<int> movableTop;
    if (TrackFX_GetCount) {
        const int cnt = TrackFX_GetCount(track);
        for (int fx = 0; fx < cnt; ++fx) {
            if (fx == containerFx) continue;
            SplitterInfo tmp{};
            if (InspectSplitterContainer(track, fx, tmp)) continue;
            movableTop.push_back(fx);
        }
    }
    if (!movableTop.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        for (size_t i = 0; i < movableTop.size() && i < 12; ++i) {
            const auto& prof = AnalyzeTrackFxCached(track, movableTop[i]);
            const std::wstring lbl = L"移入：" + ReaperBridge::Utf8ToWide(prof.shortTitle);
            AppendMenuW(menu, MF_STRING, 300 + static_cast<UINT>(i), lbl.c_str());
        }
    }

    NativeUi::PreparePopup(hwnd, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd >= 100 && cmd < 106) {
        AddFxToSplitterBranch(track, sp, branchIdx, kQuickFx[cmd - 100]);
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (cmd == 200 && GetUserInputs) {
        char buf[128]{};
        if (GetUserInputs("向分支插入效果器", 1, "插件名称（如 Pro-Q / ReaComp）", buf, sizeof(buf)) && buf[0]) {
            AddFxToSplitterBranch(track, sp, branchIdx, buf);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (cmd >= 300 && cmd < 300 + movableTop.size()) {
        MoveTopFxIntoSplitterBranch(track, movableTop[cmd - 300], sp, branchIdx);
        InvalidateRect(hwnd, nullptr, FALSE);
    }
}

void ShowFxCardMenu(HWND hwnd, MediaTrack* track, int fxIdx, int sx, int sy) {
    if (!track || fxIdx < 0) return;
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 1, L"打开插件界面");
    AppendMenuW(menu, MF_STRING, 2, L"切换旁通");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 3, L"钉选最后触碰参数");
    AppendMenuW(menu, MF_STRING, 4, L"重置默认参数映射");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 5, L"移除效果器");

    NativeUi::PreparePopup(hwnd, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, hwnd, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case 1:
            if (TrackFX_Show) TrackFX_Show(track, fxIdx, 3);
            break;
        case 2:
            if (TrackFX_GetEnabled && TrackFX_SetEnabled) {
                ScopedUndoBlock undo("RMF：切换效果器旁通");
                TrackFX_SetEnabled(track, fxIdx, !TrackFX_GetEnabled(track, fxIdx));
            }
            break;
        case 3:
            PinLastTouchedParamToFx(track, fxIdx);
            break;
        case 4:
            ClearPinnedParamsForFx(track, fxIdx);
            break;
        case 5:
            if (TrackFX_Delete) {
                ScopedUndoBlock undo("RMF：移除效果器");
                TrackFX_Delete(track, fxIdx);
                InvalidateProfileCache();
            }
            break;
        default:
            break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void ShowSendSlotMenu(HWND hwnd, MediaTrack* track, int sendIdx, int sx, int sy) {
    if (!track || sendIdx < 0) return;
    const auto sends = ProjectContext::QueryTrackSends(track);
    const TrackSendInfo* target = nullptr;
    for (const auto& s : sends) {
        if (s.sendIndex == sendIdx) {
            target = &s;
            break;
        }
    }
    if (!target) return;

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (target->muted ? MF_CHECKED : 0), 1, L"静音发送");
    AppendMenuW(menu, MF_STRING, 2, L"电平归零 (0 dB)");
    if (target->destTrack) {
        AppendMenuW(menu, MF_STRING, 3, L"打开目标轨 FX");
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (target->sendMode == 0 ? MF_CHECKED : 0), 10, L"Post-Fader");
    AppendMenuW(menu, MF_STRING | (target->sendMode == 3 ? MF_CHECKED : 0), 11, L"Pre-Fader (Post-FX)");
    AppendMenuW(menu, MF_STRING | (target->sendMode == 1 ? MF_CHECKED : 0), 12, L"Pre-FX");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 20, L"移除发送");

    NativeUi::PreparePopup(hwnd, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, hwnd, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case 1:
            ProjectContext::SetTrackSendMute(track, sendIdx, !target->muted);
            break;
        case 2: {
            ScopedUndoBlock undo("RMF：发送电平归零");
            ProjectContext::SetTrackSendVolume(track, sendIdx, 1.0);
            break;
        }
        case 3:
            if (target->destTrack && TrackFX_Show) TrackFX_Show(target->destTrack, 0, 3);
            break;
        case 10:
            ProjectContext::SetTrackSendMode(track, sendIdx, 0);
            break;
        case 11:
            ProjectContext::SetTrackSendMode(track, sendIdx, 3);
            break;
        case 12:
            ProjectContext::SetTrackSendMode(track, sendIdx, 1);
            break;
        case 20:
            ProjectContext::RemoveTrackSendAt(track, sendIdx);
            break;
        default:
            break;
    }
    InvalidateRect(hwnd, nullptr, FALSE);
}

void ShowQuickInsertFxMenu(HWND hwnd, MediaTrack* track, int sx, int sy) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    static constexpr const char* kQuickFx[] = {
        "ReaEQ", "ReaComp", "ReaLimit", "ReaGate", "ReaDelay", "ReaVerbate"
    };
    for (int i = 0; i < 6; ++i) {
        AppendMenuW(menu, MF_STRING, 100 + i, ReaperBridge::Utf8ToWide(kQuickFx[i]).c_str());
    }
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 200, L"插入原生拆分器 (2 路并行)");
    AppendMenuW(menu, MF_STRING, 201, L"插入原生分频拆分器 (3 段频率)");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 300, L"打开 FX 浏览器…");

    NativeUi::PreparePopup(hwnd, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, sx, sy, hwnd, nullptr);
    DestroyMenu(menu);

    if (cmd >= 100 && cmd < 106 && track && TrackFX_AddByName) {
        ScopedUndoBlock undo("RMF：插入效果器");
        const int idx = TrackFX_AddByName(track, kQuickFx[cmd - 100], false, -1);
        if (idx >= 0) {
            g_st.tab = ViewTab::MiniChain;
            g_st.focusedFxIdx = idx;
            InvalidateProfileCache();
            ProjectContext::RefreshNow();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if ((cmd == 200 || cmd == 201) && track) {
        const SplitterMode mode = (cmd == 201) ? SplitterMode::FrequencyBands : SplitterMode::NormalParallel;
        const int cnt = (cmd == 201) ? 3 : 2;
        const int cIdx = InsertSplitterOnTrack(track, mode, cnt);
        if (cIdx >= 0) {
            g_st.selectedSplitterFx = cIdx;
            g_st.focusedFxIdx = cIdx;
            g_st.tab = ViewTab::MiniChain;
            InvalidateProfileCache();
            ProjectContext::RefreshNow();
            InvalidateRect(hwnd, nullptr, FALSE);
        }
    } else if (cmd == 300 && Main_OnCommandEx) {
        Main_OnCommandEx(40271, 0, nullptr);
    }
}

bool IsPointOnOuterResizeGrip(HWND hwnd, int mx) noexcept {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int gripPx = static_cast<int>(std::lround(7.0 * GetDpiScale(hwnd)));
    return g_st.expandRight ? (mx >= w - gripPx && mx <= w) : (mx >= 0 && mx < gripPx);
}

LRESULT CALLBACK StripWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintStripWindow(hwnd);
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_TIMER:
            if (wParam == kAnimTimerId) {
                if (!g_st.drawerOpen || !g_st.animating) {
                    KillTimer(hwnd, kAnimTimerId);
                    g_st.animating = false;
                } else {
                    LayoutMixerDrawer();
                }
                return 0;
            }
            break;
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (g_st.resizingSplitter || IsPointOnOuterResizeGrip(hwnd, pt.x)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            break;
        }
        case WM_KEYDOWN:
            if (wParam == VK_ESCAPE) {
                CloseDrawer(true);
                return 0;
            }
            break;
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ScreenToClient(hwnd, &pt);
            // 若指针停留在 Send 槽上，滚轮直接微调 ±1 dB 发送电平
            if (g_st.track) {
                if (const HitZone* hz = FindHitAt(pt.x, pt.y); hz && hz->kind == HitKind::SendSlot) {
                    const double curLin = GetTrackSendInfo_Value ? GetTrackSendInfo_Value(g_st.track, 0, hz->a, "D_VOL") : 1.0;
                    const double curDb = std::clamp(VolLinearToDb(curLin), -60.0, 12.0);
                    const double stepDb = (delta > 0) ? 1.0 : -1.0;
                    const double nextDb = std::clamp(curDb + stepDb, -60.0, 12.0);
                    ScopedUndoBlock undo("RMF：微调发送电平");
                    ProjectContext::SetTrackSendVolume(g_st.track, hz->a, nextDb <= -59.6 ? 0.0 : DbToVolLinear(nextDb));
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            // 若指针停留在 EQ 节点上，滚轮直接微调该频段 Q 值
            if (g_st.track && TrackFX_GetParamNormalized && TrackFX_SetParamNormalized) {
                if (const HitZone* hz = FindHitAt(pt.x, pt.y); hz && hz->kind == HitKind::CardEqNode) {
                    const auto& prof = AnalyzeTrackFxCached(g_st.track, hz->a);
                    if (hz->b >= 0 && hz->b < static_cast<int>(prof.eqBands.size())) {
                        const int qP = prof.eqBands[hz->b].qParam;
                        if (qP >= 0) {
                            const double cur = TrackFX_GetParamNormalized(g_st.track, hz->a, qP);
                            const double step = (delta > 0) ? 0.04 : -0.04;
                            TrackFX_SetParamNormalized(g_st.track, hz->a, qP, std::clamp(cur + step, 0.0, 1.0));
                            InvalidateRect(hwnd, nullptr, FALSE);
                            return 0;
                        }
                    }
                }
            }
            if (g_st.tab == ViewTab::MiniChain) {
                g_st.scrollX = std::clamp(g_st.scrollX - (delta > 0 ? 72 : -72), 0, g_st.maxScrollX);
            } else {
                g_st.scrollY = std::clamp(g_st.scrollY - (delta > 0 ? 48 : -48), 0, g_st.maxScrollY);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            if (IsPointOnOuterResizeGrip(hwnd, mx)) {
                g_st.animating = false;
                KillTimer(hwnd, kAnimTimerId);
                g_st.resizingSplitter = true;
                g_st.customWidth = true;
                POINT sp{mx, my};
                ClientToScreen(hwnd, &sp);
                g_st.splitStartScreenX = sp.x;
                RECT cur{};
                GetClientRect(hwnd, &cur);
                g_st.splitStartWidthPx = cur.right - cur.left;
                SetCapture(hwnd);
                return 0;
            }
            const HitZone* hz = FindHitAt(mx, my);
            if (!hz) return 0;

            MediaTrack* tr = g_st.track;
            switch (hz->kind) {
                case HitKind::BtnClose:
                    CloseDrawer(true);
                    return 0;
                case HitKind::BtnTrackFxBypass:
                    if (tr && GetMediaTrackInfo_Value && SetMediaTrackInfo_Value) {
                        ScopedUndoBlock undo("RMF：切换整轨 FX 旁通");
                        const bool curOn = GetMediaTrackInfo_Value(tr, "I_FXEN") != 0.0;
                        SetMediaTrackInfo_Value(tr, "I_FXEN", curOn ? 0.0 : 1.0);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::BtnToggleSends:
                    if (g_st.tab != ViewTab::MiniChain) {
                        g_st.tab = ViewTab::MiniChain;
                        g_st.showSendsCol = true;
                    } else {
                        g_st.showSendsCol = !g_st.showSendsCol;
                    }
                    StateStore::SetBool("fxstrip_show_sends", g_st.showSendsCol, true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::TabMini:
                    g_st.tab = ViewTab::MiniChain;
                    StateStore::SetInt("fxstrip_tab", 0, true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::TabRouting:
                    g_st.tab = (g_st.tab == ViewTab::Routing) ? ViewTab::MiniChain : ViewTab::Routing;
                    StateStore::SetInt("fxstrip_tab", g_st.tab == ViewTab::Routing ? 1 : 0, true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::BtnAddFx: {
                    POINT sp{hz->rc.left, hz->rc.bottom};
                    ClientToScreen(hwnd, &sp);
                    ShowQuickInsertFxMenu(hwnd, tr, sp.x, sp.y);
                    return 0;
                }
                case HitKind::BtnAddSend: {
                    POINT sp{mx, my};
                    ClientToScreen(hwnd, &sp);
                    EventBus::Publish("aux_send.show_quick_menu", {
                        {"x", std::to_string(sp.x)},
                        {"y", std::to_string(sp.y)},
                    });
                    return 0;
                }
                case HitKind::BtnAddSplitter:
                    if (tr) {
                        const int cIdx = InsertSplitterOnTrack(tr, SplitterMode::NormalParallel, 2);
                        if (cIdx >= 0) {
                            g_st.selectedSplitterFx = cIdx;
                            g_st.focusedFxIdx = cIdx;
                            g_st.tab = ViewTab::Routing;
                            InvalidateProfileCache();
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case HitKind::TopChip: {
                    g_st.focusedFxIdx = hz->a;
                    if (tr) {
                        SplitterInfo sp{};
                        if (g_st.tab == ViewTab::Routing && InspectSplitterContainer(tr, hz->a, sp)) {
                            g_st.selectedSplitterFx = hz->a;
                        } else {
                            g_st.tab = ViewTab::MiniChain;
                            if (hz->a >= 0 && hz->a < static_cast<int>(g_st.cardXOffsets.size())) {
                                const int target = static_cast<int>(std::lround(g_st.cardXOffsets[static_cast<size_t>(hz->a)] - 8.0f * GetDpiScale(hwnd)));
                                g_st.scrollX = std::clamp(target, 0, g_st.maxScrollX);
                            } else {
                                g_st.scrollX = std::clamp(hz->a * 260, 0, g_st.maxScrollX);
                            }
                        }
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
                case HitKind::CardBypass:
                    if (tr && TrackFX_GetEnabled && TrackFX_SetEnabled) {
                        ScopedUndoBlock undo("RMF：切换效果器旁通");
                        TrackFX_SetEnabled(tr, hz->a, !TrackFX_GetEnabled(tr, hz->a));
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::CardParamToggle:
                    if (tr && TrackFX_SetParamNormalized) {
                        ScopedUndoBlock undo("RMF：切换效果器开关参数");
                        TrackFX_SetParamNormalized(tr, hz->a, hz->b, hz->aux >= 0.5 ? 0.0 : 1.0);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::CardTitle:
                    if (tr && TrackFX_Show) TrackFX_Show(tr, hz->a, 3);
                    return 0;
                case HitKind::CardPrevPreset:
                    if (tr && TrackFX_NavigatePresets) {
                        TrackFX_NavigatePresets(tr, hz->a, -1);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::CardNextPreset:
                    if (tr && TrackFX_NavigatePresets) {
                        TrackFX_NavigatePresets(tr, hz->a, 1);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::CardOpenSplitter:
                    g_st.selectedSplitterFx = hz->a;
                    g_st.focusedFxIdx = hz->a;
                    g_st.tab = ViewTab::Routing;
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::SplitCountBtn:
                    if (tr) {
                        SplitterInfo sp{};
                        if (InspectSplitterContainer(tr, hz->a, sp)) {
                            SetSplitterCount(tr, sp, hz->b);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case HitKind::SplitModeRadio:
                    if (tr) {
                        SplitterInfo sp{};
                        if (InspectSplitterContainer(tr, hz->a, sp)) {
                            SetSplitterMode(tr, sp, static_cast<SplitterMode>(hz->b));
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case HitKind::SplitBranchMute:
                    if (tr) {
                        SplitterInfo sp{};
                        if (InspectSplitterContainer(tr, hz->a, sp)) {
                            SetSplitterBranchMute(tr, sp, hz->b, !sp.branchMute[hz->b]);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case HitKind::GraphNodeBypass:
                    if (tr) {
                        ToggleEncodedFxBypass(tr, hz->a);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::GraphNode:
                    if (hz->b == 1) {
                        g_st.selectedSplitterFx = hz->a;
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else if (tr) {
                        OpenEncodedFxWindow(tr, hz->a);
                    }
                    return 0;
                case HitKind::GraphBranchAdd:
                    if (tr) {
                        POINT sp{mx, my};
                        ClientToScreen(hwnd, &sp);
                        ShowBranchAddMenu(hwnd, tr, hz->a, hz->b, sp.x, sp.y);
                    }
                    return 0;
                case HitKind::ScrollBarHTrack:
                case HitKind::ScrollBarHThumb: {
                    g_st.dragging = true;
                    g_st.dragHit = *hz;
                    g_st.dragStartPt = {mx, my};
                    const double usableW = (std::max)(1.0, static_cast<double>(hz->a - hz->b));
                    if (hz->kind == HitKind::ScrollBarHTrack && g_st.maxScrollX > 0) {
                        const double targetLeft = static_cast<double>(mx - hz->c) - static_cast<double>(hz->b) * 0.5;
                        const double ratio = std::clamp(targetLeft / usableW, 0.0, 1.0);
                        g_st.scrollX = static_cast<int>(std::lround(ratio * g_st.maxScrollX));
                        g_st.dragStartNorm = static_cast<double>(g_st.scrollX);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else {
                        g_st.dragStartNorm = static_cast<double>(g_st.scrollX);
                    }
                    SetCapture(hwnd);
                    return 0;
                }
                case HitKind::ScrollBarVTrack:
                case HitKind::ScrollBarVThumb: {
                    g_st.dragging = true;
                    g_st.dragHit = *hz;
                    g_st.dragStartPt = {mx, my};
                    const double usableH = (std::max)(1.0, static_cast<double>(hz->a - hz->b));
                    if (hz->kind == HitKind::ScrollBarVTrack && g_st.maxScrollY > 0) {
                        const double targetTop = static_cast<double>(my - hz->c) - static_cast<double>(hz->b) * 0.5;
                        const double ratio = std::clamp(targetTop / usableH, 0.0, 1.0);
                        g_st.scrollY = static_cast<int>(std::lround(ratio * g_st.maxScrollY));
                        g_st.dragStartNorm = static_cast<double>(g_st.scrollY);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    } else {
                        g_st.dragStartNorm = static_cast<double>(g_st.scrollY);
                    }
                    SetCapture(hwnd);
                    return 0;
                }
                case HitKind::CardKnob:
                case HitKind::CardEqNode:
                case HitKind::CardDynKnee:
                case HitKind::CardSpaceGraph:
                case HitKind::SendSlot:
                case HitKind::SplitBranchGain:
                case HitKind::GraphBranchMiniGain:
                case HitKind::SplitXoverSlider: {
                    g_st.dragging = true;
                    g_st.dragHit = *hz;
                    g_st.dragStartPt = {mx, my};
                    g_st.dragStartNorm = hz->aux;
                    g_st.dragMoved = false;
                    g_st.dragShiftAtDown = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                    if (hz->kind == HitKind::SendSlot) {
                        g_st.activeSendDragDb = -60.0 + std::clamp(hz->aux, 0.0, 1.0) * 72.0;
                    }
                    if (hz->kind == HitKind::CardEqNode && tr && TrackFX_GetParamNormalized) {
                        const int freqP = hz->c;
                        const int gainP = static_cast<int>(hz->aux);
                        g_st.dragStartNorm = freqP >= 0 ? TrackFX_GetParamNormalized(tr, hz->a, freqP) : 0.5;
                        g_st.dragStartNorm2 = gainP >= 0 ? TrackFX_GetParamNormalized(tr, hz->a, gainP) : 0.5;
                    } else if ((hz->kind == HitKind::CardDynKnee || hz->kind == HitKind::CardSpaceGraph) &&
                               tr && TrackFX_GetParamNormalized) {
                        const int px = hz->b;
                        const int py = hz->c;
                        g_st.dragStartNorm = px >= 0 ? TrackFX_GetParamNormalized(tr, hz->a, px) : 0.5;
                        g_st.dragStartNorm2 = py >= 0 ? TrackFX_GetParamNormalized(tr, hz->a, py) : 0.5;
                    }
                    SetCapture(hwnd);
                    return 0;
                }
                default:
                    break;
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            if (g_st.resizingSplitter) {
                POINT sp{mx, my};
                ClientToScreen(hwnd, &sp);
                const double dpi = GetDpiScale(hwnd);
                const int deltaX = g_st.expandRight ? (sp.x - g_st.splitStartScreenX) : (g_st.splitStartScreenX - sp.x);
                const int nextPx = g_st.splitStartWidthPx + deltaX;
                g_st.drawerWidthDip = std::clamp(static_cast<int>(std::lround(nextPx / dpi)), 320, 2600);
                LayoutMixerDrawer();
                return 0;
            }
            if (!g_st.dragging) {
                const HitZone* hz = FindHitAt(mx, my);
                const HitKind nextKind = hz ? hz->kind : HitKind::None;
                const int nextA = hz ? hz->a : -1;
                if (nextKind != g_st.hoverKind || nextA != g_st.hoverA) {
                    g_st.hoverKind = nextKind;
                    g_st.hoverA = nextA;
                    TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                    TrackMouseEvent(&tme);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }
            if (g_st.dragHit.kind == HitKind::ScrollBarHThumb || g_st.dragHit.kind == HitKind::ScrollBarHTrack) {
                const double usableW = (std::max)(1.0, static_cast<double>(g_st.dragHit.a - g_st.dragHit.b));
                const double dx = static_cast<double>(mx - g_st.dragStartPt.x);
                const double next = g_st.dragStartNorm + (dx / usableW) * static_cast<double>(g_st.maxScrollX);
                g_st.scrollX = std::clamp(static_cast<int>(std::lround(next)), 0, g_st.maxScrollX);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (g_st.dragHit.kind == HitKind::ScrollBarVThumb || g_st.dragHit.kind == HitKind::ScrollBarVTrack) {
                const double usableH = (std::max)(1.0, static_cast<double>(g_st.dragHit.a - g_st.dragHit.b));
                const double dy = static_cast<double>(my - g_st.dragStartPt.y);
                const double next = g_st.dragStartNorm + (dy / usableH) * static_cast<double>(g_st.maxScrollY);
                g_st.scrollY = std::clamp(static_cast<int>(std::lround(next)), 0, g_st.maxScrollY);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (!g_st.track) return 0;
            if (std::abs(mx - g_st.dragStartPt.x) > 3 || std::abs(my - g_st.dragStartPt.y) > 3) {
                g_st.dragMoved = true;
            }
            const bool fine = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const double scale = fine ? 0.2 : 1.0;
            const double dpi = GetDpiScale(hwnd);

            MediaTrack* tr = g_st.track;
            switch (g_st.dragHit.kind) {
                case HitKind::CardKnob: {
                    const double dy = static_cast<double>(g_st.dragStartPt.y - my) / (140.0 * dpi) * scale;
                    const double next = std::clamp(g_st.dragStartNorm + dy, 0.0, 1.0);
                    if (TrackFX_SetParamNormalized) {
                        TrackFX_SetParamNormalized(tr, g_st.dragHit.a, g_st.dragHit.b, next);
                    }
                    break;
                }
                case HitKind::CardDynKnee:
                case HitKind::CardSpaceGraph: {
                    const int px = g_st.dragHit.b;
                    const int py = g_st.dragHit.c;
                    const double dx = static_cast<double>(mx - g_st.dragStartPt.x) / (140.0 * dpi) * scale;
                    const double dy = static_cast<double>(g_st.dragStartPt.y - my) / (110.0 * dpi) * scale;
                    if (TrackFX_SetParamNormalized) {
                        if (px >= 0) TrackFX_SetParamNormalized(tr, g_st.dragHit.a, px, std::clamp(g_st.dragStartNorm + dx, 0.0, 1.0));
                        if (py >= 0) TrackFX_SetParamNormalized(tr, g_st.dragHit.a, py, std::clamp(g_st.dragStartNorm2 + dy, 0.0, 1.0));
                    }
                    break;
                }
                case HitKind::CardEqNode: {
                    const int freqP = g_st.dragHit.c;
                    const int gainP = static_cast<int>(g_st.dragHit.aux);
                    const double dx = static_cast<double>(mx - g_st.dragStartPt.x) / (220.0 * dpi) * scale;
                    const double dy = static_cast<double>(g_st.dragStartPt.y - my) / (110.0 * dpi) * scale;
                    if (TrackFX_SetParamNormalized) {
                        const auto& prof = AnalyzeTrackFxCached(tr, g_st.dragHit.a);
                        if (g_st.dragHit.b >= 0 && g_st.dragHit.b < static_cast<int>(prof.eqBands.size())) {
                            const auto& b = prof.eqBands[g_st.dragHit.b];
                            if (b.usedParam >= 0) TrackFX_SetParamNormalized(tr, g_st.dragHit.a, b.usedParam, 1.0);
                            if (b.enableParam >= 0) {
                                TrackFX_SetParamNormalized(tr, g_st.dragHit.a, b.enableParam, b.enableIsBypass ? 0.0 : 1.0);
                            }
                        }
                        if (freqP >= 0) TrackFX_SetParamNormalized(tr, g_st.dragHit.a, freqP, std::clamp(g_st.dragStartNorm + dx, 0.0, 1.0));
                        if (gainP >= 0) TrackFX_SetParamNormalized(tr, g_st.dragHit.a, gainP, std::clamp(g_st.dragStartNorm2 + dy, 0.0, 1.0));
                    }
                    break;
                }
                case HitKind::SendSlot: {
                    // Pro Tools 风格：向上拖增大发送电平，向下拖减小（按住 Shift 精调）
                    if (!g_st.dragMoved) break;
                    if (!g_st.sendDragUndo) g_st.sendDragUndo.emplace("RMF：调整发送电平");
                    const double dy = static_cast<double>(g_st.dragStartPt.y - my) / (125.0 * dpi) * scale;
                    const double nextNorm = std::clamp(g_st.dragStartNorm + dy, 0.0, 1.0);
                    g_st.activeSendDragDb = -60.0 + nextNorm * 72.0;
                    ProjectContext::SetTrackSendVolume(tr, g_st.dragHit.a, FaderNormToVol(nextNorm));
                    break;
                }
                case HitKind::SplitBranchGain: {
                    const RECT& r = g_st.dragHit.rc;
                    const double t = std::clamp(static_cast<double>(mx - r.left) / (std::max)(1.0, static_cast<double>(r.right - r.left)), 0.0, 1.0);
                    SplitterInfo sp{};
                    if (InspectSplitterContainer(tr, g_st.dragHit.a, sp)) {
                        SetSplitterBranchGainDb(tr, sp, g_st.dragHit.b, -60.0 + t * 72.0);
                    }
                    break;
                }
                case HitKind::GraphBranchMiniGain: {
                    const double dy = static_cast<double>(g_st.dragStartPt.y - my) / (110.0 * dpi) * scale;
                    const double next = std::clamp(g_st.dragStartNorm + dy, 0.0, 1.0);
                    SplitterInfo sp{};
                    if (InspectSplitterContainer(tr, g_st.dragHit.a, sp)) {
                        SetSplitterBranchGainDb(tr, sp, g_st.dragHit.b, -60.0 + next * 72.0);
                    }
                    break;
                }
                case HitKind::SplitXoverSlider: {
                    const RECT& r = g_st.dragHit.rc;
                    const double t = std::clamp(static_cast<double>(mx - r.left) / (std::max)(1.0, static_cast<double>(r.right - r.left)), 0.0, 1.0);
                    static constexpr double kMin[3] = {30.0, 200.0, 1000.0};
                    static constexpr double kMax[3] = {2000.0, 8000.0, 16000.0};
                    const int xi = std::clamp(g_st.dragHit.b, 0, 2);
                    SplitterInfo sp{};
                    if (InspectSplitterContainer(tr, g_st.dragHit.a, sp)) {
                        SetSplitterCrossoverHz(tr, sp, xi, kMin[xi] + t * (kMax[xi] - kMin[xi]));
                    }
                    break;
                }
                default:
                    break;
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_st.hoverKind != HitKind::None) {
                g_st.hoverKind = HitKind::None;
                g_st.hoverA = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_st.resizingSplitter) {
                g_st.resizingSplitter = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                StateStore::SetInt("fxstrip_drawer_w_dip", g_st.customWidth ? g_st.drawerWidthDip : 0, true);
                return 0;
            }
            if (g_st.dragging) {
                const bool wasShiftSendClick = (g_st.dragHit.kind == HitKind::SendSlot &&
                                                g_st.dragShiftAtDown && !g_st.dragMoved && g_st.track);
                const int sendIdx = g_st.dragHit.a;
                g_st.dragging = false;
                g_st.dragMoved = false;
                g_st.dragShiftAtDown = false;
                g_st.sendDragUndo.reset();
                ReleaseCapture();
                if (wasShiftSendClick && GetTrackSendInfo_Value) {
                    const bool curMute = GetTrackSendInfo_Value(g_st.track, 0, sendIdx, "B_MUTE") > 0.5;
                    ProjectContext::SetTrackSendMute(g_st.track, sendIdx, !curMute);
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (g_st.resizingSplitter) {
                g_st.resizingSplitter = false;
                StateStore::SetInt("fxstrip_drawer_w_dip", g_st.customWidth ? g_st.drawerWidthDip : 0, true);
                return 0;
            }
            if (g_st.dragging) {
                g_st.sendDragUndo.reset();
                g_st.dragging = false;
                g_st.dragMoved = false;
                g_st.dragShiftAtDown = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDBLCLK: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            // 双击外侧调宽抓手：一键恢复自动铺满剩余宽度
            if (IsPointOnOuterResizeGrip(hwnd, mx)) {
                g_st.customWidth = false;
                g_st.drawerWidthDip = 0;
                StateStore::SetInt("fxstrip_drawer_w_dip", 0, true);
                LayoutMixerDrawer();
                return 0;
            }
            const HitZone* hz = FindHitAt(mx, my);
            if (!hz || !g_st.track) return 0;
            if (hz->kind == HitKind::SendSlot) {
                if ((GetKeyState(VK_MENU) & 0x8000) != 0) {
                    ScopedUndoBlock undo("RMF：发送电平归零");
                    ProjectContext::SetTrackSendVolume(g_st.track, hz->a, 1.0);
                    InvalidateRect(hwnd, nullptr, FALSE);
                } else {
                    const auto sends = ProjectContext::QueryTrackSends(g_st.track);
                    for (const auto& s : sends) {
                        if (s.sendIndex == hz->a && s.destTrack && TrackFX_Show) {
                            TrackFX_Show(s.destTrack, 0, 3);
                            break;
                        }
                    }
                }
            } else if ((hz->kind == HitKind::SplitBranchGain || hz->kind == HitKind::GraphBranchMiniGain)) {
                SplitterInfo sp{};
                if (InspectSplitterContainer(g_st.track, hz->a, sp)) {
                    ScopedUndoBlock undo("RMF：分支电平归零");
                    SetSplitterBranchGainDb(g_st.track, sp, hz->b, 0.0);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            POINT sp{mx, my};
            ClientToScreen(hwnd, &sp);
            const HitZone* hz = FindHitAt(mx, my);
            if (hz && g_st.track) {
                if (hz->kind == HitKind::SendSlot) {
                    ShowSendSlotMenu(hwnd, g_st.track, hz->a, sp.x, sp.y);
                    return 0;
                }
                if (hz->kind == HitKind::CardTitle || hz->kind == HitKind::CardBypass ||
                    hz->kind == HitKind::CardKnob || hz->kind == HitKind::TopChip) {
                    ShowFxCardMenu(hwnd, g_st.track, hz->a, sp.x, sp.y);
                    return 0;
                }
                if (hz->kind == HitKind::GraphNode) {
                    if (hz->b == 1) {
                        ShowFxCardMenu(hwnd, g_st.track, hz->a, sp.x, sp.y);
                    } else {
                        HMENU m = CreatePopupMenu();
                        AppendMenuW(m, MF_STRING, 1, L"打开插件界面");
                        AppendMenuW(m, MF_STRING, 2, L"切换旁通");
                        AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
                        AppendMenuW(m, MF_STRING, 3, L"移出分支（删除）");
                        const UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_RIGHTBUTTON, sp.x, sp.y, hwnd, nullptr);
                        DestroyMenu(m);
                        if (cmd == 1) OpenEncodedFxWindow(g_st.track, hz->a);
                        else if (cmd == 2) ToggleEncodedFxBypass(g_st.track, hz->a);
                        else if (cmd == 3) DeleteEncodedFx(g_st.track, hz->a);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                }
            }
            return 0;
        }
        case WM_CLOSE:
            CloseDrawer(true);
            return 0;
        case WM_DESTROY:
            if (g_st.hwnd == hwnd) {
                g_st.sendDragUndo.reset();
                g_st.hwnd = nullptr;
                g_st.drawerOpen = false;
                StopMeters();
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnsureWindowClass() {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = StripWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kWndClass;
    if (RegisterClassExW(&wc)) registered = true;
}

// ============================================================================
// F3 调音台内嵌右侧抽屉引擎（手势 B：双击 MCP 轨道名/空白区展开；按 F3 同步收起）
// ============================================================================
struct MixerHandles {
    HWND mixerDlg = nullptr;
    HWND tracksDisp = nullptr;
    HWND masterDisp = nullptr;
};

// 启动时查找已存在的停靠或浮动窗口，之后优先使用窗口事件提供的句柄。
MixerHandles FindMixerHandles(HWND display) {
    auto findDisplay = [](HWND root, LPARAM param) -> BOOL {
        EnumChildWindows(root, [](HWND child, LPARAM lp) -> BOOL {
            wchar_t cls[64]{};
            GetClassNameW(child, cls, 64);
            if (_wcsicmp(cls, L"REAPERMCPDisplay") != 0) return TRUE;
            *reinterpret_cast<HWND*>(lp) = child;
            return FALSE;
        }, param);
        return !*reinterpret_cast<HWND*>(param);
    };
    wchar_t className[64]{};
    if (!display || !GetClassNameW(display, className, 64) || _wcsicmp(className, L"REAPERMCPDisplay") != 0) {
        display = nullptr;
        EnumThreadWindows(ReaperBridge::MainThreadId(), findDisplay, reinterpret_cast<LPARAM>(&display));
    }
    MixerHandles out{};
    if (!display) return out;
    out.mixerDlg = GetParent(display);
    if (!out.mixerDlg) return {};
    for (HWND ch = GetWindow(out.mixerDlg, GW_CHILD); ch; ch = GetWindow(ch, GW_HWNDNEXT)) {
        wchar_t cls[64]{};
        GetClassNameW(ch, cls, 64);
        if (_wcsicmp(cls, L"REAPERMCPDisplay") != 0) continue;
        if (_wcsicmp(ReaperBridge::GetWindowTextWStr(ch).c_str(), L"master") == 0)
            out.masterDisp = ch;
        else
            out.tracksDisp = ch;
    }
    return out;
}

bool IsMcpTriggerRegion(const char* info) noexcept {
    if (!info || !info[0]) return false;
    return _stricmp(info, "mcp") == 0 ||
           _stricmp(info, "mcp.label") == 0 ||
           _stricmp(info, "mcp.idx") == 0 ||
           _stricmp(info, "mcp.trackidx") == 0;
}

struct TrackAnchorRect {
    int workLeft = 0;
    int workRight = 0;
    int drawerTop = 0;
    int drawerBottom = 0;
    int trLeft = 0;
    int trRight = 0;
    bool valid = false;
};

TrackAnchorRect ComputeTrackAnchorInMixer(MediaTrack* tr) noexcept {
    TrackAnchorRect out{};
    if (!g_st.mixerDlgHwnd || !IsWindow(g_st.mixerDlgHwnd) ||
        !g_st.tracksDisplay || !IsWindow(g_st.tracksDisplay)) {
        return out;
    }

    RECT tcr{};
    if (!GetClientRect(g_st.tracksDisplay, &tcr)) return out;
    POINT tTl{tcr.left, tcr.top}, tBr{tcr.right, tcr.bottom};
    ClientToScreen(g_st.tracksDisplay, &tTl);
    ClientToScreen(g_st.tracksDisplay, &tBr);
    ScreenToClient(g_st.mixerDlgHwnd, &tTl);
    ScreenToClient(g_st.mixerDlgHwnd, &tBr);

    const int workW = tBr.x - tTl.x;
    const int workH = tBr.y - tTl.y;
    if (workW < 220 || workH < 120) return out;

    // 后续轨道会被真实推挤到抽屉右侧全高呈现，抽屉与左右轨道齐高（自动避开 tracksDisplay 底部 WS_HSCROLL）
    out.workLeft = static_cast<int>(tTl.x);
    out.workRight = static_cast<int>(tBr.x);
    out.drawerTop = static_cast<int>(tTl.y);
    out.drawerBottom = static_cast<int>(tBr.y);
    out.trLeft = out.workLeft;
    out.trRight = out.workLeft;
    out.valid = true;

    if (!tr) return out;

    const bool isMaster = (GetMasterTrack && tr == GetMasterTrack(0));
    if (isMaster && g_st.masterDisplay && IsWindow(g_st.masterDisplay) && IsWindowVisible(g_st.masterDisplay)) {
        RECT mr{};
        GetWindowRect(g_st.masterDisplay, &mr);
        POINT mTl{mr.left, mr.top}, mBr{mr.right, mr.bottom};
        ScreenToClient(g_st.mixerDlgHwnd, &mTl);
        ScreenToClient(g_st.mixerDlgHwnd, &mBr);
        out.trLeft = static_cast<int>(mTl.x);
        out.trRight = static_cast<int>(mBr.x);
        return out;
    }

    if (GetMediaTrackInfo_Value) {
        const int mcpW = static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "I_MCPW")));
        if (mcpW > 8) {
            const int mcpScreenX = static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "I_MCPSCREENX")));
            const int mcpX = static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "I_MCPX")));
            int trLeft = out.workLeft + mcpX;
            if (mcpScreenX != 0 || mcpX == 0) {
                POINT sp{mcpScreenX, 0};
                ScreenToClient(g_st.mixerDlgHwnd, &sp);
                trLeft = static_cast<int>(sp.x);
            }
            const int trRight = trLeft + mcpW;
            out.trLeft = std::clamp(trLeft, out.workLeft, out.workRight);
            out.trRight = std::clamp(trRight, out.workLeft, out.workRight);
        }
    }
    return out;
}

int EstimateRightSideTracksWidthPx(MediaTrack* targetTrack) noexcept {
    if (!CountTracks || !GetTrack || !GetMediaTrackInfo_Value) return 0;
    const int n = CountTracks(0);
    const bool isMaster = (GetMasterTrack && targetTrack == GetMasterTrack(0));
    int startIdx = 0;
    if (!isMaster && targetTrack) {
        const int tn = static_cast<int>(std::lround(GetMediaTrackInfo_Value(targetTrack, "IP_TRACKNUMBER")));
        if (tn >= 1) startIdx = tn; // 1-based track number == 0-based index of next track
    }
    int sum = 0;
    for (int i = startIdx; i < n; ++i) {
        MediaTrack* t = GetTrack(0, i);
        if (!t) continue;
        if (GetMediaTrackInfo_Value(t, "B_SHOWINMIXER") < 0.5) continue;
        const int w = static_cast<int>(std::lround(GetMediaTrackInfo_Value(t, "I_MCPW")));
        if (w > 8) sum += w;
    }
    return sum;
}

void LayoutMixerDrawer() {
    if (!g_st.mixerDlgHwnd || !IsWindow(g_st.mixerDlgHwnd)) return;
    if (!g_st.drawerOpen) {
        const bool wasPushing = g_st.pushShiftActive;
        g_st.pushShiftActive = false;
        g_st.pushDrawerW = 0;
        g_st.mcpPushCapture = false;
        if (g_st.hwnd && IsWindow(g_st.hwnd)) {
            KillTimer(g_st.hwnd, kAnimTimerId);
            ShowWindow(g_st.hwnd, SW_HIDE);
        }
        g_st.animating = false;
        if (wasPushing && g_st.tracksDisplay && IsWindow(g_st.tracksDisplay)) {
            InvalidateRect(g_st.tracksDisplay, nullptr, FALSE);
        }
        return;
    }
    if (!IsWindowVisible(g_st.mixerDlgHwnd)) return;

    const TrackAnchorRect anc = ComputeTrackAnchorInMixer(g_st.track);
    if (!anc.valid) {
        g_st.pushShiftActive = false;
        g_st.pushDrawerW = 0;
        if (g_st.hwnd && IsWindow(g_st.hwnd)) ShowWindow(g_st.hwnd, SW_HIDE);
        return;
    }

    const double dpi = GetDpiScale(g_st.mixerDlgHwnd);
    const int workW = anc.workRight - anc.workLeft;
    const int minW = (std::min)(S(340.0, dpi), (std::max)(180, workW));
    const int rightAvail = anc.workRight - anc.trRight;
    const int leftAvail = anc.trLeft - anc.workLeft;

    // 优先紧贴目标轨右边缘向右推开后续轨；若该轨靠近调音台最右端空间不足则贴左缘翻转展开
    const bool expandRight = (rightAvail >= minW) || (rightAvail >= leftAvail);
    g_st.expandRight = expandRight;

    const int avail = expandRight ? (anc.workRight - anc.trRight) : (anc.trLeft - anc.workLeft);
    const int rightTracksW = expandRight ? EstimateRightSideTracksWidthPx(g_st.track) : 0;
    // 默认宽度智能为右侧被推挤轨道留出清晰展示空间（可拖外缘抓手自由拉宽/拉窄，双击抓手恢复智能默认宽）
    const int smartReserve = (rightTracksW > 0)
                                 ? (std::min)(static_cast<int>(workW * 0.38), (std::max)(S(220.0, dpi), rightTracksW + S(48.0, dpi)))
                                 : 0;
    const int defaultAutoW = (rightTracksW > 0)
                                 ? std::clamp((std::min)(avail - smartReserve, S(1080.0, dpi)), minW, (std::max)(minW, avail))
                                 : (std::max)(minW, avail);
    const int maxW = (std::max)(minW, avail);
    const int targetW = (g_st.customWidth && g_st.drawerWidthDip > 0)
                            ? std::clamp(S(g_st.drawerWidthDip, dpi), minW, maxW)
                            : defaultAutoW;

    int curW = targetW;
    if (g_st.animating) {
        const ULONGLONG elapsed = GetTickCount64() - g_st.animStartMs;
        if (elapsed >= kAnimDurationMs) {
            g_st.animating = false;
            if (g_st.hwnd && IsWindow(g_st.hwnd)) KillTimer(g_st.hwnd, kAnimTimerId);
        } else {
            const double p = static_cast<double>(elapsed) / static_cast<double>(kAnimDurationMs);
            const double eased = 1.0 - std::pow(1.0 - std::clamp(p, 0.0, 1.0), 3.0);
            curW = (std::max)(S(36.0, dpi), static_cast<int>(std::lround(targetW * eased)));
        }
    }

    int drawerX = expandRight ? anc.trRight : (anc.trLeft - curW);
    if (drawerX < anc.workLeft) {
        drawerX = anc.workLeft;
        curW = (std::min)(curW, anc.workRight - drawerX);
    }
    if (drawerX + curW > anc.workRight) {
        curW = (std::max)(40, anc.workRight - drawerX);
    }
    const int drawerH = (std::max)(80, anc.drawerBottom - anc.drawerTop);

    // 同步更新 REAPERMCPDisplay 右侧分屏推挤参数（仅当向右展开且抽屉右侧尚有显示空间时激活推挤）
    const int nextSplitX = std::clamp(drawerX - anc.workLeft, 0, workW);
    const bool nextPushActive = expandRight && (nextSplitX + curW < workW);
    const bool pushChanged = (nextPushActive != g_st.pushShiftActive) ||
                             (nextSplitX != g_st.pushSplitX) ||
                             (curW != g_st.pushDrawerW);
    g_st.pushShiftActive = nextPushActive;
    g_st.pushSplitX = nextSplitX;
    g_st.pushDrawerW = nextPushActive ? curW : 0;

    g_st.lastAnchorX = expandRight ? anc.trRight : anc.trLeft;
    g_st.lastAnchorTop = anc.drawerTop;
    g_st.lastAnchorH = drawerH;

    if (g_st.hwnd && IsWindow(g_st.hwnd)) {
        SetWindowPos(g_st.hwnd, HWND_TOP, drawerX, anc.drawerTop, curW, drawerH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(g_st.hwnd, nullptr, FALSE);
    }
    if (pushChanged && g_st.tracksDisplay && IsWindow(g_st.tracksDisplay)) {
        InvalidateRect(g_st.tracksDisplay, nullptr, FALSE);
    }
}

bool HandleMcpDoubleClick(HWND dispHwnd, int mx, int my) {
    if (!g_modEnabled.load(std::memory_order_acquire)) return false;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) return false; // Alt+双击保留给原生重命名
    if (!GetThingFromPoint) return false;

    int lookupX = mx;
    if (IsPushShiftActive() && dispHwnd == g_st.tracksDisplay &&
        mx >= g_st.pushSplitX + g_st.pushDrawerW) {
        lookupX = mx - g_st.pushDrawerW;
    }

    POINT sp{lookupX, my};
    ClientToScreen(dispHwnd, &sp);
    char info[128]{};
    MediaTrack* tr = GetThingFromPoint(sp.x, sp.y, info, sizeof(info));
    if (!tr || !IsMcpTriggerRegion(info)) return false;

    if (g_st.drawerOpen && g_st.track == tr) {
        CloseDrawer(true);
    } else {
        OpenDrawer(tr, -1);
    }
    return true;
}

LRESULT CALLBACK McpDisplaySubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR refData) {
    const bool isMaster = (refData != 0);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, McpDisplaySubclassProc, subclassId);
        if (g_st.tracksDisplay == hwnd) {
            g_st.tracksDisplay = nullptr;
            g_st.tracksSubclassed = false;
            g_st.pushShiftActive = false;
            g_st.pushDrawerW = 0;
            g_st.mcpPushCapture = false;
            ReleaseMcpBackBuffer();
        }
        if (g_st.masterDisplay == hwnd) {
            g_st.masterDisplay = nullptr;
            g_st.masterSubclassed = false;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    const bool shiftThis = (!isMaster && hwnd == g_st.tracksDisplay && IsPushShiftActive());

    // 1. 分屏移位绘制：把 splitX 右侧所有轨道推挤到 [splitX + drawerW, clientW) 全高展示
    if (shiftThis && msg == WM_ERASEBKGND) {
        return 1;
    }
    if (shiftThis && msg == WM_PAINT && !t_mcpPaint.active) {
        RECT crc{};
        GetClientRect(hwnd, &crc);
        const int cw = static_cast<int>(crc.right - crc.left);
        const int ch = static_cast<int>(crc.bottom - crc.top);
        if (cw > 0 && ch > 0 && EnsureMcpBackBuffer(hwnd, cw, ch)) {
            const auto& pal = rmf::theme::CurrentPalette();
            HBRUSH bgBr = CreateSolidBrush(RGB(pal.panelBg.r, pal.panelBg.g, pal.panelBg.b));
            RECT full{0, 0, cw, ch};
            FillRect(g_st.mcpBackDc, &full, bgBr);
            DeleteObject(bgBr);

            t_mcpPaint = {true, false, hwnd, nullptr, g_st.pushSplitX, g_st.pushDrawerW, cw, ch};
            const LRESULT pr = DefSubclassProc(hwnd, msg, wParam, lParam);
            t_mcpPaint.active = false;
            t_mcpPaint.hookedBegin = false;
            t_mcpPaint.targetHwnd = nullptr;
            t_mcpPaint.realScreenDc = nullptr;
            return pr;
        }
    }

    // 2. 手势 B：双击 MCP 轨道名称区或轨道空白区紧贴该轨滑出/收起抽屉（兼容被推挤的右侧轨道）
    if (msg == WM_LBUTTONDBLCLK) {
        if (HandleMcpDoubleClick(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam))) {
            return 0;
        }
    } else if (msg == WM_LBUTTONDOWN) {
        if ((GetClassLongPtrW(hwnd, GCL_STYLE) & CS_DBLCLKS) == 0) {
            const ULONGLONG now = GetTickCount64();
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const bool sameSpot = (g_st.lastMcpClickHwnd == hwnd) &&
                                  (now - g_st.lastMcpClickMs <= GetDoubleClickTime()) &&
                                  (std::abs(mx - g_st.lastMcpClickPt.x) <= GetSystemMetrics(SM_CXDOUBLECLK)) &&
                                  (std::abs(my - g_st.lastMcpClickPt.y) <= GetSystemMetrics(SM_CYDOUBLECLK));
            if (sameSpot) {
                g_st.lastMcpClickMs = 0;
                if (HandleMcpDoubleClick(hwnd, mx, my)) {
                    return 0;
                }
            } else {
                g_st.lastMcpClickMs = now;
                g_st.lastMcpClickPt = {mx, my};
                g_st.lastMcpClickHwnd = hwnd;
            }
        }
    }

    // 3. 右侧推挤轨道鼠标与光标坐标透明重映射（推子/声像/静音/独奏/FX 槽/右键菜单 100% 原生交互）
    if (shiftThis) {
        if (msg == WM_CAPTURECHANGED) {
            g_st.mcpPushCapture = false;
        } else if (msg == WM_MOUSEMOVE || msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ||
                   msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP ||
                   msg == WM_RBUTTONDBLCLK || msg == WM_MBUTTONDOWN || msg == WM_MBUTTONUP ||
                   msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) {
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const bool isBtnDown = (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN ||
                                    msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN ||
                                    msg == WM_LBUTTONDBLCLK || msg == WM_RBUTTONDBLCLK);
            const bool isBtnUp = (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP ||
                                  msg == WM_MBUTTONUP || msg == WM_XBUTTONUP);
            const int pushedStart = g_st.pushSplitX + g_st.pushDrawerW;
            if (isBtnDown) {
                g_st.mcpPushCapture = (mx >= pushedStart);
            }
            const bool inPushed = g_st.mcpPushCapture || (mx >= pushedStart);
            if (isBtnUp) {
                g_st.mcpPushCapture = false;
            }
            if (inPushed) {
                const LPARAM shiftedLp = MAKELPARAM(mx - g_st.pushDrawerW, my);
                // 右键抬起可能触发 TrackPopupMenu，保留真实光标位置避免菜单偏移，其余鼠标消息同步偏移 GetCursorPos
                const int cursorShift = (msg == WM_RBUTTONUP) ? 0 : -g_st.pushDrawerW;
                ScopedCursorShiftX cs(cursorShift);
                const LRESULT mr = DefSubclassProc(hwnd, msg, wParam, shiftedLp);
                if (isBtnDown || isBtnUp) {
                    if (isBtnUp) QueueDrawerSync();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return mr;
            }
        } else if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            POINT cl = pt;
            ScreenToClient(hwnd, &cl);
            if (cl.x >= g_st.pushSplitX + g_st.pushDrawerW) {
                const LPARAM shiftedLp = MAKELPARAM(pt.x - g_st.pushDrawerW, pt.y);
                ScopedCursorShiftX cs(-g_st.pushDrawerW);
                const LRESULT wr = DefSubclassProc(hwnd, msg, wParam, shiftedLp);
                LayoutMixerDrawer();
                return wr;
            }
        } else if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (pt.x >= g_st.pushSplitX + g_st.pushDrawerW) {
                ScopedCursorShiftX cs(-g_st.pushDrawerW);
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }
        }
    }

    const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    // 调音台横向滚动或尺寸变更后立即重新对齐目标轨道右缘与推挤视口
    if (msg == WM_WINDOWPOSCHANGED && GetParent(hwnd) != g_st.mixerDlgHwnd) QueueMixerAttach(hwnd);
    if (g_st.drawerOpen && (msg == WM_HSCROLL || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL ||
                            msg == WM_SIZE || msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED)) {
        LayoutMixerDrawer();
    }
    return res;
}

LRESULT CALLBACK MixerDlgSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, MixerDlgSubclassProc, subclassId);
        g_st.mixerDlgSubclassed = false;
        if (g_st.mixerDlgHwnd == hwnd) {
            DetachMixerSubclasses(false);
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    if (msg == WM_SHOWWINDOW) QueueMixerAttach();
    if ((msg == WM_SIZE && wParam != SIZE_MINIMIZED) || msg == WM_DPICHANGED ||
        msg == WM_HSCROLL || msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) {
        if (g_st.drawerOpen && g_st.mixerDlgHwnd == hwnd) {
            LayoutMixerDrawer();
        }
    }
    return res;
}

void DetachMixerSubclasses(bool restoreMixer) {
    StopMeters();
    ReaperBridge::RemoveTimerCallback(g_st.syncTask);
    g_st.syncTask = 0;
    HWND dlg = g_st.mixerDlgHwnd;
    if (g_st.tracksDisplay && IsWindow(g_st.tracksDisplay) && g_st.tracksSubclassed) {
        RemoveWindowSubclass(g_st.tracksDisplay, McpDisplaySubclassProc, kMcpDisplaySubclassId);
    }
    if (g_st.masterDisplay && IsWindow(g_st.masterDisplay) && g_st.masterSubclassed) {
        RemoveWindowSubclass(g_st.masterDisplay, McpDisplaySubclassProc, kMcpDisplaySubclassId);
    }
    if (dlg && IsWindow(dlg) && g_st.mixerDlgSubclassed) {
        RemoveWindowSubclass(dlg, MixerDlgSubclassProc, kMixerDlgSubclassId);
    }
    if (g_st.hwnd && IsWindow(g_st.hwnd)) {
        DestroyWindow(g_st.hwnd);
    }
    g_st.hwnd = nullptr;
    g_st.tracksDisplay = nullptr;
    g_st.masterDisplay = nullptr;
    g_st.mixerDlgHwnd = nullptr;
    g_st.tracksSubclassed = false;
    g_st.masterSubclassed = false;
    g_st.mixerDlgSubclassed = false;
    g_st.drawerOpen = false;
    g_st.pushShiftActive = false;
    g_st.pushDrawerW = 0;
    g_st.mcpPushCapture = false;
    g_st.resizingSplitter = false;
    ReleaseMcpBackBuffer();

    if (restoreMixer && dlg && IsWindow(dlg)) {
        RECT r{};
        if (GetClientRect(dlg, &r) && (r.right - r.left) > 40) {
            SendMessageW(dlg, WM_SIZE, SIZE_RESTORED, MAKELPARAM(r.right - r.left, r.bottom - r.top));
        }
    }
}

bool EnsureMixerAttached(HWND display = nullptr) {
    const MixerHandles mh = FindMixerHandles(display ? display : g_st.tracksDisplay);
    if (!mh.mixerDlg || !mh.tracksDisp) return false;

    if (g_st.mixerDlgHwnd != mh.mixerDlg) {
        const bool reparented = g_st.drawerOpen && g_st.tracksDisplay == mh.tracksDisp;
        DetachMixerSubclasses(true);
        if (reparented) {
            g_st.drawerOpen = true;
            g_st.animating = false;
            g_st.dragging = false;
        }
        g_st.mixerDlgHwnd = mh.mixerDlg;
        if (SetWindowSubclass(mh.mixerDlg, MixerDlgSubclassProc, kMixerDlgSubclassId, 0)) {
            g_st.mixerDlgSubclassed = true;
        }
    }
    if (g_st.tracksDisplay != mh.tracksDisp) {
        if (g_st.tracksDisplay && IsWindow(g_st.tracksDisplay) && g_st.tracksSubclassed) {
            RemoveWindowSubclass(g_st.tracksDisplay, McpDisplaySubclassProc, kMcpDisplaySubclassId);
        }
        g_st.tracksDisplay = mh.tracksDisp;
        // 启用 WS_CLIPSIBLINGS，防止 REAPERMCPDisplay 30Hz VU 刷新覆绘在顶层抽屉之上
        const LONG_PTR st = GetWindowLongPtrW(mh.tracksDisp, GWL_STYLE);
        if ((st & WS_CLIPSIBLINGS) == 0) {
            SetWindowLongPtrW(mh.tracksDisp, GWL_STYLE, st | WS_CLIPSIBLINGS);
        }
        g_st.tracksSubclassed = SetWindowSubclass(mh.tracksDisp, McpDisplaySubclassProc, kMcpDisplaySubclassId, 0) != FALSE;
    }
    if (mh.masterDisp && g_st.masterDisplay != mh.masterDisp) {
        if (g_st.masterDisplay && IsWindow(g_st.masterDisplay) && g_st.masterSubclassed) {
            RemoveWindowSubclass(g_st.masterDisplay, McpDisplaySubclassProc, kMcpDisplaySubclassId);
        }
        g_st.masterDisplay = mh.masterDisp;
        const LONG_PTR st = GetWindowLongPtrW(mh.masterDisp, GWL_STYLE);
        if ((st & WS_CLIPSIBLINGS) == 0) {
            SetWindowLongPtrW(mh.masterDisp, GWL_STYLE, st | WS_CLIPSIBLINGS);
        }
        g_st.masterSubclassed = SetWindowSubclass(mh.masterDisp, McpDisplaySubclassProc, kMcpDisplaySubclassId, 1) != FALSE;
    }

    EnsureWindowClass();
    if (!g_st.hwnd || !IsWindow(g_st.hwnd)) {
        g_st.hwnd = CreateWindowExW(
            0,
            kWndClass,
            L"通道效果链 & 拆分器",
            WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, 600, 300,
            g_st.mixerDlgHwnd,
            nullptr,
            ReaperBridge::SelfInstance(),
            nullptr);
    }
    return g_st.hwnd != nullptr;
}

void ShowAttachedDrawer(MediaTrack* targetTrack, int forceTab) {
    if (forceTab >= 0) {
        g_st.tab = static_cast<ViewTab>(std::clamp(forceTab, 0, 1));
    }
    g_st.pendingOpen = false;
    g_st.pendingOpenTrack = nullptr;
    g_st.pendingOpenTab = -1;

    const bool wasClosed = !g_st.drawerOpen;
    MediaTrack* tr = targetTrack ? targetTrack : ResolveActiveTrack();
    if (tr) {
        g_st.track = tr;
        g_st.lastTrackPtr = nullptr; // 强制刷新轨名/轨色缓存
    }
    g_st.lastObservedSelectedTrack = ResolveActiveTrack();
    g_st.drawerOpen = true;

    if (wasClosed && g_st.hwnd && IsWindow(g_st.hwnd)) {
        g_st.animating = true;
        g_st.animStartMs = GetTickCount64();
        SetTimer(g_st.hwnd, kAnimTimerId, 16, nullptr);
    } else {
        g_st.animating = false;
    }
    LayoutMixerDrawer();
    QueueDrawerSync();
}

void OpenDrawer(MediaTrack* targetTrack, int forceTab) {
    const bool mixerVisible = (GetToggleCommandState && GetToggleCommandState(kCmdToggleMixer) == 1);
    if (!mixerVisible && Main_OnCommandEx) {
        Main_OnCommandEx(kCmdToggleMixer, 0, nullptr);
    }

    if (!EnsureMixerAttached() || !IsWindowVisible(g_st.mixerDlgHwnd)) {
        g_st.pendingOpen = true;
        g_st.pendingOpenTrack = targetTrack;
        g_st.pendingOpenTab = forceTab;
        return;
    }
    ShowAttachedDrawer(targetTrack, forceTab);
}

void CloseDrawer(bool restoreMixer) {
    StopMeters();
    ReaperBridge::RemoveTimerCallback(g_st.syncTask);
    g_st.syncTask = 0;
    g_st.pendingOpen = false;
    g_st.drawerOpen = false;
    g_st.animating = false;
    g_st.pushShiftActive = false;
    g_st.pushDrawerW = 0;
    g_st.mcpPushCapture = false;
    g_st.resizingSplitter = false;
    g_st.dragging = false;
    g_st.sendDragUndo.reset();
    g_st.hoverKind = HitKind::None;
    g_st.hoverA = -1;
    if (g_st.hwnd && IsWindow(g_st.hwnd)) {
        KillTimer(g_st.hwnd, kAnimTimerId);
        ShowWindow(g_st.hwnd, SW_HIDE);
    }
    if (restoreMixer && g_st.tracksDisplay && IsWindow(g_st.tracksDisplay)) {
        InvalidateRect(g_st.tracksDisplay, nullptr, FALSE);
    }
}

void ToggleDrawerAction(int forceTab = -1) {
    const bool mixerVisible = (GetToggleCommandState && GetToggleCommandState(kCmdToggleMixer) == 1);
    if (g_st.drawerOpen && mixerVisible && forceTab < 0) {
        CloseDrawer(true);
    } else {
        OpenDrawer(nullptr, forceTab);
    }
}

void QueueMixerAttach(HWND display) {
    if (!g_modEnabled.load()) return;
    if (display) g_st.pendingDisplay = display;
    if (g_st.attachTask) return;
    g_st.attachTask = ReaperBridge::ScheduleUiTask(1, [] {
        g_st.attachTask = 0;
        HWND hint = g_st.pendingDisplay;
        g_st.pendingDisplay = nullptr;
        if (!g_modEnabled.load() || !EnsureMixerAttached(hint)) return;
        if (!IsWindowVisible(g_st.mixerDlgHwnd)) {
            StopMeters();
            return;
        }
        if (g_st.pendingOpen) {
            MediaTrack* track = g_st.pendingOpenTrack;
            if (track && ValidatePtr2 && !ValidatePtr2(nullptr, track, "MediaTrack*")) track = nullptr;
            ShowAttachedDrawer(track, g_st.pendingOpenTab);
        } else if (g_st.drawerOpen) {
            SyncMixerDrawer();
            // 隐藏期间已停止表头采集，重绘后按实际可见表头重新订阅。
            if (g_st.hwnd && IsWindowVisible(g_st.hwnd)) InvalidateRect(g_st.hwnd, nullptr, FALSE);
        }
    });
}

void CancelMixerAttach() {
    ReaperBridge::RemoveTimerCallback(g_st.attachTask);
    g_st.attachTask = 0;
    g_st.pendingDisplay = nullptr;
    g_st.pendingOpen = false;
    g_st.pendingOpenTrack = nullptr;
}

void SyncMixerDrawer() {
    if (!g_modEnabled.load() || !g_st.drawerOpen || !g_st.hwnd || !IsWindow(g_st.hwnd) ||
        !g_st.mixerDlgHwnd || !IsWindowVisible(g_st.mixerDlgHwnd)) {
        StopMeters();
        return;
    }

    // 抽屉展开期间：在调音台底部轨号条或编排区切换选中轨道时自动平滑重新贴靠新轨道右缘
    const ProjectSnapshot snap = ProjectContext::Snapshot();
    MediaTrack* selTr = snap.selectedTrackCount > 0 ? snap.activeTrack : ResolveActiveTrack();
    bool trackSwitched = false;
    if (selTr && selTr != g_st.lastObservedSelectedTrack) {
        g_st.lastObservedSelectedTrack = selTr;
        g_st.track = selTr;
        trackSwitched = true;
    } else if (!g_st.track && selTr) {
        g_st.track = selTr;
        trackSwitched = true;
    }

    MediaTrack* tr = g_st.track;
    bool needRepaint = false;

    if (tr != g_st.lastTrackPtr) {
        if (g_st.dragging && g_st.dragHit.kind == HitKind::SendSlot) {
            g_st.dragging = false;
            g_st.sendDragUndo.reset();
            if (GetCapture() == g_st.hwnd) ReleaseCapture();
        }
        g_st.lastTrackPtr = tr;
        g_st.scrollX = 0;
        g_st.scrollY = 0;
        g_st.sendScrollOffset = 0;
        g_st.focusedFxIdx = -1;
        StopMeters();
        g_st.smoothedGrDb.clear();
        needRepaint = true;
        trackSwitched = true;
    }

    // 滚动和尺寸变化由子类窗口消息处理，这里补查宿主直接调整的锚点。
    if (!g_st.resizingSplitter && !g_st.animating) {
        const TrackAnchorRect anc = ComputeTrackAnchorInMixer(tr);
        if (anc.valid) {
            const int curAnchorX = g_st.expandRight ? anc.trRight : anc.trLeft;
            const int curAnchorH = anc.drawerBottom - anc.drawerTop;
            if (trackSwitched || !IsWindowVisible(g_st.hwnd) || curAnchorX != g_st.lastAnchorX ||
                anc.drawerTop != g_st.lastAnchorTop || curAnchorH != g_st.lastAnchorH) {
                LayoutMixerDrawer();
                needRepaint = true;
            }
        } else if (IsWindowVisible(g_st.hwnd)) {
            LayoutMixerDrawer();
        }
    }

    if (tr) {
        const bool shared = tr == snap.activeTrack;
        char nameBuf[128]{};
        int tNum = 0;
        if (GetMasterTrack && tr == GetMasterTrack(0)) {
            std::snprintf(nameBuf, sizeof(nameBuf), "Master");
            tNum = -1;
        } else {
            if (GetMediaTrackInfo_Value) {
                tNum = static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "IP_TRACKNUMBER")));
            }
            if (shared) std::snprintf(nameBuf, sizeof(nameBuf), "%s", snap.activeTrackName.c_str());
            else if (GetTrackName) GetTrackName(tr, nameBuf, sizeof(nameBuf));
        }
        const std::string nm = nameBuf[0] ? std::string(nameBuf) : ("Track " + std::to_string((std::max)(1, tNum)));
        if (nm != g_st.trackName || tNum != g_st.trackNumber) {
            g_st.trackName = nm;
            g_st.trackNumber = tNum;
            needRepaint = true;
        }
        const int colNative = shared ? snap.activeTrackColorNative : (GetTrackColor ? GetTrackColor(tr) : 0);
        const bool hasCol = (colNative != 0);
        uint32_t rgb = 0x5A88C8;
        if (hasCol) {
            const COLORREF cr = static_cast<COLORREF>(colNative & 0x00FFFFFF);
            rgb = (static_cast<uint32_t>(GetRValue(cr)) << 16) |
                  (static_cast<uint32_t>(GetGValue(cr)) << 8) |
                  static_cast<uint32_t>(GetBValue(cr));
        }
        if (rgb != g_st.trackRgb || hasCol != g_st.hasCustomTrackColor) {
            g_st.trackRgb = rgb;
            g_st.hasCustomTrackColor = hasCol;
            needRepaint = true;
        }

        const int fxCount = shared ? snap.activeTrackFxCount : (TrackFX_GetCount ? TrackFX_GetCount(tr) : 0);
        if (fxCount != g_st.lastFxCount) {
            g_st.lastFxCount = fxCount;
            needRepaint = true;
        }
    }

    if (snap.version != g_st.lastProjectVersion || snap.sendsVersion != g_st.lastSendsVersion) {
        g_st.lastProjectVersion = snap.version;
        g_st.lastSendsVersion = snap.sendsVersion;
        needRepaint = true;
    }

    if (needRepaint) {
        InvalidateRect(g_st.hwnd, nullptr, FALSE);
    }
}

class ChannelFxStripMod final : public IMod {
public:
    const char* Id() const noexcept override { return "channel-fx-strip"; }
    const char* DisplayName() const noexcept override { return "通道迷你效果链与拆分器"; }
    ModDomain Domain() const noexcept override { return ModDomain::Mixing; }
    int Priority() const noexcept override { return 37; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;

        // 预先确保无界面高性能 JSFX 分频/汇合脚本就绪
        EnsureSplitterJsfxInstalled();
        const int savedW = StateStore::GetInt("fxstrip_drawer_w_dip", 0, 2600, 0);
        g_st.customWidth = (savedW >= 320);
        g_st.drawerWidthDip = g_st.customWidth ? savedW : 0;
        g_st.showSendsCol = StateStore::GetBool("fxstrip_show_sends", true);

        if (CommandRegistry::Register(
                Domain(),
                "RMF_FXSTRIP_TOGGLE",
                "RMF：显示/隐藏通道迷你效果链",
                []() { ToggleDrawerAction(-1); },
                "🎛️  通道迷你效果链",
                "🎛️  效果链与拆分器",
                0,
                []() -> int {
                    const bool mixerOn = (GetToggleCommandState && GetToggleCommandState(kCmdToggleMixer) == 1);
                    return (g_st.drawerOpen && mixerOn) ? 1 : 0;
                }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_FXSTRIP_ROUTING",
                "RMF：打开拆分器路由视图",
                []() { OpenDrawer(nullptr, 1); },
                "🔀  拆分器路由视图",
                "🎛️  效果链与拆分器",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_FXSTRIP_INSERT_SPLITTER",
                "RMF：在选中轨插入原生拆分器",
                []() {
                    if (MediaTrack* tr = ResolveActiveTrack()) {
                        const int cIdx = InsertSplitterOnTrack(tr, SplitterMode::NormalParallel, 2);
                        if (cIdx >= 0) {
                            g_st.selectedSplitterFx = cIdx;
                            InvalidateProfileCache();
                            ProjectContext::RefreshNow();
                            OpenDrawer(tr, 1);
                        }
                    }
                },
                "➕  插入原生拆分器",
                "🎛️  效果链与拆分器",
                0) > 0) {
            ++actions;
        }

        ReaperBridge::AddContextGroup("Track control panel context", "🎛️  效果链与拆分器");
        ReaperBridge::AddContextGroup("Mixer context", "🎛️  效果链与拆分器");

        auto onContextInvalidated = [](const EventPayload&) { QueueDrawerSync(); };
        evTrack_ = EventBus::Subscribe("project.active_track_changed", onContextInvalidated);
        evFx_ = EventBus::Subscribe("project.track_fx_changed", [](const EventPayload&) {
            StopMeters();
            g_st.smoothedGrDb.clear();
            g_st.focusedFxIdx = -1;
            QueueDrawerSync();
        });
        evScroll_ = EventBus::Subscribe("project.mixer_scroll_changed", onContextInvalidated);
        evDisplay_ = EventBus::Subscribe("project.fx_display_changed", [](const EventPayload& ev) {
            if (ev.GetBool("profiles_changed")) InvalidateProfileCache();
            if (!g_st.drawerOpen) return;
            QueueDrawerSync();
            if (g_st.hwnd && IsWindowVisible(g_st.hwnd)) InvalidateRect(g_st.hwnd, nullptr, FALSE);
        });
        evSendValues_ = EventBus::Subscribe("project.send_values_changed", [](const EventPayload&) {
            // 抽屉可能固定在非活动轨道，其发送不在活动轨道快照中。
            if (g_st.drawerOpen && g_st.showSendsCol && g_st.hwnd && IsWindowVisible(g_st.hwnd) &&
                g_st.track != ProjectContext::Snapshot().activeTrack) InvalidateRect(g_st.hwnd, nullptr, FALSE);
        });
        evMidiEd_ = EventBus::Subscribe("midi_editor.changed", onContextInvalidated);
        evProject_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            const bool switched = ev.GetBool("project_switched");
            if (switched) InvalidateProfileCache();
            if (!g_st.drawerOpen && !g_st.pendingOpen) return;
            if (g_st.pendingOpenTrack && (switched || !ValidatePtr2(nullptr, g_st.pendingOpenTrack, "MediaTrack*")))
                g_st.pendingOpenTrack = nullptr;
            if (switched || (g_st.track && !ValidatePtr2(nullptr, g_st.track, "MediaTrack*"))) {
                StopMeters();
                g_st.lastObservedSelectedTrack = nullptr;
                g_st.lastTrackPtr = nullptr;
                g_st.track = ProjectContext::Snapshot().activeTrack;
                g_st.dragging = false;
                g_st.sendDragUndo.reset();
                if (g_st.hwnd && GetCapture() == g_st.hwnd) ReleaseCapture();
            }
            QueueDrawerSync();
        });
        evSends_ = EventBus::Subscribe("project.track_sends_changed", onContextInvalidated);
        windowToken_ = Win32DialogObserver::SubscribeVisibility([](HWND hwnd, const wchar_t* cls, WindowEventKind kind) {
            if (_wcsicmp(cls, L"REAPERMCPDisplay") == 0) {
                QueueMixerAttach(hwnd);
            } else if (kind != WindowEventKind::Created && g_st.tracksDisplay && IsChild(hwnd, g_st.tracksDisplay)) {
                QueueMixerAttach();
            }
        });
        QueueMixerAttach();

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "通道迷你效果链 & 拆分器",
            "",
            []() { OpenDrawer(nullptr, 0); },
            "展开抽屉",
        });

        // 注册稳定 OS Win32 API 链式 Hook，用于在抽屉滑出时将右侧后续轨道物理推挤展示并透明转发原生鼠标交互
        int hooks = 0;
        if (HMODULE u32 = GetModuleHandleW(L"user32.dll")) {
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(u32, "BeginPaint"))) {
                if (HookRegistry::RegisterHook(Id(), "user32!BeginPaint", fn, reinterpret_cast<void*>(&HookedBeginPaint),
                                               g_hookBeginPaint, HookPolicy::Chainable, false)) ++hooks;
            }
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(u32, "EndPaint"))) {
                if (HookRegistry::RegisterHook(Id(), "user32!EndPaint", fn, reinterpret_cast<void*>(&HookedEndPaint),
                                               g_hookEndPaint, HookPolicy::Chainable, false)) ++hooks;
            }
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(u32, "InvalidateRect"))) {
                if (HookRegistry::RegisterHook(Id(), "user32!InvalidateRect", fn, reinterpret_cast<void*>(&HookedInvalidateRect),
                                               g_hookInvalidateRect, HookPolicy::Chainable, false)) ++hooks;
            }
            if (void* fn = reinterpret_cast<void*>(GetProcAddress(u32, "GetCursorPos"))) {
                if (HookRegistry::RegisterHook(Id(), "user32!GetCursorPos", fn, reinterpret_cast<void*>(&HookedGetCursorPos),
                                               g_hookGetCursorPos, HookPolicy::Chainable, false)) ++hooks;
            }
            if (hooks > 0) {
                HookRegistry::EnableModHooksBatched(Id());
            }
        }

        res.status = ModHealthStatus::Active;
        res.installedHooks = hooks;
        res.registeredActions = actions;
        res.detail = "Mixer track-attached push-drawer Channel FX strip + double-click MCP trigger + Splitter engine active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_modEnabled.exchange(next, std::memory_order_acq_rel);
        g_st.tab = static_cast<ViewTab>(state.GetInt("fxstrip_tab", 0, 1, 0));
        if (prev != next) {
            HookRegistry::SetModHooksEnabled(Id(), next);
            if (next) {
                QueueMixerAttach();
            } else {
                CancelMixerAttach();
                DetachMixerSubclasses(true);
            }
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        g_st.sendDragUndo.reset();
        EventBus::Unsubscribe(evProject_);
        EventBus::Unsubscribe(evSends_);
        EventBus::Unsubscribe(evScroll_);
        EventBus::Unsubscribe(evDisplay_);
        EventBus::Unsubscribe(evSendValues_);
        if (evTrack_) { EventBus::Unsubscribe(evTrack_); evTrack_ = 0; }
        if (evFx_) { EventBus::Unsubscribe(evFx_); evFx_ = 0; }
        if (evMidiEd_) { EventBus::Unsubscribe(evMidiEd_); evMidiEd_ = 0; }
        Win32DialogObserver::Unsubscribe(windowToken_);
        CancelMixerAttach();
        g_st.pushShiftActive = false;
        g_st.pushDrawerW = 0;
        HookRegistry::DisableModHooks(Id(), false);
        DetachMixerSubclasses(!isProcessTerminating);
        ReleaseMcpBackBuffer();
        InvalidateProfileCache();
        if (!isProcessTerminating) {
            g_gdip.Shutdown();
        }
    }

private:
    Win32DialogObserver::Token windowToken_ = 0;
    EventBus::Token evProject_ = 0;
    EventBus::Token evSends_ = 0;
    EventBus::Token evScroll_ = 0;
    EventBus::Token evDisplay_ = 0;
    EventBus::Token evSendValues_ = 0;
    EventBus::Token evTrack_ = 0;
    EventBus::Token evFx_ = 0;
    EventBus::Token evMidiEd_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ChannelFxStripMod)
