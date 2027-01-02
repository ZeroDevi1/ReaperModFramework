#include "rmf/native_midi_lane_registry.h"
#include "rmf/mod_api.h"

#include <atomic>
#include <commctrl.h>
#include <objidl.h>
#include <windows.h>
#include <gdiplus.h>

namespace {

std::atomic<bool> g_shutdownDone{false};
ULONG_PTR g_gdiplusToken = 0;

void PerformGracefulShutdown(bool isProcessTerminating) {
    if (g_shutdownDone.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    rmf::Diagnostics::LogFormat("[RMF] Shutting down (processTerminating=%d)", isProcessTerminating ? 1 : 0);
    rmf::SettingsUi::CloseDialog();
    rmf::SettingsUi::ClearSections();
    rmf::NativeMidiLaneRegistry::Shutdown(isProcessTerminating);
    rmf::ModManager::ShutdownAll(isProcessTerminating);
    rmf::ContextServices::Shutdown();
    rmf::Win32DialogObserver::Stop();
    rmf::EventBus::Clear();
    rmf::StateStore::Shutdown();
    rmf::ReaperBridge::Shutdown();
    rmf::Diagnostics::Shutdown();
    if (!isProcessTerminating && g_gdiplusToken != 0) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        g_gdiplusToken = 0;
    }
}

void OnReaperAtExit() {
    PerformGracefulShutdown(false);
}

} // namespace

extern "C" {

REAPER_PLUGIN_DLL_EXPORT int REAPER_PLUGIN_ENTRYPOINT(REAPER_PLUGIN_HINSTANCE hInstance, reaper_plugin_info_t* rec) {
    if (!rec) {
        PerformGracefulShutdown(false);
        return 0;
    }

    if (rec->caller_version != REAPER_PLUGIN_VERSION || !rec->GetFunc) {
        return 0;
    }

    INITCOMMONCONTROLSEX icc = {};
    icc.dwSize = sizeof(icc);
    icc.dwICC = ICC_LISTVIEW_CLASSES | ICC_STANDARD_CLASSES | ICC_BAR_CLASSES;
    InitCommonControlsEx(&icc);

    if (g_gdiplusToken == 0) {
        Gdiplus::GdiplusStartupInput gdipInput;
        Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdipInput, nullptr);
    }

    if (!rmf::ReaperBridge::Initialize(rec, hInstance)) {
        return 0;
    }

    rmf::Diagnostics::Initialize(rmf::ReaperBridge::ResourceDir(), rmf::ReaperBridge::PluginDir());
    rmf::Diagnostics::LogFormat("[RMF] Loaded on REAPER %s", rmf::ReaperBridge::ReaperVersion().c_str());

    rmf::StateStore::Initialize(rmf::ReaperBridge::ResourceDir());
    rmf::HookRegistry::Initialize();
    rmf::Win32DialogObserver::Start(rmf::ReaperBridge::MainThreadId());
    rmf::ContextServices::Initialize();

    rmf::CommandRegistry::Register(
        rmf::ModDomain::NativeUi,
        "RMF_OPEN_SETTINGS",
        "RMF：打开设置",
        []() { rmf::SettingsUi::ShowDialog(); },
        "⚙️  设置...",
        "",
        0);

    rmf::ModContext ctx;
    ctx.selfInstance = hInstance;
    ctx.mainHwnd = rmf::ReaperBridge::MainHwnd();
    ctx.reaperVersion = rmf::ReaperBridge::ReaperVersion();

    const int activeMods = rmf::ModManager::ActivateAll(ctx);
    rmf::Diagnostics::LogFormat("[RMF] Activated %d mods", activeMods);

    if (plugin_register) {
        plugin_register("atexit", reinterpret_cast<void*>(&OnReaperAtExit));
    }

    return 1;
}

} // extern "C"

BOOL WINAPI DllMain(HINSTANCE /*hinstDLL*/, DWORD fdwReason, LPVOID lpReserved) {
    if (fdwReason == DLL_PROCESS_DETACH) {
        PerformGracefulShutdown(lpReserved != nullptr);
    }
    return TRUE;
}
