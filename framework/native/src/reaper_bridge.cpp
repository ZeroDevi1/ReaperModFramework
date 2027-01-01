#define REAPERAPI_IMPLEMENT
#include "rmf/reaper_bridge.h"

#include "rmf/diagnostics.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace rmf {
namespace {

HINSTANCE g_selfInst = nullptr;
HWND g_mainHwnd = nullptr;
DWORD g_mainThreadId = 0;
std::wstring g_resourceDir;
std::wstring g_pluginDir;
std::string g_reaperVersion;
void* (*g_getReaperFunc)(const char*) = nullptr;

std::mutex g_bridgeMutex;
std::vector<ActionEntry> g_actions;
std::map<std::string, std::vector<std::string>> g_contextGroups;
struct TimerEntry {
    TimerEntry(uint64_t id, std::function<void()> fn, unsigned interval)
        : token(id), callback(std::move(fn)), intervalMs(interval) {}
    uint64_t token;
    std::function<void()> callback;
    unsigned intervalMs;
    ULONGLONG nextDue = 0; // 仅由主线程派发时推进，跳过错过的周期。
    std::atomic<bool> cancelled{false};
};
using TimerList = std::vector<std::shared_ptr<TimerEntry>>;
auto g_timers = std::make_shared<TimerList>();
std::multimap<ULONGLONG, std::pair<uint64_t, std::function<void()>>> g_delayedTasks;
std::deque<std::function<void()>> g_uiTasks;
std::atomic<uint64_t> g_nextTimerToken{1};
std::atomic<bool> g_bridgeActive{false};
HMENU g_rmfSubMenu = nullptr;

bool OnCommand2(KbdSectionInfo* /*sec*/, int command, int /*val*/, int /*val2*/, int /*relmode*/, HWND /*hwnd*/) {
    std::function<void()> cb;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        for (const auto& a : g_actions) {
            if (a.commandId == command) {
                cb = a.callback;
                break;
            }
        }
    }
    if (cb) {
        cb();
        return true;
    }
    return false;
}

int OnToggleAction(int commandId) {
    std::function<int()> fn;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        for (const auto& a : g_actions) {
            if (a.commandId == commandId) {
                fn = a.toggleState;
                break;
            }
        }
    }
    if (fn) {
        return fn();
    }
    return -1;
}

void RebuildRmfSubMenu(HMENU subMenu) {
    while (GetMenuItemCount(subMenu) > 0) {
        DeleteMenu(subMenu, 0, MF_BYPOSITION);
    }

    std::vector<ActionEntry> copy;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        copy = g_actions;
    }

    // 按 menuGroup 分组输出，顶层项在前，其余分组按分隔线排列
    std::vector<std::string> groupOrder;
    std::map<std::string, std::vector<const ActionEntry*>> grouped;
    for (const auto& a : copy) {
        if (a.menuLabel.empty() || a.sectionId != 0) continue;
        if (grouped.find(a.menuGroup) == grouped.end()) {
            groupOrder.push_back(a.menuGroup);
        }
        grouped[a.menuGroup].push_back(&a);
    }

    // 让空分组（顶层入口，如 Settings）排在最前面
    std::stable_sort(groupOrder.begin(), groupOrder.end(),
                     [](const std::string& a, const std::string& b) {
                         return a.empty() && !b.empty();
                     });

    bool hasTopItems = false;
    bool addedSeparator = false;
    for (const auto& grp : groupOrder) {
        if (grp.empty()) {
            for (const ActionEntry* a : grouped[grp]) {
                UINT flags = MF_STRING;
                if (a->toggleState && a->toggleState() == 1) {
                    flags |= MF_CHECKED;
                }
                std::wstring label = ReaperBridge::Utf8ToWide(a->menuLabel);
                AppendMenuW(subMenu, flags, static_cast<UINT_PTR>(a->commandId), label.c_str());
                hasTopItems = true;
            }
            continue;
        }

        if (hasTopItems && !addedSeparator) {
            AppendMenuW(subMenu, MF_SEPARATOR, 0, nullptr);
            addedSeparator = true;
        }

        HMENU grpMenu = CreatePopupMenu();
        if (!grpMenu) continue;
        for (const ActionEntry* a : grouped[grp]) {
            UINT flags = MF_STRING;
            if (a->toggleState && a->toggleState() == 1) {
                flags |= MF_CHECKED;
            }
            std::wstring label = ReaperBridge::Utf8ToWide(a->menuLabel);
            AppendMenuW(grpMenu, flags, static_cast<UINT_PTR>(a->commandId), label.c_str());
        }
        std::wstring grpLabel = ReaperBridge::Utf8ToWide(grp);
        AppendMenuW(subMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(grpMenu), grpLabel.c_str());
    }
}

void OnHookCustomMenu(const char* menustr, HMENU hMenu, int flag) {
    if (!menustr || !hMenu) return;
    if (std::strcmp(menustr, "Main extensions") != 0) {
        auto found = g_contextGroups.find(menustr);
        if (found == g_contextGroups.end()) return;
        const int section = std::strncmp(menustr, "MIDI ", 5) == 0 ? 32060 : 0;
        for (const auto& group : found->second) {
            if (flag == 1) {
                for (const auto& entry : g_actions) {
                    if (entry.sectionId != section || entry.menuGroup != group || !entry.toggleState) continue;
                    CheckMenuItem(hMenu, entry.commandId, MF_BYCOMMAND |
                                  (entry.toggleState() == 1 ? MF_CHECKED : MF_UNCHECKED));
                }
                continue;
            }
            HMENU sub = CreatePopupMenu();
            if (!sub) continue;
            for (const auto& entry : g_actions) {
                if (entry.sectionId != section || entry.menuGroup != group || entry.menuLabel.empty()) continue;
                AppendMenuW(sub, MF_STRING, entry.commandId, ReaperBridge::Utf8ToWide(entry.menuLabel).c_str());
            }
            if (!GetMenuItemCount(sub) || !AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(sub),
                                                      ReaperBridge::Utf8ToWide(group).c_str())) DestroyMenu(sub);
        }
        return;
    }

    if (flag == 0) {
        // 初次构造 Extensions 菜单
        g_rmfSubMenu = CreatePopupMenu();
        RebuildRmfSubMenu(g_rmfSubMenu);
        AppendMenuW(hMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(g_rmfSubMenu), L"⚙️  ReaperModFramework");
    } else if (flag == 1 && g_rmfSubMenu) {
        // 每次展开前刷新勾选状态与动态项
        RebuildRmfSubMenu(g_rmfSubMenu);
    }
}

void OnReaperTimer() {
    if (!g_bridgeActive.load(std::memory_order_acquire)) {
        return;
    }

    // 1. 排空跨线程 UI 任务
    std::deque<std::function<void()>> tasks;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        tasks.swap(g_uiTasks);
    }
    for (auto& t : tasks) {
        if (t) {
            try {
                t();
            } catch (...) {
            }
        }
    }

    // 周期回调按注册顺序执行。仅在派发中增删回调时复制列表。
    std::shared_ptr<const TimerList> timers;
    {
        std::lock_guard<std::mutex> lock(g_bridgeMutex);
        timers = g_timers;
    }
    const auto frameStart = GetTickCount64();
    for (const auto& timer : *timers) {
        if (timer->cancelled.load(std::memory_order_acquire) || timer->nextDue > frameStart) continue;
        timer->nextDue = frameStart + timer->intervalMs;
        try {
            timer->callback();
        } catch (...) {
        }
    }
    timers.reset();

    // 在上下文采集后运行到期任务，回调可取消后续任务。新任务最早下一帧执行。
    const auto now = GetTickCount64();
    for (;;) {
        std::function<void()> task;
        {
            std::lock_guard<std::mutex> lock(g_bridgeMutex);
            const auto it = g_delayedTasks.begin();
            if (it == g_delayedTasks.end() || it->first > now) break;
            task = std::move(it->second.second);
            g_delayedTasks.erase(it);
        }
        try {
            task();
        } catch (...) {
        }
    }
}

} // namespace

bool ReaperBridge::Initialize(reaper_plugin_info_t* rec, HINSTANCE selfInst) {
    if (!rec || !rec->GetFunc) {
        return false;
    }
    if (REAPERAPI_LoadAPI(rec->GetFunc) > 0) {
        return false;
    }

    g_selfInst = selfInst;
    g_getReaperFunc = rec->GetFunc;
    g_mainHwnd = rec->hwnd_main ? rec->hwnd_main : (GetMainHwnd ? GetMainHwnd() : nullptr);
    g_mainThreadId = GetCurrentThreadId();

    const char* resPath = GetResourcePath ? GetResourcePath() : nullptr;
    g_resourceDir = resPath ? Utf8ToWide(resPath) : L"";

    wchar_t modPath[MAX_PATH] = {};
    if (GetModuleFileNameW(selfInst, modPath, MAX_PATH) > 0) {
        std::wstring full(modPath);
        size_t slash = full.find_last_of(L"\\/");
        g_pluginDir = (slash != std::wstring::npos) ? full.substr(0, slash) : L"";
    }

    const char* ver = GetAppVersion ? GetAppVersion() : nullptr;
    g_reaperVersion = ver ? ver : "unknown";

    g_bridgeActive.store(true, std::memory_order_release);

    if (plugin_register) {
        plugin_register("ext_name", const_cast<char*>("ReaperModFramework"));
        plugin_register("ext_vendor", const_cast<char*>("ReaperModFramework"));
        plugin_register("hookcommand2", reinterpret_cast<void*>(&OnCommand2));
        plugin_register("toggleaction", reinterpret_cast<void*>(&OnToggleAction));
        plugin_register("timer", reinterpret_cast<void*>(&OnReaperTimer));
        if (AddExtensionsMainMenu) {
            AddExtensionsMainMenu();
            plugin_register("hookcustommenu", reinterpret_cast<void*>(&OnHookCustomMenu));
        }
    }
    return true;
}

void ReaperBridge::Shutdown() {
    if (!g_bridgeActive.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    if (plugin_register) {
        plugin_register("-timer", reinterpret_cast<void*>(&OnReaperTimer));
        plugin_register("-hookcustommenu", reinterpret_cast<void*>(&OnHookCustomMenu));
        plugin_register("-toggleaction", reinterpret_cast<void*>(&OnToggleAction));
        plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnCommand2));
    }
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    for (const auto& timer : *g_timers) timer->cancelled.store(true, std::memory_order_release);
    g_timers = std::make_shared<TimerList>();
    g_delayedTasks.clear();
    g_uiTasks.clear();
    g_actions.clear();
    g_contextGroups.clear();
    g_rmfSubMenu = nullptr;
    g_getReaperFunc = nullptr;
}

HINSTANCE ReaperBridge::SelfInstance() noexcept { return g_selfInst; }
HWND ReaperBridge::MainHwnd() noexcept { return g_mainHwnd; }
DWORD ReaperBridge::MainThreadId() noexcept { return g_mainThreadId; }
std::wstring ReaperBridge::ResourceDir() { return g_resourceDir; }
std::wstring ReaperBridge::PluginDir() { return g_pluginDir; }
std::string ReaperBridge::ReaperVersion() { return g_reaperVersion; }
void* ReaperBridge::GetReaperFunc(const char* name) noexcept {
    return (g_getReaperFunc && name) ? g_getReaperFunc(name) : nullptr;
}

void ReaperBridge::AddContextGroup(const std::string& menu, const std::string& group) {
    g_contextGroups[menu].push_back(group);
}

int ReaperBridge::RegisterAction(
    const std::string& idStr,
    const std::string& description,
    std::function<void()> callback,
    const std::string& menuLabel,
    const std::string& menuGroup,
    int sectionId,
    std::function<int()> toggleState) {
    if (!plugin_register || idStr.empty() || description.empty() || !callback) {
        return 0;
    }

    custom_action_register_t reg = {};
    reg.uniqueSectionId = sectionId;
    reg.idStr = idStr.c_str();
    reg.name = description.c_str();
    reg.extra = nullptr;

    const int cmdId = plugin_register("custom_action", &reg);
    if (cmdId <= 0) {
        Diagnostics::LogFormat("[ReaperBridge] RegisterAction failed: %s", idStr.c_str());
        return 0;
    }

    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    g_actions.push_back(ActionEntry{
        cmdId,
        sectionId,
        idStr,
        description,
        menuLabel,
        menuGroup,
        std::move(callback),
        std::move(toggleState),
    });
    return cmdId;
}

uint64_t ReaperBridge::AddTimerCallback(std::function<void()> callback, unsigned intervalMs) {
    if (!callback) return 0;
    const uint64_t tok = g_nextTimerToken.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (g_timers.use_count() > 1) g_timers = std::make_shared<TimerList>(*g_timers);
    g_timers->push_back(std::make_shared<TimerEntry>(tok, std::move(callback), intervalMs));
    return tok;
}

uint64_t ReaperBridge::ScheduleUiTask(unsigned delayMs, std::function<void()> task) {
    if (!task) return 0;
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    if (!g_bridgeActive.load(std::memory_order_acquire)) return 0;
    const auto token = g_nextTimerToken.fetch_add(1, std::memory_order_relaxed);
    const auto due = GetTickCount64() + (std::max)(1u, delayMs);
    g_delayedTasks.emplace(due, std::make_pair(token, std::move(task)));
    return token;
}

void ReaperBridge::RemoveTimerCallback(uint64_t token) {
    if (token == 0) return;
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    const auto delayed = std::find_if(g_delayedTasks.begin(), g_delayedTasks.end(),
                                      [token](const auto& entry) { return entry.second.first == token; });
    if (delayed != g_delayedTasks.end()) {
        g_delayedTasks.erase(delayed);
        return;
    }
    if (g_timers.use_count() > 1) g_timers = std::make_shared<TimerList>(*g_timers);
    // 本帧的派发快照仍持有同一条目，注销后也要阻止尚未运行的回调。
    std::erase_if(*g_timers, [token](const auto& entry) {
        if (entry->token != token) return false;
        entry->cancelled.store(true, std::memory_order_release);
        return true;
    });
}

void ReaperBridge::PostUiTask(std::function<void()> task) {
    if (!task || !g_bridgeActive.load(std::memory_order_acquire)) {
        return;
    }
    std::lock_guard<std::mutex> lock(g_bridgeMutex);
    g_uiTasks.push_back(std::move(task));
}

std::string ReaperBridge::GetProjectExt(const std::string& key, ReaProject* proj) {
    if (!GetProjExtState) return {};
    char buf[4096] = {};
    const int len = GetProjExtState(proj, "ReaperModFramework", key.c_str(), buf, static_cast<int>(sizeof(buf)));
    if (len <= 0) return {};
    return std::string(buf);
}

void ReaperBridge::SetProjectExt(const std::string& key, const std::string& value, ReaProject* proj) {
    if (!SetProjExtState) return;
    SetProjExtState(proj, "ReaperModFramework", key.c_str(), value.c_str());
}

std::wstring ReaperBridge::Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.data(), static_cast<int>(utf8.size()), out.data(), needed);
    return out;
}

std::string ReaperBridge::WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) return {};
    const int needed = WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                                           nullptr, 0, nullptr, nullptr);
    if (needed <= 0) return {};
    std::string out(static_cast<size_t>(needed), '\0');
    WideCharToMultiByte(CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        out.data(), needed, nullptr, nullptr);
    return out;
}

std::wstring ReaperBridge::GetWindowTextWStr(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return {};
    const int len = GetWindowTextLengthW(hwnd);
    if (len <= 0) return {};
    std::wstring buf(static_cast<size_t>(len) + 1, L'\0');
    const int got = GetWindowTextW(hwnd, buf.data(), len + 1);
    buf.resize(got > 0 ? static_cast<size_t>(got) : 0);
    return buf;
}

std::wstring ReaperBridge::GetWindowClassWStr(HWND hwnd) {
    if (!hwnd || !IsWindow(hwnd)) return {};
    wchar_t buf[128] = {};
    const int got = GetClassNameW(hwnd, buf, static_cast<int>(std::size(buf)));
    return (got > 0) ? std::wstring(buf, static_cast<size_t>(got)) : std::wstring{};
}

} // namespace rmf
