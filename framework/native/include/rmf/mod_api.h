#pragma once

#include "context_services.h"
#include "diagnostics.h"
#include "dialog_observer.h"
#include "event_bus.h"
#include "hook_registry.h"
#include "reaper_bridge.h"
#include "settings_ui.h"
#include "signature_resolver.h"
#include "state_store.h"

#include <memory>
#include <string>

namespace rmf {

struct ModContext {
    HINSTANCE selfInstance = nullptr;
    HWND mainHwnd = nullptr;
    std::string reaperVersion;
};

struct ModActivationResult {
    ModHealthStatus status = ModHealthStatus::Skipped;
    int installedHooks = 0;
    int registeredActions = 0;
    std::string detail;
};

// 所有独立 Mod 必须实现的标准契约接口
// 新增 Mod 仅需在 mods/<mod-id>/native/ 实现 IMod 并用 RMF_REGISTER_MOD 注册，严禁硬编码到框架主干
class IMod {
public:
    virtual ~IMod() = default;

    virtual const char* Id() const noexcept = 0;
    virtual const char* DisplayName() const noexcept = 0;
    virtual ModDomain Domain() const noexcept { return ModDomain::Workflow; }
    virtual int Priority() const noexcept { return 100; }

    virtual ModActivationResult Activate(const ModContext& ctx) = 0;
    virtual void OnStateChanged(const StateSnapshot& state) = 0;
    virtual void Shutdown(bool isProcessTerminating) {
        (void)isProcessTerminating;
    }

    bool IsEnabledInState(const StateSnapshot& state) const noexcept {
        if (!state.GetBool("rmf_master_enabled", true)) {
            return false;
        }
        const char* id = Id();
        if (!id || !*id) {
            return true;
        }
        std::string key = "mod_";
        for (const char* p = id; *p; ++p) {
            key.push_back((*p == '-') ? '_' : *p);
        }
        key += "_enabled";
        return state.GetBool(key, true);
    }
};

using ModFactoryFn = std::unique_ptr<IMod> (*)();

class ModManager {
public:
    static void RegisterFactory(ModFactoryFn factory);
    static int ActivateAll(const ModContext& ctx);
    static void NotifyStateChanged(const StateSnapshot& state);
    static void ShutdownAll(bool isProcessTerminating);
    static bool IsActive() noexcept;
};

struct ModAutoRegistrar {
    explicit ModAutoRegistrar(ModFactoryFn factory) {
        ModManager::RegisterFactory(factory);
    }
};

} // namespace rmf

#define RMF_CONCAT_IMPL(a, b) a##b
#define RMF_CONCAT(a, b) RMF_CONCAT_IMPL(a, b)

#define RMF_REGISTER_MOD(ModClass)                                                                     \
    namespace {                                                                                        \
    ::std::unique_ptr<::rmf::IMod> RMF_CONCAT(RmfCreateMod_, __LINE__)() {                             \
        return ::std::make_unique<ModClass>();                                                         \
    }                                                                                                  \
    const ::rmf::ModAutoRegistrar RMF_CONCAT(g_rmfAutoRegistrar_, __LINE__)(                           \
        &RMF_CONCAT(RmfCreateMod_, __LINE__));                                                         \
    }
