#include "rmf/mod_api.h"

#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <vector>

namespace rmf::mods {
namespace {

constexpr int kUndoStateItems = 4;
constexpr const char* kStateEnabledKey = "mod_audio_tempo_sync_enabled";
constexpr const char* kStatePreservePitchKey = "audio_tempo_sync_preserve_pitch";

std::atomic<bool> g_enabled{true};
std::atomic<bool> g_preservePitch{true};
uint64_t g_syncTask = 0;

bool AsciiEqualsIgnoreCase(const char* a, const char* b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        if (std::toupper(static_cast<unsigned char>(*a++)) != std::toupper(static_cast<unsigned char>(*b++))) {
            return false;
        }
    }
    return *a == '\0' && *b == '\0';
}

bool AsciiStartsWithIgnoreCase(const char* s, const char* prefix) noexcept {
    if (!s || !prefix) return false;
    while (*prefix) {
        if (!*s) return false;
        if (std::toupper(static_cast<unsigned char>(*s++)) != std::toupper(static_cast<unsigned char>(*prefix++))) {
            return false;
        }
    }
    return true;
}

enum class TakeKind { Other, Midi, Audio };

TakeKind ClassifyTake(MediaItem_Take* take) noexcept {
    if (!take || !TakeIsMIDI) return TakeKind::Other;
    if (TakeIsMIDI(take)) return TakeKind::Midi;
    if (MIDI_CountEvts) {
        int nc = 0, cc = 0, tc = 0;
        MIDI_CountEvts(take, &nc, &cc, &tc);
        if (nc > 0 || cc > 0 || tc > 0) return TakeKind::Midi;
    }
    if (!GetMediaItemTake_Source || !GetMediaSourceType) return TakeKind::Other;
    PCM_source* src = GetMediaItemTake_Source(take);
    if (!src) return TakeKind::Other;
    if (GetMediaSourceParent) {
        for (int depth = 0; depth < 8; ++depth) {
            PCM_source* parent = GetMediaSourceParent(src);
            if (!parent || parent == src) break;
            src = parent;
        }
    }
    char typeBuf[64] = {};
    GetMediaSourceType(src, typeBuf, static_cast<int>(sizeof(typeBuf)));
    if (AsciiStartsWithIgnoreCase(typeBuf, "MIDI")) return TakeKind::Midi;
    if (typeBuf[0] == '\0' ||
        AsciiEqualsIgnoreCase(typeBuf, "CLICK") ||
        AsciiEqualsIgnoreCase(typeBuf, "EMPTY") ||
        AsciiEqualsIgnoreCase(typeBuf, "SECTION") ||
        AsciiEqualsIgnoreCase(typeBuf, "VIDEO") ||
        AsciiEqualsIgnoreCase(typeBuf, "IMAGE") ||
        AsciiEqualsIgnoreCase(typeBuf, "RPP_PROJECT") ||
        AsciiEqualsIgnoreCase(typeBuf, "LTC") ||
        AsciiEqualsIgnoreCase(typeBuf, "SMPTE") ||
        AsciiEqualsIgnoreCase(typeBuf, "TEXT")) {
        return TakeKind::Other;
    }
    return TakeKind::Audio;
}

bool IsAudioTake(MediaItem_Take* take) noexcept {
    return ClassifyTake(take) == TakeKind::Audio;
}

bool IsPureAudioItem(MediaItem* item) noexcept {
    if (!item || !CountTakes || !GetTake) return false;
    const int n = CountTakes(item);
    if (n <= 0) return false;
    MediaItem_Take* active = GetActiveTake ? GetActiveTake(item) : nullptr;
    if (GetActiveTake && !active) return false;
    bool foundAudio = false;
    for (int i = 0; i < n; ++i) {
        MediaItem_Take* take = GetTake(item, i);
        if (!take) continue;
        // 含任意 MIDI Take 的混合对象不启用自动拉伸，避免误伤乐谱
        const auto kind = ClassifyTake(take);
        if (kind == TakeKind::Midi || (take == active && kind != TakeKind::Audio)) return false;
        if (kind == TakeKind::Audio) foundAudio = true;
    }
    return foundAudio;
}

bool HasItemExtFlag(MediaItem* item, const char* key) noexcept {
    if (!item || !key || !GetSetMediaItemInfo_String) return false;
    char buf[16] = {};
    return GetSetMediaItemInfo_String(item, key, buf, false) && buf[0] == '1';
}

bool HasTrackExtFlag(MediaTrack* tr, const char* key) noexcept {
    if (!tr || !key || !GetSetMediaTrackInfo_String) return false;
    char buf[16] = {};
    return GetSetMediaTrackInfo_String(tr, key, buf, false) && buf[0] == '1';
}

bool IsScoreProtectedItem(MediaItem* item) noexcept {
    if (!item) return false;
    if (HasItemExtFlag(item, "P_EXT:RMF_SCORE_ITEM")) return true;
    if (GetMediaItem_Track) {
        if (MediaTrack* tr = GetMediaItem_Track(item)) {
            if (HasTrackExtFlag(tr, "P_EXT:RMF_SCORE_TRACK") ||
                HasTrackExtFlag(tr, "P_EXT:RMF_CHORD_TRACK") ||
                HasTrackExtFlag(tr, "P_EXT:RMF_LYRIC_TRACK")) {
                return true;
            }
        }
    }
    return false;
}

bool NeedsFollowTempoUpdate(MediaItem* item, bool preservePitch, bool force, bool allowScoreProtected) noexcept {
    if (!item || !GetMediaItemInfo_Value) return false;
    const double itemMode = GetMediaItemInfo_Value(item, "C_BEATATTACHMODE");
    if (!force) {
        // 仅自动接管仍继承工程默认的音频对象，不覆盖用户显式设定的时间基准
        if (itemMode >= -0.5) return false;
        if (GetMediaItem_Track && GetMediaTrackInfo_Value) {
            if (MediaTrack* tr = GetMediaItem_Track(item)) {
                if (GetMediaTrackInfo_Value(tr, "C_BEATATTACHMODE") >= -0.5) return false;
            }
        }
    }
    if (!IsPureAudioItem(item) || (!allowScoreProtected && IsScoreProtectedItem(item))) return false;
    if (!force) return true;
    const double autoStretch = GetMediaItemInfo_Value(item, "C_AUTOSTRETCH");
    if (std::abs(itemMode - 1.0) > 0.1 || std::abs(autoStretch - 1.0) > 0.1) {
        return true;
    }

    if (CountTakes && GetTake && GetMediaItemTakeInfo_Value) {
        const double wantPitch = preservePitch ? 1.0 : 0.0;
        const int n = CountTakes(item);
        for (int i = 0; i < n; ++i) {
            MediaItem_Take* take = GetTake(item, i);
            if (!IsAudioTake(take)) continue;
            if (std::abs(GetMediaItemTakeInfo_Value(take, "B_PPITCH") - wantPitch) > 0.1) {
                return true;
            }
        }
    }
    return false;
}

void ApplyFollowTempoToItems(ReaProject* proj, bool selectedOnly, bool force, const char* undoLabel) {
    if (!SetMediaItemInfo_Value || !GetMediaItemInfo_Value) return;
    const bool preservePitch = g_preservePitch.load(std::memory_order_acquire);
    const double wantPitch = preservePitch ? 1.0 : 0.0;

    std::vector<MediaItem*> targets;
    if (selectedOnly) {
        if (!CountSelectedMediaItems || !GetSelectedMediaItem) return;
        const int cnt = CountSelectedMediaItems(proj);
        targets.reserve(static_cast<size_t>((cnt > 0) ? cnt : 0));
        for (int i = 0; i < cnt; ++i) {
            MediaItem* item = GetSelectedMediaItem(proj, i);
            if (NeedsFollowTempoUpdate(item, preservePitch, force, true)) {
                targets.push_back(item);
            }
        }
    } else {
        if (!CountMediaItems || !GetMediaItem) return;
        const int cnt = CountMediaItems(proj);
        targets.reserve(static_cast<size_t>((cnt > 0) ? cnt : 0));
        for (int i = 0; i < cnt; ++i) {
            MediaItem* item = GetMediaItem(proj, i);
            if (NeedsFollowTempoUpdate(item, preservePitch, force, false)) {
                targets.push_back(item);
            }
        }
    }

    if (targets.empty()) return;

    ScopedUndoBlock undo(undoLabel, proj, kUndoStateItems);
    for (MediaItem* item : targets) {
        SetMediaItemInfo_Value(item, "C_BEATATTACHMODE", 1.0);
        SetMediaItemInfo_Value(item, "C_AUTOSTRETCH", 1.0);
        if (CountTakes && GetTake && SetMediaItemTakeInfo_Value) {
            const int n = CountTakes(item);
            for (int i = 0; i < n; ++i) {
                MediaItem_Take* take = GetTake(item, i);
                if (IsAudioTake(take)) {
                    SetMediaItemTakeInfo_Value(take, "B_PPITCH", wantPitch);
                }
            }
        }
        if (UpdateItemInProject) UpdateItemInProject(item);
    }
    if (UpdateArrange) UpdateArrange();
}

void LockSelectedAudioToTime(ReaProject* proj) {
    if (!CountSelectedMediaItems || !GetSelectedMediaItem || !GetMediaItemInfo_Value || !SetMediaItemInfo_Value) return;
    std::vector<MediaItem*> targets;
    const int cnt = CountSelectedMediaItems(proj);
    for (int i = 0; i < cnt; ++i) {
        MediaItem* item = GetSelectedMediaItem(proj, i);
        if (!item || !IsPureAudioItem(item)) continue;
        const double itemMode = GetMediaItemInfo_Value(item, "C_BEATATTACHMODE");
        const double autoStretch = GetMediaItemInfo_Value(item, "C_AUTOSTRETCH");
        if (std::abs(itemMode) > 0.1 || std::abs(autoStretch) > 0.1) {
            targets.push_back(item);
        }
    }
    if (targets.empty()) return;

    ScopedUndoBlock undo("RMF：音频固定原速", proj, kUndoStateItems);
    for (MediaItem* item : targets) {
        SetMediaItemInfo_Value(item, "C_AUTOSTRETCH", 0.0);
        SetMediaItemInfo_Value(item, "C_BEATATTACHMODE", 0.0);
        if (UpdateItemInProject) UpdateItemInProject(item);
    }
    if (UpdateArrange) UpdateArrange();
}

void QueueAudioSync() {
    if (!g_enabled.load(std::memory_order_acquire) || g_syncTask || ProjectContext::Snapshot().isRecording) return;
    g_syncTask = ReaperBridge::ScheduleUiTask(100, [] {
        g_syncTask = 0;
        const auto project = ProjectContext::Snapshot();
        if (!g_enabled.load(std::memory_order_acquire) || project.isRecording ||
            !ProjectContext::IsCurrent(project)) return;
        ApplyFollowTempoToItems(project.project, false, false, "RMF：音频跟随速度");
    });
}

class AudioTempoSyncMod final : public IMod {
public:
    const char* Id() const noexcept override { return "audio-tempo-sync"; }
    const char* DisplayName() const noexcept override { return "音频跟随速度"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 36; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        g_enabled.store(
            StateStore::GetBool("rmf_master_enabled", true) && StateStore::GetBool(kStateEnabledKey, true),
            std::memory_order_release);
        g_preservePitch.store(StateStore::GetBool(kStatePreservePitchKey, true), std::memory_order_release);

        int actions = 0;
        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_AUDIO_TEMPO_SYNC_TOGGLE",
                "RMF：音频自动跟随速度变速",
                []() {
                    const bool next = !StateStore::GetBool(kStateEnabledKey, true);
                    StateStore::SetBool(kStateEnabledKey, next, true);
                    StateStore::NotifyListeners();
                },
                "⏱️  自动跟随速度变速",
                "⏱️  音频变速",
                0,
                []() -> int { return g_enabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_AUDIO_TEMPO_SYNC_PRESERVE_PITCH",
                "RMF：音频变速保持原调",
                []() {
                    const bool next = !StateStore::GetBool(kStatePreservePitchKey, true);
                    StateStore::SetBool(kStatePreservePitchKey, next, true);
                    StateStore::NotifyListeners();
                },
                "🎵  变速保持原调",
                "⏱️  音频变速",
                0,
                []() -> int { return g_preservePitch.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_AUDIO_TEMPO_SYNC_ALL",
                "RMF：全部音频跟随速度",
                []() { ApplyFollowTempoToItems(nullptr, false, true, "RMF：全部音频跟随速度"); },
                "🔁  全部音频跟随速度",
                "⏱️  音频变速",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_AUDIO_TEMPO_SYNC_SELECTED",
                "RMF：选中音频跟随速度",
                []() { ApplyFollowTempoToItems(nullptr, true, true, "RMF：选中音频跟随速度"); },
                "✅  选中音频跟随速度",
                "⏱️  音频变速",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                ModDomain::Workflow,
                "RMF_AUDIO_TEMPO_SYNC_LOCK_SELECTED",
                "RMF：选中音频固定原速",
                []() { LockSelectedAudioToTime(nullptr); },
                "🔒  选中音频固定原速",
                "⏱️  音频变速",
                0) > 0) {
            ++actions;
        }

        projEvtToken_ = EventBus::Subscribe("project.state_changed", [](const EventPayload&) {
            QueueAudioSync();
        });
        transportToken_ = EventBus::Subscribe("project.transport_changed", [](const EventPayload& ev) {
            if (ev.GetInt("previous_play_state") & 4) QueueAudioSync();
        });
        QueueAudioSync();

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "音频跟随速度",
            "",
            []() { ApplyFollowTempoToItems(nullptr, false, true, "RMF：全部音频跟随速度"); },
            "应用到全部音频",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Auto-apply beats timebase & auto-stretch with pitch preservation to audio items";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool wasEnabled = g_enabled.load(std::memory_order_acquire);
        const bool nowEnabled = IsEnabledInState(state);
        g_enabled.store(nowEnabled, std::memory_order_release);
        g_preservePitch.store(state.GetBool(kStatePreservePitchKey, true), std::memory_order_release);
        if (!nowEnabled) {
            ReaperBridge::RemoveTimerCallback(g_syncTask);
            g_syncTask = 0;
        } else if (!wasEnabled) {
            QueueAudioSync();
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        ReaperBridge::RemoveTimerCallback(g_syncTask);
        g_syncTask = 0;
        EventBus::Unsubscribe(transportToken_);
        if (projEvtToken_ != 0) {
            EventBus::Unsubscribe(projEvtToken_);
            projEvtToken_ = 0;
        }
    }

private:
    EventBus::Token projEvtToken_ = 0;
    EventBus::Token transportToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::AudioTempoSyncMod)
