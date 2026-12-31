#include "rmf/mod_api.h"
#include "rmf/native_theme.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace rmf::mods {
namespace {

constexpr wchar_t kCanvasWndClass[] = L"RMF_NavigatorWaveformCanvas";
constexpr UINT_PTR kNavCtlSubclassId = 0x524D4E57u; // "RMNW"
constexpr UINT_PTR kNavDlgSubclassId = 0x524D4E44u; // "RMND"
constexpr int kCmdShowNavigator = 40268;            // View: Show navigator window
constexpr int kCmdZoomOutProject = 40295;           // View: Zoom out project

// 注入到 REAPER 原生导航器右键菜单中的高段命令 ID（避开 REAPER 原生命令号）
constexpr UINT kNavMenuCmdNative   = 0x7A10u;
constexpr UINT kNavMenuCmdMaster   = 0x7A11u;
constexpr UINT kNavMenuCmdLayered  = 0x7A12u;
constexpr UINT kNavMenuCmdSelected = 0x7A13u;

using TrackPopupMenuFn = BOOL(WINAPI*)(HMENU, UINT, int, int, int, HWND, const RECT*);
using TrackPopupMenuExFn = BOOL(WINAPI*)(HMENU, UINT, int, int, HWND, LPTPMPARAMS);

enum class WaveMode : int {
    MasterMix = 0,     // 全工程混合总波形
    TrackLayered = 1,  // 按轨色叠加分层波形
    SelectedOnly = 2,  // 仅选中轨道波形
};

enum class DragKind : uint8_t {
    None = 0,
    PanViewport = 1,
    ResizeLeft = 2,
    ResizeRight = 3,
    ScrubSeek = 4,
};

struct Rgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;
};

struct PendingTakeJob {
    MediaItem_Take* take = nullptr;
    double itemStartSec = 0.0;
    double itemLenSec = 0.0;
    double fadeInSec = 0.0;
    double fadeOutSec = 0.0;
    double gain = 1.0;
    Rgb color{96, 176, 255};
    bool isMidi = false;
};

struct DibSurface {
    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HBITMAP oldBmp = nullptr;
    uint32_t* pixels = nullptr; // BGRA 32bpp top-down
    int width = 0;
    int height = 0;

    void Release() noexcept {
        if (memDc && oldBmp) {
            SelectObject(memDc, oldBmp);
        }
        if (bmp) DeleteObject(bmp);
        if (memDc) DeleteDC(memDc);
        memDc = nullptr;
        bmp = nullptr;
        oldBmp = nullptr;
        pixels = nullptr;
        width = 0;
        height = 0;
    }

    bool Ensure(HDC refDc, int w, int h) noexcept {
        if (w <= 0 || h <= 0) return false;
        if (bmp && width == w && height == h) return true;
        Release();

        BITMAPINFO bmi{};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = w;
        bmi.bmiHeader.biHeight = -h; // top-down
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;

        void* bits = nullptr;
        HDC dc = CreateCompatibleDC(refDc);
        if (!dc) return false;
        HBITMAP hbmp = CreateDIBSection(dc, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!hbmp || !bits) {
            DeleteDC(dc);
            return false;
        }
        oldBmp = static_cast<HBITMAP>(SelectObject(dc, hbmp));
        memDc = dc;
        bmp = hbmp;
        pixels = static_cast<uint32_t*>(bits);
        width = w;
        height = h;
        return true;
    }

    ~DibSurface() { Release(); }
};

inline uint32_t PackBgra(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

inline uint32_t BlendPixel(uint32_t dst, uint8_t sr, uint8_t sg, uint8_t sb, float alpha) noexcept {
    const float a = std::clamp(alpha, 0.0f, 1.0f);
    const float inv = 1.0f - a;
    const uint8_t dr = static_cast<uint8_t>((dst >> 16) & 0xFF);
    const uint8_t dg = static_cast<uint8_t>((dst >> 8) & 0xFF);
    const uint8_t db = static_cast<uint8_t>(dst & 0xFF);
    const uint8_t rr = static_cast<uint8_t>(std::clamp(sr * a + dr * inv, 0.0f, 255.0f));
    const uint8_t rg = static_cast<uint8_t>(std::clamp(sg * a + dg * inv, 0.0f, 255.0f));
    const uint8_t rb = static_cast<uint8_t>(std::clamp(sb * a + db * inv, 0.0f, 255.0f));
    return PackBgra(rr, rg, rb, 255);
}

Rgb NativeColorToRgb(int nativeCol, Rgb fallback) noexcept {
    if (nativeCol == 0) return fallback;
    const COLORREF cr = static_cast<COLORREF>(nativeCol & 0x00FFFFFF);
    return {GetRValue(cr), GetGValue(cr), GetBValue(cr)};
}

Rgb ThemeBgColor() noexcept {
    const auto& p = rmf::theme::CurrentPalette();
    return {p.wellBg.r, p.wellBg.g, p.wellBg.b};
}

double GetWindowDpiScale(HWND hwnd) noexcept {
    return NativeUi::GetDpiScale(hwnd);
}

struct OverviewState {
    // 原生导航器宿主与内嵌波形画布
    HWND navCtl = nullptr;   // REAPERnavctl
    HWND navDlg = nullptr;   // 父 #32770 对话框
    HWND waveHwnd = nullptr; // WS_CHILD 覆盖画布
    bool navHadClipChildren = false;
    bool navClipApplied = false;
    bool inNavContextMenu = false;

    // 视图状态
    bool waveformActive = false; // false=原生导航器, true=工程总波形
    WaveMode mode = WaveMode::MasterMix;
    bool showMidiDensity = true;
    bool showRegions = true;

    // 静态波形缓存
    DibSurface bgSurface;
    DibSurface frameSurface;
    int cachedW = 0;
    int cachedH = 0;
    double spanSec = 60.0;

    // 分帧增量峰值累积缓冲（长度 = cachedW）
    std::vector<float> peakPos;
    std::vector<float> peakNeg;
    std::vector<float> rmsEnergy;
    std::vector<float> colorR;
    std::vector<float> colorG;
    std::vector<float> colorB;
    std::vector<float> colorW;
    std::vector<float> midiDensity;

    // 增量采集队列
    std::vector<PendingTakeJob> pendingJobs;
    size_t nextJobIdx = 0;
    int buildingStateCount = -1;
    bool dirtyWave = true;
    ULONGLONG resizeDebounceTick = 0;

    // 工程指纹
    int lastProjectStateCount = -1;
    uint64_t lastMarkersVersion = 0;
    uint64_t lastSelectionVersion = 0;
    uint64_t lastHarmonyTimelineVersion = 0;

    // 动态视口状态（最小化无意义重绘）
    double lastViewStart = -1.0;
    double lastViewEnd = -1.0;
    double lastLoopStart = -1.0;
    double lastLoopEnd = -1.0;
    double lastPlaySec = -1.0;
    double lastEditSec = -1.0;
    int lastPlayState = -1;

    // 直接操纵交互状态
    DragKind dragKind = DragKind::None;
    double dragAnchorSec = 0.0;
    double dragOrigViewStart = 0.0;
    double dragOrigViewEnd = 0.0;
    int hoverZone = 0; // 0=none, 1=inside, 2=leftEdge, 3=rightEdge

    // Hook 与发现状态
    ULONGLONG activateTickMs = 0;
    ULONGLONG lastNavScanMs = 0;
    bool menuHookInstalled = false;
    bool cmdHookRegistered = false;
};

OverviewState g_ov;
std::atomic<bool> g_modEnabled{true};
HookHandle g_navTpmHook;
HookHandle g_navTpmExHook;

bool EnsureNavigatorAttached();
void ApplyViewMode();
void SetWaveformState(bool active, const WaveMode* optMode = nullptr, bool ensureNavigatorOpen = false);
void ToggleNavigatorWaveform(bool fromAction);
bool HandleInjectedNavMenuCmd(UINT cmd);

double ComputeOverviewSpanSec() noexcept {
    double projLen = GetProjectLength ? GetProjectLength(nullptr) : 0.0;
    double v0 = 0.0, v1 = 0.0;
    if (GetSet_ArrangeView2) {
        GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
    }
    double maxEnd = (std::max)(projLen, v1);
    if (maxEnd < 16.0) maxEnd = 60.0;
    else maxEnd *= 1.04; // 右侧留 4% 呼吸空间
    return maxEnd;
}

double XToSec(int x, int w, double spanSec) noexcept {
    if (w <= 1) return 0.0;
    return std::clamp(static_cast<double>(x) / static_cast<double>(w - 1), 0.0, 1.0) * spanSec;
}

int SecToX(double sec, int w, double spanSec) noexcept {
    if (w <= 1 || spanSec <= 1e-6) return 0;
    const double t = std::clamp(sec / spanSec, 0.0, 1.0);
    return static_cast<int>(std::lround(t * static_cast<double>(w - 1)));
}

void RasterizeBackgroundWave() {
    if (g_ov.cachedW <= 0 || g_ov.cachedH <= 0 || !g_ov.waveHwnd || !IsWindow(g_ov.waveHwnd)) return;
    HDC wndDc = GetDC(g_ov.waveHwnd);
    if (!wndDc) return;
    const bool ok = g_ov.bgSurface.Ensure(wndDc, g_ov.cachedW, g_ov.cachedH);
    ReleaseDC(g_ov.waveHwnd, wndDc);
    if (!ok || !g_ov.bgSurface.pixels) return;

    const int w = g_ov.cachedW;
    const int h = g_ov.cachedH;
    uint32_t* px = g_ov.bgSurface.pixels;
    const Rgb bg = ThemeBgColor();
    const uint32_t bgPacked = PackBgra(bg.r, bg.g, bg.b, 255);
    std::fill(px, px + static_cast<size_t>(w) * h, bgPacked);

    const double dpi = GetWindowDpiScale(g_ov.waveHwnd);
    const bool ultraThin = (h < static_cast<int>(std::lround(34.0 * dpi)));
    const bool compactTop = (h < static_cast<int>(std::lround(64.0 * dpi)));
    const int regionBarH = g_ov.showRegions
                               ? (ultraThin ? 2 : (compactTop ? (std::max)(2, static_cast<int>(std::lround(3.0 * dpi)))
                                                              : (std::max)(4, static_cast<int>(std::lround(4.5 * dpi)))))
                               : 0;
    const int topY = ultraThin ? regionBarH : (regionBarH + 1);
    const int botY = (std::max)(topY + 2, h - (ultraThin ? 0 : 1));
    const int midY = (topY + botY) / 2;
    const float halfH = static_cast<float>(botY - topY) * 0.49f;
    const auto& pal = rmf::theme::CurrentPalette();

    // 1. 中心零线
    const uint32_t zeroLineCol = BlendPixel(bgPacked, 255, 255, 255, 0.10f);
    if (midY >= 0 && midY < h) {
        uint32_t* row = px + static_cast<size_t>(midY) * w;
        for (int x = 0; x < w; ++x) row[x] = zeroLineCol;
    }

    // 2. Region 顶条色带 + 共享 HarmonyContext 和弦底条
    if (g_ov.showRegions && regionBarH > 0) {
        const auto markers = ProjectContext::Markers();
        for (const auto& m : markers) {
            if (!m.isRegion || m.endSec <= m.startSec) continue;
            const int x0 = SecToX(m.startSec, w, g_ov.spanSec);
            const int x1 = SecToX(m.endSec, w, g_ov.spanSec);
            if (x1 <= x0) continue;
            const Rgb rc = NativeColorToRgb(m.colorNative, {pal.accent.r, pal.accent.g, pal.accent.b});
            for (int y = 0; y < regionBarH && y < h; ++y) {
                uint32_t* row = px + static_cast<size_t>(y) * w;
                for (int x = x0; x < x1 && x < w; ++x) {
                    row[x] = BlendPixel(row[x], rc.r, rc.g, rc.b, 0.78f);
                }
            }
        }
        const auto chords = HarmonyContext::ChordTimeline();
        const int chordH = (std::max)(2, static_cast<int>(std::lround(2.5 * dpi)));
        if (!chords.empty() && h > chordH + 6) {
            const int cy0 = h - chordH;
            for (size_t ci = 0; ci < chords.size(); ++ci) {
                const auto& c = chords[ci];
                if (c.endSec <= c.startSec) continue;
                const int x0 = SecToX(c.startSec, w, g_ov.spanSec);
                const int x1 = SecToX(c.endSec, w, g_ov.spanSec);
                if (x1 <= x0 + 1) continue;
                const float alpha = (ci % 2 == 0) ? 0.55f : 0.35f;
                for (int y = cy0; y < h; ++y) {
                    uint32_t* row = px + static_cast<size_t>(y) * w;
                    for (int x = x0; x < x1 - 1 && x < w; ++x) {
                        row[x] = BlendPixel(row[x], pal.accent.r, pal.accent.g, pal.accent.b, alpha);
                    }
                }
            }
        }
    }

    // 3. 全局柔和归一化
    float globalMax = 0.001f;
    for (int x = 0; x < w; ++x) {
        globalMax = (std::max)(globalMax, g_ov.peakPos[x]);
        globalMax = (std::max)(globalMax, -g_ov.peakNeg[x]);
    }
    const float normScale = (globalMax > 1.0f) ? (1.0f / globalMax) : (globalMax > 0.25f ? (0.94f / globalMax) : 1.0f);

    // 4. MIDI 密度底纹
    if (g_ov.showMidiDensity && g_ov.midiDensity.size() == static_cast<size_t>(w)) {
        for (int x = 0; x < w; ++x) {
            const float d = std::clamp(g_ov.midiDensity[x], 0.0f, 1.0f);
            if (d <= 0.01f) continue;
            const int span = (std::max)(1, static_cast<int>(std::lround(d * halfH * 0.52f)));
            const int y0 = std::clamp(midY - span, topY, botY);
            const int y1 = std::clamp(midY + span, topY, botY);
            for (int y = y0; y <= y1; ++y) {
                uint32_t& cell = px[static_cast<size_t>(y) * w + x];
                cell = BlendPixel(cell, 118, 154, 214, 0.16f + 0.12f * d);
            }
        }
    }

    // 5. 双层波形（外层 Peak 轮廓 + 内层 RMS 能量核）
    for (int x = 0; x < w; ++x) {
        const float pHi = std::clamp(g_ov.peakPos[x] * normScale, 0.0f, 1.0f);
        const float pLo = std::clamp(-g_ov.peakNeg[x] * normScale, 0.0f, 1.0f);
        if (pHi < 0.0015f && pLo < 0.0015f) continue;

        const float rms = std::clamp(std::sqrt(g_ov.rmsEnergy[x]) * normScale * 0.85f, 0.0f, (std::max)(pHi, pLo));

        Rgb outerCol{pal.waveOuter.r, pal.waveOuter.g, pal.waveOuter.b};
        Rgb innerCol{pal.waveInner.r, pal.waveInner.g, pal.waveInner.b};
        if (g_ov.mode == WaveMode::TrackLayered || g_ov.mode == WaveMode::SelectedOnly) {
            const float cw = g_ov.colorW[x];
            if (cw > 1e-4f) {
                const uint8_t cr = static_cast<uint8_t>(std::clamp(g_ov.colorR[x] / cw, 45.0f, 255.0f));
                const uint8_t cg = static_cast<uint8_t>(std::clamp(g_ov.colorG[x] / cw, 45.0f, 255.0f));
                const uint8_t cb = static_cast<uint8_t>(std::clamp(g_ov.colorB[x] / cw, 45.0f, 255.0f));
                outerCol = {cr, cg, cb};
                innerCol = {
                    static_cast<uint8_t>((std::min)(255, static_cast<int>(cr) + 52)),
                    static_cast<uint8_t>((std::min)(255, static_cast<int>(cg) + 52)),
                    static_cast<uint8_t>((std::min)(255, static_cast<int>(cb) + 52)),
                };
            }
        }

        const int yPeakTop = std::clamp(midY - static_cast<int>(std::lround(pHi * halfH)), topY, midY);
        const int yPeakBot = std::clamp(midY + static_cast<int>(std::lround(pLo * halfH)), midY, botY);
        const int yRmsTop = std::clamp(midY - static_cast<int>(std::lround(rms * halfH)), topY, midY);
        const int yRmsBot = std::clamp(midY + static_cast<int>(std::lround(rms * halfH)), midY, botY);

        for (int y = yPeakTop; y <= yPeakBot; ++y) {
            uint32_t& cell = px[static_cast<size_t>(y) * w + x];
            if (y >= yRmsTop && y <= yRmsBot) {
                cell = BlendPixel(cell, innerCol.r, innerCol.g, innerCol.b, 0.90f);
            } else {
                cell = BlendPixel(cell, outerCol.r, outerCol.g, outerCol.b, 0.72f);
            }
        }
    }
}

void BeginWaveRebuild() {
    if (!g_ov.waveHwnd || !IsWindow(g_ov.waveHwnd)) return;
    RECT rc{};
    GetClientRect(g_ov.waveHwnd, &rc);
    const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

    g_ov.cachedW = w;
    g_ov.cachedH = h;
    g_ov.spanSec = ComputeOverviewSpanSec();

    g_ov.peakPos.assign(static_cast<size_t>(w), 0.0f);
    g_ov.peakNeg.assign(static_cast<size_t>(w), 0.0f);
    g_ov.rmsEnergy.assign(static_cast<size_t>(w), 0.0f);
    g_ov.colorR.assign(static_cast<size_t>(w), 0.0f);
    g_ov.colorG.assign(static_cast<size_t>(w), 0.0f);
    g_ov.colorB.assign(static_cast<size_t>(w), 0.0f);
    g_ov.colorW.assign(static_cast<size_t>(w), 0.0f);
    g_ov.midiDensity.assign(static_cast<size_t>(w), 0.0f);

    g_ov.pendingJobs.clear();
    g_ov.nextJobIdx = 0;
    g_ov.buildingStateCount = GetProjectStateChangeCount ? GetProjectStateChangeCount(nullptr) : 0;
    g_ov.dirtyWave = false;

    if (!CountTracks || !GetTrack || !CountTrackMediaItems || !GetTrackMediaItem) {
        RasterizeBackgroundWave();
        InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
        return;
    }

    const int trackCount = CountTracks(nullptr);
    bool anySolo = false;
    for (int ti = 0; ti < trackCount; ++ti) {
        if (MediaTrack* tr = GetTrack(nullptr, ti)) {
            if (GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(tr, "I_SOLO") > 0.5) {
                anySolo = true;
                break;
            }
        }
    }

    for (int ti = 0; ti < trackCount; ++ti) {
        MediaTrack* tr = GetTrack(nullptr, ti);
        if (!tr) continue;

        const bool isSelected = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(tr, "I_SELECTED") > 0.5;
        if (g_ov.mode == WaveMode::SelectedOnly && !isSelected) continue;

        const bool isMuted = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(tr, "B_MUTE") > 0.5;
        const bool isSolo = GetMediaTrackInfo_Value && GetMediaTrackInfo_Value(tr, "I_SOLO") > 0.5;
        if (g_ov.mode != WaveMode::SelectedOnly) {
            if (isMuted) continue;
            if (anySolo && !isSolo) continue;
        }

        const double trVol = GetMediaTrackInfo_Value ? std::clamp(GetMediaTrackInfo_Value(tr, "D_VOL"), 0.0, 4.0) : 1.0;
        if (trVol <= 1e-4) continue;

        const int trColorNative = GetTrackColor ? GetTrackColor(tr) : 0;
        const Rgb trRgb = NativeColorToRgb(trColorNative, {92, 168, 240});

        const int itemCount = CountTrackMediaItems(tr);
        for (int ii = 0; ii < itemCount; ++ii) {
            MediaItem* item = GetTrackMediaItem(tr, ii);
            if (!item) continue;
            if (GetMediaItemInfo_Value && GetMediaItemInfo_Value(item, "B_MUTE") > 0.5) continue;

            MediaItem_Take* take = GetActiveTake ? GetActiveTake(item) : nullptr;
            if (!take) continue;

            const double pos = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_POSITION") : 0.0;
            const double len = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_LENGTH") : 0.0;
            if (len <= 0.005 || pos >= g_ov.spanSec) continue;

            const double itemVol = GetMediaItemInfo_Value ? std::clamp(GetMediaItemInfo_Value(item, "D_VOL"), 0.0, 4.0) : 1.0;
            const double takeVol = GetMediaItemTakeInfo_Value ? std::fabs(GetMediaItemTakeInfo_Value(take, "D_VOL")) : 1.0;
            const double fadeIn = GetMediaItemInfo_Value ? (std::max)(0.0, GetMediaItemInfo_Value(item, "D_FADEINLEN")) : 0.0;
            const double fadeOut = GetMediaItemInfo_Value ? (std::max)(0.0, GetMediaItemInfo_Value(item, "D_FADEOUTLEN")) : 0.0;
            const bool isMidi = TakeIsMIDI ? TakeIsMIDI(take) : false;

            if (isMidi && !g_ov.showMidiDensity) continue;

            PendingTakeJob job{};
            job.take = take;
            job.itemStartSec = pos;
            job.itemLenSec = len;
            job.fadeInSec = fadeIn;
            job.fadeOutSec = fadeOut;
            job.gain = trVol * itemVol * takeVol;
            job.color = trRgb;
            job.isMidi = isMidi;
            g_ov.pendingJobs.push_back(job);
        }
    }

    if (g_ov.pendingJobs.empty()) {
        RasterizeBackgroundWave();
        InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
    }
}

void ProcessPendingTakeJobsStep() {
    if (g_ov.nextJobIdx >= g_ov.pendingJobs.size()) return;
    const int curState = GetProjectStateChangeCount ? GetProjectStateChangeCount(nullptr) : 0;
    if (curState != g_ov.buildingStateCount) {
        g_ov.pendingJobs.clear();
        g_ov.nextJobIdx = 0;
        g_ov.dirtyWave = true;
        return;
    }

    const int w = g_ov.cachedW;
    if (w <= 1 || g_ov.spanSec <= 1e-6) {
        g_ov.pendingJobs.clear();
        return;
    }

    LARGE_INTEGER freq{}, t0{}, tNow{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    constexpr double kBudgetSec = 0.004; // 单帧严格控制在 4ms 内

    std::vector<double> peakBuf;
    bool anySampled = false;

    while (g_ov.nextJobIdx < g_ov.pendingJobs.size()) {
        const PendingTakeJob& job = g_ov.pendingJobs[g_ov.nextJobIdx++];
        const double clipStart = (std::max)(0.0, job.itemStartSec);
        const double clipEnd = (std::min)(g_ov.spanSec, job.itemStartSec + job.itemLenSec);
        if (clipEnd <= clipStart) continue;

        const int x0 = SecToX(clipStart, w, g_ov.spanSec);
        const int x1 = SecToX(clipEnd, w, g_ov.spanSec);
        const int spanPx = (std::max)(1, x1 - x0 + 1);

        if (job.isMidi) {
            int noteCount = 0;
            if (MIDI_CountEvts) {
                MIDI_CountEvts(job.take, &noteCount, nullptr, nullptr);
            }
            if (noteCount > 0) {
                const float density = std::clamp(
                    static_cast<float>(noteCount) / (std::max)(8.0f, static_cast<float>(job.itemLenSec * 6.0)),
                    0.15f, 0.85f);
                for (int x = x0; x <= x1 && x < w; ++x) {
                    g_ov.midiDensity[x] = (std::max)(g_ov.midiDensity[x], density);
                }
                anySampled = true;
            }
        } else if (GetMediaItemTake_Peaks) {
            const double secPerPx = g_ov.spanSec / static_cast<double>(w - 1);
            const double peakRate = 1.0 / (std::max)(1e-5, secPerPx);
            constexpr int kCh = 2;
            peakBuf.assign(static_cast<size_t>(spanPx) * kCh * 2 + 16, 0.0);
            const int ret = GetMediaItemTake_Peaks(job.take, peakRate, clipStart, kCh, spanPx, 0, peakBuf.data());
            const int outSamples = ret & 0xFFFFF;
            if (outSamples > 0) {
                const int gotN = (std::min)(outSamples, spanPx);
                for (int i = 0; i < gotN; ++i) {
                    const int x = x0 + i;
                    if (x < 0 || x >= w) continue;

                    const double tInItem = (clipStart - job.itemStartSec) + i * secPerPx;
                    double fade = 1.0;
                    if (job.fadeInSec > 1e-4 && tInItem < job.fadeInSec) {
                        fade *= std::clamp(tInItem / job.fadeInSec, 0.0, 1.0);
                    }
                    const double tFromEnd = job.itemLenSec - tInItem;
                    if (job.fadeOutSec > 1e-4 && tFromEnd < job.fadeOutSec) {
                        fade *= std::clamp(tFromEnd / job.fadeOutSec, 0.0, 1.0);
                    }
                    const float g = static_cast<float>(job.gain * fade);
                    if (g <= 1e-4f) continue;

                    const double max0 = peakBuf[static_cast<size_t>(i) * kCh + 0];
                    const double max1 = peakBuf[static_cast<size_t>(i) * kCh + 1];
                    const double min0 = peakBuf[static_cast<size_t>(spanPx) * kCh + static_cast<size_t>(i) * kCh + 0];
                    const double min1 = peakBuf[static_cast<size_t>(spanPx) * kCh + static_cast<size_t>(i) * kCh + 1];

                    const float hi = static_cast<float>((std::max)(max0, max1)) * g;
                    const float lo = static_cast<float>((std::min)(min0, min1)) * g;
                    const float mag = (std::max)(std::fabs(hi), std::fabs(lo));
                    if (mag <= 1e-5f) continue;

                    if (g_ov.mode == WaveMode::MasterMix) {
                        g_ov.peakPos[x] += (std::max)(0.0f, hi) * 0.78f;
                        g_ov.peakNeg[x] += (std::min)(0.0f, lo) * 0.78f;
                        g_ov.rmsEnergy[x] += mag * mag * 0.45f;
                    } else {
                        g_ov.peakPos[x] = (std::max)(g_ov.peakPos[x], hi);
                        g_ov.peakNeg[x] = (std::min)(g_ov.peakNeg[x], lo);
                        g_ov.rmsEnergy[x] = (std::max)(g_ov.rmsEnergy[x], mag * mag * 0.55f);
                        g_ov.colorR[x] += static_cast<float>(job.color.r) * mag;
                        g_ov.colorG[x] += static_cast<float>(job.color.g) * mag;
                        g_ov.colorB[x] += static_cast<float>(job.color.b) * mag;
                        g_ov.colorW[x] += mag;
                    }
                }
                anySampled = true;
            }
        }

        QueryPerformanceCounter(&tNow);
        const double elapsed = static_cast<double>(tNow.QuadPart - t0.QuadPart) / static_cast<double>(freq.QuadPart);
        if (elapsed >= kBudgetSec) break;
    }

    if (anySampled || g_ov.nextJobIdx >= g_ov.pendingJobs.size()) {
        RasterizeBackgroundWave();
        if (g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
            InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
        }
    }
}

void PaintOverview(HWND hwnd) {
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

    if (!g_ov.frameSurface.Ensure(hdc, w, h)) {
        EndPaint(hwnd, &ps);
        return;
    }

    // 1. 静态波形缓存背景（O(1)）
    if (g_ov.bgSurface.memDc && g_ov.bgSurface.width == w && g_ov.bgSurface.height == h) {
        BitBlt(g_ov.frameSurface.memDc, 0, 0, w, h, g_ov.bgSurface.memDc, 0, 0, SRCCOPY);
    } else {
        const Rgb bg = ThemeBgColor();
        const uint32_t bgPacked = PackBgra(bg.r, bg.g, bg.b, 255);
        std::fill(g_ov.frameSurface.pixels, g_ov.frameSurface.pixels + static_cast<size_t>(w) * h, bgPacked);
    }

    uint32_t* px = g_ov.frameSurface.pixels;
    const double dpi = GetWindowDpiScale(hwnd);

    // 2. 循环/时间选区高亮
    double loopStart = 0.0, loopEnd = 0.0;
    if (GetSet_LoopTimeRange2) {
        GetSet_LoopTimeRange2(nullptr, false, false, &loopStart, &loopEnd, false);
    }
    if (loopEnd > loopStart + 0.001) {
        const int lx0 = SecToX(loopStart, w, g_ov.spanSec);
        const int lx1 = SecToX(loopEnd, w, g_ov.spanSec);
        for (int y = 0; y < h; ++y) {
            uint32_t* row = px + static_cast<size_t>(y) * w;
            for (int x = lx0; x <= lx1 && x < w; ++x) {
                row[x] = BlendPixel(row[x], 80, 162, 255, 0.16f);
            }
        }
    }

    // 3. 当前主编排视野框（与原生 Navigator 一致的白框直接操纵区）
    double v0 = 0.0, v1 = 0.0;
    if (GetSet_ArrangeView2) {
        GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
    }
    if (v1 > v0) {
        int vx0 = SecToX(v0, w, g_ov.spanSec);
        int vx1 = SecToX(v1, w, g_ov.spanSec);
        if (vx1 - vx0 < 8) vx1 = (std::min)(w - 1, vx0 + 8);

        for (int y = 0; y < h; ++y) {
            uint32_t* row = px + static_cast<size_t>(y) * w;
            for (int x = 0; x < vx0; ++x) row[x] = BlendPixel(row[x], 0, 0, 0, 0.34f);
            for (int x = vx1 + 1; x < w; ++x) row[x] = BlendPixel(row[x], 0, 0, 0, 0.34f);
        }

        const int borderPx = (std::max)(1, static_cast<int>(std::lround(1.5 * dpi)));
        const int handleW = (std::max)(3, static_cast<int>(std::lround(4.0 * dpi)));
        for (int y = 0; y < h; ++y) {
            uint32_t* row = px + static_cast<size_t>(y) * w;
            const bool isTopBot = (y < borderPx || y >= h - borderPx);
            for (int x = vx0; x <= vx1 && x < w; ++x) {
                if (isTopBot) {
                    row[x] = BlendPixel(row[x], 235, 240, 248, 0.88f);
                } else if (x < vx0 + borderPx) {
                    const float a = (g_ov.hoverZone == 2 || g_ov.dragKind == DragKind::ResizeLeft) ? 1.0f : 0.90f;
                    row[x] = BlendPixel(row[x], 110, 200, 255, a);
                } else if (x > vx1 - borderPx) {
                    const float a = (g_ov.hoverZone == 3 || g_ov.dragKind == DragKind::ResizeRight) ? 1.0f : 0.90f;
                    row[x] = BlendPixel(row[x], 110, 200, 255, a);
                } else if (g_ov.hoverZone == 2 && x < vx0 + handleW) {
                    row[x] = BlendPixel(row[x], 110, 200, 255, 0.35f);
                } else if (g_ov.hoverZone == 3 && x > vx1 - handleW) {
                    row[x] = BlendPixel(row[x], 110, 200, 255, 0.35f);
                } else {
                    row[x] = BlendPixel(row[x], 255, 255, 255, 0.05f);
                }
            }
        }
    }

    // 4. 编辑光标与听感对齐实时播放头
    const auto& pal = rmf::theme::CurrentPalette();
    const double editSec = ProjectContext::LiveEditCursorSec(nullptr);
    const int editX = SecToX(editSec, w, g_ov.spanSec);
    if (editX >= 0 && editX < w) {
        for (int y = 0; y < h; ++y) {
            uint32_t& c = px[static_cast<size_t>(y) * w + editX];
            c = BlendPixel(c, pal.editCursor.r, pal.editCursor.g, pal.editCursor.b, 0.85f);
        }
    }

    const int playState = ProjectContext::LivePlayState(nullptr);
    if (ProjectContext::IsPlayheadVisible(playState)) {
        const double playSec = ProjectContext::LivePlayPosSec(nullptr);
        const int playX = SecToX(playSec, w, g_ov.spanSec);
        const bool isRec = (playState & 4) != 0;
        const uint8_t pr = isRec ? pal.recRed.r : pal.playhead.r;
        const uint8_t pg = isRec ? pal.recRed.g : pal.playhead.g;
        const uint8_t pb = isRec ? pal.recRed.b : pal.playhead.b;
        const int lineW = (std::max)(1, static_cast<int>(std::lround(1.5 * dpi)));
        for (int dx = 0; dx < lineW; ++dx) {
            const int x = playX + dx;
            if (x < 0 || x >= w) continue;
            for (int y = 0; y < h; ++y) {
                px[static_cast<size_t>(y) * w + x] = PackBgra(pr, pg, pb, 255);
            }
        }
    }

    BitBlt(hdc, 0, 0, w, h, g_ov.frameSurface.memDc, 0, 0, SRCCOPY);
    EndPaint(hwnd, &ps);
}

int HitTestViewportZone(HWND hwnd, int mx) noexcept {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = static_cast<int>(rc.right - rc.left);
    if (w <= 1 || !GetSet_ArrangeView2) return 0;
    double v0 = 0.0, v1 = 0.0;
    GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
    if (v1 <= v0) return 0;
    const int vx0 = SecToX(v0, w, g_ov.spanSec);
    const int vx1 = SecToX(v1, w, g_ov.spanSec);
    const int edgeTol = (std::max)(5, static_cast<int>(std::lround(6.0 * GetWindowDpiScale(hwnd))));
    if (std::abs(mx - vx0) <= edgeTol) return 2;
    if (std::abs(mx - vx1) <= edgeTol) return 3;
    if (mx > vx0 && mx < vx1) return 1;
    return 0;
}

void ShowWaveformContextMenu(HWND hwnd, int screenX, int screenY) {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING, 100, L"🧭  原生导航器");
    AppendMenuW(menu, MF_STRING | (g_ov.mode == WaveMode::MasterMix ? MF_CHECKED : 0), 101, L"🌊  混合总波形");
    AppendMenuW(menu, MF_STRING | (g_ov.mode == WaveMode::TrackLayered ? MF_CHECKED : 0), 102, L"🎨  轨色分层波形");
    AppendMenuW(menu, MF_STRING | (g_ov.mode == WaveMode::SelectedOnly ? MF_CHECKED : 0), 103, L"🎯  仅选中轨道");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (g_ov.showMidiDensity ? MF_CHECKED : 0), 201, L"🎹  MIDI 密度底纹");
    AppendMenuW(menu, MF_STRING | (g_ov.showRegions ? MF_CHECKED : 0), 202, L"🚩  区域色带");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 301, L"🔍  适配全工程");
    AppendMenuW(menu, MF_STRING, 302, L"🔄  刷新波形");

    NativeUi::PreparePopup(hwnd, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, screenX, screenY, hwnd, nullptr);
    DestroyMenu(menu);

    switch (cmd) {
        case 100:
            SetWaveformState(false);
            break;
        case 101: {
            const WaveMode m = WaveMode::MasterMix;
            SetWaveformState(true, &m);
            break;
        }
        case 102: {
            const WaveMode m = WaveMode::TrackLayered;
            SetWaveformState(true, &m);
            break;
        }
        case 103: {
            const WaveMode m = WaveMode::SelectedOnly;
            SetWaveformState(true, &m);
            break;
        }
        case 201:
            g_ov.showMidiDensity = !g_ov.showMidiDensity;
            StateStore::SetBool("wave_overview_midi", g_ov.showMidiDensity, true);
            g_ov.dirtyWave = true;
            break;
        case 202:
            g_ov.showRegions = !g_ov.showRegions;
            StateStore::SetBool("wave_overview_regions", g_ov.showRegions, true);
            RasterizeBackgroundWave();
            InvalidateRect(hwnd, nullptr, FALSE);
            break;
        case 301:
            if (Main_OnCommandEx) Main_OnCommandEx(kCmdZoomOutProject, 0, nullptr);
            break;
        case 302:
            g_ov.dirtyWave = true;
            break;
        default:
            break;
    }
}

bool HandleInjectedNavMenuCmd(UINT cmd) {
    if (cmd == kNavMenuCmdNative) {
        SetWaveformState(false);
        return true;
    }
    if (cmd == kNavMenuCmdMaster) {
        const WaveMode m = WaveMode::MasterMix;
        SetWaveformState(true, &m);
        return true;
    }
    if (cmd == kNavMenuCmdLayered) {
        const WaveMode m = WaveMode::TrackLayered;
        SetWaveformState(true, &m);
        return true;
    }
    if (cmd == kNavMenuCmdSelected) {
        const WaveMode m = WaveMode::SelectedOnly;
        SetWaveformState(true, &m);
        return true;
    }
    return false;
}

bool IsTargetNativeNavigatorMenu(HWND ownerHwnd) noexcept {
    if (!g_modEnabled.load(std::memory_order_acquire)) return false;
    if (!g_ov.navCtl || !IsWindow(g_ov.navCtl)) return false;
    if (ownerHwnd == g_ov.waveHwnd) return false;
    if (g_ov.inNavContextMenu) return true;
    if (ownerHwnd == g_ov.navCtl) return true;
    if (g_ov.navDlg && ownerHwnd == g_ov.navDlg) return true;
    return false;
}

void InjectNavigatorModeMenuItems(HMENU hMenu, HWND ownerHwnd) {
    if (!hMenu) return;
    if (GetMenuState(hMenu, kNavMenuCmdNative, MF_BYCOMMAND) != static_cast<UINT>(-1)) {
        return; // 已注入，避免重复
    }
    UINT pos = 0;
    InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_STRING | (!g_ov.waveformActive ? MF_CHECKED : 0),
                kNavMenuCmdNative, L"🧭  原生导航器");
    InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_STRING | (g_ov.waveformActive && g_ov.mode == WaveMode::MasterMix ? MF_CHECKED : 0),
                kNavMenuCmdMaster, L"🌊  混合总波形");
    InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_STRING | (g_ov.waveformActive && g_ov.mode == WaveMode::TrackLayered ? MF_CHECKED : 0),
                kNavMenuCmdLayered, L"🎨  轨色分层波形");
    InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_STRING | (g_ov.waveformActive && g_ov.mode == WaveMode::SelectedOnly ? MF_CHECKED : 0),
                kNavMenuCmdSelected, L"🎯  仅选中轨道");
    InsertMenuW(hMenu, pos++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
    NativeUi::PreparePopup(ownerHwnd, hMenu);
}

BOOL WINAPI Hook_NavigatorTrackPopupMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_navTpmHook);
    auto orig = g_navTpmHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;
    if (!guard.ShouldRun() || !hMenu || !IsTargetNativeNavigatorMenu(hWnd)) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    InjectNavigatorModeMenuItems(hMenu, hWnd);
    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    if ((uFlags & TPM_RETURNCMD) != 0 && ret != 0) {
        if (HandleInjectedNavMenuCmd(static_cast<UINT>(ret))) {
            return 0;
        }
    }
    return ret;
}

BOOL WINAPI Hook_NavigatorTrackPopupMenuEx(
    HMENU hMenu, UINT uFlags, int x, int y, HWND hWnd, LPTPMPARAMS lptpm) {
    ScopedHookCall guard(g_navTpmExHook);
    auto orig = g_navTpmExHook.Next<TrackPopupMenuExFn>();
    if (!orig) return FALSE;
    if (!guard.ShouldRun() || !hMenu || !IsTargetNativeNavigatorMenu(hWnd)) {
        return orig(hMenu, uFlags, x, y, hWnd, lptpm);
    }

    InjectNavigatorModeMenuItems(hMenu, hWnd);
    const BOOL ret = orig(hMenu, uFlags, x, y, hWnd, lptpm);
    if ((uFlags & TPM_RETURNCMD) != 0 && ret != 0) {
        if (HandleInjectedNavMenuCmd(static_cast<UINT>(ret))) {
            return 0;
        }
    }
    return ret;
}

bool OnNavPreCommand2(KbdSectionInfo* /*sec*/, int command, int /*val*/, int /*val2*/, int /*relmode*/, HWND /*hwnd*/) {
    if (command >= static_cast<int>(kNavMenuCmdNative) && command <= static_cast<int>(kNavMenuCmdSelected)) {
        return HandleInjectedNavMenuCmd(static_cast<UINT>(command));
    }
    return false;
}

void ApplyNavClipStyle(HWND navCtl, bool enable) {
    if (!navCtl || !IsWindow(navCtl)) return;
    if (enable) {
        if (!g_ov.navClipApplied) {
            const LONG_PTR st = GetWindowLongPtrW(navCtl, GWL_STYLE);
            g_ov.navHadClipChildren = (st & WS_CLIPCHILDREN) != 0;
            if (!g_ov.navHadClipChildren) {
                SetWindowLongPtrW(navCtl, GWL_STYLE, st | WS_CLIPCHILDREN);
            }
            g_ov.navClipApplied = true;
        }
    } else if (g_ov.navClipApplied) {
        if (!g_ov.navHadClipChildren) {
            const LONG_PTR st = GetWindowLongPtrW(navCtl, GWL_STYLE);
            if ((st & WS_CLIPCHILDREN) != 0) {
                SetWindowLongPtrW(navCtl, GWL_STYLE, st & ~static_cast<LONG_PTR>(WS_CLIPCHILDREN));
            }
        }
        g_ov.navClipApplied = false;
        g_ov.navHadClipChildren = false;
    }
}

void SyncCanvasBounds() {
    if (!g_ov.navCtl || !IsWindow(g_ov.navCtl) || !g_ov.waveHwnd || !IsWindow(g_ov.waveHwnd)) return;
    RECT rc{};
    GetClientRect(g_ov.navCtl, &rc);
    const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
    RECT crc{};
    GetClientRect(g_ov.waveHwnd, &crc);
    if ((crc.right - crc.left) != w || (crc.bottom - crc.top) != h) {
        SetWindowPos(g_ov.waveHwnd, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_NOCOPYBITS);
    }
}

void ApplyViewMode() {
    if (!g_ov.navCtl || !IsWindow(g_ov.navCtl) || !g_ov.waveHwnd || !IsWindow(g_ov.waveHwnd)) return;
    const bool showWave = g_modEnabled.load(std::memory_order_acquire) && g_ov.waveformActive;
    if (showWave) {
        ApplyNavClipStyle(g_ov.navCtl, true);
        SyncCanvasBounds();
        RECT rc{};
        GetClientRect(g_ov.waveHwnd, &rc);
        const int w = static_cast<int>(rc.right - rc.left);
        const int h = static_cast<int>(rc.bottom - rc.top);
        if (w > 0 && h > 0 && (g_ov.dirtyWave || g_ov.cachedW != w || g_ov.cachedH != h)) {
            BeginWaveRebuild();
            if (g_ov.nextJobIdx < g_ov.pendingJobs.size()) {
                ProcessPendingTakeJobsStep();
            }
        }
        if (!IsWindowVisible(g_ov.waveHwnd)) {
            ShowWindow(g_ov.waveHwnd, SW_SHOWNA);
        }
        RedrawWindow(g_ov.waveHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    } else {
        if (GetCapture() == g_ov.waveHwnd) ReleaseCapture();
        g_ov.dragKind = DragKind::None;
        g_ov.hoverZone = 0;
        if (IsWindowVisible(g_ov.waveHwnd)) {
            ShowWindow(g_ov.waveHwnd, SW_HIDE);
        }
        ApplyNavClipStyle(g_ov.navCtl, false);
        InvalidateRect(g_ov.navCtl, nullptr, TRUE);
    }
}

LRESULT CALLBACK WaveCanvasWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintOverview(hwnd);
            return 0;
        case WM_SIZE:
            g_ov.resizeDebounceTick = GetTickCount64() + 90;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                const int zone = HitTestViewportZone(hwnd, pt.x);
                if (zone == 2 || zone == 3) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
                if (zone == 1) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEALL));
                    return TRUE;
                }
                SetCursor(LoadCursorW(nullptr, IDC_ARROW));
                return TRUE;
            }
            break;
        }
        case WM_MOUSEMOVE: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = static_cast<int>(rc.right - rc.left);
            if (g_ov.dragKind == DragKind::None) {
                const int nextZone = HitTestViewportZone(hwnd, mx);
                if (nextZone != g_ov.hoverZone) {
                    g_ov.hoverZone = nextZone;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            const double curSec = XToSec(mx, w, g_ov.spanSec);
            if (GetSet_ArrangeView2) {
                double n0 = g_ov.dragOrigViewStart;
                double n1 = g_ov.dragOrigViewEnd;
                const double origSpan = (std::max)(0.2, n1 - n0);
                if (g_ov.dragKind == DragKind::PanViewport) {
                    const double delta = curSec - g_ov.dragAnchorSec;
                    n0 = std::clamp(n0 + delta, 0.0, (std::max)(0.0, g_ov.spanSec - origSpan));
                    n1 = n0 + origSpan;
                } else if (g_ov.dragKind == DragKind::ResizeLeft) {
                    n0 = std::clamp(curSec, 0.0, n1 - 0.2);
                } else if (g_ov.dragKind == DragKind::ResizeRight) {
                    n1 = std::clamp(curSec, n0 + 0.2, g_ov.spanSec);
                } else if (g_ov.dragKind == DragKind::ScrubSeek) {
                    n0 = std::clamp(curSec - origSpan * 0.5, 0.0, (std::max)(0.0, g_ov.spanSec - origSpan));
                    n1 = n0 + origSpan;
                    if (SetEditCurPos2) SetEditCurPos2(nullptr, curSec, false, false);
                }
                GetSet_ArrangeView2(nullptr, true, 0, 0, &n0, &n1);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetCapture(hwnd);
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = static_cast<int>(rc.right - rc.left);
            double v0 = 0.0, v1 = 10.0;
            if (GetSet_ArrangeView2) GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
            g_ov.dragOrigViewStart = v0;
            g_ov.dragOrigViewEnd = v1;
            g_ov.dragAnchorSec = XToSec(mx, w, g_ov.spanSec);

            const int zone = HitTestViewportZone(hwnd, mx);
            if (zone == 2) {
                g_ov.dragKind = DragKind::ResizeLeft;
            } else if (zone == 3) {
                g_ov.dragKind = DragKind::ResizeRight;
            } else if (zone == 1) {
                g_ov.dragKind = DragKind::PanViewport;
            } else {
                g_ov.dragKind = DragKind::ScrubSeek;
                const double span = (std::max)(0.2, v1 - v0);
                double n0 = std::clamp(g_ov.dragAnchorSec - span * 0.5, 0.0, (std::max)(0.0, g_ov.spanSec - span));
                double n1 = n0 + span;
                if (GetSet_ArrangeView2) GetSet_ArrangeView2(nullptr, true, 0, 0, &n0, &n1);
                if (SetEditCurPos2) SetEditCurPos2(nullptr, g_ov.dragAnchorSec, false, false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP:
            if (g_ov.dragKind != DragKind::None) {
                g_ov.dragKind = DragKind::None;
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            return 0;
        case WM_CAPTURECHANGED:
            g_ov.dragKind = DragKind::None;
            return 0;
        case WM_LBUTTONDBLCLK:
            if (Main_OnCommandEx) Main_OnCommandEx(kCmdZoomOutProject, 0, nullptr);
            return 0;
        case WM_MBUTTONDOWN:
            ToggleNavigatorWaveform(false);
            return 0;
        case WM_MBUTTONUP:
            return 0;
        case WM_MOUSEWHEEL: {
            if (!GetSet_ArrangeView2) return 0;
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ScreenToClient(hwnd, &pt);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = static_cast<int>(rc.right - rc.left);
            const double anchorSec = XToSec(pt.x, w, g_ov.spanSec);

            double v0 = 0.0, v1 = 10.0;
            GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
            const double curSpan = (std::max)(0.2, v1 - v0);
            const double factor = (delta > 0) ? 0.78 : 1.28;
            const double nextSpan = std::clamp(curSpan * factor, 0.25, g_ov.spanSec);
            const double ratio = std::clamp((anchorSec - v0) / curSpan, 0.0, 1.0);
            double n0 = std::clamp(anchorSec - nextSpan * ratio, 0.0, (std::max)(0.0, g_ov.spanSec - nextSpan));
            double n1 = n0 + nextSpan;
            GetSet_ArrangeView2(nullptr, true, 0, 0, &n0, &n1);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ClientToScreen(hwnd, &pt);
            ShowWaveformContextMenu(hwnd, pt.x, pt.y);
            return 0;
        }
        case WM_DESTROY:
            if (g_ov.waveHwnd == hwnd) {
                g_ov.waveHwnd = nullptr;
            }
            g_ov.dragKind = DragKind::None;
            g_ov.hoverZone = 0;
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK NavCtlSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR /*ref*/) {
    if (msg == WM_NCDESTROY) {
        g_ov.navClipApplied = false;
        g_ov.navHadClipChildren = false;
        if (g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
            DestroyWindow(g_ov.waveHwnd);
        }
        g_ov.waveHwnd = nullptr;
        if (g_ov.navCtl == hwnd) g_ov.navCtl = nullptr;
        RemoveWindowSubclass(hwnd, NavCtlSubclassProc, uid);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }

    if (msg == WM_COMMAND && HandleInjectedNavMenuCmd(static_cast<UINT>(LOWORD(wp)))) {
        return 0;
    }

    // 原生导航器模式下：中键一键切换至总波形视图
    if (g_modEnabled.load(std::memory_order_acquire) && !g_ov.waveformActive) {
        if (msg == WM_MBUTTONDOWN) {
            ToggleNavigatorWaveform(false);
            return 0;
        }
        if (msg == WM_MBUTTONUP) {
            return 0;
        }
    }

    // 追踪原生导航器右键菜单生命周期，确保精确识别宿主弹出菜单
    if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU) {
        const bool prevInMenu = g_ov.inNavContextMenu;
        g_ov.inNavContextMenu = true;
        const LRESULT ret = DefSubclassProc(hwnd, msg, wp, lp);
        g_ov.inNavContextMenu = prevInMenu;
        return ret;
    }

    // 总波形激活时吃掉 REAPERnavctl 自身底层重绘，杜绝 GDI 互相冲刷闪烁
    const bool waveCovering = g_modEnabled.load(std::memory_order_acquire) &&
                              g_ov.waveformActive &&
                              g_ov.waveHwnd && IsWindow(g_ov.waveHwnd) && IsWindowVisible(g_ov.waveHwnd);
    if (waveCovering) {
        if (msg == WM_ERASEBKGND) return 1;
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }

    if (msg == WM_SIZE || msg == WM_WINDOWPOSCHANGED) {
        const LRESULT ret = DefSubclassProc(hwnd, msg, wp, lp);
        SyncCanvasBounds();
        return ret;
    }

    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK NavDlgSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR /*ref*/) {
    if (msg == WM_NCDESTROY) {
        if (g_ov.navDlg == hwnd) g_ov.navDlg = nullptr;
        RemoveWindowSubclass(hwnd, NavDlgSubclassProc, uid);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (msg == WM_COMMAND && HandleInjectedNavMenuCmd(static_cast<UINT>(LOWORD(wp)))) {
        return 0;
    }
    if (msg == WM_RBUTTONDOWN || msg == WM_RBUTTONUP || msg == WM_CONTEXTMENU) {
        const bool prevInMenu = g_ov.inNavContextMenu;
        g_ov.inNavContextMenu = true;
        const LRESULT ret = DefSubclassProc(hwnd, msg, wp, lp);
        g_ov.inNavContextMenu = prevInMenu;
        return ret;
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void DetachNavigator(bool isProcessTerminating) {
    if (!isProcessTerminating) {
        if (g_ov.navCtl && IsWindow(g_ov.navCtl)) {
            ApplyNavClipStyle(g_ov.navCtl, false);
        }
        if (g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
            DestroyWindow(g_ov.waveHwnd);
        }
        if (g_ov.navCtl && IsWindow(g_ov.navCtl)) {
            RemoveWindowSubclass(g_ov.navCtl, NavCtlSubclassProc, kNavCtlSubclassId);
            InvalidateRect(g_ov.navCtl, nullptr, TRUE);
        }
        if (g_ov.navDlg && IsWindow(g_ov.navDlg)) {
            RemoveWindowSubclass(g_ov.navDlg, NavDlgSubclassProc, kNavDlgSubclassId);
        }
    }
    g_ov.waveHwnd = nullptr;
    g_ov.navCtl = nullptr;
    g_ov.navDlg = nullptr;
    g_ov.navClipApplied = false;
    g_ov.navHadClipChildren = false;
    g_ov.inNavContextMenu = false;
}

HWND FindNavCtlUnderRoot(HWND root) noexcept {
    if (!root || !IsWindow(root)) return nullptr;
    HWND found = nullptr;
    EnumChildWindows(
        root,
        [](HWND ch, LPARAM lp) -> BOOL {
            wchar_t cls[64] = {};
            if (GetClassNameW(ch, cls, static_cast<int>(std::size(cls))) > 0 &&
                _wcsicmp(cls, L"REAPERnavctl") == 0) {
                *reinterpret_cast<HWND*>(lp) = ch;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}

HWND FindNativeNavigatorControl() noexcept {
    if (g_ov.navCtl && IsWindow(g_ov.navCtl)) return g_ov.navCtl;
    if (HWND mainHwnd = ReaperBridge::MainHwnd()) {
        if (HWND docked = FindNavCtlUnderRoot(mainHwnd)) return docked;
    }
    // 兼顾独立浮动状态的原生导航器窗口
    HWND floating = nullptr;
    const DWORD mainTid = ReaperBridge::MainThreadId() ? ReaperBridge::MainThreadId() : GetCurrentThreadId();
    EnumThreadWindows(
        mainTid,
        [](HWND top, LPARAM lp) -> BOOL {
            if (top == ReaperBridge::MainHwnd()) return TRUE;
            if (HWND ctl = FindNavCtlUnderRoot(top)) {
                *reinterpret_cast<HWND*>(lp) = ctl;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&floating));
    return floating;
}

void EnsureCanvasClassRegistered() {
    static bool registered = false;
    if (registered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WaveCanvasWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kCanvasWndClass;
    if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
        registered = true;
    }
}

bool EnsureNavigatorAttached() {
    HWND ctl = FindNativeNavigatorControl();
    if (!ctl || !IsWindow(ctl)) return false;

    if (g_ov.navCtl == ctl && g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
        SyncCanvasBounds();
        return true;
    }

    DetachNavigator(false);
    EnsureCanvasClassRegistered();

    RECT rc{};
    GetClientRect(ctl, &rc);
    const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

    HWND cv = CreateWindowExW(
        0, kCanvasWndClass, L"",
        WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, w, h,
        ctl, nullptr, ReaperBridge::SelfInstance(), nullptr);
    if (!cv) return false;

    g_ov.navCtl = ctl;
    g_ov.waveHwnd = cv;
    SetWindowSubclass(ctl, NavCtlSubclassProc, kNavCtlSubclassId, 0);

    HWND dlg = GetParent(ctl);
    if (dlg && IsWindow(dlg) && dlg != ReaperBridge::MainHwnd()) {
        g_ov.navDlg = dlg;
        SetWindowSubclass(dlg, NavDlgSubclassProc, kNavDlgSubclassId, 0);
    }

    ApplyViewMode();
    return true;
}

bool IsNavigatorVisible() noexcept {
    if (g_ov.navCtl && IsWindow(g_ov.navCtl)) {
        return IsWindowVisible(g_ov.navCtl) != FALSE;
    }
    return GetToggleCommandState && GetToggleCommandState(kCmdShowNavigator) == 1;
}

void SetWaveformState(bool active, const WaveMode* optMode, bool ensureNavigatorOpen) {
    if (ensureNavigatorOpen && !IsNavigatorVisible() && Main_OnCommandEx) {
        Main_OnCommandEx(kCmdShowNavigator, 0, nullptr);
    }
    g_ov.waveformActive = active;
    if (optMode != nullptr) {
        if (g_ov.mode != *optMode) {
            g_ov.mode = *optMode;
            g_ov.dirtyWave = true;
        }
        StateStore::SetInt("wave_overview_mode", static_cast<int>(g_ov.mode), false);
    }
    StateStore::SetBool("wave_overview_active", g_ov.waveformActive, true);
    if (EnsureNavigatorAttached()) {
        ApplyViewMode();
    }
}

void ToggleNavigatorWaveform(bool fromAction) {
    if (fromAction && !IsNavigatorVisible()) {
        SetWaveformState(true, nullptr, true);
        return;
    }
    SetWaveformState(!g_ov.waveformActive, nullptr, false);
}

void InstallNavigatorMenuHooksIfReady(ULONGLONG now) {
    if (g_ov.menuHookInstalled) return;
    if (now - g_ov.activateTickMs < 600ULL) return;
    g_ov.menuHookInstalled = true;

    if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
        bool anyReg = false;
        if (void* tpmAddr = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu"))) {
            if (HookRegistry::RegisterHook(
                    "project-waveform-overview", "TrackPopupMenu_Navigator", tpmAddr,
                    reinterpret_cast<void*>(&Hook_NavigatorTrackPopupMenu),
                    g_navTpmHook, HookPolicy::Chainable, false)) {
                anyReg = true;
            }
        }
        if (void* tpmExAddr = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenuEx"))) {
            if (HookRegistry::RegisterHook(
                    "project-waveform-overview", "TrackPopupMenuEx_Navigator", tpmExAddr,
                    reinterpret_cast<void*>(&Hook_NavigatorTrackPopupMenuEx),
                    g_navTpmExHook, HookPolicy::Chainable, false)) {
                anyReg = true;
            }
        }
        if (anyReg) {
            HookRegistry::EnableModHooksBatched("project-waveform-overview");
        }
    }
}

void OnTimerTick() {
    const ULONGLONG now = GetTickCount64();
    InstallNavigatorMenuHooksIfReady(now);

    if (!g_modEnabled.load(std::memory_order_acquire)) return;

    // 自动探测并挂载 REAPER 原生导航器（关闭时零开销休眠）
    if (!g_ov.navCtl || !IsWindow(g_ov.navCtl)) {
        const bool navOpen = !GetToggleCommandState || (GetToggleCommandState(kCmdShowNavigator) == 1);
        if (!navOpen) return;
        if (now - g_ov.lastNavScanMs < 200ULL) return;
        g_ov.lastNavScanMs = now;
        if (!EnsureNavigatorAttached()) return;
    } else if (!g_ov.waveHwnd || !IsWindow(g_ov.waveHwnd)) {
        if (!EnsureNavigatorAttached()) return;
    }

    if (!g_ov.navCtl || !IsWindow(g_ov.navCtl) || !IsWindowVisible(g_ov.navCtl)) {
        return; // 导航器隐藏时彻底休眠（0% CPU）
    }

    const bool waveVisible = g_ov.waveHwnd && IsWindow(g_ov.waveHwnd) && IsWindowVisible(g_ov.waveHwnd);
    if (g_ov.waveformActive != waveVisible) {
        ApplyViewMode();
    }
    if (!g_ov.waveformActive || !g_ov.waveHwnd || !IsWindowVisible(g_ov.waveHwnd)) {
        return; // 原生导航器模式下零采样、零绘制（0% CPU）
    }

    SyncCanvasBounds();

    const ProjectSnapshot snap = ProjectContext::Snapshot();

    if (g_ov.resizeDebounceTick != 0 && now >= g_ov.resizeDebounceTick) {
        g_ov.resizeDebounceTick = 0;
        RECT rc{};
        GetClientRect(g_ov.waveHwnd, &rc);
        if (static_cast<int>(rc.right - rc.left) != g_ov.cachedW ||
            static_cast<int>(rc.bottom - rc.top) != g_ov.cachedH) {
            g_ov.dirtyWave = true;
        }
    }

    if (snap.stateChangeCount != g_ov.lastProjectStateCount) {
        g_ov.lastProjectStateCount = snap.stateChangeCount;
        g_ov.dirtyWave = true;
    }
    const HarmonySnapshot hSnap = HarmonyContext::Snapshot();
    if (snap.markersVersion != g_ov.lastMarkersVersion ||
        hSnap.timelineVersion != g_ov.lastHarmonyTimelineVersion) {
        g_ov.lastMarkersVersion = snap.markersVersion;
        g_ov.lastHarmonyTimelineVersion = hSnap.timelineVersion;
        if (!g_ov.dirtyWave) {
            RasterizeBackgroundWave();
            InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
        }
    }
    if (g_ov.mode == WaveMode::SelectedOnly && snap.selectionVersion != g_ov.lastSelectionVersion) {
        g_ov.lastSelectionVersion = snap.selectionVersion;
        g_ov.dirtyWave = true;
    }

    if (g_ov.dirtyWave) {
        BeginWaveRebuild();
    }
    if (g_ov.nextJobIdx < g_ov.pendingJobs.size()) {
        ProcessPendingTakeJobsStep();
    }

    double v0 = 0.0, v1 = 0.0;
    if (GetSet_ArrangeView2) GetSet_ArrangeView2(nullptr, false, 0, 0, &v0, &v1);
    double l0 = 0.0, l1 = 0.0;
    if (GetSet_LoopTimeRange2) GetSet_LoopTimeRange2(nullptr, false, false, &l0, &l1, false);
    const int playState = ProjectContext::LivePlayState(nullptr);
    const double playSec = ProjectContext::IsPlayheadVisible(playState) ? ProjectContext::LivePlayPosSec(nullptr) : -1.0;
    const double editSec = ProjectContext::LiveEditCursorSec(nullptr);

    const bool dynamicChanged =
        std::fabs(v0 - g_ov.lastViewStart) > 1e-4 ||
        std::fabs(v1 - g_ov.lastViewEnd) > 1e-4 ||
        std::fabs(l0 - g_ov.lastLoopStart) > 1e-4 ||
        std::fabs(l1 - g_ov.lastLoopEnd) > 1e-4 ||
        playState != g_ov.lastPlayState ||
        std::fabs(playSec - g_ov.lastPlaySec) > 1e-3 ||
        std::fabs(editSec - g_ov.lastEditSec) > 1e-3;

    if (dynamicChanged) {
        g_ov.lastViewStart = v0;
        g_ov.lastViewEnd = v1;
        g_ov.lastLoopStart = l0;
        g_ov.lastLoopEnd = l1;
        g_ov.lastPlayState = playState;
        g_ov.lastPlaySec = playSec;
        g_ov.lastEditSec = editSec;
        InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
    }
}

class ProjectWaveformOverviewMod final : public IMod {
public:
    const char* Id() const noexcept override { return "project-waveform-overview"; }
    const char* DisplayName() const noexcept override { return "导航器总波形视图"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 36; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;

        g_ov.activateTickMs = GetTickCount64();
        g_ov.menuHookInstalled = false;
        g_ov.mode = static_cast<WaveMode>(StateStore::GetInt("wave_overview_mode", 0, 2, 0));
        g_ov.showMidiDensity = StateStore::GetBool("wave_overview_midi", true);
        g_ov.showRegions = StateStore::GetBool("wave_overview_regions", true);
        g_ov.waveformActive = StateStore::GetBool(
            "wave_overview_active",
            StateStore::GetBool("wave_overview_open", false));

        if (CommandRegistry::Register(
                Domain(),
                "RMF_WAVEFORM_OVERVIEW_TOGGLE",
                "RMF：切换导航器 / 总波形视图",
                []() { ToggleNavigatorWaveform(true); },
                "🌊  切换导航器 / 总波形视图",
                "🧭  导航器总波形",
                0,
                []() -> int {
                    return (IsNavigatorVisible() && g_ov.waveformActive) ? 1 : 0;
                }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_WAVEFORM_OVERVIEW_MODE",
                "RMF：切换总波形显示模式",
                []() {
                    const WaveMode next = static_cast<WaveMode>((static_cast<int>(g_ov.mode) + 1) % 3);
                    SetWaveformState(true, &next, true);
                },
                "🎨  切换总波形模式",
                "🧭  导航器总波形",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_WAVEFORM_OVERVIEW_REBUILD",
                "RMF：刷新工程总波形",
                []() {
                    g_ov.dirtyWave = true;
                    if (g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
                        InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
                    }
                },
                "🔄  刷新工程总波形",
                "🧭  导航器总波形",
                0) > 0) {
            ++actions;
        }

        if (plugin_register && !g_ov.cmdHookRegistered) {
            plugin_register("hookcommand2", reinterpret_cast<void*>(&OnNavPreCommand2));
            g_ov.cmdHookRegistered = true;
        }

        evState_ = EventBus::Subscribe("project.state_changed", [](const EventPayload&) {
            g_ov.dirtyWave = true;
        });
        evTrack_ = EventBus::Subscribe("project.active_track_changed", [](const EventPayload&) {
            if (g_ov.mode == WaveMode::SelectedOnly) g_ov.dirtyWave = true;
        });
        evHarmony_ = EventBus::Subscribe("harmony.timeline_changed", [](const EventPayload&) {
            if (g_ov.waveformActive && g_ov.waveHwnd && IsWindow(g_ov.waveHwnd) && IsWindowVisible(g_ov.waveHwnd)) {
                ReaperBridge::PostUiTask([]() {
                    if (!g_ov.dirtyWave && g_ov.waveHwnd && IsWindow(g_ov.waveHwnd)) {
                        RasterizeBackgroundWave();
                        InvalidateRect(g_ov.waveHwnd, nullptr, FALSE);
                    }
                });
            }
        });

        timerToken_ = ReaperBridge::AddTimerCallback(OnTimerTick);

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "导航器总波形视图",
            "",
            []() { ToggleNavigatorWaveform(true); },
            "切换视图",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Native REAPERnavctl integrated waveform overview ready";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_modEnabled.exchange(next, std::memory_order_acq_rel);
        g_ov.mode = static_cast<WaveMode>(state.GetInt("wave_overview_mode", 0, 2, 0));
        g_ov.showMidiDensity = state.GetBool("wave_overview_midi", true);
        g_ov.showRegions = state.GetBool("wave_overview_regions", true);
        g_ov.dirtyWave = true;
        if (prev != next) {
            ApplyViewMode();
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (!isProcessTerminating && plugin_register && g_ov.cmdHookRegistered) {
            plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnNavPreCommand2));
            g_ov.cmdHookRegistered = false;
        }
        if (evState_) { EventBus::Unsubscribe(evState_); evState_ = 0; }
        if (evTrack_) { EventBus::Unsubscribe(evTrack_); evTrack_ = 0; }
        if (evHarmony_) { EventBus::Unsubscribe(evHarmony_); evHarmony_ = 0; }
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 300);
        DetachNavigator(isProcessTerminating);
        g_ov.bgSurface.Release();
        g_ov.frameSurface.Release();
    }

private:
    uint64_t timerToken_ = 0;
    EventBus::Token evState_ = 0;
    EventBus::Token evTrack_ = 0;
    EventBus::Token evHarmony_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ProjectWaveformOverviewMod)
