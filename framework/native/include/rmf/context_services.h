#pragma once

#include "event_bus.h"
#include "reaper_bridge.h"

#include <bitset>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace rmf {

// 平台六大能力域（与架构分层一一对应）
enum class ModDomain : uint8_t {
    Harmony = 0,       // Scale Assistant / Chord Track / Chord Pads / Chord Follow
    MidiEditing = 1,   // MIDI Inspector / Logical Editor / CC Tools / Multi-Track Tools
    Orchestration = 2, // Expression Maps / Articulation Lane / Score Enhancement / Practice Mode
    Workflow = 3,      // Arranger Track / Scratch Pad / Unified Browser / Macro Toolbar / Importers
    Mixing = 4,        // Channel Editor / Macro Controls / Mixer Scenes / FX Browser
    NativeUi = 5,      // Dialog Autofit / Theme Enhancement / Dock Manager / Layout Manager
};

const char* ModDomainName(ModDomain domain) noexcept;

// ============================================================================
// 共享服务 1：Project State（统一工程状态快照，集中 30Hz 采集避免各 Mod 重复轮询）
// ============================================================================
struct ProjectMarkerItem {
    bool isRegion = false;
    double startSec = 0.0;
    double endSec = 0.0;
    int number = 0;
    int colorNative = 0;
    std::string name;

    bool operator==(const ProjectMarkerItem&) const = default;
};

// 统一轨道发送上下文条目（供通道效果链 Sends 竖拖、轨道检查器与 Aux 发送工作流共享）
struct TrackSendInfo {
    int sendIndex = -1;
    MediaTrack* destTrack = nullptr;
    std::string destTrackGuid;
    std::string destTrackName;
    int destTrackColorNative = 0;
    double volume = 1.0; // 线性增益（1.0 = 0 dB）
    double pan = 0.0;    // -1.0 .. +1.0
    bool muted = false;
    int sendMode = 0;    // 0=Post-Fader, 1=Pre-FX, 3=Pre-Fader (Post-FX)
    int midiFlags = 0;
};

struct AuxSendCreateResult {
    MediaTrack* auxTrack = nullptr;
    int fxIndex = -1;
    int createdSends = 0;
    bool wetConfigured = false;
    std::string trackName;
};

struct ProjectSnapshot {
    ReaProject* project = nullptr;
    int stateChangeCount = 0;
    int playState = 0;
    bool isPlaying = false;
    bool isPaused = false;
    bool isRecording = false;
    double playPosSec = 0.0;
    double editCursorSec = 0.0;
    double bpm = 120.0;
    int timeSigNum = 4;
    int timeSigDen = 4;
    int trackCount = 0;
    std::string projectName;
    // Control Surface 驱动选轨与路由，主线程合并变更并定期校准。
    MediaTrack* activeTrack = nullptr;
    std::string activeTrackGuid;
    std::string activeTrackName;
    int activeTrackColorNative = 0;
    int activeTrackFxCount = 0;
    int activeTrackSendCount = 0;
    int selectedTrackCount = 0;
    uint64_t selectionVersion = 0;
    uint64_t sendsVersion = 0;
    uint64_t routingVersion = 0; // FX 链与 MIDI 路由拓扑。单纯电平变化无需重新发现音源。
    uint64_t version = 0;
    uint64_t markersVersion = 0;
    uint64_t itemSelectionVersion = 0;

    double ReferencePositionSec() const noexcept {
        return (isPlaying || isPaused) ? playPosSec : editCursorSec;
    }
};

class ProjectContext {
public:
    static ProjectSnapshot Snapshot();
    // 主线程使用。检查跨帧任务持有的快照是否仍对应宿主当前工程和编辑计数。
    static bool IsCurrent(const ProjectSnapshot& snapshot) noexcept;
    // 绘制时持有只读快照，后续更新不会修改已取出的列表。
    static std::shared_ptr<const std::vector<ProjectMarkerItem>> SharedMarkers();
    static std::vector<ProjectMarkerItem> Markers();
    static std::vector<MediaItem*> SelectedItems();
    static void RefreshNow();

    // 统一活动轨道与多选轨道解析（避免各 Mod 重复实现选中轨 / MIDI 编辑器轨 / 最后触碰轨兜底）
    static HWND ArrangeTrackViewHwnd() noexcept;
    static std::vector<MediaTrack*> SelectedTracks(ReaProject* proj = nullptr);
    static MediaTrack* ResolveActiveTrack(bool preferMidiEditor = false) noexcept;

    // 统一发送路由上下文与原子写操作（Pro Tools Sends 竖拖 + Studio One 一步建 Aux 发送轨共用）
    static std::vector<TrackSendInfo> ActiveTrackSends();
    static std::vector<TrackSendInfo> QueryTrackSends(MediaTrack* track);
    // 连续调整由调用方在整个手势外包裹一个 ScopedUndoBlock。
    static bool SetTrackSendVolume(MediaTrack* track, int sendIndex, double linearVol);
    static bool SetTrackSendMute(MediaTrack* track, int sendIndex, bool muted);
    static bool SetTrackSendMode(MediaTrack* track, int sendIndex, int sendMode);
    static bool RemoveTrackSendAt(MediaTrack* track, int sendIndex);
    static AuxSendCreateResult CreateAuxSendTrack(const std::vector<MediaTrack*>& sourceTracks,
                                                  const std::string& fxQuery,
                                                  double initialSendDb = -6.0,
                                                  bool autoFullWet = true);

    // 绘制热路径直读听感对齐时钟（严格使用 GetPlayPositionEx，禁用超前缓冲 GetPlayPosition2Ex）
    static int LivePlayState(ReaProject* proj = nullptr) noexcept;
    static bool IsPlayheadVisible(int playState) noexcept { return (playState & 3) != 0; }
    static double LivePlayPosSec(ReaProject* proj = nullptr) noexcept;
    static double LiveEditCursorSec(ReaProject* proj = nullptr) noexcept;
    static int ArrangeTimeToX(HWND trackView,
                              double sec,
                              double* outStartSec = nullptr,
                              double* outSpanSec = nullptr) noexcept;
    static std::string TrackGuid(MediaTrack* track);
};

// ============================================================================
// 共享服务 2：Harmony Context（统一和声上下文：调性、音阶、实时和弦、和弦轨时间线）
// ============================================================================
struct TimedChord {
    double startSec = 0.0;
    double endSec = 0.0;
    std::string label;
    int rootPc = 0;
    uint16_t pitchClassMask = 0;
    std::string scaleId = "major";
    std::string quality;
    int bass = -1;

    bool operator==(const TimedChord&) const = default;
};

struct HarmonySnapshot {
    int keyRoot = 0;
    std::string scaleId = "major";
    uint16_t scaleMask = 0x0AB5;
    bool followChordTrack = false;
    bool hasActiveChord = false;
    std::string activeChordLabel;
    int activeChordRoot = 0;
    uint16_t activeChordMask = 0;
    std::string activeChordScaleId = "major";
    double activeChordStartSec = 0.0;
    double activeChordEndSec = 0.0;
    uint64_t version = 0;
    uint64_t timelineVersion = 0;
    uint64_t scaleVersion = 0;
};

class HarmonyContext {
public:
    static HarmonySnapshot Snapshot();
    static std::shared_ptr<const std::vector<TimedChord>> SharedChordTimeline();
    static std::vector<TimedChord> ChordTimeline();
    // 按 [startSec, endSec) 查询，结束点落在空隙时不沿用前一个和弦。
    static bool ChordAtTime(double sec, TimedChord& out);
    static void ResolveEffectiveScale(int& outRootPc, uint16_t& outMask, std::string* outScaleId = nullptr);

    static void SetKeyScale(int rootPc,
                            const std::string& scaleId,
                            uint16_t scaleMask,
                            const std::string& source = {});

    static void SetFollowChordTrack(bool follow, const std::string& source = {});

    // 仅在活动和弦或其时间区间发生变化并已发布事件时返回 true。
    static bool SetActiveChord(bool active,
                               const std::string& label,
                               int rootPc,
                               uint16_t chordMask,
                               const std::string& scaleId,
                               double startSec = 0.0,
                               double endSec = 0.0,
                               const std::string& source = {});

    static void SetChordTimeline(std::vector<TimedChord> timeline, const std::string& source = {});
};

// ============================================================================
// 共享服务 3：MIDI Editor Context（统一 MIDI 编辑器上下文：视图模式、焦点、多轨编辑锁）
// ============================================================================
enum class MidiViewMode : int {
    None = -1,
    PianoRoll = 0,
    NamedNotes = 1,
    EventList = 2,
    Notation = 4,
};

enum class GhostNoteScope : int {
    OverlappingTracks = 0, // 当前区间重叠的其他 MIDI 轨（默认）
    SameFolder = 1,        // 同文件夹内的其他 MIDI 轨
    AllProjectTracks = 2,  // 全工程其他 MIDI 轨
};

struct MidiNoteSelectionSummary {
    int totalNotes = 0;
    int selectedNotes = 0;
    int avgVelocity = 96;
    int minVelocity = 96;
    int maxVelocity = 96;
    double avgLengthQN = 0.5;
    double gridQN = 0.25;
    double swing = 0.0; // -1.0 .. +1.0
    std::string detectedChord;

    bool operator==(const MidiNoteSelectionSummary&) const = default;
};

// 保留宿主 CC 索引和 PPQ，移动 Item 或改变速度时由使用方换算工程时间。
struct MidiBankProgramEvent {
    int index;
    double ppq;
    int status;
    int channel;
    int data1;
    int data2;
};

struct MidiControllerSnapshot {
    std::bitset<128> controllers;
    std::vector<MidiBankProgramEvent> bankPrograms;
};

struct MidiEditorSnapshot {
    HWND editorHwnd = nullptr;
    HWND midiViewHwnd = nullptr;
    HWND pianoViewHwnd = nullptr;
    HWND scoreViewHwnd = nullptr;
    MidiViewMode mode = MidiViewMode::None;
    MediaItem_Take* activeTake = nullptr;
    MediaItem* activeItem = nullptr;
    MediaTrack* activeTrack = nullptr;
    int visibleTakeCount = 0;
    int editableTakeCount = 0;
    bool activeItemOnlyFocus = false;
    bool ghostNotesEnabled = false;
    GhostNoteScope ghostScope = GhostNoteScope::OverlappingTracks;
    uint64_t version = 0;
    uint64_t visibleTakesVersion = 0;
    uint64_t editableTakesVersion = 0;
    uint64_t projectVersion = 0; // 采集 Take 时的 ProjectSnapshot::version
    bool trackListOpen = false;
};

class MidiEditorContext {
public:
    static MidiEditorSnapshot Snapshot();
    static HWND ActiveEditorHwnd() noexcept;
    static std::vector<MediaItem_Take*> VisibleTakes();
    static std::vector<MediaItem_Take*> EditableTakes();
    // 编辑器刚打开时可见列表可能在下一帧才稳定，仅刷新 Take，无需强制重扫子窗口。
    static void RefreshTakes();
    // 主线程按需获取未静音的控制器与 Bank/Program 事件，写入前后应丢弃旧索引。
    static std::shared_ptr<const MidiControllerSnapshot> Controllers(MediaItem_Take* take);
    static void InvalidateControllers(MediaItem_Take* take);

    static bool IsActiveItemOnlyFocus() noexcept;
    static void SetActiveItemOnlyFocus(bool enabled, bool applyNow = true);
    static void ApplyActiveItemOnlyFocus(HWND editorHwnd);
    static bool UnlockAllVisibleEditable(HWND editorHwnd = nullptr);
    static bool IsInInternalSync() noexcept;
    static void SetExplicitMultiItemSession(bool active) noexcept;

    // 共享只读幽灵音符（Ghost Notes）：显示参照轨暗色音符并强制锁定他轨不可编辑
    static bool IsGhostNotesEnabled() noexcept;
    static GhostNoteScope GetGhostNotesScope() noexcept;
    static void SetGhostNotesEnabled(bool enabled, bool applyNow = true);
    static void SetGhostNotesScope(GhostNoteScope scope, bool applyNow = true);
    static bool ToggleGhostNotes();
    static bool ApplyGhostNotes(HWND editorHwnd = nullptr);

    // 共享当前活动 Take 选中音符统计与实时和弦识别（供左侧 MIDI 检查器 / 和弦轨 / 音阶助理共享）
    static MidiNoteSelectionSummary QueryNoteSelection(MediaItem_Take* take = nullptr);

    // 共享多轨可见性 / 可编辑性 / 活动轨同步（基于官方 Action ID，零 AOB 脆性）
    static bool SyncVisibleItems(HWND editorHwnd, const std::vector<MediaItem*>& items);
    static bool SyncEditableItems(HWND editorHwnd, const std::vector<MediaItem*>& items);
    static bool LockOtherTracksReadOnly(HWND editorHwnd, bool includeSameTrackItems = true);
    static bool ActivateItemInEditor(HWND editorHwnd, MediaItem* targetItem, bool preserveMultiEdit = true);
    static bool ActivateTrackInEditor(HWND editorHwnd, MediaTrack* track);
    static void NotifyManualColorModeChange() noexcept;
    static void RefreshNow();
};

// ============================================================================
// 共享服务 4：Command Registry（按领域集中登记与检索动作命令）
// ============================================================================
struct RegisteredCommand {
    ModDomain domain = ModDomain::Workflow;
    std::string idStr;
    int commandId = 0;
    int sectionId = 0;
};

class CommandRegistry {
public:
    // 主分区无状态命令自动以 <id>_MIDI 注册到钢琴卷帘，返回值仍是原分区的命令 ID。
    static int Register(ModDomain domain,
                        const std::string& idStr,
                        const std::string& description,
                        std::function<void()> callback,
                        const std::string& menuLabel = {},
                        const std::string& menuGroup = {},
                        int sectionId = 0,
                        std::function<int()> toggleState = nullptr);

    // 已有独立 MIDI ID、菜单或双分区开关时显式配对，返回成功注册的动作数。
    static int RegisterPair(ModDomain domain, const std::string& mainId, const std::string& midiId,
                            const std::string& description, std::function<void()> callback,
                            const std::string& menuLabel, const std::string& menuGroup,
                            std::function<int()> toggleState = nullptr, bool midiMenu = false);

    static int Count();
    static int LookupCommandId(const std::string& idStr);
    static std::vector<RegisteredCommand> ListByDomain(ModDomain domain);
    static void Clear();
};

// ============================================================================
// 共享服务 5：Articulation Context（跨 Mod 共享轨道演奏法时间线：表达映射 -> 垂直乐谱/编曲）
// ============================================================================
struct TimedArticulation {
    double startSec = 0.0;
    double endSec = 0.0;
    std::string name;
    std::string shortName;
    uint32_t colorRgb = 0x58A6FF;
};

class ArticulationContext {
public:
    static void SetTrackArticulations(const std::string& trackGuid,
                                      std::vector<TimedArticulation> items,
                                      const std::string& source = {});
    static std::vector<TimedArticulation> TrackArticulations(const std::string& trackGuid);
    static void ClearAll();
    static uint64_t Version() noexcept;
};

// ============================================================================
// 共享服务 6：MIDI Device Context（跨 Mod 共享实时 MIDI 硬件在线状态与热插拔版本）
// ============================================================================
struct MidiDeviceSnapshot {
    int onlineInputs = 0;
    int enabledInputs = 0;
    int onlineOutputs = 0;
    int enabledOutputs = 0;
    std::string lastEventSummary;
    std::string lastStatusReason;
    uint64_t version = 0;
};

class MidiDeviceContext {
public:
    static MidiDeviceSnapshot Snapshot();
    static void SetLastInput(const std::string& summary);
    static void Update(int onlineIn,
                       int enabledIn,
                       int onlineOut,
                       int enabledOut,
                       const std::string& lastEvent,
                       const std::string& reason,
                       bool publishEvent = false);
    static void Clear();
};

// ============================================================================
// 共享服务 7：Native UI（跨 Mod 复用的 Win32/DWM 暗色主题、DPI 与图标工具）
// ============================================================================
class NativeUi {
public:
    // TPM_NONOTIFY 菜单不会可靠地通知编辑器窗口，显示前主动处理整棵菜单。
    using PopupHandler = void (*)(HWND, HMENU);
    static void SetPopupHandler(PopupHandler handler) noexcept;
    static void PreparePopup(HWND owner, HMENU menu);
    static void ApplyDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept;
    static void ApplyDarkTitleBar(HWND hwnd) noexcept;
    static double GetDpiScale(HWND hwnd) noexcept;
    static HICON ResolveAppIcon(bool smallIcon) noexcept;
    static void ApplyDarkListViewHeader(HWND listView) noexcept;
};

// 生命周期控制（由 dllmain 统一启停）
class ContextServices {
public:
    static void Initialize();
    static void Shutdown();
};

} // namespace rmf
