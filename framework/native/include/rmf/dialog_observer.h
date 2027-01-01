#pragma once

#include <cstdint>
#include <functional>
#include <windows.h>

namespace rmf {

enum class WindowEventKind : uint8_t {
    Shown = 0,     // 窗口刚显示或新检测到可见
    Activated = 1, // 窗口被激活到前台
    Destroyed = 2, // 窗口销毁
    Created = 3,
    Hidden = 4,
};

struct WindowEvent {
    HWND hwnd = nullptr;
    WindowEventKind kind = WindowEventKind::Shown;
    bool isDialog = false; // 窗口类为 #32770 或包含 SysListView32 子控件
};

// 集中式 Win32 弹窗与窗口观察器：统一托管 WH_CBT / WinEventHook，避免多 Mod 重复挂钩冲突
class Win32DialogObserver {
public:
    using Token = uint64_t;
    using Callback = std::function<void(const WindowEvent&)>;

    static bool Start(DWORD mainThreadId);
    static void Stop();

    static Token Subscribe(Callback cb);
    // 主线程窗口创建、显示和隐藏通知，含普通子控件及其停靠容器。
    // 类名仅在回调期间有效。窗口可能尚未完成初始化，挂载工作应延后执行。
    using VisibilityCallback = std::function<void(HWND, const wchar_t*, WindowEventKind)>;
    static Token SubscribeVisibility(VisibilityCallback cb);
    static void Unsubscribe(Token token);

    // 主动扫描当前进程所有已打开的顶层/停靠窗口（用于初始化或漏事件兜底）
    static void ScanVisibleWindows();
};

} // namespace rmf
