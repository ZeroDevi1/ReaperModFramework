#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

namespace rmf {

// 轻量级跨 Mod 事件载荷（避免引入重型第三方 JSON 库）
struct EventPayload {
    std::string topic;
    std::unordered_map<std::string, std::string> fields;

    std::string GetString(const std::string& key, const std::string& fallback = {}) const {
        auto it = fields.find(key);
        return (it != fields.end()) ? it->second : fallback;
    }

    int GetInt(const std::string& key, int fallback = 0) const {
        auto it = fields.find(key);
        if (it == fields.end()) return fallback;
        try {
            return std::stoi(it->second);
        } catch (...) {
            return fallback;
        }
    }

    double GetDouble(const std::string& key, double fallback = 0.0) const {
        auto it = fields.find(key);
        if (it == fields.end()) return fallback;
        try {
            return std::stod(it->second);
        } catch (...) {
            return fallback;
        }
    }

    bool GetBool(const std::string& key, bool fallback = false) const {
        auto it = fields.find(key);
        if (it == fields.end()) return fallback;
        return it->second == "1" || it->second == "true" || it->second == "True";
    }
};

// 线程安全的跨 Mod 发布/订阅事件总线（例如 chord-track -> scale-assistant 实时和弦联动）
class EventBus {
public:
    using Token = uint64_t;
    using Handler = std::function<void(const EventPayload&)>;

    static Token Subscribe(const std::string& topic, Handler handler);
    static void Unsubscribe(Token token);
    static void Publish(const EventPayload& payload);
    static void Publish(const std::string& topic, std::unordered_map<std::string, std::string> fields = {});
    static void Clear();
};

} // namespace rmf
