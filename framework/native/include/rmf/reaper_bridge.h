#pragma once

#include "reaper_api.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace rmf {

struct ActionEntry {
    int commandId = 0;
    int sectionId = 0; // 0 = Main, 32060 = MIDI Editor
    std::string idStr;
    std::string description;
    std::string menuLabel; // 若非空则挂载到 Extensions -> ReaperModFramework 菜单
    std::string menuGroup; // 分组名，空表示顶层
    std::function<void()> callback;
    std::function<int()> toggleState; // nullptr 表示非开关；返回 0/1
};

// RAII 命名撤销块（所有写操作均以单一 Ctrl+Z 步进撤销）
class ScopedUndoBlock {
public:
    explicit ScopedUndoBlock(const char* description, ReaProject* proj = nullptr, int extraFlags = -1) noexcept
        : proj_(proj), desc_(description ? description : "ReaperModFramework"), flags_(extraFlags) {
        if (Undo_BeginBlock2) {
            Undo_BeginBlock2(proj_);
            active_ = true;
        }
    }

    ~ScopedUndoBlock() noexcept {
        if (active_ && Undo_EndBlock2) {
            Undo_EndBlock2(proj_, desc_, flags_);
        }
    }

    ScopedUndoBlock(const ScopedUndoBlock&) = delete;
    ScopedUndoBlock& operator=(const ScopedUndoBlock&) = delete;

private:
    ReaProject* proj_ = nullptr;
    const char* desc_ = nullptr;
    int flags_ = -1;
    bool active_ = false;
};

// REAPER 原生宿主桥：负责 API 加载、Action/Menu 注册、主线程 Timer 派发与字符编码转换
class ReaperBridge {
public:
    static bool Initialize(reaper_plugin_info_t* rec, HINSTANCE selfInst);
    static void Shutdown();

    static HINSTANCE SelfInstance() noexcept;
    static HWND MainHwnd() noexcept;
    static DWORD MainThreadId() noexcept;
    static std::wstring ResourceDir();
    static std::wstring PluginDir();
    static std::string ReaperVersion();

    // 查询 REAPER 宿主导出函数（如 LICE_* 原生离屏绘制 API），未找到返回 nullptr
    static void* GetReaperFunc(const char* name) noexcept;

    // 注册自定义 Action（自动支持 Main / MIDI Editor 分区、快捷键绑定与菜单项）
    static void AddContextGroup(const std::string& menu, const std::string& group);
    static int RegisterAction(
        const std::string& idStr,
        const std::string& description,
        std::function<void()> callback,
        const std::string& menuLabel = {},
        const std::string& menuGroup = {},
        int sectionId = 0,
        std::function<int()> toggleState = nullptr);

    // 注册主线程周期回调（约 30Hz，仅在 REAPER 主 UI 线程触发）
    // 间隔为 0 时逐帧执行。非零间隔用于宿主没有可靠事件通知的低频校准。
    static uint64_t AddTimerCallback(std::function<void()> callback, unsigned intervalMs = 0);
    // 在周期回调之后执行一次，可用 RemoveTimerCallback 取消尚未派发的任务。
    static uint64_t ScheduleUiTask(unsigned delayMs, std::function<void()> task);
    static void RemoveTimerCallback(uint64_t token);

    // 线程安全投递任务到 REAPER 主 UI 线程执行
    static void PostUiTask(std::function<void()> task);

    // 工程级扩展状态读写（随 .RPP 保存）
    static std::string GetProjectExt(const std::string& key, ReaProject* proj = nullptr);
    static void SetProjectExt(const std::string& key, const std::string& value, ReaProject* proj = nullptr);

    // UTF-8 <-> UTF-16 工具
    static std::wstring Utf8ToWide(const std::string& utf8);
    static std::string WideToUtf8(const std::wstring& wide);
    static std::wstring GetWindowTextWStr(HWND hwnd);
    static std::wstring GetWindowClassWStr(HWND hwnd);
};

} // namespace rmf
