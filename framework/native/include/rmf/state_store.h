#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace rmf {

class StateSnapshot {
public:
    explicit StateSnapshot(const std::unordered_map<std::string, std::string>& kv) noexcept
        : kv_(kv) {}

    bool Has(const std::string& key) const noexcept;
    bool GetBool(const std::string& key, bool fallback = false) const noexcept;
    int GetInt(const std::string& key, int minVal, int maxVal, int fallback) const noexcept;
    uint32_t GetHexU32(const std::string& key, uint32_t fallback) const noexcept;
    std::string GetString(const std::string& key, const std::string& fallback = {}) const;

private:
    const std::unordered_map<std::string, std::string>& kv_;
};

// 全局配置（%APPDATA%\REAPER\ReaperModFramework.ini）与变更分发
class StateStore {
public:
    using Listener = std::function<void(const StateSnapshot& snapshot)>;

    static bool Initialize(const std::wstring& resourceDir);
    static void Shutdown();

    static std::wstring GetConfigPath();

    static void Subscribe(Listener listener);
    static void DispatchCurrentSnapshotTo(const Listener& listener);

    static bool GetBool(const std::string& key, bool fallback = false);
    static int GetInt(const std::string& key, int minVal, int maxVal, int fallback);
    static uint32_t GetHexU32(const std::string& key, uint32_t fallback);
    static std::string GetString(const std::string& key, const std::string& fallback = {});

    static void SetBool(const std::string& key, bool value, bool saveNow = true);
    static void SetInt(const std::string& key, int value, bool saveNow = true);
    static void SetString(const std::string& key, const std::string& value, bool saveNow = true);
    static void RemoveKey(const std::string& key, bool saveNow = true);
    static void RemovePrefix(const std::string& prefix, bool saveNow = true);
    static std::vector<std::string> KeysWithPrefix(const std::string& prefix);

    static bool Save();
    static bool Reload();
    static void NotifyListeners();
};

} // namespace rmf
