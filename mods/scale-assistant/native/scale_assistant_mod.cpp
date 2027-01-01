#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include "rmf/native_midi_lane_registry.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace rmf::mods {
namespace {

enum class ScaleFollowMode : int {
    LockScale = 0,
    FollowChordTrack = 1,
};

// REAPER Windows x64 LICE_pixel 内存布局为 0xAARRGGBB
constexpr uint32_t LiceRgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

using LiceFillRectFn = void (*)(void* dest, int x, int y, int w, int h, uint32_t color, float alpha, int mode);
using LiceLineIntFn = void (*)(void* dest, int x1, int y1, int x2, int y2, uint32_t color, float alpha, int mode, bool aa);
using LiceGetPixelFn = uint32_t (*)(void* bm, int x, int y);
using LiceCreateFontFn = void* (*)();
using LiceDestroyFontFn = void (*)(void* font);
using LiceSetFromHFontFn = void (*)(void* font, HFONT hfont, int flags);
using LiceSetTextColorFn = uint32_t (*)(void* font, uint32_t color);
using LiceDrawTextFn = int (*)(void* font, void* bm, const char* str, int strcnt, RECT* rect, UINT dtFlags);

using DrawPianoRollNoteRowsFn = int64_t(__fastcall*)(
    void* editor, void* liceBmp, int x, int y, int w, int h, char isOuter, char isTimeSel, int mode);
using DrawPianoKeyboardFn = void**(__fastcall*)(void* editor, HWND hwnd, RECT* dirtyRect);
using SnapPitchToScaleFn = uint64_t(__fastcall*)(void* editor, uint32_t pitch);
using YOffsetToPitchFn = int64_t(__fastcall*)(void* editor, int yOffset, int* outRem, char rawIndex);
using GetVelLaneHeightFn = int(__fastcall*)(void* editor, int flag);

struct LiceApi {
    LiceFillRectFn fillRect = nullptr;
    LiceLineIntFn lineInt = nullptr;
    LiceGetPixelFn getPixel = nullptr;
    LiceCreateFontFn createFont = nullptr;
    LiceDestroyFontFn destroyFont = nullptr;
    LiceSetFromHFontFn setFromHFont = nullptr;
    LiceSetTextColorFn setTextColor = nullptr;
    LiceDrawTextFn drawText = nullptr;

    bool Ready() const noexcept { return fillRect != nullptr; }
    bool TextReady() const noexcept { return setTextColor != nullptr && drawText != nullptr; }
    bool CustomFontReady() const noexcept { return createFont && destroyFont && setFromHFont; }
};

struct MidiRenderAbi {
    bool valid = false;
    void* drawNoteRowsAddr = nullptr;
    void* drawKeyboardAddr = nullptr;
    void* snapPitchAddr = nullptr;
    YOffsetToPitchFn yOffsetToPitch = nullptr;
    GetVelLaneHeightFn getVelLaneHeight = nullptr;

    int32_t rowHeightOff = 0;      // MIDIPianoWindow::rowHeight (reaper 7.86: 0x0760)
    int32_t pianoViewStateOff = 0; // MIDIPianoWindow::pianoViewState* (0x05C0)
    int32_t bmpOff = 0;            // PianoViewState::offscreenBitmap* (0x0078)
    int32_t fontOff = 0;           // PianoViewState::liceFont* (0x0090)
    int32_t dpiScaleOff = 0;       // MIDIPianoWindow::dpiScale256 (0x0C24)
    int32_t keySnapOff = 0;        // MIDIPianoWindow::keySnapEnabled (0x0C01)
    int32_t scaleMaskOff = 0;      // MIDIPianoWindow::scaleMask12 (0x0C04)
    int32_t scaleRootOff = 0;      // MIDIPianoWindow::scaleRoot (0x0C08)
    std::string statusDetail;
};

struct ScaleRuntimeState {
    bool enabled = true;
    ScaleFollowMode mode = ScaleFollowMode::LockScale;
    int lockedRoot = 0;
    std::string lockedScaleId = "major";
    uint16_t customMask = 0; // 若来自 REAPER 底部自定义 .ReaScale 且不在内置 16 调式中则保留精确掩码
    int chordRoot = 0;
    std::string chordScaleId = "major";
    std::string chordLabel;
    uint16_t chordMask = 0;
    bool hasActiveChord = false;
    theory::DegreeStyle degreeStyle = theory::DegreeStyle::Roman;
    bool shadeOutOfScaleRows = true;
    bool highlightTonic = true;
    bool highlightChordTones = true;
    bool freeInputMode = true;       // 开启时即使勾选底部「吸附到调式」也允许自由输入调外音（仅变色不强锁）
    bool multiTrackNoteNames = false; // 默认仅活动片段显示音符名 (40956)，避免多轨只读参考时文字重叠
};

struct PackedRenderState {
    bool enabled = false;
    bool shadeOut = true;
    bool highlightTonic = true;
    bool hasChordTones = false;
    bool freeInputMode = true;
    int root = 0;
    theory::DegreeStyle degreeStyle = theory::DegreeStyle::Roman;
    uint16_t scaleMask = 0x0AB5;
    uint16_t chordMask = 0;
};

// 记录每个 MIDI 编辑器实例的精确音符区 Y 范围及底部原生调性栏同步状态（主线程专用，零堆分配）
struct EditorTrackEntry {
    void* editor = nullptr;
    int topY = 0;
    int bottomY = 0;
    bool nativeSyncInit = false;
    int lastNativeRoot = -1;
    uint16_t lastNativeMask = 0;
    uint8_t lastNativeSnap = 0;
};

constexpr size_t kEditorRingSize = 8;

LiceApi g_lice;
MidiRenderAbi g_abi;
HookHandle g_noteRowsHook;
HookHandle g_keyboardHook;
HookHandle g_snapPitchHook;

// 缓存独立大号 SemiBold 琴键音级 LICE 字体（仅在行高缩放变化时重建，热路径零分配）
void* g_whiteDegFont = nullptr;
void* g_blackDegFont = nullptr;
int g_cachedWhiteFontPx = 0;
int g_cachedBlackFontPx = 0;

void* EnsureDegreeFont(void*& slot, int& cachedPx, int desiredPx) noexcept {
    if (!g_lice.CustomFontReady()) return nullptr;
    if (slot && cachedPx == desiredPx) return slot;
    if (!slot) {
        slot = g_lice.createFont();
        if (!slot) return nullptr;
    }
    LOGFONTA lf = {};
    lf.lfHeight = -desiredPx;
    lf.lfWeight = FW_SEMIBOLD;
    lf.lfCharSet = ANSI_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    strcpy_s(lf.lfFaceName, sizeof(lf.lfFaceName), "Segoe UI");
    if (HFONT hf = CreateFontIndirectA(&lf)) {
        // 512 = LICE_FONT_FLAG_OWNS_HFONT，交由 LICE 字体对象自动管理 HFONT 生命周期
        g_lice.setFromHFont(slot, hf, 512);
        cachedPx = desiredPx;
    }
    return slot;
}

void ReleaseDegreeFonts() noexcept {
    if (g_whiteDegFont && g_lice.destroyFont) {
        g_lice.destroyFont(g_whiteDegFont);
    }
    if (g_blackDegFont && g_lice.destroyFont) {
        g_lice.destroyFont(g_blackDegFont);
    }
    g_whiteDegFont = nullptr;
    g_blackDegFont = nullptr;
    g_cachedWhiteFontPx = 0;
    g_cachedBlackFontPx = 0;
}

std::mutex g_saMutex;
ScaleRuntimeState g_saState;
std::atomic<uint64_t> g_packedRenderBits{0};
std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_hooksUnavailable{false};
std::atomic<bool> g_probeStarted{false};
std::atomic<bool> g_probeDone{false};
std::atomic<bool> g_probeSucceeded{false};
MidiRenderAbi g_probedAbi;
std::thread g_probeThread;
std::array<EditorTrackEntry, kEditorRingSize> g_editorTrack = {};
size_t g_editorTrackNext = 0;
ULONGLONG g_lastTickMs = 0;
bool g_multiTrackNoteNamesBootSynced = false;

constexpr int kMidiSectionId = 32060;
constexpr int kCmdActiveItemOnlyNoteNames = 40956; // Options: Display note names and velocity only on the active media item
constexpr int kCmdColorByTrack = 40768;            // Color notes/CC by track custom color
constexpr int kCmdColorByVelocity = 40738;         // Color notes by velocity

void RepaintAllMidiEditors();

HWND FindAnyOpenMidiEditor(bool allowEnumWindows = true) noexcept {
    if (MIDIEditor_GetActive) {
        if (HWND active = MIDIEditor_GetActive(); active && IsWindow(active)) {
            return active;
        }
    }
    if (!allowEnumWindows) return nullptr;
    HWND found = nullptr;
    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (pid != GetCurrentProcessId()) return TRUE;
            const std::wstring cls = ReaperBridge::GetWindowClassWStr(hwnd);
            if (_wcsicmp(cls.c_str(), L"REAPERmidieditorwnd") == 0) {
                *reinterpret_cast<HWND*>(lp) = hwnd;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&found));
    return found;
}

bool IsMultiTrackNoteNamesEffective() noexcept {
    if (GetToggleCommandStateEx) {
        const int activeOnly = GetToggleCommandStateEx(kMidiSectionId, kCmdActiveItemOnlyNoteNames);
        if (activeOnly == 0 || activeOnly == 1) {
            return activeOnly == 0;
        }
    }
    std::lock_guard<std::mutex> lock(g_saMutex);
    return g_saState.multiTrackNoteNames;
}

bool ApplyMultiTrackNoteNamesPreference(bool wantAllTracks, bool force, bool allowEnumWindows = true) {
    if (!GetToggleCommandStateEx || !MIDIEditor_OnCommand) return false;
    HWND ed = FindAnyOpenMidiEditor(allowEnumWindows);
    if (!ed) return false;

    const int activeOnly = GetToggleCommandStateEx(kMidiSectionId, kCmdActiveItemOnlyNoteNames);
    if (activeOnly != 0 && activeOnly != 1) return false;

    const bool currentlyAllTracks = (activeOnly == 0);
    if (currentlyAllTracks != wantAllTracks) {
        if (!force && !wantAllTracks) return true;
        if (MIDIEditor_OnCommand(ed, kCmdActiveItemOnlyNoteNames)) {
            RepaintAllMidiEditors();
            Diagnostics::LogFormat(
                "[ScaleAssistant] 多轨音符名称显示已切换为: %s (MIDI cmd 40956)",
                wantAllTracks ? "全部可见/可编辑轨道" : "仅活动轨道");
        }
    }
    return true;
}

std::vector<MediaItem_Take*> CollectEditableMidiTakes(HWND ed) {
    std::vector<MediaItem_Take*> takes;
    if (!ed) return takes;
    if (MIDIEditor_EnumTakes) {
        for (int idx = 0; idx < 256; ++idx) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(ed, idx, true);
            if (!tk) break;
            if (std::find(takes.begin(), takes.end(), tk) == takes.end()) {
                takes.push_back(tk);
            }
        }
    }
    if (takes.empty() && MIDIEditor_GetTake) {
        if (MediaItem_Take* tk = MIDIEditor_GetTake(ed)) {
            takes.push_back(tk);
        }
    }
    return takes;
}

struct EffectiveScale {
    int root = 0;
    uint16_t mask = 0x0AB5;
    std::string scaleId = "major";
    bool fromChord = false;
    std::string chordLabel;
};

EffectiveScale GetEffectiveScaleLocked() {
    EffectiveScale eff;
    if (g_saState.mode == ScaleFollowMode::FollowChordTrack && g_saState.hasActiveChord) {
        eff.root = g_saState.chordRoot;
        eff.scaleId = g_saState.chordScaleId;
        eff.fromChord = true;
        eff.chordLabel = g_saState.chordLabel;
        const auto* def = theory::FindScaleById(eff.scaleId);
        eff.mask = def ? def->mask : theory::AllScales()[0].mask;
    } else {
        eff.root = g_saState.lockedRoot;
        eff.scaleId = g_saState.lockedScaleId;
        eff.fromChord = false;
        if (g_saState.customMask != 0) {
            eff.mask = g_saState.customMask;
        } else {
            const auto* def = theory::FindScaleById(eff.scaleId);
            eff.mask = def ? def->mask : theory::AllScales()[0].mask;
        }
    }
    return eff;
}

void PublishPackedRenderStateLocked() noexcept {
    const EffectiveScale eff = GetEffectiveScaleLocked();
    uint64_t bits = 0;
    if (g_saState.enabled) bits |= (1ull << 0);
    if (g_saState.shadeOutOfScaleRows) bits |= (1ull << 1);
    if (g_saState.highlightTonic) bits |= (1ull << 2);
    if (g_saState.highlightChordTones && g_saState.hasActiveChord && g_saState.chordMask != 0) {
        bits |= (1ull << 3);
    }
    if (g_saState.freeInputMode) bits |= (1ull << 36);
    bits |= (static_cast<uint64_t>(eff.root & 0x0F) << 4);
    bits |= (static_cast<uint64_t>(static_cast<int>(g_saState.degreeStyle) & 0x0F) << 8);
    bits |= (static_cast<uint64_t>(eff.mask & 0x0FFFu) << 12);
    bits |= (static_cast<uint64_t>(g_saState.chordMask & 0x0FFFu) << 24);
    g_packedRenderBits.store(bits, std::memory_order_release);
}

PackedRenderState LoadPackedRenderState() noexcept {
    const uint64_t bits = g_packedRenderBits.load(std::memory_order_acquire);
    PackedRenderState st;
    st.enabled = (bits & (1ull << 0)) != 0;
    st.shadeOut = (bits & (1ull << 1)) != 0;
    st.highlightTonic = (bits & (1ull << 2)) != 0;
    st.hasChordTones = (bits & (1ull << 3)) != 0;
    st.freeInputMode = (bits & (1ull << 36)) != 0;
    st.root = static_cast<int>((bits >> 4) & 0x0F);
    st.degreeStyle = static_cast<theory::DegreeStyle>((bits >> 8) & 0x0F);
    st.scaleMask = static_cast<uint16_t>((bits >> 12) & 0x0FFFu);
    st.chordMask = static_cast<uint16_t>((bits >> 24) & 0x0FFFu);
    return st;
}

EditorTrackEntry& FindOrCreateEditorTrack(void* editor) noexcept {
    for (auto& e : g_editorTrack) {
        if (e.editor == editor) return e;
    }
    EditorTrackEntry& slot = g_editorTrack[g_editorTrackNext % kEditorRingSize];
    ++g_editorTrackNext;
    slot = EditorTrackEntry{};
    slot.editor = editor;
    return slot;
}

void RecordEditorNoteBounds(void* editor, int topY, int bottomY) noexcept {
    EditorTrackEntry& e = FindOrCreateEditorTrack(editor);
    e.topY = topY;
    e.bottomY = bottomY;
}

bool LookupEditorNoteBounds(void* editor, int& outTopY, int& outBottomY) noexcept {
    for (const auto& e : g_editorTrack) {
        if (e.editor == editor && e.bottomY > e.topY) {
            outTopY = e.topY;
            outBottomY = e.bottomY;
            return true;
        }
    }
    return false;
}

// 自动感应 REAPER MIDI 编辑器底部原生「吸附到调式」的主音与调式变更：
// 无论用户在底部下拉框改了 F 大调/小调/任意 .ReaScale，还是在 RMF 工作台/菜单里切换，均以最近一次操作为准即时生效
void SyncNativeEditorScaleIfChanged(void* editor) noexcept {
    if (!editor || g_abi.keySnapOff <= 0 || g_abi.scaleMaskOff <= 0 || g_abi.scaleRootOff <= 0) {
        return;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(editor);
    const uint8_t nativeSnap = *(base + g_abi.keySnapOff);
    const uint16_t nativeMask = static_cast<uint16_t>(*reinterpret_cast<const uint32_t*>(base + g_abi.scaleMaskOff) & 0x0FFFu);
    const int rawRoot = static_cast<int>(*reinterpret_cast<const int8_t*>(base + g_abi.scaleRootOff));
    const int nativeRoot = ((rawRoot % 12) + 12) % 12;

    EditorTrackEntry& track = FindOrCreateEditorTrack(editor);
    bool shouldAdopt = false;
    if (!track.nativeSyncInit) {
        track.nativeSyncInit = true;
        track.lastNativeRoot = nativeRoot;
        track.lastNativeMask = nativeMask;
        track.lastNativeSnap = nativeSnap;
        // 首次打开编辑器时，若底部已开启调性吸附或选了非默认调性，立即对齐底部调性
        if (nativeMask != 0 && (nativeSnap != 0 || nativeRoot != 0 || nativeMask != 0x0AB5u)) {
            shouldAdopt = true;
        }
    } else if (nativeRoot != track.lastNativeRoot || nativeMask != track.lastNativeMask) {
        track.lastNativeRoot = nativeRoot;
        track.lastNativeMask = nativeMask;
        track.lastNativeSnap = nativeSnap;
        if (nativeMask != 0) {
            shouldAdopt = true;
        }
    } else if (nativeSnap != track.lastNativeSnap) {
        track.lastNativeSnap = nativeSnap;
        if (nativeSnap != 0 && nativeMask != 0) {
            shouldAdopt = true;
        }
    }

    if (!shouldAdopt) return;

    // 立即更新热路径原子位（本帧即生效，零延迟）
    uint64_t bits = g_packedRenderBits.load(std::memory_order_acquire);
    bits &= ~(0x0Full << 4);
    bits |= (static_cast<uint64_t>(nativeRoot & 0x0F) << 4);
    bits &= ~(0x0FFFull << 12);
    bits |= (static_cast<uint64_t>(nativeMask & 0x0FFFu) << 12);
    g_packedRenderBits.store(bits, std::memory_order_release);

    // 同步状态并触发兄弟视图（midiview + midipianoview）完整重绘
    ReaperBridge::PostUiTask([nativeRoot, nativeMask]() {
        std::string matchedId;
        for (const auto& sc : theory::AllScales()) {
            if (sc.mask == nativeMask) {
                matchedId = sc.id;
                break;
            }
        }
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.lockedRoot = nativeRoot;
            g_saState.mode = ScaleFollowMode::LockScale;
            if (!matchedId.empty()) {
                g_saState.lockedScaleId = matchedId;
                g_saState.customMask = 0;
            } else {
                g_saState.customMask = nativeMask;
            }
            PublishPackedRenderStateLocked();
        }
        RepaintAllMidiEditors();
        const std::string effectiveId = !matchedId.empty() ? matchedId : "custom";
        HarmonyContext::SetKeyScale(nativeRoot, effectiveId, nativeMask, "scale-assistant");
        HarmonyContext::SetFollowChordTrack(false, "scale-assistant");
        if (!matchedId.empty()) {
            EventBus::Publish("scale_assistant.scale_changed", {
                {"root", std::to_string(nativeRoot)},
                {"scale_id", matchedId},
            });
        }
    });
}

BOOL CALLBACK InvalidateMidiChildProc(HWND child, LPARAM /*lParam*/) {
    const std::wstring txt = ReaperBridge::GetWindowTextWStr(child);
    if (_wcsicmp(txt.c_str(), L"midiview") == 0 || _wcsicmp(txt.c_str(), L"midipianoview") == 0) {
        InvalidateRect(child, nullptr, FALSE);
    }
    return TRUE;
}

BOOL CALLBACK EnumMidiEditorWindowsProc(HWND hwnd, LPARAM active) {
    if (hwnd == reinterpret_cast<HWND>(active)) return TRUE;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != GetCurrentProcessId()) return TRUE;
    const std::wstring cls = ReaperBridge::GetWindowClassWStr(hwnd);
    if (_wcsicmp(cls.c_str(), L"REAPERmidieditorwnd") == 0) {
        EnumChildWindows(hwnd, InvalidateMidiChildProc, 0);
    }
    return TRUE;
}

void RepaintAllMidiEditors() {
    const auto ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd && IsWindow(ms.editorHwnd)) {
        if (ms.midiViewHwnd && ms.pianoViewHwnd &&
            IsChild(ms.editorHwnd, ms.midiViewHwnd) && IsChild(ms.editorHwnd, ms.pianoViewHwnd)) {
            InvalidateRect(ms.midiViewHwnd, nullptr, FALSE);
            InvalidateRect(ms.pianoViewHwnd, nullptr, FALSE);
        } else {
            EnumChildWindows(ms.editorHwnd, InvalidateMidiChildProc, 0);
        }
    }
    EnumWindows(EnumMidiEditorWindowsProc, reinterpret_cast<LPARAM>(ms.editorHwnd));
}

void SaveProjectScaleState() {
    std::ostringstream oss;
    {
        std::lock_guard<std::mutex> lock(g_saMutex);
        oss << (g_saState.mode == ScaleFollowMode::FollowChordTrack ? 1 : 0) << "|"
            << g_saState.lockedRoot << "|"
            << g_saState.lockedScaleId << "|"
            << static_cast<int>(g_saState.degreeStyle);
    }
    const auto value = oss.str();
    if (value == ReaperBridge::GetProjectExt("scale_assistant")) return;
    ScopedUndoBlock undo("RMF：更新工程音阶");
    ReaperBridge::SetProjectExt("scale_assistant", value);
}

void LoadProjectScaleState() {
    const std::string raw = ReaperBridge::GetProjectExt("scale_assistant");
    std::vector<std::string> parts;
    std::istringstream iss(raw);
    std::string tok;
    while (std::getline(iss, tok, '|')) parts.push_back(tok);
    // 空工程和损坏的扩展状态均从默认值开始，避免沿用上一工程的调性。
    ScaleRuntimeState next;
    if (parts.size() >= 3) {
        try {
            next.mode = std::stoi(parts[0]) == 1 ? ScaleFollowMode::FollowChordTrack : ScaleFollowMode::LockScale;
            next.lockedRoot = std::clamp(std::stoi(parts[1]), 0, 11);
            if (theory::FindScaleById(parts[2])) next.lockedScaleId = parts[2];
            if (parts.size() >= 4) {
                next.degreeStyle = static_cast<theory::DegreeStyle>(std::clamp(std::stoi(parts[3]), 0, 3));
            }
        } catch (...) {
            next = {};
        }
    }
    const int root = next.lockedRoot;
    const auto& scId = next.lockedScaleId;
    const bool follow = next.mode == ScaleFollowMode::FollowChordTrack;
    {
        std::lock_guard<std::mutex> lock(g_saMutex);
        g_saState.mode = next.mode;
        g_saState.lockedRoot = root;
        g_saState.lockedScaleId = scId;
        g_saState.degreeStyle = next.degreeStyle;
        g_saState.customMask = 0;
        PublishPackedRenderStateLocked();
    }
    const auto* scObj = theory::FindScaleById(scId);
    HarmonyContext::SetKeyScale(root, scId, scObj ? scObj->mask : 0x0AB5, "scale-assistant");
    HarmonyContext::SetFollowChordTrack(follow, "scale-assistant");
}

constexpr bool kIsBlackKeyPc[12] = {
    false, true, false, true, false, false, true, false, true, false, true, false
};

// 与 reaper_midi.dll 内部 sub_1800C0B58 完全一致的白键上下视觉延伸比例（C/D/E 均分 5 格，F/G/A/B 均分 7 格）
constexpr double kWhiteKeyUpFrac[12] = {
    2.0 / 3.0, 0.0, 1.0 / 3.0, 0.0, 0.0,
    0.75,      0.0, 0.50,      0.0, 0.25, 0.0, 0.0
};
constexpr double kWhiteKeyDownFrac[12] = {
    0.0, 0.0, 1.0 / 3.0, 0.0, 2.0 / 3.0,
    0.0, 0.0, 0.25,      0.0, 0.50, 0.0, 0.75
};

void ComputeVisualPianoKeyY(int pc, int bmpY, int rowH, int& outTop, int& outBottom) noexcept {
    if (kIsBlackKeyPc[pc]) {
        outTop = bmpY - 1;
        outBottom = bmpY + rowH + 2;
    } else {
        outTop = static_cast<int>(static_cast<double>(bmpY) - kWhiteKeyUpFrac[pc] * static_cast<double>(rowH));
        outBottom = static_cast<int>(static_cast<double>(bmpY + rowH) + kWhiteKeyDownFrac[pc] * static_cast<double>(rowH));
    }
}

// ============================================================================
// 原生 LICE Hook #1：钢琴卷帘音高行背景（在竖网格线与所有 MIDI 音符之前绘制）
// ============================================================================
int64_t __fastcall DetourDrawPianoRollNoteRows(
    void* editor,
    void* liceBmp,
    int x,
    int y,
    int w,
    int h,
    char isOuter,
    char isTimeSel,
    int mode) {
    ScopedHookCall guard(g_noteRowsHook);
    auto orig = g_noteRowsHook.Next<DrawPianoRollNoteRowsFn>();
    const int64_t ret = orig(editor, liceBmp, x, y, w, h, isOuter, isTimeSel, mode);

    if (!guard.ShouldRun() || !editor || !liceBmp || w <= 0 || h <= 0) {
        return ret;
    }
    // 仅渲染主钢琴卷帘 (mode == 0) 与内联 MIDI 编辑器 (mode == 1)
    if (mode != 0 && mode != 1) {
        return ret;
    }

    if (mode == 0) {
        RecordEditorNoteBounds(editor, y, y + h);
        const int row = *reinterpret_cast<const int*>(static_cast<const uint8_t*>(editor) + g_abi.rowHeightOff);
        NativeMidiLaneRegistry::ReportNoteRows(editor, h, row, g_abi.yOffsetToPitch);
        SyncNativeEditorScaleIfChanged(editor);
    }

    const PackedRenderState st = LoadPackedRenderState();
    if (!st.enabled || !g_lice.Ready() || !g_abi.yOffsetToPitch) {
        return ret;
    }

    const int rowH = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(editor) + g_abi.rowHeightOff);
    if (rowH <= 0 || rowH > 200) {
        return ret;
    }

    const bool outer = (isOuter != 0);
    const int yEnd = y + h;

    // 单像素探测当前区域底色明暗（1 次内存读取，零开销）：自动区分浅色纸感卷帘 vs 暗色外围/暗色主题
    bool isLightCanvas = false;
    if (g_lice.getPixel) {
        const uint32_t sample = g_lice.getPixel(liceBmp, x + (w > 2 ? 1 : 0), y + (rowH > 2 ? 1 : 0));
        const int sr = static_cast<int>((sample >> 16) & 0xFFu);
        const int sg = static_cast<int>((sample >> 8) & 0xFFu);
        const int sb = static_cast<int>(sample & 0xFFu);
        isLightCanvas = ((sr * 3 + sg * 6 + sb) > 1350);
    }

    if (isLightCanvas) {
        // Studio One / Cubase 风格纯净浅色卷帘（仅区分调内亮白通道 vs 调外柔和冷灰，绝不给主音画整行蓝条）：
        // - 活动片段内部：所有调内行保持干净纸白（调内黑键适度提亮融入亮通道），调外行温和沉灰
        // - 片段外围：保持平静统一浅灰，仅极微弱区分调外，不打扰主视觉
        constexpr uint32_t kLightOutColor = LiceRgb(108, 114, 126);
        constexpr uint32_t kLightInBlackLift = LiceRgb(245, 247, 250);
        constexpr uint32_t kLightChordFill = LiceRgb(28, 182, 134);

        for (int curY = y; curY < yEnd; curY += rowH) {
            const int pitch = static_cast<int>(g_abi.yOffsetToPitch(editor, curY - y, nullptr, 0));
            if (pitch < 0) break;
            if (pitch > 127) continue;

            const int drawH = (std::min)(rowH, yEnd - curY);
            if (drawH <= 0) break;

            const int pc = pitch % 12;
            const int rel = (pc - st.root + 12) % 12;
            const bool inScale = ((st.scaleMask & (1u << rel)) != 0);

            if (outer) {
                if (!inScale && st.shadeOut) {
                    g_lice.fillRect(liceBmp, x, curY, w, drawH, kLightOutColor, 0.08f, 0);
                }
                continue;
            }

            if (!inScale) {
                if (st.shadeOut) {
                    const float a = kIsBlackKeyPc[pc] ? 0.18f : 0.25f;
                    g_lice.fillRect(liceBmp, x, curY, w, drawH, kLightOutColor, a, 0);
                }
            } else {
                if (kIsBlackKeyPc[pc]) {
                    // 调内黑键（如 F 大调的 Bb）提亮融入安全纸白通道，与调外灰行一眼分明
                    g_lice.fillRect(liceBmp, x, curY, w, drawH, kLightInBlackLift, 0.56f, 0);
                }
                if (st.hasChordTones && ((st.chordMask & (1u << pc)) != 0)) {
                    g_lice.fillRect(liceBmp, x, curY, w, drawH, kLightChordFill, 0.085f, 0);
                }
            }
        }
        // 当处于浅色钢琴卷帘模式且下方存在力度/CC 通道时，在 REAPER 绘制 CC 网格线与力度柱之前，
        // 直接把底部 CC 通道背景同步为与 Cubase 图3 一致的柔和浅灰纸面（不改动暗色顶部标尺与暗色主编曲界面）
        if (mode == 0 && g_abi.getVelLaneHeight) {
            const int velH = g_abi.getVelLaneHeight(editor, 0);
            if (velH > 2) {
                const int dpi256 = *reinterpret_cast<const int*>(
                    reinterpret_cast<const uint8_t*>(editor) + g_abi.dpiScaleOff);
                const int pad = (dpi256 > 0) ? ((12 * dpi256) / 256) : 12;
                const bool inSel = (isTimeSel != 0);
                uint32_t ccBg = outer
                                    ? (inSel ? LiceRgb(186, 202, 222) : LiceRgb(198, 198, 198))
                                    : (inSel ? LiceRgb(210, 226, 244) : LiceRgb(228, 228, 228));
                g_lice.fillRect(liceBmp, x, yEnd, w, velH + pad, ccBg, 1.0f, 0);
            }
        }
        return ret;
    }

    // 暗色主题回落（同样不画整行主音色带，仅做干净的调内外明暗分层）
    constexpr uint32_t kDarkOutColor = LiceRgb(5, 7, 11);
    constexpr uint32_t kDarkInTint = LiceRgb(120, 148, 186);
    constexpr uint32_t kDarkChordColor = LiceRgb(54, 218, 176);

    const float outAlpha = outer ? 0.24f : 0.44f;
    const float inAlpha = outer ? 0.03f : 0.09f;
    const float chordAlpha = outer ? 0.05f : 0.12f;

    for (int curY = y; curY < yEnd; curY += rowH) {
        const int pitch = static_cast<int>(g_abi.yOffsetToPitch(editor, curY - y, nullptr, 0));
        if (pitch < 0) break;
        if (pitch > 127) continue;

        const int drawH = (std::min)(rowH, yEnd - curY);
        if (drawH <= 0) break;

        const int pc = pitch % 12;
        const int rel = (pc - st.root + 12) % 12;
        const bool inScale = ((st.scaleMask & (1u << rel)) != 0);

        if (!inScale) {
            if (st.shadeOut) {
                g_lice.fillRect(liceBmp, x, curY, w, drawH, kDarkOutColor, outAlpha, 0);
            }
        } else if (st.hasChordTones && ((st.chordMask & (1u << pc)) != 0)) {
            g_lice.fillRect(liceBmp, x, curY, w, drawH, kDarkChordColor, chordAlpha, 0);
        } else if (!outer) {
            g_lice.fillRect(liceBmp, x, curY, w, drawH, kDarkInTint, inAlpha, 0);
        }
    }

    return ret;
}

// RAII 原生琴键压暗抑制守卫：
// REAPER 原生 key_snap 绘制会把所有调外黑键叠灰（导致只有调内黑键发黑）并画刺眼 2px 黄条。
// 绘制期间临时关闭原生 key_snap 着色，还原 Studio One 同款干净真实黑白钢琴键，随后由我们直接绘制蓝标主音与罗马音级。
class ScopedSuppressNativeKeySnapPaint {
public:
    ScopedSuppressNativeKeySnapPaint(void* editor, bool suppress) noexcept {
        if (!editor || !suppress || g_abi.keySnapOff <= 0) return;
        pSnap_ = reinterpret_cast<uint8_t*>(editor) + g_abi.keySnapOff;
        origSnap_ = *pSnap_;
        if (origSnap_ != 0) {
            *pSnap_ = 0;
            modified_ = true;
        }
    }

    ~ScopedSuppressNativeKeySnapPaint() noexcept {
        if (modified_ && pSnap_) {
            *pSnap_ = origSnap_;
        }
    }

    ScopedSuppressNativeKeySnapPaint(const ScopedSuppressNativeKeySnapPaint&) = delete;
    ScopedSuppressNativeKeySnapPaint& operator=(const ScopedSuppressNativeKeySnapPaint&) = delete;

private:
    uint8_t* pSnap_ = nullptr;
    uint8_t origSnap_ = 0;
    bool modified_ = false;
};

// ============================================================================
// 原生 LICE Hook #2：左侧钢琴键盘绘制（纯净黑白琴键 + Studio One 蓝标主音 + 罗马音级）
// ============================================================================
void** __fastcall DetourDrawPianoKeyboard(void* editor, HWND hwnd, RECT* dirtyRect) {
    ScopedHookCall guard(g_keyboardHook);
    auto orig = g_keyboardHook.Next<DrawPianoKeyboardFn>();

    if (!guard.ShouldRun() || !editor || !dirtyRect) {
        return orig(editor, hwnd, dirtyRect);
    }

    // 在绘制前先检测用户是否刚改过 REAPER 底部原生调性下拉框
    SyncNativeEditorScaleIfChanged(editor);

    const PackedRenderState st = LoadPackedRenderState();
    if (!st.enabled) {
        return orig(editor, hwnd, dirtyRect);
    }

    void** ret = nullptr;
    {
        // 抑制 REAPER 原生发灰黑键和黄条，还原所有黑键深黑、白键纯净的真实钢琴键盘
        ScopedSuppressNativeKeySnapPaint suppress(editor, true);
        ret = orig(editor, hwnd, dirtyRect);
    }

    // Phase 2：直接向 REAPER 离屏 LICE_IBitmap* 补充主音蓝条与居中罗马音级标注（0 闪屏）
    if (!g_lice.Ready() || !g_abi.yOffsetToPitch) {
        return ret;
    }

    const auto* base = reinterpret_cast<const uint8_t*>(editor);
    const auto* pianoViewState = *reinterpret_cast<const uint8_t* const*>(base + g_abi.pianoViewStateOff);
    if (!pianoViewState) return ret;

    void* bmp = *reinterpret_cast<void* const*>(pianoViewState + g_abi.bmpOff);
    void* font = *reinterpret_cast<void* const*>(pianoViewState + g_abi.fontOff);
    if (!bmp) return ret;

    const int rowH = *reinterpret_cast<const int*>(base + g_abi.rowHeightOff);
    const int dpi256 = *reinterpret_cast<const int*>(base + g_abi.dpiScaleOff);
    if (rowH <= 0 || rowH > 200 || dpi256 <= 0) return ret;

    const int leftX = (std::max)(0, static_cast<int>(dirtyRect->left));
    const int keyW = static_cast<int>(dirtyRect->right) - static_cast<int>(dirtyRect->left);
    if (keyW < 24) return ret;

    const int topY = (std::max)(0, (dpi256 << 6) / 256);
    int exactBottom = static_cast<int>(dirtyRect->bottom);
    if (g_abi.getVelLaneHeight) {
        const int velH = g_abi.getVelLaneHeight(editor, 0);
        exactBottom = static_cast<int>(dirtyRect->bottom) - velH - (9 * dpi256) / 256;
    } else {
        int cachedTop = topY;
        int cachedBottom = exactBottom;
        if (LookupEditorNoteBounds(editor, cachedTop, cachedBottom)) {
            exactBottom = (std::min)(exactBottom, cachedBottom);
        }
    }
    if (exactBottom <= topY) return ret;

    const int blackW = (4 * keyW) / 7;
    const bool drawDegrees = g_lice.TextReady() && (font != nullptr || g_lice.CustomFontReady()) &&
                             st.degreeStyle != theory::DegreeStyle::Off && rowH >= 8;

    // 按真实视觉白键高度（约 1.67 * rowH）与黑键高度（rowH + 3）自适应缩放 SemiBold 罗马数字字号
    void* whiteFont = font;
    void* blackFont = font;
    if (drawDegrees && g_lice.CustomFontReady()) {
        const int approxWhiteKeyH = (rowH * 5) / 3;
        const int whitePx = std::clamp(static_cast<int>(approxWhiteKeyH * 0.62), 11, 17);
        const int blackPx = std::clamp(static_cast<int>((rowH + 3) * 0.76), 10, 14);
        if (void* wf = EnsureDegreeFont(g_whiteDegFont, g_cachedWhiteFontPx, whitePx)) whiteFont = wf;
        if (void* bf = EnsureDegreeFont(g_blackDegFont, g_cachedBlackFontPx, blackPx)) blackFont = bf;
    }

    // 对齐 Studio One 浅色钢琴卷帘的琴键色标：仅主音右缘绘制清爽天蓝 4px 条
    constexpr uint32_t kTonicBarColor = LiceRgb(38, 128, 235);
    constexpr uint32_t kWhiteDegText = LiceRgb(28, 34, 44);
    constexpr uint32_t kWhiteTonicText = LiceRgb(18, 92, 196);
    constexpr uint32_t kBlackDegText = LiceRgb(246, 249, 255);
    constexpr uint32_t kBlackTonicText = LiceRgb(118, 196, 255);

    for (int localY = 0; topY + localY < exactBottom; localY += rowH) {
        const int pitch = static_cast<int>(g_abi.yOffsetToPitch(editor, localY, nullptr, 0));
        if (pitch < 0) break;
        if (pitch > 127) continue;

        const int bmpY = topY + localY;
        const int pc = pitch % 12;
        const int rel = (pc - st.root + 12) % 12;
        const bool isTonic = (rel == 0);
        const bool inScale = ((st.scaleMask & (1u << rel)) != 0);
        if (!inScale) continue;

        // 计算与 REAPER 琴键完全一致的视觉上下边界（确保白键/黑键垂直正中，且不越界到顶部标尺或底部 CC 栏）
        int rawKeyTop = bmpY;
        int rawKeyBot = bmpY + rowH;
        ComputeVisualPianoKeyY(pc, bmpY, rowH, rawKeyTop, rawKeyBot);
        const int keyTop = (std::max)(topY, rawKeyTop);
        const int keyBot = (std::min)(exactBottom, rawKeyBot);
        const int keyH = keyBot - keyTop;
        if (keyH <= 0) continue;

        const bool isBlack = kIsBlackKeyPc[pc];
        const int barRight = isBlack ? (leftX + blackW) : (leftX + keyW);

        // 主音在整颗视觉琴键右缘绘制满高 4px Studio One 清爽天蓝标识条
        if (isTonic && st.highlightTonic) {
            g_lice.fillRect(bmp, barRight - 4, keyTop, 4, keyH, kTonicBarColor, 1.0f, 0);
        }

        if (drawDegrees && keyH >= 10) {
            const std::string deg = theory::FormatScaleDegree(pitch, st.root, st.scaleMask, st.degreeStyle);
            if (!deg.empty()) {
                RECT tr = {};
                tr.top = keyTop;
                tr.bottom = keyBot;
                void* useFont = isBlack ? blackFont : whiteFont;
                if (useFont) {
                    if (isBlack) {
                        tr.left = leftX + 2;
                        tr.right = leftX + blackW - (isTonic ? 11 : 8);
                        g_lice.setTextColor(useFont, isTonic ? kBlackTonicText : kBlackDegText);
                    } else {
                        // 白键适当整体左移，远离右边缘；C 键避开 "C1..C6" 标签留出充足间距
                        const int whiteZoneW = keyW - blackW;
                        const int nonCPad = (std::max)(14, whiteZoneW / 3);
                        const int rightPad = (pc == 0) ? 30 : nonCPad;
                        tr.left = leftX + blackW;
                        tr.right = leftX + keyW - rightPad;
                        g_lice.setTextColor(useFont, isTonic ? kWhiteTonicText : kWhiteDegText);
                    }
                    if (tr.right > tr.left + 4) {
                        g_lice.drawText(useFont, bmp, deg.c_str(), -1, &tr, DT_RIGHT | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
                    }
                }
            }
        }
    }

    return ret;
}

// ============================================================================
// 原生 Hook #3：音符输入/拖拽调性吸附总入口（开启「自由输入」后仅改变颜色排布，允许自由画调外音）
// ============================================================================
uint64_t __fastcall DetourSnapPitchToScale(void* editor, uint32_t pitch) {
    ScopedHookCall guard(g_snapPitchHook);
    if (guard.ShouldRun()) {
        const PackedRenderState st = LoadPackedRenderState();
        if (st.enabled && st.freeInputMode) {
            return static_cast<uint64_t>(pitch);
        }
    }
    auto orig = g_snapPitchHook.Next<SnapPitchToScaleFn>();
    return orig(editor, pitch);
}

// ============================================================================
// 动态 AOB + ABI 探测（零硬编码地址与偏移，版本变更时自动安全降级）
// ============================================================================
bool ResolveMidiRenderingAbi(MidiRenderAbi& out) {
    out = {};
    HMODULE midiMod = GetModuleHandleW(L"reaper_midi.dll");
    if (!midiMod) {
        out.statusDetail = "reaper_midi.dll 尚未加载";
        return false;
    }

    ModuleSection textSec;
    if (!SignatureResolver::GetTextSection(midiMod, textSec)) {
        out.statusDetail = "无法读取 reaper_midi.dll .text 段";
        return false;
    }
    const uint8_t* textEnd = textSec.base + textSec.size;

    // 1. DrawPianoRollNoteRows (唯一 AOB)
    const uint8_t* noteRowsFn = SignatureResolver::FindUniqueInText(
        midiMod,
        "41 57 41 56 41 55 41 54 57 56 55 53 48 81 EC ?? ?? 00 00 "
        "45 89 CD 45 89 C7 8B 84 24 ?? ?? 00 00 8B 9C 24 ?? ?? 00 00 44 8B B4 24 ?? ?? 00 00");
    if (!noteRowsFn) {
        out.statusDetail = "DrawPianoRollNoteRows AOB 未唯一匹配";
        return false;
    }

    // 2. YOffsetToPitch (唯一 AOB) + 提取 rowHeightOff
    const uint8_t* yToPitchFn = SignatureResolver::FindUniqueInText(
        midiMod,
        "41 55 48 83 EC 20 41 89 D3 44 8B 91 ?? ?? 00 00 B8 01 00 00 00 41 83 FA 00 44 0F 4E D0");
    if (!yToPitchFn) {
        out.statusDetail = "YOffsetToPitch AOB 未唯一匹配";
        return false;
    }
    const int32_t rowHeightOff = SignatureResolver::ReadI32(yToPitchFn + 12);
    if (rowHeightOff < 0x100 || rowHeightOff > 0x4000) {
        out.statusDetail = "rowHeightOff 越界";
        return false;
    }

    // 3. DrawPianoKeyboard 锚点（FNV-1a 缓存哈希常量）+ 回溯函数入口
    const uint8_t* kbAnchor = SignatureResolver::FindUniqueInText(
        midiMod,
        "49 8B B5 ?? ?? 00 00 48 85 F6 0F 84 ?? ?? 00 00 48 8B 1D ?? ?? ?? ?? 48 B8 25 23 22 84 E4 9C F2 CB");
    if (!kbAnchor) {
        out.statusDetail = "DrawPianoKeyboard 锚点未唯一匹配";
        return false;
    }
    const int32_t pianoViewStateOff = SignatureResolver::ReadI32(kbAnchor + 3);
    const size_t maxBack = static_cast<size_t>((std::min<ptrdiff_t>)(160, kbAnchor - textSec.base));
    const uint8_t* kbFn = SignatureResolver::FindLastBefore(
        kbAnchor, maxBack, "55 48 81 EC ?? ?? 00 00 48 8D 6C 24 50");
    if (!kbFn) {
        out.statusDetail = "DrawPianoKeyboard 入口回溯失败";
        return false;
    }

    const size_t kbWindow = static_cast<size_t>((std::min<ptrdiff_t>)(0x1600, textEnd - kbFn));

    // ABI 探测：bmpOff / fontOff / dpiScaleOff / keySnapOff / scaleMaskOff / scaleRootOff
    const uint8_t* bmpProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "41 8B 9D ?? ?? 00 00 48 8B 4E ?? 83 C3 FF");
    const uint8_t* fontProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "3B 9E ?? ?? 00 00 0F 84 ?? ?? 00 00 48 8B 86 ?? ?? 00 00");
    const uint8_t* dpiProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "41 8B 85 ?? ?? 00 00 C1 E0 06");
    const uint8_t* snapProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "41 0F B6 9D ?? ?? 00 00 B9 01 00 00 00");
    const uint8_t* maskProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "85 DB 74 ?? 41 8B 85 ?? ?? 00 00");
    const uint8_t* rootProbe = SignatureResolver::FindFirstInRange(
        kbFn, kbWindow, "4D 0F BE 85 ?? ?? 00 00 41 F7 D8");

    if (!bmpProbe || !fontProbe || !dpiProbe || !snapProbe || !maskProbe || !rootProbe) {
        out.statusDetail = "DrawPianoKeyboard ABI 字段探测不完整";
        return false;
    }

    const int32_t probeRowOff = SignatureResolver::ReadI32(bmpProbe + 3);
    const int32_t bmpOff = static_cast<int32_t>(static_cast<uint8_t>(SignatureResolver::ReadI8(bmpProbe + 10)));
    const int32_t fontOff = SignatureResolver::ReadI32(fontProbe + 15);
    const int32_t dpiScaleOff = SignatureResolver::ReadI32(dpiProbe + 3);
    const int32_t keySnapOff = SignatureResolver::ReadI32(snapProbe + 4);
    const int32_t scaleMaskOff = SignatureResolver::ReadI32(maskProbe + 7);
    const int32_t scaleRootOff = SignatureResolver::ReadI32(rootProbe + 4);

    if (probeRowOff != rowHeightOff ||
        pianoViewStateOff < 0x100 || pianoViewStateOff > 0x4000 ||
        bmpOff < 0x10 || bmpOff > 0x400 ||
        fontOff < 0x10 || fontOff > 0x400 ||
        dpiScaleOff < 0x100 || dpiScaleOff > 0x4000 ||
        keySnapOff < 0x100 || keySnapOff > 0x4000 ||
        scaleMaskOff < 0x100 || scaleMaskOff > 0x4000 ||
        scaleRootOff < 0x100 || scaleRootOff > 0x4000) {
        out.statusDetail = "ABI 偏移一致性校验未通过";
        return false;
    }

    out.valid = true;
    out.drawNoteRowsAddr = const_cast<uint8_t*>(noteRowsFn);
    out.drawKeyboardAddr = const_cast<uint8_t*>(kbFn);
    out.yOffsetToPitch = reinterpret_cast<YOffsetToPitchFn>(const_cast<uint8_t*>(yToPitchFn));
    if (const uint8_t* snapFn = SignatureResolver::FindUniqueInText(
            midiMod,
            "48 83 EC 28 89 D0 48 89 CA 44 0F B6 82 ?? ?? 00 00 45 85 C0 74 ?? "
            "44 8B 82 ?? ?? 00 00 41 83 E0 25 41 83 F8 01 74 ?? 48 81 C2 ?? ?? 00 00 89 C1 E8")) {
        const int32_t sSnapOff = SignatureResolver::ReadI32(snapFn + 13);
        const int32_t sMaskOff = SignatureResolver::ReadI32(snapFn + 42);
        if (sSnapOff == keySnapOff && sMaskOff == scaleMaskOff) {
            out.snapPitchAddr = const_cast<uint8_t*>(snapFn);
        }
    }
    if (const uint8_t* velCall = SignatureResolver::FindFirstInRange(dpiProbe, 48, "4C 89 E9 33 D2 E8")) {
        const int32_t rel = SignatureResolver::ReadI32(velCall + 6);
        const uint8_t* target = SignatureResolver::ResolveRel32(velCall + 10, rel);
        if (target >= textSec.base && target < textEnd) {
            out.getVelLaneHeight = reinterpret_cast<GetVelLaneHeightFn>(const_cast<uint8_t*>(target));
        }
    }
    out.rowHeightOff = rowHeightOff;
    out.pianoViewStateOff = pianoViewStateOff;
    out.bmpOff = bmpOff;
    out.fontOff = fontOff;
    out.dpiScaleOff = dpiScaleOff;
    out.keySnapOff = keySnapOff;
    out.scaleMaskOff = scaleMaskOff;
    out.scaleRootOff = scaleRootOff;
    out.statusDetail = "Native LICE hooks active (AOB + ABI verified)";
    return true;
}

bool TryInstallNativeHooks() {
    if (g_hooksInstalled.load(std::memory_order_acquire) ||
        g_hooksUnavailable.load(std::memory_order_acquire)) {
        return g_hooksInstalled.load(std::memory_order_acquire);
    }

    if (!GetModuleHandleW(L"reaper_midi.dll")) {
        return false; // 等待 reaper_midi.dll 加载
    }

    // 后台线程执行只读 PE .text 特征扫描，UI 主线程 0ms 阻塞！
    if (!g_probeStarted.exchange(true, std::memory_order_acq_rel)) {
        g_probeThread = std::thread([]() {
            MidiRenderAbi abi;
            const bool ok = ResolveMidiRenderingAbi(abi);
            g_probedAbi = std::move(abi);
            g_probeSucceeded.store(ok, std::memory_order_release);
            g_probeDone.store(true, std::memory_order_release);
        });
        return false;
    }

    if (!g_probeDone.load(std::memory_order_acquire)) {
        return false;
    }
    if (g_probeThread.joinable()) {
        g_probeThread.join();
    }

    g_lice.fillRect = reinterpret_cast<LiceFillRectFn>(ReaperBridge::GetReaperFunc("LICE_FillRect"));
    g_lice.lineInt = reinterpret_cast<LiceLineIntFn>(ReaperBridge::GetReaperFunc("LICE_LineInt"));
    g_lice.getPixel = reinterpret_cast<LiceGetPixelFn>(ReaperBridge::GetReaperFunc("LICE_GetPixel"));
    g_lice.createFont = reinterpret_cast<LiceCreateFontFn>(ReaperBridge::GetReaperFunc("LICE_CreateFont"));
    g_lice.destroyFont = reinterpret_cast<LiceDestroyFontFn>(ReaperBridge::GetReaperFunc("LICE__DestroyFont"));
    g_lice.setFromHFont = reinterpret_cast<LiceSetFromHFontFn>(ReaperBridge::GetReaperFunc("LICE__SetFromHFont"));
    g_lice.setTextColor = reinterpret_cast<LiceSetTextColorFn>(ReaperBridge::GetReaperFunc("LICE__SetTextColor"));
    g_lice.drawText = reinterpret_cast<LiceDrawTextFn>(ReaperBridge::GetReaperFunc("LICE__DrawText"));
    if (!g_lice.Ready()) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("[ScaleAssistant] LICE_FillRect 不可用，已安全降级");
        return false;
    }

    if (!g_probeSucceeded.load(std::memory_order_acquire)) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::LogFormat("[ScaleAssistant] ABI 探测失败（已安全降级）: %s", g_probedAbi.statusDetail.c_str());
        return false;
    }
    g_abi = g_probedAbi;

    const bool ok1 = HookRegistry::RegisterHook(
        "scale-assistant",
        "DrawPianoRollNoteRows",
        g_abi.drawNoteRowsAddr,
        reinterpret_cast<void*>(&DetourDrawPianoRollNoteRows),
        g_noteRowsHook,
        HookPolicy::Exclusive,
        false);

    const bool ok2 = HookRegistry::RegisterHook(
        "scale-assistant",
        "DrawPianoKeyboard",
        g_abi.drawKeyboardAddr,
        reinterpret_cast<void*>(&DetourDrawPianoKeyboard),
        g_keyboardHook,
        HookPolicy::Exclusive,
        false);

    bool ok3 = false;
    if (g_abi.snapPitchAddr) {
        ok3 = HookRegistry::RegisterHook(
            "scale-assistant",
            "SnapPitchToScale",
            g_abi.snapPitchAddr,
            reinterpret_cast<void*>(&DetourSnapPitchToScale),
            g_snapPitchHook,
            HookPolicy::Exclusive,
            false);
    }

    if (!ok1 || !ok2 || !HookRegistry::EnableModHooksBatched("scale-assistant")) {
        HookRegistry::DisableModHooks("scale-assistant", true);
        g_hooksUnavailable.store(true, std::memory_order_release);
        Diagnostics::Log("[ScaleAssistant] MinHook 批量启用失败，已安全降级");
        return false;
    }

    g_hooksInstalled.store(true, std::memory_order_release);
    Diagnostics::LogFormat(
        "[ScaleAssistant] 原生 LICE Hook 就绪 (后台扫描+批量启用, snapBypass=%d): rowH=+0x%X pv=+0x%X bmp=+0x%X font=+0x%X dpi=+0x%X snap=+0x%X mask=+0x%X root=+0x%X",
        ok3 ? 1 : 0,
        g_abi.rowHeightOff, g_abi.pianoViewStateOff, g_abi.bmpOff, g_abi.fontOff,
        g_abi.dpiScaleOff, g_abi.keySnapOff, g_abi.scaleMaskOff, g_abi.scaleRootOff);
    RepaintAllMidiEditors();
    return true;
}

// ============================================================================
// MIDI 音符吸附 / 筛选 + 快捷调性弹出菜单（全简体中文）
// ============================================================================
void SnapSelectedNotesToCurrentScale() {
    if (!MIDI_CountEvts || !MIDI_GetNote || !MIDI_SetNote) return;
    HWND ed = MidiEditorContext::Snapshot().editorHwnd;
    if ((!ed || !IsWindow(ed)) && MIDIEditor_GetActive) ed = MIDIEditor_GetActive();
    if (!ed) return;
    const auto takes = CollectEditableMidiTakes(ed);
    if (takes.empty()) return;

    const PackedRenderState eff = LoadPackedRenderState();

    ScopedUndoBlock undo("RMF：将选中 MIDI 音符吸附到当前音阶");
    bool anyChanged = false;
    const bool noSort = true;
    for (MediaItem_Take* take : takes) {
        int noteCount = 0, ccCount = 0, textCount = 0;
        MIDI_CountEvts(take, &noteCount, &ccCount, &textCount);
        if (noteCount <= 0) continue;

        bool takeChanged = false;
        for (int i = 0; i < noteCount; ++i) {
            bool selected = false, muted = false;
            double s = 0.0, e = 0.0;
            int ch = 0, pitch = 0, vel = 0;
            if (MIDI_GetNote(take, i, &selected, &muted, &s, &e, &ch, &pitch, &vel) && selected) {
                const int snapped = theory::NearestScalePitch(pitch, eff.root, eff.scaleMask);
                if (snapped != pitch) {
                    MIDI_SetNote(take, i, &selected, &muted, &s, &e, &ch, &snapped, &vel, &noSort);
                    takeChanged = true;
                }
            }
        }
        if (takeChanged) {
            if (MIDI_Sort) MIDI_Sort(take);
            anyChanged = true;
        }
    }
    if (anyChanged && UpdateArrange) UpdateArrange();
    RepaintAllMidiEditors();
}

void SelectOutOfScaleNotes() {
    if (!MIDI_CountEvts || !MIDI_GetNote || !MIDI_SetNote) return;
    HWND ed = MidiEditorContext::Snapshot().editorHwnd;
    if ((!ed || !IsWindow(ed)) && MIDIEditor_GetActive) ed = MIDIEditor_GetActive();
    if (!ed) return;
    const auto takes = CollectEditableMidiTakes(ed);
    if (takes.empty()) return;

    const PackedRenderState eff = LoadPackedRenderState();

    ScopedUndoBlock undo("RMF：选中调外 MIDI 音符");
    bool noSort = true;
    for (MediaItem_Take* take : takes) {
        int noteCount = 0, ccCount = 0, textCount = 0;
        MIDI_CountEvts(take, &noteCount, &ccCount, &textCount);
        if (noteCount <= 0) continue;

        bool takeChanged = false;
        for (int i = 0; i < noteCount; ++i) {
            bool selected = false, muted = false;
            double s = 0.0, e = 0.0;
            int ch = 0, pitch = 0, vel = 0;
            if (MIDI_GetNote(take, i, &selected, &muted, &s, &e, &ch, &pitch, &vel)) {
                bool wantSel = !theory::IsPitchInScale(pitch, eff.root, eff.scaleMask);
                if (wantSel != selected) {
                    MIDI_SetNote(take, i, &wantSel, &muted, &s, &e, &ch, &pitch, &vel, &noSort);
                    takeChanged = true;
                }
            }
        }
        if (takeChanged && MIDI_Sort) MIDI_Sort(take);
    }
    RepaintAllMidiEditors();
}

void ShowQuickScalePickerMenu() {
    HWND owner = (MIDIEditor_GetActive && MIDIEditor_GetActive()) ? MIDIEditor_GetActive() : ReaperBridge::MainHwnd();
    if (!owner || !IsWindow(owner)) return;

    HMENU rootMenu = CreatePopupMenu();
    HMENU pcSub = CreatePopupMenu();
    HMENU scaleSub = CreatePopupMenu();
    HMENU degSub = CreatePopupMenu();
    if (!rootMenu || !pcSub || !scaleSub || !degSub) {
        if (rootMenu) DestroyMenu(rootMenu);
        if (pcSub) DestroyMenu(pcSub);
        if (scaleSub) DestroyMenu(scaleSub);
        if (degSub) DestroyMenu(degSub);
        return;
    }

    ScaleRuntimeState st;
    EffectiveScale eff;
    {
        std::lock_guard<std::mutex> lock(g_saMutex);
        st = g_saState;
        eff = GetEffectiveScaleLocked();
    }

    const auto* curSc = theory::FindScaleById(eff.scaleId);
    const std::wstring header = ReaperBridge::Utf8ToWide(
        std::string("🎼  ") + theory::PitchClassName(eff.root) + " " +
        (curSc ? curSc->nameZh : eff.scaleId) +
        (eff.fromChord && !eff.chordLabel.empty() ? (" · " + eff.chordLabel) : ""));
    AppendMenuW(rootMenu, MF_STRING | MF_GRAYED | MF_DISABLED, 0, header.c_str());
    AppendMenuW(rootMenu, MF_SEPARATOR, 0, nullptr);

    for (int pc = 0; pc < 12; ++pc) {
        std::wstring lbl = ReaperBridge::Utf8ToWide(theory::PitchClassName(pc));
        AppendMenuW(pcSub, MF_STRING | (pc == eff.root ? MF_CHECKED : 0), static_cast<UINT_PTR>(100 + pc), lbl.c_str());
    }
    const auto& scales = theory::AllScales();
    for (size_t i = 0; i < scales.size(); ++i) {
        std::wstring lbl = ReaperBridge::Utf8ToWide(scales[i].nameZh);
        AppendMenuW(scaleSub, MF_STRING | (eff.scaleId == scales[i].id ? MF_CHECKED : 0),
                    static_cast<UINT_PTR>(200 + i), lbl.c_str());
    }

    const wchar_t* degNames[4] = {L"关闭", L"1 - 7", L"I - VII", L"Do - Ti"};
    for (int d = 0; d < 4; ++d) {
        AppendMenuW(degSub, MF_STRING | (static_cast<int>(st.degreeStyle) == d ? MF_CHECKED : 0),
                    static_cast<UINT_PTR>(300 + d), degNames[d]);
    }

    AppendMenuW(rootMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(pcSub), L"🎵  主音");
    AppendMenuW(rootMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(scaleSub), L"🎼  音阶");
    AppendMenuW(rootMenu, MF_POPUP, reinterpret_cast<UINT_PTR>(degSub), L"🔢  音级标注");
    AppendMenuW(rootMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(rootMenu, MF_STRING | (st.mode == ScaleFollowMode::FollowChordTrack ? MF_CHECKED : 0),
                401, L"🔄  跟随和弦轨");
    AppendMenuW(rootMenu, MF_STRING | (st.enabled ? MF_CHECKED : 0),
                402, L"🎹  音阶引导");
    AppendMenuW(rootMenu, MF_STRING | (IsMultiTrackNoteNamesEffective() ? MF_CHECKED : 0),
                406, L"🏷️  多轨显示音符名");
    AppendMenuW(rootMenu, MF_STRING | (MidiEditorContext::IsActiveItemOnlyFocus() ? MF_CHECKED : 0),
                407, L"🔒  仅编辑当前片段");
    const bool colorByTrack = (GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kCmdColorByTrack) == 1);
    AppendMenuW(rootMenu, MF_STRING | (colorByTrack ? MF_CHECKED : 0),
                408, L"🎨  按轨道着色");
    AppendMenuW(rootMenu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(rootMenu, MF_STRING, 403, L"🧲  吸附选中音符");
    AppendMenuW(rootMenu, MF_STRING, 404, L"🎯  选中调外音符");
    AppendMenuW(rootMenu, MF_STRING, 405, L"🎹  和弦工作台...");

    POINT pt = {};
    GetCursorPos(&pt);
    NativeUi::PreparePopup(owner, rootMenu);
    const int chosen = TrackPopupMenu(rootMenu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, 0, owner, nullptr);
    DestroyMenu(rootMenu);

    if (chosen >= 100 && chosen < 112) {
        const int pc = chosen - 100;
        std::string scId;
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.lockedRoot = pc;
            g_saState.customMask = 0;
            g_saState.mode = ScaleFollowMode::LockScale;
            scId = g_saState.lockedScaleId;
            PublishPackedRenderStateLocked();
        }
        SaveProjectScaleState();
        RepaintAllMidiEditors();
        const auto* scObj = theory::FindScaleById(scId);
        HarmonyContext::SetKeyScale(pc, scId, scObj ? scObj->mask : 0x0AB5, "scale-assistant");
        HarmonyContext::SetFollowChordTrack(false, "scale-assistant");
        EventBus::Publish("scale_assistant.scale_changed", {{"root", std::to_string(pc)}, {"scale_id", scId}});
    } else if (chosen >= 200 && chosen < 200 + static_cast<int>(scales.size())) {
        const std::string scId = scales[static_cast<size_t>(chosen - 200)].id;
        int root = 0;
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.lockedScaleId = scId;
            g_saState.customMask = 0;
            g_saState.mode = ScaleFollowMode::LockScale;
            root = g_saState.lockedRoot;
            PublishPackedRenderStateLocked();
        }
        SaveProjectScaleState();
        RepaintAllMidiEditors();
        const auto* scObj = theory::FindScaleById(scId);
        HarmonyContext::SetKeyScale(root, scId, scObj ? scObj->mask : 0x0AB5, "scale-assistant");
        HarmonyContext::SetFollowChordTrack(false, "scale-assistant");
        EventBus::Publish("scale_assistant.scale_changed", {{"root", std::to_string(root)}, {"scale_id", scId}});
    } else if (chosen >= 300 && chosen < 304) {
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.degreeStyle = static_cast<theory::DegreeStyle>(chosen - 300);
            PublishPackedRenderStateLocked();
        }
        SaveProjectScaleState();
        RepaintAllMidiEditors();
    } else if (chosen == 401) {
        bool nowFollow = false;
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.mode = (g_saState.mode == ScaleFollowMode::LockScale)
                                 ? ScaleFollowMode::FollowChordTrack
                                 : ScaleFollowMode::LockScale;
            nowFollow = (g_saState.mode == ScaleFollowMode::FollowChordTrack);
            PublishPackedRenderStateLocked();
        }
        HarmonyContext::SetFollowChordTrack(nowFollow, "scale-assistant");
        SaveProjectScaleState();
        RepaintAllMidiEditors();
    } else if (chosen == 402) {
        const bool next = !StateStore::GetBool("mod_scale_assistant_enabled", true);
        StateStore::SetBool("mod_scale_assistant_enabled", next, true);
        StateStore::NotifyListeners();
    } else if (chosen == 403) {
        SnapSelectedNotesToCurrentScale();
    } else if (chosen == 404) {
        SelectOutOfScaleNotes();
    } else if (chosen == 405) {
        EventBus::Publish("chord_track.open_workbench");
    } else if (chosen == 406) {
        const bool next = !IsMultiTrackNoteNamesEffective();
        StateStore::SetBool("sa_multitrack_note_names", next, true);
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.multiTrackNoteNames = next;
        }
        g_multiTrackNoteNamesBootSynced = true;
        ApplyMultiTrackNoteNamesPreference(next, true);
    } else if (chosen == 407) {
        const bool next = !MidiEditorContext::IsActiveItemOnlyFocus();
        MidiEditorContext::SetActiveItemOnlyFocus(next, true);
        RepaintAllMidiEditors();
    } else if (chosen == 408) {
        if (HWND ed = FindAnyOpenMidiEditor(true); ed && MIDIEditor_OnCommand) {
            MidiEditorContext::NotifyManualColorModeChange();
            const bool isTrack = (GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kCmdColorByTrack) == 1);
            MIDIEditor_OnCommand(ed, isTrack ? kCmdColorByVelocity : kCmdColorByTrack);
            RepaintAllMidiEditors();
        }
    }
}

void OnLightweightTimerTick() {
    const ULONGLONG now = GetTickCount64();
    if (g_lastTickMs != 0 && now - g_lastTickMs < 500) return;
    g_lastTickMs = now;

    if (!g_hooksInstalled.load(std::memory_order_acquire) &&
        !g_hooksUnavailable.load(std::memory_order_acquire)) {
        TryInstallNativeHooks();
    }

    if (!g_multiTrackNoteNamesBootSynced) {
        bool wantAll = true;
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            wantAll = g_saState.enabled && g_saState.multiTrackNoteNames;
        }
        if (wantAll) {
            if (ApplyMultiTrackNoteNamesPreference(true, false, false)) {
                g_multiTrackNoteNamesBootSynced = true;
            }
        } else {
            g_multiTrackNoteNamesBootSynced = true;
        }
    }
}

class ScaleAssistantMod final : public IMod {
public:
    const char* Id() const noexcept override { return "scale-assistant"; }
    const char* DisplayName() const noexcept override { return "钢琴卷帘音阶助理"; }
    ModDomain Domain() const noexcept override { return ModDomain::Harmony; }
    int Priority() const noexcept override { return 20; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            PublishPackedRenderStateLocked();
        }

        // 延迟 AOB 扫描到首帧定时器回调，避免阻塞 REAPER 启动界面
        const bool hookedNow = false;

        auto registerBoth = [&](const std::string& idMain,
                                const std::string& idMidi,
                                const std::string& desc,
                                std::function<void()> cb,
                                const std::string& menuLabel,
                                std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(ModDomain::Harmony, idMain, desc, cb, menuLabel, "🎹  音阶助理", 0, toggle) > 0) {
                ++actions;
            }
            if (CommandRegistry::Register(ModDomain::Harmony, idMidi, desc, cb, "", "", 32060, toggle) > 0) {
                ++actions;
            }
        };

        registerBoth(
            "RMF_SA_TOGGLE",
            "RMF_SA_MIDI_TOGGLE",
            "RMF：音阶助理 - 启用音阶引导",
            []() {
                const bool next = !StateStore::GetBool("mod_scale_assistant_enabled", true);
                StateStore::SetBool("mod_scale_assistant_enabled", next, true);
                StateStore::NotifyListeners();
            },
            "🎹  音阶引导",
            []() -> int {
                return LoadPackedRenderState().enabled ? 1 : 0;
            });

        registerBoth(
            "RMF_SA_TOGGLE_FREE_INPUT",
            "RMF_SA_MIDI_TOGGLE_FREE_INPUT",
            "RMF：音阶助理 - 自由输入调外音",
            []() {
                const bool next = !StateStore::GetBool("sa_free_input_mode", true);
                StateStore::SetBool("sa_free_input_mode", next, true);
                StateStore::NotifyListeners();
            },
            "✏️  自由输入调外音",
            []() -> int {
                return LoadPackedRenderState().freeInputMode ? 1 : 0;
            });

        registerBoth(
            "RMF_SA_MULTITRACK_NOTE_NAMES",
            "RMF_SA_MIDI_MULTITRACK_NOTE_NAMES",
            "RMF：音阶助理 - 多轨显示音符名",
            []() {
                const bool next = !IsMultiTrackNoteNamesEffective();
                StateStore::SetBool("sa_multitrack_note_names", next, true);
                {
                    std::lock_guard<std::mutex> lock(g_saMutex);
                    g_saState.multiTrackNoteNames = next;
                }
                g_multiTrackNoteNamesBootSynced = true;
                ApplyMultiTrackNoteNamesPreference(next, true);
            },
            "🏷️  多轨显示音符名",
            []() -> int {
                return IsMultiTrackNoteNamesEffective() ? 1 : 0;
            });

        registerBoth(
            "RMF_MIDI_ACTIVE_ITEM_ONLY",
            "RMF_MIDI_EDITOR_ACTIVE_ITEM_ONLY",
            "RMF：钢琴卷帘 - 仅编辑当前片段",
            []() {
                const bool next = !MidiEditorContext::IsActiveItemOnlyFocus();
                MidiEditorContext::SetActiveItemOnlyFocus(next, true);
                RepaintAllMidiEditors();
            },
            "🔒  仅编辑当前片段",
            []() -> int {
                return MidiEditorContext::IsActiveItemOnlyFocus() ? 1 : 0;
            });

        registerBoth(
            "RMF_MIDI_COLOR_BY_TRACK",
            "RMF_MIDI_EDITOR_COLOR_BY_TRACK",
            "RMF：钢琴卷帘 - 按轨道着色",
            []() {
                if (HWND ed = FindAnyOpenMidiEditor(true); ed && MIDIEditor_OnCommand) {
                    MidiEditorContext::NotifyManualColorModeChange();
                    const bool isTrack = (GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kCmdColorByTrack) == 1);
                    MIDIEditor_OnCommand(ed, isTrack ? kCmdColorByVelocity : kCmdColorByTrack);
                    RepaintAllMidiEditors();
                }
            },
            "🎨  按轨道着色",
            []() -> int {
                return (GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kCmdColorByTrack) == 1) ? 1 : 0;
            });

        registerBoth(
            "RMF_SA_PICK_SCALE",
            "RMF_SA_MIDI_PICK_SCALE",
            "RMF：音阶助理 - 选择调性",
            []() { ShowQuickScalePickerMenu(); },
            "🎼  选择调性...");

        registerBoth(
            "RMF_SA_CYCLE_MODE",
            "RMF_SA_MIDI_CYCLE_MODE",
            "RMF：音阶助理 - 跟随和弦轨",
            []() {
                bool nowFollow = false;
                {
                    std::lock_guard<std::mutex> lock(g_saMutex);
                    g_saState.mode = (g_saState.mode == ScaleFollowMode::LockScale)
                                         ? ScaleFollowMode::FollowChordTrack
                                         : ScaleFollowMode::LockScale;
                    nowFollow = (g_saState.mode == ScaleFollowMode::FollowChordTrack);
                    PublishPackedRenderStateLocked();
                }
                HarmonyContext::SetFollowChordTrack(nowFollow, "scale-assistant");
                SaveProjectScaleState();
                RepaintAllMidiEditors();
            },
            "🔄  跟随和弦轨",
            []() -> int {
                std::lock_guard<std::mutex> lock(g_saMutex);
                return g_saState.mode == ScaleFollowMode::FollowChordTrack ? 1 : 0;
            });

        registerBoth(
            "RMF_SA_CYCLE_DEGREE",
            "RMF_SA_MIDI_CYCLE_DEGREE",
            "RMF：音阶助理 - 切换音级标注",
            []() {
                {
                    std::lock_guard<std::mutex> lock(g_saMutex);
                    const int next = (static_cast<int>(g_saState.degreeStyle) + 1) % 4;
                    g_saState.degreeStyle = static_cast<theory::DegreeStyle>(next);
                    PublishPackedRenderStateLocked();
                }
                SaveProjectScaleState();
                RepaintAllMidiEditors();
            },
            "🔢  切换音级标注");

        registerBoth(
            "RMF_SA_SNAP_SELECTED",
            "RMF_SA_MIDI_SNAP_SELECTED",
            "RMF：音阶助理 - 吸附选中音符",
            []() { SnapSelectedNotesToCurrentScale(); },
            "🧲  吸附选中音符");

        registerBoth(
            "RMF_SA_SELECT_OUT",
            "RMF_SA_MIDI_SELECT_OUT",
            "RMF：音阶助理 - 选中调外音符",
            []() { SelectOutOfScaleNotes(); },
            "🎯  选中调外音符");

        projectToken_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            if (!ev.GetBool("project_switched")) return;
            LoadProjectScaleState();
            RepaintAllMidiEditors();
        });
        LoadProjectScaleState();

        harmonyChordToken_ = EventBus::Subscribe("harmony.chord_changed", [](const EventPayload&) {
            const auto harmony = HarmonyContext::Snapshot();
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(g_saMutex);
                const bool hasChord = harmony.hasActiveChord;
                const int root = harmony.activeChordRoot;
                const auto& scaleId = harmony.activeChordScaleId;
                const auto& label = harmony.activeChordLabel;
                const uint16_t chordMask = harmony.activeChordMask;
                if (g_saState.hasActiveChord != hasChord ||
                    g_saState.chordRoot != root ||
                    g_saState.chordScaleId != scaleId ||
                    g_saState.chordLabel != label ||
                    g_saState.chordMask != chordMask) {
                    g_saState.hasActiveChord = hasChord;
                    g_saState.chordRoot = root;
                    g_saState.chordScaleId = scaleId;
                    g_saState.chordLabel = label;
                    g_saState.chordMask = chordMask;
                    PublishPackedRenderStateLocked();
                    changed = true;
                }
            }
            if (changed) {
                RepaintAllMidiEditors();
            }
        });

        harmonyFollowToken_ = EventBus::Subscribe("harmony.follow_changed", [](const EventPayload& ev) {
            if (ev.GetString("source") == "scale-assistant") return;
            const auto mode = ev.GetBool("follow") ? ScaleFollowMode::FollowChordTrack : ScaleFollowMode::LockScale;
            {
                std::lock_guard<std::mutex> lock(g_saMutex);
                if (g_saState.mode == mode) return;
                g_saState.mode = mode;
                PublishPackedRenderStateLocked();
            }
            SaveProjectScaleState();
            RepaintAllMidiEditors();
        });

        harmonyScaleToken_ = EventBus::Subscribe("harmony.scale_changed", [](const EventPayload& ev) {
            if (ev.GetString("source") == "scale-assistant") return;
            const int root = std::clamp(ev.GetInt("root", 0), 0, 11);
            const std::string scId = ev.GetString("scale_id", "major");
            bool changed = false;
            {
                std::lock_guard<std::mutex> lock(g_saMutex);
                if (g_saState.lockedRoot != root || g_saState.lockedScaleId != scId || g_saState.customMask != 0) {
                    g_saState.lockedRoot = root;
                    g_saState.lockedScaleId = scId;
                    g_saState.customMask = 0;
                    PublishPackedRenderStateLocked();
                    changed = true;
                }
            }
            if (changed) {
                SaveProjectScaleState();
                RepaintAllMidiEditors();
            }
        });

        lockEventToken_ = EventBus::Subscribe("scale_assistant.lock_scale", [](const EventPayload& ev) {
            const int root = std::clamp(ev.GetInt("root", 0), 0, 11);
            const std::string scId = ev.GetString("scale_id", "major");
            {
                std::lock_guard<std::mutex> lock(g_saMutex);
                g_saState.lockedRoot = root;
                g_saState.lockedScaleId = scId;
                g_saState.customMask = 0;
                g_saState.mode = ScaleFollowMode::LockScale;
                PublishPackedRenderStateLocked();
            }
            const auto* scObj = theory::FindScaleById(scId);
            HarmonyContext::SetKeyScale(root, scId, scObj ? scObj->mask : 0x0AB5, "scale-assistant");
            HarmonyContext::SetFollowChordTrack(false, "scale-assistant");
            SaveProjectScaleState();
            RepaintAllMidiEditors();
        });

        timerToken_ = ReaperBridge::AddTimerCallback([this]() {
            OnLightweightTimerTick();
            if (g_multiTrackNoteNamesBootSynced && (g_hooksInstalled.load() || g_hooksUnavailable.load())) {
                ReaperBridge::RemoveTimerCallback(timerToken_);
                timerToken_ = 0;
            }
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "钢琴卷帘音阶助理",
            "",
            []() { ShowQuickScalePickerMenu(); },
            "选择调性...",
        });

        res.status = g_hooksUnavailable.load(std::memory_order_acquire)
                         ? ModHealthStatus::Degraded
                         : ModHealthStatus::Active;
        res.installedHooks = hookedNow ? (g_snapPitchHook.IsRegistered() ? 3 : 2) : 0;
        res.registeredActions = actions;
        res.detail = hookedNow
                         ? "Native LICE hooks active (NoteRows + Keyboard + FreeInputSnapBypass)"
                         : (g_hooksUnavailable.load(std::memory_order_acquire)
                                ? ("Degraded: " + g_abi.statusDetail)
                                : "Waiting for reaper_midi.dll lazy hook");
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        {
            std::lock_guard<std::mutex> lock(g_saMutex);
            g_saState.enabled = IsEnabledInState(state);
            g_saState.shadeOutOfScaleRows = state.GetBool("sa_shade_out_of_scale", true);
            g_saState.highlightTonic = state.GetBool("sa_highlight_tonic", true);
            g_saState.highlightChordTones = state.GetBool("sa_highlight_chord_tones", true);
            g_saState.freeInputMode = state.GetBool("sa_free_input_mode", true);
            g_saState.multiTrackNoteNames = state.GetBool("sa_multitrack_note_names", false);
            PublishPackedRenderStateLocked();
        }
        RepaintAllMidiEditors();
    }

    void Shutdown(bool isProcessTerminating) override {
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        EventBus::Unsubscribe(projectToken_);
        EventBus::Unsubscribe(harmonyFollowToken_);
        if (harmonyChordToken_) {
            EventBus::Unsubscribe(harmonyChordToken_);
            harmonyChordToken_ = 0;
        }
        if (harmonyScaleToken_) {
            EventBus::Unsubscribe(harmonyScaleToken_);
            harmonyScaleToken_ = 0;
        }
        if (lockEventToken_) {
            EventBus::Unsubscribe(lockEventToken_);
            lockEventToken_ = 0;
        }
        if (g_probeThread.joinable()) {
            g_probeThread.join();
        }
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 400);
        g_hooksInstalled.store(false, std::memory_order_release);
        if (!isProcessTerminating) {
            ReleaseDegreeFonts();
        }
    }

private:
    uint64_t timerToken_ = 0;
    EventBus::Token projectToken_ = 0;
    EventBus::Token harmonyFollowToken_ = 0;
    EventBus::Token harmonyChordToken_ = 0;
    EventBus::Token harmonyScaleToken_ = 0;
    EventBus::Token lockEventToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ScaleAssistantMod)
