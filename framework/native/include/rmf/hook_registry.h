#pragma once

#include <atomic>
#include <cstdint>

namespace rmf {

enum class HookPolicy : uint8_t {
    Exclusive = 0, // 同一目标地址仅允许一个 Mod 挂载
    Chainable = 1, // 允许多个 Mod 链式串联调用同一目标地址
};

struct HookHandle {
    uint32_t id = 0;
    void* target = nullptr;
    void* detour = nullptr;
    std::atomic<void*> nextFn{nullptr};
    std::atomic<bool> enabled{false};
    std::atomic<uint32_t> inFlight{0};

    template <typename Fn>
    Fn Next() const noexcept {
        return reinterpret_cast<Fn>(nextFn.load(std::memory_order_acquire));
    }

    bool IsEnabled() const noexcept {
        return enabled.load(std::memory_order_acquire);
    }

    bool IsRegistered() const noexcept {
        return id != 0 && target != nullptr;
    }
};

// RAII 守卫：在每个 Detour 入口构造，维护在途调用计数以保证卸载/脱钩期零 UAF
class ScopedHookCall {
public:
    explicit ScopedHookCall(HookHandle& handle) noexcept
        : handle_(handle), active_(false), counted_(false) {
        if (handle_.enabled.load(std::memory_order_acquire)) {
            handle_.inFlight.fetch_add(1, std::memory_order_acq_rel);
            counted_ = true;
            active_ = handle_.enabled.load(std::memory_order_acquire);
        }
    }

    ~ScopedHookCall() noexcept {
        if (counted_) {
            handle_.inFlight.fetch_sub(1, std::memory_order_release);
        }
    }

    ScopedHookCall(const ScopedHookCall&) = delete;
    ScopedHookCall& operator=(const ScopedHookCall&) = delete;

    bool ShouldRun() const noexcept { return active_; }

private:
    HookHandle& handle_;
    bool active_ = false;
    bool counted_ = false;
};

// 基于 vendored MinHook v1.3.4 的通用 Hook 注册与两阶段排空卸载引擎
class HookRegistry {
public:
    static bool Initialize();

    static bool RegisterHook(
        const char* modId,
        const char* hookName,
        void* target,
        void* detour,
        HookHandle& outHandle,
        HookPolicy policy = HookPolicy::Exclusive,
        bool startEnabled = false);

    static bool SetHookEnabled(HookHandle& handle, bool enabled, uint32_t drainTimeoutMs = 200);
    static bool EnableModHooksBatched(const char* modId);
    static void SetModHooksEnabled(const char* modId, bool enabled, uint32_t drainTimeoutMs = 200);
    static void DisableModHooks(const char* modId, bool removeTrampolines, uint32_t drainTimeoutMs = 500);
    static void ShutdownAll(bool isProcessTerminating);

    static size_t ActiveHookCount() noexcept;
    static size_t RegisteredHookCount() noexcept;
};

} // namespace rmf
