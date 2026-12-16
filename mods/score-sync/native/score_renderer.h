#pragma once

#include "score_model.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d2d1.h>
#include <dwrite.h>

#include <cstdint>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rmf::score {

enum class ScoreTheme : uint8_t {
    LightPaper = 0,
    DarkStudio = 1,
};

struct ScoreHitResult {
    bool hitEmptyOpenBtn = false;
    bool hitMeasure = false;
    int measureIndex = -1;
    int tick = 0;
    double sec = 0.0;
};

// Direct2D + DirectWrite GPU 硬件加速五线谱渲染器（零额外链接库、视口裁切、60fps 播放零堆分配）
class ScoreRenderer {
public:
    ScoreRenderer();
    ~ScoreRenderer();

    ScoreRenderer(const ScoreRenderer&) = delete;
    ScoreRenderer& operator=(const ScoreRenderer&) = delete;

    bool Initialize(HWND canvasHwnd);
    void Shutdown();
    void Resize(int pixelW, int pixelH);

    void SetScore(const ScoreDocument* doc, int partViewIndex = -1);
    void SetPartView(int partViewIndex);
    void SetTheme(ScoreTheme theme);
    void SetZoom(double zoom);
    void SetScroll(float scrollX, float scrollY);

    // 60fps 轻量级播放指针更新（仅更新位置，不重建排版！）
    void UpdatePlayhead(int measureIndex, int currentTick, bool visible);
    void SetLoopRangeMeasures(int startMeasure, int endMeasure);
    void SetDragMarquee(bool active, float startX, float startY, float curX, float curY, int selStartM, int selEndM);

    void Render();

    // 查询与命中测试（坐标为画布客户区像素，内部自动处理居中偏移与滚动）
    ScoreHitResult HitTest(float clientX, float clientY) const;
    int FindMeasureAtClientPoint(float clientX, float clientY, bool allowVerticalSlop = true) const;
    float ComputeAutoScrollTargetY(int measureIndex, float viewportH) const;

    float DocWidth() const noexcept { return docWidth_; }
    float DocHeight() const noexcept { return docHeight_; }
    double Zoom() const noexcept { return zoom_; }
    ScoreTheme Theme() const noexcept { return theme_; }
    int PartViewIndex() const noexcept { return partViewIndex_; }
    std::wstring SmuflFontName() const { return smuflFont_; }
    bool IsGpuReady() const noexcept { return d2dFactory_ != nullptr && dwriteFactory_ != nullptr; }

private:
    struct Palette {
        D2D1_COLOR_F deskBg;
        D2D1_COLOR_F paperBg;
        D2D1_COLOR_F paperBorder;
        D2D1_COLOR_F paperShadow1;
        D2D1_COLOR_F paperShadow2;
        D2D1_COLOR_F staffLine;
        D2D1_COLOR_F barline;
        D2D1_COLOR_F noteInk;
        D2D1_COLOR_F measureNum;
        D2D1_COLOR_F lyricInk;
        D2D1_COLOR_F rhAccent;
        D2D1_COLOR_F lhAccent;
        D2D1_COLOR_F playheadBeam;
        D2D1_COLOR_F playheadWash;
        D2D1_COLOR_F loopFill;
        D2D1_COLOR_F loopStroke;
        D2D1_COLOR_F mutedText;
        D2D1_COLOR_F accentBtnBg;
    };

    struct LineCmd {
        float x1, y1, x2, y2;
        D2D1_COLOR_F color;
        float thickness;
        bool dashed = false;
    };
    struct DotCmd {
        float cx, cy, r;
        D2D1_COLOR_F color;
    };
    struct NoteheadCmd {
        float cx, cy, rx, ry;
        bool hollow;
        float strokeWidth;
        D2D1_COLOR_F fill;
        D2D1_COLOR_F stroke;
        float angleDeg;
        Hand hand;
        int onTick;
        int endTick;
    };
    struct SmuflCmd {
        std::wstring glyph;
        float x, baselineY, size;
        D2D1_COLOR_F color;
        bool centerHoriz = false;
        bool trackSounding = false;
        Hand hand = Hand::RH;
        int onTick = -1;
        int endTick = -1;
    };
    struct TextCmd {
        std::wstring text;
        float x, y, fontSize;
        D2D1_COLOR_F color;
        bool bold = false;
        bool italic = false;
        bool centerX = false;
        bool serif = false;
    };
    struct QuadCmd {
        D2D1_POINT_2F p0, p1, p2, p3;
    };
    struct TaperedArcCmd {
        D2D1_POINT_2F p0, ctrlOuter, p2, ctrlInner;
    };
    struct CubicCmd {
        D2D1_POINT_2F p0, p1, p2, p3;
        float thickness;
    };
    struct BraceCmd {
        float x, topY, bottomY, scale;
    };
    struct NoteHitBox {
        float left, top, right, bottom;
        int measureIndex;
        int tick;
        double sec;
    };
    struct MeasureRect {
        float x = 0.0f;      // 已乘 zoom 的文档 X
        float width = 0.0f;  // 逻辑宽度（未乘 zoom）
        float topY = 0.0f;   // 已乘 zoom
        float bottomY = 0.0f;// 已乘 zoom
        float sysTopY = 0.0f;// 已乘 zoom
    };
    struct PlayheadAnchor {
        int tick = 0;
        double logicalX = 0.0;
    };
    struct SystemBucket {
        float minY = 0.0f;
        float maxY = 0.0f;
        std::vector<LineCmd> lines;
        std::vector<DotCmd> dots;
        std::vector<NoteheadCmd> noteheads;
        std::vector<SmuflCmd> smufls;
        std::vector<TextCmd> texts;
        std::vector<QuadCmd> quads;
        std::vector<TaperedArcCmd> arcs;
        std::vector<CubicCmd> cubics;
        std::vector<BraceCmd> braces;
        std::vector<NoteHitBox> noteHits;
        // 预编译静态填充几何（连杠/弧线/大括号），60fps 绘制仅 1 次 FillGeometry
        ID2D1PathGeometry* compiledInkFillGeo = nullptr;
        ID2D1PathGeometry* compiledInkStrokeGeo = nullptr;
    };

    struct TextFmtKey {
        std::wstring family;
        int sizeTenths = 120;
        bool bold = false;
        bool italic = false;
        int align = 0; // 0=left, 1=center, 2=right
        bool operator<(const TextFmtKey& o) const noexcept {
            if (sizeTenths != o.sizeTenths) return sizeTenths < o.sizeTenths;
            if (bold != o.bold) return bold < o.bold;
            if (italic != o.italic) return italic < o.italic;
            if (align != o.align) return align < o.align;
            return family < o.family;
        }
    };
    struct SmuflMetrics {
        float baseline = 28.0f;
        float blackOffX = 5.0f;
        float halfOffX = 5.0f;
        float wholeOffX = 7.0f;
    };

    Palette CurrentPalette() const noexcept;
    bool EnsureDeviceResources();
    void DiscardDeviceResources();
    void ClearBuckets();
    void DetectSmuflFont();
    void RebuildLayout();
    void CompileBucketGeometries(SystemBucket& b);
    IDWriteTextFormat* GetTextFormat(const std::wstring& family, float fontSize, bool bold, bool italic, int align);
    SmuflMetrics GetSmuflMetrics(float fontSize);
    void DrawBucket(const SystemBucket& b, const Palette& pal);
    void DrawEmptyState(float viewW, float viewH, const Palette& pal);
    void RecomputePlayheadGeom();

    HWND hwnd_ = nullptr;
    HMODULE d2dMod_ = nullptr;
    HMODULE dwriteMod_ = nullptr;
    ID2D1Factory* d2dFactory_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    ID2D1StrokeStyle* dashedStroke_ = nullptr;
    ID2D1StrokeStyle* roundCapStroke_ = nullptr;

    std::map<TextFmtKey, IDWriteTextFormat*> textFmtCache_;
    std::map<int, SmuflMetrics> smuflMetricsCache_;
    std::wstring smuflFont_;

    const ScoreDocument* doc_ = nullptr;
    int partViewIndex_ = -1; // -1 = 主视图（钢琴+旋律），>=0 = 指定单声部
    ScoreTheme theme_ = ScoreTheme::LightPaper;
    double zoom_ = 1.0;
    float viewportW_ = 1100.0f;
    float viewportH_ = 700.0f;
    float scrollX_ = 0.0f;
    float scrollY_ = 0.0f;
    float liveCenterShiftX_ = 0.0f;
    double lastBuiltPageLogicalW_ = 0.0;

    std::wstring titleW_;
    std::wstring subtitleW_;
    std::wstring creditsW_;
    float titleFontSize_ = 24.0f;
    float docWidth_ = 900.0f;
    float docHeight_ = 360.0f;
    float pageLeft_ = 0.0f;
    float pageTop_ = 0.0f;
    float pageWidth_ = 0.0f;
    float pageHeight_ = 0.0f;

    std::vector<SystemBucket> buckets_;
    std::unordered_map<int, MeasureRect> measureRects_;
    std::unordered_map<int, std::vector<PlayheadAnchor>> playheadAnchors_;

    // 播放状态
    bool playheadVisible_ = false;
    int currentMeasure_ = 0;
    int currentTick_ = 0;
    float playheadX_ = 0.0f;
    float playheadTopY_ = 0.0f;
    float playheadHeight_ = 0.0f;
    float playheadWidth_ = 4.2f;

    // 选区 / 拖拽框选
    int loopStartMeasure_ = -1;
    int loopEndMeasure_ = -1;
    bool dragActive_ = false;
    float dragStartX_ = 0.0f;
    float dragStartY_ = 0.0f;
    float dragCurX_ = 0.0f;
    float dragCurY_ = 0.0f;
    int dragSelStartM_ = -1;
    int dragSelEndM_ = -1;

    // 空状态按钮命中区域
    mutable D2D1_RECT_F emptyOpenBtnRect_{};
};

} // namespace rmf::score
