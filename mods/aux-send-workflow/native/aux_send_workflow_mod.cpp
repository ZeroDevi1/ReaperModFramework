#include "rmf/dialog_observer.h"
#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <commctrl.h>
#include <cwctype>
#include <string>
#include <unordered_map>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr UINT_PTR kFxListSubclassId = 0x524D4158u; // "RMAX"
constexpr double kDefaultAuxSendDb = -6.0;

struct FxBrowserDragState {
    HWND browserHwnd = nullptr;
    HWND listHwnd = nullptr;
    bool mouseDown = false;
    bool dragged = false;
    POINT downScrPt{};
    std::string fxName;
};

struct AuxModState {
    std::atomic<bool> enabled{true};
    Win32DialogObserver::Token dlgToken = 0;
    EventBus::Token menuEventToken = 0;
    std::unordered_map<HWND, FxBrowserDragState> attachedLists;
    std::vector<std::string> cachedSpatialFx;
    bool spatialFxScanned = false;
};

AuxModState g_st;

std::string ToLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string ShortFxLabel(const std::string& raw) {
    std::string s = raw;
    const size_t colon = s.find(": ");
    if (colon != std::string::npos && colon < 12) s = s.substr(colon + 2);
    const size_t paren = s.rfind(" (");
    if (paren != std::string::npos && paren > 0 && s.back() == ')') s = s.substr(0, paren);
    return s.empty() ? raw : s;
}

void EnsureSpatialFxScanned() {
    if (g_st.spatialFxScanned || !EnumInstalledFX) return;
    g_st.spatialFxScanned = true;
    g_st.cachedSpatialFx.clear();

    static constexpr const char* kSpatialKeywords[] = {
        "reverb", "verb", "delay", "echo", "valhalla", "pro-r", "timeless",
        "blackhole", "altiverb", "seventh heaven", "supermassive", "h-delay",
        "echoboy", "chronoverb", "liquidsonics", "bricasti", "plate", "shimmer"
    };

    for (int i = 0; i < 4096; ++i) {
        const char* name = nullptr;
        const char* ident = nullptr;
        if (!EnumInstalledFX(i, &name, &ident)) break;
        if (!name || !*name) continue;

        const std::string fullName(name);
        const std::string low = ToLowerAscii(fullName);
        // 排除乐器类与已内置的 ReaVerbate/ReaDelay/ReaVerb
        if (low.rfind("vsti:", 0) == 0 || low.rfind("vst3i:", 0) == 0 || low.rfind("clapi:", 0) == 0) continue;
        if (low.find("reaverbate") != std::string::npos || low.find("readelay") != std::string::npos ||
            low.find("reaverb ") != std::string::npos || low.find("reapitch") != std::string::npos) {
            continue;
        }

        bool match = false;
        for (const char* kw : kSpatialKeywords) {
            if (low.find(kw) != std::string::npos) {
                match = true;
                break;
            }
        }
        if (match) {
            g_st.cachedSpatialFx.push_back(fullName);
            if (g_st.cachedSpatialFx.size() >= 14) break;
        }
    }
}

std::vector<MediaTrack*> ResolveSourceTracks(MediaTrack* preferred = nullptr) {
    ReaProject* proj = ProjectContext::Snapshot().project;
    std::vector<MediaTrack*> sel = ProjectContext::SelectedTracks(proj);
    if (preferred) {
        const bool inSel = std::find(sel.begin(), sel.end(), preferred) != sel.end();
        if (inSel && !sel.empty()) return sel;
        return {preferred};
    }
    if (!sel.empty()) return sel;
    if (MediaTrack* act = ProjectContext::ResolveActiveTrack(false)) {
        return {act};
    }
    return {};
}

void CreateAuxForSources(const std::vector<MediaTrack*>& sources, const std::string& fxQuery) {
    if (sources.empty() || fxQuery.empty()) return;
    const AuxSendCreateResult res = ProjectContext::CreateAuxSendTrack(sources, fxQuery, kDefaultAuxSendDb, true);
    if (res.auxTrack && res.fxIndex >= 0 && TrackFX_Show) {
        TrackFX_Show(res.auxTrack, res.fxIndex, 3);
    }
}

std::vector<MediaTrack*> FindExistingAuxTracks(const std::vector<MediaTrack*>& sources) {
    std::vector<MediaTrack*> out;
    ReaProject* proj = ProjectContext::Snapshot().project;
    if (!CountTracks || !GetTrack || !GetTrackName) return out;
    const int n = CountTracks(proj);
    for (int i = 0; i < n; ++i) {
        MediaTrack* tr = GetTrack(proj, i);
        if (!tr) continue;
        if (std::find(sources.begin(), sources.end(), tr) != sources.end()) continue;
        char nb[128]{};
        GetTrackName(tr, nb, sizeof(nb));
        const std::string low = ToLowerAscii(nb);
        if (low.rfind("aux", 0) == 0 || low.find("aux ·") != std::string::npos ||
            low.find("fx ") == 0 || low.find("reverb") != std::string::npos ||
            low.find("delay") != std::string::npos || low.find("hall") != std::string::npos ||
            low.find("plate") != std::string::npos || low.find("bus") != std::string::npos) {
            out.push_back(tr);
            if (out.size() >= 16) break;
        }
    }
    return out;
}

void ConnectSourcesToExistingAux(const std::vector<MediaTrack*>& sources, MediaTrack* auxTr) {
    if (sources.empty() || !auxTr || !CreateTrackSend) return;
    const double sendLinear = std::pow(10.0, kDefaultAuxSendDb / 20.0);
    ScopedUndoBlock undo("RMF：发送到已有 Aux 轨");
    for (MediaTrack* src : sources) {
        if (!src || src == auxTr) continue;
        bool alreadyLinked = false;
        for (const auto& s : ProjectContext::QueryTrackSends(src)) {
            if (s.destTrack == auxTr) {
                alreadyLinked = true;
                break;
            }
        }
        if (alreadyLinked) continue;
        const int sIdx = CreateTrackSend(src, auxTr);
        if (sIdx >= 0 && SetTrackSendInfo_Value) {
            SetTrackSendInfo_Value(src, 0, sIdx, "D_VOL", sendLinear);
            SetTrackSendInfo_Value(src, 0, sIdx, "I_SENDMODE", 0.0);
        }
    }
    if (UpdateArrange) UpdateArrange();
    ProjectContext::RefreshNow();
}

void ShowQuickAuxSendMenu(MediaTrack* preferredTrack = nullptr, const POINT* screenPos = nullptr) {
    const std::vector<MediaTrack*> sources = ResolveSourceTracks(preferredTrack);
    if (sources.empty()) return;

    EnsureSpatialFxScanned();
    const auto existingAux = FindExistingAuxTracks(sources);

    HMENU menu = CreatePopupMenu();
    if (!menu) return;

    static constexpr const char* kBuiltinFx[] = {
        "ReaVerbate",
        "ReaDelay",
        "ReaVerb",
        "ReaPitch",
    };

    for (int i = 0; i < 4; ++i) {
        const std::wstring label = L"Aux · " + ReaperBridge::Utf8ToWide(kBuiltinFx[i]);
        AppendMenuW(menu, MF_STRING, 100u + static_cast<UINT>(i), label.c_str());
    }

    if (!g_st.cachedSpatialFx.empty()) {
        HMENU subSpatial = CreatePopupMenu();
        for (size_t i = 0; i < g_st.cachedSpatialFx.size(); ++i) {
            const std::wstring lbl = ReaperBridge::Utf8ToWide(ShortFxLabel(g_st.cachedSpatialFx[i]));
            AppendMenuW(subSpatial, MF_STRING, 200u + static_cast<UINT>(i), lbl.c_str());
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(subSpatial), L"已安装空间效果器");
    }

    if (!existingAux.empty()) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        HMENU subAux = CreatePopupMenu();
        for (size_t i = 0; i < existingAux.size(); ++i) {
            char nb[128]{};
            if (GetTrackName) GetTrackName(existingAux[i], nb, sizeof(nb));
            const std::wstring lbl = ReaperBridge::Utf8ToWide(nb[0] ? nb : "Aux");
            AppendMenuW(subAux, MF_STRING, 300u + static_cast<UINT>(i), lbl.c_str());
        }
        AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(subAux), L"发送到已有 Aux");
    }

    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 400u, L"输入插件名新建 Aux…");

    POINT pt{};
    if (screenPos) pt = *screenPos;
    else GetCursorPos(&pt);

    HWND owner = ReaperBridge::MainHwnd();
    NativeUi::PreparePopup(owner, menu);
    const UINT cmd = TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, owner, nullptr);
    DestroyMenu(menu);

    if (cmd >= 100u && cmd < 104u) {
        CreateAuxForSources(sources, kBuiltinFx[cmd - 100u]);
    } else if (cmd >= 200u && cmd < 200u + g_st.cachedSpatialFx.size()) {
        CreateAuxForSources(sources, g_st.cachedSpatialFx[cmd - 200u]);
    } else if (cmd >= 300u && cmd < 300u + existingAux.size()) {
        ConnectSourcesToExistingAux(sources, existingAux[cmd - 300u]);
    } else if (cmd == 400u && GetUserInputs) {
        char buf[160]{};
        if (GetUserInputs("新建 Aux 发送轨", 1, "插件名称", buf, sizeof(buf)) && buf[0]) {
            CreateAuxForSources(sources, buf);
        }
    }
}

// ============================================================================
// 原生 FX Browser Alt+拖拽截获（Studio One 风格一步拖放建 Aux 发送轨）
// ============================================================================
bool IsNativeFxBrowserWindow(HWND hwnd) noexcept {
    if (!hwnd || !IsWindow(hwnd)) return false;
    const std::wstring title = ReaperBridge::GetWindowTextWStr(hwnd);
    if (title.empty()) return false;
    std::wstring low = title;
    std::transform(low.begin(), low.end(), low.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
    return low.find(L"fx browser") != std::wstring::npos ||
           low.find(L"add fx") != std::wstring::npos ||
           low.find(L"添加 fx") != std::wstring::npos ||
           low.find(L"fx 浏览器") != std::wstring::npos ||
           low.find(L"添加效果") != std::wstring::npos;
}

std::string ReadListViewFxText(HWND lv, int itemIdx) {
    if (!lv || itemIdx < 0) return {};
    wchar_t buf[256]{};
    LVITEMW lvi{};
    lvi.iSubItem = 0;
    lvi.pszText = buf;
    lvi.cchTextMax = 255;
    SendMessageW(lv, LVM_GETITEMTEXTW, static_cast<WPARAM>(itemIdx), reinterpret_cast<LPARAM>(&lvi));
    return ReaperBridge::WideToUtf8(buf);
}

LRESULT CALLBACK FxListSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        g_st.attachedLists.erase(hwnd);
        RemoveWindowSubclass(hwnd, FxListSubclassProc, subclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    auto it = g_st.attachedLists.find(hwnd);
    if (it == g_st.attachedLists.end() || !g_st.enabled.load(std::memory_order_acquire)) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    FxBrowserDragState& ds = it->second;

    switch (msg) {
        case WM_LBUTTONDOWN: {
            LVHITTESTINFO hti{};
            hti.pt = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            int idx = ListView_HitTest(hwnd, &hti);
            if (idx < 0) {
                idx = ListView_GetNextItem(hwnd, -1, LVNI_SELECTED);
            }
            ds.fxName = ReadListViewFxText(hwnd, idx);
            ds.mouseDown = !ds.fxName.empty();
            ds.dragged = false;
            GetCursorPos(&ds.downScrPt);
            break;
        }

        case WM_MOUSEMOVE: {
            if (ds.mouseDown && (wParam & MK_LBUTTON) != 0) {
                POINT cur{};
                GetCursorPos(&cur);
                if (std::abs(cur.x - ds.downScrPt.x) > 6 || std::abs(cur.y - ds.downScrPt.y) > 6) {
                    ds.dragged = true;
                }
            }
            break;
        }

        case WM_LBUTTONUP: {
            const bool altHeld = (GetKeyState(VK_MENU) & 0x8000) != 0;
            const bool shouldIntercept = ds.mouseDown && ds.dragged && altHeld && !ds.fxName.empty();
            const std::string fx = ds.fxName;
            HWND browser = ds.browserHwnd;
            ds.mouseDown = false;
            ds.dragged = false;
            ds.fxName.clear();

            if (shouldIntercept && GetTrackFromPoint) {
                POINT scrPt{};
                GetCursorPos(&scrPt);
                RECT brRc{};
                const bool insideBrowser = (browser && IsWindow(browser) && GetWindowRect(browser, &brRc) &&
                                            PtInRect(&brRc, scrPt) != FALSE);
                if (!insideBrowser) {
                    MediaTrack* target = GetTrackFromPoint(scrPt.x, scrPt.y, nullptr);
                    ReaProject* proj = ProjectContext::Snapshot().project;
                    MediaTrack* master = GetMasterTrack ? GetMasterTrack(proj) : nullptr;
                    if (target && target != master) {
                        // 取消 REAPER 默认的插入效果器拖放，改走一步建立 Aux 发送轨
                        if (GetCapture() == hwnd || GetCapture() == browser) {
                            ReleaseCapture();
                        }
                        SendMessageW(hwnd, WM_CANCELMODE, 0, 0);
                        if (browser && IsWindow(browser)) {
                            SendMessageW(browser, WM_CANCELMODE, 0, 0);
                        }
                        const std::vector<MediaTrack*> sources = ResolveSourceTracks(target);
                        ReaperBridge::PostUiTask([sources, fx]() {
                            CreateAuxForSources(sources, fx);
                        });
                        return 0;
                    }
                }
            }
            break;
        }

        case WM_CAPTURECHANGED: {
            if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) {
                ds.mouseDown = false;
                ds.dragged = false;
            }
            break;
        }

        default:
            break;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void InspectFxBrowserWindow(HWND hwnd) {
    if (!IsNativeFxBrowserWindow(hwnd)) return;

    struct FindListCtx {
        HWND browser = nullptr;
        HWND bestList = nullptr;
        int bestArea = 0;
    } ctx{hwnd, nullptr, 0};

    EnumChildWindows(
        hwnd,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<FindListCtx*>(lp);
            if (!child || !IsWindowVisible(child)) return TRUE;
            const std::wstring cls = ReaperBridge::GetWindowClassWStr(child);
            if (_wcsicmp(cls.c_str(), L"SysListView32") != 0) return TRUE;
            RECT rc{};
            GetWindowRect(child, &rc);
            const int area = (rc.right - rc.left) * (rc.bottom - rc.top);
            if (area > c->bestArea) {
                c->bestArea = area;
                c->bestList = child;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    if (!ctx.bestList || g_st.attachedLists.contains(ctx.bestList)) return;
    if (SetWindowSubclass(ctx.bestList, FxListSubclassProc, kFxListSubclassId, 0)) {
        g_st.attachedLists[ctx.bestList] = FxBrowserDragState{hwnd, ctx.bestList, false, false, {}, {}};
    }
}

void DetachAllFxLists() {
    auto copy = g_st.attachedLists;
    g_st.attachedLists.clear();
    for (const auto& [lv, _] : copy) {
        if (lv && IsWindow(lv)) {
            RemoveWindowSubclass(lv, FxListSubclassProc, kFxListSubclassId);
        }
    }
}

class AuxSendWorkflowMod final : public IMod {
public:
    const char* Id() const noexcept override { return "aux-send-workflow"; }
    const char* DisplayName() const noexcept override { return "一步建立 Aux 发送轨"; }
    ModDomain Domain() const noexcept override { return ModDomain::Mixing; }
    int Priority() const noexcept override { return 34; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        int actions = 0;

        if (CommandRegistry::Register(
                Domain(),
                "RMF_AUX_SEND_MENU",
                "RMF：新建 Aux 发送轨...",
                []() { ShowQuickAuxSendMenu(); },
                "🔀  新建 Aux 发送轨...",
                "🎚️  轨道检查器",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                Domain(),
                "RMF_AUX_SEND_REAVERBATE",
                "RMF：一步新建 Aux · ReaVerbate",
                []() { CreateAuxForSources(ResolveSourceTracks(), "ReaVerbate"); },
                "🌊  Aux · ReaVerbate",
                "🎚️  轨道检查器",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                Domain(),
                "RMF_AUX_SEND_READELAY",
                "RMF：一步新建 Aux · ReaDelay",
                []() { CreateAuxForSources(ResolveSourceTracks(), "ReaDelay"); },
                "🔁  Aux · ReaDelay",
                "🎚️  轨道检查器",
                0) > 0) {
            ++actions;
        }

        ReaperBridge::AddContextGroup("Track control panel context", "🎚️  轨道检查器");
        ReaperBridge::AddContextGroup("Mixer context", "🎚️  轨道检查器");

        g_st.menuEventToken = EventBus::Subscribe("aux_send.show_quick_menu", [](const EventPayload& ev) {
            if (!g_st.enabled.load(std::memory_order_acquire)) return;
            POINT pt{};
            const int x = ev.GetInt("x", -100000);
            const int y = ev.GetInt("y", -100000);
            if (x > -90000 && y > -90000) {
                pt = {x, y};
                ShowQuickAuxSendMenu(nullptr, &pt);
            } else {
                ShowQuickAuxSendMenu(nullptr, nullptr);
            }
        });

        g_st.dlgToken = Win32DialogObserver::Subscribe([](const WindowEvent& ev) {
            if (!g_st.enabled.load(std::memory_order_acquire)) return;
            if (ev.kind == WindowEventKind::Shown || ev.kind == WindowEventKind::Activated) {
                InspectFxBrowserWindow(ev.hwnd);
            }
        });
        Win32DialogObserver::ScanVisibleWindows();

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Aux Send workflow + native FX Browser Alt+Drag interception active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.enabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                DetachAllFxLists();
            } else {
                Win32DialogObserver::ScanVisibleWindows();
            }
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (g_st.menuEventToken != 0) {
            EventBus::Unsubscribe(g_st.menuEventToken);
            g_st.menuEventToken = 0;
        }
        if (g_st.dlgToken != 0) {
            Win32DialogObserver::Unsubscribe(g_st.dlgToken);
            g_st.dlgToken = 0;
        }
        DetachAllFxLists();
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::AuxSendWorkflowMod)
