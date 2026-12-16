#include "score_renderer.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <unordered_map>

namespace rmf::score {
namespace {

using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

template <typename T>
void SafeRelease(T*& p) noexcept {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

constexpr D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return D2D1_COLOR_F{r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
}

constexpr D2D1_COLOR_F WithAlpha(D2D1_COLOR_F c, float a) noexcept {
    c.a = a;
    return c;
}

D2D1_MATRIX_3X2_F MakeIdentityMatrix() noexcept {
    return D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
}

D2D1_MATRIX_3X2_F MakeTranslationMatrix(float tx, float ty) noexcept {
    return D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, tx, ty};
}

D2D1_MATRIX_3X2_F MultiplyMatrix(const D2D1_MATRIX_3X2_F& a, const D2D1_MATRIX_3X2_F& b) noexcept {
    return D2D1_MATRIX_3X2_F{
        a._11 * b._11 + a._12 * b._21,
        a._11 * b._12 + a._12 * b._22,
        a._21 * b._11 + a._22 * b._21,
        a._21 * b._12 + a._22 * b._22,
        a._31 * b._11 + a._32 * b._21 + b._31,
        a._31 * b._12 + a._32 * b._22 + b._32,
    };
}

D2D1_MATRIX_3X2_F MakeRotationMatrix(float deg, float cx, float cy) noexcept {
    constexpr float kDegToRad = 3.14159265358979323846f / 180.0f;
    const float rad = deg * kDegToRad;
    const float c = std::cos(rad);
    const float s = std::sin(rad);
    return D2D1_MATRIX_3X2_F{
        c, s,
        -s, c,
        cx - cx * c + cy * s,
        cy - cx * s - cy * c,
    };
}

std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

// 乐谱排版核心常数（对齐 MuseScore 4 出版级比例）
constexpr double kPageOuterPadX = 24.0;
constexpr double kPageOuterPadY = 18.0;
constexpr double kPagePadLeft = 64.0;
constexpr double kPagePadRight = 38.0;
constexpr double kLineGap = 9.0;
constexpr double kStaffH = kLineGap * 4.0; // 36 logical px (= 1.0 em in SMuFL)
constexpr double kMelodyToTrebleGap = 64.0;
constexpr double kTrebleToBassGap = 62.0;
constexpr double kSingleStaffSystemH = 166.0;
constexpr double kTwoStaffSystemH = 268.0;
constexpr double kThreeStaffSystemH = 380.0;

constexpr int kStepSemitone[7] = {0, 2, 4, 5, 7, 9, 11};
constexpr int kSharpStepOrder[7] = {3, 0, 4, 1, 5, 2, 6};
constexpr int kFlatStepOrder[7] = {6, 2, 5, 1, 4, 0, 3};

int GetKeyDefaultAlter(int step, int keyFifths) noexcept {
    if (keyFifths > 0) {
        const int n = (std::min)(7, keyFifths);
        for (int i = 0; i < n; ++i) {
            if (kSharpStepOrder[i] == step) return +1;
        }
    } else if (keyFifths < 0) {
        const int n = (std::min)(7, -keyFifths);
        for (int i = 0; i < n; ++i) {
            if (kFlatStepOrder[i] == step) return -1;
        }
    }
    return 0;
}

std::pair<int, int> SpellMidiForKey(int midi, int keyFifths) noexcept {
    const int pc = ((midi % 12) + 12) % 12;
    const int oct = (midi / 12) - 1;

    for (int step = 0; step < 7; ++step) {
        const int defAlt = GetKeyDefaultAlter(step, keyFifths);
        const int expPc = (kStepSemitone[step] + defAlt + 12) % 12;
        if (expPc == pc) {
            int adjOct = oct;
            if (step == 0 && defAlt == -1 && pc == 11) adjOct = oct + 1;
            if (step == 6 && defAlt == +1 && pc == 0) adjOct = oct - 1;
            return {adjOct * 7 + step, defAlt};
        }
    }
    for (int step = 0; step < 7; ++step) {
        if (kStepSemitone[step] == pc) return {oct * 7 + step, 0};
    }
    if (keyFifths < 0) {
        for (int step = 0; step < 7; ++step) {
            if ((kStepSemitone[step] - 1 + 12) % 12 == pc) return {oct * 7 + step, -1};
        }
    }
    for (int step = 0; step < 7; ++step) {
        if ((kStepSemitone[step] + 1) % 12 == pc) return {oct * 7 + step, +1};
    }
    return {oct * 7, 0};
}

double DiatonicPosToStaffY(int diatonicPos, bool isTreble, double staffTopY) noexcept {
    const int bottomLinePos = isTreble ? 30 : 18;
    return (staffTopY + kStaffH) - static_cast<double>(diatonicPos - bottomLinePos) * (kLineGap * 0.5);
}

bool IsDottedDuration(int durTick, int tpq) noexcept {
    const double q = static_cast<double>(durTick) / static_cast<double>((std::max)(1, tpq));
    return std::abs(q - 3.0) < 0.12 || std::abs(q - 1.5) < 0.08 ||
           std::abs(q - 0.75) < 0.05 || std::abs(q - 0.375) < 0.03;
}

std::wstring ResolveAccidentalGlyph(int dPos, int alter, int keyFifths,
                                    std::unordered_map<int, int>& measureState, bool useSmufl) {
    const int step = ((dPos % 7) + 7) % 7;
    auto it = measureState.find(dPos);
    const int cur = (it != measureState.end()) ? it->second : GetKeyDefaultAlter(step, keyFifths);
    if (alter == cur) return {};
    measureState[dPos] = alter;
    if (useSmufl) {
        if (alter == +1) return L"\xE262";
        if (alter == -1) return L"\xE260";
        if (alter == 0) return L"\xE261";
        return {};
    }
    if (alter == +1) return L"\x266F";
    if (alter == -1) return L"\x266D";
    if (alter == 0) return L"\x266E";
    return {};
}

std::wstring ToSmuflDigits(int val) {
    const std::string s = std::to_string((std::max)(0, val));
    std::wstring w;
    w.reserve(s.size());
    for (char c : s) {
        if (c >= '0' && c <= '9') w.push_back(static_cast<wchar_t>(0xE080 + (c - '0')));
    }
    return w;
}

struct OpenTieState {
    double x = 0.0;
    double y = 0.0;
    bool above = true;
    int sysIdx = -1;
};

struct BeamNode {
    double stemX = 0.0;
    double noteheadY = 0.0;
    double idealTipY = 0.0;
    int beamCount = 0;
    bool stemUp = true;
    int beatBucket = 0;
};

} // namespace

// ============================================================================
// 构造 / 销毁 / GPU 设备初始化
// ============================================================================
ScoreRenderer::ScoreRenderer() = default;

ScoreRenderer::~ScoreRenderer() {
    Shutdown();
}

ScoreRenderer::Palette ScoreRenderer::CurrentPalette() const noexcept {
    if (theme_ == ScoreTheme::DarkStudio) {
        return Palette{
            Rgba(28, 29, 32),          // deskBg
            Rgba(40, 42, 46),          // paperBg
            Rgba(66, 70, 78),          // paperBorder
            Rgba(0, 0, 0, 56),         // paperShadow1
            Rgba(0, 0, 0, 96),         // paperShadow2
            Rgba(122, 128, 140),       // staffLine
            Rgba(150, 156, 168),       // barline
            Rgba(234, 238, 245),       // noteInk
            Rgba(158, 166, 180),       // measureNum
            Rgba(214, 222, 234),       // lyricInk
            Rgba(78, 174, 255),        // rhAccent
            Rgba(72, 214, 176),        // lhAccent
            Rgba(78, 174, 255, 210),   // playheadBeam
            Rgba(78, 174, 255, 36),    // playheadWash
            Rgba(78, 174, 255, 38),    // loopFill
            Rgba(78, 174, 255, 196),   // loopStroke
            Rgba(154, 160, 172),       // mutedText
            Rgba(62, 134, 188),        // accentBtnBg
        };
    }
    return Palette{
        Rgba(44, 46, 50),          // deskBg（与 REAPER 暗色窗框自然衔接）
        Rgba(252, 251, 248),       // paperBg（纸面高对比印刷白）
        Rgba(212, 214, 220),       // paperBorder
        Rgba(0, 0, 0, 42),         // paperShadow1
        Rgba(0, 0, 0, 74),         // paperShadow2
        Rgba(106, 112, 124),       // staffLine
        Rgba(74, 80, 92),          // barline
        Rgba(24, 26, 32),          // noteInk
        Rgba(108, 114, 126),       // measureNum
        Rgba(44, 50, 62),          // lyricInk
        Rgba(0, 112, 218),         // rhAccent
        Rgba(16, 148, 116),        // lhAccent
        Rgba(0, 118, 224, 198),    // playheadBeam
        Rgba(0, 118, 224, 32),     // playheadWash
        Rgba(0, 120, 212, 34),     // loopFill
        Rgba(0, 120, 212, 196),    // loopStroke
        Rgba(166, 172, 184),       // mutedText
        Rgba(52, 126, 184),        // accentBtnBg
    };
}

bool ScoreRenderer::Initialize(HWND canvasHwnd) {
    hwnd_ = canvasHwnd;
    if (!d2dMod_) d2dMod_ = LoadLibraryW(L"d2d1.dll");
    if (!dwriteMod_) dwriteMod_ = LoadLibraryW(L"dwrite.dll");
    if (!d2dMod_ || !dwriteMod_) return false;

    if (!d2dFactory_) {
        auto createD2d = reinterpret_cast<D2D1CreateFactoryFn>(GetProcAddress(d2dMod_, "D2D1CreateFactory"));
        if (!createD2d) return false;
        if (FAILED(createD2d(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                             reinterpret_cast<void**>(&d2dFactory_)))) {
            return false;
        }
    }
    if (!dwriteFactory_) {
        auto createDw = reinterpret_cast<DWriteCreateFactoryFn>(GetProcAddress(dwriteMod_, "DWriteCreateFactory"));
        if (!createDw) return false;
        if (FAILED(createDw(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&dwriteFactory_)))) {
            return false;
        }
    }

    if (!dashedStroke_) {
        const float dashes[2] = {3.5f, 3.0f};
        D2D1_STROKE_STYLE_PROPERTIES props{};
        props.startCap = D2D1_CAP_STYLE_FLAT;
        props.endCap = D2D1_CAP_STYLE_FLAT;
        props.dashCap = D2D1_CAP_STYLE_FLAT;
        props.lineJoin = D2D1_LINE_JOIN_MITER;
        props.miterLimit = 10.0f;
        props.dashStyle = D2D1_DASH_STYLE_CUSTOM;
        props.dashOffset = 0.0f;
        d2dFactory_->CreateStrokeStyle(&props, dashes, 2, &dashedStroke_);
    }
    if (!roundCapStroke_) {
        D2D1_STROKE_STYLE_PROPERTIES props{};
        props.startCap = D2D1_CAP_STYLE_ROUND;
        props.endCap = D2D1_CAP_STYLE_ROUND;
        props.lineJoin = D2D1_LINE_JOIN_ROUND;
        props.miterLimit = 10.0f;
        props.dashStyle = D2D1_DASH_STYLE_SOLID;
        d2dFactory_->CreateStrokeStyle(&props, nullptr, 0, &roundCapStroke_);
    }

    DetectSmuflFont();
    return EnsureDeviceResources();
}

void ScoreRenderer::Shutdown() {
    ClearBuckets();
    DiscardDeviceResources();
    for (auto& kv : textFmtCache_) {
        SafeRelease(kv.second);
    }
    textFmtCache_.clear();
    smuflMetricsCache_.clear();
    SafeRelease(dashedStroke_);
    SafeRelease(roundCapStroke_);
    SafeRelease(dwriteFactory_);
    SafeRelease(d2dFactory_);
    if (dwriteMod_) { FreeLibrary(dwriteMod_); dwriteMod_ = nullptr; }
    if (d2dMod_) { FreeLibrary(d2dMod_); d2dMod_ = nullptr; }
    hwnd_ = nullptr;
}

bool ScoreRenderer::EnsureDeviceResources() {
    if (!hwnd_ || !IsWindow(hwnd_) || !d2dFactory_) return false;
    if (rt_) return true;

    RECT rc{};
    GetClientRect(hwnd_, &rc);
    const UINT32 w = static_cast<UINT32>((std::max)(1L, rc.right - rc.left));
    const UINT32 h = static_cast<UINT32>((std::max)(1L, rc.bottom - rc.top));
    viewportW_ = static_cast<float>(w);
    viewportH_ = static_cast<float>(h);

    D2D1_RENDER_TARGET_PROPERTIES rtProps{};
    rtProps.type = D2D1_RENDER_TARGET_TYPE_DEFAULT;
    rtProps.pixelFormat.format = DXGI_FORMAT_UNKNOWN;
    rtProps.pixelFormat.alphaMode = D2D1_ALPHA_MODE_PREMULTIPLIED;
    rtProps.dpiX = 96.0f; // 直接以像素坐标绘制，由窗口层统一做 DPI 感知
    rtProps.dpiY = 96.0f;

    D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps{};
    hwndProps.hwnd = hwnd_;
    hwndProps.pixelSize = D2D1_SIZE_U{w, h};
    hwndProps.presentOptions = D2D1_PRESENT_OPTIONS_NONE;

    if (FAILED(d2dFactory_->CreateHwndRenderTarget(&rtProps, &hwndProps, &rt_))) {
        return false;
    }
    rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);

    if (FAILED(rt_->CreateSolidColorBrush(Rgba(255, 255, 255), &brush_))) {
        DiscardDeviceResources();
        return false;
    }
    return true;
}

void ScoreRenderer::DiscardDeviceResources() {
    SafeRelease(brush_);
    SafeRelease(rt_);
}

void ScoreRenderer::ClearBuckets() {
    for (auto& b : buckets_) {
        SafeRelease(b.compiledInkFillGeo);
        SafeRelease(b.compiledInkStrokeGeo);
    }
    buckets_.clear();
    measureRects_.clear();
    playheadAnchors_.clear();
}

void ScoreRenderer::DetectSmuflFont() {
    smuflFont_.clear();
    if (!dwriteFactory_) return;
    IDWriteFontCollection* coll = nullptr;
    if (FAILED(dwriteFactory_->GetSystemFontCollection(&coll, FALSE)) || !coll) return;

    UINT32 idx = 0;
    BOOL exists = FALSE;
    if (SUCCEEDED(coll->FindFamilyName(L"Leland", &idx, &exists)) && exists) {
        smuflFont_ = L"Leland";
    } else if (SUCCEEDED(coll->FindFamilyName(L"Bravura", &idx, &exists)) && exists) {
        smuflFont_ = L"Bravura";
    }
    coll->Release();
}

IDWriteTextFormat* ScoreRenderer::GetTextFormat(const std::wstring& family, float fontSize,
                                                bool bold, bool italic, int align) {
    if (!dwriteFactory_) return nullptr;
    const int szKey = (std::max)(40, static_cast<int>(std::lround(fontSize * 10.0f)));
    TextFmtKey key{family, szKey, bold, italic, align};
    auto it = textFmtCache_.find(key);
    if (it != textFmtCache_.end()) return it->second;

    IDWriteTextFormat* fmt = nullptr;
    const HRESULT hr = dwriteFactory_->CreateTextFormat(
        family.c_str(),
        nullptr,
        bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL,
        static_cast<float>(szKey) / 10.0f,
        L"zh-CN",
        &fmt);
    if (FAILED(hr) || !fmt) return nullptr;

    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (align == 1) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
    else if (align == 2) fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
    else fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

    textFmtCache_[std::move(key)] = fmt;
    return fmt;
}

ScoreRenderer::SmuflMetrics ScoreRenderer::GetSmuflMetrics(float fontSize) {
    const int szKey = (std::max)(40, static_cast<int>(std::lround(fontSize * 10.0f)));
    auto it = smuflMetricsCache_.find(szKey);
    if (it != smuflMetricsCache_.end()) return it->second;

    SmuflMetrics m;
    m.baseline = fontSize * 0.78f;
    m.blackOffX = fontSize * 0.15f;
    m.halfOffX = fontSize * 0.15f;
    m.wholeOffX = fontSize * 0.21f;

    if (dwriteFactory_ && !smuflFont_.empty()) {
        if (IDWriteTextFormat* fmt = GetTextFormat(smuflFont_, fontSize, false, false, 0)) {
            auto measureGlyph = [&](const wchar_t* glyph, float& outCenterX, float* outBaseline) {
                IDWriteTextLayout* layout = nullptr;
                if (SUCCEEDED(dwriteFactory_->CreateTextLayout(glyph, 1, fmt, 200.0f, 200.0f, &layout)) && layout) {
                    if (outBaseline) {
                        DWRITE_LINE_METRICS lm{};
                        UINT32 cnt = 0;
                        if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &cnt)) && cnt > 0) {
                            *outBaseline = lm.baseline;
                        }
                    }
                    DWRITE_TEXT_METRICS tm{};
                    if (SUCCEEDED(layout->GetMetrics(&tm)) && tm.widthIncludingTrailingWhitespace > 0.5f) {
                        outCenterX = tm.left + tm.widthIncludingTrailingWhitespace * 0.5f;
                    }
                    layout->Release();
                }
            };
            measureGlyph(L"\xE0A4", m.blackOffX, &m.baseline);
            measureGlyph(L"\xE0A3", m.halfOffX, nullptr);
            measureGlyph(L"\xE0A2", m.wholeOffX, nullptr);
        }
    }
    smuflMetricsCache_[szKey] = m;
    return m;
}

void ScoreRenderer::Resize(int pixelW, int pixelH) {
    const int w = (std::max)(1, pixelW);
    const int h = (std::max)(1, pixelH);
    viewportW_ = static_cast<float>(w);
    viewportH_ = static_cast<float>(h);
    if (rt_) {
        rt_->Resize(D2D1_SIZE_U{static_cast<UINT32>(w), static_cast<UINT32>(h)});
    }
    if (doc_ && !doc_->Empty()) {
        const double vpLogicalW = (std::max)(680.0, (static_cast<double>(viewportW_) - 20.0) / zoom_);
        const double desiredPageW = std::clamp(vpLogicalW - kPageOuterPadX * 2.0, 640.0, 1280.0);
        if (std::abs(desiredPageW - lastBuiltPageLogicalW_) > 20.0) {
            RebuildLayout();
        }
    }
}

void ScoreRenderer::SetScore(const ScoreDocument* doc, int partViewIndex) {
    doc_ = doc;
    partViewIndex_ = partViewIndex;
    currentMeasure_ = 0;
    currentTick_ = 0;
    playheadVisible_ = false;
    loopStartMeasure_ = -1;
    loopEndMeasure_ = -1;
    RebuildLayout();
}

void ScoreRenderer::SetPartView(int partViewIndex) {
    if (partViewIndex_ == partViewIndex) return;
    partViewIndex_ = partViewIndex;
    RebuildLayout();
}

void ScoreRenderer::SetTheme(ScoreTheme theme) {
    if (theme_ == theme) return;
    theme_ = theme;
    RebuildLayout();
}

void ScoreRenderer::SetZoom(double zoom) {
    const double clamped = std::clamp(zoom, 0.65, 1.65);
    if (std::abs(clamped - zoom_) < 0.002) return;
    zoom_ = clamped;
    RebuildLayout();
}

void ScoreRenderer::SetScroll(float scrollX, float scrollY) {
    scrollX_ = (std::max)(0.0f, scrollX);
    scrollY_ = (std::max)(0.0f, scrollY);
}

void ScoreRenderer::UpdatePlayhead(int measureIndex, int currentTick, bool visible) {
    currentMeasure_ = measureIndex;
    currentTick_ = currentTick;
    playheadVisible_ = visible && doc_ && !doc_->Empty();
    RecomputePlayheadGeom();
}

void ScoreRenderer::SetLoopRangeMeasures(int startMeasure, int endMeasure) {
    loopStartMeasure_ = startMeasure;
    loopEndMeasure_ = endMeasure;
}

void ScoreRenderer::SetDragMarquee(bool active, float startClientX, float startClientY, float curClientX, float curClientY, int selStartM, int selEndM) {
    dragActive_ = active;
    dragStartX_ = startClientX + scrollX_ - liveCenterShiftX_;
    dragStartY_ = startClientY + scrollY_;
    dragCurX_ = curClientX + scrollX_ - liveCenterShiftX_;
    dragCurY_ = curClientY + scrollY_;
    dragSelStartM_ = selStartM;
    dragSelEndM_ = selEndM;
}

void ScoreRenderer::RecomputePlayheadGeom() {
    if (!playheadVisible_ || !doc_) return;
    auto it = measureRects_.find(currentMeasure_);
    if (it == measureRects_.end()) {
        playheadVisible_ = false;
        return;
    }
    const MeasureRect& mr = it->second;
    double px = mr.x + 18.0 * zoom_;
    auto ait = playheadAnchors_.find(currentMeasure_);
    if (ait != playheadAnchors_.end() && ait->second.size() >= 2) {
        const auto& anchors = ait->second;
        double lx = anchors.front().logicalX;
        if (currentTick_ <= anchors.front().tick) {
            lx = anchors.front().logicalX;
        } else if (currentTick_ >= anchors.back().tick) {
            lx = anchors.back().logicalX;
        } else {
            for (size_t i = 0; i + 1 < anchors.size(); ++i) {
                const auto& a = anchors[i];
                const auto& b = anchors[i + 1];
                if (currentTick_ >= a.tick && currentTick_ <= b.tick) {
                    const double span = static_cast<double>((std::max)(1, b.tick - a.tick));
                    const double t = std::clamp(static_cast<double>(currentTick_ - a.tick) / span, 0.0, 1.0);
                    lx = a.logicalX + (b.logicalX - a.logicalX) * t;
                    break;
                }
            }
        }
        px = lx * zoom_;
    } else if (currentMeasure_ >= 0 && currentMeasure_ < doc_->MeasureCount()) {
        const auto& tl = doc_->measureTimelines[static_cast<size_t>(currentMeasure_)];
        const double span = static_cast<double>((std::max)(1, tl.endTick - tl.startTick));
        const double frac = std::clamp(static_cast<double>(currentTick_ - tl.startTick) / span, 0.0, 0.94);
        px = mr.x + (18.0 + frac * (std::max)(10.0, static_cast<double>(mr.width) - 34.0)) * zoom_;
    }

    playheadWidth_ = static_cast<float>(4.2 * zoom_);
    playheadX_ = static_cast<float>(px - 2.1 * zoom_);
    playheadTopY_ = mr.topY - static_cast<float>(12.0 * zoom_);
    playheadHeight_ = (mr.bottomY - mr.topY) + static_cast<float>(24.0 * zoom_);
}

float ScoreRenderer::ComputeAutoScrollTargetY(int measureIndex, float viewportH) const {
    auto it = measureRects_.find(measureIndex);
    if (it == measureRects_.end()) return scrollY_;
    const MeasureRect& mr = it->second;
    // 若当前行已舒适位于视口中部 15%..72% 内则不跳动，避免阅读晕眩
    const float relTop = mr.sysTopY - scrollY_;
    const float relBot = mr.bottomY - scrollY_;
    if (relTop >= viewportH * 0.08f && relBot <= viewportH * 0.78f) {
        return scrollY_;
    }
    return (std::max)(0.0f, mr.sysTopY - (std::min)(72.0f, viewportH * 0.16f));
}

// ============================================================================
// 预编译静态几何（连杠 / 渐细弯月延音线 / 大谱表花括号 / 符尾）
// ============================================================================
void ScoreRenderer::CompileBucketGeometries(SystemBucket& b) {
    if (!d2dFactory_) return;

    if (!b.quads.empty() || !b.arcs.empty() || !b.braces.empty()) {
        ID2D1PathGeometry* geo = nullptr;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
            ID2D1GeometrySink* sink = nullptr;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                sink->SetFillMode(D2D1_FILL_MODE_WINDING);
                for (const auto& q : b.quads) {
                    sink->BeginFigure(q.p0, D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddLine(q.p1);
                    sink->AddLine(q.p2);
                    sink->AddLine(q.p3);
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                }
                for (const auto& a : b.arcs) {
                    sink->BeginFigure(a.p0, D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddQuadraticBezier(D2D1_QUADRATIC_BEZIER_SEGMENT{a.ctrlOuter, a.p2});
                    sink->AddQuadraticBezier(D2D1_QUADRATIC_BEZIER_SEGMENT{a.ctrlInner, a.p0});
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                }
                for (const auto& br : b.braces) {
                    const float x = br.x, topY = br.topY, botY = br.bottomY, s = br.scale;
                    const float midY = (topY + botY) * 0.5f;
                    const float h = botY - topY;
                    sink->BeginFigure(D2D1_POINT_2F{x * s, topY * s}, D2D1_FIGURE_BEGIN_FILLED);
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{
                        D2D1_POINT_2F{(x - 13.8f) * s, (topY + h * 0.14f) * s},
                        D2D1_POINT_2F{(x - 1.8f) * s, (midY - h * 0.12f) * s},
                        D2D1_POINT_2F{(x - 12.2f) * s, midY * s}});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{
                        D2D1_POINT_2F{(x - 1.8f) * s, (midY + h * 0.12f) * s},
                        D2D1_POINT_2F{(x - 13.8f) * s, (botY - h * 0.14f) * s},
                        D2D1_POINT_2F{x * s, botY * s}});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{
                        D2D1_POINT_2F{(x - 9.8f) * s, (botY - h * 0.15f) * s},
                        D2D1_POINT_2F{(x + 0.6f) * s, (midY + h * 0.11f) * s},
                        D2D1_POINT_2F{(x - 9.1f) * s, midY * s}});
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{
                        D2D1_POINT_2F{(x + 0.6f) * s, (midY - h * 0.11f) * s},
                        D2D1_POINT_2F{(x - 9.8f) * s, (topY + h * 0.15f) * s},
                        D2D1_POINT_2F{x * s, topY * s}});
                    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                }
                sink->Close();
                sink->Release();
                b.compiledInkFillGeo = geo;
            } else {
                geo->Release();
            }
        }
    }

    if (!b.cubics.empty()) {
        ID2D1PathGeometry* geo = nullptr;
        if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
            ID2D1GeometrySink* sink = nullptr;
            if (SUCCEEDED(geo->Open(&sink)) && sink) {
                for (const auto& c : b.cubics) {
                    sink->BeginFigure(c.p0, D2D1_FIGURE_BEGIN_HOLLOW);
                    sink->AddBezier(D2D1_BEZIER_SEGMENT{c.p1, c.p2, c.p3});
                    sink->EndFigure(D2D1_FIGURE_END_OPEN);
                }
                sink->Close();
                sink->Release();
                b.compiledInkStrokeGeo = geo;
            } else {
                geo->Release();
            }
        }
    }
}

// ============================================================================
// 出版级五线谱排版（移植自 tactum/ScoreCanvasControl.cs 并支持多声部视图）
// ============================================================================
void ScoreRenderer::RebuildLayout() {
    ClearBuckets();
    if (!doc_ || doc_->Empty()) {
        titleW_.clear();
        subtitleW_.clear();
        creditsW_.clear();
        docWidth_ = (std::max)(800.0f, viewportW_);
        docHeight_ = (std::max)(360.0f, viewportH_);
        return;
    }

    const Palette pal = CurrentPalette();
    const double s = zoom_;
    const bool useSmufl = !smuflFont_.empty();
    const int totalMeasures = doc_->MeasureCount();
    const int keyFifths = doc_->keyFifths;
    const int tpq = (std::max)(1, doc_->ticksPerQuarter);
    const int initBeats = doc_->measureTimelines.front().timeBeats;
    const int initBeatType = doc_->measureTimelines.front().timeBeatType;
    const double initBpm = doc_->tempoPoints.empty() ? 100.0 : doc_->tempoPoints.front().bpm;

    // 确定当前渲染数据源（主视图：可选旋律 + 钢琴双手；或单个指定声部）
    const std::vector<NoteEvent>* activeNotes = &doc_->noteEvents;
    const std::vector<PedalInterval>* activePedals = &doc_->pedalIntervals;
    bool hasGuideMelody = doc_->hasGuideMelody && !doc_->guideMelody.notes.empty();
    bool isGrandStaff = true;
    std::wstring mainStaffLabel = L"钢琴";
    std::wstring melodyStaffLabel = Utf8ToWide(doc_->guideMelody.name);
    std::string singleStaffClef = "G";

    if (partViewIndex_ >= 0 && partViewIndex_ < static_cast<int>(doc_->parts.size())) {
        const auto& pt = doc_->parts[static_cast<size_t>(partViewIndex_)];
        activeNotes = &pt.notes;
        activePedals = &pt.pedals;
        hasGuideMelody = false;
        isGrandStaff = (pt.staffCount >= 2);
        mainStaffLabel = Utf8ToWide(pt.name);
        singleStaffClef = pt.clef;
    } else {
        // 若主视图完全无 LH 音符且并非多谱表钢琴，则简洁采用单谱表
        bool hasRh = false, hasLh = false;
        for (const auto& n : *activeNotes) {
            if (n.hand == Hand::RH) hasRh = true;
            else hasLh = true;
        }
        if (!hasGuideMelody && (!hasRh || !hasLh) && doc_->primaryPianoPartIdx < 0 && doc_->parts.size() == 1) {
            isGrandStaff = false;
            mainStaffLabel = Utf8ToWide(doc_->parts[0].name);
            singleStaffClef = doc_->parts[0].clef;
        }
    }

    const double systemHeight = hasGuideMelody
                                    ? kThreeStaffSystemH
                                    : (isGrandStaff ? kTwoStaffSystemH : kSingleStaffSystemH);
    const double keySigW = std::abs(keyFifths) * 8.2;
    const double clefHeaderFirst = 38.0 + keySigW + 30.0;
    const double clefHeaderOther = 38.0 + keySigW + 12.0;

    // 延音线末端计算（用于播放时保持整条延音链高亮）
    std::unordered_map<int, int> tieEndTickByRoot;
    for (const auto& n : *activeNotes) {
        const int rootUid = (n.tieChainRootUid >= 0) ? n.tieChainRootUid : n.uid;
        const int endT = n.onsetTick + (std::max)(tpq / 8, n.durationTick);
        auto it = tieEndTickByRoot.find(rootUid);
        if (it == tieEndTickByRoot.end() || endT > it->second) tieEndTickByRoot[rootUid] = endT;
    }

    // 按小节分组
    std::vector<std::vector<const NoteEvent*>> notesByM(static_cast<size_t>(totalMeasures));
    for (const auto& n : *activeNotes) {
        if (n.measureIndex >= 0 && n.measureIndex < totalMeasures) {
            notesByM[static_cast<size_t>(n.measureIndex)].push_back(&n);
        }
    }
    std::vector<std::vector<const GuideNoteEvent*>> melByM(static_cast<size_t>(totalMeasures));
    if (hasGuideMelody) {
        for (const auto& gn : doc_->guideMelody.notes) {
            if (gn.measureIndex >= 0 && gn.measureIndex < totalMeasures) {
                melByM[static_cast<size_t>(gn.measureIndex)].push_back(&gn);
            }
        }
    }
    std::vector<std::vector<const ScoreMarker*>> markersByM(static_cast<size_t>(totalMeasures));
    for (const auto& mk : doc_->markers) {
        if (mk.measureIndex >= 0 && mk.measureIndex < totalMeasures) {
            markersByM[static_cast<size_t>(mk.measureIndex)].push_back(&mk);
        }
    }
    std::vector<std::vector<const ScoreChordSymbol*>> chordsByM(static_cast<size_t>(totalMeasures));
    for (const auto& ch : doc_->chordSymbols) {
        if (ch.measureIndex >= 0 && ch.measureIndex < totalMeasures) {
            chordsByM[static_cast<size_t>(ch.measureIndex)].push_back(&ch);
        }
    }
    std::vector<std::vector<const ScoreDynamicMark*>> dynsByM(static_cast<size_t>(totalMeasures));
    for (const auto& dy : doc_->dynamics) {
        if (dy.measureIndex >= 0 && dy.measureIndex < totalMeasures) {
            dynsByM[static_cast<size_t>(dy.measureIndex)].push_back(&dy);
        }
    }

    // 自动 8va 与左手临时高音谱号判断
    std::vector<bool> rhOttava(static_cast<size_t>(totalMeasures), false);
    std::vector<bool> lhTrebleClef(static_cast<size_t>(totalMeasures), false);
    if (isGrandStaff) {
        for (int m = 0; m < totalMeasures; ++m) {
            int rhMin = 128, rhMax = -1, lhMin = 128, lhMax = -1;
            for (const NoteEvent* n : notesByM[static_cast<size_t>(m)]) {
                if (n->isGrace) continue;
                if (n->hand == Hand::RH) {
                    rhMin = (std::min)(rhMin, n->midi);
                    rhMax = (std::max)(rhMax, n->midi);
                } else {
                    lhMin = (std::min)(lhMin, n->midi);
                    lhMax = (std::max)(lhMax, n->midi);
                }
            }
            if (rhMax >= 84 && rhMin >= 79) rhOttava[static_cast<size_t>(m)] = true;
            if (lhMax >= 65 && lhMin >= 59) lhTrebleClef[static_cast<size_t>(m)] = true;
            else if (lhMax < 0 && m > 0) lhTrebleClef[static_cast<size_t>(m)] = lhTrebleClef[static_cast<size_t>(m - 1)];
        }
    }

    // 光学小节宽度估算（幂律时值间距）
    std::vector<double> idealW(static_cast<size_t>(totalMeasures), 112.0);
    for (int m = 0; m < totalMeasures; ++m) {
        std::set<int> ticks;
        int lyricsCnt = 0;
        for (const NoteEvent* n : notesByM[static_cast<size_t>(m)]) {
            ticks.insert(n->onsetTick);
            if (!hasGuideMelody && !n->lyric.empty()) ++lyricsCnt;
        }
        for (const GuideNoteEvent* gn : melByM[static_cast<size_t>(m)]) {
            ticks.insert(gn->onsetTick);
            if (!gn->lyric.empty()) ++lyricsCnt;
        }
        if (ticks.empty()) {
            idealW[static_cast<size_t>(m)] = 108.0;
            continue;
        }
        std::vector<int> ordered(ticks.begin(), ticks.end());
        const int endT = doc_->measureTimelines[static_cast<size_t>(m)].endTick;
        double optSum = 0.0;
        for (size_t i = 0; i < ordered.size(); ++i) {
            const int nextT = (i + 1 < ordered.size()) ? ordered[i + 1] : (std::max)(ordered[i] + tpq / 2, endT);
            const double q = (std::max)(0.20, static_cast<double>(nextT - ordered[i]) / static_cast<double>(tpq));
            optSum += std::pow(q, 0.58) * 34.0;
        }
        const double lyricFloor = lyricsCnt * 24.0 + 36.0;
        idealW[static_cast<size_t>(m)] = std::clamp((std::max)(optSum + 46.0, lyricFloor), 124.0, 390.0);
    }

    const double vpLogicalW = (std::max)(680.0, (static_cast<double>(viewportW_) - 20.0) / s);
    const double pageLogicalW = std::clamp(vpLogicalW - kPageOuterPadX * 2.0, 640.0, 1280.0);
    lastBuiltPageLogicalW_ = pageLogicalW;
    liveCenterShiftX_ = 0.0f;
    const double pageOriginX = (std::max)(kPageOuterPadX, (vpLogicalW - pageLogicalW) * 0.5);
    const double pageOriginY = kPageOuterPadY;

    const double budgetFirst = (std::max)(420.0, pageLogicalW - kPagePadLeft - kPagePadRight - clefHeaderFirst);
    const double budgetOther = (std::max)(420.0, pageLogicalW - kPagePadLeft - kPagePadRight - clefHeaderOther);

    // 贪心断行 + 两端齐行
    std::vector<std::vector<std::pair<int, double>>> systems;
    int mCursor = 0;
    while (mCursor < totalMeasures) {
        const double budget = systems.empty() ? budgetFirst : budgetOther;
        std::vector<std::pair<int, double>> row;
        double used = 0.0;
        while (mCursor < totalMeasures) {
            const double w = idealW[static_cast<size_t>(mCursor)];
            if (!row.empty() && (used + w > budget || row.size() >= 4)) break;
            row.emplace_back(mCursor, w);
            used += w;
            ++mCursor;
        }
        const bool isLast = (mCursor >= totalMeasures);
        const double scale = (!isLast || used >= budget * 0.58)
                                 ? (budget / (std::max)(1.0, used))
                                 : (std::min)(1.22, budget / (std::max)(1.0, used));
        for (auto& p : row) p.second *= scale;
        systems.push_back(std::move(row));
    }

    titleW_ = Utf8ToWide(doc_->title);
    if (!doc_->subtitle.empty()) {
        subtitleW_ = Utf8ToWide(doc_->subtitle);
    } else {
        char buf[160] = {};
        std::snprintf(buf, sizeof(buf), "%s  ·  %d/%d  ·  ♩ = %d",
                      KeyFifthsToLabel(keyFifths).c_str(), initBeats, initBeatType,
                      static_cast<int>(std::lround(initBpm)));
        subtitleW_ = Utf8ToWide(buf);
        if (useSmufl) subtitleW_ += L"  ·  " + smuflFont_;
    }
    creditsW_ = Utf8ToWide(doc_->credits);
    titleFontSize_ = static_cast<float>(23.0 * s);

    const double titleBlockH = !creditsW_.empty() ? 92.0 : 72.0;
    const double pageInnerH = titleBlockH + static_cast<double>(systems.size()) * systemHeight + 36.0;
    const double totalLogicalH = pageOriginY + pageInnerH + kPageOuterPadY + 16.0;

    docWidth_ = static_cast<float>((std::max)(vpLogicalW * s, (pageOriginX * 2.0 + pageLogicalW) * s));
    docHeight_ = static_cast<float>((std::max)(360.0, totalLogicalH * s));
    pageLeft_ = static_cast<float>(pageOriginX * s);
    pageWidth_ = static_cast<float>(pageLogicalW * s);
    pageTop_ = static_cast<float>(pageOriginY * s);
    pageHeight_ = static_cast<float>(pageInnerH * s);

    // 排版辅助 Lambda
    auto addKeySig = [&](SystemBucket& b, double x, double topY, bool isBass) {
        if (keyFifths == 0) return;
        const bool isSharp = keyFifths > 0;
        const int cnt = (std::min)(7, std::abs(keyFifths));
        static constexpr double sharpSteps[7] = {0, 3, -1, 2, 5, 1, 4};
        static constexpr double flatSteps[7] = {4, 1, 5, 2, 6, 3, 7};
        const double* steps = isSharp ? sharpSteps : flatSteps;
        const double bassOff = isBass ? 2.0 : 0.0;
        for (int i = 0; i < cnt; ++i) {
            const double ax = (x + i * 7.8) * s;
            const double ly = topY + (steps[i] + bassOff) * (kLineGap * 0.5);
            if (useSmufl) {
                b.smufls.push_back(SmuflCmd{isSharp ? L"\xE262" : L"\xE260",
                                            static_cast<float>(ax), static_cast<float>(ly * s),
                                            static_cast<float>(kStaffH * s), pal.noteInk});
            } else {
                b.texts.push_back(TextCmd{isSharp ? L"\x266F" : L"\x266D",
                                          static_cast<float>(ax), static_cast<float>((ly - 7.5) * s),
                                          static_cast<float>(12.0 * s), pal.noteInk});
            }
        }
    };

    auto addTimeSig = [&](SystemBucket& b, double x, double topY) {
        if (useSmufl) {
            b.smufls.push_back(SmuflCmd{ToSmuflDigits(initBeats), static_cast<float>(x * s),
                                        static_cast<float>((topY + kLineGap) * s),
                                        static_cast<float>(kStaffH * s), pal.noteInk});
            b.smufls.push_back(SmuflCmd{ToSmuflDigits(initBeatType), static_cast<float>(x * s),
                                        static_cast<float>((topY + 3.0 * kLineGap) * s),
                                        static_cast<float>(kStaffH * s), pal.noteInk});
        } else {
            b.texts.push_back(TextCmd{std::to_wstring(initBeats), static_cast<float>(x * s),
                                      static_cast<float>((topY - 2.0) * s), static_cast<float>(15.0 * s),
                                      pal.noteInk, true, false, false, true});
            b.texts.push_back(TextCmd{std::to_wstring(initBeatType), static_cast<float>(x * s),
                                      static_cast<float>((topY + 16.5) * s), static_cast<float>(15.0 * s),
                                      pal.noteInk, true, false, false, true});
        }
    };

    auto addLedgerLines = [&](SystemBucket& b, double nx, double ny, double staffTopY) {
        const double staffBotY = staffTopY + kStaffH;
        if (ny < staffTopY - kLineGap * 0.5) {
            for (double ly = staffTopY - kLineGap; ly >= ny - 1.0; ly -= kLineGap) {
                b.lines.push_back(LineCmd{static_cast<float>((nx - 7.8) * s), static_cast<float>(ly * s),
                                          static_cast<float>((nx + 7.8) * s), static_cast<float>(ly * s),
                                          pal.staffLine, static_cast<float>(0.95 * s)});
            }
        } else if (ny > staffBotY + kLineGap * 0.5) {
            for (double ly = staffBotY + kLineGap; ly <= ny + 1.0; ly += kLineGap) {
                b.lines.push_back(LineCmd{static_cast<float>((nx - 7.8) * s), static_cast<float>(ly * s),
                                          static_cast<float>((nx + 7.8) * s), static_cast<float>(ly * s),
                                          pal.staffLine, static_cast<float>(0.95 * s)});
            }
        }
    };

    auto addTieArc = [&](SystemBucket& b, double x1, double y1, double x2, double y2, bool above) {
        const double dir = above ? -1.0 : 1.0;
        const double sx1 = (x1 + 4.8) * s;
        const double sx2 = (x2 - 4.8) * s;
        if (sx2 <= sx1 + 4.0) return;
        const double sy1 = (y1 + dir * 4.8) * s;
        const double sy2 = (y2 + dir * 4.8) * s;
        const double midX = (sx1 + sx2) * 0.5;
        const double baseMidY = (sy1 + sy2) * 0.5;
        const double arch = std::clamp((sx2 - sx1) * 0.24, 6.5 * s, 15.5 * s) * dir;
        const double belly = 2.3 * s * dir;
        b.arcs.push_back(TaperedArcCmd{
            D2D1_POINT_2F{static_cast<float>(sx1), static_cast<float>(sy1)},
            D2D1_POINT_2F{static_cast<float>(midX), static_cast<float>(baseMidY + arch + belly)},
            D2D1_POINT_2F{static_cast<float>(sx2), static_cast<float>(sy2)},
            D2D1_POINT_2F{static_cast<float>(midX), static_cast<float>(baseMidY + arch - belly * 0.35)},
        });
    };

    auto addAugDot = [&](SystemBucket& b, double x, double ny, double staffTopY) {
        const double rel = (ny - staffTopY) / kLineGap;
        const bool onLine = std::abs(rel - std::round(rel)) < 0.22 && rel >= -0.2 && rel <= 4.2;
        const double dotY = onLine ? (ny - kLineGap * 0.42) : ny;
        b.dots.push_back(DotCmd{static_cast<float>(x * s), static_cast<float>(dotY * s),
                                static_cast<float>(1.5 * s), pal.noteInk});
    };

    auto addWholeBarRest = [&](SystemBucket& b, double cx, double staffTopY) {
        if (useSmufl) {
            b.smufls.push_back(SmuflCmd{L"\xE4E3", static_cast<float>(cx * s),
                                        static_cast<float>((staffTopY + kLineGap) * s),
                                        static_cast<float>(kStaffH * s), pal.noteInk, true});
        } else {
            const float rw = static_cast<float>(10.0 * s);
            const float rh = static_cast<float>(4.4 * s);
            const float x = static_cast<float>(cx * s) - rw * 0.5f;
            const float y = static_cast<float>((staffTopY + kLineGap) * s);
            b.quads.push_back(QuadCmd{D2D1_POINT_2F{x, y}, D2D1_POINT_2F{x + rw, y},
                                      D2D1_POINT_2F{x + rw, y + rh}, D2D1_POINT_2F{x, y + rh}});
        }
    };

    auto addBeamOrFlag = [&](SystemBucket& b, std::vector<BeamNode>& grp) {
        if (grp.empty()) return;
        if (grp.size() == 1) {
            const auto& n = grp[0];
            b.lines.push_back(LineCmd{static_cast<float>(n.stemX), static_cast<float>(n.noteheadY),
                                      static_cast<float>(n.stemX), static_cast<float>(n.idealTipY),
                                      pal.noteInk, static_cast<float>(1.05 * s)});
            if (useSmufl) {
                const wchar_t* gl = n.stemUp ? (n.beamCount >= 2 ? L"\xE242" : L"\xE240")
                                             : (n.beamCount >= 2 ? L"\xE243" : L"\xE241");
                b.smufls.push_back(SmuflCmd{gl, static_cast<float>(n.stemX - 0.5 * s),
                                            static_cast<float>(n.idealTipY),
                                            static_cast<float>(kStaffH * s), pal.noteInk});
            } else {
                const double dir = n.stemUp ? 1.0 : -1.0;
                const int cnt = (std::min)(2, n.beamCount);
                for (int f = 0; f < cnt; ++f) {
                    const double fy = n.idealTipY + f * 6.5 * s * dir;
                    b.cubics.push_back(CubicCmd{
                        D2D1_POINT_2F{static_cast<float>(n.stemX), static_cast<float>(fy)},
                        D2D1_POINT_2F{static_cast<float>(n.stemX + 6.5 * s), static_cast<float>(fy + 4.0 * s * dir)},
                        D2D1_POINT_2F{static_cast<float>(n.stemX + 9.0 * s), static_cast<float>(fy + 10.5 * s * dir)},
                        D2D1_POINT_2F{static_cast<float>(n.stemX + 4.8 * s), static_cast<float>(fy + 16.5 * s * dir)},
                        static_cast<float>(2.0 * s),
                    });
                }
            }
            grp.clear();
            return;
        }

        int upCnt = 0;
        for (const auto& g : grp) if (g.stemUp) ++upCnt;
        const bool stemUp = (upCnt * 2 >= static_cast<int>(grp.size()));
        const auto& first = grp.front();
        const auto& last = grp.back();
        const double dx = (std::max)(1.0, last.stemX - first.stemX);
        double startY = stemUp ? (first.noteheadY - 28.5 * s) : (first.noteheadY + 28.5 * s);
        double endY = stemUp ? (last.noteheadY - 28.5 * s) : (last.noteheadY + 28.5 * s);
        const double slope = std::clamp((endY - startY) / dx, -0.22, 0.22);
        endY = startY + slope * dx;

        const double minClr = 22.5 * s;
        double shift = 0.0;
        for (const auto& n : grp) {
            const double beamAtX = startY + slope * (n.stemX - first.stemX);
            if (stemUp) {
                const double need = (n.noteheadY - minClr) - beamAtX;
                if (need < shift) shift = need;
            } else {
                const double need = (n.noteheadY + minClr) - beamAtX;
                if (need > shift) shift = need;
            }
        }
        startY += shift;
        endY += shift;

        for (const auto& n : grp) {
            const double beamAtX = startY + slope * (n.stemX - first.stemX);
            b.lines.push_back(LineCmd{static_cast<float>(n.stemX), static_cast<float>(n.noteheadY),
                                      static_cast<float>(n.stemX), static_cast<float>(beamAtX),
                                      pal.noteInk, static_cast<float>(1.05 * s)});
        }

        const double dirSign = stemUp ? 1.0 : -1.0;
        auto pushQuad = [&](double x1, double y1, double x2, double y2, double thick) {
            b.quads.push_back(QuadCmd{
                D2D1_POINT_2F{static_cast<float>(x1), static_cast<float>(y1)},
                D2D1_POINT_2F{static_cast<float>(x2), static_cast<float>(y2)},
                D2D1_POINT_2F{static_cast<float>(x2), static_cast<float>(y2 + thick)},
                D2D1_POINT_2F{static_cast<float>(x1), static_cast<float>(y1 + thick)},
            });
        };
        pushQuad(first.stemX, startY, last.stemX, endY, 4.0 * s * dirSign);

        const double subOff = 5.8 * s * dirSign;
        const double subThick = 3.4 * s * dirSign;
        for (size_t i = 0; i < grp.size(); ++i) {
            if (grp[i].beamCount < 2) continue;
            const bool next16 = (i + 1 < grp.size() && grp[i + 1].beamCount >= 2);
            const bool prev16 = (i > 0 && grp[i - 1].beamCount >= 2);
            if (next16) {
                const double x1 = grp[i].stemX, x2 = grp[i + 1].stemX;
                pushQuad(x1, startY + slope * (x1 - first.stemX) + subOff,
                         x2, startY + slope * (x2 - first.stemX) + subOff, subThick);
            } else if (!prev16) {
                const double stub = 8.5 * s * ((i + 1 == grp.size()) ? -1.0 : 1.0);
                const double x1 = grp[i].stemX, x2 = x1 + stub;
                pushQuad(x1, startY + slope * (x1 - first.stemX) + subOff,
                         x2, startY + slope * (x2 - first.stemX) + subOff, subThick);
            }
        }
        grp.clear();
    };

    auto addNotehead = [&](SystemBucket& b, double x, double y, double headW, double headH,
                           bool isWhole, bool isHalf, Hand hand, int onTick, int endTick,
                           int measureIdx, double onSec, bool allowSmufl) {
        const float cx = static_cast<float>(x * s);
        const float cy = static_cast<float>(y * s);
        const float w = static_cast<float>(isWhole ? headW * 1.15 : headW);
        const float h = static_cast<float>(isWhole ? headH * 1.05 : headH);
        if (useSmufl && allowSmufl) {
            const wchar_t* gl = isWhole ? L"\xE0A2" : (isHalf ? L"\xE0A3" : L"\xE0A4");
            b.smufls.push_back(SmuflCmd{gl, cx, cy, static_cast<float>(kStaffH * s), pal.noteInk,
                                        true, true, hand, onTick, endTick});
        } else {
            const bool hollow = isWhole || isHalf;
            b.noteheads.push_back(NoteheadCmd{
                cx, cy, w * 0.5f, h * 0.5f, hollow,
                static_cast<float>(hollow ? 1.85 * s : 0.0),
                hollow ? pal.paperBg : pal.noteInk,
                pal.noteInk,
                isWhole ? 0.0f : -20.0f,
                hand, onTick, endTick,
            });
        }
        const float pad = static_cast<float>(4.5 * s);
        b.noteHits.push_back(NoteHitBox{cx - w * 0.5f - pad, cy - h * 0.5f - pad,
                                        cx + w * 0.5f + pad, cy + h * 0.5f + pad,
                                        measureIdx, onTick, onSec});
    };

    std::unordered_map<int, OpenTieState> openMelTies, openRhTies, openLhTies;
    buckets_.reserve(systems.size());

    for (size_t sysIdx = 0; sysIdx < systems.size(); ++sysIdx) {
        const auto& row = systems[sysIdx];
        const double sysTopY = pageOriginY + titleBlockH + static_cast<double>(sysIdx) * systemHeight;
        const double melodyTopY = sysTopY + 46.0;
        const double trebleTopY = hasGuideMelody ? (melodyTopY + kStaffH + kMelodyToTrebleGap) : (sysTopY + 50.0);
        const double bassTopY = trebleTopY + kStaffH + kTrebleToBassGap;
        const double systemBotY = isGrandStaff ? (bassTopY + kStaffH) : (trebleTopY + kStaffH);
        const double visualTopY = hasGuideMelody ? melodyTopY : trebleTopY;

        SystemBucket bucket;
        bucket.minY = static_cast<float>((sysTopY - 26.0) * s);
        bucket.maxY = static_cast<float>((sysTopY + systemHeight + 26.0) * s);

        const double staffStartX = pageOriginX + kPagePadLeft;
        const double headerW = (sysIdx == 0) ? clefHeaderFirst : clefHeaderOther;
        const double firstMeasureX = staffStartX + headerW;
        double rowMeasureSumW = 0.0;
        for (const auto& p : row) rowMeasureSumW += p.second;
        const double staffEndX = firstMeasureX + rowMeasureSumW;

        // 行首小节号
        if (sysIdx > 0 && !row.empty()) {
            const int fm = row.front().first;
            const std::wstring mLbl = Utf8ToWide(doc_->measureTimelines[static_cast<size_t>(fm)].displayNumber);
            bucket.texts.push_back(TextCmd{mLbl, static_cast<float>((staffStartX + 2.0) * s),
                                           static_cast<float>((visualTopY - 18.0) * s),
                                           static_cast<float>(10.5 * s), pal.measureNum, false, true, false, true});
        }

        // 乐器名称（仅首行）
        if (sysIdx == 0) {
            if (hasGuideMelody) {
                bucket.texts.push_back(TextCmd{melodyStaffLabel, static_cast<float>((staffStartX - 46.0) * s),
                                               static_cast<float>((melodyTopY + 10.0) * s),
                                               static_cast<float>(10.5 * s), pal.measureNum});
            }
            bucket.texts.push_back(TextCmd{mainStaffLabel, static_cast<float>((staffStartX - 50.0) * s),
                                           static_cast<float>((((trebleTopY + systemBotY) * 0.5) - 7.0) * s),
                                           static_cast<float>(10.5 * s), pal.measureNum});
        }

        // 五线谱线 + 谱号 + 调号 + 拍号
        auto emitClef = [&](double topY, const std::string& clefStr) {
            const bool isBass = (clefStr == "F");
            const bool is8vb = (clefStr.find("8vb") != std::string::npos);
            if (useSmufl) {
                const wchar_t* gl = isBass ? L"\xE062" : (is8vb ? L"\xE052" : L"\xE050");
                const double baseY = isBass ? (topY + kLineGap) : (topY + 3.0 * kLineGap);
                bucket.smufls.push_back(SmuflCmd{gl, static_cast<float>((staffStartX + 6.0) * s),
                                                 static_cast<float>(baseY * s),
                                                 static_cast<float>(kStaffH * s), pal.noteInk});
            } else {
                const wchar_t* txt = isBass ? L"F" : L"G";
                bucket.texts.push_back(TextCmd{txt, static_cast<float>((staffStartX + 8.0) * s),
                                               static_cast<float>((topY + 8.0) * s),
                                               static_cast<float>(16.0 * s), pal.noteInk, true, true, false, true});
            }
            addKeySig(bucket, staffStartX + 32.0, topY, isBass);
            if (sysIdx == 0) addTimeSig(bucket, staffStartX + 36.0 + keySigW, topY);
        };

        if (hasGuideMelody) {
            bucket.lines.push_back(LineCmd{static_cast<float>(staffStartX * s), static_cast<float>(melodyTopY * s),
                                           static_cast<float>(staffStartX * s), static_cast<float>(systemBotY * s),
                                           pal.noteInk, static_cast<float>(1.3 * s)});
            for (int l = 0; l < 5; ++l) {
                const float y = static_cast<float>((melodyTopY + l * kLineGap) * s);
                bucket.lines.push_back(LineCmd{static_cast<float>(staffStartX * s), y,
                                               static_cast<float>(staffEndX * s), y, pal.staffLine, static_cast<float>(0.9 * s)});
            }
            emitClef(melodyTopY, doc_->guideMelody.clef);
        }

        if (isGrandStaff) {
            bucket.braces.push_back(BraceCmd{static_cast<float>(staffStartX - 4.5), static_cast<float>(trebleTopY),
                                             static_cast<float>(systemBotY), static_cast<float>(s)});
        }
        bucket.lines.push_back(LineCmd{static_cast<float>(staffStartX * s), static_cast<float>(trebleTopY * s),
                                       static_cast<float>(staffStartX * s), static_cast<float>(systemBotY * s),
                                       pal.noteInk, static_cast<float>(1.35 * s)});
        for (int l = 0; l < 5; ++l) {
            const float ty = static_cast<float>((trebleTopY + l * kLineGap) * s);
            bucket.lines.push_back(LineCmd{static_cast<float>(staffStartX * s), ty,
                                           static_cast<float>(staffEndX * s), ty, pal.staffLine, static_cast<float>(0.9 * s)});
            if (isGrandStaff) {
                const float by = static_cast<float>((bassTopY + l * kLineGap) * s);
                bucket.lines.push_back(LineCmd{static_cast<float>(staffStartX * s), by,
                                               static_cast<float>(staffEndX * s), by, pal.staffLine, static_cast<float>(0.9 * s)});
            }
        }
        if (isGrandStaff) {
            emitClef(trebleTopY, "G");
            const bool firstLhTreble = !row.empty() && lhTrebleClef[static_cast<size_t>(row.front().first)];
            emitClef(bassTopY, firstLhTreble ? "G" : "F");
        } else {
            emitClef(trebleTopY, singleStaffClef);
        }

        // 首行速度标记
        if (sysIdx == 0) {
            std::wstring tempoTxt;
            if (!doc_->tempoExpression.empty()) {
                tempoTxt = Utf8ToWide(doc_->tempoExpression);
            } else {
                char tbuf[48] = {};
                std::snprintf(tbuf, sizeof(tbuf), "♩ = %d", static_cast<int>(std::lround(initBpm)));
                tempoTxt = Utf8ToWide(tbuf);
            }
            const double offX = (!markersByM[0].empty()) ? 48.0 : 2.0;
            bucket.texts.push_back(TextCmd{tempoTxt, static_cast<float>((firstMeasureX + offX) * s),
                                           static_cast<float>((visualTopY - 39.0) * s),
                                           static_cast<float>(11.2 * s), pal.noteInk, true});
        }

        auto emitBarline = [&](double mx, bool startRep, bool endRep, bool endDouble) {
            auto drawV = [&](double x, float thick, D2D1_COLOR_F col) {
                if (hasGuideMelody) {
                    bucket.lines.push_back(LineCmd{static_cast<float>(x * s), static_cast<float>(melodyTopY * s),
                                                   static_cast<float>(x * s), static_cast<float>((melodyTopY + kStaffH) * s), col, thick});
                }
                bucket.lines.push_back(LineCmd{static_cast<float>(x * s), static_cast<float>(trebleTopY * s),
                                               static_cast<float>(x * s), static_cast<float>(systemBotY * s), col, thick});
            };
            auto drawDots = [&](double dx) {
                const float r = static_cast<float>(1.7 * s);
                if (hasGuideMelody) {
                    bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((melodyTopY + 1.5 * kLineGap) * s), r, pal.noteInk});
                    bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((melodyTopY + 2.5 * kLineGap) * s), r, pal.noteInk});
                }
                bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((trebleTopY + 1.5 * kLineGap) * s), r, pal.noteInk});
                bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((trebleTopY + 2.5 * kLineGap) * s), r, pal.noteInk});
                if (isGrandStaff) {
                    bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((bassTopY + 1.5 * kLineGap) * s), r, pal.noteInk});
                    bucket.dots.push_back(DotCmd{static_cast<float>(dx * s), static_cast<float>((bassTopY + 2.5 * kLineGap) * s), r, pal.noteInk});
                }
            };

            if (!startRep && !endRep) {
                if (endDouble) {
                    drawV(mx - 3.4, static_cast<float>(1.0 * s), pal.noteInk);
                    drawV(mx, static_cast<float>(1.0 * s), pal.noteInk);
                } else {
                    drawV(mx, static_cast<float>(1.0 * s), pal.barline);
                }
                return;
            }
            if (endRep && startRep) {
                drawDots(mx - 7.5);
                drawV(mx - 3.2, static_cast<float>(1.0 * s), pal.noteInk);
                drawV(mx, static_cast<float>(3.0 * s), pal.noteInk);
                drawV(mx + 3.2, static_cast<float>(1.0 * s), pal.noteInk);
                drawDots(mx + 7.5);
            } else if (endRep) {
                drawDots(mx - 8.2);
                drawV(mx - 4.0, static_cast<float>(1.0 * s), pal.noteInk);
                drawV(mx, static_cast<float>(3.0 * s), pal.noteInk);
            } else {
                drawV(mx, static_cast<float>(3.0 * s), pal.noteInk);
                drawV(mx + 4.0, static_cast<float>(1.0 * s), pal.noteInk);
                drawDots(mx + 8.2);
            }
        };

        double curX = firstMeasureX;
        double ottavaStart = -1.0, ottavaEnd = -1.0;
        auto flushOttava = [&]() {
            if (ottavaStart >= 0.0 && ottavaEnd > ottavaStart + 10.0) {
                const double oy = trebleTopY - 24.0;
                bucket.texts.push_back(TextCmd{L"8va", static_cast<float>(ottavaStart * s), static_cast<float>((oy - 6.0) * s),
                                               static_cast<float>(10.0 * s), pal.noteInk, true, true, false, true});
                bucket.lines.push_back(LineCmd{static_cast<float>((ottavaStart + 23.0) * s), static_cast<float>(oy * s),
                                               static_cast<float>(ottavaEnd * s), static_cast<float>(oy * s),
                                               pal.noteInk, static_cast<float>(1.0 * s), true});
                bucket.lines.push_back(LineCmd{static_cast<float>(ottavaEnd * s), static_cast<float>(oy * s),
                                               static_cast<float>(ottavaEnd * s), static_cast<float>((oy + 7.0) * s),
                                               pal.noteInk, static_cast<float>(1.0 * s)});
            }
            ottavaStart = ottavaEnd = -1.0;
        };

        struct SysMeasureSpan { double x, w; int st, et; };
        std::vector<SysMeasureSpan> sysMeasureSpans;

        for (size_t localIdx = 0; localIdx < row.size(); ++localIdx) {
            const int m = row[localIdx].first;
            const double mw = row[localIdx].second;
            const double mx = curX;
            curX += mw;

            const auto& tl = doc_->measureTimelines[static_cast<size_t>(m)];
            measureRects_[m] = MeasureRect{
                static_cast<float>(mx * s), static_cast<float>(mw),
                static_cast<float>(visualTopY * s), static_cast<float>(systemBotY * s),
                static_cast<float>(sysTopY * s),
            };
            sysMeasureSpans.push_back(SysMeasureSpan{mx, mw, tl.startTick, tl.endTick});

            // 段落标记
            if (!markersByM[static_cast<size_t>(m)].empty()) {
                std::string mkJoined;
                for (size_t k = 0; k < markersByM[static_cast<size_t>(m)].size(); ++k) {
                    if (k > 0) mkJoined += " · ";
                    mkJoined += markersByM[static_cast<size_t>(m)][k]->name;
                }
                const double mkX = (localIdx == 0) ? (staffStartX + 2.0) : (mx + 2.0);
                bucket.texts.push_back(TextCmd{Utf8ToWide(mkJoined), static_cast<float>(mkX * s),
                                               static_cast<float>((visualTopY - 39.0) * s),
                                               static_cast<float>(12.0 * s), pal.noteInk, true});
            }

            // 小节线
            if (localIdx > 0) {
                const auto& prevTl = doc_->measureTimelines[static_cast<size_t>(row[localIdx - 1].first)];
                emitBarline(mx, tl.startRepeat, prevTl.endRepeat, prevTl.endDoubleBarline);
            } else if (tl.startRepeat) {
                emitBarline(mx, true, false, false);
            }

            double leftInset = tl.startRepeat ? 10.0 : 0.0;
            if (isGrandStaff && localIdx > 0 && lhTrebleClef[static_cast<size_t>(m)] != lhTrebleClef[static_cast<size_t>(row[localIdx - 1].first)]) {
                if (useSmufl) {
                    const wchar_t* gl = lhTrebleClef[static_cast<size_t>(m)] ? L"\xE050" : L"\xE062";
                    const double baseY = lhTrebleClef[static_cast<size_t>(m)] ? (bassTopY + 3.0 * kLineGap) : (bassTopY + kLineGap);
                    bucket.smufls.push_back(SmuflCmd{gl, static_cast<float>((mx + leftInset + 3.0) * s),
                                                     static_cast<float>(baseY * s),
                                                     static_cast<float>(kStaffH * 0.78 * s), pal.noteInk});
                }
                leftInset += 20.0;
            }

            if (isGrandStaff && rhOttava[static_cast<size_t>(m)]) {
                if (ottavaStart < 0.0) ottavaStart = mx + 14.0;
                ottavaEnd = mx + mw - 8.0;
            } else {
                flushOttava();
            }

            // 幂律光学横坐标计算
            std::set<int> tickSet;
            for (const NoteEvent* n : notesByM[static_cast<size_t>(m)]) tickSet.insert(n->onsetTick);
            for (const GuideNoteEvent* gn : melByM[static_cast<size_t>(m)]) tickSet.insert(gn->onsetTick);
            std::vector<int> uniqueTicks(tickSet.begin(), tickSet.end());
            std::unordered_map<int, double> xByTick;

            const double innerLeft = mx + leftInset + 18.0;
            const double innerSpan = (std::max)(38.0, mw - leftInset - 34.0);
            if (!uniqueTicks.empty()) {
                std::vector<double> wts(uniqueTicks.size() + 1, 0.0);
                const double leadQ = (std::max)(0.0, static_cast<double>(uniqueTicks.front() - tl.startTick) / static_cast<double>(tpq));
                wts[0] = (leadQ > 0.05) ? std::pow(leadQ, 0.58) : 0.0;
                double totW = wts[0];
                for (size_t i = 0; i < uniqueTicks.size(); ++i) {
                    const int nextT = (i + 1 < uniqueTicks.size()) ? uniqueTicks[i + 1] : (std::max)(uniqueTicks[i] + tpq / 2, tl.endTick);
                    const double q = (std::max)(0.22, static_cast<double>(nextT - uniqueTicks[i]) / static_cast<double>(tpq));
                    wts[i + 1] = std::pow(q, 0.58);
                    totW += wts[i + 1];
                }
                double acc = wts[0];
                for (size_t i = 0; i < uniqueTicks.size(); ++i) {
                    const double frac = (totW > 1e-5) ? std::clamp(acc / totW, 0.0, 0.94) : 0.0;
                    xByTick[uniqueTicks[i]] = innerLeft + frac * innerSpan;
                    acc += wts[i + 1];
                }
            }

            auto resolveTickX = [&](int tick) -> double {
                auto it = xByTick.find(tick);
                if (it != xByTick.end()) return it->second;
                const int span = (std::max)(1, tl.endTick - tl.startTick);
                const double frac = std::clamp(static_cast<double>(tick - tl.startTick) / static_cast<double>(span), 0.0, 0.92);
                return innerLeft + frac * innerSpan;
            };

            // 播放光带锚点（tick -> logicalX）
            {
                std::vector<PlayheadAnchor> anchors;
                anchors.reserve(uniqueTicks.size() + 2);
                anchors.push_back(PlayheadAnchor{tl.startTick, mx + leftInset + 14.0});
                for (int tk : uniqueTicks) {
                    if (tk > anchors.back().tick) anchors.push_back(PlayheadAnchor{tk, xByTick[tk]});
                    else if (tk == anchors.back().tick) anchors.back().logicalX = xByTick[tk];
                }
                if (tl.endTick > anchors.back().tick) anchors.push_back(PlayheadAnchor{tl.endTick, mx + mw - 8.0});
                playheadAnchors_[m] = std::move(anchors);
            }

            // 和弦符号
            {
                double lastChX = -1e9;
                for (const ScoreChordSymbol* ch : chordsByM[static_cast<size_t>(m)]) {
                    double cx = resolveTickX(ch->tick) - 4.0;
                    if (cx < lastChX + 26.0) cx = lastChX + 26.0;
                    if (cx > mx + mw - 14.0) cx = mx + mw - 14.0;
                    bucket.texts.push_back(TextCmd{Utf8ToWide(ch->symbol), static_cast<float>(cx * s),
                                                   static_cast<float>((visualTopY - 21.0) * s),
                                                   static_cast<float>(11.0 * s), pal.noteInk, true, false, false, true});
                    lastChX = cx + static_cast<double>(ch->symbol.size()) * 5.0;
                }
            }

            // 力度记号
            if (isGrandStaff) {
                const double dynY = trebleTopY + kStaffH + kTrebleToBassGap * 0.34;
                for (const ScoreDynamicMark* dy : dynsByM[static_cast<size_t>(m)]) {
                    bucket.texts.push_back(TextCmd{Utf8ToWide(dy->text), static_cast<float>(resolveTickX(dy->tick) * s),
                                                   static_cast<float>(dynY * s), static_cast<float>(11.5 * s),
                                                   pal.noteInk, true, true, true, true});
                }
            }

            // 旋律引导谱表
            if (hasGuideMelody) {
                const auto& mels = melByM[static_cast<size_t>(m)];
                if (mels.empty()) {
                    addWholeBarRest(bucket, mx + leftInset + (mw - leftInset) * 0.5, melodyTopY);
                } else {
                    const bool octUp = doc_->guideMelody.clef.find("8vb") != std::string::npos;
                    const double midY = melodyTopY + 2.0 * kLineGap;
                    std::unordered_map<int, int> accState;
                    std::vector<BeamNode> beamGrp;
                    for (const GuideNoteEvent* gn : mels) {
                        const double nx = resolveTickX(gn->onsetTick);
                        const int visMidi = octUp ? (std::min)(108, gn->midi + 12) : gn->midi;
                        const auto [dPos, alt] = SpellMidiForKey(visMidi, keyFifths);
                        const double ny = DiatonicPosToStaffY(dPos, true, melodyTopY);
                        const bool isWhole = gn->durationTick >= tpq * 3.6;
                        const bool isHalf = !isWhole && gn->durationTick >= tpq * 1.75;
                        const bool isDot = IsDottedDuration(gn->durationTick, tpq);
                        const int beamCnt = (gn->durationTick <= tpq * 0.78) ? (gn->durationTick <= tpq * 0.38 ? 2 : 1) : 0;
                        const double hw = 9.4 * s, hh = 6.8 * s;

                        addLedgerLines(bucket, nx, ny, melodyTopY);
                        if (!gn->isTieStop) {
                            const std::wstring ag = ResolveAccidentalGlyph(dPos, alt, keyFifths, accState, useSmufl);
                            if (!ag.empty()) {
                                if (useSmufl) {
                                    bucket.smufls.push_back(SmuflCmd{ag, static_cast<float>((nx - 13.0) * s), static_cast<float>(ny * s),
                                                                     static_cast<float>(kStaffH * s), pal.noteInk});
                                } else {
                                    bucket.texts.push_back(TextCmd{ag, static_cast<float>((nx - 11.5) * s), static_cast<float>((ny - 7.5) * s),
                                                                   static_cast<float>(11.0 * s), pal.noteInk});
                                }
                            }
                        }

                        const bool stemUp = (ny >= midY);
                        if (!isWhole) {
                            const double stemX = (nx + (stemUp ? hw / (2.0 * s) - 0.65 : -hw / (2.0 * s) + 0.65)) * s;
                            const double tipY = stemUp ? (ny - 27.0) * s : (ny + 27.0) * s;
                            if (beamCnt > 0) {
                                const int bb = (std::max)(0, (gn->onsetTick - tl.startTick) / tpq);
                                if (!beamGrp.empty() && (beamGrp.back().beatBucket / 2 != bb / 2 || beamGrp.size() >= 4)) {
                                    addBeamOrFlag(bucket, beamGrp);
                                }
                                beamGrp.push_back(BeamNode{stemX, ny * s, tipY, beamCnt, stemUp, bb});
                            } else {
                                addBeamOrFlag(bucket, beamGrp);
                                bucket.lines.push_back(LineCmd{static_cast<float>(stemX), static_cast<float>(ny * s),
                                                               static_cast<float>(stemX), static_cast<float>(tipY),
                                                               pal.noteInk, static_cast<float>(1.05 * s)});
                            }
                        } else {
                            addBeamOrFlag(bucket, beamGrp);
                        }

                        addNotehead(bucket, nx, ny, hw, hh, isWhole, isHalf, Hand::RH,
                                    gn->onsetTick, gn->onsetTick + (std::max)(tpq / 8, gn->durationTick),
                                    m, gn->onsetSec, true);
                        if (isDot) addAugDot(bucket, nx + 8.0, ny, melodyTopY);

                        if (gn->isTieStop) {
                            auto tit = openMelTies.find(gn->midi);
                            if (tit != openMelTies.end()) {
                                if (tit->second.sysIdx == static_cast<int>(sysIdx)) {
                                    addTieArc(bucket, tit->second.x, tit->second.y, nx, ny, tit->second.above);
                                } else {
                                    addTieArc(bucket, (std::max)(mx + 2.0, nx - 18.0), ny, nx, ny, tit->second.above);
                                }
                                if (!gn->isTieStart) openMelTies.erase(tit);
                            }
                        }
                        if (gn->isTieStart) openMelTies[gn->midi] = OpenTieState{nx, ny, !stemUp, static_cast<int>(sysIdx)};
                        if (!gn->lyric.empty()) {
                            bucket.texts.push_back(TextCmd{Utf8ToWide(gn->lyric), static_cast<float>(nx * s),
                                                           static_cast<float>((melodyTopY + kStaffH + 10.0) * s),
                                                           static_cast<float>(11.0 * s), pal.lyricInk, false, false, true});
                        }
                    }
                    addBeamOrFlag(bucket, beamGrp);
                }
            }

            // 主谱表（单谱表或钢琴双手大谱表）
            const int staffPasses = isGrandStaff ? 2 : 1;
            const int beatGroupDiv = (tl.timeBeats == 4) ? 2 : 1;

            for (int sp = 0; sp < staffPasses; ++sp) {
                const bool isUpper = (sp == 0);
                const Hand targetHand = isGrandStaff ? (isUpper ? Hand::RH : Hand::LH) : Hand::RH;
                const bool clefIsTreble = isGrandStaff
                                              ? (isUpper || lhTrebleClef[static_cast<size_t>(m)])
                                              : (singleStaffClef != "F");
                const int visShift = (isGrandStaff && isUpper && rhOttava[static_cast<size_t>(m)]) ? -12 : 0;
                const double staffTopY = isUpper ? trebleTopY : bassTopY;
                const double staffMidY = staffTopY + 2.0 * kLineGap;
                auto& openTies = isUpper ? openRhTies : openLhTies;

                std::vector<const NoteEvent*> handNotes;
                for (const NoteEvent* n : notesByM[static_cast<size_t>(m)]) {
                    if (!isGrandStaff || n->hand == targetHand) handNotes.push_back(n);
                }
                if (handNotes.empty()) {
                    addWholeBarRest(bucket, mx + leftInset + (mw - leftInset) * 0.5, staffTopY);
                    continue;
                }

                // 按 (onsetTick, isGrace, graceOrder) 归组成和弦柱
                std::map<std::tuple<int, int, int>, std::vector<const NoteEvent*>> chordGroups;
                for (const NoteEvent* n : handNotes) {
                    chordGroups[{n->onsetTick, n->isGrace ? 0 : 1, n->isGrace ? n->graceOrder : 0}].push_back(n);
                }

                std::unordered_map<int, int> accState;
                std::vector<BeamNode> beamGrp;

                for (auto& [ckey, notes] : chordGroups) {
                    const int onsetTick = std::get<0>(ckey);
                    const bool isGrace = (std::get<1>(ckey) == 0);
                    std::sort(notes.begin(), notes.end(), [](const NoteEvent* a, const NoteEvent* b) { return a->midi < b->midi; });

                    double baseX = resolveTickX(onsetTick);
                    if (isGrace) baseX -= 10.0;

                    struct Spelled { const NoteEvent* n; int dPos; int alt; double y; };
                    std::vector<Spelled> spList;
                    spList.reserve(notes.size());
                    double topY = 1e9, botY = -1e9;
                    int maxDur = 0;
                    bool anyArp = false;
                    for (const NoteEvent* n : notes) {
                        const int dm = std::clamp(n->midi + visShift, 21, 108);
                        const auto [dp, al] = SpellMidiForKey(dm, keyFifths);
                        const double ny = DiatonicPosToStaffY(dp, clefIsTreble, staffTopY);
                        spList.push_back(Spelled{n, dp, al, ny});
                        topY = (std::min)(topY, ny);
                        botY = (std::max)(botY, ny);
                        maxDur = (std::max)(maxDur, n->durationTick);
                        if (n->isArpeggiated) anyArp = true;
                    }

                    const bool stemUp = ((topY + botY) * 0.5 >= staffMidY);
                    const double hw = (isGrace ? 6.6 : 9.6) * s;
                    const double hh = (isGrace ? 4.9 : 6.9) * s;
                    const bool isWhole = maxDur >= tpq * 3.6;
                    const bool isHalf = !isWhole && maxDur >= tpq * 1.75;
                    const bool isDot = !isGrace && IsDottedDuration(maxDur, tpq);
                    const int beamCnt = (!isGrace && maxDur <= tpq * 0.78) ? (maxDur <= tpq * 0.38 ? 2 : 1) : 0;

                    const double stemX = (baseX + (stemUp ? hw / (2.0 * s) - 0.65 : -hw / (2.0 * s) + 0.65)) * s;
                    const double stemLen = 29.0 * s;
                    const double stemTipY = stemUp ? (topY * s - stemLen) : (botY * s + stemLen);
                    const double stemStartY = stemUp ? (botY * s) : (topY * s);

                    if (!isWhole) {
                        if (beamCnt > 0) {
                            const int beatIdx = (std::max)(0, (onsetTick - tl.startTick) / tpq);
                            const int beatBucket = beatIdx / beatGroupDiv;
                            if (!beamGrp.empty() && (beamGrp.back().beatBucket != beatBucket || beamGrp.size() >= 4)) {
                                addBeamOrFlag(bucket, beamGrp);
                            }
                            beamGrp.push_back(BeamNode{stemX, stemStartY, stemTipY, beamCnt, stemUp, beatBucket});
                        } else {
                            addBeamOrFlag(bucket, beamGrp);
                            bucket.lines.push_back(LineCmd{static_cast<float>(stemX), static_cast<float>(stemStartY),
                                                           static_cast<float>(stemX), static_cast<float>(stemTipY),
                                                           pal.noteInk, static_cast<float>(1.05 * s)});
                        }
                    } else {
                        addBeamOrFlag(bucket, beamGrp);
                    }

                    if (anyArp && notes.size() >= 2) {
                        const double arpX = baseX - 11.5;
                        for (double ay = topY - 2.0; ay <= botY + 1.0; ay += 4.5) {
                            bucket.cubics.push_back(CubicCmd{
                                D2D1_POINT_2F{static_cast<float>(arpX * s), static_cast<float>(ay * s)},
                                D2D1_POINT_2F{static_cast<float>((arpX - 2.4) * s), static_cast<float>((ay + 1.5) * s)},
                                D2D1_POINT_2F{static_cast<float>((arpX + 2.4) * s), static_cast<float>((ay + 3.0) * s)},
                                D2D1_POINT_2F{static_cast<float>(arpX * s), static_cast<float>((ay + 4.5) * s)},
                                static_cast<float>(1.15 * s),
                            });
                        }
                    }

                    // 二度音程错位避让
                    std::vector<bool> displaced(spList.size(), false);
                    if (stemUp) {
                        for (size_t i = 1; i < spList.size(); ++i) {
                            if (!displaced[i - 1] && std::abs(spList[i].dPos - spList[i - 1].dPos) == 1) displaced[i] = true;
                        }
                    } else if (spList.size() >= 2) {
                        for (size_t i = spList.size() - 1; i > 0; --i) {
                            if (!displaced[i] && std::abs(spList[i].dPos - spList[i - 1].dPos) == 1) displaced[i - 1] = true;
                        }
                    }

                    int accCol = 0;
                    for (size_t i = 0; i < spList.size(); ++i) {
                        const auto& it = spList[i];
                        const NoteEvent* n = it.n;
                        const double nx = baseX + (displaced[i] ? (stemUp ? (hw / s - 1.1) : -(hw / s - 1.1)) : 0.0);
                        addLedgerLines(bucket, nx, it.y, staffTopY);

                        if (!n->isTieStop) {
                            const std::wstring ag = ResolveAccidentalGlyph(it.dPos, it.alt, keyFifths, accState, useSmufl);
                            if (!ag.empty()) {
                                if (useSmufl) {
                                    bucket.smufls.push_back(SmuflCmd{ag, static_cast<float>((baseX - 13.0 - accCol * 8.0) * s),
                                                                     static_cast<float>(it.y * s),
                                                                     static_cast<float>(kStaffH * s), pal.noteInk});
                                } else {
                                    bucket.texts.push_back(TextCmd{ag, static_cast<float>((baseX - 11.5 - accCol * 7.5) * s),
                                                                   static_cast<float>((it.y - 7.5) * s),
                                                                   static_cast<float>(11.5 * s), pal.noteInk});
                                }
                                ++accCol;
                            }
                        }

                        const int rootUid = (n->tieChainRootUid >= 0) ? n->tieChainRootUid : n->uid;
                        auto teIt = tieEndTickByRoot.find(rootUid);
                        const int endTick = (teIt != tieEndTickByRoot.end()) ? teIt->second : (n->onsetTick + (std::max)(tpq / 8, n->durationTick));
                        addNotehead(bucket, nx, it.y, hw, hh, isWhole, isHalf, n->hand, n->onsetTick, endTick,
                                    m, n->onsetSec, !isGrace);
                        if (isDot) addAugDot(bucket, (std::max)(nx, baseX) + 8.4, it.y, staffTopY);

                        if (n->isTieStop) {
                            auto tit = openTies.find(n->midi);
                            if (tit != openTies.end()) {
                                if (tit->second.sysIdx == static_cast<int>(sysIdx)) {
                                    addTieArc(bucket, tit->second.x, tit->second.y, nx, it.y, tit->second.above);
                                } else {
                                    addTieArc(bucket, (std::max)(mx + 2.0, nx - 18.0), it.y, nx, it.y, tit->second.above);
                                }
                                if (!n->isTieStart) openTies.erase(tit);
                            }
                        }
                        if (n->isTieStart) {
                            openTies[n->midi] = OpenTieState{nx, it.y, isUpper ? !stemUp : false, static_cast<int>(sysIdx)};
                        }
                        if (!hasGuideMelody && !n->lyric.empty() && i == 0) {
                            bucket.texts.push_back(TextCmd{Utf8ToWide(n->lyric), static_cast<float>(nx * s),
                                                           static_cast<float>((staffTopY + kStaffH + 10.0) * s),
                                                           static_cast<float>(11.0 * s), pal.lyricInk, false, false, true});
                        }
                    }
                }
                addBeamOrFlag(bucket, beamGrp);
            }
        }
        flushOttava();

        // 跨行延音线尾部提示弧
        if (sysIdx + 1 < systems.size()) {
            auto emitStubs = [&](const std::unordered_map<int, OpenTieState>& mp) {
                for (const auto& [midi, st] : mp) {
                    if (st.sysIdx == static_cast<int>(sysIdx) && staffEndX - 2.0 > st.x + 8.0) {
                        addTieArc(bucket, st.x, st.y, staffEndX - 2.0, st.y, st.above);
                    }
                }
            };
            emitStubs(openMelTies);
            emitStubs(openRhTies);
            emitStubs(openLhTies);
        }

        // 延音踏板标记 (Ped. + 括号线)
        if (activePedals && !activePedals->empty() && !sysMeasureSpans.empty()) {
            const int minT = sysMeasureSpans.front().st;
            const int maxT = sysMeasureSpans.back().et;
            const double pedY = systemBotY + 30.0;
            auto tickToX = [&](int tk) -> double {
                for (const auto& sm : sysMeasureSpans) {
                    if (tk >= sm.st && tk <= sm.et) {
                        const double frac = std::clamp(static_cast<double>(tk - sm.st) / static_cast<double>((std::max)(1, sm.et - sm.st)), 0.0, 1.0);
                        return sm.x + 12.0 + frac * (std::max)(12.0, sm.w - 22.0);
                    }
                }
                return (tk < minT) ? (sysMeasureSpans.front().x + 8.0) : (sysMeasureSpans.back().x + sysMeasureSpans.back().w - 8.0);
            };
            bool emittedGlyph = false;
            const D2D1_COLOR_F pedCol = WithAlpha(pal.measureNum, 0.88f);
            for (const auto& ped : *activePedals) {
                if (ped.endTick <= minT || ped.startTick >= maxT) continue;
                const bool startsHere = ped.startTick >= minT;
                const bool endsHere = ped.endTick <= maxT;
                const double x1 = tickToX((std::max)(ped.startTick, minT));
                const double x2 = tickToX((std::min)(ped.endTick, maxT));
                if (x2 <= x1 + 6.0) continue;
                double lineStart = x1;
                if (startsHere) {
                    if (minT == 0 && !emittedGlyph) {
                        emittedGlyph = true;
                        if (useSmufl) {
                            bucket.smufls.push_back(SmuflCmd{L"\xE650", static_cast<float>(x1 * s), static_cast<float>((pedY + 1.0) * s),
                                                             static_cast<float>(kStaffH * 0.72 * s), pedCol});
                        } else {
                            bucket.texts.push_back(TextCmd{L"Ped.", static_cast<float>(x1 * s), static_cast<float>((pedY - 8.0) * s),
                                                           static_cast<float>(9.5 * s), pedCol, true, true, false, true});
                        }
                        lineStart = x1 + 22.0;
                    } else {
                        bucket.lines.push_back(LineCmd{static_cast<float>(x1 * s), static_cast<float>((pedY - 5.5) * s),
                                                       static_cast<float>(x1 * s), static_cast<float>(pedY * s),
                                                       pedCol, static_cast<float>(0.85 * s)});
                    }
                }
                if (x2 > lineStart + 4.0) {
                    bucket.lines.push_back(LineCmd{static_cast<float>(lineStart * s), static_cast<float>(pedY * s),
                                                   static_cast<float>(x2 * s), static_cast<float>(pedY * s),
                                                   pedCol, static_cast<float>(0.85 * s)});
                }
                if (endsHere) {
                    bucket.lines.push_back(LineCmd{static_cast<float>(x2 * s), static_cast<float>(pedY * s),
                                                   static_cast<float>(x2 * s), static_cast<float>((pedY - 5.5) * s),
                                                   pedCol, static_cast<float>(0.85 * s)});
                }
            }
        }

        // 行尾小节线 / 终止双纵线
        const int lastM = row.empty() ? -1 : row.back().first;
        const bool lastEndRep = (lastM >= 0) && doc_->measureTimelines[static_cast<size_t>(lastM)].endRepeat;
        const bool lastEndDbl = (lastM >= 0) && doc_->measureTimelines[static_cast<size_t>(lastM)].endDoubleBarline;
        if (sysIdx + 1 == systems.size()) {
            if (hasGuideMelody) {
                bucket.lines.push_back(LineCmd{static_cast<float>((staffEndX - 4.4) * s), static_cast<float>(melodyTopY * s),
                                               static_cast<float>((staffEndX - 4.4) * s), static_cast<float>((melodyTopY + kStaffH) * s),
                                               pal.noteInk, static_cast<float>(0.95 * s)});
                bucket.lines.push_back(LineCmd{static_cast<float>(staffEndX * s), static_cast<float>(melodyTopY * s),
                                               static_cast<float>(staffEndX * s), static_cast<float>((melodyTopY + kStaffH) * s),
                                               pal.noteInk, static_cast<float>(3.4 * s)});
            }
            bucket.lines.push_back(LineCmd{static_cast<float>((staffEndX - 4.4) * s), static_cast<float>(trebleTopY * s),
                                           static_cast<float>((staffEndX - 4.4) * s), static_cast<float>(systemBotY * s),
                                           pal.noteInk, static_cast<float>(0.95 * s)});
            bucket.lines.push_back(LineCmd{static_cast<float>(staffEndX * s), static_cast<float>(trebleTopY * s),
                                           static_cast<float>(staffEndX * s), static_cast<float>(systemBotY * s),
                                           pal.noteInk, static_cast<float>(3.4 * s)});
        } else {
            emitBarline(staffEndX, false, lastEndRep, lastEndDbl);
        }

        CompileBucketGeometries(bucket);
        buckets_.push_back(std::move(bucket));
    }

    RecomputePlayheadGeom();
}

// ============================================================================
// GPU 60fps 渲染（视口裁切 + 零堆分配）
// ============================================================================
void ScoreRenderer::DrawEmptyState(float viewW, float viewH, const Palette& pal) {
    const float cardW = (std::min)(520.0f, viewW - 48.0f);
    const float cardH = 236.0f;
    const float cx = (viewW - cardW) * 0.5f;
    const float cy = (std::max)(32.0f, (viewH - cardH) * 0.44f);

    const D2D1_ROUNDED_RECT card{D2D1_RECT_F{cx, cy, cx + cardW, cy + cardH}, 8.0f, 8.0f};
    brush_->SetColor(Rgba(48, 50, 56));
    rt_->FillRoundedRectangle(&card, brush_);
    brush_->SetColor(Rgba(74, 78, 88));
    rt_->DrawRoundedRectangle(&card, brush_, 1.0f);

    if (auto* fTitle = GetTextFormat(L"Microsoft YaHei UI", 20.0f, true, false, 1)) {
        brush_->SetColor(Rgba(238, 242, 248));
        const D2D1_RECT_F r{cx + 20.0f, cy + 28.0f, cx + cardW - 20.0f, cy + 62.0f};
        rt_->DrawText(L"乐谱同步与导入", 7, fTitle, &r, brush_);
    }
    if (auto* fSub = GetTextFormat(L"Microsoft YaHei UI", 13.0f, false, false, 1)) {
        brush_->SetColor(pal.mutedText);
        const std::wstring s1 = L"支持 MuseScore (.mscz / .mscx) 与 MusicXML (.musicxml / .xml / .mxl)";
        const D2D1_RECT_F r1{cx + 20.0f, cy + 68.0f, cx + cardW - 20.0f, cy + 92.0f};
        rt_->DrawText(s1.c_str(), static_cast<UINT32>(s1.size()), fSub, &r1, brush_);

        const std::wstring s2 = L"点击乐谱任意小节即跳转 REAPER 光标 · 拖拽小节设循环 · 支持一键导入工程";
        const D2D1_RECT_F r2{cx + 20.0f, cy + 94.0f, cx + cardW - 20.0f, cy + 118.0f};
        rt_->DrawText(s2.c_str(), static_cast<UINT32>(s2.size()), fSub, &r2, brush_);
    }

    const float btnW = 196.0f, btnH = 38.0f;
    emptyOpenBtnRect_ = D2D1_RECT_F{cx + (cardW - btnW) * 0.5f, cy + 136.0f, cx + (cardW + btnW) * 0.5f, cy + 136.0f + btnH};
    const D2D1_ROUNDED_RECT btn{emptyOpenBtnRect_, 5.0f, 5.0f};
    brush_->SetColor(pal.accentBtnBg);
    rt_->FillRoundedRectangle(&btn, brush_);
    if (auto* fBtn = GetTextFormat(L"Microsoft YaHei UI", 13.5f, true, false, 1)) {
        brush_->SetColor(Rgba(250, 252, 255));
        const D2D1_RECT_F tr{emptyOpenBtnRect_.left, emptyOpenBtnRect_.top + 8.0f, emptyOpenBtnRect_.right, emptyOpenBtnRect_.bottom};
        rt_->DrawText(L"打开乐谱文件...", 9, fBtn, &tr, brush_);
    }

    if (auto* fHint = GetTextFormat(L"Microsoft YaHei UI", 12.0f, false, false, 1)) {
        brush_->SetColor(Rgba(136, 142, 156));
        const std::wstring hint = L"或直接将 .mscz / .musicxml / .mxl 文件拖放到此窗口";
        const D2D1_RECT_F r3{cx + 20.0f, cy + 188.0f, cx + cardW - 20.0f, cy + 214.0f};
        rt_->DrawText(hint.c_str(), static_cast<UINT32>(hint.size()), fHint, &r3, brush_);
    }
}

void ScoreRenderer::DrawBucket(const SystemBucket& b, const Palette& pal) {
    // 1. 静态预编译几何（连杠 / 弯月延音线 / 花括号 / 符尾）
    if (b.compiledInkFillGeo) {
        brush_->SetColor(pal.noteInk);
        rt_->FillGeometry(b.compiledInkFillGeo, brush_);
    }
    if (b.compiledInkStrokeGeo) {
        brush_->SetColor(pal.noteInk);
        rt_->DrawGeometry(b.compiledInkStrokeGeo, brush_, static_cast<float>(1.65 * zoom_), roundCapStroke_);
    }

    // 2. 五线谱线、小节线、符干、加线、踏板括号
    for (const auto& l : b.lines) {
        brush_->SetColor(l.color);
        rt_->DrawLine(D2D1_POINT_2F{l.x1, l.y1}, D2D1_POINT_2F{l.x2, l.y2}, brush_, l.thickness,
                      l.dashed ? dashedStroke_ : nullptr);
    }

    // 3. 矢量符头（无 SMuFL 字体或倚音回退）
    for (const auto& nh : b.noteheads) {
        const bool sounding = playheadVisible_ && nh.onTick >= 0 &&
                              currentTick_ >= nh.onTick - 16 && currentTick_ <= nh.endTick + 12;
        const D2D1_COLOR_F accent = (nh.hand == Hand::LH) ? pal.lhAccent : pal.rhAccent;
        if (sounding) {
            brush_->SetColor(WithAlpha(accent, 0.22f));
            const D2D1_ELLIPSE halo{D2D1_POINT_2F{nh.cx, nh.cy}, nh.rx + 3.4f, nh.rx + 3.4f};
            rt_->FillEllipse(&halo, brush_);
        }
        D2D1_MATRIX_3X2_F prev{};
        const bool rot = std::abs(nh.angleDeg) > 0.1f;
        if (rot) {
            rt_->GetTransform(&prev);
            rt_->SetTransform(MultiplyMatrix(MakeRotationMatrix(nh.angleDeg, nh.cx, nh.cy), prev));
        }
        const D2D1_ELLIPSE ell{D2D1_POINT_2F{nh.cx, nh.cy}, nh.rx, nh.ry};
        brush_->SetColor((sounding && !nh.hollow) ? accent : nh.fill);
        rt_->FillEllipse(&ell, brush_);
        if (nh.strokeWidth > 0.5f) {
            brush_->SetColor(sounding ? accent : nh.stroke);
            rt_->DrawEllipse(&ell, brush_, nh.strokeWidth);
        }
        if (rot) rt_->SetTransform(&prev);
    }

    // 4. SMuFL 乐谱字形（Leland / Bravura 出版级基线精确对齐）
    if (!smuflFont_.empty()) {
        for (const auto& g : b.smufls) {
            const SmuflMetrics met = GetSmuflMetrics(g.size);
            IDWriteTextFormat* fmt = GetTextFormat(smuflFont_, g.size, false, false, 0);
            if (!fmt) continue;

            float dx = g.x;
            if (g.centerHoriz) {
                if (g.glyph == L"\xE0A2") dx -= met.wholeOffX;
                else if (g.glyph == L"\xE0A3") dx -= met.halfOffX;
                else dx -= met.blackOffX;
            }
            const float dy = g.baselineY - met.baseline;

            D2D1_COLOR_F col = g.color;
            if (g.trackSounding && playheadVisible_ && g.onTick >= 0 &&
                currentTick_ >= g.onTick - 16 && currentTick_ <= g.endTick + 12) {
                const D2D1_COLOR_F accent = (g.hand == Hand::LH) ? pal.lhAccent : pal.rhAccent;
                brush_->SetColor(WithAlpha(accent, 0.22f));
                const D2D1_ELLIPSE halo{D2D1_POINT_2F{g.x, g.baselineY}, static_cast<float>(6.6 * zoom_), static_cast<float>(6.6 * zoom_)};
                rt_->FillEllipse(&halo, brush_);
                col = accent;
            }
            brush_->SetColor(col);
            const D2D1_RECT_F tr{dx, dy, dx + g.size * 3.0f, dy + g.size * 3.0f};
            rt_->DrawText(g.glyph.c_str(), static_cast<UINT32>(g.glyph.size()), fmt, &tr, brush_);
        }
    }

    // 5. 附点与反复点
    for (const auto& d : b.dots) {
        brush_->SetColor(d.color);
        const D2D1_ELLIPSE ell{D2D1_POINT_2F{d.cx, d.cy}, d.r, d.r};
        rt_->FillEllipse(&ell, brush_);
    }

    // 6. 文本（和弦 / 段落标记 / 歌词 / 力度 / 小节号）
    for (const auto& t : b.texts) {
        const std::wstring fam = t.serif ? L"Georgia" : L"Microsoft YaHei UI";
        IDWriteTextFormat* fmt = GetTextFormat(fam, t.fontSize, t.bold, t.italic, t.centerX ? 1 : 0);
        if (!fmt) continue;
        brush_->SetColor(t.color);
        const D2D1_RECT_F tr = t.centerX
                                   ? D2D1_RECT_F{t.x - 42.0f, t.y, t.x + 42.0f, t.y + t.fontSize * 1.8f}
                                   : D2D1_RECT_F{t.x, t.y, t.x + 360.0f, t.y + t.fontSize * 1.8f};
        rt_->DrawText(t.text.c_str(), static_cast<UINT32>(t.text.size()), fmt, &tr, brush_);
    }
}

void ScoreRenderer::Render() {
    if (!EnsureDeviceResources()) return;
    const Palette pal = CurrentPalette();

    rt_->BeginDraw();
    rt_->SetTransform(MakeIdentityMatrix());
    rt_->Clear(pal.deskBg);

    if (!doc_ || doc_->Empty() || buckets_.empty()) {
        DrawEmptyState(viewportW_, viewportH_, pal);
        const HRESULT hr = rt_->EndDraw();
        if (hr == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
        return;
    }

    const float desiredLeft = (std::max)(static_cast<float>(kPageOuterPadX * zoom_), (viewportW_ - pageWidth_) * 0.5f);
    liveCenterShiftX_ = (pageWidth_ > 0.0f) ? (desiredLeft - pageLeft_) : 0.0f;
    rt_->SetTransform(MakeTranslationMatrix(-scrollX_ + liveCenterShiftX_, -scrollY_));

    // 乐谱纸张 + 柔和阴影
    {
        const D2D1_ROUNDED_RECT sh1{D2D1_RECT_F{pageLeft_ - 2.0f, pageTop_ + 5.0f, pageLeft_ + pageWidth_ + 2.0f, pageTop_ + pageHeight_ + 9.0f}, 6.0f, 6.0f};
        const D2D1_ROUNDED_RECT sh2{D2D1_RECT_F{pageLeft_ + 1.0f, pageTop_ + 2.0f, pageLeft_ + pageWidth_ + 1.0f, pageTop_ + pageHeight_ + 3.0f}, 4.0f, 4.0f};
        const D2D1_ROUNDED_RECT pg{D2D1_RECT_F{pageLeft_, pageTop_, pageLeft_ + pageWidth_, pageTop_ + pageHeight_}, 3.0f, 3.0f};
        brush_->SetColor(pal.paperShadow1);
        rt_->FillRoundedRectangle(&sh1, brush_);
        brush_->SetColor(pal.paperShadow2);
        rt_->FillRoundedRectangle(&sh2, brush_);
        brush_->SetColor(pal.paperBg);
        rt_->FillRoundedRectangle(&pg, brush_);
        brush_->SetColor(pal.paperBorder);
        rt_->DrawRoundedRectangle(&pg, brush_, 1.0f);
    }

    // 曲目标题 / 副标题 / 词曲署名
    if (scrollY_ < 180.0f && !titleW_.empty()) {
        if (auto* fT = GetTextFormat(L"Microsoft YaHei UI", titleFontSize_, true, false, 1)) {
            brush_->SetColor(pal.noteInk);
            const D2D1_RECT_F r{pageLeft_, pageTop_ + static_cast<float>(10.0 * zoom_),
                                pageLeft_ + pageWidth_, pageTop_ + static_cast<float>(46.0 * zoom_)};
            rt_->DrawText(titleW_.c_str(), static_cast<UINT32>(titleW_.size()), fT, &r, brush_);
        }
        if (!subtitleW_.empty()) {
            if (auto* fS = GetTextFormat(L"Microsoft YaHei UI", static_cast<float>(11.0 * zoom_), false, false, 1)) {
                brush_->SetColor(pal.measureNum);
                const D2D1_RECT_F r{pageLeft_, pageTop_ + static_cast<float>(43.0 * zoom_),
                                    pageLeft_ + pageWidth_, pageTop_ + static_cast<float>(63.0 * zoom_)};
                rt_->DrawText(subtitleW_.c_str(), static_cast<UINT32>(subtitleW_.size()), fS, &r, brush_);
            }
        }
        if (!creditsW_.empty()) {
            if (auto* fC = GetTextFormat(L"Microsoft YaHei UI", static_cast<float>(10.2 * zoom_), false, false, 2)) {
                brush_->SetColor(pal.noteInk);
                const D2D1_RECT_F r{pageLeft_ + static_cast<float>(24.0 * zoom_), pageTop_ + static_cast<float>(63.0 * zoom_),
                                    pageLeft_ + pageWidth_ - static_cast<float>((kPagePadRight + 16.0) * zoom_),
                                    pageTop_ + static_cast<float>(83.0 * zoom_)};
                rt_->DrawText(creditsW_.c_str(), static_cast<UINT32>(creditsW_.size()), fC, &r, brush_);
            }
        }
    }

    // 循环选区高亮（后台绘制，不遮挡符头）
    auto drawMeasureRangeOverlay = [&](int sM, int eM) {
        if (sM < 0 || eM < sM) return;
        for (int m = sM; m <= eM; ++m) {
            auto it = measureRects_.find(m);
            if (it == measureRects_.end()) continue;
            const auto& mr = it->second;
            const D2D1_ROUNDED_RECT rr{
                D2D1_RECT_F{mr.x, mr.topY - static_cast<float>(14.0 * zoom_),
                            mr.x + mr.width * static_cast<float>(zoom_), mr.bottomY + static_cast<float>(14.0 * zoom_)},
                4.0f, 4.0f,
            };
            brush_->SetColor(pal.loopFill);
            rt_->FillRoundedRectangle(&rr, brush_);
            brush_->SetColor(pal.loopStroke);
            rt_->DrawRoundedRectangle(&rr, brush_, 1.25f, dashedStroke_);
        }
    };
    if (loopStartMeasure_ >= 0 && loopEndMeasure_ >= loopStartMeasure_) {
        drawMeasureRangeOverlay(loopStartMeasure_, loopEndMeasure_);
    }

    // 播放光带柔光底衬
    if (playheadVisible_) {
        const float r = playheadWidth_ * 0.5f;
        const D2D1_ROUNDED_RECT wash{
            D2D1_RECT_F{playheadX_ - 4.0f, playheadTopY_, playheadX_ + playheadWidth_ + 4.0f, playheadTopY_ + playheadHeight_},
            r + 2.0f, r + 2.0f,
        };
        brush_->SetColor(pal.playheadWash);
        rt_->FillRoundedRectangle(&wash, brush_);
    }

    // 视口垂直裁切：仅绘制屏幕可见行
    const float visTop = scrollY_ - 72.0f;
    const float visBot = scrollY_ + viewportH_ + 72.0f;
    for (const auto& b : buckets_) {
        if (b.maxY < visTop || b.minY > visBot) continue;
        DrawBucket(b, pal);
    }

    // 播放光带主光束
    if (playheadVisible_) {
        const float r = playheadWidth_ * 0.5f;
        const D2D1_ROUNDED_RECT beam{
            D2D1_RECT_F{playheadX_, playheadTopY_, playheadX_ + playheadWidth_, playheadTopY_ + playheadHeight_},
            r, r,
        };
        brush_->SetColor(pal.playheadBeam);
        rt_->FillRoundedRectangle(&beam, brush_);
    }

    // 拖拽框选循环区间反馈
    if (dragActive_) {
        drawMeasureRangeOverlay(dragSelStartM_, dragSelEndM_);
        const float bx = (std::min)(dragStartX_, dragCurX_);
        const float by = (std::min)(dragStartY_, dragCurY_);
        const float bw = (std::max)(2.0f, std::abs(dragCurX_ - dragStartX_));
        const float bh = (std::max)(2.0f, std::abs(dragCurY_ - dragStartY_));
        const D2D1_ROUNDED_RECT mrq{D2D1_RECT_F{bx, by, bx + bw, by + bh}, 3.0f, 3.0f};
        brush_->SetColor(Rgba(0, 120, 212, 28));
        rt_->FillRoundedRectangle(&mrq, brush_);
        brush_->SetColor(Rgba(0, 120, 212, 220));
        rt_->DrawRoundedRectangle(&mrq, brush_, 1.4f, dashedStroke_);

        if (dragSelStartM_ >= 0 && dragSelEndM_ >= dragSelStartM_) {
            wchar_t badge[96] = {};
            const int cnt = dragSelEndM_ - dragSelStartM_ + 1;
            if (cnt == 1) {
                std::swprintf(badge, 96, L"设循环选区：第 %d 小节", dragSelStartM_ + 1);
            } else {
                std::swprintf(badge, 96, L"设循环选区：第 %d–%d 小节（%d 小节）", dragSelStartM_ + 1, dragSelEndM_ + 1, cnt);
            }
            const float pillW = 210.0f, pillH = 24.0f;
            const float py = (std::max)(6.0f, by - pillH - 6.0f);
            const D2D1_ROUNDED_RECT pill{D2D1_RECT_F{bx, py, bx + pillW, py + pillH}, 6.0f, 6.0f};
            brush_->SetColor(Rgba(0, 108, 198, 240));
            rt_->FillRoundedRectangle(&pill, brush_);
            if (auto* fB = GetTextFormat(L"Microsoft YaHei UI", 11.5f, true, false, 1)) {
                brush_->SetColor(Rgba(255, 255, 255));
                const D2D1_RECT_F tr{bx, py + 3.0f, bx + pillW, py + pillH};
                rt_->DrawText(badge, static_cast<UINT32>(wcslen(badge)), fB, &tr, brush_);
            }
        }
    }

    const HRESULT hr = rt_->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
}

// ============================================================================
// 命中测试（点击音符/小节精准跳转 REAPER 光标）
// ============================================================================
int ScoreRenderer::FindMeasureAtClientPoint(float clientX, float clientY, bool allowVerticalSlop) const {
    const float docX = clientX + scrollX_ - liveCenterShiftX_;
    const float docY = clientY + scrollY_;
    const float padY = static_cast<float>((allowVerticalSlop ? 28.0 : 8.0) * zoom_);

    int bestM = -1;
    float bestDist = 1e9f;
    for (const auto& [m, r] : measureRects_) {
        const float x1 = r.x;
        const float x2 = r.x + r.width * static_cast<float>(zoom_);
        const float y1 = r.topY - padY;
        const float y2 = r.bottomY + padY;
        if (docX >= x1 && docX <= x2 && docY >= y1 && docY <= y2) return m;
        if (allowVerticalSlop && docY >= y1 && docY <= y2) {
            const float dx = (docX < x1) ? (x1 - docX) : (docX - x2);
            if (dx < bestDist && dx < static_cast<float>(60.0 * zoom_)) {
                bestDist = dx;
                bestM = m;
            }
        }
    }
    return bestM;
}

ScoreHitResult ScoreRenderer::HitTest(float clientX, float clientY) const {
    ScoreHitResult res;
    if (!doc_ || doc_->Empty()) {
        if (clientX >= emptyOpenBtnRect_.left && clientX <= emptyOpenBtnRect_.right &&
            clientY >= emptyOpenBtnRect_.top && clientY <= emptyOpenBtnRect_.bottom) {
            res.hitEmptyOpenBtn = true;
        }
        return res;
    }

    const float docX = clientX + scrollX_ - liveCenterShiftX_;
    const float docY = clientY + scrollY_;

    // 优先命中具体音符（精准到音符发声拍）
    for (const auto& b : buckets_) {
        if (docY < b.minY - 30.0f || docY > b.maxY + 30.0f) continue;
        for (const auto& nh : b.noteHits) {
            if (docX >= nh.left && docX <= nh.right && docY >= nh.top && docY <= nh.bottom) {
                res.hitMeasure = true;
                res.measureIndex = nh.measureIndex;
                res.tick = nh.tick;
                res.sec = nh.sec;
                return res;
            }
        }
    }

    // 回落到小节内按锚点反推精确 tick
    const int m = FindMeasureAtClientPoint(clientX, clientY, true);
    if (m >= 0 && m < doc_->MeasureCount()) {
        res.hitMeasure = true;
        res.measureIndex = m;
        const auto& tl = doc_->measureTimelines[static_cast<size_t>(m)];
        const double logicalX = static_cast<double>(docX) / zoom_;
        auto ait = playheadAnchors_.find(m);
        if (ait != playheadAnchors_.end() && ait->second.size() >= 2) {
            const auto& anchors = ait->second;
            int tk = anchors.front().tick;
            if (logicalX <= anchors.front().logicalX) {
                tk = anchors.front().tick;
            } else if (logicalX >= anchors.back().logicalX) {
                tk = anchors.back().tick;
            } else {
                for (size_t i = 0; i + 1 < anchors.size(); ++i) {
                    const auto& a = anchors[i];
                    const auto& b = anchors[i + 1];
                    if (logicalX >= a.logicalX && logicalX <= b.logicalX) {
                        const double span = (std::max)(1e-4, b.logicalX - a.logicalX);
                        const double t = std::clamp((logicalX - a.logicalX) / span, 0.0, 1.0);
                        tk = a.tick + static_cast<int>(std::llround(t * static_cast<double>(b.tick - a.tick)));
                        break;
                    }
                }
            }
            res.tick = tk;
        } else {
            res.tick = tl.startTick;
        }
        res.sec = doc_->TickToSec(res.tick);
    }
    return res;
}

} // namespace rmf::score
