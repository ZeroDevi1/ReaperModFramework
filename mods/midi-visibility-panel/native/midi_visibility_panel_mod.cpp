#include "rmf/native_editor_layout.h"
#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdToggleTrackList = 40818;
constexpr UINT_PTR kEditorSubclassId = 0x524D5650u;
constexpr int kSplitterHitHalfPx = 5;

struct ChildInfo {
    HWND hwnd = nullptr;
    RECT rc{};
    bool isScrollBar = false;
    bool isTopToolbar = false;
    bool isMainCanvas = false;
};

struct State {
    std::atomic<bool> enabled{true};
    bool dockLeft = true;

    HWND editorHwnd = nullptr;
    bool inRelayout = false;

    // 最近一次左置后的分隔条几何信息（用于镜像转发鼠标拖拽给 REAPER 原生分隔条）
    bool currentlyDockedLeft = false;
    int cachedTopY = 0;
    int cachedLeftInset = 0;
    int cachedStripW = 0;
    int cachedEdW = 0;
    bool forwardingSplitDrag = false;

    uint64_t timerToken = 0;
};

State g_st;

bool IsNativeTrackListOpen() noexcept {
    return GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleTrackList) == 1;
}

bool IsCanvasWindow(HWND child, const wchar_t* cls) noexcept {
    if (_wcsicmp(cls, L"REAPERmidiview") == 0 ||
        _wcsicmp(cls, L"MIDIPianoWindow") == 0 ||
        _wcsicmp(cls, L"MIDIScoreWindow") == 0 ||
        _wcsicmp(cls, L"REAPERmidievtlist") == 0) {
        return true;
    }
    const std::wstring txt = ReaperBridge::GetWindowTextWStr(child);
    return _wcsicmp(txt.c_str(), L"midiview") == 0 ||
           _wcsicmp(txt.c_str(), L"midipianoview") == 0 ||
           _wcsicmp(txt.c_str(), L"midiscoreview") == 0 ||
           _wcsicmp(txt.c_str(), L"midievtlist") == 0;
}

// 幂等搬移：仅当 REAPER 原生 Track List 当前位于右侧时，将其整组纯平移到左侧，
// 其余主区域子控件（midipianoview / midiview / 滚动条 / 底部栏）保持 REAPER 计算的原生宽高并整体右移。
void ApplyNativeTrackListLeft(HWND ed) {
    if (!ed || !IsWindow(ed) || g_st.inRelayout) return;
    if (!g_st.enabled.load(std::memory_order_acquire) || !g_st.dockLeft || !IsNativeTrackListOpen()) {
        g_st.currentlyDockedLeft = false;
        g_st.cachedStripW = 0;
        return;
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode == MidiViewMode::Notation) {
        g_st.currentlyDockedLeft = false;
        g_st.cachedStripW = 0;
        return;
    }

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    const int edH = edRc.bottom - edRc.top;
    if (edW < 360 || edH < 180) return;

    const int leftInset = NativeEditorLayout::GetReservedLeftWidth(ed);

    struct ScanCtx {
        HWND parent = nullptr;
        int topY = 0;
        int canvasRight = -1;
        std::vector<ChildInfo> items;
    } ctx{ed, 0, -1, {}};

    EnumChildWindows(
        ed,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<ScanCtx*>(lp);
            if (!child || GetParent(child) != c->parent || !IsWindowVisible(child)) return TRUE;
            if (NativeEditorLayout::IsManagedChild(c->parent, child)) return TRUE;

            RECT r{};
            GetWindowRect(child, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(c->parent, &tl);
            ScreenToClient(c->parent, &br);
            const int w = br.x - tl.x;
            const int h = br.y - tl.y;
            if (w <= 0 || h <= 0) return TRUE;

            wchar_t cls[64] = {};
            GetClassNameW(child, cls, 64);
            const bool isSb = (_wcsicmp(cls, L"ScrollBar") == 0);
            const bool isCanvas = IsCanvasWindow(child, cls);
            const bool isTopTb = (!isSb && !isCanvas && tl.y >= -2 && tl.y <= 6 && h >= 22 && h <= 76 && w >= 120);
            if (isTopTb && br.y > c->topY) {
                c->topY = br.y;
            }
            if (isCanvas && br.x > c->canvasRight) {
                c->canvasRight = br.x;
            }
            c->items.push_back({child, {tl.x, tl.y, br.x, br.y}, isSb, isTopTb, isCanvas});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    // 查找紧贴最右侧且高度覆盖主区域大部分的原生 Track List 本体（非画布、非细滚动条）
    int rightTrackListLeft = edW;
    bool foundOnRight = false;
    for (const auto& ch : ctx.items) {
        if (ch.isTopToolbar || ch.isMainCanvas || ch.isScrollBar) continue;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;
        if (h >= static_cast<int>((edH - ctx.topY) * 0.65) &&
            w >= 56 && w <= static_cast<int>(edW * 0.48) &&
            ch.rc.right >= edW - 28 &&
            ch.rc.left > edW / 2) {
            if (ch.rc.left < rightTrackListLeft) {
                rightTrackListLeft = ch.rc.left;
            }
            foundOnRight = true;
        }
    }

    if (!foundOnRight) {
        // 已在左侧时直接返回（幂等，防止重复平移）
        for (const auto& ch : ctx.items) {
            if (ch.isTopToolbar || ch.isMainCanvas || ch.isScrollBar) continue;
            const int w = ch.rc.right - ch.rc.left;
            const int h = ch.rc.bottom - ch.rc.top;
            if (h >= static_cast<int>((edH - ctx.topY) * 0.65) &&
                w >= 56 && w <= static_cast<int>(edW * 0.48) &&
                ch.rc.left >= leftInset - 4 && ch.rc.left <= leftInset + 6) {
                g_st.currentlyDockedLeft = true;
                g_st.cachedTopY = ctx.topY;
                g_st.cachedLeftInset = leftInset;
                g_st.cachedEdW = edW;
                g_st.cachedStripW = (std::max)(static_cast<int>(ch.rc.right - leftInset) + 4, g_st.cachedStripW);
                return;
            }
        }
        g_st.currentlyDockedLeft = false;
        g_st.cachedLeftInset = leftInset;
        g_st.cachedStripW = 0;
        return;
    }

    // 把紧挨在 rightTrackListLeft 左侧的细分隔缝归入右侧条带，确保主区域右移后紧贴右边缘 edW
    int mainRight = 0;
    for (const auto& ch : ctx.items) {
        if (ch.isTopToolbar) continue;
        if (ch.rc.right <= rightTrackListLeft + 1 && ch.rc.right > mainRight) {
            mainRight = ch.rc.right;
        }
    }
    if (mainRight <= 0 || mainRight >= edW - 40) {
        mainRight = rightTrackListLeft;
    }
    const int stripW = edW - mainRight;
    if (stripW < 56 || stripW > static_cast<int>((edW - leftInset) * 0.55)) return;

    g_st.inRelayout = true;
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(ctx.items.size()));
    for (const auto& ch : ctx.items) {
        if (ch.isTopToolbar) continue;
        const int x = ch.rc.left;
        const int y = ch.rc.top;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;
        int nx = x;
        int nw = w;

        if (x >= rightTrackListLeft - 2) {
            // 右侧原生 Track List（含其自带垂直滚动条）整体平移到左侧保留槽紧邻位置
            nx = leftInset + (x - rightTrackListLeft);
        } else if (x <= leftInset + 6 && ch.rc.right >= edW - 6) {
            // 极少数横跨整宽的原生子控件
            nx = leftInset + stripW;
            nw = (std::max)(80, edW - nx);
        } else if (x >= leftInset - 2 && ch.rc.right <= mainRight + 2) {
            // 主区域（琴键 / 钢琴卷帘 / 滚动条 / 底部状态栏）整体右移 stripW，宽度 100% 保持原生
            nx = x + stripW;
        } else {
            continue;
        }

        if (nx != x || nw != w) {
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, ch.hwnd, nullptr, nx, y, nw, h, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(ch.hwnd, nullptr, nx, y, nw, h, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }
    if (hdwp) EndDeferWindowPos(hdwp);

    g_st.currentlyDockedLeft = true;
    g_st.cachedTopY = ctx.topY;
    g_st.cachedLeftInset = leftInset;
    g_st.cachedStripW = stripW;
    g_st.cachedEdW = edW;
    g_st.inRelayout = false;
}

bool IsOnLeftSplitter(int x, int y) noexcept {
    if (!g_st.currentlyDockedLeft || g_st.cachedStripW <= 0) return false;
    return y >= g_st.cachedTopY && std::abs(x - (g_st.cachedLeftInset + g_st.cachedStripW)) <= kSplitterHitHalfPx;
}

LRESULT CALLBACK EditorSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, EditorSubclassProc, subclassId);
        if (g_st.editorHwnd == hwnd) {
            g_st.editorHwnd = nullptr;
            g_st.currentlyDockedLeft = false;
            g_st.forwardingSplitDrag = false;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    // 镜像转发左侧分隔条拖拽给 REAPER 原生分隔条（x_orig = edW - x_new），自动复用原生 trackselwnd_w 持久化
    if (g_st.currentlyDockedLeft && g_st.cachedEdW > 100) {
        if (msg == WM_SETCURSOR && LOWORD(lParam) == HTCLIENT) {
            POINT pt{};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            if (IsOnLeftSplitter(pt.x, pt.y) || g_st.forwardingSplitDrag) {
                SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                return TRUE;
            }
        } else if (msg == WM_LBUTTONDOWN) {
            const int x = GET_X_LPARAM(lParam);
            const int y = GET_Y_LPARAM(lParam);
            if (IsOnLeftSplitter(x, y)) {
                g_st.forwardingSplitDrag = true;
                const int mx = std::clamp(g_st.cachedEdW - (x - g_st.cachedLeftInset), 1, g_st.cachedEdW - 1);
                return DefSubclassProc(hwnd, msg, wParam, MAKELPARAM(mx, y));
            }
        } else if (msg == WM_MOUSEMOVE && g_st.forwardingSplitDrag) {
            const int x = GET_X_LPARAM(lParam);
            const int y = GET_Y_LPARAM(lParam);
            const int mx = std::clamp(g_st.cachedEdW - (x - g_st.cachedLeftInset), 1, g_st.cachedEdW - 1);
            return DefSubclassProc(hwnd, msg, wParam, MAKELPARAM(mx, y));
        } else if (msg == WM_LBUTTONUP && g_st.forwardingSplitDrag) {
            g_st.forwardingSplitDrag = false;
            const int x = GET_X_LPARAM(lParam);
            const int y = GET_Y_LPARAM(lParam);
            const int mx = std::clamp(g_st.cachedEdW - (x - g_st.cachedLeftInset), 1, g_st.cachedEdW - 1);
            const LRESULT res = DefSubclassProc(hwnd, msg, wParam, MAKELPARAM(mx, y));
            NativeEditorLayout::Apply(hwnd);
            return res;
        } else if (msg == WM_CAPTURECHANGED && g_st.forwardingSplitDrag) {
            g_st.forwardingSplitDrag = false;
            NativeEditorLayout::Apply(hwnd);
        }
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void DetachEditor() {
    HWND oldEd = g_st.editorHwnd;
    g_st.editorHwnd = nullptr;
    g_st.currentlyDockedLeft = false;
    g_st.forwardingSplitDrag = false;
    if (oldEd && IsWindow(oldEd)) {
        RemoveWindowSubclass(oldEd, EditorSubclassProc, kEditorSubclassId);
        NativeEditorLayout::Detach(oldEd, NativeEditorLayout::Slot::TrackList);
    }
}

void AttachToEditor(HWND ed) {
    if (!ed || !IsWindow(ed) || ed == g_st.editorHwnd) return;
    DetachEditor();
    g_st.editorHwnd = ed;
    SetWindowSubclass(ed, EditorSubclassProc, kEditorSubclassId, 0);
    NativeEditorLayout::Attach(ed, NativeEditorLayout::Slot::TrackList, ApplyNativeTrackListLeft);
    NativeEditorLayout::Restore(ed);
}

void ShowMidiGridMenu() {
    if (!SetMIDIEditorGrid) return;
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    HWND owner = ed ? ed : ReaperBridge::MainHwnd();
    ReaProject* proj = ProjectContext::Snapshot().project;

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
    NativeUi::PreparePopup(owner, menu);
    const int chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(menu);

    for (const auto& o : opts) {
        if (o.id != 0 && o.id == chosen) {
            SetMIDIEditorGrid(proj, o.div);
            break;
        }
    }
}

void ShowGhostScopeMenu() {
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    HWND owner = ed ? ed : ReaperBridge::MainHwnd();
    const GhostNoteScope cur = MidiEditorContext::GetGhostNotesScope();
    const bool enabled = MidiEditorContext::IsGhostNotesEnabled();

    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    AppendMenuW(menu, MF_STRING | (enabled ? MF_CHECKED : 0), 1, L"幽灵音符");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING | (cur == GhostNoteScope::OverlappingTracks ? MF_CHECKED : 0), 10, L"重叠区间轨道");
    AppendMenuW(menu, MF_STRING | (cur == GhostNoteScope::SameFolder ? MF_CHECKED : 0), 11, L"同文件夹轨道");
    AppendMenuW(menu, MF_STRING | (cur == GhostNoteScope::AllProjectTracks ? MF_CHECKED : 0), 12, L"全工程 MIDI 轨");

    POINT pt{};
    GetCursorPos(&pt);
    NativeUi::PreparePopup(owner, menu);
    const UINT chosen = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(menu);

    if (chosen == 1) {
        MidiEditorContext::ToggleGhostNotes();
    } else if (chosen >= 10 && chosen <= 12) {
        MidiEditorContext::SetGhostNotesScope(static_cast<GhostNoteScope>(chosen - 10), false);
        MidiEditorContext::SetGhostNotesEnabled(true, true);
    }
}

void OnTimerTick() {
    if (!g_st.enabled.load(std::memory_order_acquire)) return;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd && IsWindow(ms.editorHwnd)) {
        if (ms.editorHwnd != g_st.editorHwnd) {
            AttachToEditor(ms.editorHwnd);
        } else if (g_st.dockLeft && !g_st.forwardingSplitDrag) {
            ApplyNativeTrackListLeft(ms.editorHwnd);
        }
    } else if (g_st.editorHwnd) {
        DetachEditor();
    }
}

class MidiVisibilityPanelMod final : public IMod {
public:
    const char* Id() const noexcept override { return "midi-visibility-panel"; }
    const char* DisplayName() const noexcept override { return "原生轨道列表左置"; }
    ModDomain Domain() const noexcept override { return ModDomain::NativeUi; }
    int Priority() const noexcept override { return 30; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        g_st.dockLeft = StateStore::GetBool("mvp_dock_left", true);

        int actions = 0;
        auto regBoth = [&](const std::string& idMain, const std::string& idMidi,
                           const std::string& desc, std::function<void()> cb,
                           const std::string& label, std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(ModDomain::NativeUi, idMain, desc, cb, label, "🎹  钢琴卷帘", 0, toggle) > 0) ++actions;
            if (CommandRegistry::Register(ModDomain::NativeUi, idMidi, desc, cb, "", "", kMidiSectionId, toggle) > 0) ++actions;
        };

        regBoth("RMF_MVP_TOGGLE", "RMF_MVP_MIDI_TOGGLE",
                "RMF：钢琴卷帘 - 原生轨道列表停靠左侧",
                []() {
                    g_st.dockLeft = !g_st.dockLeft;
                    StateStore::SetBool("mvp_dock_left", g_st.dockLeft, true);
                    if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                        NativeEditorLayout::Restore(g_st.editorHwnd);
                    }
                },
                "📋  轨道列表停靠左侧",
                []() -> int { return g_st.dockLeft ? 1 : 0; });

        regBoth("RMF_MVP_GRID_MENU", "RMF_MVP_MIDI_GRID_MENU",
                "RMF：钢琴卷帘 - 网格精度",
                []() { ShowMidiGridMenu(); },
                "📐  网格精度...");

        regBoth("RMF_MIDI_GHOST_TOGGLE", "RMF_MIDI_EDITOR_GHOST_TOGGLE",
                "RMF：钢琴卷帘 - 幽灵音符",
                []() { MidiEditorContext::ToggleGhostNotes(); },
                "👻  幽灵音符",
                []() -> int { return MidiEditorContext::IsGhostNotesEnabled() ? 1 : 0; });

        regBoth("RMF_MIDI_GHOST_SCOPE_MENU", "RMF_MIDI_EDITOR_GHOST_SCOPE_MENU",
                "RMF：钢琴卷帘 - 幽灵音符范围",
                []() { ShowGhostScopeMenu(); },
                "👁️  幽灵音符范围...");

        g_st.timerToken = ReaperBridge::AddTimerCallback(OnTimerTick);

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native MIDI Track List left-docking active (zero custom draw)";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.enabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                DetachEditor();
            } else if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                NativeEditorLayout::Restore(g_st.editorHwnd);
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
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MidiVisibilityPanelMod)
