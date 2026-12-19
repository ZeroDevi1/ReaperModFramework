#include "rmf/item_edit.h"
#include "rmf/music_theory.h"
#include <tuple>

namespace rmf::mods {
namespace {
using namespace ItemEdit;
enum Mode { Off, Parallel, Match, Leading, Bass, Melody };

std::string ModeKey() {
    auto item = GetSelectedMediaItem(nullptr, 0);
    auto track = item ? GetMediaItem_Track(item) : GetSelectedTrack(nullptr, 0);
    return track ? "follow." + ProjectContext::TrackGuid(track) : "";
}

int CurrentMode() {
    auto key = ModeKey();
    return key.empty() ? 0 : std::atoi(ReaperBridge::GetProjectExt(key).c_str());
}

// 为同一和弦上的各声部求严格递增的最低总代价音高组合。
std::vector<int> Lead(const std::vector<Note>& group, const std::vector<int>& previous,
                      uint16_t mask, const PhraseContext::Switches& reserved) {
    constexpr int inf = 1000000;
    std::vector<int> cost(128, 0);
    std::vector<std::vector<int>> back(group.size(), std::vector<int>(128, -1));
    for (size_t i = 0; i < group.size(); ++i) {
        std::vector<int> next(128, inf);
        int best = -1;
        for (int p = 0; p < 128; ++p) {
            if (p && (best < 0 || cost[p - 1] < cost[best])) best = p - 1;
            if (reserved[p] || !(mask & (1 << (p % 12))) || (i && (best < 0 || cost[best] >= inf))) continue;
            next[p] = (i ? cost[best] : 0) + 2 * std::abs(group[i].pitch - p);
            if (i < previous.size()) next[p] += std::abs(p - previous[i]);
            back[i][p] = best;
        }
        cost.swap(next);
    }
    auto best = std::min_element(cost.begin(), cost.end());
    if (*best >= inf) return {};
    int p = int(best - cost.begin());
    std::vector<int> result(group.size());
    for (size_t i = group.size(); i-- > 0;) {
        result[i] = p;
        p = back[i][p];
    }
    return result;
}

void Follow(Mode mode) {
    auto key = ModeKey();
    if (key.empty()) return Report("未选择轨道");
    if (mode == Off) {
        ScopedUndoBlock undo("RMF：关闭和弦跟随");
        ReaperBridge::SetProjectExt(key, "");
        return;
    }
    if (GetPlayStateEx(nullptr) & 4) return Report("正在录音");
    if (CountSelectedMediaItems(nullptr) == 0 && CountSelectedTracks(nullptr) == 1) {
        ScopedUndoBlock undo("RMF：设置和弦跟随模式");
        ReaperBridge::SetProjectExt(key, std::to_string(mode));
        return;
    }
    if (CountSelectedMediaItems(nullptr) != 1) return Report("请选择一个 MIDI Item");
    auto item = GetSelectedMediaItem(nullptr, 0);
    if (!Independent(item)) return Report("需要独立、未锁定的 MIDI 源");
    auto notes = Notes(item);
    std::sort(notes.begin(), notes.end(), [](auto& a, auto& b) {
        return std::tie(a.channel, a.time, a.pitch) < std::tie(b.channel, b.time, b.pitch);
    });
    auto reserved = PhraseContext::ProtectedNotes(GetMediaItem_Track(item));
    auto harmony = HarmonyContext::Snapshot();
    int source = harmony.keyRoot;
    if (mode == Parallel) {
        auto root = AskNumber("平行移调", "源根音 MIDI 编号", 60 + source, 0, 127, true);
        if (!root) return;
        source = int(*root) % 12;
    }
    PitchPlan plan;
    std::vector<int> previous;
    int hits = 0;
    for (size_t i = 0; i < notes.size();) {
        size_t j = i + 1;
        while (j < notes.size() && notes[j].channel == notes[i].channel &&
               std::abs(notes[j].time - notes[i].time) < epsilon) ++j;
        if (!i || notes[i].channel != notes[i - 1].channel) previous.clear();
        TimedChord chord;
        if (HarmonyContext::ChordAtTime(notes[i].time, chord) && chord.pitchClassMask) {
            ++hits;
            std::vector<Note> group(notes.begin() + i, notes.begin() + j);
            int root = chord.rootPc;
            if (mode == Bass) {
                theory::ParsedChord parsed;
                if (theory::ParseChordSymbol(chord.label, parsed) && parsed.bass >= 0) root = parsed.bass;
            }
            int delta = (root - source + 18) % 12 - 6;
            std::vector<int> pitches;
            if (mode == Leading) {
                pitches = Lead(group, previous, chord.pitchClassMask, reserved);
                if (pitches.empty()) return Report("声部超出音域");
            } else {
                for (auto& n : group) {
                    int pitch = n.pitch;
                    if (mode == Parallel) pitch += delta;
                    else if (mode == Melody) {
                        auto scale = theory::FindScaleById(chord.scaleId);
                        pitch = theory::NearestScalePitch(pitch, root, scale ? scale->mask : harmony.scaleMask);
                    } else {
                        auto mask = mode == Bass ? 1 << root : chord.pitchClassMask;
                        int nearest = -1;
                        for (int p = 0; p < 128; ++p)
                            if (!reserved[p] && (mask & (1 << (p % 12))) &&
                                (nearest < 0 || std::abs(p - pitch) < std::abs(nearest - pitch))) nearest = p;
                        pitch = nearest;
                    }
                    pitches.push_back(pitch);
                }
            }
            for (size_t k = 0; k < group.size(); ++k) {
                int p = pitches[k];
                if (p < 0 || p > 127 || reserved[p]) return Report("音高超出范围或占用键位开关");
                if (group[k].pitch != p) plan.emplace_back(group[k].index, p);
            }
            previous = pitches;
        }
        i = j;
    }
    if (!hits) return Report("音符未覆盖有效和弦");
    ScopedUndoBlock undo("RMF：跟随和弦轨");
    if (!plan.empty() && !WritePitches(item, plan)) return Report("音高写入失败");
    ReaperBridge::SetProjectExt(key, std::to_string(mode));
}

class ChordFollow : public ActionMod {
public:
    const char* Id() const noexcept override { return "chord-follow"; }
    const char* DisplayName() const noexcept override { return "跟随和弦轨"; }
    ModDomain Domain() const noexcept override { return ModDomain::Harmony; }
    int Priority() const noexcept override { return 32; }
    const char* MenuIcon() const noexcept override { return "🎼"; }
    void BindActions() override {
        const char* labels[] = {"不跟随", "平行移调", "和弦音匹配", "声部连接", "低音跟随", "旋律跟随"};
        const char* icons[] = {"🚫", "🔀", "🎵", "🎶", "🎹", "✨"};
        for (int i = 0; i <= Melody; ++i)
            Bind("RMF_FOLLOW_" + std::to_string(i), labels[i], [i] { Follow(Mode(i)); },
                 [i] { return CurrentMode() == i; }, icons[i]);
        Bind("RMF_FOLLOW_APPLY", "应用轨道模式", [] {
            int mode = CurrentMode();
            if (mode < Parallel || mode > Melody) return Report("轨道未设置跟随模式");
            if (CountSelectedMediaItems(nullptr) != 1) return Report("请选择一个 MIDI Item");
            Follow(Mode(mode));
        }, {}, "✅");
        Context("Media item context");
        Context("Track control panel context");
        Context("Mixer context");
    }
};
RMF_REGISTER_MOD(ChordFollow)
}
}
