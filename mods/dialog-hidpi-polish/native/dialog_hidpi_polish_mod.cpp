#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rmf::mods {
namespace {

constexpr wchar_t kPropScaledPct[] = L"RMF_HIDPI_SCALED_PCT";

std::atomic<bool> g_modEnabled{true};
std::atomic<int> g_scalePct{120}; // 默认 120%（可选 100 / 115 / 120 / 130 / 140）

std::mutex g_hidpiMutex;
std::unordered_set<HWND> g_trackedDialogs;
std::unordered_map<int, HFONT> g_fontCache;

UINT GetWindowDpi(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd) {
        const UINT d = fn(hwnd);
        if (d >= 72 && d <= 480) return d;
    }
    return 96;
}

HFONT GetOrCreateClearFont(int heightPx, int weight) {
    heightPx = std::clamp(heightPx, 11, 36);
    const int key = (heightPx << 16) | (weight & 0xFFFF);
    std::lock_guard<std::mutex> lock(g_hidpiMutex);
    auto it = g_fontCache.find(key);
    if (it != g_fontCache.end()) return it->second;

    LOGFONTW lf{};
    lf.lfHeight = -heightPx;
    lf.lfWeight = weight;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    wcscpy_s(lf.lfFaceName, L"Microsoft YaHei UI");
    HFONT hf = CreateFontIndirectW(&lf);
    if (hf) {
        g_fontCache.emplace(key, hf);
    }
    return hf;
}

void ReleaseAllFonts() {
    std::lock_guard<std::mutex> lock(g_hidpiMutex);
    for (auto& [_, hf] : g_fontCache) {
        if (hf) DeleteObject(hf);
    }
    g_fontCache.clear();
}

bool IsClassicWin32Dialog(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    const std::wstring cls = ReaperBridge::GetWindowClassWStr(hwnd);
    return cls == L"#32770";
}

bool IsNativeMessageOrTaskDialog(HWND hwnd) {
    int totalChildren = 0;
    int btnCount = 0;
    bool hasMsgText = false;
    bool onlyStaticAndStdButtons = true;

    for (HWND child = GetWindow(hwnd, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        ++totalChildren;
        const std::wstring cls = ReaperBridge::GetWindowClassWStr(child);
        // Windows Vista+ TaskDialog / 现代文件对话框（原生 Per-Monitor V2 高 DPI）
        if (cls == L"DirectUIHWND" || cls == L"DUIViewWndClassName") {
            return true;
        }
        if (cls == L"Static") {
            const int id = GetDlgCtrlID(child);
            if (id == 65535 || id == -1) hasMsgText = true;
            continue;
        }
        if (cls == L"Button") {
            const int id = GetDlgCtrlID(child);
            const LONG_PTR style = GetWindowLongPtrW(child, GWL_STYLE);
            const LONG_PTR btnType = style & BS_TYPEMASK;
            const bool isPush = (btnType == BS_PUSHBUTTON || btnType == BS_DEFPUSHBUTTON);
            if (isPush && id >= IDOK && id <= IDCONTINUE) {
                ++btnCount;
                continue;
            }
        }
        onlyStaticAndStdButtons = false;
    }

    // 标准 Win32 MessageBoxW（user32!MB_DlgProc 自带高 DPI，且底部灰条按原始模板尺寸自绘）
    return totalChildren > 0 && onlyStaticAndStdButtons && hasMsgText && btnCount >= 1 && btnCount <= 4;
}

bool ShouldSkipDialog(HWND hwnd) {
    if (!IsClassicWin32Dialog(hwnd)) return true;
    // 跳过极小工具提示类或未知非 REAPER 进程窗口
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return true;

    const std::wstring title = ReaperBridge::GetWindowTextWStr(hwnd);
    // 跳过 VST / CLAP / FX 宿主包裹浮窗，避免干扰第三方插件 UI
    if (title.find(L"VST:") != std::wstring::npos ||
        title.find(L"VST3:") != std::wstring::npos ||
        title.find(L"CLAP:") != std::wstring::npos ||
        title.find(L"AU:") != std::wstring::npos ||
        title.find(L"JS:") != std::wstring::npos) {
        return true;
    }
    // 跳过 Windows 原生 MessageBox / TaskDialog，避免破坏系统自绘底部按钮区灰条
    if (IsNativeMessageOrTaskDialog(hwnd)) {
        return true;
    }
    return false;
}

int QueryBaseFontPx(HWND hwnd) {
    HFONT hf = reinterpret_cast<HFONT>(SendMessageW(hwnd, WM_GETFONT, 0, 0));
    if (hf) {
        LOGFONTW lf{};
        if (GetObjectW(hf, sizeof(lf), &lf) > 0 && lf.lfHeight != 0) {
            return std::abs(lf.lfHeight);
        }
    }
    const UINT dpi = GetWindowDpi(hwnd);
    return static_cast<int>(std::lround(12.0 * static_cast<double>(dpi) / 96.0));
}

bool IsTextScalableControl(const std::wstring& cls) {
    return cls == L"Static" || cls == L"Button" || cls == L"Edit" ||
           cls == L"ComboBox" || cls == L"ListBox" ||
           cls == L"SysTreeView32" || cls == L"SysListView32" ||
           cls == L"SysTabControl32" || cls == L"SysHeader32";
}

// 递归等比缩放单个 #32770（顶层对话框或动态嵌套子页），使用窗口属性防重复放大
void ScaleDialogTreeOnce(HWND dlg, double factor, bool isTopLevel) {
    if (!dlg || !IsWindow(dlg)) return;
    if (factor <= 1.02) return;

    const int targetPct = static_cast<int>(std::lround(factor * 100.0));
    const auto already = reinterpret_cast<INT_PTR>(GetPropW(dlg, kPropScaledPct));
    if (already >= targetPct) return;
    SetPropW(dlg, kPropScaledPct, reinterpret_cast<HANDLE>(static_cast<INT_PTR>(targetPct)));

    const int basePx = QueryBaseFontPx(dlg);
    const int nextPx = static_cast<int>(std::lround(static_cast<double>(basePx) * factor));
    HFONT scaledFont = GetOrCreateClearFont(nextPx, FW_NORMAL);

    // 0. 在调整顶层窗口前先记录直接子控件原始几何，用于识别哪些控件已被宿主 WM_SIZE 自动锚定
    struct ChildSnapshot {
        HWND hwnd = nullptr;
        RECT origRc{};
    };
    std::vector<ChildSnapshot> children;
    for (HWND child = GetWindow(dlg, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
        RECT rc{};
        GetWindowRect(child, &rc);
        MapWindowPoints(HWND_DESKTOP, dlg, reinterpret_cast<LPPOINT>(&rc), 2);
        children.push_back({child, rc});
    }

    // 1. 缩放顶层弹窗外框（受限于当前显示器工作区 90%）
    if (isTopLevel) {
        RECT winRc{};
        RECT cliRc{};
        GetWindowRect(dlg, &winRc);
        GetClientRect(dlg, &cliRc);
        const int curW = winRc.right - winRc.left;
        const int curH = winRc.bottom - winRc.top;
        const int ncW = curW - (cliRc.right - cliRc.left);
        const int ncH = curH - (cliRc.bottom - cliRc.top);

        int newW = static_cast<int>(std::lround((cliRc.right - cliRc.left) * factor)) + ncW;
        int newH = static_cast<int>(std::lround((cliRc.bottom - cliRc.top) * factor)) + ncH;

        HMONITOR mon = MonitorFromWindow(dlg, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(mon, &mi)) {
            const int maxW = static_cast<int>((mi.rcWork.right - mi.rcWork.left) * 0.90);
            const int maxH = static_cast<int>((mi.rcWork.bottom - mi.rcWork.top) * 0.90);
            newW = (std::min)(newW, maxW);
            newH = (std::min)(newH, maxH);
            const int cx = (winRc.left + winRc.right) / 2;
            const int cy = (winRc.top + winRc.bottom) / 2;
            const int nx = std::clamp(cx - newW / 2, static_cast<int>(mi.rcWork.left), static_cast<int>(mi.rcWork.right) - newW);
            const int ny = std::clamp(cy - newH / 2, static_cast<int>(mi.rcWork.top), static_cast<int>(mi.rcWork.bottom) - newH);
            SetWindowPos(dlg, nullptr, nx, ny, newW, newH, SWP_NOZORDER | SWP_NOACTIVATE);
        } else {
            SetWindowPos(dlg, nullptr, 0, 0, newW, newH, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
        }
    }

    RECT cliAfter{};
    GetClientRect(dlg, &cliAfter);

    // 2. 仅对未随父窗 WM_SIZE 自动重排的固定模板控件执行等比缩放，避免底部锚定按钮被二次推出视野
    if (!children.empty()) {
        HDWP hdwp = BeginDeferWindowPos(static_cast<int>(children.size()));
        for (const auto& cs : children) {
            if (!IsWindow(cs.hwnd)) continue;
            RECT afterRc{};
            GetWindowRect(cs.hwnd, &afterRc);
            MapWindowPoints(HWND_DESKTOP, dlg, reinterpret_cast<LPPOINT>(&afterRc), 2);

            const bool movedByHost = isTopLevel && (
                std::abs(afterRc.left - cs.origRc.left) > 2 ||
                std::abs(afterRc.top - cs.origRc.top) > 2 ||
                std::abs((afterRc.right - afterRc.left) - (cs.origRc.right - cs.origRc.left)) > 2 ||
                std::abs((afterRc.bottom - afterRc.top) - (cs.origRc.bottom - cs.origRc.top)) > 2);

            if (movedByHost) {
                // 已被宿主 WM_SIZE 锚定：保留位置，仅确保控件尺寸不小于新字体可读高度且不出客户区
                const int curW = afterRc.right - afterRc.left;
                const int curH = afterRc.bottom - afterRc.top;
                const int minH = nextPx + 8;
                if (curH < minH && curH < 48) {
                    const int nh = minH;
                    const int ny = std::clamp(static_cast<int>(afterRc.top) - (nh - curH) / 2, 0, (std::max)(0, static_cast<int>(cliAfter.bottom) - nh - 2));
                    if (hdwp) hdwp = DeferWindowPos(hdwp, cs.hwnd, nullptr, afterRc.left, ny, curW, nh, SWP_NOZORDER | SWP_NOACTIVATE);
                    else SetWindowPos(cs.hwnd, nullptr, afterRc.left, ny, curW, nh, SWP_NOZORDER | SWP_NOACTIVATE);
                }
                continue;
            }

            const int nx = static_cast<int>(std::lround(cs.origRc.left * factor));
            const int ny = static_cast<int>(std::lround(cs.origRc.top * factor));
            const int nw = (std::max)(8, static_cast<int>(std::lround((cs.origRc.right - cs.origRc.left) * factor)));
            const int nh = (std::max)(8, static_cast<int>(std::lround((cs.origRc.bottom - cs.origRc.top) * factor)));

            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, cs.hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(cs.hwnd, nullptr, nx, ny, nw, nh, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
        if (hdwp) EndDeferWindowPos(hdwp);
    }

    // 3. 升级字体、树列表行高并递归处理动态嵌套子页（例如偏好设置右侧页面）
    for (const auto& cs : children) {
        HWND child = cs.hwnd;
        if (!IsWindow(child)) continue;
        const std::wstring cls = ReaperBridge::GetWindowClassWStr(child);
        if (cls == L"#32770") {
            ScaleDialogTreeOnce(child, factor, false);
            continue;
        }
        if (scaledFont && IsTextScalableControl(cls)) {
            SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(scaledFont), FALSE);
        }
        if (cls == L"SysTreeView32") {
            const int curH = static_cast<int>(SendMessageW(child, TVM_GETITEMHEIGHT, 0, 0));
            const int wantH = (std::max)(nextPx + 6, static_cast<int>(std::lround((curH > 0 ? curH : 16) * factor)));
            SendMessageW(child, TVM_SETITEMHEIGHT, static_cast<WPARAM>(wantH), 0);
        }
    }

    RedrawWindow(dlg, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

void ProcessTrackedDialogsSubpages() {
    if (!g_modEnabled.load(std::memory_order_acquire)) return;
    const int pct = g_scalePct.load(std::memory_order_acquire);
    if (pct <= 102) return;
    const double factor = static_cast<double>(pct) / 100.0;

    std::vector<HWND> active;
    {
        std::lock_guard<std::mutex> lock(g_hidpiMutex);
        for (auto it = g_trackedDialogs.begin(); it != g_trackedDialogs.end();) {
            if (!IsWindow(*it)) {
                it = g_trackedDialogs.erase(it);
            } else {
                active.push_back(*it);
                ++it;
            }
        }
    }

    // 轻量巡检偏好设置等容器内新切换出的嵌套子 #32770 页面
    for (HWND topDlg : active) {
        if (!IsWindowVisible(topDlg)) continue;
        for (HWND child = GetWindow(topDlg, GW_CHILD); child; child = GetWindow(child, GW_HWNDNEXT)) {
            if (!IsWindowVisible(child)) continue;
            if (IsClassicWin32Dialog(child)) {
                if (!GetPropW(child, kPropScaledPct)) {
                    // 子页在切换到新页面时是 REAPER 按原始 1.0 尺寸创建的，此时等比放大子页外框与内部控件
                    RECT rc{};
                    GetWindowRect(child, &rc);
                    MapWindowPoints(HWND_DESKTOP, topDlg, reinterpret_cast<LPPOINT>(&rc), 2);
                    const int nw = static_cast<int>(std::lround((rc.right - rc.left) * factor));
                    const int nh = static_cast<int>(std::lround((rc.bottom - rc.top) * factor));
                    // 保持子页贴在左侧分类树右侧
                    RECT topCli{};
                    GetClientRect(topDlg, &topCli);
                    const int nx = static_cast<int>(std::lround(rc.left * factor));
                    const int ny = static_cast<int>(std::lround(rc.top * factor));
                    const int clampedW = (std::min)(nw, (std::max)(80, static_cast<int>(topCli.right) - nx - 4));
                    const int clampedH = (std::min)(nh, (std::max)(80, static_cast<int>(topCli.bottom) - ny - 4));
                    SetWindowPos(child, nullptr, nx, ny, clampedW, clampedH, SWP_NOZORDER | SWP_NOACTIVATE);
                    ScaleDialogTreeOnce(child, factor, false);
                }
            }
        }
    }
}

void ApplyScaleToDialogIfEligible(HWND hwnd) {
    if (!g_modEnabled.load(std::memory_order_acquire)) return;
    const int pct = g_scalePct.load(std::memory_order_acquire);
    if (pct <= 102) return;
    if (ShouldSkipDialog(hwnd)) return;

    // 确认是顶层弹窗（子页由父窗处理）
    if (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) return;

    {
        std::lock_guard<std::mutex> lock(g_hidpiMutex);
        g_trackedDialogs.insert(hwnd);
    }

    const double factor = static_cast<double>(pct) / 100.0;
    ScaleDialogTreeOnce(hwnd, factor, true);
}

class DialogHiDpiPolishMod final : public IMod {
public:
    const char* Id() const noexcept override { return "dialog-hidpi-polish"; }
    const char* DisplayName() const noexcept override { return "原生弹窗高 DPI 清晰缩放"; }
    ModDomain Domain() const noexcept override { return ModDomain::NativeUi; }
    int Priority() const noexcept override { return 42; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;

        if (CommandRegistry::Register(
                Domain(),
                "RMF_HIDPI_CYCLE_SCALE",
                "RMF：切换弹窗高 DPI 缩放倍率（100% / 115% / 120% / 130% / 140%）",
                []() {
                    static constexpr int kSteps[5] = {100, 115, 120, 130, 140};
                    const int cur = g_scalePct.load(std::memory_order_acquire);
                    int next = 120;
                    for (int i = 0; i < 5; ++i) {
                        if (cur <= kSteps[i]) {
                            next = kSteps[(i + 1) % 5];
                            break;
                        }
                    }
                    StateStore::SetInt("dialog_hidpi_scale_pct", next, true);
                    StateStore::NotifyListeners();
                    EventBus::Publish("ui.dialog_scale_changed", {{"scale_pct", std::to_string(next)}});
                    if (ShowMessageBox) {
                        char msg[64]{};
                        std::snprintf(msg, sizeof(msg), "原生弹窗缩放倍率已设为 %d%%（新打开弹窗生效）", next);
                        ShowMessageBox(msg, "弹窗高 DPI 缩放", 0);
                    }
                },
                "🔍  切换弹窗缩放倍率",
                "📐  弹窗列宽",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_HIDPI_TOGGLE",
                "RMF：启用/关闭原生弹窗高 DPI 清晰缩放",
                []() {
                    const bool next = !StateStore::GetBool("mod_dialog_hidpi_polish_enabled", true);
                    StateStore::SetBool("mod_dialog_hidpi_polish_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🖥️  弹窗高 DPI 清晰缩放",
                "📐  弹窗列宽",
                0,
                []() -> int { return g_modEnabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        observerToken_ = Win32DialogObserver::Subscribe([](const WindowEvent& evt) {
            if (!g_modEnabled.load(std::memory_order_acquire)) return;
            if (evt.kind == WindowEventKind::Destroyed) {
                std::lock_guard<std::mutex> lock(g_hidpiMutex);
                g_trackedDialogs.erase(evt.hwnd);
                return;
            }
            if (!evt.isDialog) return;
            HWND target = evt.hwnd;
            ReaperBridge::PostUiTask([target]() {
                if (IsWindow(target) && IsWindowVisible(target)) {
                    ApplyScaleToDialogIfEligible(target);
                }
            });
        });

        timerToken_ = ReaperBridge::AddTimerCallback(ProcessTrackedDialogsSubpages);

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "弹窗高 DPI 清晰缩放",
            "",
            []() {
                if (int cmd = CommandRegistry::LookupCommandId("RMF_HIDPI_CYCLE_SCALE"); cmd > 0 && Main_OnCommandEx) {
                    Main_OnCommandEx(cmd, 0, nullptr);
                }
            },
            "切换倍率",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Win32 #32770 HiDPI proportional scaler + Preferences subpage tracker active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_modEnabled.store(IsEnabledInState(state), std::memory_order_release);
        g_scalePct.store(state.GetInt("dialog_hidpi_scale_pct", 100, 160, 120), std::memory_order_release);
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (observerToken_) {
            Win32DialogObserver::Unsubscribe(observerToken_);
            observerToken_ = 0;
        }
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        {
            std::lock_guard<std::mutex> lock(g_hidpiMutex);
            g_trackedDialogs.clear();
        }
        ReleaseAllFonts();
    }

private:
    Win32DialogObserver::Token observerToken_ = 0;
    uint64_t timerToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::DialogHiDpiPolishMod)
