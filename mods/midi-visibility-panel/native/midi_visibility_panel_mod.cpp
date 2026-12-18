#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <string>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdToggleTrackList = 40818;
constexpr int kMidiCmdToggleItemLane = 40819;
constexpr UINT_PTR kEditorSubclassId = 0x524D5650u;
constexpr wchar_t kPanelClassName[] = L"RMF_MidiVisibilityPanel";

constexpr int kDefaultLogicalW = 192;
constexpr int kMinLogicalW = 128;
constexpr int kMaxLogicalW = 340;
constexpr int kSplitterHitPx = 5;
constexpr int kHeaderLogicalH = 28;
constexpr int kRowLogicalH = 26;

constexpr COLORREF kColBg = RGB(35, 38, 43);
constexpr COLORREF kColHeaderBg = RGB(43, 47, 54);
constexpr COLORREF kColBorder = RGB(24, 26, 30);
constexpr COLORREF kColRowHover = RGB(48, 53, 62);
constexpr COLORREF kColRowActive = RGB(50, 62, 78);
constexpr COLORREF kColAccent = RGB(66, 168, 255);
constexpr COLORREF kColText = RGB(180, 188, 200);
constexpr COLORREF kColTextActive = RGB(240, 244, 250);
constexpr COLORREF kColTextDim = RGB(118, 126, 138);
constexpr COLORREF kColMute = RGB(214, 72, 84);
constexpr COLORREF kColSolo = RGB(232, 174, 54);
constexpr COLORREF kColEditUnlocked = RGB(86, 198, 134);
constexpr COLORREF kColCheckBox = RGB(96, 104, 118);

struct TrackRow {
    MediaTrack* track = nullptr;
    std::wstring name;
    COLORREF color = RGB(104, 132, 168);
    bool visible = false;
    bool editable = false;
    bool active = false;
    bool muted = false;
    bool soloed = false;
};

enum class HitPart : uint8_t {
    None = 0,
    HdrFocus,
    HdrShowAll,
    HdrOnlyActive,
    RowCheck,
    RowBody,
    RowLock,
    RowMute,
    RowSolo,
    Splitter,
};

struct HitResult {
    HitPart part = HitPart::None;
    int rowIndex = -1;
};

struct PanelState {
    HINSTANCE hInst = nullptr;
    bool classRegistered = false;
    std::atomic<bool> enabled{true};
    bool visible = true;
    int logicalWidth = kDefaultLogicalW;

    HWND editorHwnd = nullptr;
    HWND panelHwnd = nullptr;
    bool inRelayout = false;
    bool draggingSplitter = false;
    int dragStartScreenX = 0;
    int dragStartLogicalW = kDefaultLogicalW;
    int scrollY = 0;
    HitResult hover{};
    bool trackingMouse = false;

    HFONT fontNormal = nullptr;
    HFONT fontBold = nullptr;
    HFONT fontSmall = nullptr;
    int cachedFontDpi = 0;

    std::vector<TrackRow> rows;
    uint64_t lastMidiVer = 0;
    uint64_t lastProjVer = 0;
    int lastScc = -1;
    uint64_t timerToken = 0;
    bool autoHidNativeTrackList = false;
    bool itemLaneBootChecked = false;
};

PanelState g_st;

int Sx(int logical, HWND hwnd) noexcept {
    const double s = NativeUi::GetDpiScale(hwnd);
    return (std::max)(1, static_cast<int>(std::lround(logical * s)));
}

void EnsureFonts(HWND hwnd) {
    const double s = NativeUi::GetDpiScale(hwnd);
    const int dpi = static_cast<int>(std::lround(s * 96.0));
    if (g_st.cachedFontDpi == dpi && g_st.fontNormal && g_st.fontBold && g_st.fontSmall) return;

    if (g_st.fontNormal) DeleteObject(g_st.fontNormal);
    if (g_st.fontBold) DeleteObject(g_st.fontBold);
    if (g_st.fontSmall) DeleteObject(g_st.fontSmall);

    auto makeFont = [&](int pt, int weight) -> HFONT {
        LOGFONTW lf{};
        lf.lfHeight = -MulDiv(pt, dpi, 72);
        lf.lfWeight = weight;
        lf.lfQuality = CLEARTYPE_QUALITY;
        wcscpy_s(lf.lfFaceName, L"Segoe UI");
        return CreateFontIndirectW(&lf);
    };
    g_st.fontNormal = makeFont(9, FW_NORMAL);
    g_st.fontBold = makeFont(9, FW_SEMIBOLD);
    g_st.fontSmall = makeFont(8, FW_BOLD);
    g_st.cachedFontDpi = dpi;
}

void DestroyFonts() {
    if (g_st.fontNormal) { DeleteObject(g_st.fontNormal); g_st.fontNormal = nullptr; }
    if (g_st.fontBold) { DeleteObject(g_st.fontBold); g_st.fontBold = nullptr; }
    if (g_st.fontSmall) { DeleteObject(g_st.fontSmall); g_st.fontSmall = nullptr; }
    g_st.cachedFontDpi = 0;
}

bool ShouldPanelBeShown() noexcept {
    if (!g_st.enabled.load(std::memory_order_acquire) || !g_st.visible) return false;
    if (!g_st.editorHwnd || !IsWindow(g_st.editorHwnd)) return false;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    return ms.mode == MidiViewMode::PianoRoll || ms.mode == MidiViewMode::NamedNotes;
}

bool TrackHasMidiItem(MediaTrack* track) noexcept {
    if (!track || !CountTrackMediaItems || !GetTrackMediaItem || !GetActiveTake || !TakeIsMIDI) return false;
    const int n = CountTrackMediaItems(track);
    for (int i = 0; i < n; ++i) {
        MediaItem* it = GetTrackMediaItem(track, i);
        if (!it) continue;
        MediaItem_Take* tk = GetActiveTake(it);
        if (tk && TakeIsMIDI(tk)) return true;
    }
    return false;
}

std::vector<MediaItem*> CollectTrackMidiItems(MediaTrack* track) {
    std::vector<MediaItem*> out;
    if (!track || !CountTrackMediaItems || !GetTrackMediaItem || !GetActiveTake || !TakeIsMIDI) return out;
    const int n = CountTrackMediaItems(track);
    for (int i = 0; i < n; ++i) {
        MediaItem* it = GetTrackMediaItem(track, i);
        if (!it) continue;
        MediaItem_Take* tk = GetActiveTake(it);
        if (tk && TakeIsMIDI(tk)) out.push_back(it);
    }
    return out;
}

void AppendUnique(std::vector<MediaItem*>& dst, const std::vector<MediaItem*>& src) {
    for (MediaItem* it : src) {
        if (it && std::find(dst.begin(), dst.end(), it) == dst.end()) {
            dst.push_back(it);
        }
    }
}

void RefreshTrackRows() {
    g_st.rows.clear();
    if (!CountTracks || !GetTrack) return;

    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    const auto visTakes = MidiEditorContext::VisibleTakes();
    const auto editTakes = MidiEditorContext::EditableTakes();

    auto containsTrack = [&](const std::vector<MediaItem_Take*>& takes, MediaTrack* tr) -> bool {
        if (!GetMediaItemTake_Track) return false;
        for (MediaItem_Take* tk : takes) {
            if (tk && GetMediaItemTake_Track(tk) == tr) return true;
        }
        return false;
    };

    const int n = CountTracks(proj);
    for (int i = 0; i < n; ++i) {
        MediaTrack* tr = GetTrack(proj, i);
        if (!tr) continue;
        const bool isActive = (tr == ms.activeTrack);
        const bool isVis = isActive || containsTrack(visTakes, tr);
        if (!isActive && !isVis && !TrackHasMidiItem(tr)) continue;

        TrackRow row;
        row.track = tr;
        row.active = isActive;
        row.visible = isVis;
        row.editable = isActive || containsTrack(editTakes, tr);

        char nameBuf[256] = {};
        if (GetSetMediaTrackInfo_String) {
            GetSetMediaTrackInfo_String(tr, "P_NAME", nameBuf, false);
        }
        if (nameBuf[0] != '\0') {
            row.name = ReaperBridge::Utf8ToWide(nameBuf);
        } else {
            row.name = L"Track " + std::to_wstring(i + 1);
        }

        if (GetTrackColor && ColorFromNative) {
            const int nativeCol = GetTrackColor(tr);
            if (nativeCol != 0) {
                int r = 104, g = 132, b = 168;
                ColorFromNative(nativeCol, &r, &g, &b);
                row.color = RGB(r, g, b);
            }
        }
        if (GetMediaTrackInfo_Value) {
            row.muted = (GetMediaTrackInfo_Value(tr, "B_MUTE") >= 0.5);
            row.soloed = (GetMediaTrackInfo_Value(tr, "I_SOLO") > 0.0);
        }
        g_st.rows.push_back(std::move(row));
    }

    if (g_st.panelHwnd && IsWindow(g_st.panelHwnd)) {
        RECT rc{};
        GetClientRect(g_st.panelHwnd, &rc);
        const int hdrH = Sx(kHeaderLogicalH, g_st.panelHwnd);
        const int rowH = Sx(kRowLogicalH, g_st.panelHwnd);
        const int contentH = static_cast<int>(g_st.rows.size()) * rowH;
        const int viewH = (std::max)(0, static_cast<int>(rc.bottom - hdrH));
        const int maxScroll = (std::max)(0, contentH - viewH);
        g_st.scrollY = std::clamp(g_st.scrollY, 0, maxScroll);
        InvalidateRect(g_st.panelHwnd, nullptr, FALSE);
    }
}

void ApplyEditorLayout(HWND ed) {
    if (!ed || !IsWindow(ed) || g_st.inRelayout) return;
    g_st.inRelayout = true;

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    const int edH = edRc.bottom - edRc.top;

    if (!ShouldPanelBeShown() || edW < 360 || edH < 180) {
        if (g_st.panelHwnd && IsWindow(g_st.panelHwnd)) {
            ShowWindow(g_st.panelHwnd, SW_HIDE);
        }
        g_st.inRelayout = false;
        return;
    }

    // 探测顶部停靠工具栏高度（与 piano-roll-envelope 居中顶栏保持完全兼容）
    struct ChildInfo {
        HWND hwnd = nullptr;
        RECT rc{};
        bool isScrollBar = false;
    };
    struct ScanCtx {
        HWND parent = nullptr;
        HWND panel = nullptr;
        int topY = 0;
        std::vector<ChildInfo> children;
    } ctx{ed, g_st.panelHwnd, 0, {}};

    EnumChildWindows(
        ed,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<ScanCtx*>(lp);
            if (!child || child == c->panel || GetParent(child) != c->parent) return TRUE;
            if (!IsWindowVisible(child)) return TRUE;
            RECT r{};
            GetWindowRect(child, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(c->parent, &tl);
            ScreenToClient(c->parent, &br);
            const int h = br.y - tl.y;
            const int w = br.x - tl.x;
            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 64);
            const bool isSb = (_wcsicmp(cls, L"ScrollBar") == 0);
            if (!isSb && tl.y >= -2 && tl.y <= 6 && h >= 22 && h <= 76 && w >= 120) {
                if (br.y > c->topY) c->topY = br.y;
                return TRUE;
            }
            c->children.push_back({child, {tl.x, tl.y, br.x, br.y}, isSb});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    const int panelW = std::clamp(Sx(g_st.logicalWidth, ed), Sx(kMinLogicalW, ed), (std::min)(Sx(kMaxLogicalW, ed), edW / 3));
    const int bottomBandY = edH - Sx(38, ed);

    if (g_st.panelHwnd && IsWindow(g_st.panelHwnd)) {
        SetWindowPos(g_st.panelHwnd, HWND_TOP, 0, ctx.topY, panelW, edH - ctx.topY,
                     SWP_SHOWWINDOW | SWP_NOACTIVATE);
    }

    for (const auto& ch : ctx.children) {
        const int x = ch.rc.left;
        const int y = ch.rc.top;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;
        if (w <= 0 || h <= 0) continue;

        // 贴右垂直滚动条与右下角控件保持原位
        if (ch.isScrollBar && h > w && ch.rc.right >= edW - 6) continue;
        if (y >= bottomBandY && x >= edW / 2) continue;

        int nx = x;
        int nw = w;
        if (x <= 10 && ch.rc.right >= edW - 10) {
            // 横跨整行控件（如 midiscoreview）
            nx = panelW;
            nw = (std::max)(80, edW - panelW);
        } else if (x <= 10 && y < bottomBandY) {
            // 左侧固定列（midipianoview / CC 标签列）
            nx = panelW;
        } else if (y < bottomBandY && ch.rc.right >= edW / 2 && w >= edW / 4) {
            // 主画布区（midiview / 水平滚动条）
            nx = x + panelW;
            nw = (std::max)(80, w - panelW);
        } else if (y >= bottomBandY && x < edW / 2) {
            // 底部左侧状态栏控件平移
            nx = x + panelW;
        } else if (x > 10 && x < panelW && y < bottomBandY) {
            nx = x + panelW;
        }

        if (nx != x || nw != w) {
            SetWindowPos(ch.hwnd, nullptr, nx, y, nw, h, SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    g_st.inRelayout = false;
}

void TriggerEditorRelayout(HWND ed) {
    if (!ed || !IsWindow(ed)) return;
    RECT rc{};
    GetClientRect(ed, &rc);
    const WPARAM wp = IsZoomed(ed) ? SIZE_MAXIMIZED : SIZE_RESTORED;
    SendMessageW(ed, WM_SIZE, wp, MAKELPARAM(rc.right - rc.left, rc.bottom - rc.top));
}

void ComputeRowRects(HWND hwnd, int width, int yTop,
                     RECT& rcCheck, RECT& rcColor, RECT& rcName,
                     RECT& rcLock, RECT& rcMute, RECT& rcSolo) {
    const int rowH = Sx(kRowLogicalH, hwnd);
    const int pad = Sx(8, hwnd);
    const int chk = Sx(13, hwnd);
    const int btn = Sx(16, hwnd);
    const int gap = Sx(3, hwnd);
    const int midY = yTop + rowH / 2;

    rcCheck = {pad, midY - chk / 2, pad + chk, midY + chk / 2};
    rcColor = {rcCheck.right + Sx(6, hwnd), yTop + Sx(4, hwnd), rcCheck.right + Sx(9, hwnd), yTop + rowH - Sx(4, hwnd)};

    int rx = width - Sx(7, hwnd);
    rcSolo = {rx - btn, midY - btn / 2, rx, midY + btn / 2};
    rx = rcSolo.left - gap;
    rcMute = {rx - btn, midY - btn / 2, rx, midY + btn / 2};
    rx = rcMute.left - gap;
    rcLock = {rx - btn, midY - btn / 2, rx, midY + btn / 2};

    rcName = {rcColor.right + Sx(6, hwnd), yTop, rcLock.left - Sx(4, hwnd), yTop + rowH};
}

void ComputeHeaderRects(HWND hwnd, int width, RECT& rcFocus, RECT& rcAll, RECT& rcOnly) {
    const int hdrH = Sx(kHeaderLogicalH, hwnd);
    const int btn = Sx(19, hwnd);
    const int gap = Sx(3, hwnd);
    const int midY = hdrH / 2;
    int rx = width - Sx(6, hwnd);
    rcOnly = {rx - btn, midY - btn / 2, rx, midY + btn / 2};
    rx = rcOnly.left - gap;
    rcAll = {rx - btn, midY - btn / 2, rx, midY + btn / 2};
    rx = rcAll.left - gap;
    rcFocus = {rx - btn, midY - btn / 2, rx, midY + btn / 2};
}

HitResult HitTestPanel(HWND hwnd, int x, int y) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int hdrH = Sx(kHeaderLogicalH, hwnd);
    if (x >= w - kSplitterHitPx) return {HitPart::Splitter, -1};

    POINT pt{x, y};
    if (y < hdrH) {
        RECT rF, rA, rO;
        ComputeHeaderRects(hwnd, w, rF, rA, rO);
        if (PtInRect(&rF, pt)) return {HitPart::HdrFocus, -1};
        if (PtInRect(&rA, pt)) return {HitPart::HdrShowAll, -1};
        if (PtInRect(&rO, pt)) return {HitPart::HdrOnlyActive, -1};
        return {};
    }

    const int rowH = Sx(kRowLogicalH, hwnd);
    const int idx = (y - hdrH + g_st.scrollY) / rowH;
    if (idx < 0 || idx >= static_cast<int>(g_st.rows.size())) return {};

    const int yTop = hdrH + idx * rowH - g_st.scrollY;
    RECT rChk, rCol, rName, rLock, rMute, rSolo;
    ComputeRowRects(hwnd, w, yTop, rChk, rCol, rName, rLock, rMute, rSolo);
    if (PtInRect(&rChk, pt)) return {HitPart::RowCheck, idx};
    if (PtInRect(&rSolo, pt)) return {HitPart::RowSolo, idx};
    if (PtInRect(&rMute, pt)) return {HitPart::RowMute, idx};
    if (PtInRect(&rLock, pt)) return {HitPart::RowLock, idx};
    return {HitPart::RowBody, idx};
}

void DrawLockGlyph(HDC dc, const RECT& r, COLORREF col, bool locked) {
    const int cx = (r.left + r.right) / 2;
    const int cy = (r.top + r.bottom) / 2;
    const int bw = (std::max)(6, static_cast<int>((r.right - r.left) * 0.56));
    const int bh = (std::max)(5, static_cast<int>((r.bottom - r.top) * 0.42));
    RECT body{cx - bw / 2, cy - 1, cx + bw / 2, cy - 1 + bh};
    HBRUSH br = CreateSolidBrush(col);
    FillRect(dc, &body, br);
    DeleteObject(br);

    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
    const int sw = (std::max)(4, bw - 3);
    const int sh = (std::max)(4, bh);
    if (locked) {
        Arc(dc, cx - sw / 2, body.top - sh + 1, cx + sw / 2, body.top + 3,
            cx + sw / 2, body.top, cx - sw / 2, body.top);
    } else {
        Arc(dc, cx - sw / 2 - 2, body.top - sh, cx + sw / 2 - 2, body.top + 2,
            cx + sw / 2 - 2, body.top - 1, cx - sw / 2 - 2, body.top);
    }
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

void DrawEyeGlyph(HDC dc, const RECT& r, COLORREF col) {
    const int cx = (r.left + r.right) / 2;
    const int cy = (r.top + r.bottom) / 2;
    const int rx = (std::max)(5, static_cast<int>((r.right - r.left) * 0.36));
    const int ry = (std::max)(3, static_cast<int>((r.bottom - r.top) * 0.22));
    HPEN pen = CreatePen(PS_SOLID, 1, col);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Ellipse(dc, cx - rx, cy - ry, cx + rx, cy + ry);
    HBRUSH br = CreateSolidBrush(col);
    SelectObject(dc, br);
    Ellipse(dc, cx - 2, cy - 2, cx + 2, cy + 2);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(br);
    DeleteObject(pen);
}

void PaintPanel(HWND hwnd, HDC outDc) {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0) return;

    EnsureFonts(hwnd);
    HDC dc = CreateCompatibleDC(outDc);
    HBITMAP bmp = CreateCompatibleBitmap(outDc, w, h);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);
    SetBkMode(dc, TRANSPARENT);

    HBRUSH bgBr = CreateSolidBrush(kColBg);
    FillRect(dc, &rc, bgBr);
    DeleteObject(bgBr);

    const int hdrH = Sx(kHeaderLogicalH, hwnd);
    RECT hdrRc{0, 0, w, hdrH};
    HBRUSH hdrBr = CreateSolidBrush(kColHeaderBg);
    FillRect(dc, &hdrRc, hdrBr);
    DeleteObject(hdrBr);

    // 标题
    SelectObject(dc, g_st.fontBold);
    SetTextColor(dc, kColText);
    RECT titleRc{Sx(9, hwnd), 0, w - Sx(72, hwnd), hdrH};
    DrawTextW(dc, L"可见通道", -1, &titleRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    // 顶栏 3 个操作图标（专注锁 / 全部可见 / 仅留活动）
    RECT rF, rA, rO;
    ComputeHeaderRects(hwnd, w, rF, rA, rO);
    const bool focusOn = MidiEditorContext::IsActiveItemOnlyFocus();
    auto drawHdrBtnBg = [&](const RECT& brRc, bool active, bool hovered) {
        if (!active && !hovered) return;
        HBRUSH b = CreateSolidBrush(active ? RGB(42, 62, 86) : RGB(60, 66, 76));
        FillRect(dc, &brRc, b);
        DeleteObject(b);
    };
    drawHdrBtnBg(rF, focusOn, g_st.hover.part == HitPart::HdrFocus);
    DrawLockGlyph(dc, rF, focusOn ? kColAccent : kColText, focusOn);

    drawHdrBtnBg(rA, false, g_st.hover.part == HitPart::HdrShowAll);
    DrawEyeGlyph(dc, rA, g_st.hover.part == HitPart::HdrShowAll ? kColTextActive : kColText);

    drawHdrBtnBg(rO, false, g_st.hover.part == HitPart::HdrOnlyActive);
    {
        // 单点目标圆（仅保留活动轨）
        const int cx = (rO.left + rO.right) / 2;
        const int cy = (rO.top + rO.bottom) / 2;
        const COLORREF c = g_st.hover.part == HitPart::HdrOnlyActive ? kColTextActive : kColText;
        HPEN p = CreatePen(PS_SOLID, 1, c);
        HGDIOBJ op = SelectObject(dc, p);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Ellipse(dc, cx - 5, cy - 5, cx + 5, cy + 5);
        HBRUSH fb = CreateSolidBrush(c);
        SelectObject(dc, fb);
        Ellipse(dc, cx - 2, cy - 2, cx + 2, cy + 2);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(fb);
        DeleteObject(p);
    }

    // 顶栏底边分隔线
    HPEN sepPen = CreatePen(PS_SOLID, 1, kColBorder);
    HGDIOBJ oldPen = SelectObject(dc, sepPen);
    MoveToEx(dc, 0, hdrH - 1, nullptr);
    LineTo(dc, w, hdrH - 1);

    // 轨道列表裁剪区
    HRGN clip = CreateRectRgn(0, hdrH, w - 1, h);
    SelectClipRgn(dc, clip);

    const int rowH = Sx(kRowLogicalH, hwnd);
    for (int i = 0; i < static_cast<int>(g_st.rows.size()); ++i) {
        const int yTop = hdrH + i * rowH - g_st.scrollY;
        if (yTop + rowH < hdrH || yTop > h) continue;
        const TrackRow& row = g_st.rows[static_cast<size_t>(i)];

        const bool isRowHover = (g_st.hover.rowIndex == i);
        if (row.active || isRowHover) {
            RECT rBg{0, yTop, w - 1, yTop + rowH};
            HBRUSH rb = CreateSolidBrush(row.active ? kColRowActive : kColRowHover);
            FillRect(dc, &rBg, rb);
            DeleteObject(rb);
        }
        if (row.active) {
            RECT bar{0, yTop, Sx(2, hwnd), yTop + rowH};
            HBRUSH ab = CreateSolidBrush(kColAccent);
            FillRect(dc, &bar, ab);
            DeleteObject(ab);
        }

        RECT rChk, rCol, rName, rLock, rMute, rSolo;
        ComputeRowRects(hwnd, w, yTop, rChk, rCol, rName, rLock, rMute, rSolo);

        // 复选框
        {
            HPEN cp = CreatePen(PS_SOLID, 1, row.visible ? kColAccent : kColCheckBox);
            HGDIOBJ op = SelectObject(dc, cp);
            HBRUSH cb = CreateSolidBrush(row.visible ? RGB(42, 74, 110) : RGB(28, 30, 34));
            HGDIOBJ ob = SelectObject(dc, cb);
            Rectangle(dc, rChk.left, rChk.top, rChk.right, rChk.bottom);
            SelectObject(dc, ob);
            SelectObject(dc, op);
            DeleteObject(cb);
            DeleteObject(cp);

            if (row.visible) {
                HPEN tk = CreatePen(PS_SOLID, 2, row.active ? kColTextActive : kColAccent);
                HGDIOBJ otp = SelectObject(dc, tk);
                MoveToEx(dc, rChk.left + 3, (rChk.top + rChk.bottom) / 2, nullptr);
                LineTo(dc, (rChk.left + rChk.right) / 2, rChk.bottom - 3);
                LineTo(dc, rChk.right - 2, rChk.top + 3);
                SelectObject(dc, otp);
                DeleteObject(tk);
            }
        }

        // 轨道色条
        {
            HBRUSH tb = CreateSolidBrush(row.color);
            FillRect(dc, &rCol, tb);
            DeleteObject(tb);
        }

        // 轨道名
        SelectObject(dc, row.active ? g_st.fontBold : g_st.fontNormal);
        SetTextColor(dc, row.active ? kColTextActive : (row.visible ? kColText : kColTextDim));
        DrawTextW(dc, row.name.c_str(), -1, &rName, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);

        // 非活动且可见轨的只读锁/可编辑图标
        if (row.visible && !row.active) {
            const bool lockHover = isRowHover && g_st.hover.part == HitPart::RowLock;
            const COLORREF lc = row.editable ? kColEditUnlocked : (lockHover ? kColTextActive : kColTextDim);
            DrawLockGlyph(dc, rLock, lc, !row.editable);
        }

        // M / S
        auto drawMs = [&](const RECT& mr, const wchar_t* ch, bool on, COLORREF onCol, bool hov) {
            if (on || hov) {
                HBRUSH mb = CreateSolidBrush(on ? onCol : RGB(62, 68, 78));
                FillRect(dc, &mr, mb);
                DeleteObject(mb);
            }
            SelectObject(dc, g_st.fontSmall);
            SetTextColor(dc, on ? RGB(18, 20, 24) : (hov ? kColTextActive : kColTextDim));
            DrawTextW(dc, ch, 1, const_cast<RECT*>(&mr), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        };
        drawMs(rMute, L"M", row.muted, kColMute, isRowHover && g_st.hover.part == HitPart::RowMute);
        drawMs(rSolo, L"S", row.soloed, kColSolo, isRowHover && g_st.hover.part == HitPart::RowSolo);
    }

    SelectClipRgn(dc, nullptr);
    DeleteObject(clip);

    // 右侧 1px 分隔线
    MoveToEx(dc, w - 1, 0, nullptr);
    LineTo(dc, w - 1, h);
    SelectObject(dc, oldPen);
    DeleteObject(sepPen);

    BitBlt(outDc, 0, 0, w, h, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
}

void HandleRowVisibilityToggle(const TrackRow& row) {
    if (!g_st.editorHwnd || !row.track) return;
    if (row.active) return; // 活动轨保持可见

    std::vector<MediaItem*> desired;
    if (GetMediaItemTake_Item && GetMediaItemTake_Track) {
        for (MediaItem_Take* tk : MidiEditorContext::VisibleTakes()) {
            if (!tk) continue;
            MediaTrack* tr = GetMediaItemTake_Track(tk);
            MediaItem* it = GetMediaItemTake_Item(tk);
            if (!tr || !it) continue;
            if (row.visible && tr == row.track) continue;
            if (std::find(desired.begin(), desired.end(), it) == desired.end()) {
                desired.push_back(it);
            }
        }
    }
    if (!row.visible) {
        AppendUnique(desired, CollectTrackMidiItems(row.track));
    }
    if (!desired.empty()) {
        MidiEditorContext::SyncVisibleItems(g_st.editorHwnd, desired);
        if (MidiEditorContext::IsActiveItemOnlyFocus()) {
            MidiEditorContext::LockOtherTracksReadOnly(g_st.editorHwnd, true);
        }
    }
    RefreshTrackRows();
}

void HandleRowLockToggle(const TrackRow& row) {
    if (!g_st.editorHwnd || !row.track || !row.visible || row.active) return;

    std::vector<MediaItem*> desired;
    if (GetMediaItemTake_Item && GetMediaItemTake_Track) {
        for (MediaItem_Take* tk : MidiEditorContext::EditableTakes()) {
            if (!tk) continue;
            MediaTrack* tr = GetMediaItemTake_Track(tk);
            MediaItem* it = GetMediaItemTake_Item(tk);
            if (!tr || !it) continue;
            if (row.editable && tr == row.track) continue;
            if (std::find(desired.begin(), desired.end(), it) == desired.end()) {
                desired.push_back(it);
            }
        }
    }
    if (!row.editable) {
        AppendUnique(desired, CollectTrackMidiItems(row.track));
    }
    if (!desired.empty()) {
        MidiEditorContext::SyncEditableItems(g_st.editorHwnd, desired);
    }
    RefreshTrackRows();
}

void HandleShowAllTracks() {
    if (!g_st.editorHwnd) return;
    std::vector<MediaItem*> desired;
    for (const auto& row : g_st.rows) {
        AppendUnique(desired, CollectTrackMidiItems(row.track));
    }
    if (!desired.empty()) {
        MidiEditorContext::SyncVisibleItems(g_st.editorHwnd, desired);
        if (MidiEditorContext::IsActiveItemOnlyFocus()) {
            MidiEditorContext::LockOtherTracksReadOnly(g_st.editorHwnd, true);
        }
    }
    RefreshTrackRows();
}

void HandleOnlyActiveTrack() {
    if (!g_st.editorHwnd) return;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    std::vector<MediaItem*> desired;
    if (ms.activeTrack) AppendUnique(desired, CollectTrackMidiItems(ms.activeTrack));
    else if (ms.activeItem) desired.push_back(ms.activeItem);
    if (!desired.empty()) {
        MidiEditorContext::SyncVisibleItems(g_st.editorHwnd, desired);
    }
    RefreshTrackRows();
}

LRESULT CALLBACK PanelWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        HDC dc = BeginPaint(hwnd, &ps);
        PaintPanel(hwnd, dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            const HitResult hr = HitTestPanel(hwnd, pt.x, pt.y);
            if (hr.part == HitPart::Splitter) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            if (hr.part != HitPart::None) {
                SetCursor(LoadCursorW(nullptr, IDC_HAND));
                return TRUE;
            }
        }
        break;
    }
    case WM_MOUSEMOVE: {
        if (g_st.draggingSplitter) {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ClientToScreen(hwnd, &pt);
            const double s = NativeUi::GetDpiScale(hwnd);
            const int deltaLog = static_cast<int>(std::lround((pt.x - g_st.dragStartScreenX) / (std::max)(0.5, s)));
            const int nextW = std::clamp(g_st.dragStartLogicalW + deltaLog, kMinLogicalW, kMaxLogicalW);
            if (nextW != g_st.logicalWidth) {
                g_st.logicalWidth = nextW;
                TriggerEditorRelayout(g_st.editorHwnd);
            }
            return 0;
        }
        if (!g_st.trackingMouse) {
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            g_st.trackingMouse = true;
        }
        const HitResult hr = HitTestPanel(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
        if (hr.part != g_st.hover.part || hr.rowIndex != g_st.hover.rowIndex) {
            g_st.hover = hr;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_MOUSELEAVE:
        g_st.trackingMouse = false;
        if (g_st.hover.part != HitPart::None || g_st.hover.rowIndex != -1) {
            g_st.hover = {};
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_LBUTTONDOWN: {
        const int x = GET_X_LPARAM(lParam);
        const int y = GET_Y_LPARAM(lParam);
        const HitResult hr = HitTestPanel(hwnd, x, y);
        if (hr.part == HitPart::Splitter) {
            POINT pt{x, y};
            ClientToScreen(hwnd, &pt);
            g_st.draggingSplitter = true;
            g_st.dragStartScreenX = pt.x;
            g_st.dragStartLogicalW = g_st.logicalWidth;
            SetCapture(hwnd);
            return 0;
        }
        if (hr.part == HitPart::HdrFocus) {
            MidiEditorContext::SetActiveItemOnlyFocus(!MidiEditorContext::IsActiveItemOnlyFocus(), true);
            RefreshTrackRows();
            return 0;
        }
        if (hr.part == HitPart::HdrShowAll) {
            HandleShowAllTracks();
            return 0;
        }
        if (hr.part == HitPart::HdrOnlyActive) {
            HandleOnlyActiveTrack();
            return 0;
        }
        if (hr.rowIndex >= 0 && hr.rowIndex < static_cast<int>(g_st.rows.size())) {
            const TrackRow row = g_st.rows[static_cast<size_t>(hr.rowIndex)];
            if (hr.part == HitPart::RowCheck) {
                HandleRowVisibilityToggle(row);
            } else if (hr.part == HitPart::RowLock) {
                HandleRowLockToggle(row);
            } else if (hr.part == HitPart::RowMute && SetMediaTrackInfo_Value) {
                ScopedUndoBlock undo("RMF: Toggle Track Mute");
                SetMediaTrackInfo_Value(row.track, "B_MUTE", row.muted ? 0.0 : 1.0);
                RefreshTrackRows();
            } else if (hr.part == HitPart::RowSolo && SetMediaTrackInfo_Value) {
                ScopedUndoBlock undo("RMF: Toggle Track Solo");
                SetMediaTrackInfo_Value(row.track, "I_SOLO", row.soloed ? 0.0 : 2.0);
                RefreshTrackRows();
            } else if (hr.part == HitPart::RowBody) {
                if (!row.active) {
                    MidiEditorContext::ActivateTrackInEditor(g_st.editorHwnd, row.track);
                    RefreshTrackRows();
                } else if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                    SetFocus(g_st.editorHwnd);
                }
            }
        }
        return 0;
    }
    case WM_LBUTTONUP:
        if (g_st.draggingSplitter) {
            g_st.draggingSplitter = false;
            ReleaseCapture();
            StateStore::SetInt("mvp_panel_w", g_st.logicalWidth, true);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
        const int rowH = Sx(kRowLogicalH, hwnd);
        const int hdrH = Sx(kHeaderLogicalH, hwnd);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int contentH = static_cast<int>(g_st.rows.size()) * rowH;
        const int maxScroll = (std::max)(0, contentH - (std::max)(0, static_cast<int>(rc.bottom - hdrH)));
        g_st.scrollY = std::clamp(g_st.scrollY - (delta > 0 ? rowH * 2 : -rowH * 2), 0, maxScroll);
        InvalidateRect(hwnd, nullptr, FALSE);
        return 0;
    }
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK EditorSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, EditorSubclassProc, subclassId);
        if (g_st.editorHwnd == hwnd) {
            g_st.editorHwnd = nullptr;
            g_st.panelHwnd = nullptr;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_SIZE) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        ApplyEditorLayout(hwnd);
        return res;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void DetachEditor() {
    HWND oldEd = g_st.editorHwnd;
    if (g_st.panelHwnd && IsWindow(g_st.panelHwnd)) {
        DestroyWindow(g_st.panelHwnd);
    }
    g_st.panelHwnd = nullptr;
    if (oldEd && IsWindow(oldEd)) {
        RemoveWindowSubclass(oldEd, EditorSubclassProc, kEditorSubclassId);
        g_st.editorHwnd = nullptr;
        TriggerEditorRelayout(oldEd);
    } else {
        g_st.editorHwnd = nullptr;
    }
}

void AttachToEditor(HWND ed) {
    if (!ed || !IsWindow(ed) || ed == g_st.editorHwnd) return;
    DetachEditor();

    if (!g_st.classRegistered) {
        WNDCLASSEXW wc{sizeof(wc)};
        wc.lpfnWndProc = PanelWndProc;
        wc.hInstance = g_st.hInst ? g_st.hInst : GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPanelClassName;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_st.classRegistered = true;
        }
    }

    g_st.editorHwnd = ed;
    g_st.autoHidNativeTrackList = false;
    g_st.panelHwnd = CreateWindowExW(
        0, kPanelClassName, L"",
        WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
        0, 0, Sx(g_st.logicalWidth, ed), 200,
        ed, nullptr, g_st.hInst ? g_st.hInst : GetModuleHandleW(nullptr), nullptr);

    SetWindowSubclass(ed, EditorSubclassProc, kEditorSubclassId, 0);
    RefreshTrackRows();
    TriggerEditorRelayout(ed);
}

void ShowMidiGridMenu() {
    if (!SetMIDIEditorGrid) return;
    HWND owner = (MIDIEditor_GetActive && MIDIEditor_GetActive()) ? MIDIEditor_GetActive() : ReaperBridge::MainHwnd();
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;

    struct GridOpt { int id; const wchar_t* label; double div; };
    const GridOpt opts[] = {
        {1, L"1/1", 1.0},
        {2, L"1/2", 0.5},
        {3, L"1/4", 0.25},
        {4, L"1/8", 0.125},
        {5, L"1/16", 0.0625},
        {6, L"1/32", 0.03125},
        {7, L"1/64", 0.015625},
        {0, nullptr, 0.0},
        {11, L"1/4 T", 1.0 / 6.0},
        {12, L"1/8 T", 1.0 / 12.0},
        {13, L"1/16 T", 1.0 / 24.0},
        {14, L"1/32 T", 1.0 / 48.0},
        {0, nullptr, 0.0},
        {21, L"1/4 .", 0.375},
        {22, L"1/8 .", 0.1875},
        {23, L"1/16 .", 0.09375},
    };

    HMENU menu = CreatePopupMenu();
    for (const auto& o : opts) {
        if (o.id == 0) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        else AppendMenuW(menu, MF_STRING, static_cast<UINT_PTR>(o.id), o.label);
    }

    POINT pt{};
    GetCursorPos(&pt);
    const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(menu);

    for (const auto& o : opts) {
        if (o.id != 0 && o.id == chosen) {
            SetMIDIEditorGrid(proj, o.div);
            break;
        }
    }
}

void OnTimerTick() {
    if (!g_st.enabled.load(std::memory_order_acquire)) return;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    const ProjectSnapshot ps = ProjectContext::Snapshot();

    if (ms.editorHwnd && IsWindow(ms.editorHwnd)) {
        if (ms.editorHwnd != g_st.editorHwnd) {
            AttachToEditor(ms.editorHwnd);
        }
        // 左侧面板启用且处于钢琴卷帘时，自动隐藏右侧原生 Track List
        if (g_st.visible && ms.mode == MidiViewMode::PianoRoll && !g_st.autoHidNativeTrackList &&
            GetToggleCommandStateEx && MIDIEditor_OnCommand) {
            g_st.autoHidNativeTrackList = true;
            if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleTrackList) == 1) {
                MIDIEditor_OnCommand(ms.editorHwnd, kMidiCmdToggleTrackList);
            }
        }
        if (!g_st.itemLaneBootChecked && ms.mode == MidiViewMode::PianoRoll &&
            GetToggleCommandStateEx && MIDIEditor_OnCommand) {
            g_st.itemLaneBootChecked = true;
            if (StateStore::GetBool("mvp_auto_item_lane", false) &&
                GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleItemLane) == 0) {
                MIDIEditor_OnCommand(ms.editorHwnd, kMidiCmdToggleItemLane);
            }
        }
    } else if (g_st.editorHwnd) {
        DetachEditor();
    }

    if (ms.version != g_st.lastMidiVer || ps.version != g_st.lastProjVer || ps.stateChangeCount != g_st.lastScc) {
        const bool modeOrEdChanged = (ms.version != g_st.lastMidiVer);
        g_st.lastMidiVer = ms.version;
        g_st.lastProjVer = ps.version;
        g_st.lastScc = ps.stateChangeCount;
        if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
            RefreshTrackRows();
            if (modeOrEdChanged) {
                const bool wantShow = ShouldPanelBeShown();
                const bool curShow = (g_st.panelHwnd && IsWindowVisible(g_st.panelHwnd));
                if (wantShow != curShow) {
                    TriggerEditorRelayout(g_st.editorHwnd);
                }
            }
        }
    }
}

void TogglePanelVisible() {
    g_st.visible = !g_st.visible;
    StateStore::SetBool("mvp_panel_visible", g_st.visible, true);
    if (g_st.visible) g_st.autoHidNativeTrackList = false;
    if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
        if (g_st.visible && GetToggleCommandStateEx && MIDIEditor_OnCommand &&
            GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleTrackList) == 1) {
            MIDIEditor_OnCommand(g_st.editorHwnd, kMidiCmdToggleTrackList);
        }
        RefreshTrackRows();
        TriggerEditorRelayout(g_st.editorHwnd);
    }
}

class MidiVisibilityPanelMod final : public IMod {
public:
    const char* Id() const noexcept override { return "midi-visibility-panel"; }
    const char* DisplayName() const noexcept override { return "可见通道面板"; }
    ModDomain Domain() const noexcept override { return ModDomain::MidiEditing; }
    int Priority() const noexcept override { return 30; }

    ModActivationResult Activate(const ModContext& ctx) override {
        g_st.hInst = ctx.selfInstance;
        g_st.visible = StateStore::GetBool("mvp_panel_visible", true);
        g_st.logicalWidth = StateStore::GetInt("mvp_panel_w", kMinLogicalW, kMaxLogicalW, kDefaultLogicalW);

        int actions = 0;
        auto regBoth = [&](const std::string& idMain, const std::string& idMidi,
                           const std::string& desc, std::function<void()> cb,
                           const std::string& label, std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(ModDomain::MidiEditing, idMain, desc, cb, label, "🎹  钢琴卷帘", 0, toggle) > 0) ++actions;
            if (CommandRegistry::Register(ModDomain::MidiEditing, idMidi, desc, cb, "", "", kMidiSectionId, toggle) > 0) ++actions;
        };

        regBoth("RMF_MVP_TOGGLE", "RMF_MVP_MIDI_TOGGLE",
                "RMF：钢琴卷帘 - 可见通道栏",
                []() { TogglePanelVisible(); },
                "可见通道栏",
                []() -> int { return g_st.visible ? 1 : 0; });

        regBoth("RMF_MVP_GRID_MENU", "RMF_MVP_MIDI_GRID_MENU",
                "RMF：钢琴卷帘 - 网格精度",
                []() { ShowMidiGridMenu(); },
                "网格精度...");

        g_st.timerToken = ReaperBridge::AddTimerCallback(OnTimerTick);

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Docked left MIDI visibility panel ready";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.enabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                DetachEditor();
            } else {
                OnTimerTick();
            }
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (g_st.timerToken != 0) {
            ReaperBridge::RemoveTimerCallback(g_st.timerToken);
            g_st.timerToken = 0;
        }
        DetachEditor();
        DestroyFonts();
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MidiVisibilityPanelMod)
