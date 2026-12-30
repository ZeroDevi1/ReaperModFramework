#pragma once

#include "musescore_backend.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1.h>

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace rmf::score {

struct PdfHitResult {
    bool hit = false;
    int measureIndex = -1;
    double relU = 0.0;
};

struct PdfRenderColors {
    D2D1_COLOR_F deskBg{};
    D2D1_COLOR_F paperBg{};
    D2D1_COLOR_F paperBorder{};
    D2D1_COLOR_F shadowOuter{};
    D2D1_COLOR_F shadowInner{};
    D2D1_COLOR_F activeMeasureWash{};
    D2D1_COLOR_F loopFill{};
    D2D1_COLOR_F playheadActive{};
    D2D1_COLOR_F playheadIdle{};
    D2D1_COLOR_F accentProgress{};
};

// 基于 Windows 原生 Windows.Data.Pdf + 独立后台 D3D11 光栅化线程的高性能 PDF 乐谱渲染器
// WM_PAINT 热路径零阻塞：后台线程完成矢量光栅化、暗色 LUT 映射与邻页预取，主线程仅做毫秒级位图上传与合成
class PdfScoreRenderer {
public:
    PdfScoreRenderer();
    ~PdfScoreRenderer();

    PdfScoreRenderer(const PdfScoreRenderer&) = delete;
    PdfScoreRenderer& operator=(const PdfScoreRenderer&) = delete;

    bool Initialize();
    void Shutdown() noexcept;
    void DiscardD2DBitmaps() noexcept;

    // 后台页位图/文档就绪回调（会在后台线程触发，调用方可通过 PostUiTask 回到主线程提交并刷新画布）
    void SetPageReadyCallback(std::function<void()> cb);

    bool IsBackendAvailable() const noexcept { return backendReady_; }
    bool HasDocument() const noexcept { return !pageSizesDip_.empty(); }
    int PageCount() const noexcept { return static_cast<int>(pageSizesDip_.size()); }
    int MeasureCount() const noexcept { return static_cast<int>(measureBoxes_.size()); }
    const std::wstring& LoadedPdfPath() const noexcept { return loadedPdfPath_; }

    bool LoadDocument(const std::wstring& pdfPath, MuseScorePositionMap posMap);
    // 非阻塞后台加载 PDF 并同步预光栅化第 1 页，避免关联原谱或切工程时阻塞主线程或闪白页
    void LoadDocumentAsync(const std::wstring& pdfPath,
                           MuseScorePositionMap posMap,
                           bool darkTheme,
                           std::function<void(bool)> onLoaded = nullptr);
    // 在主线程提交后台加载完成的 PDF 文档与首页预光栅化缓存（返回是否发生了文档切换）
    bool CommitPendingDocumentLoad();
    // 原位热更新 mpos/spos 坐标（不关闭 PDF、不清空已缓存页面位图，用于两阶段秒开零闪烁补齐播放头）
    void UpdatePositionMap(MuseScorePositionMap posMap);
    void UnloadDocument() noexcept;

    void UpdateViewport(float viewW, float viewH, double dpiScale, double zoom, bool pagedLayout, bool zoomInteractive);
    void SetScroll(float sx, float sy) noexcept { scrollX_ = sx; scrollY_ = sy; }

    void UpdatePlayhead(int measureIndex, double relU, bool playing) noexcept;
    void ClearPlayhead() noexcept { playheadValid_ = false; }
    void SetLoopRange(bool active, int startMeasure, double startU, int endMeasure, double endU) noexcept;

    bool NeedsDeferredCrispRedraw() const noexcept;
    void MarkZoomSettled() noexcept;

    bool Render(ID2D1HwndRenderTarget* rt,
                ID2D1SolidColorBrush* brush,
                const PdfRenderColors& colors,
                bool darkTheme,
                bool showBusyBar);

    float DocWidth() const noexcept { return docW_; }
    float DocHeight() const noexcept { return docH_; }
    int CurrentMeasure() const noexcept { return curMeasure_; }
    uint64_t LayoutVersion() const noexcept { return layoutVersion_; }

    PdfHitResult HitTest(float clientX, float clientY) const noexcept;
    bool ComputeAutoScrollTarget(int measureIndex, float viewH, float baseScrollY, float& outTargetY) const noexcept;

private:
    struct Impl;
    Impl* impl_ = nullptr;

    struct PageLayoutRect {
        int pageIndex = 0;
        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        float pxPerDip = 1.0f;
        int firstMeasureIdx = -1;
        int lastMeasureIdx = -1;
    };

    struct MeasureRenderBox {
        int measureIndex = 0;
        int pageIndex = 0;
        int sysIndex = -1;
        float left = 0.0f;
        float top = 0.0f;
        float right = 0.0f;
        float bottom = 0.0f;
        std::vector<std::pair<double, float>> uAnchors; // (relU 0..1, docX)

        float UToX(double u) const noexcept;
        double XToU(float docX) const noexcept;
    };

    struct SystemRenderBox {
        int pageIndex = 0;
        float top = 0.0f;
        float bottom = 0.0f;
        int firstMeasure = 0;
        int lastMeasure = 0;
    };

    void RebuildPageLayout();
    void UpdatePlayheadGeometry() noexcept;
    void DrainReadyPageUploads(ID2D1HwndRenderTarget* rt, int maxUploadsPerFrame);
    void ComputeRasterTargetSize(const PageLayoutRect& pr, UINT32& outW, UINT32& outH) const noexcept;

    bool backendReady_ = false;
    std::wstring loadedPdfPath_;
    MuseScorePositionMap posMap_;
    std::vector<std::pair<float, float>> pageSizesDip_;

    float viewW_ = 1000.0f;
    float viewH_ = 700.0f;
    double dpiScale_ = 1.0;
    double zoom_ = 1.0;
    bool pagedLayout_ = true;
    float scrollX_ = 0.0f;
    float scrollY_ = 0.0f;
    float centerOffsetX_ = 0.0f;
    float docW_ = 1000.0f;
    float docH_ = 800.0f;
    uint64_t layoutVersion_ = 0;
    uint64_t renderFrameCounter_ = 0;
    ULONGLONG lastInteractiveZoomMs_ = 0;
    bool pendingCrispRaster_ = false;

    std::vector<PageLayoutRect> pageRects_;
    std::vector<MeasureRenderBox> measureBoxes_;
    std::vector<SystemRenderBox> systemBoxes_;

    bool playheadValid_ = false;
    bool isPlaying_ = false;
    int curMeasure_ = 0;
    double curRelU_ = 0.0;
    float playheadX_ = 0.0f;
    float playheadTop_ = 0.0f;
    float playheadBot_ = 0.0f;

    bool loopActive_ = false;
    int loopStartM_ = 0;
    double loopStartU_ = 0.0;
    int loopEndM_ = 0;
    double loopEndU_ = 0.0;
};

} // namespace rmf::score
