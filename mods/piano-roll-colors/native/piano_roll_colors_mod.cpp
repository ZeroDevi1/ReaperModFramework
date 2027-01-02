#include "rmf/mod_api.h"
#include "rmf/native_midi_lane_registry.h"
#include "rmf/native_theme.h"

#include <algorithm>
#include <string>
#include <vector>

namespace rmf::mods {
namespace {

constexpr char kEnabled[] = "mod_piano_roll_colors_enabled";
constexpr int kBypassTransforms = 1;
constexpr int kMidiSection = 32060;
constexpr int kByVelocity = 40738;

void UseVelocity(HWND editor) {
    if (editor && MIDIEditor_OnCommand && GetToggleCommandStateEx &&
        GetToggleCommandStateEx(kMidiSection, kByVelocity) != 1)
        MIDIEditor_OnCommand(editor, kByVelocity);
}

// 只沿原生力度杆取色。宿主已经处理循环、过滤器、选中和拖动预览，无需重新枚举 MIDI。
void DrawVelocityBars(void* editor, void* bitmap, int width,
                      const std::vector<NativeMidiLaneRegistry::Lane>& lanes) {
    using namespace NativeMidiLaneRegistry;
    if (lanes.empty() || !g_lice.getPixel || !GetToggleCommandStateEx ||
        GetToggleCommandStateEx(kMidiSection, kByVelocity) != 1) return;
    const auto ms = MidiEditorContext::Snapshot();
    if (ms.mode != MidiViewMode::PianoRoll || ms.editorHwnd != GetEditorHwnd(editor)) return;
    const int dpi = GetEditorDpiScale256(editor);
    const int radius = std::clamp(MulDiv(3, dpi, 256), 3, 10);
    const int maxStem = std::max(2, MulDiv(2, dpi, 256) + 1);
    auto pixel = [bitmap](int x, int y) { return g_lice.getPixel(bitmap, x, y) & 0xffffffu; };
    auto colored = [](uint32_t c) {
        const int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
        return std::max({r, g, b}) - std::min({r, g, b}) >= 24;
    };
    for (const auto& lane : lanes) {
        if (lane.type != -1 || lane.top < 0) continue;
        const int top = lane.top + std::max(6, 9 * dpi / 256);
        const int bottom = lane.top + lane.height;
        const int probe = bottom - radius - 1;
        if (probe <= top + radius) continue;
        for (int x = radius; x < width - radius;) {
            const int start = x++;
            const auto color = pixel(start, probe);
            if (!colored(color)) continue;
            while (x < width && pixel(x, probe) == color) ++x;
            if (x - start > maxStem) continue;
            const int cx = (start + x - 1) / 2;
            if (cx + radius >= width || pixel(cx, bottom - 2) != color) continue;
            const int end = bottom - (pixel(cx, bottom - 1) == color ? 0 : 1);
            // 相邻杆或同一时刻不同力度的叠层保留原生控制点，避免遮住编辑目标。
            bool crowded = false;
            for (int dx = radius; dx <= 2 * radius; ++dx) {
                if ((cx >= dx && colored(pixel(cx - dx, probe))) ||
                    (cx + dx < width && colored(pixel(cx + dx, probe)))) {
                    crowded = true;
                    break;
                }
            }
            if (crowded) continue;
            int y = probe;
            while (y >= top + 4 && pixel(cx, y - 4) == color) y -= 4;
            while (y > top && pixel(cx, y - 1) == color) --y;
            if (y >= probe - radius || (y > top && colored(pixel(cx, y - 1)))) continue;
            // 校验圆头，排除竖直的标记、网格及播放光标。
            const int side = (x - start) / 2 + 1;
            if (pixel(cx - side, y + radius) != color || pixel(cx + side, y + radius) != color) continue;
            g_lice.fillRect(bitmap, cx - radius, y, radius * 2 + 1, end - y, 0xff121314u, 1.0f, 0);
            g_lice.fillRect(bitmap, cx - radius + 1, y + 1, radius * 2 - 1, end - y - 2,
                            0xff000000u | color, 1.0f, 0);
            x = cx + radius + 1;
        }
    }
}

struct ThemeEntry {
    const char* key;
    int value;
    int previous = -1;
    int applied = -1;
};

// REAPER 普通混合模式的透明度以 256 为单位。
constexpr int NormalBlend(int opacity) noexcept {
    return 0x20000 + (opacity << 8);
}

// 仅在切换配色时刷新，包含停靠中的活动编辑器和其他独立编辑器。
void RefreshEditors() {
    theme::InvalidatePalette();
    HWND active = MidiEditorContext::ActiveEditorHwnd();
    if (active) RedrawWindow(active, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
    EnumThreadWindows(ReaperBridge::MainThreadId(), [](HWND hwnd, LPARAM skip) -> BOOL {
        if (hwnd != reinterpret_cast<HWND>(skip) &&
            ReaperBridge::GetWindowClassWStr(hwnd) == L"REAPERmidieditorwnd") {
            RedrawWindow(hwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
        }
        return TRUE;
    }, reinterpret_cast<LPARAM>(active));
}

class PianoRollColorsMod final : public IMod {
public:
    const char* Id() const noexcept override { return "piano-roll-colors"; }
    const char* DisplayName() const noexcept override { return "钢琴卷帘配色 · CubaseLike"; }
    ModDomain Domain() const noexcept override { return ModDomain::NativeUi; }
    int Priority() const noexcept override { return 38; }

    ModActivationResult Activate(const ModContext&) override {
        SettingsUi::RegisterSection({Id(), DisplayName(), {}, {}, {}});
        int actions = CommandRegistry::Register(
            Domain(), "RMF_PIANO_ROLL_COLORS", "RMF：钢琴卷帘配色 · CubaseLike",
            [] {
                StateStore::SetBool(kEnabled, !StateStore::GetBool(kEnabled, true));
                StateStore::NotifyListeners();
            },
            "CubaseLike 配色", "🎹  钢琴卷帘", 0,
            [] { return StateStore::GetBool(kEnabled, true) ? 1 : 0; }) > 0 ? 1 : 0;
        auto velocity = [] {
            HWND editor = MidiEditorContext::ActiveEditorHwnd();
            if (!editor) return;
            MidiEditorContext::NotifyManualColorModeChange();
            UseVelocity(editor);
        };
        const char* name = "RMF：钢琴卷帘按力度着色";
        if (CommandRegistry::Register(Domain(), "RMF_PR_COLOR_VELOCITY", name, velocity,
                                      "按力度着色", "🎹  钢琴卷帘") > 0) ++actions;
        if (CommandRegistry::Register(Domain(), "RMF_PR_COLOR_VELOCITY_MIDI", name, velocity,
                                      {}, {}, kMidiSection) > 0) ++actions;
        editorToken_ = EventBus::Subscribe("midi_editor.changed", [this](const EventPayload&) { OnEditor(); });
        layoutToken_ = EventBus::Subscribe("midi_editor.layout_changed", [this](const EventPayload&) { OnEditor(); });
        modeToken_ = EventBus::Subscribe("midi_editor.mode_changed", [this](const EventPayload&) { OnEditor(); });
        NativeMidiLaneRegistry::Register({&enabled_, DrawVelocityBars});
        themeToken_ = EventBus::Subscribe("native_ui.theme_changed", [this](const EventPayload&) {
            if (enabled_ && themeFile_ != CurrentFile()) Apply();
        });
        return {ModHealthStatus::Active, 0, actions, "CubaseLike MIDI editor colors"};
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        if (next == enabled_) return;
        enabled_ = next;
        if (enabled_) Apply();
        else Restore();
        OnEditor();
    }

    void Shutdown(bool terminating) override {
        EventBus::Unsubscribe(themeToken_);
        EventBus::Unsubscribe(editorToken_);
        EventBus::Unsubscribe(layoutToken_);
        EventBus::Unsubscribe(modeToken_);
        const bool restore = enabled_ && !terminating;
        enabled_ = false;
        if (restore) Restore();
    }

private:
    void OnEditor() {
        const auto ms = MidiEditorContext::Snapshot();
        if (!enabled_ || !ms.editorHwnd || ms.mode != MidiViewMode::PianoRoll) {
            view_ = nullptr;
            return;
        }
        // 只在卷帘初次就绪时设默认值，共编切轨和手动选择保留当前模式。
        if (!ms.activeTake || !ms.midiViewHwnd || ms.midiViewHwnd == view_) return;
        view_ = ms.midiViewHwnd;
        if (!StateStore::GetBool("midi_auto_color_by_track_multitrack", false))
            UseVelocity(ms.editorHwnd);
    }

    static const char* CurrentFile() noexcept {
        const char* path = GetLastColorThemeFile();
        return path ? path : "";
    }

    void Apply() {
        themeFile_ = CurrentFile();
        for (auto& entry : colors_) {
            entry.previous = theme::ReadThemeColor(entry.key);
            entry.applied = -1;
            if (entry.previous == -1 || entry.previous == entry.value) continue;
            entry.applied = SetThemeColor(entry.key, entry.value, kBypassTransforms);
        }
        RefreshEditors();
    }

    void Restore() {
        // 主题刚切换时共享事件可能尚未送达。也不要撤销用户或其他扩展后续的改色。
        if (themeFile_ != CurrentFile()) return;
        for (const auto& entry : colors_) {
            if (entry.applied != -1 && theme::ReadThemeColor(entry.key) == entry.applied)
                SetThemeColor(entry.key, entry.previous, kBypassTransforms);
        }
        RefreshEditors();
    }

    bool enabled_ = false;
    HWND view_ = nullptr;
    EventBus::Token editorToken_ = 0, layoutToken_ = 0, modeToken_ = 0;
    EventBus::Token themeToken_ = 0;
    std::string themeFile_;
    // 音符色只作原生后备色，主题或用户指定的 MIDI 色图仍优先。
    std::vector<ThemeEntry> colors_ = {
        {"midi_trackbg1", RGB(230, 230, 230)},
        {"midi_trackbg2", RGB(206, 206, 206)},
        {"midi_trackbg_outer1", RGB(212, 212, 212)},
        {"midi_trackbg_outer2", RGB(191, 191, 191)},
        {"midi_selpitch1", RGB(216, 216, 216)},
        {"midi_selpitch2", RGB(192, 192, 192)},
        {"midi_selbg", RGB(152, 152, 152)},
        {"midi_selbg_drawmode", NormalBlend(20)},
        {"midi_grid2", RGB(125, 125, 125)},
        {"midi_griddm2", NormalBlend(256)},
        {"midi_grid3", RGB(163, 163, 163)},
        {"midi_griddm3", NormalBlend(256)},
        {"midi_grid1", RGB(208, 208, 208)},
        {"midi_griddm1", NormalBlend(256)},
        {"midioct", RGB(174, 174, 174)},
        {"midi_gridh", RGB(208, 208, 208)},
        {"midi_gridhdm", NormalBlend(256)},
        {"midi_gridhc", RGB(163, 163, 163)},
        {"midi_gridhcdm", NormalBlend(256)},
        {"midi_pkey1", RGB(167, 168, 169)},
        {"midi_pkey2", RGB(18, 19, 20)},
        {"midi_pkey3", RGB(255, 255, 255)},
        {"midi_noteon_flash", RGB(230, 230, 230)},
        {"midi_rulerbg", RGB(114, 91, 229)},
        {"midi_rulerfg", RGB(240, 238, 252)},
        {"midi_leftbg", RGB(36, 38, 39)},
        {"midi_ccbut", RGB(212, 212, 212)},
        {"midi_ccbut_text", RGB(189, 189, 189)},
        {"midi_ccbut_arrow", RGB(212, 212, 212)},
        {"midi_editcurs", RGB(20, 24, 30)},
        {"midi_endpt", RGB(88, 89, 90)},
        {"midi_ofsn", RGB(171, 62, 91)},
        {"midi_ofsnsel", RGB(81, 56, 193)},
        {"midi_notebg", RGB(171, 62, 91)},
        {"midi_notefg", RGB(243, 169, 187)},
        {"midifont_col_light_unsel", RGB(255, 255, 255)},
        {"midifont_col_dark_unsel", RGB(48, 50, 52)},
        {"midifont_col_light", RGB(255, 255, 255)},
        {"midifont_col_dark", RGB(18, 19, 20)},
    };
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::PianoRollColorsMod)
