#pragma once
#include "mod_api.h"
#include <cmath>
#include <cstdlib>
#include <cstdio>
#include <optional>

namespace rmf {
inline void Report(const char* message) { ShowMessageBox(message, "ReaperModFramework", 0); }

inline std::optional<double> AskNumber(const char* title, const char* field, double initial,
                                       double low, double high, bool integer = false) {
    char text[64]{};
    snprintf(text, sizeof(text), "%.8g", initial);
    if (!GetUserInputs(title, 1, field, text, sizeof(text))) return {};
    char* end = nullptr;
    double value = std::strtod(text, &end);
    if (end == text || *end || !std::isfinite(value) || value < low || value > high ||
        (integer && std::trunc(value) != value)) {
        Report("数值无效");
        return {};
    }
    return value;
}

// 菜单、快捷键和设置开关使用同一条动作路径。
class ActionMod : public IMod {
    bool enabled = false;
    int count = 0;
protected:
    virtual bool MidiActions() const { return false; }
    virtual const char* MenuIcon() const noexcept { return "🧩"; }
    std::string MenuGroup() const { return std::string(MenuIcon()) + "  " + DisplayName(); }
    virtual void BindActions() = 0;
    void Bind(const std::string& id, const std::string& label, std::function<void()> run,
              std::function<int()> checked = {}, const char* icon = nullptr) {
        auto action = [this, run] { if (enabled) run(); };
        const std::string group = MenuGroup();
        const std::string menuLabel = std::string(icon && *icon ? icon : MenuIcon()) + "  " + label;
        const auto description = std::string("RMF: ") + DisplayName() + " · " + label;
        if (MidiActions())
            count += CommandRegistry::RegisterPair(Domain(), id, id + "_MIDI", description,
                                                   action, menuLabel, group, checked, true);
        else if (CommandRegistry::Register(Domain(), id, description, action, menuLabel, group, 0, checked) > 0)
            ++count;
    }
    void Context(const char* menu) { ReaperBridge::AddContextGroup(menu, MenuGroup()); }
public:
    ModActivationResult Activate(const ModContext&) override {
        BindActions();
        SettingsUi::RegisterSection({Id(), DisplayName(), "", {}, ""});
        return {count ? ModHealthStatus::Active : ModHealthStatus::Degraded, 0, count, "Native actions"};
    }
    void OnStateChanged(const StateSnapshot& state) override { enabled = IsEnabledInState(state); }
};
}
