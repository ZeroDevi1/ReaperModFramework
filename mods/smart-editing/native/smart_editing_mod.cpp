#include "rmf/action_mod.h"

namespace rmf::mods {
namespace {
struct Binding {
    const char* context;
    int flag;
    const char* studio;
    const char* cubase;
};

constexpr Binding bindings[] = {
    {"MM_CTX_ITEM", 0, "Select time", "Select razor edit area"},
    {"MM_CTX_ITEMLOWER", 0, "Move item", "Move item"},
    {"MM_CTX_ITEMEDGE", 0, "Move edge", "Move edge"},
    {"MM_CTX_ITEMEDGE", 4, "Stretch item", "Stretch item"},
    {"MM_CTX_MIDI_NOTE", 0, "Move note", "Move note"},
    {"MM_CTX_MIDI_NOTEEDGE", 0, "Move note edge", "Move note edge"},
    {"MM_CTX_MIDI_NOTE", 1, "Edit note velocity", "Edit note velocity"},
    {"MM_CTX_ENVLANE", 0, "Insert envelope point", "Insert envelope point"},
    {"MM_CTX_ENVSEG", 0, "Edit envelope segment curvature", "Edit envelope segment curvature"},
    {"MM_CTX_ENVSEG", 1, "Move envelope segment", "Move envelope segment"},
    {"MM_CTX_ITEM", 2, "Copy item", "Copy item"},
    {"MM_CTX_ITEMLOWER", 2, "Copy item", "Copy item"},
    {"MM_CTX_MIDI_NOTE", 2, "Copy note", "Copy note"},
    {"MM_CTX_ITEM", 4, "Move item", "Copy item"},
    {"MM_CTX_ITEMLOWER", 4, "Move item", "Copy item"},
    {"MM_CTX_MIDI_NOTE", 4, "Move note", "Copy note"},
};

std::string Current(const Binding& b) {
    char action[256]{};
    GetMouseModifier(b.context, b.flag, action, sizeof(action));
    return action;
}

constexpr auto preset = "smart_editing_profile";

void Apply(int mode) {
    for (auto& b : bindings) {
        auto key = std::string("smart_") + b.context + "_" + std::to_string(b.flag);
        auto current = Current(b);
        auto saved = StateStore::GetString(key);
        auto last = StateStore::GetString(key + "_last");
        if (!mode) {
            if (!saved.empty() && last == current)
                SetMouseModifier(b.context, b.flag, saved.c_str());
            StateStore::RemoveKey(key, false);
            StateStore::RemoveKey(key + "_last", false);
        } else {
            if (saved.empty() || last != current)
                StateStore::SetString(key, current.empty() ? "-1" : current, false);
            SetMouseModifier(b.context, b.flag, mode == 1 ? b.studio : b.cubase);
            StateStore::SetString(key + "_last", Current(b), false);
        }
    }
    StateStore::SetInt(preset, mode, true);
}

class SmartEditing : public ActionMod {
public:
    const char* Id() const noexcept override { return "smart-editing"; }
    const char* DisplayName() const noexcept override { return "智能编辑"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 30; }
    const char* MenuIcon() const noexcept override { return "✨"; }
    void BindActions() override {
        Bind("RMF_SMART_STUDIO", "Studio One", [] { Apply(1); },
             [] { return StateStore::GetInt(preset, 0, 2, 0) == 1; }, "🎹");
        Bind("RMF_SMART_CUBASE", "Cubase", [] { Apply(2); },
             [] { return StateStore::GetInt(preset, 0, 2, 0) == 2; }, "🎼");
        Bind("RMF_SMART_RESTORE", "恢复鼠标设置", [] { Apply(0); }, {}, "🔄");
    }
    void OnStateChanged(const StateSnapshot& state) override {
        ActionMod::OnStateChanged(state);
        if (!IsEnabledInState(state) && state.GetInt(preset, 0, 2, 0))
            ReaperBridge::PostUiTask([] { Apply(0); });
    }
};
RMF_REGISTER_MOD(SmartEditing)
}
}
