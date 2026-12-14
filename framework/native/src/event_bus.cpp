#include "rmf/event_bus.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace rmf {
namespace {

struct Subscription {
    EventBus::Token token = 0;
    std::string topic;
    EventBus::Handler handler;
};

std::mutex g_busMutex;
std::vector<Subscription> g_subs;
std::atomic<uint64_t> g_nextToken{1};

} // namespace

EventBus::Token EventBus::Subscribe(const std::string& topic, Handler handler) {
    if (topic.empty() || !handler) {
        return 0;
    }
    const Token tok = g_nextToken.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_busMutex);
    g_subs.push_back(Subscription{tok, topic, std::move(handler)});
    return tok;
}

void EventBus::Unsubscribe(Token token) {
    if (token == 0) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_busMutex);
    g_subs.erase(
        std::remove_if(g_subs.begin(), g_subs.end(),
                       [token](const Subscription& s) { return s.token == token; }),
        g_subs.end());
}

void EventBus::Publish(const EventPayload& payload) {
    std::vector<Handler> targets;
    {
        std::lock_guard<std::mutex> lock(g_busMutex);
        for (const auto& s : g_subs) {
            if (s.topic == payload.topic || s.topic == "*") {
                targets.push_back(s.handler);
            }
        }
    }
    for (const auto& fn : targets) {
        if (fn) {
            fn(payload);
        }
    }
}

void EventBus::Publish(const std::string& topic, std::unordered_map<std::string, std::string> fields) {
    EventPayload payload;
    payload.topic = topic;
    payload.fields = std::move(fields);
    Publish(payload);
}

void EventBus::Clear() {
    std::lock_guard<std::mutex> lock(g_busMutex);
    g_subs.clear();
}

} // namespace rmf
