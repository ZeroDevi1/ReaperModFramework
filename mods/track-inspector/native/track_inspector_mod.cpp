#include "rmf/action_mod.h"

namespace rmf::mods {
namespace {
MediaTrack* Selected() {
    const auto sel = ProjectContext::SelectedTracks();
    if (sel.size() == 1) return sel.front();
    Report("请选择一条轨道");
    return nullptr;
}

void Delay() {
    auto track = Selected();
    if (!track) return;
    int flags = int(GetMediaTrackInfo_Value(track, "I_PLAY_OFFSET_FLAG"));
    double current = GetMediaTrackInfo_Value(track, "D_PLAY_OFFSET");
    auto value = AskNumber("播放偏移", flags & 2 ? "采样数" : "毫秒",
                           flags & 2 ? current : current * 1000, -100000, 100000, (flags & 2) != 0);
    if (!value) return;
    ScopedUndoBlock undo("RMF：轨道播放偏移");
    SetMediaTrackInfo_Value(track, "I_PLAY_OFFSET_FLAG", flags & ~1);
    SetMediaTrackInfo_Value(track, "D_PLAY_OFFSET", flags & 2 ? *value : *value / 1000);
    UpdateArrange();
}

void Transpose() {
    auto track = Selected();
    if (!track) return;
    std::vector<MediaItem_Take*> takes;
    for (int i = 0; i < CountTrackMediaItems(track); ++i) {
        auto item = GetTrackMediaItem(track, i);
        if (int(GetMediaItemInfo_Value(item, "C_LOCK")) & 1) return Report("轨道含锁定对象");
        if (auto take = GetActiveTake(item)) takes.push_back(take);
    }
    if (takes.empty()) return Report("轨道为空");
    auto delta = AskNumber("整轨移调", "半音增量", 0, -48, 48, true);
    if (!delta || !*delta) return;
    ScopedUndoBlock undo("RMF：整轨移调");
    for (auto take : takes)
        SetMediaItemTakeInfo_Value(take, "D_PITCH", GetMediaItemTakeInfo_Value(take, "D_PITCH") + *delta);
    UpdateArrange();
}

void Popup(const char* name) {
    auto track = Selected();
    if (!track) return;
    POINT point{};
    GetCursorPos(&point);
    ShowPopupMenu(name, point.x, point.y, ReaperBridge::MainHwnd(), track, 0, 0);
}

class Inspector : public ActionMod {
public:
    const char* Id() const noexcept override { return "track-inspector"; }
    const char* DisplayName() const noexcept override { return "轨道检查器"; }
    ModDomain Domain() const noexcept override { return ModDomain::Mixing; }
    int Priority() const noexcept override { return 33; }
    const char* MenuIcon() const noexcept override { return "🎚️"; }
    void BindActions() override {
        Bind("RMF_TRACK_OFFSET", "播放偏移…", Delay, {}, "⏱️");
        Bind("RMF_TRACK_PITCH", "整轨移调…", Transpose, {}, "🎹");
        Bind("RMF_TRACK_FX", "打开 FX 链", [] { if (auto t = Selected()) TrackFX_Show(t, 0, 1); }, {}, "🔌");
        Bind("RMF_TRACK_INPUT", "选择输入", [] { Popup("track_input"); }, {}, "🎙️");
        Bind("RMF_TRACK_ROUTING", "发送与输出", [] { Popup("track_routing"); }, {}, "🔀");
        if (CommandRegistry::LookupCommandId("RMF_FOLLOW_APPLY") > 0)
            Bind("RMF_TRACK_FOLLOW", "应用和弦跟随", [] {
                int cmd = CommandRegistry::LookupCommandId("RMF_FOLLOW_APPLY");
                if (cmd > 0) Main_OnCommandEx(cmd, 0, nullptr);
            }, {}, "🎼");
        Context("Track control panel context");
        Context("Mixer context");
    }
};
RMF_REGISTER_MOD(Inspector)
}
}
