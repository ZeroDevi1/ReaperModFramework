#include "rmf/dialog_observer.h"
#include "rmf/diagnostics.h"
#include "rmf/reaper_bridge.h"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <memory>
#include <mutex>
#include <unordered_set>
#include <vector>

namespace rmf {
namespace {

struct ObserverSub {
    Win32DialogObserver::Token token = 0;
    Win32DialogObserver::Callback cb;
};

std::mutex g_obsMutex;
std::vector<ObserverSub> g_subs;
struct VisibilitySub {
    Win32DialogObserver::Token token;
    Win32DialogObserver::VisibilityCallback cb;
};
using VisibilityList = std::vector<VisibilitySub>;
auto g_visibilitySubs = std::make_shared<VisibilityList>();
std::atomic<uint64_t> g_nextObsToken{1};
std::atomic<bool> g_running{false};
HHOOK g_cbtHook = nullptr;
HWINEVENTHOOK g_winEventHook = nullptr;
DWORD g_targetPid = 0;
DWORD g_mainTid = 0;

BOOL CALLBACK FindListViewChildProc(HWND child, LPARAM lParam) {
    wchar_t cls[64] = {};
    if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0) {
        if (_wcsicmp(cls, WC_LISTVIEWW) == 0 || _wcsicmp(cls, L"SysListView32") == 0) {
            *reinterpret_cast<bool*>(lParam) = true;
            return FALSE;
        }
    }
    return TRUE;
}

bool IsInterestingDialogOrTableWindow(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return false;
    // 主窗口本身永不视为表格弹窗，避免启动期对主界面数百个子控件执行 O(N^2) 递归扫描
    if (hwnd == ReaperBridge::MainHwnd()) return false;

    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != g_targetPid) return false;

    wchar_t cls[64] = {};
    if (GetClassNameW(hwnd, cls, static_cast<int>(std::size(cls))) <= 0) {
        return false;
    }
    if (_wcsicmp(cls, L"#32770") == 0) {
        return true;
    }

    // 过滤普通子控件与工具栏/视图，避免启动画面与主窗口初始化期间产生海量无效 EnumChildWindows
    const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    if ((style & WS_CHILD) != 0) {
        return false;
    }
    if (_wcsicmp(cls, L"Button") == 0 || _wcsicmp(cls, L"Static") == 0 ||
        _wcsicmp(cls, L"Edit") == 0 || _wcsicmp(cls, L"ScrollBar") == 0 ||
        _wcsicmp(cls, L"ComboBox") == 0 || _wcsicmp(cls, L"ToolbarWindow32") == 0 ||
        _wcsicmp(cls, L"msctls_statusbar32") == 0 || _wcsicmp(cls, L"tooltips_class32") == 0 ||
        _wcsicmp(cls, L"REAPERmidiview") == 0 || _wcsicmp(cls, L"REAPERpianoview") == 0 ||
        _wcsicmp(cls, L"REAPERTrackListWindow") == 0 || _wcsicmp(cls, L"REAPERTimeDisplay") == 0) {
        return false;
    }

    // 顶层 REAPER 可停靠/工具窗口（如 Track Manager、Project Bay、Actions 等）仅检查是否含 SysListView32
    bool hasListView = false;
    EnumChildWindows(hwnd, FindListViewChildProc, reinterpret_cast<LPARAM>(&hasListView));
    return hasListView;
}

void DispatchEvent(HWND hwnd, WindowEventKind kind) {
    if (!g_running.load(std::memory_order_acquire) || !hwnd) {
        return;
    }
    if (kind == WindowEventKind::Destroyed) {
        // 销毁事件仅针对顶层窗口或 #32770 弹窗派发，跳过普通子控件以降低热路径锁争用
        const LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
        if ((style & WS_CHILD) != 0) {
            wchar_t cls[32] = {};
            if (GetClassNameW(hwnd, cls, 32) <= 0 || _wcsicmp(cls, L"#32770") != 0) {
                return;
            }
        }
    }
    bool isDlg = (kind == WindowEventKind::Destroyed) ? true : IsInterestingDialogOrTableWindow(hwnd);
    if (!isDlg && kind != WindowEventKind::Destroyed) {
        return;
    }
    WindowEvent evt{hwnd, kind, isDlg};

    std::vector<Win32DialogObserver::Callback> callbacks;
    {
        std::lock_guard<std::mutex> lock(g_obsMutex);
        callbacks.reserve(g_subs.size());
        for (const auto& s : g_subs) {
            callbacks.push_back(s.cb);
        }
    }
    for (const auto& cb : callbacks) {
        if (cb) {
            cb(evt);
        }
    }
}

void DispatchVisibility(HWND hwnd, WindowEventKind kind) {
    wchar_t cls[128]{};
    if (!GetClassNameW(hwnd, cls, 128)) return;
    // 批量恢复工作区时复用订阅列表，允许在回调内取消订阅。
    std::shared_ptr<const VisibilityList> subs;
    {
        std::lock_guard<std::mutex> lock(g_obsMutex);
        subs = g_visibilitySubs;
    }
    for (const auto& sub : *subs) sub.cb(hwnd, cls, kind);
}

LRESULT CALLBACK CbtHookProc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode >= 0 && g_running.load(std::memory_order_acquire)) {
        HWND hwnd = reinterpret_cast<HWND>(wParam);
        if (nCode == HCBT_CREATEWND && hwnd && !g_winEventHook) {
            DispatchVisibility(hwnd, WindowEventKind::Created);
        } else if (nCode == HCBT_ACTIVATE && hwnd) {
            DispatchEvent(hwnd, WindowEventKind::Activated);
        } else if (nCode == HCBT_DESTROYWND && hwnd) {
            DispatchEvent(hwnd, WindowEventKind::Destroyed);
        }
    }
    return CallNextHookEx(g_cbtHook, nCode, wParam, lParam);
}

void CALLBACK WinEventProc(
    HWINEVENTHOOK,
    DWORD event,
    HWND hwnd,
    LONG idObject,
    LONG idChild,
    DWORD,
    DWORD) {
    if (!g_running.load(std::memory_order_acquire)) return;
    if (idObject != OBJID_WINDOW || idChild != CHILDID_SELF || !hwnd) return;

    if (event == EVENT_OBJECT_CREATE) {
        DispatchVisibility(hwnd, WindowEventKind::Created);
    } else if (event == EVENT_OBJECT_HIDE) {
        DispatchVisibility(hwnd, WindowEventKind::Hidden);
    } else if (event == EVENT_OBJECT_SHOW) {
        DispatchVisibility(hwnd, WindowEventKind::Shown);
        DispatchEvent(hwnd, WindowEventKind::Shown);
    } else if (event == EVENT_OBJECT_DESTROY) {
        DispatchEvent(hwnd, WindowEventKind::Destroyed);
    }
}

BOOL CALLBACK EnumTopWindowProc(HWND hwnd, LPARAM) {
    if (!IsWindowVisible(hwnd)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != g_targetPid) return TRUE;
    DispatchEvent(hwnd, WindowEventKind::Shown);
    return TRUE;
}

} // namespace

bool Win32DialogObserver::Start(DWORD mainThreadId) {
    if (g_running.exchange(true, std::memory_order_acq_rel)) {
        return true;
    }
    g_targetPid = GetCurrentProcessId();
    g_mainTid = mainThreadId;

    g_cbtHook = SetWindowsHookExW(WH_CBT, CbtHookProc, nullptr, g_mainTid);
    g_winEventHook = SetWinEventHook(
        EVENT_OBJECT_CREATE,
        EVENT_OBJECT_HIDE,
        nullptr,
        WinEventProc,
        g_targetPid,
        g_mainTid,
        WINEVENT_OUTOFCONTEXT);

    Diagnostics::LogFormat("[Win32DialogObserver] Started (CBT=%p, WinEvent=%p)",
                           static_cast<void*>(g_cbtHook), static_cast<void*>(g_winEventHook));
    return g_cbtHook != nullptr || g_winEventHook != nullptr;
}

void Win32DialogObserver::Stop() {
    if (!g_running.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (g_winEventHook) {
        UnhookWinEvent(g_winEventHook);
        g_winEventHook = nullptr;
    }
    if (g_cbtHook) {
        UnhookWindowsHookEx(g_cbtHook);
        g_cbtHook = nullptr;
    }
    std::lock_guard<std::mutex> lock(g_obsMutex);
    g_subs.clear();
    g_visibilitySubs = std::make_shared<VisibilityList>();
}

Win32DialogObserver::Token Win32DialogObserver::Subscribe(Callback cb) {
    if (!cb) return 0;
    const Token tok = g_nextObsToken.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_obsMutex);
    g_subs.push_back(ObserverSub{tok, std::move(cb)});
    return tok;
}

Win32DialogObserver::Token Win32DialogObserver::SubscribeVisibility(VisibilityCallback cb) {
    if (!cb) return 0;
    const Token tok = g_nextObsToken.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_obsMutex);
    if (g_visibilitySubs.use_count() > 1) g_visibilitySubs = std::make_shared<VisibilityList>(*g_visibilitySubs);
    g_visibilitySubs->push_back({tok, std::move(cb)});
    return tok;
}

void Win32DialogObserver::Unsubscribe(Token token) {
    if (token == 0) return;
    std::lock_guard<std::mutex> lock(g_obsMutex);
    if (g_visibilitySubs.use_count() > 1) g_visibilitySubs = std::make_shared<VisibilityList>(*g_visibilitySubs);
    std::erase_if(*g_visibilitySubs, [token](const auto& sub) { return sub.token == token; });
    g_subs.erase(
        std::remove_if(g_subs.begin(), g_subs.end(),
                       [token](const ObserverSub& s) { return s.token == token; }),
        g_subs.end());
}

void Win32DialogObserver::ScanVisibleWindows() {
    if (!g_running.load(std::memory_order_acquire)) return;
    EnumWindows(EnumTopWindowProc, 0);
}

} // namespace rmf
