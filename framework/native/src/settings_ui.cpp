#include "rmf/settings_ui.h"
#include "rmf/diagnostics.h"
#include "rmf/reaper_bridge.h"
#include "rmf/state_store.h"

#include <algorithm>
#include <cmath>
#include <dwmapi.h>
#include <mutex>
#include <vector>

namespace rmf {
namespace {

constexpr wchar_t kSettingsWndClass[] = L"RMF_SettingsDialogClass";
constexpr int kCtrlMasterCheck = 1001;
constexpr int kCtrlModCheckBase = 1100;
constexpr int kCtrlModActionBase = 1200;
constexpr int kCtrlBtnClose = 1099;

std::mutex g_uiMutex;
std::vector<SettingsSection> g_sections;
HWND g_settingsHwnd = nullptr;
HFONT g_uiFont = nullptr;
HFONT g_boldFont = nullptr;
HBRUSH g_bgBrush = nullptr;
int g_dividerY = 0;
int g_footerDividerY = 0;

using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
void ApplyNativeDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept {
    if (!h) return;
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) {
        fn(h, themeName, nullptr);
    }
}

double GetWindowDpiScale(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 96 && dpi <= 384) return static_cast<double>(dpi) / 96.0;
    }
    return 1.0;
}

HICON ResolveReaperAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) {
            return ic;
        }
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) {
            return ic;
        }
    }
    if (HMODULE exeMod = GetModuleHandleW(nullptr)) {
        const int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        const int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        for (WORD id : {static_cast<WORD>(101), static_cast<WORD>(100), static_cast<WORD>(1)}) {
            if (auto ic = static_cast<HICON>(LoadImageW(exeMod, MAKEINTRESOURCEW(id), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR))) {
                return ic;
            }
        }
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

std::string ModEnabledKey(const std::string& modId) {
    std::string key = "mod_";
    for (char c : modId) {
        key.push_back(c == '-' ? '_' : c);
    }
    key += "_enabled";
    return key;
}

std::wstring CompactStatusLabel(const std::string& modId) {
    for (const auto& rec : Diagnostics::SnapshotHealth()) {
        if (rec.modId == modId) {
            switch (rec.status) {
            case ModHealthStatus::Active: return L"运行中";
            case ModHealthStatus::Degraded: return L"已降级";
            case ModHealthStatus::Disabled: return L"已停用";
            case ModHealthStatus::Failed: return L"异常";
            default: return L"就绪";
            }
        }
    }
    return L"就绪";
}

void ReleaseGdiResources() noexcept {
    if (g_uiFont) { DeleteObject(g_uiFont); g_uiFont = nullptr; }
    if (g_boldFont) { DeleteObject(g_boldFont); g_boldFont = nullptr; }
    if (g_bgBrush) { DeleteObject(g_bgBrush); g_bgBrush = nullptr; }
}

void EnsureFontsAndBrushes(double dpi) {
    ReleaseGdiResources();
    const int fontPx = static_cast<int>(std::lround(13.0 * dpi));
    g_uiFont = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_boldFont = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                             DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_bgBrush = CreateSolidBrush(RGB(40, 41, 44));
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, RGB(224, 226, 232));
        SetBkColor(hdc, RGB(40, 41, 44));
        return reinterpret_cast<LRESULT>(g_bgBrush);
    }
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_bgBrush);
        return 1;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps = {};
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_bgBrush);
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 62, 68));
        HGDIOBJ oldPen = SelectObject(hdc, pen);
        if (g_dividerY > 0) {
            MoveToEx(hdc, 14, g_dividerY, nullptr);
            LineTo(hdc, rc.right - 14, g_dividerY);
        }
        if (g_footerDividerY > 0) {
            MoveToEx(hdc, 14, g_footerDividerY, nullptr);
            LineTo(hdc, rc.right - 14, g_footerDividerY);
        }
        SelectObject(hdc, oldPen);
        DeleteObject(pen);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wParam);
        const int code = HIWORD(wParam);
        if (id == kCtrlBtnClose && code == BN_CLICKED) {
            DestroyWindow(hwnd);
            return 0;
        }
        if (id == kCtrlMasterCheck && code == BN_CLICKED) {
            const bool checked = (SendDlgItemMessageW(hwnd, kCtrlMasterCheck, BM_GETCHECK, 0, 0) == BST_CHECKED);
            StateStore::SetBool("rmf_master_enabled", checked, true);
            StateStore::NotifyListeners();
            return 0;
        }
        if (id >= kCtrlModCheckBase && id < kCtrlModActionBase && code == BN_CLICKED) {
            const size_t idx = static_cast<size_t>(id - kCtrlModCheckBase);
            std::string modId;
            {
                std::lock_guard<std::mutex> lock(g_uiMutex);
                if (idx < g_sections.size()) {
                    modId = g_sections[idx].modId;
                }
            }
            if (!modId.empty()) {
                const bool checked = (SendDlgItemMessageW(hwnd, id, BM_GETCHECK, 0, 0) == BST_CHECKED);
                StateStore::SetBool(ModEnabledKey(modId), checked, true);
                StateStore::NotifyListeners();
            }
            return 0;
        }
        if (id >= kCtrlModActionBase && id < kCtrlModActionBase + 64 && code == BN_CLICKED) {
            const size_t idx = static_cast<size_t>(id - kCtrlModActionBase);
            std::function<void()> fn;
            {
                std::lock_guard<std::mutex> lock(g_uiMutex);
                if (idx < g_sections.size()) {
                    fn = g_sections[idx].onQuickAction;
                }
            }
            if (fn) {
                fn();
            }
            return 0;
        }
        break;
    }
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_DESTROY:
        ReleaseGdiResources();
        g_settingsHwnd = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void PopulateControls(HWND hwnd) {
    const double dpi = GetWindowDpiScale(hwnd);
    auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

    EnsureFontsAndBrushes(dpi);

    std::vector<SettingsSection> copy;
    {
        std::lock_guard<std::mutex> lock(g_uiMutex);
        copy = g_sections;
    }

    MONITORINFO monitor{sizeof(MONITORINFO)};
    GetMonitorInfoW(MonitorFromWindow(ReaperBridge::MainHwnd(), MONITOR_DEFAULTTONEAREST), &monitor);
    const int available = monitor.rcWork.bottom - monitor.rcWork.top;
    const bool twoColumns = sc(160 + int(copy.size()) * 32) > available &&
                            monitor.rcWork.right - monitor.rcWork.left >= sc(890);
    const int rows = (int(copy.size()) + int(twoColumns)) / (twoColumns ? 2 : 1);
    const int colW = sc(440);
    const int clientW = twoColumns ? 2 * colW : colW;
    const int pad = sc(16);
    int y = sc(14);

    auto mk = [&](const wchar_t* cls, const wchar_t* text, DWORD style, int x, int cy, int w, int h, int id, bool bold) -> HWND {
        HWND ctrl = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style,
                                    x, cy, w, h, hwnd,
                                    id ? reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)) : nullptr,
                                    ReaperBridge::SelfInstance(), nullptr);
        if (ctrl) {
            SendMessageW(ctrl, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_boldFont : g_uiFont), TRUE);
            ApplyNativeDarkTheme(ctrl, L"DarkMode_Explorer");
        }
        return ctrl;
    };

    HWND masterChk = mk(L"BUTTON", L"启用 ReaperModFramework", BS_AUTOCHECKBOX | WS_TABSTOP,
                        pad, y, clientW - pad * 2, sc(24), kCtrlMasterCheck, true);
    SendMessageW(masterChk, BM_SETCHECK, StateStore::GetBool("rmf_master_enabled", true) ? BST_CHECKED : BST_UNCHECKED, 0);
    y += sc(32);

    g_dividerY = y;
    y += sc(12);

    const int btnW = sc(96);
    const int statusW = sc(56);
    const int rowH = sc(32);
    const int top = y;

    for (size_t i = 0; i < copy.size(); ++i) {
        const auto& sec = copy[i];
        std::wstring chkText = ReaperBridge::Utf8ToWide(sec.title);
        const int left = int(i) / rows * colW;
        y = top + int(i) % rows * rowH;
        const int chkW = colW - pad * 2 - btnW - statusW - sc(16);
        HWND chk = mk(L"BUTTON", chkText.c_str(), BS_AUTOCHECKBOX | WS_TABSTOP,
                      left + pad, y + sc(3), chkW, sc(22), kCtrlModCheckBase + static_cast<int>(i), false);
        SendMessageW(chk, BM_SETCHECK,
                     StateStore::GetBool(ModEnabledKey(sec.modId), true) ? BST_CHECKED : BST_UNCHECKED, 0);

        const std::wstring stText = CompactStatusLabel(sec.modId);
        mk(L"STATIC", stText.c_str(), SS_RIGHT | SS_CENTERIMAGE,
           left + pad + chkW + sc(6), y + sc(3), statusW, sc(22), 0, false);

        if (sec.onQuickAction && !sec.quickActionLabel.empty()) {
            std::wstring btnText = ReaperBridge::Utf8ToWide(sec.quickActionLabel);
            mk(L"BUTTON", btnText.c_str(), BS_PUSHBUTTON | WS_TABSTOP,
               left + colW - pad - btnW, y, btnW, sc(26), kCtrlModActionBase + static_cast<int>(i), false);
        }
    }

    y = top + rows * rowH + sc(6);
    g_footerDividerY = y;
    y += sc(12);

    mk(L"BUTTON", L"关闭", BS_DEFPUSHBUTTON | WS_TABSTOP,
       clientW - pad - sc(84), y, sc(84), sc(28), kCtrlBtnClose, false);

    RECT rc = {0, 0, clientW, y + sc(42)};
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, 0);
    const int winW = rc.right - rc.left;
    const int winH = rc.bottom - rc.top;

    HWND parent = ReaperBridge::MainHwnd();
    RECT prc = {};
    if (parent && GetWindowRect(parent, &prc)) {
        const int px = prc.left + (prc.right - prc.left - winW) / 2;
        const int py = prc.top + (prc.bottom - prc.top - winH) / 2;
        SetWindowPos(hwnd, nullptr, px, py, winW, winH, SWP_NOZORDER);
    } else {
        SetWindowPos(hwnd, nullptr, 0, 0, winW, winH, SWP_NOMOVE | SWP_NOZORDER);
    }
}

} // namespace

void SettingsUi::RegisterSection(SettingsSection section) {
    std::lock_guard<std::mutex> lock(g_uiMutex);
    for (auto& s : g_sections) {
        if (s.modId == section.modId) {
            s = std::move(section);
            return;
        }
    }
    g_sections.push_back(std::move(section));
}

void SettingsUi::ClearSections() {
    std::lock_guard<std::mutex> lock(g_uiMutex);
    g_sections.clear();
}

void SettingsUi::ShowDialog() {
    if (g_settingsHwnd && IsWindow(g_settingsHwnd)) {
        ShowWindow(g_settingsHwnd, SW_SHOW);
        SetForegroundWindow(g_settingsHwnd);
        return;
    }

    HICON iconBig = ResolveReaperAppIcon(false);
    HICON iconSmall = ResolveReaperAppIcon(true);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = iconBig;
    wc.hIconSm = iconSmall;
    wc.lpszClassName = kSettingsWndClass;
    RegisterClassExW(&wc);

    HWND parent = ReaperBridge::MainHwnd();
    g_settingsHwnd = CreateWindowExW(
        0,
        kSettingsWndClass,
        L"ReaperModFramework",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 440, 320,
        parent,
        nullptr,
        ReaperBridge::SelfInstance(),
        nullptr);

    if (g_settingsHwnd) {
        if (iconBig) SendMessageW(g_settingsHwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig));
        if (iconSmall) SendMessageW(g_settingsHwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall));
        BOOL dark = TRUE;
        DwmSetWindowAttribute(g_settingsHwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
        COLORREF captionCol = RGB(34, 34, 36);
        COLORREF textCol = RGB(230, 232, 236);
        COLORREF borderCol = RGB(66, 68, 74);
        DwmSetWindowAttribute(g_settingsHwnd, 35 /*DWMWA_CAPTION_COLOR*/, &captionCol, sizeof(captionCol));
        DwmSetWindowAttribute(g_settingsHwnd, 36 /*DWMWA_TEXT_COLOR*/, &textCol, sizeof(textCol));
        DwmSetWindowAttribute(g_settingsHwnd, 34 /*DWMWA_BORDER_COLOR*/, &borderCol, sizeof(borderCol));
        PopulateControls(g_settingsHwnd);
        ShowWindow(g_settingsHwnd, SW_SHOW);
        UpdateWindow(g_settingsHwnd);
    }
}

void SettingsUi::CloseDialog() {
    if (g_settingsHwnd && IsWindow(g_settingsHwnd)) {
        DestroyWindow(g_settingsHwnd);
        g_settingsHwnd = nullptr;
    }
    ReleaseGdiResources();
}

} // namespace rmf
