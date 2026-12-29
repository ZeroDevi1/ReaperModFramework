#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr UINT_PTR kTrackViewSubclassId = 0x524D454Cu; // "RMEL"

enum class EdgeZone : uint8_t {
    None = 0,
    UpperLoop = 1,
    LowerExtend = 2,
};

struct EdgeHit {
    MediaItem* item = nullptr;
    EdgeZone zone = EdgeZone::None;
};

struct SavedItemState {
    MediaItem* item = nullptr;
    double prevLoop = 0.0;
    double prevLen = 0.0;
};

struct SmartLoopState {
    std::atomic<bool> enabled{true};
    bool featureActive = true;
    HWND trackView = nullptr;
    uint64_t timerToken = 0;

    HCURSOR curLoop = nullptr;
    HCURSOR curExtend = nullptr;

    EdgeZone hoverZone = EdgeZone::None;
    bool pendingDrag = false;
    std::vector<SavedItemState> savedItems;
};

SmartLoopState g_st;

// 以原生 32x32 ARGB 位图构造无锯齿双色光标（黑描边 + 白主体，匹配 REAPER 原生边缘光标风格）
HCURSOR CreateCrispEdgeCursor(bool isLoop) noexcept {
    constexpr int kSize = 32;
    BITMAPV5HEADER bi{};
    bi.bV5Size = sizeof(BITMAPV5HEADER);
    bi.bV5Width = kSize;
    bi.bV5Height = -kSize; // top-down
    bi.bV5Planes = 1;
    bi.bV5BitCount = 32;
    bi.bV5Compression = BI_BITFIELDS;
    bi.bV5RedMask = 0x00FF0000;
    bi.bV5GreenMask = 0x0000FF00;
    bi.bV5BlueMask = 0x000000FF;
    bi.bV5AlphaMask = 0xFF000000;

    void* bits = nullptr;
    HDC screenDc = GetDC(nullptr);
    HBITMAP colorBmp = CreateDIBSection(screenDc, reinterpret_cast<BITMAPINFO*>(&bi), DIB_RGB_COLORS, &bits, nullptr, 0);
    ReleaseDC(nullptr, screenDc);
    if (!colorBmp || !bits) return nullptr;

    auto* px = static_cast<uint32_t*>(bits);
    std::fill_n(px, kSize * kSize, 0u);

    auto plot = [&](int x, int y, uint32_t argb) {
        if (x >= 0 && x < kSize && y >= 0 && y < kSize) {
            px[y * kSize + x] = argb;
        }
    };

    // 先画 1px 形状掩码，再自动加黑色 1px 描边
    uint8_t mask[kSize][kSize]{};
    auto mark = [&](int x, int y) {
        if (x >= 1 && x < kSize - 1 && y >= 1 && y < kSize - 1) mask[y][x] = 1;
    };

    if (isLoop) {
        // Logic Pro 风格循环光标：圆环主体 + 右上方向箭头
        constexpr double cx = 15.5;
        constexpr double cy = 15.5;
        for (int y = 5; y <= 26; ++y) {
            for (int x = 5; x <= 26; ++x) {
                const double dx = x - cx;
                const double dy = y - cy;
                const double r = std::hypot(dx, dy);
                if (r >= 5.2 && r <= 7.2) {
                    const double ang = std::atan2(dy, dx); // -pi..pi
                    // 在右上方留出顺时针箭头缺口
                    if (!(ang > -1.05 && ang < -0.25)) {
                        mark(x, y);
                    }
                }
            }
        }
        // 右上方顺时针实心小箭头（指向右下）
        for (int i = 0; i <= 5; ++i) {
            mark(19 + i / 2, 7 + i);
            mark(20 + i / 2, 7 + i);
            mark(17 + i, 11);
            mark(17 + i, 12);
        }
        mark(21, 9);
        mark(22, 10);
        mark(22, 11);
    } else {
        // 延长片段光标：左侧竖括号 `]` + 向右水平箭头 `→`
        for (int y = 8; y <= 23; ++y) {
            mark(11, y);
            mark(12, y);
        }
        for (int x = 8; x <= 12; ++x) {
            mark(x, 8);
            mark(x, 9);
            mark(x, 22);
            mark(x, 23);
        }
        for (int x = 14; x <= 23; ++x) {
            mark(x, 15);
            mark(x, 16);
        }
        for (int i = 0; i <= 4; ++i) {
            mark(20 + i, 15 - (4 - i));
            mark(20 + i, 16 + (4 - i));
            if (i > 0) {
                mark(20 + i, 15 - (3 - i));
                mark(20 + i, 16 + (3 - i));
            }
        }
    }

    constexpr uint32_t kOutline = 0xFF14161Au;
    constexpr uint32_t kFill = 0xFFF4F6FAu;
    for (int y = 1; y < kSize - 1; ++y) {
        for (int x = 1; x < kSize - 1; ++x) {
            if (mask[y][x]) continue;
            bool adj = false;
            for (int oy = -1; oy <= 1 && !adj; ++oy) {
                for (int ox = -1; ox <= 1 && !adj; ++ox) {
                    if (mask[y + oy][x + ox]) adj = true;
                }
            }
            if (adj) plot(x, y, kOutline);
        }
    }
    for (int y = 0; y < kSize; ++y) {
        for (int x = 0; x < kSize; ++x) {
            if (mask[y][x]) plot(x, y, kFill);
        }
    }

    uint8_t zeroMask[kSize * kSize / 8]{};
    HBITMAP monoMask = CreateBitmap(kSize, kSize, 1, 1, zeroMask);
    ICONINFO ii{};
    ii.fIcon = FALSE;
    ii.xHotspot = 15;
    ii.yHotspot = 15;
    ii.hbmMask = monoMask;
    ii.hbmColor = colorBmp;
    HCURSOR cursor = CreateIconIndirect(&ii);

    DeleteObject(colorBmp);
    if (monoMask) DeleteObject(monoMask);
    return cursor;
}

void EnsureCursors() noexcept {
    if (!g_st.curLoop) g_st.curLoop = CreateCrispEdgeCursor(true);
    if (!g_st.curExtend) g_st.curExtend = CreateCrispEdgeCursor(false);
}

void ReleaseCursors() noexcept {
    if (g_st.curLoop) {
        DestroyCursor(g_st.curLoop);
        g_st.curLoop = nullptr;
    }
    if (g_st.curExtend) {
        DestroyCursor(g_st.curExtend);
        g_st.curExtend = nullptr;
    }
}

bool HasBlockingModifiers() noexcept {
    return ((GetKeyState(VK_MENU) & 0x8000) != 0) ||
           ((GetKeyState(VK_CONTROL) & 0x8000) != 0) ||
           ((GetKeyState(VK_SHIFT) & 0x8000) != 0);
}

bool HitTestItemRightEdge(HWND tv, POINT clientPt, EdgeHit& out) noexcept {
    out = {};
    if (!tv || !IsWindow(tv) || !GetItemFromPoint || !GetMediaItemInfo_Value || !GetMediaItem_Track ||
        !GetMediaTrackInfo_Value) {
        return false;
    }
    if (HasBlockingModifiers()) return false;

    const double dpi = NativeUi::GetDpiScale(tv);
    const int edgeHalfPx = (std::max)(6, static_cast<int>(std::lround(7.0 * dpi)));

    POINT scrPt = clientPt;
    ClientToScreen(tv, &scrPt);

    MediaItem* item = GetItemFromPoint(scrPt.x, scrPt.y, false, nullptr);
    if (!item) {
        // 光标刚好压在右边界外侧 1..edgeHalfPx 像素时，向左侧回探一次命中该片段
        item = GetItemFromPoint(scrPt.x - edgeHalfPx, scrPt.y, false, nullptr);
    }
    if (!item) return false;
    if ((static_cast<int>(std::lround(GetMediaItemInfo_Value(item, "C_LOCK"))) & 1) != 0) {
        return false;
    }

    const double pos = GetMediaItemInfo_Value(item, "D_POSITION");
    const double len = GetMediaItemInfo_Value(item, "D_LENGTH");
    if (len <= 1e-4) return false;

    const int xLeft = ProjectContext::ArrangeTimeToX(tv, pos);
    const int xRight = ProjectContext::ArrangeTimeToX(tv, pos + len);
    if (xLeft <= -9000 || xRight <= -9000) return false;
    if ((xRight - xLeft) < static_cast<int>(std::lround(22.0 * dpi))) return false;
    if (std::abs(clientPt.x - xRight) > edgeHalfPx) return false;

    MediaTrack* tr = GetMediaItem_Track(item);
    if (!tr) return false;
    const int trY = static_cast<int>(std::lround(GetMediaTrackInfo_Value(tr, "I_TCPY")));
    const int relY = static_cast<int>(std::lround(GetMediaItemInfo_Value(item, "I_LASTY")));
    const int itemH = static_cast<int>(std::lround(GetMediaItemInfo_Value(item, "I_LASTH")));
    if (itemH < static_cast<int>(std::lround(24.0 * dpi))) return false;

    const int itemTop = trY + relY;
    const int itemBot = itemTop + itemH;
    if (clientPt.y < itemTop || clientPt.y > itemBot) return false;

    // 避让片段右上角原生 Fade-out 手柄热区
    const int fadeGuard = std::clamp(itemH / 5,
                                     static_cast<int>(std::lround(7.0 * dpi)),
                                     static_cast<int>(std::lround(11.0 * dpi)));
    if (clientPt.y < itemTop + fadeGuard) return false;

    const int midY = itemTop + itemH / 2;
    out.item = item;
    out.zone = (clientPt.y < midY) ? EdgeZone::UpperLoop : EdgeZone::LowerExtend;
    return true;
}

void FinalizePendingDrag() noexcept {
    if (!g_st.pendingDrag) return;
    g_st.pendingDrag = false;
    if (!GetMediaItemInfo_Value || !SetMediaItemInfo_Value) {
        g_st.savedItems.clear();
        return;
    }

    bool anyLengthChanged = false;
    for (const auto& s : g_st.savedItems) {
        if (!s.item) continue;
        const double curLen = GetMediaItemInfo_Value(s.item, "D_LENGTH");
        if (std::fabs(curLen - s.prevLen) > 1e-4) {
            anyLengthChanged = true;
            break;
        }
    }

    // 仅单击未拖动时静默还原原 B_LOOPSRC，避免无意修改片段属性
    if (!anyLengthChanged) {
        for (const auto& s : g_st.savedItems) {
            if (s.item) SetMediaItemInfo_Value(s.item, "B_LOOPSRC", s.prevLoop);
        }
    }
    g_st.savedItems.clear();
}

LRESULT CALLBACK TrackViewSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, TrackViewSubclassProc, subclassId);
        if (g_st.trackView == hwnd) {
            g_st.trackView = nullptr;
            g_st.hoverZone = EdgeZone::None;
            g_st.pendingDrag = false;
            g_st.savedItems.clear();
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    const bool active = g_st.enabled.load(std::memory_order_acquire) && g_st.featureActive;
    if (!active) {
        if (g_st.pendingDrag && (msg == WM_LBUTTONUP || msg == WM_CAPTURECHANGED)) {
            FinalizePendingDrag();
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    switch (msg) {
        case WM_MOUSEMOVE: {
            if (!g_st.pendingDrag && (wParam & MK_LBUTTON) == 0) {
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                EdgeHit hit{};
                g_st.hoverZone = HitTestItemRightEdge(hwnd, pt, hit) ? hit.zone : EdgeZone::None;
            }
            break;
        }

        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT && !g_st.pendingDrag && (GetKeyState(VK_LBUTTON) & 0x8000) == 0) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                EdgeHit hit{};
                if (HitTestItemRightEdge(hwnd, pt, hit)) {
                    g_st.hoverZone = hit.zone;
                    EnsureCursors();
                    HCURSOR target = (hit.zone == EdgeZone::UpperLoop) ? g_st.curLoop : g_st.curExtend;
                    if (target) {
                        SetCursor(target);
                        return TRUE;
                    }
                } else {
                    g_st.hoverZone = EdgeZone::None;
                }
            }
            break;
        }

        case WM_LBUTTONDOWN: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            EdgeHit hit{};
            if (HitTestItemRightEdge(hwnd, pt, hit) && hit.item && SetMediaItemInfo_Value) {
                g_st.savedItems.clear();
                const bool isUpper = (hit.zone == EdgeZone::UpperLoop);
                const bool hitSelected = GetMediaItemInfo_Value(hit.item, "B_UISEL") > 0.5;

                auto recordAndSet = [&](MediaItem* it) {
                    if (!it) return;
                    if ((static_cast<int>(std::lround(GetMediaItemInfo_Value(it, "C_LOCK"))) & 1) != 0) return;
                    const double prevLoop = GetMediaItemInfo_Value(it, "B_LOOPSRC");
                    const double prevLen = GetMediaItemInfo_Value(it, "D_LENGTH");
                    g_st.savedItems.push_back({it, prevLoop, prevLen});
                    SetMediaItemInfo_Value(it, "B_LOOPSRC", isUpper ? 1.0 : 0.0);
                };

                if (hitSelected && CountSelectedMediaItems && GetSelectedMediaItem) {
                    ReaProject* proj = ProjectContext::Snapshot().project;
                    const int n = CountSelectedMediaItems(proj);
                    for (int i = 0; i < n; ++i) {
                        recordAndSet(GetSelectedMediaItem(proj, i));
                    }
                } else {
                    recordAndSet(hit.item);
                }

                if (!g_st.savedItems.empty()) {
                    g_st.pendingDrag = true;
                    EnsureCursors();
                    if (HCURSOR c = isUpper ? g_st.curLoop : g_st.curExtend) {
                        SetCursor(c);
                    }
                }
            }
            break;
        }

        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED: {
            const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (g_st.pendingDrag) {
                FinalizePendingDrag();
            }
            return res;
        }

        default:
            break;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void AttachTrackView() noexcept {
    HWND tv = ProjectContext::ArrangeTrackViewHwnd();
    if (!tv || !IsWindow(tv) || tv == g_st.trackView) return;
    if (g_st.trackView && IsWindow(g_st.trackView)) {
        RemoveWindowSubclass(g_st.trackView, TrackViewSubclassProc, kTrackViewSubclassId);
    }
    g_st.trackView = tv;
    SetWindowSubclass(tv, TrackViewSubclassProc, kTrackViewSubclassId, 0);
}

void DetachTrackView() noexcept {
    if (g_st.trackView && IsWindow(g_st.trackView)) {
        RemoveWindowSubclass(g_st.trackView, TrackViewSubclassProc, kTrackViewSubclassId);
    }
    g_st.trackView = nullptr;
    g_st.hoverZone = EdgeZone::None;
    g_st.pendingDrag = false;
    g_st.savedItems.clear();
}

void OnTimerTick() {
    if (!g_st.enabled.load(std::memory_order_acquire)) return;
    if (!g_st.trackView || !IsWindow(g_st.trackView)) {
        AttachTrackView();
    }
}

class ItemEdgeSmartLoopMod final : public IMod {
public:
    const char* Id() const noexcept override { return "item-edge-smart-loop"; }
    const char* DisplayName() const noexcept override { return "片段右边缘循环/延长双区"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 31; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        g_st.featureActive = StateStore::GetBool("item_edge_smart_loop_active", true);
        AttachTrackView();

        int actions = 0;
        if (CommandRegistry::Register(
                Domain(),
                "RMF_EDGE_SMART_LOOP_TOGGLE",
                "RMF：片段右边缘循环/延长双区",
                []() {
                    g_st.featureActive = !g_st.featureActive;
                    StateStore::SetBool("item_edge_smart_loop_active", g_st.featureActive, true);
                },
                "🔁  右边缘循环/延长双区",
                "✨  智能编辑",
                0,
                []() -> int { return g_st.featureActive ? 1 : 0; }) > 0) {
            ++actions;
        }

        g_st.timerToken = ReaperBridge::AddTimerCallback(OnTimerTick);

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native trackview upper-half loop / lower-half extend active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.enabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                DetachTrackView();
            } else {
                AttachTrackView();
            }
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (g_st.timerToken != 0) {
            ReaperBridge::RemoveTimerCallback(g_st.timerToken);
            g_st.timerToken = 0;
        }
        DetachTrackView();
        if (!isProcessTerminating) {
            ReleaseCursors();
        }
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ItemEdgeSmartLoopMod)
