#include "rmf/hook_registry.h"
#include "rmf/diagnostics.h"

#include "MinHook.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <windows.h>

namespace rmf {
namespace {

struct RegisteredHookEntry {
    uint32_t id = 0;
    std::string modId;
    std::string hookName;
    void* target = nullptr;
    void* detour = nullptr;
    HookHandle* handle = nullptr;
    HookPolicy policy = HookPolicy::Exclusive;
};

struct TargetSlot {
    void* target = nullptr;
    void* trampoline = nullptr;
    bool mhCreated = false;
    bool mhEnabled = false;
    std::vector<RegisteredHookEntry> chain;
};

std::mutex g_hookMutex;
bool g_initialized = false;
uint32_t g_nextHookId = 1;
std::unordered_map<void*, TargetSlot> g_slots;

void RebuildChainLinksLocked(TargetSlot& slot) {
    // 链尾指向 MinHook 原始跳板；前序节点指向后序节点的 detour
    void* next = slot.trampoline;
    for (auto it = slot.chain.rbegin(); it != slot.chain.rend(); ++it) {
        if (it->handle) {
            it->handle->nextFn.store(next, std::memory_order_release);
        }
        next = it->detour;
    }
}

void WaitDrainEntry(HookHandle* handle, uint32_t timeoutMs) {
    if (!handle) return;
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    while (handle->inFlight.load(std::memory_order_acquire) > 0) {
        if (GetTickCount64() >= deadline) {
            break;
        }
        Sleep(1);
    }
}

} // namespace

bool HookRegistry::Initialize() {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (g_initialized) {
        return true;
    }
    const MH_STATUS st = MH_Initialize();
    if (st != MH_OK && st != MH_ERROR_ALREADY_INITIALIZED) {
        Diagnostics::LogFormat("[HookRegistry] MH_Initialize failed: %d", static_cast<int>(st));
        return false;
    }
    g_initialized = true;
    return true;
}

bool HookRegistry::RegisterHook(
    const char* modId,
    const char* hookName,
    void* target,
    void* detour,
    HookHandle& outHandle,
    HookPolicy policy,
    bool startEnabled) {
    if (!modId || !target || !detour) {
        return false;
    }
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (!g_initialized) {
        if (MH_Initialize() != MH_OK) {
            return false;
        }
        g_initialized = true;
    }

    auto& slot = g_slots[target];
    slot.target = target;

    if (!slot.chain.empty()) {
        if (policy == HookPolicy::Exclusive) {
            Diagnostics::LogFormat("[HookRegistry] 独占 Hook 冲突: mod=%s hook=%s", modId, hookName ? hookName : "");
            return false;
        }
        for (const auto& existing : slot.chain) {
            if (existing.policy == HookPolicy::Exclusive) {
                Diagnostics::LogFormat("[HookRegistry] 目标已被 %s 独占: mod=%s", existing.modId.c_str(), modId);
                return false;
            }
        }
    }

    if (!slot.mhCreated) {
        const MH_STATUS st = MH_CreateHook(target, detour, &slot.trampoline);
        if (st != MH_OK) {
            Diagnostics::LogFormat("[HookRegistry] MH_CreateHook failed (%d) for %s:%s",
                                   static_cast<int>(st), modId, hookName ? hookName : "");
            return false;
        }
        slot.mhCreated = true;
    }

    const uint32_t id = g_nextHookId++;
    outHandle.id = id;
    outHandle.target = target;
    outHandle.detour = detour;
    outHandle.enabled.store(startEnabled, std::memory_order_release);
    outHandle.inFlight.store(0, std::memory_order_release);

    slot.chain.push_back(RegisteredHookEntry{
        id,
        modId,
        hookName ? hookName : "",
        target,
        detour,
        &outHandle,
        policy,
    });
    RebuildChainLinksLocked(slot);

    if (startEnabled && !slot.mhEnabled) {
        if (MH_EnableHook(target) == MH_OK) {
            slot.mhEnabled = true;
        } else {
            outHandle.enabled.store(false, std::memory_order_release);
            return false;
        }
    }
    return true;
}

bool HookRegistry::SetHookEnabled(HookHandle& handle, bool enabled, uint32_t drainTimeoutMs) {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (!handle.IsRegistered()) {
        return false;
    }
    auto it = g_slots.find(handle.target);
    if (it == g_slots.end()) {
        return false;
    }
    auto& slot = it->second;
    handle.enabled.store(enabled, std::memory_order_release);

    bool anyActive = false;
    for (const auto& e : slot.chain) {
        if (e.handle && e.handle->IsEnabled()) {
            anyActive = true;
            break;
        }
    }

    if (anyActive && !slot.mhEnabled) {
        if (MH_EnableHook(slot.target) == MH_OK) {
            slot.mhEnabled = true;
        } else {
            handle.enabled.store(false, std::memory_order_release);
            return false;
        }
    } else if (!anyActive && slot.mhEnabled) {
        MH_DisableHook(slot.target);
        slot.mhEnabled = false;
        WaitDrainEntry(&handle, drainTimeoutMs);
    } else if (!enabled) {
        WaitDrainEntry(&handle, drainTimeoutMs);
    }
    return true;
}

bool HookRegistry::EnableModHooksBatched(const char* modId) {
    if (!modId) return false;
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (!g_initialized) return false;

    std::vector<TargetSlot*> toEnable;
    for (auto& [_, slot] : g_slots) {
        bool belongsToMod = false;
        for (auto& e : slot.chain) {
            if (e.modId == modId && e.handle) {
                e.handle->enabled.store(true, std::memory_order_release);
                belongsToMod = true;
            }
        }
        if (belongsToMod && slot.mhCreated && !slot.mhEnabled) {
            MH_QueueEnableHook(slot.target);
            toEnable.push_back(&slot);
        }
    }
    if (toEnable.empty()) return true;

    const MH_STATUS st = MH_ApplyQueued();
    if (st != MH_OK) {
        Diagnostics::LogFormat("[HookRegistry] MH_ApplyQueued failed (%d) for mod=%s",
                               static_cast<int>(st), modId);
        return false;
    }
    for (TargetSlot* s : toEnable) {
        s->mhEnabled = true;
    }
    return true;
}

void HookRegistry::SetModHooksEnabled(const char* modId, bool enabled, uint32_t drainTimeoutMs) {
    if (!modId) return;
    std::vector<HookHandle*> handles;
    {
        std::lock_guard<std::mutex> lock(g_hookMutex);
        for (auto& [_, slot] : g_slots) {
            for (auto& e : slot.chain) {
                if (e.modId == modId && e.handle) {
                    handles.push_back(e.handle);
                }
            }
        }
    }
    for (HookHandle* h : handles) {
        SetHookEnabled(*h, enabled, drainTimeoutMs);
    }
}

void HookRegistry::DisableModHooks(const char* modId, bool removeTrampolines, uint32_t drainTimeoutMs) {
    if (!modId) return;
    std::lock_guard<std::mutex> lock(g_hookMutex);
    for (auto it = g_slots.begin(); it != g_slots.end();) {
        auto& slot = it->second;
        std::vector<HookHandle*> toDrain;
        for (auto& e : slot.chain) {
            if (e.modId == modId && e.handle) {
                e.handle->enabled.store(false, std::memory_order_release);
                toDrain.push_back(e.handle);
            }
        }
        bool anyActive = false;
        for (const auto& e : slot.chain) {
            if (e.handle && e.handle->IsEnabled()) {
                anyActive = true;
                break;
            }
        }
        if (!anyActive && slot.mhEnabled) {
            MH_DisableHook(slot.target);
            slot.mhEnabled = false;
        }
        for (HookHandle* h : toDrain) {
            WaitDrainEntry(h, drainTimeoutMs);
        }
        if (removeTrampolines) {
            slot.chain.erase(
                std::remove_if(slot.chain.begin(), slot.chain.end(),
                               [modId](const RegisteredHookEntry& e) { return e.modId == modId; }),
                slot.chain.end());
            if (slot.chain.empty()) {
                if (slot.mhCreated) {
                    MH_RemoveHook(slot.target);
                }
                it = g_slots.erase(it);
                continue;
            }
            RebuildChainLinksLocked(slot);
        }
        ++it;
    }
}

void HookRegistry::ShutdownAll(bool isProcessTerminating) {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    if (!g_initialized) {
        return;
    }
    for (auto& [_, slot] : g_slots) {
        for (auto& e : slot.chain) {
            if (e.handle) {
                e.handle->enabled.store(false, std::memory_order_release);
            }
        }
        if (slot.mhEnabled) {
            MH_DisableHook(slot.target);
            slot.mhEnabled = false;
        }
        if (!isProcessTerminating) {
            for (auto& e : slot.chain) {
                WaitDrainEntry(e.handle, 250);
            }
        }
    }
    if (!isProcessTerminating) {
        MH_Uninitialize();
        g_slots.clear();
        g_initialized = false;
    }
}

size_t HookRegistry::ActiveHookCount() noexcept {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    size_t count = 0;
    for (const auto& [_, slot] : g_slots) {
        for (const auto& e : slot.chain) {
            if (e.handle && e.handle->IsEnabled()) {
                ++count;
            }
        }
    }
    return count;
}

size_t HookRegistry::RegisteredHookCount() noexcept {
    std::lock_guard<std::mutex> lock(g_hookMutex);
    size_t count = 0;
    for (const auto& [_, slot] : g_slots) {
        count += slot.chain.size();
    }
    return count;
}

} // namespace rmf
