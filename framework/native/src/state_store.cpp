#include "rmf/state_store.h"
#include "rmf/diagnostics.h"

#include <algorithm>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <sstream>

namespace rmf {
namespace {

std::mutex g_stateMutex;
std::wstring g_configPath;
std::unordered_map<std::string, std::string> g_kv;
std::vector<StateStore::Listener> g_listeners;

std::string Trim(const std::string& s) {
    size_t start = 0;
    while (start < s.size() && (s[start] == ' ' || s[start] == '\t' || s[start] == '\r' || s[start] == '\n')) {
        ++start;
    }
    size_t end = s.size();
    while (end > start && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(start, end - start);
}

} // namespace

bool StateSnapshot::Has(const std::string& key) const noexcept {
    return kv_.find(key) != kv_.end();
}

bool StateSnapshot::GetBool(const std::string& key, bool fallback) const noexcept {
    auto it = kv_.find(key);
    if (it == kv_.end()) {
        return fallback;
    }
    const std::string& v = it->second;
    if (v == "1" || v == "true" || v == "True" || v == "TRUE") return true;
    if (v == "0" || v == "false" || v == "False" || v == "FALSE") return false;
    return fallback;
}

int StateSnapshot::GetInt(const std::string& key, int minVal, int maxVal, int fallback) const noexcept {
    auto it = kv_.find(key);
    if (it == kv_.end()) {
        return fallback;
    }
    char* endPtr = nullptr;
    long val = std::strtol(it->second.c_str(), &endPtr, 10);
    if (!endPtr || endPtr == it->second.c_str()) {
        return fallback;
    }
    if (val < minVal) return minVal;
    if (val > maxVal) return maxVal;
    return static_cast<int>(val);
}

uint32_t StateSnapshot::GetHexU32(const std::string& key, uint32_t fallback) const noexcept {
    auto it = kv_.find(key);
    if (it == kv_.end() || it->second.empty()) {
        return fallback;
    }
    const char* raw = it->second.c_str();
    if (raw[0] == '#') ++raw;
    char* endPtr = nullptr;
    unsigned long val = std::strtoul(raw, &endPtr, 16);
    if (!endPtr || endPtr == raw) {
        return fallback;
    }
    return static_cast<uint32_t>(val);
}

std::string StateSnapshot::GetString(const std::string& key, const std::string& fallback) const {
    auto it = kv_.find(key);
    return (it != kv_.end()) ? it->second : fallback;
}

bool StateStore::Initialize(const std::wstring& resourceDir) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_configPath = resourceDir + L"\\ReaperModFramework.ini";
        g_kv.clear();
        g_listeners.clear();
    }
    Reload();
    return true;
}

void StateStore::Shutdown() {
    Save();
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_listeners.clear();
}

std::wstring StateStore::GetConfigPath() {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    return g_configPath;
}

void StateStore::Subscribe(Listener listener) {
    if (!listener) return;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    g_listeners.push_back(std::move(listener));
}

void StateStore::DispatchCurrentSnapshotTo(const Listener& listener) {
    if (!listener) return;
    std::unordered_map<std::string, std::string> copy;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        copy = g_kv;
    }
    StateSnapshot snap(copy);
    listener(snap);
}

bool StateStore::GetBool(const std::string& key, bool fallback) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    StateSnapshot snap(g_kv);
    return snap.GetBool(key, fallback);
}

int StateStore::GetInt(const std::string& key, int minVal, int maxVal, int fallback) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    StateSnapshot snap(g_kv);
    return snap.GetInt(key, minVal, maxVal, fallback);
}

uint32_t StateStore::GetHexU32(const std::string& key, uint32_t fallback) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    StateSnapshot snap(g_kv);
    return snap.GetHexU32(key, fallback);
}

std::string StateStore::GetString(const std::string& key, const std::string& fallback) {
    std::lock_guard<std::mutex> lock(g_stateMutex);
    StateSnapshot snap(g_kv);
    return snap.GetString(key, fallback);
}

void StateStore::SetBool(const std::string& key, bool value, bool saveNow) {
    SetString(key, value ? "1" : "0", saveNow);
}

void StateStore::SetInt(const std::string& key, int value, bool saveNow) {
    SetString(key, std::to_string(value), saveNow);
}

void StateStore::SetString(const std::string& key, const std::string& value, bool saveNow) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_kv[key] = value;
    }
    if (saveNow) {
        Save();
    }
}

void StateStore::RemoveKey(const std::string& key, bool saveNow) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_kv.erase(key);
    }
    if (saveNow) {
        Save();
    }
}

void StateStore::RemovePrefix(const std::string& prefix, bool saveNow) {
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        for (auto it = g_kv.begin(); it != g_kv.end();) {
            if (it->first.rfind(prefix, 0) == 0) {
                it = g_kv.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (saveNow) {
        Save();
    }
}

std::vector<std::string> StateStore::KeysWithPrefix(const std::string& prefix) {
    std::vector<std::string> out;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    for (const auto& [k, _] : g_kv) {
        if (k.rfind(prefix, 0) == 0) {
            out.push_back(k);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool StateStore::Save() {
    std::wstring path;
    std::vector<std::pair<std::string, std::string>> sorted;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_configPath.empty()) return false;
        path = g_configPath;
        sorted.reserve(g_kv.size());
        for (const auto& kv : g_kv) {
            sorted.push_back(kv);
        }
    }
    std::sort(sorted.begin(), sorted.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });

    const std::wstring tmpPath = path + L".tmp";
    {
        std::ofstream ofs(tmpPath, std::ios::out | std::ios::trunc | std::ios::binary);
        if (!ofs.is_open()) {
            Diagnostics::Log("[StateStore] 无法写入临时配置文件");
            return false;
        }
        ofs << "# ReaperModFramework Configuration\r\n";
        for (const auto& [k, v] : sorted) {
            ofs << k << "=" << v << "\r\n";
        }
    }
    MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    return true;
}

bool StateStore::Reload() {
    std::wstring path;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        path = g_configPath;
    }
    if (path.empty()) return false;

    std::ifstream ifs(path, std::ios::in | std::ios::binary);
    if (!ifs.is_open()) {
        return false;
    }

    std::unordered_map<std::string, std::string> loaded;
    std::string line;
    while (std::getline(ifs, line)) {
        line = Trim(line);
        if (line.empty() || line[0] == '#' || line[0] == ';') {
            continue;
        }
        size_t eq = line.find('=');
        if (eq == std::string::npos || eq == 0) {
            continue;
        }
        std::string key = Trim(line.substr(0, eq));
        std::string val = Trim(line.substr(eq + 1));
        if (!key.empty()) {
            loaded[std::move(key)] = std::move(val);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_kv = std::move(loaded);
    }
    return true;
}

void StateStore::NotifyListeners() {
    std::unordered_map<std::string, std::string> copy;
    std::vector<Listener> listeners;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        copy = g_kv;
        listeners = g_listeners;
    }
    StateSnapshot snap(copy);
    for (const auto& fn : listeners) {
        if (fn) {
            fn(snap);
        }
    }
}

} // namespace rmf
