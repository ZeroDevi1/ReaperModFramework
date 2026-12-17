#include "rmf/mod_api.h"

#include <atomic>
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

bool IsAudioTake(MediaItem_Take* take) noexcept {
    if (!take) return false;
    if (TakeIsMIDI && TakeIsMIDI(take)) return false;
    if (!GetMediaItemTake_Source) return false;
    PCM_source* src = GetMediaItemTake_Source(take);
    if (!src) return false;
    if (GetMediaSourceType) {
        char typeBuf[64] = {};
        GetMediaSourceType(src, typeBuf, static_cast<int>(sizeof(typeBuf)));
        if (typeBuf[0] == '\0' ||
            std::strcmp(typeBuf, "MIDI") == 0 ||
            std::strcmp(typeBuf, "MIDIPOOL") == 0 ||
            std::strcmp(typeBuf, "CLICK") == 0 ||
            std::strcmp(typeBuf, "EMPTY") == 0) {
            return false;
        }
    }
    return true;
}

bool HasAudioTake(MediaItem* item) noexcept {
    if (!item || !CountTakes || !GetTake) return false;
    const int n = CountTakes(item);
    for (int i = 0; i < n; ++i) {
        if (IsAudioTake(GetTake(item, i))) return true;
    }
    return false;
}

bool NeedsFollowTempoUpdate(MediaItem* item, bool preservePitch, bool force) noexcept {
    if (!item || !GetMediaItemInfo_Value || !HasAudioTake(item)) return false;

    const double itemMode = GetMediaItemInfo_Value(item, "C_BEATATTACHMODE");
    if (!force) {
        // 仅自动接管仍继承工程默认的音频对象，不覆盖用户显式设定的时间基准
        if (itemMode >= -0.5) return false;
        if (GetMediaItem_Track && GetMediaTrackInfo_Value) {
            if (MediaTrack* tr = GetMediaItem_Track(item)) {
                if (GetMediaTrackInfo_Value(tr, "C_BEATATTACHMODE") >= -0.5) return false;
            }
        }
        return true;
    }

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
            if (NeedsFollowTempoUpdate(item, preservePitch, force)) {
                targets.push_back(item);
            }
        }
    } else {
        if (!CountMediaItems || !GetMediaItem) return;
        const int cnt = CountMediaItems(proj);
        targets.reserve(static_cast<size_t>((cnt > 0) ? cnt : 0));
        for (int i = 0; i < cnt; ++i) {
            MediaItem* item = GetMediaItem(proj, i);
            if (NeedsFollowTempoUpdate(item, preservePitch, force)) {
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
        if (!item || !HasAudioTake(item)) continue;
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

void SyncDefaultAudioItemsIfEnabled() {
    if (!g_enabled.load(std::memory_order_acquire)) return;
    if (ProjectContext::Snapshot().isRecording) return;
    ApplyFollowTempoToItems(nullptr, false, false, "RMF：音频跟随速度");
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
            ReaperBridge::PostUiTask([]() { SyncDefaultAudioItemsIfEnabled(); });
        });

        ReaperBridge::PostUiTask([]() { SyncDefaultAudioItemsIfEnabled(); });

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
        if (!wasEnabled && nowEnabled) {
            ReaperBridge::PostUiTask([]() { SyncDefaultAudioItemsIfEnabled(); });
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (projEvtToken_ != 0) {
            EventBus::Unsubscribe(projEvtToken_);
            projEvtToken_ = 0;
        }
    }

private:
    EventBus::Token projEvtToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::AudioTempoSyncMod)
