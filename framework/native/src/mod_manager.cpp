#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <vector>

namespace rmf {
namespace {

std::mutex g_modMutex;
std::vector<ModFactoryFn>& Factories() {
    static std::vector<ModFactoryFn> instance;
    return instance;
}
std::vector<std::unique_ptr<IMod>> g_mods;
std::atomic<bool> g_active{false};

} // namespace

void ModManager::RegisterFactory(ModFactoryFn factory) {
    if (!factory) return;
    Factories().push_back(factory);
}

int ModManager::ActivateAll(const ModContext& ctx) {
    std::lock_guard<std::mutex> lock(g_modMutex);
    if (g_active.load(std::memory_order_acquire)) {
        return static_cast<int>(g_mods.size());
    }

    g_mods.clear();
    for (ModFactoryFn fn : Factories()) {
        if (auto mod = fn()) {
            g_mods.push_back(std::move(mod));
        }
    }

    std::sort(g_mods.begin(), g_mods.end(), [](const auto& a, const auto& b) {
        if (a->Priority() != b->Priority()) return a->Priority() < b->Priority();
        return std::string(a->Id()) < std::string(b->Id());
    });

    int activeCount = 0;
    for (auto& mod : g_mods) {
        ModHealthRecord rec;
        rec.modId = mod->Id();
        rec.displayName = mod->DisplayName();
        try {
            const int before = CommandRegistry::Count();
            ModActivationResult res = mod->Activate(ctx);
            rec.status = res.status;
            rec.installedHooks = res.installedHooks;
            rec.registeredActions = CommandRegistry::Count() - before;
            rec.detail = res.detail;
            if (res.status == ModHealthStatus::Active || res.status == ModHealthStatus::Degraded) {
                ++activeCount;
            }
            Diagnostics::LogFormat("[ModManager] Mod '%s' -> %s (%s)",
                                   rec.modId.c_str(),
                                   Diagnostics::StatusToString(rec.status),
                                   rec.detail.c_str());
        } catch (const std::exception& ex) {
            rec.status = ModHealthStatus::Failed;
            rec.detail = std::string("exception: ") + ex.what();
            HookRegistry::DisableModHooks(mod->Id(), true);
            Diagnostics::LogFormat("[ModManager] Mod '%s' exception: %s", rec.modId.c_str(), ex.what());
        } catch (...) {
            rec.status = ModHealthStatus::Failed;
            rec.detail = "unknown exception";
            HookRegistry::DisableModHooks(mod->Id(), true);
            Diagnostics::LogFormat("[ModManager] Mod '%s' unknown exception", rec.modId.c_str());
        }
        Diagnostics::ReportModHealth(rec);
    }

    g_active.store(true, std::memory_order_release);

    // 首次启动同步派发当前配置快照给所有 Mod
    StateStore::DispatchCurrentSnapshotTo([](const StateSnapshot& snap) {
        for (auto& mod : g_mods) {
            try {
                mod->OnStateChanged(snap);
            } catch (...) {
            }
        }
    });

    StateStore::Subscribe([](const StateSnapshot& snap) {
        ModManager::NotifyStateChanged(snap);
    });

    Diagnostics::WriteHealthReportFile();
    return activeCount;
}

void ModManager::NotifyStateChanged(const StateSnapshot& state) {
    std::lock_guard<std::mutex> lock(g_modMutex);
    for (auto& mod : g_mods) {
        try {
            mod->OnStateChanged(state);
        } catch (...) {
        }
    }
}

void ModManager::ShutdownAll(bool isProcessTerminating) {
    std::lock_guard<std::mutex> lock(g_modMutex);
    if (!g_active.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    for (auto it = g_mods.rbegin(); it != g_mods.rend(); ++it) {
        try {
            (*it)->Shutdown(isProcessTerminating);
        } catch (...) {
        }
    }
    HookRegistry::ShutdownAll(isProcessTerminating);
    g_mods.clear();
}

bool ModManager::IsActive() noexcept {
    return g_active.load(std::memory_order_acquire);
}

} // namespace rmf
