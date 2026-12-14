#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

namespace rmf {

enum class ModHealthStatus : uint8_t {
    Registered = 0,
    Active,
    Degraded,   // 部分能力激活，部分可选能力降级
    Skipped,    // 不满足运行条件，安全跳过
    Disabled,   // 已被用户或生命周期主动停用
    Failed,     // 初始化或钩子安装失败并已回滚
};

struct ModHealthRecord {
    std::string modId;
    std::string displayName;
    ModHealthStatus status = ModHealthStatus::Registered;
    int installedHooks = 0;
    int registeredActions = 0;
    std::string detail;
};

// 框架统一诊断与零开销日志子系统
class Diagnostics {
public:
    static void Initialize(const std::wstring& resourceDir, const std::wstring& pluginDir);
    static void Shutdown();

    static bool IsFileLoggingEnabled() noexcept;
    static void Log(const char* message);
    static void LogFormat(const char* fmt, ...);

    static void ReportModHealth(const ModHealthRecord& record);
    static std::vector<ModHealthRecord> SnapshotHealth();
    static void WriteHealthReportFile();

    static const char* StatusToString(ModHealthStatus status) noexcept;
};

} // namespace rmf
