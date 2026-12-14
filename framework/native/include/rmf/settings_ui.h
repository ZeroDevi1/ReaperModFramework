#pragma once

#include <functional>
#include <string>
#include <windows.h>

namespace rmf {

struct SettingsSection {
    std::string modId;
    std::string title;
    std::string description;
    std::function<void()> onQuickAction; // 可选：在设置窗中提供的快捷操作按钮
    std::string quickActionLabel;
};

// 框架统一原生 Win32 设置与健康诊断面板（挂于 Extensions -> ReaperModFramework -> Settings...）
class SettingsUi {
public:
    static void RegisterSection(SettingsSection section);
    static void ClearSections();

    static void ShowDialog();
    static void CloseDialog();
};

} // namespace rmf
