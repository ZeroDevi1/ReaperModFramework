#include "rmf/diagnostics.h"

#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <sstream>

namespace rmf {
namespace {

std::mutex g_diagMutex;
std::wstring g_logPath;
std::wstring g_healthPath;
std::atomic<bool> g_loggingEnabled{false};
std::vector<ModHealthRecord> g_healthRecords;

#ifndef RMF_NO_LOG
std::string EscapeJson(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (char c : input) {
        switch (c) {
        case '\\': out += "\\\\"; break;
        case '"': out += "\\\""; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char buf[8];
                std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(static_cast<unsigned char>(c)));
                out += buf;
            } else {
                out.push_back(c);
            }
            break;
        }
    }
    return out;
}

bool FileExistsW(const std::wstring& path) {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}
#endif

} // namespace

void Diagnostics::Initialize(const std::wstring& resourceDir, const std::wstring& pluginDir) {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_healthRecords.clear();
#ifdef RMF_NO_LOG
    (void)resourceDir;
    (void)pluginDir;
    g_logPath.clear();
    g_healthPath.clear();
    g_loggingEnabled.store(false, std::memory_order_release);
#else
    g_logPath = resourceDir + L"\\ReaperModFramework.log";
    g_healthPath = resourceDir + L"\\ReaperModFramework.health.json";

    // 零开销日志开关：默认受 disable_log 标记控制，临时排错可用环境变量 RMF_ENABLE_LOG=1 覆盖
    wchar_t envBuf[16] = {};
    DWORD envLen = GetEnvironmentVariableW(L"RMF_ENABLE_LOG", envBuf, static_cast<DWORD>(std::size(envBuf)));
    bool forceEnable = (envLen > 0 && envBuf[0] == L'1');
    bool hasDisableMarker = FileExistsW(pluginDir + L"\\rmf_disable_log") ||
                            FileExistsW(resourceDir + L"\\rmf_disable_log");
    g_loggingEnabled.store(forceEnable || !hasDisableMarker, std::memory_order_release);
#endif
}

void Diagnostics::Shutdown() {
#ifndef RMF_NO_LOG
    WriteHealthReportFile();
#endif
    std::lock_guard<std::mutex> lock(g_diagMutex);
    g_loggingEnabled.store(false, std::memory_order_release);
}

bool Diagnostics::IsFileLoggingEnabled() noexcept {
#ifdef RMF_NO_LOG
    return false;
#else
    return g_loggingEnabled.load(std::memory_order_acquire);
#endif
}

void Diagnostics::Log(const char* message) {
#ifdef RMF_NO_LOG
    (void)message;
    return;
#else
    if (!message || !IsFileLoggingEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_diagMutex);
    if (g_logPath.empty()) {
        return;
    }
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    char prefix[64];
    std::snprintf(prefix, sizeof(prefix), "[%04u-%02u-%02u %02u:%02u:%02u.%03u] ",
                  st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

    std::ofstream ofs(g_logPath, std::ios::out | std::ios::app | std::ios::binary);
    if (ofs.is_open()) {
        ofs << prefix << message << "\r\n";
    }
#endif
}

void Diagnostics::LogFormat(const char* fmt, ...) {
#ifdef RMF_NO_LOG
    (void)fmt;
    return;
#else
    if (!fmt || !IsFileLoggingEnabled()) {
        return;
    }
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    Log(buf);
#endif
}

void Diagnostics::ReportModHealth(const ModHealthRecord& record) {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    for (auto& existing : g_healthRecords) {
        if (existing.modId == record.modId) {
            existing = record;
            return;
        }
    }
    g_healthRecords.push_back(record);
}

std::vector<ModHealthRecord> Diagnostics::SnapshotHealth() {
    std::lock_guard<std::mutex> lock(g_diagMutex);
    return g_healthRecords;
}

void Diagnostics::WriteHealthReportFile() {
#ifdef RMF_NO_LOG
    return;
#else
    std::lock_guard<std::mutex> lock(g_diagMutex);
    if (g_healthPath.empty() || !g_loggingEnabled.load(std::memory_order_acquire)) {
        return;
    }

    std::ostringstream oss;
    oss << "{\n  \"framework\": \"ReaperModFramework\",\n  \"mods\": [\n";
    for (size_t i = 0; i < g_healthRecords.size(); ++i) {
        const auto& r = g_healthRecords[i];
        oss << "    {\n"
            << "      \"id\": \"" << EscapeJson(r.modId) << "\",\n"
            << "      \"displayName\": \"" << EscapeJson(r.displayName) << "\",\n"
            << "      \"status\": \"" << StatusToString(r.status) << "\",\n"
            << "      \"installedHooks\": " << r.installedHooks << ",\n"
            << "      \"registeredActions\": " << r.registeredActions << ",\n"
            << "      \"detail\": \"" << EscapeJson(r.detail) << "\"\n"
            << "    }" << (i + 1 < g_healthRecords.size() ? "," : "") << "\n";
    }
    oss << "  ]\n}\n";

    std::ofstream ofs(g_healthPath, std::ios::out | std::ios::trunc | std::ios::binary);
    if (ofs.is_open()) {
        ofs << oss.str();
    }
#endif
}

const char* Diagnostics::StatusToString(ModHealthStatus status) noexcept {
    switch (status) {
    case ModHealthStatus::Registered: return "Registered";
    case ModHealthStatus::Active: return "Active";
    case ModHealthStatus::Degraded: return "Degraded";
    case ModHealthStatus::Skipped: return "Skipped";
    case ModHealthStatus::Disabled: return "Disabled";
    case ModHealthStatus::Failed: return "Failed";
    default: return "Unknown";
    }
}

} // namespace rmf
