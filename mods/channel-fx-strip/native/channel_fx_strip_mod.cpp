#include "fx_semantic_engine.h"
#include "fx_splitter_engine.h"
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
constexpr double kPi = 3.14159265358979323846;

enum class ViewTab : uint8_t {
    MiniChain = 0, // 图 2：横向迷你图形化效果链
    Routing = 1,   // 图 3：原生拆分器与路由拓扑图
};

enum class HitKind : uint8_t {
    None = 0,
    TabMini,
    TabRouting,
    BtnAddFx,
    BtnAddSplitter,
    BtnAddSend,
    BtnClose,
    TopChip,
    StripMute,
    StripSolo,
    StripRec,
    StripPan,
    StripVol,
    SendSlot,
    CardBypass,
    CardTitle,
    CardPrevPreset,
    CardNextPreset,
    CardOpenSplitter,
    CardKnob,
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

struct StripState {
    HWND hwnd = nullptr;
    // F3 调音台内嵌右侧抽屉状态（零多余 Docker 标签，随 F3 一同隐藏/显示）
    HWND mixerDlgHwnd = nullptr;
    HWND tracksDisplay = nullptr;
    HWND masterDisplay = nullptr;
    bool mixerDlgSubclassed = false;
    bool tracksSubclassed = false;
    bool masterSubclassed = false;
    bool drawerOpen = false;
    bool inRelayout = false;
    int drawerWidthDip = 920;
    bool pendingOpen = false;
    MediaTrack* pendingOpenTrack = nullptr;
    int pendingOpenTab = -1;

    // 左侧分隔条拖拽与关闭按钮悬停
    bool resizingSplitter = false;
    int splitStartScreenX = 0;
    int splitStartWidthPx = 0;
    bool hoverClose = false;

    // 手动双击兜底状态（仅在窗口类未带 CS_DBLCLKS 时启用）
    ULONGLONG lastMcpClickMs = 0;
    POINT lastMcpClickPt{0, 0};
    HWND lastMcpClickHwnd = nullptr;
    ULONGLONG lastMixerScanMs = 0;

    ViewTab tab = ViewTab::MiniChain;

    MediaTrack* track = nullptr;
    MediaTrack* lastObservedSelectedTrack = nullptr;
    std::string trackName;
    uint32_t trackRgb = 0x5A88C8;
    int selectedSplitterFx = -1;

    // 滚动状态
    int scrollX = 0;
    int maxScrollX = 0;
    int scrollY = 0;
    int maxScrollY = 0;

    // 实时电平平滑（避免抖动）
    double meterL = 0.0;
    double meterR = 0.0;
    std::unordered_map<int, double> smoothedGrDb;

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

    // 脏标记/节流
    int lastProjectState = -1;
    uint64_t lastSendsVersion = 0;
    MediaTrack* lastTrackPtr = nullptr;
    int lastFxCount = -1;
    int sendScrollOffset = 0;
};

StripState g_st;
std::atomic<bool> g_modEnabled{true};

// 前向声明
void LayoutMixerDrawer();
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

// 绘制 REAPER 7 原生扁平环状旋钮（中性暗灰圆盘 + 细腻 1px 描边 + 清晰指针与单像素进度弧）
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
    const float arcR = r + static_cast<float>(2.8 * dpi);

    // 顶部参数短名
    Gdiplus::SolidBrush lblBr(PalCol(pal.textSecondary));
    DrawTextUtf8(g, topLabel, labelFont,
                 Gdiplus::RectF(cx - r * 1.95f, cy - r - static_cast<float>(18.5 * dpi), r * 3.9f, static_cast<float>(14.0 * dpi)),
                 lblBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentFar);

    // 背景轨道弧（270°）
    Gdiplus::Pen trackPen(PalCol(pal.border), static_cast<float>(1.8 * dpi));
    trackPen.SetStartCap(Gdiplus::LineCapFlat);
    trackPen.SetEndCap(Gdiplus::LineCapFlat);
    g.DrawArc(&trackPen, cx - arcR, cy - arcR, arcR * 2.0f, arcR * 2.0f, 135.0f, 270.0f);

    // 数值高亮弧（克制融入主题）
    const float sweep = static_cast<float>(normVal * 270.0);
    if (sweep > 1.0f) {
        const auto mixed = rmf::theme::MixRgb(rmf::theme::FromRgb24(accentRgb), pal.accent, 0.45f);
        Gdiplus::Pen valPen(PalCol(mixed), static_cast<float>(2.0 * dpi));
        valPen.SetStartCap(Gdiplus::LineCapFlat);
        valPen.SetEndCap(Gdiplus::LineCapFlat);
        g.DrawArc(&valPen, cx - arcR, cy - arcR, arcR * 2.0f, arcR * 2.0f, 135.0f, sweep);
    }

    // 扁平原生旋钮本体（零浮夸塑料渐变）
    Gdiplus::SolidBrush capBr(PalCol(pal.btnBg));
    g.FillEllipse(&capBr, cx - r, cy - r, r * 2.0f, r * 2.0f);
    Gdiplus::Pen rimPen(PalCol(rmf::theme::AdjustLuma(pal.wellBg, -6)), static_cast<float>(1.1 * dpi));
    g.DrawEllipse(&rimPen, cx - r, cy - r, r * 2.0f, r * 2.0f);

    // 清晰单线指针
    const double angleRad = (135.0 + normVal * 270.0) * (kPi / 180.0);
    const float px0 = cx + static_cast<float>(std::cos(angleRad)) * (r * 0.22f);
    const float py0 = cy + static_cast<float>(std::sin(angleRad)) * (r * 0.22f);
    const float px1 = cx + static_cast<float>(std::cos(angleRad)) * (r * 0.86f);
    const float py1 = cy + static_cast<float>(std::sin(angleRad)) * (r * 0.86f);
    Gdiplus::Pen ptrPen(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
    g.DrawLine(&ptrPen, px0, py0, px1, py1);

    // 底部读数
    Gdiplus::SolidBrush valBr(PalCol(pal.textPrimary));
    DrawTextUtf8(g, botValue, valFont,
                 Gdiplus::RectF(cx - r * 2.0f, cy + r + static_cast<float>(4.5 * dpi), r * 4.0f, static_cast<float>(14.0 * dpi)),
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
    Gdiplus::SolidBrush bgBr(PalCol(pal.wellBg));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), borderPen);

    // 频率网格与 dB 网格
    Gdiplus::Pen gridPen(PalCol(pal.borderSubtle), 1.0f);
    Gdiplus::Pen zeroPen(PalCol(pal.border), 1.0f);
    static constexpr double kGridFreqs[6] = {50, 100, 250, 1000, 4000, 10000};
    for (double gf : kGridFreqs) {
        const float tx = static_cast<float>((std::log10(gf) - std::log10(20.0)) / (std::log10(20000.0) - std::log10(20.0)));
        const float x = plot.X + tx * plot.Width;
        g.DrawLine(&gridPen, x, plot.Y + 2, x, plot.Y + plot.Height - 2);
    }
    const float midY = plot.Y + plot.Height * 0.5f;
    g.DrawLine(&zeroPen, plot.X + 2, midY, plot.X + plot.Width - 2, midY);
    g.DrawLine(&gridPen, plot.X + 2, plot.Y + plot.Height * 0.25f, plot.X + plot.Width - 2, plot.Y + plot.Height * 0.25f);
    g.DrawLine(&gridPen, plot.X + 2, plot.Y + plot.Height * 0.75f, plot.X + plot.Width - 2, plot.Y + plot.Height * 0.75f);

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

        Gdiplus::SolidBrush fillBr(PalCol(pal.accent, 38));
        g.FillPath(&fillBr, &fillPath);

        Gdiplus::Pen curvePen(PalCol(pal.textPrimary), static_cast<float>(1.5 * dpi));
        g.DrawLines(&curvePen, curvePts.data(), static_cast<INT>(curvePts.size()));
    }

    // 彩色可拖拽频段节点（拖节点改 Freq/Gain，滚轮改 Q）
    const float nodeR = static_cast<float>(4.4 * dpi);
    for (const auto& lb : live) {
        const double tx = (std::log10(lb.freqHz) - std::log10(20.0)) / (std::log10(20000.0) - std::log10(20.0));
        const float nx = plot.X + static_cast<float>(std::clamp(tx, 0.02, 0.98)) * plot.Width;
        const float ny = std::clamp(midY - static_cast<float>(lb.gainDb / kMaxDispDb) * (plot.Height * 0.46f),
                                    plot.Y + nodeR + 1, plot.Y + plot.Height - nodeR - 1);

        Gdiplus::SolidBrush glowBr(RgbCol(lb.color, 55));
        g.FillEllipse(&glowBr, nx - nodeR * 1.6f, ny - nodeR * 1.6f, nodeR * 3.2f, nodeR * 3.2f);
        Gdiplus::SolidBrush dotBr(RgbCol(lb.color));
        g.FillEllipse(&dotBr, nx - nodeR, ny - nodeR, nodeR * 2.0f, nodeR * 2.0f);
        Gdiplus::Pen ringPen(RgbCol(0xFFFFFF, 210), 1.0f);
        g.DrawEllipse(&ringPen, nx - nodeR, ny - nodeR, nodeR * 2.0f, nodeR * 2.0f);

        PushHit(MakeRect(nx - nodeR * 2.4f, ny - nodeR * 2.4f, nodeR * 4.8f, nodeR * 4.8f),
                HitKind::CardEqNode, fxIdx, lb.bandVecIdx, lb.freqParam, static_cast<double>(lb.gainParam));
    }

    // 底部极简频标
    Gdiplus::SolidBrush lblBr(RgbCol(0x6D7787));
    DrawTextUtf8(g, "100", tinyFont, Gdiplus::RectF(plot.X + plot.Width * 0.20f, plot.Y + plot.Height - static_cast<float>(12 * dpi), static_cast<float>(28 * dpi), static_cast<float>(11 * dpi)), lblBr);
    DrawTextUtf8(g, "1k", tinyFont, Gdiplus::RectF(plot.X + plot.Width * 0.53f, plot.Y + plot.Height - static_cast<float>(12 * dpi), static_cast<float>(24 * dpi), static_cast<float>(11 * dpi)), lblBr);
    DrawTextUtf8(g, "10k", tinyFont, Gdiplus::RectF(plot.X + plot.Width * 0.85f, plot.Y + plot.Height - static_cast<float>(12 * dpi), static_cast<float>(28 * dpi), static_cast<float>(11 * dpi)), lblBr);
}

void DrawDynamicsGraph(Gdiplus::Graphics& g,
                       const Gdiplus::RectF& plot,
                       MediaTrack* track,
                       int fxIdx,
                       const FxSemanticProfile& prof,
                       double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    Gdiplus::SolidBrush bgBr(PalCol(pal.wellBg));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), borderPen);

    const float grBarW = static_cast<float>(9.0 * dpi);
    const Gdiplus::RectF curveRc(plot.X + 4, plot.Y + 4, plot.Width - grBarW - 10, plot.Height - 8);

    // 4x4 网格 + 1:1 参考对角线
    Gdiplus::Pen gridPen(PalCol(pal.borderSubtle), 1.0f);
    for (int i = 1; i < 4; ++i) {
        const float gx = curveRc.X + curveRc.Width * (i * 0.25f);
        const float gy = curveRc.Y + curveRc.Height * (i * 0.25f);
        g.DrawLine(&gridPen, gx, curveRc.Y, gx, curveRc.Y + curveRc.Height);
        g.DrawLine(&gridPen, curveRc.X, gy, curveRc.X + curveRc.Width, gy);
    }
    Gdiplus::Pen refPen(PalCol(pal.border), 1.0f);
    refPen.SetDashStyle(Gdiplus::DashStyleDash);
    g.DrawLine(&refPen, curveRc.X, curveRc.Y + curveRc.Height, curveRc.X + curveRc.Width, curveRc.Y);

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
    Gdiplus::Pen curvePen(RgbCol(CategoryAccentRgb(prof.category)), static_cast<float>(2.0 * dpi));
    g.DrawLines(&curvePen, pts.data(), static_cast<INT>(pts.size()));

    // 拐点圆球 + 注册整块动态曲线画布直接拖拽（横拖调 Threshold/Gain，纵拖调 Ratio/Ceiling）
    const float kx = dbToX(threshDb);
    const float ky = dbToY(isLimiter ? (limiterUsesPositiveGain ? ceilingDb : (std::min)(threshDb, ceilingDb)) : threshDb);
    const float kr = static_cast<float>(4.0 * dpi);
    Gdiplus::SolidBrush kBr(PalCol(pal.accent));
    g.FillEllipse(&kBr, kx - kr, ky - kr, kr * 2.0f, kr * 2.0f);

    const int dynXParam = prof.idxThresh;
    const int dynYParam = (prof.category == FxCategory::Limiter) ? prof.idxCeiling : prof.idxRatio;
    if (dynXParam >= 0 || dynYParam >= 0) {
        PushHit(MakeRect(curveRc.X, curveRc.Y, curveRc.Width, curveRc.Height),
                HitKind::CardDynKnee, fxIdx, dynXParam, dynYParam);
    }

    // 右侧实时 GR（增益衰减）表
    const float gx = plot.X + plot.Width - grBarW - 3.0f;
    const float gy = plot.Y + 4.0f;
    const float gh = plot.Height - 8.0f;
    Gdiplus::SolidBrush grBg(RgbCol(0x1E232B));
    g.FillRectangle(&grBg, gx, gy, grBarW, gh);

    const double grDb = g_st.smoothedGrDb.count(fxIdx) ? g_st.smoothedGrDb[fxIdx] : 0.0;
    const double grNorm = std::clamp(-grDb / 24.0, 0.0, 1.0);
    if (grNorm > 0.005) {
        const float fillH = static_cast<float>(grNorm) * gh;
        Gdiplus::SolidBrush grFill(RgbCol(prof.category == FxCategory::Limiter ? 0xFF645C : 0x4EA6FF));
        g.FillRectangle(&grFill, gx + 1.0f, gy, grBarW - 2.0f, fillH);
    }
}

void DrawSpaceEnvelopeGraph(Gdiplus::Graphics& g,
                            const Gdiplus::RectF& plot,
                            MediaTrack* track,
                            int fxIdx,
                            const FxSemanticProfile& prof,
                            double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    Gdiplus::SolidBrush bgBr(PalCol(pal.wellBg));
    FillRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), bgBr);
    Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, plot.X, plot.Y, plot.Width, plot.Height, static_cast<float>(2.0 * dpi), borderPen);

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

void DrawLeftChannelStrip(Gdiplus::Graphics& g,
                          const Gdiplus::RectF& rc,
                          MediaTrack* track,
                          const Gdiplus::Font& titleFont,
                          const Gdiplus::Font& smallFont,
                          double dpi) {
    const auto& pal = rmf::theme::CurrentPalette();
    Gdiplus::SolidBrush bgBr(PalCol(pal.panelBg));
    g.FillRectangle(&bgBr, rc);
    Gdiplus::Pen divPen(PalCol(pal.border), 1.0f);
    g.DrawLine(&divPen, rc.X + rc.Width - 1, rc.Y, rc.X + rc.Width - 1, rc.Y + rc.Height);

    if (!track) return;

    const float pad = static_cast<float>(6.0 * dpi);
    float y = rc.Y + pad + static_cast<float>(2.0 * dpi);

    // 轨色顶部细条（对齐 MCP 轨道色带）
    Gdiplus::SolidBrush colBar(RgbCol(g_st.trackRgb));
    g.FillRectangle(&colBar, rc.X, rc.Y, rc.Width - 1, static_cast<float>(3.0 * dpi));

    // M / S / R 三个 REAPER 原生 2px 扁平方形按键
    const bool muted = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(track, "B_MUTE") > 0.5;
    const bool solo = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(track, "I_SOLO") > 0.5;
    const bool rec = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(track, "I_RECARM") > 0.5;
    const float gap = static_cast<float>(3.0 * dpi);
    const float btnW = (rc.Width - pad * 2 - gap * 2.0f) / 3.0f;
    const float btnH = static_cast<float>(20.0 * dpi);

    auto drawToggle = [&](float bx, const char* lbl, bool on, rmf::theme::ColorRgb onCol, HitKind hk) {
        Gdiplus::SolidBrush br(PalCol(on ? onCol : pal.btnBg));
        FillRoundRect(g, bx, y, btnW, btnH, static_cast<float>(2.0 * dpi), br);
        Gdiplus::Pen edge(PalCol(on ? rmf::theme::AdjustLuma(onCol, 28) : pal.border), 1.0f);
        DrawRoundRect(g, bx, y, btnW, btnH, static_cast<float>(2.0 * dpi), edge);
        Gdiplus::SolidBrush txtBr(on ? Gdiplus::Color(255, 245, 245, 245) : PalCol(pal.textSecondary));
        DrawTextUtf8(g, lbl, smallFont, Gdiplus::RectF(bx, y, btnW, btnH), txtBr,
                     Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        PushHit(MakeRect(bx, y, btnW, btnH), hk);
    };
    drawToggle(rc.X + pad, "M", muted, pal.muteRed, HitKind::StripMute);
    drawToggle(rc.X + pad + btnW + gap, "S", solo, pal.soloYellow, HitKind::StripSolo);
    drawToggle(rc.X + pad + (btnW + gap) * 2.0f, "R", rec, pal.recRed, HitKind::StripRec);
    y += btnH + static_cast<float>(6.0 * dpi);

    // 声像平衡槽（原生凹槽 + 中心刻线）
    const double pan = GetMediaTrackInfo_Value ? std::clamp(GetMediaTrackInfo_Value(track, "D_PAN"), -1.0, 1.0) : 0.0;
    const float panH = static_cast<float>(14.0 * dpi);
    const Gdiplus::RectF panRc(rc.X + pad, y, rc.Width - pad * 2, panH);
    Gdiplus::SolidBrush panBg(PalCol(pal.wellBg));
    FillRoundRect(g, panRc.X, panRc.Y, panRc.Width, panRc.Height, static_cast<float>(2.0 * dpi), panBg);
    Gdiplus::Pen panEdge(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, panRc.X, panRc.Y, panRc.Width, panRc.Height, static_cast<float>(2.0 * dpi), panEdge);
    const float panCenter = panRc.X + panRc.Width * 0.5f;
    const float panPos = panCenter + static_cast<float>(pan) * (panRc.Width * 0.45f);
    Gdiplus::SolidBrush panFill(PalCol(pal.accent, 110));
    g.FillRectangle(&panFill, (std::min)(panCenter, panPos), panRc.Y + 2, std::fabs(panPos - panCenter), panRc.Height - 4);
    Gdiplus::Pen panPtr(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
    g.DrawLine(&panPtr, panPos, panRc.Y + 1, panPos, panRc.Y + panRc.Height - 1);
    PushHit(MakeRect(panRc.X, panRc.Y, panRc.Width, panRc.Height), HitKind::StripPan, 0, 0, 0, pan);
    y += panH + static_cast<float>(6.0 * dpi);

    // 立体声实时 VU 表（直用主题色）+ 原生矩形推子
    const float dbLblH = static_cast<float>(17.0 * dpi);
    const float faderAreaH = (std::max)(40.0f, rc.Y + rc.Height - y - dbLblH - pad - 2.0f);
    const float meterW = static_cast<float>(6.5 * dpi);
    const float meterGap = static_cast<float>(2.5 * dpi);
    const float meterX = rc.X + pad + static_cast<float>(5.0 * dpi);

    auto drawMeterBar = [&](float mx, double linPeak) {
        Gdiplus::SolidBrush mBg(PalCol(pal.wellBg));
        g.FillRectangle(&mBg, mx, y, meterW, faderAreaH);
        const double db = std::clamp(VolLinearToDb(linPeak), -60.0, 6.0);
        const float norm = static_cast<float>((db + 60.0) / 66.0);
        if (norm > 0.005f) {
            const float fillH = norm * faderAreaH;
            const auto col = (db > -0.2) ? pal.vuHigh : ((db > -9.0) ? pal.vuMid : pal.vuLow);
            Gdiplus::SolidBrush mFill(PalCol(col));
            g.FillRectangle(&mFill, mx + 1, y + faderAreaH - fillH, meterW - 2, fillH);
        }
    };
    drawMeterBar(meterX, g_st.meterL);
    drawMeterBar(meterX + meterW + meterGap, g_st.meterR);

    // 音量推子深槽与 REAPER 扁平矩形推子帽
    const double volLin = GetMediaTrackInfo_Value ? GetMediaTrackInfo_Value(track, "D_VOL") : 1.0;
    const double faderN = VolToFaderNorm(volLin);
    const float faderTrackX = rc.X + rc.Width * 0.65f;
    Gdiplus::Pen faderRail(PalCol(pal.wellBg), static_cast<float>(3.5 * dpi));
    g.DrawLine(&faderRail, faderTrackX, y + 3, faderTrackX, y + faderAreaH - 3);

    // 0 dB 刻度线
    const float zeroY = y + faderAreaH - static_cast<float>((60.0 / 72.0) * faderAreaH);
    Gdiplus::Pen zeroTick(PalCol(pal.border), 1.0f);
    g.DrawLine(&zeroTick, faderTrackX - static_cast<float>(9 * dpi), zeroY, faderTrackX + static_cast<float>(9 * dpi), zeroY);

    const float thumbH = static_cast<float>(16.0 * dpi);
    const float thumbW = static_cast<float>(18.0 * dpi);
    const float thumbY = std::clamp(y + faderAreaH - static_cast<float>(faderN) * faderAreaH - thumbH * 0.5f,
                                    y, y + faderAreaH - thumbH);
    Gdiplus::SolidBrush thumbBr(PalCol(pal.btnActiveBg));
    FillRoundRect(g, faderTrackX - thumbW * 0.5f, thumbY, thumbW, thumbH, static_cast<float>(1.5 * dpi), thumbBr);
    Gdiplus::Pen thumbEdge(PalCol(pal.border), 1.0f);
    DrawRoundRect(g, faderTrackX - thumbW * 0.5f, thumbY, thumbW, thumbH, static_cast<float>(1.5 * dpi), thumbEdge);
    Gdiplus::Pen thumbLine(PalCol(pal.textPrimary), static_cast<float>(1.2 * dpi));
    g.DrawLine(&thumbLine, faderTrackX - thumbW * 0.36f, thumbY + thumbH * 0.5f, faderTrackX + thumbW * 0.36f, thumbY + thumbH * 0.5f);

    PushHit(MakeRect(faderTrackX - thumbW * 0.75f, y, thumbW * 1.5f, faderAreaH),
            HitKind::StripVol, 0, 0, 0, faderN);

    // 底部原生凹槽 dB 读数框
    const Gdiplus::RectF dbBox(rc.X + pad, y + faderAreaH + 3.0f, rc.Width - pad * 2, dbLblH);
    Gdiplus::SolidBrush dbBg(PalCol(pal.wellBg));
    g.FillRectangle(&dbBg, dbBox);
    Gdiplus::Pen dbEdge(PalCol(pal.borderSubtle), 1.0f);
    g.DrawRectangle(&dbEdge, dbBox);

    char dbText[32]{};
    const double dbVal = VolLinearToDb(volLin);
    if (dbVal <= -110.0) std::snprintf(dbText, sizeof(dbText), "-inf");
    else std::snprintf(dbText, sizeof(dbText), "%+.1f dB", dbVal);
    Gdiplus::SolidBrush dbBr(PalCol(pal.textPrimary));
    DrawTextUtf8(g, dbText, titleFont, dbBox, dbBr, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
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

    const std::vector<TrackSendInfo> sends = ProjectContext::QueryTrackSends(track);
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

    const int fxCount = TrackFX_GetCount(track);
    const float pad = static_cast<float>(6.0 * dpi);
    const float cardGap = static_cast<float>(6.0 * dpi);
    const float sbBarH = static_cast<float>(10.0 * dpi);
    const float cardH = (std::max)(112.0f, area.Height - pad * 2.0f - sbBarH);
    const float headerH = static_cast<float>(25.0 * dpi);

    // 设置剪裁区，仅绘制可见范围内的卡片
    g.SetClip(area);

    float curX = area.X + pad - static_cast<float>(g_st.scrollX);
    float totalWidth = pad * 2.0f;

    for (int fx = 0; fx < fxCount; ++fx) {
        const FxSemanticProfile& prof = AnalyzeTrackFxCached(track, fx);
        const bool enabled = TrackFX_GetEnabled ? TrackFX_GetEnabled(track, fx) : true;

        float cardW = static_cast<float>(236.0 * dpi);
        if (prof.category == FxCategory::Eq) cardW = static_cast<float>(312.0 * dpi);
        else if (prof.category == FxCategory::Compressor || prof.category == FxCategory::ExpanderGate || prof.category == FxCategory::Limiter)
            cardW = static_cast<float>(324.0 * dpi);
        else if (prof.category == FxCategory::Reverb || prof.category == FxCategory::Delay)
            cardW = static_cast<float>(258.0 * dpi);
        else if (prof.category == FxCategory::SplitterContainer)
            cardW = static_cast<float>(206.0 * dpi);
        else if (prof.knobs.empty())
            cardW = static_cast<float>(146.0 * dpi); // ARA / 零暴露参数插件紧凑窄卡

        totalWidth += cardW + cardGap;

        const float cardY = area.Y + pad;
        if (curX + cardW >= area.X && curX <= area.X + area.Width) {
            const auto& pal = rmf::theme::CurrentPalette();
            const uint32_t acc = CategoryAccentRgb(prof.category);
            // REAPER 原生 2px 微圆角扁平效果槽卡片
            Gdiplus::SolidBrush cardBg(PalCol(enabled ? pal.surfaceBg : pal.panelBg));
            FillRoundRect(g, curX, cardY, cardW, cardH, static_cast<float>(2.0 * dpi), cardBg);
            Gdiplus::Pen cardEdge(PalCol(enabled ? pal.border : pal.borderSubtle), 1.0f);
            DrawRoundRect(g, curX, cardY, cardW, cardH, static_cast<float>(2.0 * dpi), cardEdge);

            // 顶栏（与卡片同源中性灰 + 1px 底分隔线）
            Gdiplus::SolidBrush hdrBg(PalCol(pal.toolbarBg));
            g.FillRectangle(&hdrBg, curX + 1, cardY + 1, cardW - 2, headerH - 1);
            Gdiplus::Pen hdrDiv(PalCol(pal.borderSubtle), 1.0f);
            g.DrawLine(&hdrDiv, curX + 1, cardY + headerH, curX + cardW - 1, cardY + headerH);

            // REAPER MCP 同款 3px 左侧启停竖条（替代大圆灯）
            const float ledW = static_cast<float>(3.5 * dpi);
            const float ledH = headerH - static_cast<float>(10.0 * dpi);
            const float ledX = curX + static_cast<float>(7.0 * dpi);
            const float ledY = cardY + static_cast<float>(5.0 * dpi);
            Gdiplus::SolidBrush pwrBr(PalCol(enabled ? pal.accent : pal.textMuted));
            g.FillRectangle(&pwrBr, ledX, ledY, ledW, ledH);
            PushHit(MakeRect(curX + 2, cardY + 1, static_cast<float>(18 * dpi), headerH - 2),
                    HitKind::CardBypass, fx);

            // 极简分类文字标记（无浮夸底色胶囊）
            const float badgeW = static_cast<float>(34.0 * dpi);
            const float badgeH = static_cast<float>(14.0 * dpi);
            const float badgeX = curX + cardW - badgeW - static_cast<float>(40.0 * dpi);
            const float badgeY = cardY + (headerH - badgeH) * 0.5f;
            Gdiplus::Pen badgeEdge(PalCol(pal.borderSubtle), 1.0f);
            g.DrawRectangle(&badgeEdge, badgeX, badgeY, badgeW, badgeH);
            Gdiplus::SolidBrush badgeTxt(PalCol(enabled ? pal.textSecondary : pal.textMuted));
            DrawTextUtf8(g, CategoryBadgeText(prof.category), tinyFont,
                         Gdiplus::RectF(badgeX, badgeY, badgeW, badgeH),
                         badgeTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);

            // 上下预设箭头
            const float navBtnW = static_cast<float>(15.0 * dpi);
            const float navX1 = curX + cardW - navBtnW * 2 - static_cast<float>(6.0 * dpi);
            const float navX2 = curX + cardW - navBtnW - static_cast<float>(4.0 * dpi);
            Gdiplus::SolidBrush navTxt(PalCol(pal.textSecondary));
            DrawTextUtf8(g, "<", smallFont, Gdiplus::RectF(navX1, cardY + 2, navBtnW, headerH - 4), navTxt,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            DrawTextUtf8(g, ">", smallFont, Gdiplus::RectF(navX2, cardY + 2, navBtnW, headerH - 4), navTxt,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRect(navX1, cardY + 2, navBtnW, headerH - 4), HitKind::CardPrevPreset, fx);
            PushHit(MakeRect(navX2, cardY + 2, navBtnW, headerH - 4), HitKind::CardNextPreset, fx);

            // 标题（点击开浮窗）
            Gdiplus::SolidBrush titleBr(PalCol(enabled ? pal.textPrimary : pal.textMuted));
            const float titleX = curX + static_cast<float>(18.0 * dpi);
            const float titleW = (std::max)(20.0f, badgeX - titleX - 4.0f);
            DrawTextUtf8(g, prof.shortTitle, titleFont,
                         Gdiplus::RectF(titleX, cardY + 1, titleW, headerH - 2), titleBr);
            PushHit(MakeRect(titleX, cardY + 1, titleW, headerH - 2), HitKind::CardTitle, fx);
            (void)acc;

            // 卡片主体区域
            const Gdiplus::RectF body(curX + static_cast<float>(8.0 * dpi),
                                      cardY + headerH + static_cast<float>(6.0 * dpi),
                                      cardW - static_cast<float>(16.0 * dpi),
                                      cardH - headerH - static_cast<float>(12.0 * dpi));

            if (prof.category == FxCategory::SplitterContainer) {
                SplitterInfo sp{};
                if (InspectSplitterContainer(track, fx, sp)) {
                    const char* modeLbl = sp.mode == SplitterMode::NormalParallel ? "并行拆分" :
                                          (sp.mode == SplitterMode::ChannelLR ? "L/R 通道" : "多段分频");
                    char summary[64]{};
                    std::snprintf(summary, sizeof(summary), "%s · %d 路", modeLbl, sp.splitCount);
                    Gdiplus::SolidBrush sBr(PalCol(pal.textSecondary));
                    DrawTextUtf8(g, summary, smallFont, Gdiplus::RectF(body.X, body.Y + 4, body.Width, static_cast<float>(18 * dpi)), sBr);

                    float by = body.Y + static_cast<float>(26 * dpi);
                    for (int b = 0; b < sp.splitCount; ++b) {
                        const float barH = static_cast<float>(17 * dpi);
                        Gdiplus::SolidBrush barBg(PalCol(pal.wellBg));
                        g.FillRectangle(&barBg, body.X, by, body.Width, barH);
                        Gdiplus::Pen barEd(PalCol(pal.borderSubtle), 1.0f);
                        g.DrawRectangle(&barEd, body.X, by, body.Width, barH);
                        const float n = static_cast<float>(std::clamp((sp.branchGainDb[b] + 60.0) / 72.0, 0.0, 1.0));
                        Gdiplus::SolidBrush barFg(PalCol(sp.branchMute[b] ? pal.textMuted : pal.accent));
                        g.FillRectangle(&barFg, body.X + 1, by + barH - static_cast<float>(3 * dpi), (body.Width - 2) * n, static_cast<float>(2.5 * dpi));
                        char bTxt[32]{};
                        std::snprintf(bTxt, sizeof(bTxt), "%d   %.1f dB", b + 1, sp.branchGainDb[b]);
                        Gdiplus::SolidBrush btBr(PalCol(sp.branchMute[b] ? pal.textMuted : pal.textPrimary));
                        DrawTextUtf8(g, bTxt, tinyFont, Gdiplus::RectF(body.X + 6, by, body.Width - 12, barH - 2), btBr);
                        by += barH + static_cast<float>(5 * dpi);
                    }

                    const float btnH = static_cast<float>(22 * dpi);
                    const float btnY = body.Y + body.Height - btnH - 2;
                    Gdiplus::SolidBrush openBr(PalCol(pal.btnBg));
                    FillRoundRect(g, body.X, btnY, body.Width, btnH, static_cast<float>(2 * dpi), openBr);
                    Gdiplus::Pen openEd(PalCol(pal.border), 1.0f);
                    DrawRoundRect(g, body.X, btnY, body.Width, btnH, static_cast<float>(2 * dpi), openEd);
                    Gdiplus::SolidBrush openTxt(PalCol(pal.textPrimary));
                    DrawTextUtf8(g, "路由视图", smallFont, Gdiplus::RectF(body.X, btnY, body.Width, btnH),
                                 openTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                    PushHit(MakeRect(body.X, btnY, body.Width, btnH), HitKind::CardOpenSplitter, fx);
                }
            } else if (prof.category == FxCategory::Eq) {
                const bool hasKnobs = !prof.knobs.empty();
                const float knobRowH = hasKnobs ? static_cast<float>(64.0 * dpi) : 0.0f;
                const Gdiplus::RectF plot(body.X, body.Y, body.Width, (std::max)(60.0f, body.Height - knobRowH - 4.0f));
                DrawEqGraph(g, plot, track, fx, prof, tinyFont, dpi);

                if (hasKnobs) {
                    const size_t n = (std::min)(prof.knobs.size(), static_cast<size_t>(4));
                    const float cellW = body.Width / static_cast<float>(n);
                    const float r = static_cast<float>(13.5 * dpi);
                    const float cy = plot.Y + plot.Height + knobRowH * 0.52f;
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
                // 经典 Studio One 布局：左 2 旋钮 + 中央曲线与 GR 表 + 右 2~4 旋钮
                const float sideW = static_cast<float>(66.0 * dpi);
                const float rightW = prof.knobs.size() > 4 ? static_cast<float>(116.0 * dpi) : sideW;
                const float plotW = (std::max)(86.0f, body.Width - sideW - rightW - static_cast<float>(12.0 * dpi));
                const Gdiplus::RectF plot(body.X + sideW + static_cast<float>(6.0 * dpi), body.Y + 2, plotW, body.Height - 4);
                DrawDynamicsGraph(g, plot, track, fx, prof, dpi);

                const float r = static_cast<float>(15.0 * dpi);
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

                const float rx0 = plot.X + plot.Width + static_cast<float>(6.0 * dpi);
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
                const float graphH = static_cast<float>(56.0 * dpi);
                const Gdiplus::RectF plot(body.X, body.Y, body.Width, graphH);
                DrawSpaceEnvelopeGraph(g, plot, track, fx, prof, dpi);

                const size_t n = (std::min)(prof.knobs.size(), static_cast<size_t>(6));
                const int cols = (n <= 4) ? 2 : 3;
                const int rows = (n <= 2) ? 1 : 2;
                const float gridTop = body.Y + graphH + static_cast<float>(6.0 * dpi);
                const float gridH = (std::max)(44.0f, body.Height - graphH - static_cast<float>(6.0 * dpi));
                const float cellW = body.Width / static_cast<float>(cols);
                const float cellH = gridH / static_cast<float>(rows);
                const float r = static_cast<float>(13.5 * dpi);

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
                // ARA / 无暴露参数插件（如 Vovious）：原生紧凑直达按钮，零多余占位
                const float btnH = static_cast<float>(24.0 * dpi);
                const float btnY = body.Y + (body.Height - btnH) * 0.5f;
                Gdiplus::SolidBrush bBg(PalCol(pal.btnBg));
                FillRoundRect(g, body.X + 4, btnY, body.Width - 8, btnH, static_cast<float>(2.0 * dpi), bBg);
                Gdiplus::Pen bEd(PalCol(pal.border), 1.0f);
                DrawRoundRect(g, body.X + 4, btnY, body.Width - 8, btnH, static_cast<float>(2.0 * dpi), bEd);
                Gdiplus::SolidBrush bTxt(PalCol(pal.textPrimary));
                DrawTextUtf8(g, "打开界面", smallFont, Gdiplus::RectF(body.X + 4, btnY, body.Width - 8, btnH),
                             bTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(body.X + 4, btnY, body.Width - 8, btnH), HitKind::CardTitle, fx);
            } else {
                // 通用 / 人声 / 饱和 / 调制旋钮卡片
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

        curX += cardW + cardGap;
    }

    g_st.maxScrollX = (std::max)(0, static_cast<int>(std::ceil(totalWidth - area.Width)));
    g_st.scrollX = std::clamp(g_st.scrollX, 0, g_st.maxScrollX);

    // 底部原生可拖拽横向滚动条（支持滑块左键拖拽与点击槽位跳转）
    if (g_st.maxScrollX > 0) {
        const auto& pal = rmf::theme::CurrentPalette();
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

    g_gdip.Ensure();
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, memBmp));

    g_st.hits.clear();
    const double dpi = GetDpiScale(hwnd);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        const auto& pal = rmf::theme::CurrentPalette();
        Gdiplus::SolidBrush rootBg(PalCol(pal.panelBg));
        g.FillRectangle(&rootBg, 0, 0, w, h);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font titleFont(&fam, static_cast<Gdiplus::REAL>(11.5 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font smallFont(&fam, static_cast<Gdiplus::REAL>(11.5 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font tinyFont(&fam, static_cast<Gdiplus::REAL>(10.4 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        const float gripW = static_cast<float>(5.0 * dpi);
        // 左侧可拖拽分隔条与三点抓手
        Gdiplus::SolidBrush gripBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&gripBg, 0.0f, 0.0f, gripW, static_cast<float>(h));
        Gdiplus::Pen gripDiv(PalCol(pal.border), 1.0f);
        g.DrawLine(&gripDiv, 0.0f, 0.0f, 0.0f, static_cast<float>(h));
        Gdiplus::SolidBrush dotBr(PalCol(pal.textMuted, 190));
        const float dotSz = static_cast<float>(2.0 * dpi);
        const float midY = static_cast<float>(h) * 0.5f;
        for (int di = -1; di <= 1; ++di) {
            g.FillEllipse(&dotBr, (gripW - dotSz) * 0.5f, midY + di * static_cast<float>(6.0 * dpi) - dotSz * 0.5f, dotSz, dotSz);
        }

        // 紧凑 REAPER 原生顶栏（高 30px * dpi）
        const float topH = static_cast<float>(30.0 * dpi);
        Gdiplus::SolidBrush topBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&topBg, gripW, 0.0f, static_cast<float>(w) - gripW, topH);
        Gdiplus::Pen topDiv(PalCol(pal.border), 1.0f);
        g.DrawLine(&topDiv, gripW, topH - 1, static_cast<float>(w), topH - 1);

        float tx = gripW + static_cast<float>(6.0 * dpi);
        const float btnY = static_cast<float>(4.0 * dpi);
        const float btnH = topH - static_cast<float>(8.0 * dpi);

        // 顶栏右侧原生 × 收起按钮
        const float closeW = static_cast<float>(24.0 * dpi);
        const float closeX = static_cast<float>(w) - static_cast<float>(6.0 * dpi) - closeW;
        if (g_st.hoverClose) {
            Gdiplus::SolidBrush hBg(PalCol(rmf::theme::AdjustLuma(pal.btnBg, pal.isDark ? 10 : -10)));
            FillRoundRect(g, closeX, btnY, closeW, btnH, static_cast<float>(2.0 * dpi), hBg);
        }
        Gdiplus::Pen closePen(PalCol(g_st.hoverClose ? pal.textPrimary : pal.textSecondary), static_cast<float>(1.4 * dpi));
        const float cx = closeX + closeW * 0.5f;
        const float cy = btnY + btnH * 0.5f;
        const float cr = static_cast<float>(4.2 * dpi);
        g.DrawLine(&closePen, cx - cr, cy - cr, cx + cr, cy + cr);
        g.DrawLine(&closePen, cx + cr, cy - cr, cx - cr, cy + cr);
        PushHit(MakeRect(closeX, btnY, closeW, btnH), HitKind::BtnClose);

        // 轨道标识槽（左侧 3px 原生轨色条 + 中性暗槽，拒绝色块）
        const float trW = static_cast<float>(112.0 * dpi);
        Gdiplus::SolidBrush trBg(PalCol(pal.wellBg));
        g.FillRectangle(&trBg, tx, btnY, trW, btnH);
        Gdiplus::Pen trEdge(PalCol(pal.borderSubtle), 1.0f);
        g.DrawRectangle(&trEdge, tx, btnY, trW, btnH);
        Gdiplus::SolidBrush trDot(RgbCol(g_st.trackRgb));
        g.FillRectangle(&trDot, tx + 1, btnY + 1, static_cast<float>(3.0 * dpi), btnH - 2);
        Gdiplus::SolidBrush trTxt(PalCol(pal.textPrimary));
        DrawTextUtf8(g, g_st.trackName.empty() ? "未选轨道" : g_st.trackName, smallFont,
                     Gdiplus::RectF(tx + static_cast<float>(7 * dpi), btnY, trW - static_cast<float>(10 * dpi), btnH), trTxt);
        tx += trW + static_cast<float>(8.0 * dpi);

        // 原生扁平 2px 工具栏按钮（激活态仅底部 2px 主题细亮条）
        auto drawTopBtn = [&](const char* label, float bw, bool active, HitKind hk, int a = 0) {
            if (tx + bw > closeX - static_cast<float>(6 * dpi)) return;
            Gdiplus::SolidBrush br(PalCol(active ? pal.btnActiveBg : pal.btnBg));
            FillRoundRect(g, tx, btnY, bw, btnH, static_cast<float>(2.0 * dpi), br);
            Gdiplus::Pen ed(PalCol(active ? pal.borderFocus : pal.border), 1.0f);
            DrawRoundRect(g, tx, btnY, bw, btnH, static_cast<float>(2.0 * dpi), ed);
            if (active) {
                Gdiplus::SolidBrush bar(PalCol(pal.accent));
                g.FillRectangle(&bar, tx + 1, btnY + btnH - static_cast<float>(2 * dpi), bw - 2, static_cast<float>(2 * dpi));
            }
            Gdiplus::SolidBrush tbr(PalCol(active ? pal.textPrimary : pal.textSecondary));
            DrawTextUtf8(g, label, smallFont, Gdiplus::RectF(tx, btnY, bw, btnH), tbr,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(MakeRect(tx, btnY, bw, btnH), hk, a);
            tx += bw + static_cast<float>(4.0 * dpi);
        };
        drawTopBtn("效果链", static_cast<float>(58 * dpi), g_st.tab == ViewTab::MiniChain, HitKind::TabMini);
        drawTopBtn("拆分路由", static_cast<float>(66 * dpi), g_st.tab == ViewTab::Routing, HitKind::TabRouting);
        tx += static_cast<float>(5.0 * dpi);
        drawTopBtn("+ 插入", static_cast<float>(56 * dpi), false, HitKind::BtnAddFx);
        drawTopBtn("+ 发送", static_cast<float>(56 * dpi), false, HitKind::BtnAddSend);
        drawTopBtn("+ 拆分器", static_cast<float>(68 * dpi), false, HitKind::BtnAddSplitter);

        // 当前轨 FX 插槽条（REAPER MCP FX 槽风格：2px 扁平框 + 左侧 2px 状态竖条）
        if (g_st.track && TrackFX_GetCount) {
            const int fxCount = TrackFX_GetCount(g_st.track);
            tx += static_cast<float>(6.0 * dpi);
            for (int fx = 0; fx < fxCount && tx + static_cast<float>(46 * dpi) < closeX - static_cast<float>(8 * dpi); ++fx) {
                const auto& prof = AnalyzeTrackFxCached(g_st.track, fx);
                const bool en = TrackFX_GetEnabled ? TrackFX_GetEnabled(g_st.track, fx) : true;
                const float maxRem = (std::max)(24.0f, closeX - static_cast<float>(8 * dpi) - tx);
                const float chipW = (std::min)(maxRem,
                                               (std::min)(static_cast<float>(98.0 * dpi),
                                                          static_cast<float>(24.0 * dpi + prof.shortTitle.size() * 6.0 * dpi)));
                Gdiplus::SolidBrush cBr(PalCol(en ? pal.btnBg : pal.wellBg));
                g.FillRectangle(&cBr, tx, btnY, chipW, btnH);
                Gdiplus::Pen cEd(PalCol(pal.borderSubtle), 1.0f);
                g.DrawRectangle(&cEd, tx, btnY, chipW, btnH);
                Gdiplus::SolidBrush cLed(PalCol(en ? pal.accent : pal.textMuted));
                g.FillRectangle(&cLed, tx + 1, btnY + 2, static_cast<float>(2.5 * dpi), btnH - 4);
                Gdiplus::SolidBrush ctBr(PalCol(en ? pal.textPrimary : pal.textMuted));
                DrawTextUtf8(g, prof.shortTitle, tinyFont, Gdiplus::RectF(tx + static_cast<float>(6 * dpi), btnY, chipW - static_cast<float>(8 * dpi), btnH),
                             ctBr, Gdiplus::StringAlignmentNear, Gdiplus::StringAlignmentCenter);
                PushHit(MakeRect(tx, btnY, chipW, btnH), HitKind::TopChip, fx);
                tx += chipW + static_cast<float>(3.0 * dpi);
            }
        }

        // 主体区域（避开左侧 5px 拖拽分隔条）
        const Gdiplus::RectF bodyRc(gripW, topH, (std::max)(10.0f, static_cast<float>(w) - gripW), (std::max)(10.0f, static_cast<float>(h) - topH));
        if (g_st.tab == ViewTab::MiniChain) {
            const float stripW = static_cast<float>(96.0 * dpi);
            const float sendsW = static_cast<float>(128.0 * dpi);
            DrawLeftChannelStrip(g, Gdiplus::RectF(bodyRc.X, bodyRc.Y, stripW, bodyRc.Height),
                                 g_st.track, titleFont, smallFont, dpi);
            DrawLeftSendsStrip(g, Gdiplus::RectF(bodyRc.X + stripW, bodyRc.Y, sendsW, bodyRc.Height),
                               g_st.track, titleFont, smallFont, tinyFont, dpi);
            const float leftTotal = stripW + sendsW;
            DrawMiniFxChainView(g, Gdiplus::RectF(bodyRc.X + leftTotal, bodyRc.Y, (std::max)(10.0f, bodyRc.Width - leftTotal), bodyRc.Height),
                                g_st.track, titleFont, smallFont, tinyFont, dpi);
        } else {
            DrawRoutingSplitterView(g, bodyRc, g_st.track, titleFont, smallFont, tinyFont, dpi);
        }
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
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
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                const int gripPx = static_cast<int>(std::lround(6.0 * GetDpiScale(hwnd)));
                if (g_st.resizingSplitter || (pt.x >= 0 && pt.x < gripPx)) {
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
            const int gripPx = static_cast<int>(std::lround(6.0 * GetDpiScale(hwnd)));
            if (mx >= 0 && mx < gripPx) {
                g_st.resizingSplitter = true;
                POINT sp{};
                GetCursorPos(&sp);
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
                case HitKind::TabMini:
                    g_st.tab = ViewTab::MiniChain;
                    StateStore::SetInt("fxstrip_tab", 0, true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::TabRouting:
                    g_st.tab = ViewTab::Routing;
                    StateStore::SetInt("fxstrip_tab", 1, true);
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::BtnAddFx:
                    if (Main_OnCommandEx) Main_OnCommandEx(40271, 0, nullptr); // View: Show FX browser window
                    return 0;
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
                            g_st.tab = ViewTab::Routing;
                            InvalidateProfileCache();
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                    }
                    return 0;
                case HitKind::TopChip:
                    if (g_st.tab == ViewTab::MiniChain) {
                        g_st.scrollX = std::clamp(hz->a * 240, 0, g_st.maxScrollX);
                    } else if (tr) {
                        SplitterInfo sp{};
                        if (InspectSplitterContainer(tr, hz->a, sp)) g_st.selectedSplitterFx = hz->a;
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                case HitKind::StripMute:
                    if (tr && GetMediaTrackInfo_Value && SetMediaTrackInfo_Value) {
                        ScopedUndoBlock undo("RMF：切换轨道静音");
                        SetMediaTrackInfo_Value(tr, "B_MUTE", GetMediaTrackInfo_Value(tr, "B_MUTE") > 0.5 ? 0.0 : 1.0);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::StripSolo:
                    if (tr && GetMediaTrackInfo_Value && SetMediaTrackInfo_Value) {
                        ScopedUndoBlock undo("RMF：切换轨道独奏");
                        SetMediaTrackInfo_Value(tr, "I_SOLO", GetMediaTrackInfo_Value(tr, "I_SOLO") > 0.5 ? 0.0 : 2.0);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::StripRec:
                    if (tr && GetMediaTrackInfo_Value && SetMediaTrackInfo_Value) {
                        ScopedUndoBlock undo("RMF：切换轨道录音预备");
                        SetMediaTrackInfo_Value(tr, "I_RECARM", GetMediaTrackInfo_Value(tr, "I_RECARM") > 0.5 ? 0.0 : 1.0);
                        InvalidateRect(hwnd, nullptr, FALSE);
                    }
                    return 0;
                case HitKind::CardBypass:
                    if (tr && TrackFX_GetEnabled && TrackFX_SetEnabled) {
                        ScopedUndoBlock undo("RMF：切换效果器旁通");
                        TrackFX_SetEnabled(tr, hz->a, !TrackFX_GetEnabled(tr, hz->a));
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
                case HitKind::StripVol:
                case HitKind::StripPan:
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
                POINT sp{};
                GetCursorPos(&sp);
                const double dpi = GetDpiScale(hwnd);
                const int nextPx = g_st.splitStartWidthPx + (g_st.splitStartScreenX - sp.x);
                g_st.drawerWidthDip = std::clamp(static_cast<int>(std::lround(nextPx / dpi)), 320, 2200);
                LayoutMixerDrawer();
                return 0;
            }
            if (!g_st.dragging) {
                const HitZone* hz = FindHitAt(mx, my);
                const bool hc = (hz && hz->kind == HitKind::BtnClose);
                if (hc != g_st.hoverClose) {
                    g_st.hoverClose = hc;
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
                case HitKind::StripVol: {
                    const RECT& r = g_st.dragHit.rc;
                    const double norm = 1.0 - std::clamp(static_cast<double>(my - r.top) / (std::max)(1.0, static_cast<double>(r.bottom - r.top)), 0.0, 1.0);
                    if (SetMediaTrackInfo_Value) SetMediaTrackInfo_Value(tr, "D_VOL", FaderNormToVol(norm));
                    break;
                }
                case HitKind::StripPan: {
                    const RECT& r = g_st.dragHit.rc;
                    const double t = std::clamp(static_cast<double>(mx - r.left) / (std::max)(1.0, static_cast<double>(r.right - r.left)), 0.0, 1.0);
                    if (SetMediaTrackInfo_Value) SetMediaTrackInfo_Value(tr, "D_PAN", t * 2.0 - 1.0);
                    break;
                }
                case HitKind::SendSlot: {
                    // Pro Tools 风格：向上拖增大发送电平，向下拖减小（按住 Shift 精调）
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
            if (g_st.hoverClose) {
                g_st.hoverClose = false;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_st.resizingSplitter) {
                g_st.resizingSplitter = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                StateStore::SetInt("fxstrip_drawer_w_dip", g_st.drawerWidthDip, true);
                return 0;
            }
            if (g_st.dragging) {
                const bool wasShiftSendClick = (g_st.dragHit.kind == HitKind::SendSlot &&
                                                g_st.dragShiftAtDown && !g_st.dragMoved && g_st.track);
                const bool wasSendDrag = (g_st.dragHit.kind == HitKind::SendSlot && g_st.dragMoved && g_st.track);
                const int sendIdx = g_st.dragHit.a;
                const double finalDb = g_st.activeSendDragDb;
                g_st.dragging = false;
                g_st.dragMoved = false;
                g_st.dragShiftAtDown = false;
                ReleaseCapture();
                if (wasShiftSendClick && GetTrackSendInfo_Value) {
                    const bool curMute = GetTrackSendInfo_Value(g_st.track, 0, sendIdx, "B_MUTE") > 0.5;
                    ProjectContext::SetTrackSendMute(g_st.track, sendIdx, !curMute);
                } else if (wasSendDrag) {
                    ScopedUndoBlock undo("RMF：调整发送电平");
                    ProjectContext::SetTrackSendVolume(g_st.track, sendIdx, finalDb <= -59.6 ? 0.0 : DbToVolLinear(finalDb));
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (g_st.resizingSplitter) {
                g_st.resizingSplitter = false;
                StateStore::SetInt("fxstrip_drawer_w_dip", g_st.drawerWidthDip, true);
                return 0;
            }
            if (g_st.dragging) {
                const bool wasSendDrag = (g_st.dragHit.kind == HitKind::SendSlot && g_st.dragMoved && g_st.track);
                const int sendIdx = g_st.dragHit.a;
                const double finalDb = g_st.activeSendDragDb;
                g_st.dragging = false;
                g_st.dragMoved = false;
                g_st.dragShiftAtDown = false;
                if (wasSendDrag) {
                    ScopedUndoBlock undo("RMF：调整发送电平");
                    ProjectContext::SetTrackSendVolume(g_st.track, sendIdx, finalDb <= -59.6 ? 0.0 : DbToVolLinear(finalDb));
                }
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDBLCLK: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            const HitZone* hz = FindHitAt(mx, my);
            if (!hz || !g_st.track) return 0;
            if (hz->kind == HitKind::StripVol && SetMediaTrackInfo_Value) {
                ScopedUndoBlock undo("RMF：轨道音量归零");
                SetMediaTrackInfo_Value(g_st.track, "D_VOL", 1.0);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hz->kind == HitKind::StripPan && SetMediaTrackInfo_Value) {
                ScopedUndoBlock undo("RMF：轨道声像居中");
                SetMediaTrackInfo_Value(g_st.track, "D_PAN", 0.0);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (hz->kind == HitKind::SendSlot) {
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
                g_st.hwnd = nullptr;
                g_st.drawerOpen = false;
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

MixerHandles FindVisibleMixerHandles() {
    MixerHandles out{};
    auto scanRoot = [&](HWND root) {
        if (!root || !IsWindow(root) || out.tracksDisp) return;
        struct Ctx {
            HWND anyDisp = nullptr;
        } ctx{};
        EnumChildWindows(
            root,
            [](HWND ch, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<Ctx*>(lp);
                if (!ch || !IsWindowVisible(ch)) return TRUE;
                wchar_t cls[64]{};
                GetClassNameW(ch, cls, 64);
                if (_wcsicmp(cls, L"REAPERMCPDisplay") == 0) {
                    c->anyDisp = ch;
                    return FALSE;
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&ctx));
        if (!ctx.anyDisp) return;
        HWND dlg = GetParent(ctx.anyDisp);
        if (!dlg || !IsWindow(dlg)) return;
        out.mixerDlg = dlg;
        for (HWND ch = GetWindow(dlg, GW_CHILD); ch; ch = GetWindow(ch, GW_HWNDNEXT)) {
            wchar_t cls[64]{};
            GetClassNameW(ch, cls, 64);
            if (_wcsicmp(cls, L"REAPERMCPDisplay") != 0) continue;
            const std::wstring txt = ReaperBridge::GetWindowTextWStr(ch);
            if (_wcsicmp(txt.c_str(), L"master") == 0) {
                out.masterDisp = ch;
            } else {
                out.tracksDisp = ch;
            }
        }
    };

    scanRoot(ReaperBridge::MainHwnd());
    if (!out.mixerDlg) {
        struct TopCtx {
            DWORD pid = 0;
            HWND found = nullptr;
        } tctx{GetCurrentProcessId(), nullptr};
        EnumWindows(
            [](HWND w, LPARAM lp) -> BOOL {
                auto* c = reinterpret_cast<TopCtx*>(lp);
                if (!w || !IsWindowVisible(w)) return TRUE;
                DWORD p = 0;
                GetWindowThreadProcessId(w, &p);
                if (p != c->pid) return TRUE;
                for (HWND ch = GetWindow(w, GW_CHILD); ch; ch = GetWindow(ch, GW_HWNDNEXT)) {
                    wchar_t cls[64]{};
                    GetClassNameW(ch, cls, 64);
                    if (_wcsicmp(cls, L"REAPERMCPDisplay") == 0 && IsWindowVisible(ch)) {
                        c->found = w;
                        return FALSE;
                    }
                }
                return TRUE;
            },
            reinterpret_cast<LPARAM>(&tctx));
        if (tctx.found) scanRoot(tctx.found);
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

int ComputeDrawerWidthPx(HWND mixerDlg, int mixerW) noexcept {
    const double dpi = GetDpiScale(mixerDlg);
    const int minW = (std::min)(static_cast<int>(std::lround(320.0 * dpi)), (std::max)(120, mixerW / 2));
    const int maxW = (std::max)(minW, mixerW - static_cast<int>(std::lround(180.0 * dpi)));
    const int want = static_cast<int>(std::lround(g_st.drawerWidthDip * dpi));
    return std::clamp(want, minW, maxW);
}

bool IsMasterDockedOnRight(HWND mixerDlg, int mixerW, int& outMasterW) noexcept {
    outMasterW = 0;
    if (!g_st.masterDisplay || !IsWindow(g_st.masterDisplay) || !IsWindowVisible(g_st.masterDisplay)) {
        return false;
    }
    RECT mr{};
    GetWindowRect(g_st.masterDisplay, &mr);
    POINT tl{mr.left, mr.top}, br{mr.right, mr.bottom};
    ScreenToClient(mixerDlg, &tl);
    ScreenToClient(mixerDlg, &br);
    outMasterW = (std::max)(0, static_cast<int>(br.x - tl.x));
    if (outMasterW <= 0) return false;
    if (g_st.tracksDisplay && IsWindow(g_st.tracksDisplay)) {
        RECT tr{};
        GetWindowRect(g_st.tracksDisplay, &tr);
        POINT ttl{tr.left, tr.top};
        ScreenToClient(mixerDlg, &ttl);
        return tl.x > ttl.x;
    }
    return tl.x > mixerW / 2;
}

void LayoutMixerDrawer() {
    if (!g_st.mixerDlgHwnd || !IsWindow(g_st.mixerDlgHwnd)) return;
    if (!g_st.drawerOpen) {
        if (g_st.hwnd && IsWindow(g_st.hwnd)) ShowWindow(g_st.hwnd, SW_HIDE);
        return;
    }
    if (!IsWindowVisible(g_st.mixerDlgHwnd)) return;

    RECT mrc{};
    GetClientRect(g_st.mixerDlgHwnd, &mrc);
    const int mw = mrc.right - mrc.left;
    const int mh = mrc.bottom - mrc.top;
    if (mw < 400 || mh < 120) {
        if (g_st.hwnd && IsWindow(g_st.hwnd)) ShowWindow(g_st.hwnd, SW_HIDE);
        return;
    }

    const int drawerW = ComputeDrawerWidthPx(g_st.mixerDlgHwnd, mw);
    int masterW = 0;
    const bool masterRight = IsMasterDockedOnRight(g_st.mixerDlgHwnd, mw, masterW);

    g_st.inRelayout = true;
    if (g_st.tracksDisplay && IsWindow(g_st.tracksDisplay)) {
        if (masterRight) {
            const int tracksW = (std::max)(80, mw - drawerW - masterW);
            SetWindowPos(g_st.tracksDisplay, nullptr, 0, 0, tracksW, mh, SWP_NOZORDER | SWP_NOACTIVATE);
            if (g_st.masterDisplay && IsWindow(g_st.masterDisplay)) {
                SetWindowPos(g_st.masterDisplay, nullptr, tracksW, 0, masterW, mh, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        } else {
            const int tracksLeft = (g_st.masterDisplay && IsWindow(g_st.masterDisplay) && IsWindowVisible(g_st.masterDisplay))
                                       ? masterW
                                       : 0;
            const int tracksW = (std::max)(80, mw - drawerW - tracksLeft);
            SetWindowPos(g_st.tracksDisplay, nullptr, tracksLeft, 0, tracksW, mh, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }
    if (g_st.hwnd && IsWindow(g_st.hwnd)) {
        SetWindowPos(g_st.hwnd, HWND_TOP, mw - drawerW, 0, drawerW, mh, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(g_st.hwnd, nullptr, FALSE);
    }
    g_st.inRelayout = false;
}

bool HandleMcpDoubleClick(HWND dispHwnd, int mx, int my) {
    if (!g_modEnabled.load(std::memory_order_acquire)) return false;
    if ((GetKeyState(VK_MENU) & 0x8000) != 0) return false; // Alt+双击保留给原生重命名
    if (!GetThingFromPoint) return false;

    POINT sp{mx, my};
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
        }
        if (g_st.masterDisplay == hwnd) {
            g_st.masterDisplay = nullptr;
            g_st.masterSubclassed = false;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    // 手势 B：双击 MCP 轨道名称区或轨道空白区展开/收起右侧抽屉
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
    } else if (msg == WM_WINDOWPOSCHANGING && lParam != 0 &&
               g_st.drawerOpen && !g_st.inRelayout &&
               g_st.mixerDlgHwnd && IsWindow(g_st.mixerDlgHwnd)) {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        const bool hasMoveOrSize = ((wp->flags & SWP_NOMOVE) == 0) || ((wp->flags & SWP_NOSIZE) == 0);
        if (!(wp->flags & SWP_HIDEWINDOW) && hasMoveOrSize) {
            RECT mrc{};
            GetClientRect(g_st.mixerDlgHwnd, &mrc);
            const int mw = mrc.right - mrc.left;
            if (mw >= 400) {
                RECT cur{};
                GetWindowRect(hwnd, &cur);
                POINT tl{cur.left, cur.top}, br{cur.right, cur.bottom};
                ScreenToClient(g_st.mixerDlgHwnd, &tl);
                ScreenToClient(g_st.mixerDlgHwnd, &br);

                const int rawX = (wp->flags & SWP_NOMOVE) ? static_cast<int>(tl.x) : wp->x;
                const int rawY = (wp->flags & SWP_NOMOVE) ? static_cast<int>(tl.y) : wp->y;
                const int rawW = (wp->flags & SWP_NOSIZE) ? static_cast<int>(br.x - tl.x) : wp->cx;
                const int rawH = (wp->flags & SWP_NOSIZE) ? static_cast<int>(br.y - tl.y) : wp->cy;
                if (rawW > 0 && rawH > 0) {
                    const int drawerW = ComputeDrawerWidthPx(g_st.mixerDlgHwnd, mw);
                    int masterW = 0;
                    const bool masterRight = IsMasterDockedOnRight(g_st.mixerDlgHwnd, mw, masterW);
                    if (!isMaster) {
                        const int allowedRight = masterRight ? (mw - drawerW - masterW) : (mw - drawerW);
                        wp->x = rawX;
                        wp->y = rawY;
                        wp->cx = (std::max)(80, allowedRight - rawX);
                        wp->cy = rawH;
                        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                    } else if (masterRight) {
                        wp->x = (std::max)(80, mw - drawerW - rawW);
                        wp->y = rawY;
                        wp->cx = rawW;
                        wp->cy = rawH;
                        wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);
                    }
                }
            }
        }
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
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
    if ((msg == WM_SIZE && wParam != SIZE_MINIMIZED) || msg == WM_DPICHANGED) {
        if (g_st.drawerOpen && g_st.mixerDlgHwnd == hwnd) {
            LayoutMixerDrawer();
        }
    }
    return res;
}

void DetachMixerSubclasses(bool restoreMixer) {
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
    g_st.resizingSplitter = false;

    if (restoreMixer && dlg && IsWindow(dlg)) {
        RECT r{};
        if (GetClientRect(dlg, &r) && (r.right - r.left) > 40) {
            SendMessageW(dlg, WM_SIZE, SIZE_RESTORED, MAKELPARAM(r.right - r.left, r.bottom - r.top));
        }
    }
}

bool EnsureMixerAttached() {
    const MixerHandles mh = FindVisibleMixerHandles();
    if (!mh.mixerDlg || !mh.tracksDisp) return false;

    if (g_st.mixerDlgHwnd != mh.mixerDlg) {
        DetachMixerSubclasses(true);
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
        g_st.tracksSubclassed = SetWindowSubclass(mh.tracksDisp, McpDisplaySubclassProc, kMcpDisplaySubclassId, 0) != FALSE;
    }
    if (mh.masterDisp && g_st.masterDisplay != mh.masterDisp) {
        if (g_st.masterDisplay && IsWindow(g_st.masterDisplay) && g_st.masterSubclassed) {
            RemoveWindowSubclass(g_st.masterDisplay, McpDisplaySubclassProc, kMcpDisplaySubclassId);
        }
        g_st.masterDisplay = mh.masterDisp;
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

void OpenDrawer(MediaTrack* targetTrack, int forceTab) {
    if (forceTab >= 0) {
        g_st.tab = static_cast<ViewTab>(std::clamp(forceTab, 0, 1));
    }
    const bool mixerVisible = (GetToggleCommandState && GetToggleCommandState(kCmdToggleMixer) == 1);
    if (!mixerVisible && Main_OnCommandEx) {
        Main_OnCommandEx(kCmdToggleMixer, 0, nullptr);
    }

    if (!EnsureMixerAttached()) {
        g_st.pendingOpen = true;
        g_st.pendingOpenTrack = targetTrack;
        g_st.pendingOpenTab = forceTab;
        return;
    }
    g_st.pendingOpen = false;
    g_st.pendingOpenTrack = nullptr;
    g_st.pendingOpenTab = -1;

    MediaTrack* tr = targetTrack ? targetTrack : ResolveActiveTrack();
    if (tr) {
        g_st.track = tr;
        g_st.lastTrackPtr = nullptr; // 强制刷新轨名/轨色缓存
    }
    g_st.lastObservedSelectedTrack = ResolveActiveTrack();
    g_st.drawerOpen = true;
    LayoutMixerDrawer();
}

void CloseDrawer(bool restoreMixer) {
    g_st.pendingOpen = false;
    g_st.drawerOpen = false;
    g_st.resizingSplitter = false;
    g_st.dragging = false;
    if (g_st.hwnd && IsWindow(g_st.hwnd)) {
        ShowWindow(g_st.hwnd, SW_HIDE);
    }
    if (restoreMixer && g_st.mixerDlgHwnd && IsWindow(g_st.mixerDlgHwnd)) {
        RECT mrc{};
        if (GetClientRect(g_st.mixerDlgHwnd, &mrc) && (mrc.right - mrc.left) > 40) {
            SendMessageW(g_st.mixerDlgHwnd, WM_SIZE, SIZE_RESTORED,
                         MAKELPARAM(mrc.right - mrc.left, mrc.bottom - mrc.top));
        }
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

void OnTimerTick() {
    if (!g_modEnabled.load(std::memory_order_acquire)) return;

    const ULONGLONG now = GetTickCount64();
    const bool mixerOn = (GetToggleCommandState && GetToggleCommandState(kCmdToggleMixer) == 1);

    if (mixerOn) {
        if (g_st.pendingOpen) {
            if (EnsureMixerAttached()) {
                OpenDrawer(g_st.pendingOpenTrack, g_st.pendingOpenTab);
            }
        } else if (!g_st.mixerDlgHwnd || !IsWindow(g_st.mixerDlgHwnd) ||
                   !g_st.tracksDisplay || !IsWindow(g_st.tracksDisplay)) {
            if (now - g_st.lastMixerScanMs >= 250) {
                g_st.lastMixerScanMs = now;
                EnsureMixerAttached();
                if (g_st.drawerOpen && g_st.mixerDlgHwnd && IsWindowVisible(g_st.mixerDlgHwnd)) {
                    LayoutMixerDrawer();
                }
            }
        } else if (g_st.drawerOpen && IsWindowVisible(g_st.mixerDlgHwnd) &&
                   g_st.hwnd && IsWindow(g_st.hwnd) && !IsWindowVisible(g_st.hwnd)) {
            // F3 重新展开调音台时同步恢复右侧抽屉布局
            LayoutMixerDrawer();
        }
    }

    if (!g_st.drawerOpen || !g_st.hwnd || !IsWindow(g_st.hwnd) || !IsWindowVisible(g_st.hwnd) ||
        !g_st.mixerDlgHwnd || !IsWindowVisible(g_st.mixerDlgHwnd)) {
        return; // 抽屉收起或 F3 调音台隐藏时完全休眠（0% CPU）
    }

    // 抽屉展开期间：在调音台或编排区切换选中轨道时自动跟随（保留双击 Master 后的主轨焦点直到切换选中轨）
    MediaTrack* selTr = ResolveActiveTrack();
    if (selTr && selTr != g_st.lastObservedSelectedTrack) {
        g_st.lastObservedSelectedTrack = selTr;
        g_st.track = selTr;
    } else if (!g_st.track && selTr) {
        g_st.track = selTr;
    }

    MediaTrack* tr = g_st.track;
    bool needRepaint = false;

    if (tr != g_st.lastTrackPtr) {
        g_st.lastTrackPtr = tr;
        g_st.scrollX = 0;
        g_st.scrollY = 0;
        g_st.sendScrollOffset = 0;
        g_st.smoothedGrDb.clear();
        needRepaint = true;
    }

    if (tr) {
        char nameBuf[128]{};
        if (GetMasterTrack && tr == GetMasterTrack(0)) {
            std::snprintf(nameBuf, sizeof(nameBuf), "Master");
        } else if (GetTrackName) {
            GetTrackName(tr, nameBuf, sizeof(nameBuf));
        }
        const std::string nm = nameBuf[0] ? std::string(nameBuf) : "Track";
        if (nm != g_st.trackName) {
            g_st.trackName = nm;
            needRepaint = true;
        }
        const int colNative = GetTrackColor ? GetTrackColor(tr) : 0;
        uint32_t rgb = 0x5A88C8;
        if (colNative != 0) {
            const COLORREF cr = static_cast<COLORREF>(colNative & 0x00FFFFFF);
            rgb = (static_cast<uint32_t>(GetRValue(cr)) << 16) |
                  (static_cast<uint32_t>(GetGValue(cr)) << 8) |
                  static_cast<uint32_t>(GetBValue(cr));
        }
        if (rgb != g_st.trackRgb) {
            g_st.trackRgb = rgb;
            needRepaint = true;
        }

        const int fxCount = TrackFX_GetCount ? TrackFX_GetCount(tr) : 0;
        if (fxCount != g_st.lastFxCount) {
            g_st.lastFxCount = fxCount;
            needRepaint = true;
        }

        // 实时电平与动态插件 GR 采样（带衰减平滑，静默时不触发重绘）
        if (Track_GetPeakInfo) {
            const double pL = Track_GetPeakInfo(tr, 0);
            const double pR = Track_GetPeakInfo(tr, 1);
            const double nextL = (pL > g_st.meterL) ? pL : (g_st.meterL * 0.86);
            const double nextR = (pR > g_st.meterR) ? pR : (g_st.meterR * 0.86);
            if (std::fabs(nextL - g_st.meterL) > 0.002 || std::fabs(nextR - g_st.meterR) > 0.002) {
                g_st.meterL = nextL < 0.0005 ? 0.0 : nextL;
                g_st.meterR = nextR < 0.0005 ? 0.0 : nextR;
                needRepaint = true;
            }
        }

        if (g_st.tab == ViewTab::MiniChain) {
            for (int fx = 0; fx < fxCount; ++fx) {
                const auto& prof = AnalyzeTrackFxCached(tr, fx);
                if (!prof.hasGainReduction) continue;
                const double gr = QueryFxGainReductionDb(tr, fx);
                const double prev = g_st.smoothedGrDb.count(fx) ? g_st.smoothedGrDb[fx] : 0.0;
                const double next = (gr < prev) ? gr : (prev * 0.82);
                if (std::fabs(next - prev) > 0.08) {
                    g_st.smoothedGrDb[fx] = std::fabs(next) < 0.05 ? 0.0 : next;
                    needRepaint = true;
                }
            }
        }
    }

    const ProjectSnapshot snap = ProjectContext::Snapshot();
    if (snap.stateChangeCount != g_st.lastProjectState || snap.sendsVersion != g_st.lastSendsVersion) {
        g_st.lastProjectState = snap.stateChangeCount;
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
        g_st.drawerWidthDip = StateStore::GetInt("fxstrip_drawer_w_dip", 320, 2200, 920);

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

        auto onContextInvalidated = [](const EventPayload&) {
            if (g_st.drawerOpen && g_st.hwnd && IsWindow(g_st.hwnd) && IsWindowVisible(g_st.hwnd)) {
                ReaperBridge::PostUiTask([]() {
                    if (g_st.hwnd && IsWindow(g_st.hwnd)) InvalidateRect(g_st.hwnd, nullptr, FALSE);
                });
            }
        };
        evTrack_ = EventBus::Subscribe("project.active_track_changed", onContextInvalidated);
        evFx_ = EventBus::Subscribe("project.track_fx_changed", onContextInvalidated);
        evMidiEd_ = EventBus::Subscribe("midi_editor.changed", onContextInvalidated);

        timerToken_ = ReaperBridge::AddTimerCallback(OnTimerTick);

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "通道迷你效果链 & 拆分器",
            "",
            []() { OpenDrawer(nullptr, 0); },
            "展开抽屉",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Mixer right-drawer Channel FX strip + double-click MCP trigger + Splitter engine active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_modEnabled.exchange(next, std::memory_order_acq_rel);
        g_st.tab = static_cast<ViewTab>(state.GetInt("fxstrip_tab", 0, 1, 0));
        if (prev != next && !next) {
            DetachMixerSubclasses(true);
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (evTrack_) { EventBus::Unsubscribe(evTrack_); evTrack_ = 0; }
        if (evFx_) { EventBus::Unsubscribe(evFx_); evFx_ = 0; }
        if (evMidiEd_) { EventBus::Unsubscribe(evMidiEd_); evMidiEd_ = 0; }
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        DetachMixerSubclasses(!isProcessTerminating);
        InvalidateProfileCache();
        if (!isProcessTerminating) {
            g_gdip.Shutdown();
        }
    }

private:
    uint64_t timerToken_ = 0;
    EventBus::Token evTrack_ = 0;
    EventBus::Token evFx_ = 0;
    EventBus::Token evMidiEd_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ChannelFxStripMod)
