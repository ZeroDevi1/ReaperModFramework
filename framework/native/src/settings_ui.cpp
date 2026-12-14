#include "rmf/settings_ui.h"
#include "rmf/diagnostics.h"
#include "rmf/reaper_bridge.h"
#include "rmf/state_store.h"

#include <dwmapi.h>
#include <mutex>
#include <sstream>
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
HBRUSH g_cardBrush = nullptr;

std::string ModEnabledKey(const std::string& modId) {
    std::string key = "mod_";
    for (char c : modId) {
        key.push_back(c == '-' ? '_' : c);
    }
    key += "_enabled";
    return key;
}

std::string HealthSummaryFor(const std::string& modId) {
    for (const auto& rec : Diagnostics::SnapshotHealth()) {
        if (rec.modId == modId) {
            std::ostringstream oss;
            oss << "[" << Diagnostics::StatusToString(rec.status) << "]";
            if (!rec.detail.empty()) {
                oss << " " << rec.detail;
            }
            return oss.str();
        }
    }
    return "[Registered]";
}

void EnsureFontsAndBrushes() {
    if (!g_uiFont) {
        g_uiFont = CreateFontW(-14, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    if (!g_boldFont) {
        g_boldFont = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                 DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                 CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    if (!g_bgBrush) {
        g_bgBrush = CreateSolidBrush(RGB(34, 36, 40));
    }
    if (!g_cardBrush) {
        g_cardBrush = CreateSolidBrush(RGB(44, 47, 53));
    }
}

LRESULT CALLBACK SettingsWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_CTLCOLORSTATIC:
    case WM_CTLCOLORBTN: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        SetTextColor(hdc, RGB(230, 234, 240));
        SetBkColor(hdc, RGB(34, 36, 40));
        return reinterpret_cast<LRESULT>(g_bgBrush);
    }
    case WM_ERASEBKGND: {
        HDC hdc = reinterpret_cast<HDC>(wParam);
        RECT rc = {};
        GetClientRect(hwnd, &rc);
        FillRect(hdc, &rc, g_bgBrush);
        return 1;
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
        g_settingsHwnd = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void PopulateControls(HWND hwnd) {
    EnsureFontsAndBrushes();

    int y = 16;
    HWND title = CreateWindowExW(0, L"STATIC",
                                 L"Reaper Mod Framework  ·  模块管理与状态诊断",
                                 WS_CHILD | WS_VISIBLE,
                                 18, y, 520, 24, hwnd, nullptr, ReaperBridge::SelfInstance(), nullptr);
    SendMessageW(title, WM_SETFONT, reinterpret_cast<WPARAM>(g_boldFont), TRUE);
    y += 30;

    std::wstring verLine = L"REAPER " + ReaperBridge::Utf8ToWide(ReaperBridge::ReaperVersion()) +
                           L"  |  配置: " + StateStore::GetConfigPath();
    HWND sub = CreateWindowExW(0, L"STATIC", verLine.c_str(), WS_CHILD | WS_VISIBLE,
                               18, y, 540, 20, hwnd, nullptr, ReaperBridge::SelfInstance(), nullptr);
    SendMessageW(sub, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
    y += 28;

    HWND masterChk = CreateWindowExW(0, L"BUTTON", L"启用 ReaperModFramework 总开关（关闭后全部 Mod 立即静默）",
                                     WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                     18, y, 500, 22, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlMasterCheck)),
                                     ReaperBridge::SelfInstance(), nullptr);
    SendMessageW(masterChk, WM_SETFONT, reinterpret_cast<WPARAM>(g_boldFont), TRUE);
    SendMessageW(masterChk, BM_SETCHECK, StateStore::GetBool("rmf_master_enabled", true) ? BST_CHECKED : BST_UNCHECKED, 0);
    y += 34;

    std::vector<SettingsSection> copy;
    {
        std::lock_guard<std::mutex> lock(g_uiMutex);
        copy = g_sections;
    }

    for (size_t i = 0; i < copy.size(); ++i) {
        const auto& sec = copy[i];
        std::wstring chkText = ReaperBridge::Utf8ToWide(sec.title + " (" + sec.modId + ")");
        HWND chk = CreateWindowExW(0, L"BUTTON", chkText.c_str(),
                                   WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                   22, y, 360, 22, hwnd,
                                   reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlModCheckBase + static_cast<int>(i))),
                                   ReaperBridge::SelfInstance(), nullptr);
        SendMessageW(chk, WM_SETFONT, reinterpret_cast<WPARAM>(g_boldFont), TRUE);
        SendMessageW(chk, BM_SETCHECK,
                     StateStore::GetBool(ModEnabledKey(sec.modId), true) ? BST_CHECKED : BST_UNCHECKED, 0);

        if (sec.onQuickAction && !sec.quickActionLabel.empty()) {
            std::wstring btnText = ReaperBridge::Utf8ToWide(sec.quickActionLabel);
            HWND btn = CreateWindowExW(0, L"BUTTON", btnText.c_str(),
                                       WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                       400, y - 2, 156, 26, hwnd,
                                       reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlModActionBase + static_cast<int>(i))),
                                       ReaperBridge::SelfInstance(), nullptr);
            SendMessageW(btn, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
        }
        y += 24;

        std::wstring descText = ReaperBridge::Utf8ToWide(sec.description + "\n状态: " + HealthSummaryFor(sec.modId));
        HWND desc = CreateWindowExW(0, L"STATIC", descText.c_str(),
                                    WS_CHILD | WS_VISIBLE,
                                    40, y, 516, 40, hwnd, nullptr, ReaperBridge::SelfInstance(), nullptr);
        SendMessageW(desc, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);
        y += 48;
    }

    HWND closeBtn = CreateWindowExW(0, L"BUTTON", L"关闭",
                                    WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                    466, y + 6, 90, 28, hwnd,
                                    reinterpret_cast<HMENU>(static_cast<INT_PTR>(kCtrlBtnClose)),
                                    ReaperBridge::SelfInstance(), nullptr);
    SendMessageW(closeBtn, WM_SETFONT, reinterpret_cast<WPARAM>(g_uiFont), TRUE);

    RECT rc = {0, 0, 580, y + 48};
    AdjustWindowRectEx(&rc, WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU, FALSE, WS_EX_TOOLWINDOW);
    SetWindowPos(hwnd, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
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

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = SettingsWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kSettingsWndClass;
    RegisterClassExW(&wc);

    HWND parent = ReaperBridge::MainHwnd();
    RECT prc = {};
    if (parent) GetWindowRect(parent, &prc);
    const int x = parent ? (prc.left + (prc.right - prc.left - 580) / 2) : CW_USEDEFAULT;
    const int y = parent ? (prc.top + (prc.bottom - prc.top - 420) / 2) : CW_USEDEFAULT;

    g_settingsHwnd = CreateWindowExW(
        WS_EX_TOOLWINDOW,
        kSettingsWndClass,
        L"Reaper Mod Framework 设置",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_VISIBLE,
        x, y, 580, 420,
        parent,
        nullptr,
        ReaperBridge::SelfInstance(),
        nullptr);

    if (g_settingsHwnd) {
        BOOL dark = TRUE;
        DwmSetWindowAttribute(g_settingsHwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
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
    if (g_uiFont) { DeleteObject(g_uiFont); g_uiFont = nullptr; }
    if (g_boldFont) { DeleteObject(g_boldFont); g_boldFont = nullptr; }
    if (g_bgBrush) { DeleteObject(g_bgBrush); g_bgBrush = nullptr; }
    if (g_cardBrush) { DeleteObject(g_cardBrush); g_cardBrush = nullptr; }
}

} // namespace rmf
