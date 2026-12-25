#pragma once

#include "event_bus.h"
#include "reaper_bridge.h"

#include <cstdint>
#include <functional>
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
    // 统一活动轨道上下文（集中 30Hz 采集，供检查器/效果链/波形概览等跨 Mod 共享）
    MediaTrack* activeTrack = nullptr;
    std::string activeTrackGuid;
    std::string activeTrackName;
    int activeTrackColorNative = 0;
    int activeTrackFxCount = 0;
    int selectedTrackCount = 0;
    uint64_t selectionVersion = 0;
    uint64_t version = 0;
    uint64_t markersVersion = 0;
};

class ProjectContext {
public:
    static ProjectSnapshot Snapshot();
    static std::vector<ProjectMarkerItem> Markers();
    static void RefreshNow();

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
};

class HarmonyContext {
public:
    static HarmonySnapshot Snapshot();
    static std::vector<TimedChord> ChordTimeline();
    static bool ChordAtTime(double sec, TimedChord& out);
    static void ResolveEffectiveScale(int& outRootPc, uint16_t& outMask, std::string* outScaleId = nullptr);

    static void SetKeyScale(int rootPc,
                            const std::string& scaleId,
                            uint16_t scaleMask,
                            const std::string& source = {});

    static void SetFollowChordTrack(bool follow, const std::string& source = {});

    static void SetActiveChord(bool active,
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
    bool activeItemOnlyFocus = true;
    uint64_t version = 0;
    uint64_t visibleTakesVersion = 0;
};

class MidiEditorContext {
public:
    static MidiEditorSnapshot Snapshot();
    static std::vector<MediaItem_Take*> VisibleTakes();
    static std::vector<MediaItem_Take*> EditableTakes();

    static bool IsActiveItemOnlyFocus() noexcept;
    static void SetActiveItemOnlyFocus(bool enabled, bool applyNow = true);
    static void ApplyActiveItemOnlyFocus(HWND editorHwnd);

    // 共享多轨可见性 / 可编辑性 / 活动轨同步（基于官方 Action ID，零 AOB 脆性）
    static bool SyncVisibleItems(HWND editorHwnd, const std::vector<MediaItem*>& items);
    static bool SyncEditableItems(HWND editorHwnd, const std::vector<MediaItem*>& items);
    static bool LockOtherTracksReadOnly(HWND editorHwnd, bool includeSameTrackItems = true);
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
    static int Register(ModDomain domain,
                        const std::string& idStr,
                        const std::string& description,
                        std::function<void()> callback,
                        const std::string& menuLabel = {},
                        const std::string& menuGroup = {},
                        int sectionId = 0,
                        std::function<int()> toggleState = nullptr);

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
