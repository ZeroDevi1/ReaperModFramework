#pragma once

#include "s3_client.h"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace rmf::s3 {

enum class ShortcutPolicy : int {
    LogicalPrimary = 0,   // Win Ctrl <-> macOS Cmd，附加 macOS 系统快捷键冲突保护与 Win 键映射
    PhysicalPosition = 1, // Win Ctrl <-> macOS Ctrl，Win Win <-> macOS Cmd
    PreserveVerbatim = 2, // 仅规范脚本路径分隔符，修饰位原样同步
};

enum class ConflictPolicy : int {
    NewerWins = 0,
    RemoteWins = 1,
    LocalWins = 2,
};

struct PathMapRule {
    std::string alias;
    std::string winPrefix;
    std::string macPrefix;
};

struct SyncScope {
    bool core = true;       // reaper.ini / menu / screensets / fxtags / LangPack / OSC
    bool keymaps = true;    // reaper-kb.ini / reaper-mouse.ini / KeyMaps / MouseMaps
    bool extensions = true; // ReaperModFramework.ini / SWS / ReaPack / extstate / ExpressionMaps
    bool scripts = true;    // Scripts / Effects / Data / MIDINoteNames
    bool templates = true;  // FXChains / TrackTemplates / ProjectTemplates / presets
    bool themes = false;    // ColorThemes / Cursors（文件数较多，按需勾选）
};

struct SyncProfile {
    S3Config s3;
    SyncScope scope;
    ShortcutPolicy shortcutPolicy = ShortcutPolicy::LogicalPrimary;
    ConflictPolicy conflictPolicy = ConflictPolicy::NewerWins;
    int retentionPerPlatform = 2;  // 每平台仅保留最新 1~2 份，外加 1 份多平台合并配置
    bool updateMergedOnPush = true;
    bool adaptPaths = true;
    bool macSystemShortcutGuard = true;
    std::vector<PathMapRule> pathRules;
};

struct CloudSlotInfo {
    std::string id;            // "merged" 或 UTC 时间戳 ID
    std::string slotType;      // "merged", "windows", "macos", "linux"
    std::string packageKey;    // "packages/merged/latest.tar.gz" 或 "packages/<os>/<id>.tar.gz"
    std::string packageSha256; // 压缩包 SHA-256（用于本地缓存命中与校验）
    uint64_t packageSize = 0;  // 压缩包大小（字节）
    std::string updatedAt;
    int64_t updatedEpoch = 0;
    std::string sourceOs;
    std::string sourceMachine;
    int fileCount = 0;
    int rankInPlatform = 0;    // 0=最新, 1=上一份
};

struct CloudIndexResult {
    bool ok = false;
    std::string error;
    int retentionPerPlatform = 2;
    std::vector<CloudSlotInfo> slots;
};

enum class SyncOpKind : uint8_t {
    Push = 0,
    Pull = 1,
    ConflictPush = 2,
    ConflictPull = 3,
    Skip = 4,
};

enum class SyncMode : uint8_t {
    Preview = 0,
    PushOnly = 1,
    PullOnly = 2,
    Bidirectional = 3,
};

struct PlanEntry {
    std::string relPath;
    std::string category;
    std::string fileKind;
    SyncOpKind op = SyncOpKind::Skip;
    uint64_t size = 0;
    std::string localCanonSha;
    std::string remoteCanonSha;
    std::string localDiskSha;
    int64_t localMtime = 0;
    int64_t remoteMtime = 0;
    std::string sourceOs;
    std::string note;
};

struct SyncReport {
    bool ok = false;
    bool cancelled = false;
    std::string error;
    std::string remoteSourceOs;
    std::string remoteUpdatedAt;
    std::string targetSlotLabel;
    std::wstring backupDir;
    int pushedCount = 0;
    int pulledCount = 0;
    int conflictCount = 0;
    int skippedCount = 0;
    int prunedPackages = 0;
    uint64_t archiveBytes = 0;
    bool rmfIniUpdated = false;
    bool reaperCoreUpdated = false;
    std::vector<PlanEntry> entries;
    std::vector<CloudSlotInfo> remoteSlots;
};

using ProgressCallback = std::function<void(int done, int total, const std::string& statusText)>;

// 本地安全存储（%LOCALAPPDATA%\ReaperModFramework\s3_sync_local.ini，绝不随 REAPER 配置上传到 S3）
std::wstring GetLocalS3Dir();
SyncProfile LoadLocalSyncProfile();
bool SaveLocalSyncProfile(const SyncProfile& profile);

// 路径映射规则序列化（多行文本：alias=Windows路径|macOS路径）
std::string FormatPathRulesText(const std::vector<PathMapRule>& rules);
std::vector<PathMapRule> ParsePathRulesText(const std::string& text);

// 读取远端可用配置槽位（多平台合并 + 各平台最新 1~2 份）
CloudIndexResult FetchRemoteSlots(const SyncProfile& profile, S3CancelToken* cancelToken = nullptr);

// 执行预览 / 上传 / 拉取 / 双向同步（targetPackageKey 为空时默认使用多平台合并配置）
SyncReport ExecuteSync(const SyncProfile& profile,
                       const std::wstring& reaperResourceDir,
                       SyncMode mode,
                       const std::string& targetPackageKey = {},
                       const ProgressCallback& progress = nullptr,
                       S3CancelToken* cancelToken = nullptr);

// 回滚最近一次拉取前自动创建的快照
bool RollbackLatestBackup(const std::wstring& reaperResourceDir, std::string& outMessage);

} // namespace rmf::s3
