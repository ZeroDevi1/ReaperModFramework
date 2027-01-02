#include "rmf/mod_api.h"
#include "rmf/music_theory.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cmath>
#include <commctrl.h>
#include <cstdio>
#include <cwchar>
#include <dwmapi.h>
#include <iterator>
#include <memory>
#include <mutex>
#include <objidl.h>
#include <string>
#include <string_view>
#include <vector>
#include <gdiplus.h>

namespace rmf::mods {
namespace {

constexpr wchar_t kChordWndClass[] = L"RMF_ChordAssistant5TabClass";
constexpr UINT_PTR kArrangeViewSubclassId = 0x524D4643u; // 'RMFC'
constexpr char kChordTrackTagKey[] = "P_EXT:RMF_CHORD_TRACK";
constexpr char kChordItemDataKey[] = "P_EXT:RMF_CHORD_DATA";
constexpr char kWorkbenchTabKey[] = "chord_workbench_tab";
constexpr char kWorkbenchDurationKey[] = "chord_workbench_duration";
constexpr size_t kBeatInputSize = 128;

// 逻辑矢量画布基准（实际窗口默认 980×690，支持任意拖拽放大与最大化，矢量高清渲染）
constexpr float kBaseW = 760.0f;
constexpr float kBaseH = 508.0f;
constexpr double kPi = 3.14159265358979323846;
constexpr double kTimeEpsilon = 1e-6;

struct ChordDuration {
    double amount;
    bool inBars;
    std::string number;

    bool operator==(const ChordDuration&) const = default;

    std::wstring Label() const {
        if (number.size() > 8) {
            wchar_t compact[24]{};
            std::swprintf(compact, std::size(compact), L"≈%.4g 拍", amount);
            return compact;
        }
        return ReaperBridge::Utf8ToWide(number) + (inBars ? L" 小节" : L" 拍");
    }
};

const ChordDuration kDefaultDuration{1, true, "1"};
const ChordDuration kDurationPresets[] = {
    {0.5, true, "1/2"}, kDefaultDuration, {2, true, "2"}, {4, true, "4"},
    {0.25, false, "1/4"}, {0.5, false, "1/2"}, {1, false, "1"}, {1.5, false, "1.5"},
    {2, false, "2"}, {3, false, "3"}, {4, false, "4"},
};

enum class HitKind {
    None = 0,
    Tab,
    PrevChordSlot,
    NextChordSlot,
    ToggleAutoAdvance,
    DurationMenu,
    BtnCreateTrack,
    BtnDetectMidi,
    BtnGenMidi,
    InferredScale,
    ChordCard,
    EditRoot,
    EditQuality,
    EditBass,
    EditInsert,
    VoicingOpBtn,
    ListMode,
    ComplexityToggle,
    MinorToggle,
    ProxModeToggle,
    CofVoicing,
    CofRotate,
    ColorMode,
};

struct HitZone {
    HitKind kind = HitKind::None;
    int param = 0;
    std::string text;
    Gdiplus::RectF rc = {}; // 逻辑坐标 [0..kBaseW, 0..kBaseH]
};

struct WorkbenchState {
    int activeTab = 0; // 0=编辑, 1=列表(24), 2=邻近雷达(26), 3=五度圈(360°), 4=色彩和声
    ChordDuration duration = kDefaultDuration;
    bool autoAdvanceCursor = true; // 写入和弦后自动将播放线推进到下一位置（关闭则原地试听替换）
    int keyRoot = 0;
    bool isMinor = false;
    int complexity = 0;
    int listMode = 0;
    int proxMode = 0;
    int cofCenter = 0;
    int cofVoicing = 1;
    int colorMode = 0;

    int editRoot = 0;
    int editQualIdx = 3;
    int editBass = -1;

    theory::ParsedChord currentChord;
    theory::ParsedChord prevChord;
    bool hasPrevChord = false;

    // 懒计算脏标志：每次仅计算当前激活标签，杜绝打开和切页卡顿
    bool dirtyHeader = true;
    bool dirtyTab[5] = {true, true, true, true, true};

    theory::ChordColorAnalysis colorInfo;
    std::vector<theory::InferredScaleCandidate> inferredScales;
    std::vector<theory::ProgressionSlot> listSlots;
    std::vector<theory::ProximityNode> proxNodes;
    theory::CofWheelData cofData;
    std::vector<theory::ProgressionSlot> colorSlots;
};

struct CachedCanvas {
    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    int w = 0;
    int h = 0;

    std::unique_ptr<Gdiplus::FontFamily> ff;
    std::unique_ptr<Gdiplus::Font> fontSm;
    std::unique_ptr<Gdiplus::Font> fontMd;
    std::unique_ptr<Gdiplus::Font> fontMdB;
    std::unique_ptr<Gdiplus::Font> fontLgB;
    std::unique_ptr<Gdiplus::Font> fontXlB;

    void ReleaseSurface() noexcept {
        if (memDc && oldBmp) {
            SelectObject(memDc, oldBmp);
            oldBmp = nullptr;
        }
        if (bmp) { DeleteObject(bmp); bmp = nullptr; }
        if (memDc) { DeleteDC(memDc); memDc = nullptr; }
        w = 0;
        h = 0;
    }

    void ReleaseAll() noexcept {
        ReleaseSurface();
        fontSm.reset();
        fontMd.reset();
        fontMdB.reset();
        fontLgB.reset();
        fontXlB.reset();
        ff.reset();
    }

    bool EnsureSurface(HDC refDc, int targetW, int targetH) {
        if (targetW <= 0 || targetH <= 0) return false;
        if (memDc && bmp && w == targetW && h == targetH) return true;
        ReleaseSurface();
        memDc = CreateCompatibleDC(refDc);
        if (!memDc) return false;
        bmp = CreateCompatibleBitmap(refDc, targetW, targetH);
        if (!bmp) { ReleaseSurface(); return false; }
        oldBmp = SelectObject(memDc, bmp);
        w = targetW;
        h = targetH;
        return true;
    }

    void EnsureFonts() {
        if (ff) return;
        ff = std::make_unique<Gdiplus::FontFamily>(L"Microsoft YaHei UI");
        if (ff->GetLastStatus() != Gdiplus::Ok) {
            ff = std::make_unique<Gdiplus::FontFamily>(L"Segoe UI");
        }
        fontSm = std::make_unique<Gdiplus::Font>(ff.get(), 11.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        fontMd = std::make_unique<Gdiplus::Font>(ff.get(), 12.0f, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        fontMdB = std::make_unique<Gdiplus::Font>(ff.get(), 12.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        fontLgB = std::make_unique<Gdiplus::Font>(ff.get(), 15.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        fontXlB = std::make_unique<Gdiplus::Font>(ff.get(), 21.0f, Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
    }
};

std::atomic<bool> g_ctEnabled{false};
std::mutex g_ctMutex;

HWND g_wbHwnd = nullptr;
WorkbenchState g_wb;
CachedCanvas g_canvas;
std::vector<HitZone> g_hitZones;
int g_hoverZoneIdx = -1;

using TrackPopupMenuFn = BOOL(WINAPI*)(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect);
HookHandle g_tcpMenuHook;
int g_cmdCreateAndOpen = 0;
int g_cmdOpenWorkbench = 0;
HWND g_arrangeViewHwnd = nullptr;
bool g_arrangeSubclassed = false;
uint64_t g_prewarmTask = 0;
bool g_wbPrewarmed = false;
void ShowChordWorkbench();

// 五度圈逻辑坐标参数
constexpr float kCofCx = 224.0f;
constexpr float kCofCy = 328.0f;
constexpr float kCofOuterR = 148.0f;
constexpr float kCofMidR = 100.0f;
constexpr float kCofInnerR = 54.0f;

void RefreshChordTrack();
uint64_t g_timelineTask = 0;
ULONGLONG g_lastTimelineSyncMs = 0;

Gdiplus::Color RgbToGdip(uint32_t rgb, BYTE a = 255) {
    return Gdiplus::Color(a,
                          static_cast<BYTE>((rgb >> 16) & 0xFF),
                          static_cast<BYTE>((rgb >> 8) & 0xFF),
                          static_cast<BYTE>(rgb & 0xFF));
}

void AddRoundedRect(Gdiplus::GraphicsPath& path, Gdiplus::RectF r, float radius) {
    const float d = radius * 2.0f;
    path.AddArc(r.X, r.Y, d, d, 180.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y, d, d, 270.0f, 90.0f);
    path.AddArc(r.X + r.Width - d, r.Y + r.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(r.X, r.Y + r.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void MarkAllTabsDirtyLocked() {
    g_wb.dirtyHeader = true;
    for (bool& d : g_wb.dirtyTab) d = true;
}

void EnsureActiveTabDataLocked() {
    if (g_wb.currentChord.clean.empty()) {
        theory::ParseChordSymbol("Cmaj7", g_wb.currentChord);
    }
    if (g_wb.dirtyHeader) {
        g_wb.colorInfo = theory::AnalyzeChordColor(g_wb.currentChord, g_wb.keyRoot, g_wb.isMinor);
        g_wb.inferredScales = theory::InferBestScales(g_wb.currentChord, g_wb.hasPrevChord ? &g_wb.prevChord : nullptr);
        g_wb.dirtyHeader = false;
    }
    const int tab = std::clamp(g_wb.activeTab, 0, 4);
    if (!g_wb.dirtyTab[tab]) return;

    if (tab == 1) {
        g_wb.listSlots = theory::BuildProgressionListSlots(g_wb.currentChord, g_wb.keyRoot, g_wb.isMinor, g_wb.listMode, g_wb.complexity);
    } else if (tab == 2) {
        g_wb.proxNodes = theory::BuildProximityArcSlots(g_wb.currentChord, g_wb.keyRoot, g_wb.isMinor, g_wb.complexity, g_wb.proxMode);
    } else if (tab == 3) {
        g_wb.cofData = theory::BuildCofWheel(g_wb.cofCenter, g_wb.cofVoicing, g_wb.isMinor);
    } else if (tab == 4) {
        g_wb.colorSlots = theory::BuildColorTrajectorySlots(g_wb.currentChord, g_wb.keyRoot, g_wb.isMinor, g_wb.colorMode, g_wb.complexity, 12);
    }
    g_wb.dirtyTab[tab] = false;
}

int MakeReaperColor(uint32_t rgb) {
    if (!ColorToNative) return 0;
    const int r = static_cast<int>((rgb >> 16) & 0xFF);
    const int g = static_cast<int>((rgb >> 8) & 0xFF);
    const int b = static_cast<int>(rgb & 0xFF);
    return ColorToNative(r, g, b) | 0x01000000;
}

MediaTrack* FindChordTrack(ReaProject* proj = nullptr) {
    if (!CountTracks || !GetTrack || !GetSetMediaTrackInfo_String) return nullptr;
    const int n = CountTracks(proj);
    char buf[512] = {};
    for (int i = 0; i < n; ++i) {
        MediaTrack* tr = GetTrack(proj, i);
        if (!tr) continue;
        buf[0] = '\0';
        if (GetSetMediaTrackInfo_String(tr, kChordTrackTagKey, buf, false) && std::string(buf) == "1") {
            return tr;
        }
        buf[0] = '\0';
        if (GetSetMediaTrackInfo_String(tr, "P_NAME", buf, false)) {
            const std::string name(buf);
            if (name == "RMF Chord Track" || name == "和弦轨 (RMF Chord Track)") {
                return tr;
            }
        }
    }
    return nullptr;
}

MediaTrack* EnsureChordTrack(ReaProject* proj = nullptr) {
    if (MediaTrack* existing = FindChordTrack(proj)) {
        return existing;
    }
    if (!InsertTrackAtIndex || !GetTrack || !GetSetMediaTrackInfo_String || !SetMediaTrackInfo_Value) {
        return nullptr;
    }

    ScopedUndoBlock undo("RMF：创建受管和弦轨", proj);
    InsertTrackAtIndex(0, false);
    MediaTrack* tr = GetTrack(proj, 0);
    if (!tr) return nullptr;

    char nameBuf[] = "RMF Chord Track";
    GetSetMediaTrackInfo_String(tr, "P_NAME", nameBuf, true);
    char tagVal[] = "1";
    GetSetMediaTrackInfo_String(tr, kChordTrackTagKey, tagVal, true);

    SetMediaTrackInfo_Value(tr, "B_MUTE", 1.0);
    SetMediaTrackInfo_Value(tr, "I_HEIGHTOVERRIDE", 48.0);
    SetMediaTrackInfo_Value(tr, "I_CUSTOMCOLOR", static_cast<double>(MakeReaperColor(0xD99B38)));

    if (TrackList_AdjustWindows) TrackList_AdjustWindows(false);
    if (UpdateArrange) UpdateArrange();
    return tr;
}

bool ReadChordFromItem(MediaItem* item, theory::ChordSpec& out) {
    if (!item || !GetSetMediaItemInfo_String) return false;
    char buf[512] = {};
    if (GetSetMediaItemInfo_String(item, kChordItemDataKey, buf, false) && buf[0] != '\0') {
        if (theory::ChordSpec::Deserialize(buf, out)) return true;
    }
    buf[0] = '\0';
    if (GetSetMediaItemInfo_String(item, "P_NOTES", buf, false) && buf[0] != '\0') {
        out = theory::ChordSpecFromSymbol(buf);
        return true;
    }
    return false;
}

void SelectReferenceChord(const std::string& symbol, bool updatePrev, bool preview = true) {
    theory::ParsedChord parsed;
    if (!theory::ParseChordSymbol(symbol, parsed)) return;
    const theory::ChordSpec spec = theory::ChordSpecFromSymbol(symbol);
    int newRoot = 0;
    bool newMinor = false;
    uint16_t chordMask = 0;
    std::string cleanLabel;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        if (updatePrev && !g_wb.currentChord.clean.empty() && g_wb.currentChord.mask != parsed.mask) {
            g_wb.prevChord = g_wb.currentChord;
            g_wb.hasPrevChord = true;
        }
        g_wb.currentChord = parsed;
        // 同步更新工作台中心调性与五度圈中心，让邻近雷达 / 列表 / 色彩和声立刻围绕所选和弦重新展开
        g_wb.keyRoot = parsed.root;
        g_wb.isMinor = parsed.isMinor;
        g_wb.cofCenter = parsed.root;
        // 同步编辑页选中项，双击和弦轨块后切到「编辑」标签即可直接微调根音/品质/低音
        g_wb.editRoot = spec.root;
        g_wb.editBass = spec.bass;
        const auto& quals = theory::AllChordQualities();
        for (size_t i = 0; i < quals.size(); ++i) {
            if (quals[i].id == spec.quality) {
                g_wb.editQualIdx = static_cast<int>(i);
                break;
            }
        }
        MarkAllTabsDirtyLocked();
        newRoot = parsed.root;
        newMinor = parsed.isMinor;
        chordMask = parsed.mask;
        cleanLabel = parsed.clean;
    }
    // 播放联动只更新工作台，保留时间线中的实际区间与建议音阶。
    if (preview && HarmonyContext::SetActiveChord(
            true, cleanLabel, newRoot, chordMask, newMinor ? "minor" : "major", 0.0, 0.0, "chord-track")) {
        EventBus::Publish("chord_track.active_chord_changed", {
            {"has_chord", "1"},
            {"root", std::to_string(newRoot)},
            {"scale_id", newMinor ? "minor" : "major"},
            {"label", cleanLabel},
            {"chord_mask", std::to_string(static_cast<int>(chordMask))},
        });
    }
    if (g_wbHwnd && IsWindow(g_wbHwnd)) {
        InvalidateRect(g_wbHwnd, nullptr, FALSE);
    }
}

void NavigateChordTrackSlot(int dir) {
    MediaTrack* tr = FindChordTrack();
    if (!tr || !CountTrackMediaItems || !GetTrackMediaItem || !GetMediaItemInfo_Value ||
        !GetCursorPositionEx || !SetEditCurPos2) {
        return;
    }
    struct SlotInfo {
        double pos = 0.0;
        double len = 0.0;
        MediaItem* item = nullptr;
    };
    std::vector<SlotInfo> slots;
    const int count = CountTrackMediaItems(tr);
    slots.reserve(static_cast<size_t>((std::max)(0, count)));
    for (int i = 0; i < count; ++i) {
        MediaItem* it = GetTrackMediaItem(tr, i);
        if (!it) continue;
        slots.push_back(SlotInfo{
            GetMediaItemInfo_Value(it, "D_POSITION"),
            GetMediaItemInfo_Value(it, "D_LENGTH"),
            it,
        });
    }
    if (slots.empty()) return;
    std::sort(slots.begin(), slots.end(), [](const SlotInfo& a, const SlotInfo& b) { return a.pos < b.pos; });

    const double cur = GetCursorPositionEx(nullptr);
    const SlotInfo* target = nullptr;
    if (dir < 0) {
        for (auto it = slots.rbegin(); it != slots.rend(); ++it) {
            if (it->pos < cur - kTimeEpsilon) {
                target = &(*it);
                break;
            }
        }
        if (!target) target = &slots.front();
    } else {
        for (const auto& s : slots) {
            if (s.pos > cur + kTimeEpsilon) {
                target = &s;
                break;
            }
        }
        if (!target) {
            // 已在最后一个和弦之后：跳到最后一个和弦末尾，方便直接续写新和弦
            const double endPos = slots.back().pos + slots.back().len;
            SetEditCurPos2(nullptr, endPos, true, false);
            return;
        }
    }

    if (target && target->item) {
        SetEditCurPos2(nullptr, target->pos, true, false);
        theory::ChordSpec spec;
        if (ReadChordFromItem(target->item, spec)) {
            SelectReferenceChord(spec.FormatLabel(false), false, false);
        }
    }
}

struct ChordSlot {
    MediaItem* item = nullptr;
    double start = 0.0;
    double end = 0.0;
    double nextStart = 1e18;
};

ChordSlot FindChordSlot(MediaTrack* track, double cursor) {
    ChordSlot slot{nullptr, cursor, cursor};
    if (!track || !CountTrackMediaItems || !GetTrackMediaItem || !GetMediaItemInfo_Value) return slot;
    const int count = CountTrackMediaItems(track);
    for (int i = 0; i < count; ++i) {
        MediaItem* item = GetTrackMediaItem(track, i);
        if (!item) continue;
        const double pos = GetMediaItemInfo_Value(item, "D_POSITION");
        if (pos > cursor + kTimeEpsilon) {
            slot.nextStart = (std::min)(slot.nextStart, pos);
        } else if (!slot.item) {
            const double end = pos + GetMediaItemInfo_Value(item, "D_LENGTH");
            if (end > cursor + kTimeEpsilon) {
                slot.item = item;
                slot.start = pos;
                slot.end = end;
            }
        }
    }
    return slot;
}

double DurationEnd(const ChordSlot& slot, const ChordDuration& duration) {
    int beatsPerBar = 4;
    const double startBeat = TimeMap2_timeToBeats(nullptr, slot.start, nullptr, &beatsPerBar, nullptr, nullptr);
    const double beats = duration.amount * (duration.inBars ? beatsPerBar : 1);
    const double end = TimeMap2_beatsToTime(nullptr, startBeat + beats, nullptr);
    // 短拍也按工程拍点落位，遇到下一个和弦只截短当前块。
    return (std::min)(end, slot.nextStart);
}

bool InsertChordSymbolAtCursor(const std::string& symbol, bool respectAutoAdvance = true) {
    theory::ChordSpec spec = theory::ChordSpecFromSymbol(symbol);
    MediaTrack* tr = EnsureChordTrack(nullptr);
    if (!tr || !AddMediaItemToTrack || !SetMediaItemInfo_Value || !GetSetMediaItemInfo_String ||
        !GetCursorPositionEx || !TimeMap2_timeToBeats || !TimeMap2_beatsToTime) {
        return false;
    }

    ChordDuration duration;
    int keyRoot = 0;
    bool isMinor = false;
    bool autoAdvance = true;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        duration = g_wb.duration;
        keyRoot = g_wb.keyRoot;
        isMinor = g_wb.isMinor;
        autoAdvance = g_wb.autoAdvanceCursor;
    }

    const double startSec = GetCursorPositionEx(nullptr);
    const auto col = theory::AnalyzeChordColor(spec.FormatLabel(false), keyRoot, isMinor);
    std::string label = spec.FormatLabel(false);
    std::string serialized = spec.Serialize();

    // 原地换和弦保留时值，只有新写入才使用工具栏的时长。
    const ChordSlot slot = FindChordSlot(tr, startSec);
    MediaItem* targetItem = slot.item;
    const double advanceToSec = targetItem ? slot.end : DurationEnd(slot, duration);
    if (!std::isfinite(advanceToSec) || advanceToSec <= startSec + kTimeEpsilon) return false;
    ScopedUndoBlock undo(targetItem ? "RMF：原地修改和弦轨和弦" : "RMF：写入和弦到和弦轨");
    if (!targetItem) {
        targetItem = AddMediaItemToTrack(tr);
        if (!targetItem) return false;
        SetMediaItemInfo_Value(targetItem, "D_POSITION", startSec);
        SetMediaItemInfo_Value(targetItem, "D_LENGTH", advanceToSec - startSec);
    }

    SetMediaItemInfo_Value(targetItem, "I_CUSTOMCOLOR", static_cast<double>(MakeReaperColor(theory::TierBadgeRgb(col.colorTier))));
    GetSetMediaItemInfo_String(targetItem, "P_NOTES", label.data(), true);
    GetSetMediaItemInfo_String(targetItem, kChordItemDataKey, serialized.data(), true);

    if (UpdateItemInProject) UpdateItemInProject(targetItem);
    if (UpdateArrange) UpdateArrange();
    if (respectAutoAdvance && autoAdvance && SetEditCurPos2) {
        SetEditCurPos2(nullptr, advanceToSec, true, false);
    }

    SelectReferenceChord(label, true, false);
    RefreshChordTrack();
    return true;
}

bool DetectSelectedMidiToChordTrack() {
    if (!MIDI_CountEvts || !MIDI_GetNote || !MIDI_GetProjTimeFromPPQPos) {
        return false;
    }
    MediaItem_Take* take = MidiEditorContext::Snapshot().activeTake;
    if (!take && MIDIEditor_GetActive && MIDIEditor_GetTake) {
        if (HWND ed = MIDIEditor_GetActive()) {
            take = MIDIEditor_GetTake(ed);
        }
    }
    if (!take) return false;

    int noteCount = 0, ccCount = 0, textCount = 0;
    MIDI_CountEvts(take, &noteCount, &ccCount, &textCount);
    std::vector<int> pitches;
    double minPpq = 1e18, maxPpq = -1.0;

    for (int i = 0; i < noteCount; ++i) {
        bool selected = false, muted = false;
        double s = 0.0, e = 0.0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &selected, &muted, &s, &e, &ch, &p, &v) && selected) {
            pitches.push_back(p);
            if (s < minPpq) minPpq = s;
            if (e > maxPpq) maxPpq = e;
        }
    }

    theory::ChordSpec detected;
    if (!theory::DetectChordFromPitches(pitches, detected)) {
        if (ShowMessageBox) {
            ShowMessageBox("请选中至少 2 个 MIDI 音符。", "识别和弦", 0);
        }
        return false;
    }

    MediaTrack* tr = EnsureChordTrack(nullptr);
    if (!tr || !AddMediaItemToTrack) return false;

    const double startSec = MIDI_GetProjTimeFromPPQPos(take, minPpq);
    const double endSec = MIDI_GetProjTimeFromPPQPos(take, maxPpq);
    const double lenSec = (std::max)(0.1, endSec - startSec);

    ScopedUndoBlock undo("RMF：识别选中 MIDI 音符并写入和弦轨");
    MediaItem* item = AddMediaItemToTrack(tr);
    if (!item) return false;
    SetMediaItemInfo_Value(item, "D_POSITION", startSec);
    SetMediaItemInfo_Value(item, "D_LENGTH", lenSec);

    int keyRoot = 0;
    bool isMinor = false;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        keyRoot = g_wb.keyRoot;
        isMinor = g_wb.isMinor;
    }
    const std::string label = detected.FormatLabel(false);
    const auto col = theory::AnalyzeChordColor(label, keyRoot, isMinor);
    SetMediaItemInfo_Value(item, "I_CUSTOMCOLOR", static_cast<double>(MakeReaperColor(theory::TierBadgeRgb(col.colorTier))));

    std::string mutLabel = label;
    std::string serialized = detected.Serialize();
    GetSetMediaItemInfo_String(item, "P_NOTES", mutLabel.data(), true);
    GetSetMediaItemInfo_String(item, kChordItemDataKey, serialized.data(), true);

    if (UpdateItemInProject) UpdateItemInProject(item);
    if (UpdateArrange) UpdateArrange();
    SelectReferenceChord(label, true, false);
    RefreshChordTrack();
    return true;
}

bool GenerateMidiFromChordTrackToSelectedTrack() {
    MediaTrack* chordTr = FindChordTrack(nullptr);
    if (!chordTr || !CountTrackMediaItems || !GetTrackMediaItem || !GetSelectedTrack || !CreateNewMIDIItemInProj) {
        if (ShowMessageBox) {
            ShowMessageBox("未找到和弦轨。", "生成 MIDI", 0);
        }
        return false;
    }
    MediaTrack* dstTr = GetSelectedTrack(nullptr, 0);
    if (!dstTr || dstTr == chordTr) {
        if (ShowMessageBox) {
            ShowMessageBox("请选中一条目标轨道。", "生成 MIDI", 0);
        }
        return false;
    }
    const int itemCount = CountTrackMediaItems(chordTr);
    if (itemCount <= 0) return false;

    ScopedUndoBlock undo("RMF：从和弦轨生成和弦 MIDI");
    int created = 0;
    for (int i = 0; i < itemCount; ++i) {
        MediaItem* src = GetTrackMediaItem(chordTr, i);
        if (!src) continue;
        theory::ChordSpec spec;
        if (!ReadChordFromItem(src, spec)) continue;
        const double pos = GetMediaItemInfo_Value(src, "D_POSITION");
        const double len = GetMediaItemInfo_Value(src, "D_LENGTH");
        if (len <= kTimeEpsilon) continue;

        MediaItem* midiItem = CreateNewMIDIItemInProj(dstTr, pos, pos + len, nullptr);
        if (!midiItem) continue;
        MediaItem_Take* take = GetActiveTake ? GetActiveTake(midiItem) : nullptr;
        if (!take) continue;

        const double startPpq = MIDI_GetPPQPosFromProjTime(take, pos);
        const double gap = (std::min)(0.01, len * 0.05);
        const double endPpq = MIDI_GetPPQPosFromProjTime(take, pos + len - gap);
        const auto notes = theory::BuildChordMidiNotes(spec, 4);
        bool noSort = true;
        for (int p : notes) {
            MIDI_InsertNote(take, false, false, startPpq, endPpq, 0, p, 88, &noSort);
        }
        if (MIDI_Sort) MIDI_Sort(take);
        ++created;
    }
    if (UpdateArrange) UpdateArrange();
    return created > 0;
}

enum class VoicingOp { InvertUp = 0, InvertDown = 1, Drop2 = 2, AddBassOctave = 3 };

void ApplyMidiVoicingOp(VoicingOp op) {
    if (!MIDI_CountEvts || !MIDI_GetNote || !MIDI_SetNote) return;
    MediaItem_Take* take = MidiEditorContext::Snapshot().activeTake;
    if (!take && MIDIEditor_GetActive && MIDIEditor_GetTake) {
        if (HWND ed = MIDIEditor_GetActive()) {
            take = MIDIEditor_GetTake(ed);
        }
    }
    if (!take) return;

    struct SelNote {
        int idx = 0;
        bool muted = false;
        double s = 0.0, e = 0.0;
        int ch = 0, p = 0, v = 96;
    };
    int noteCount = 0, ccCount = 0, textCount = 0;
    MIDI_CountEvts(take, &noteCount, &ccCount, &textCount);
    std::vector<SelNote> notes;
    for (int i = 0; i < noteCount; ++i) {
        bool selected = false, muted = false;
        double s = 0.0, e = 0.0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &selected, &muted, &s, &e, &ch, &p, &v) && selected) {
            notes.push_back(SelNote{i, muted, s, e, ch, p, v});
        }
    }
    if (notes.empty()) return;
    std::sort(notes.begin(), notes.end(), [](const SelNote& a, const SelNote& b) { return a.p < b.p; });

    bool selTrue = true;
    const bool noSort = true;
    if (op == VoicingOp::InvertUp) {
        ScopedUndoBlock undo("RMF：和弦上转位");
        auto& low = notes.front();
        int np = std::clamp(low.p + 12, 0, 127);
        MIDI_SetNote(take, low.idx, &selTrue, &low.muted, &low.s, &low.e, &low.ch, &np, &low.v, &noSort);
    } else if (op == VoicingOp::InvertDown) {
        ScopedUndoBlock undo("RMF：和弦下转位");
        auto& high = notes.back();
        int np = std::clamp(high.p - 12, 0, 127);
        MIDI_SetNote(take, high.idx, &selTrue, &high.muted, &high.s, &high.e, &high.ch, &np, &high.v, &noSort);
    } else if (op == VoicingOp::Drop2 && notes.size() >= 3) {
        ScopedUndoBlock undo("RMF：和弦 Drop-2 排列");
        auto& secondHigh = notes[notes.size() - 2];
        int np = std::clamp(secondHigh.p - 12, 0, 127);
        MIDI_SetNote(take, secondHigh.idx, &selTrue, &secondHigh.muted, &secondHigh.s, &secondHigh.e,
                     &secondHigh.ch, &np, &secondHigh.v, &noSort);
    } else if (op == VoicingOp::AddBassOctave && MIDI_InsertNote) {
        ScopedUndoBlock undo("RMF：和弦低音八度加倍");
        const auto& low = notes.front();
        const int bassPitch = low.p - 12;
        if (bassPitch >= 12) {
            MIDI_InsertNote(take, true, low.muted, low.s, low.e, low.ch, bassPitch,
                            (std::max)(40, low.v - 8), &noSort);
        }
    }
    if (MIDI_Sort) MIDI_Sort(take);
    if (UpdateArrange) UpdateArrange();
}

void SyncChordTimelineToHarmonyContext() {
    ReaperBridge::RemoveTimerCallback(g_timelineTask);
    g_timelineTask = 0;
    g_lastTimelineSyncMs = GetTickCount64();
    MediaTrack* chordTrack = FindChordTrack();
    std::vector<TimedChord> timeline;
    if (chordTrack && CountTrackMediaItems && GetTrackMediaItem && GetMediaItemInfo_Value) {
        const int cnt = CountTrackMediaItems(chordTrack);
        timeline.reserve(static_cast<size_t>((std::max)(0, cnt)));
        for (int i = 0; i < cnt; ++i) {
            MediaItem* item = GetTrackMediaItem(chordTrack, i);
            if (!item) continue;
            theory::ChordSpec sp;
            if (!ReadChordFromItem(item, sp)) continue;
            const double pos = GetMediaItemInfo_Value(item, "D_POSITION");
            const double len = GetMediaItemInfo_Value(item, "D_LENGTH");
            if (len <= 0.0) continue;
            const std::string lbl = sp.FormatLabel(false);
            theory::ParsedChord pc;
            const uint16_t mask = theory::ParseChordSymbol(lbl, pc) ? pc.mask : 0;
            timeline.push_back(TimedChord{
                pos, pos + len, lbl, sp.root, mask, sp.suggestedScaleId, sp.quality, sp.bass
            });
        }
    }
    HarmonyContext::SetChordTimeline(std::move(timeline), "chord-track");
}

void SyncActiveChord() {
    if (!g_ctEnabled.load(std::memory_order_acquire)) return;
    TimedChord chord;
    if (HarmonyContext::ChordAtTime(ProjectContext::Snapshot().ReferencePositionSec(), chord)) {
        if (!HarmonyContext::SetActiveChord(true, chord.label, chord.rootPc, chord.pitchClassMask,
                                            chord.scaleId, chord.startSec, chord.endSec, "chord-track")) return;
        EventBus::Publish("chord_track.active_chord_changed", {
            {"has_chord", "1"},
            {"root", std::to_string(chord.rootPc)},
            {"quality", chord.quality},
            {"bass", std::to_string(chord.bass)},
            {"scale_id", chord.scaleId},
            {"label", chord.label},
            {"chord_mask", std::to_string(chord.pitchClassMask)},
        });
        SelectReferenceChord(chord.label, false, false);
    } else if (HarmonyContext::SetActiveChord(false, "", 0, 0, "major", 0.0, 0.0, "chord-track")) {
        EventBus::Publish("chord_track.active_chord_changed", {{"has_chord", "0"}, {"chord_mask", "0"}});
    }
}

void RefreshChordTrack() {
    if (!g_ctEnabled.load(std::memory_order_acquire)) return;
    // 写入时撤销块可能还未结束。若刷新未触发工程事件，就在这里同步一次。
    const auto version = ProjectContext::Snapshot().version;
    ProjectContext::RefreshNow();
    if (g_timelineTask || version == ProjectContext::Snapshot().version) {
        SyncChordTimelineToHarmonyContext();
        SyncActiveChord();
    }
}

// ============================================================================
// 纯 GDI+ 矢量自适应 5 标签和弦助手（支持任意缩放/最大化 + 按标签懒计算 + 缓存字体）
// ============================================================================
void PaintWorkbench(HWND hwnd, HDC hdc) {
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    const int clientW = rc.right - rc.left;
    const int clientH = rc.bottom - rc.top;
    if (clientW <= 0 || clientH <= 0) return;

    if (!g_canvas.EnsureSurface(hdc, clientW, clientH)) return;
    g_canvas.EnsureFonts();

    WorkbenchState st;
    int hoverIdx = -1;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        EnsureActiveTabDataLocked();
        st = g_wb;
        hoverIdx = g_hoverZoneIdx;
    }

    std::vector<HitZone> zones;
    auto pushZone = [&](HitKind kind, int param, const std::string& text, float x, float y, float bw, float bh) -> int {
        const int idx = static_cast<int>(zones.size());
        zones.push_back(HitZone{kind, param, text, Gdiplus::RectF(x, y, bw, bh)});
        return idx;
    };

    const float scaleX = static_cast<float>(clientW) / kBaseW;
    const float scaleY = static_cast<float>(clientH) / kBaseH;

    Gdiplus::Graphics g(g_canvas.memDc);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
    g.ScaleTransform(scaleX, scaleY);

    Gdiplus::SolidBrush bgBr(Gdiplus::Color(255, 40, 41, 44));
    g.FillRectangle(&bgBr, 0.0f, 0.0f, kBaseW, kBaseH);

    Gdiplus::StringFormat sfCenter;
    sfCenter.SetAlignment(Gdiplus::StringAlignmentCenter);
    sfCenter.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    Gdiplus::StringFormat sfLeft;
    sfLeft.SetAlignment(Gdiplus::StringAlignmentNear);
    sfLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    sfLeft.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    sfLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    Gdiplus::StringFormat sfRight;
    sfRight.SetAlignment(Gdiplus::StringAlignmentFar);
    sfRight.SetLineAlignment(Gdiplus::StringAlignmentCenter);

    // REAPER Native 扁平炭灰按钮样式（低圆角 + 1px 清晰边框 + 克制 Reapertips 青灰强调）
    auto drawPill = [&](HitKind kind, int param, const std::string& payload,
                        float x, float y, float bw, float bh,
                        const std::wstring& label, bool active,
                        uint32_t accentRgb = 0x4A90B8) {
        const int idx = pushZone(kind, param, payload, x, y, bw, bh);
        const bool hovered = (idx == hoverIdx);
        Gdiplus::RectF rf(x, y, bw, bh);
        Gdiplus::GraphicsPath p;
        AddRoundedRect(p, rf, 2.5f);

        Gdiplus::Color fill = active
                                  ? RgbToGdip(accentRgb, 228)
                                  : (hovered ? Gdiplus::Color(255, 68, 68, 68) : Gdiplus::Color(255, 52, 52, 52));
        Gdiplus::Color border = active
                                    ? RgbToGdip(accentRgb, 255)
                                    : (hovered ? Gdiplus::Color(255, 112, 112, 112) : Gdiplus::Color(255, 72, 72, 72));
        Gdiplus::Color txt = active ? Gdiplus::Color(255, 248, 250, 252) : Gdiplus::Color(255, 214, 214, 214);

        Gdiplus::SolidBrush fb(fill);
        Gdiplus::Pen bp(border, 1.0f);
        Gdiplus::SolidBrush tb(txt);
        g.FillPath(&fb, &p);
        g.DrawPath(&bp, &p);
        g.DrawString(label.c_str(), -1, active ? g_canvas.fontMdB.get() : g_canvas.fontMd.get(), rf, &sfCenter, &tb);
    };

    // REAPER 原生标签页样式（底边指示条，与 REAPER 停靠标签栏无缝融合）
    auto drawTab = [&](int tabIdx, float x, float bw, const wchar_t* label, bool active) {
        const int idx = pushZone(HitKind::Tab, tabIdx, "", x, 6.0f, bw, 32.0f);
        const bool hovered = (idx == hoverIdx);
        Gdiplus::RectF rf(x, 6.0f, bw, 32.0f);
        Gdiplus::GraphicsPath p;
        AddRoundedRect(p, rf, 2.0f);

        Gdiplus::Color fill = active
                                  ? Gdiplus::Color(255, 54, 54, 54)
                                  : (hovered ? Gdiplus::Color(255, 46, 46, 46) : Gdiplus::Color(255, 35, 35, 35));
        Gdiplus::Color border = active
                                    ? Gdiplus::Color(255, 78, 78, 78)
                                    : (hovered ? Gdiplus::Color(255, 66, 66, 66) : Gdiplus::Color(255, 48, 48, 48));
        Gdiplus::Color txt = active ? Gdiplus::Color(255, 240, 240, 240) : Gdiplus::Color(255, 178, 178, 178);

        Gdiplus::SolidBrush fb(fill);
        Gdiplus::Pen bp(border, 1.0f);
        Gdiplus::SolidBrush tb(txt);
        g.FillPath(&fb, &p);
        g.DrawPath(&bp, &p);
        if (active) {
            Gdiplus::SolidBrush ind(Gdiplus::Color(255, 74, 158, 204));
            g.FillRectangle(&ind, x + 2.0f, 35.5f, bw - 4.0f, 2.5f);
        }
        g.DrawString(label, -1, active ? g_canvas.fontMdB.get() : g_canvas.fontMd.get(), rf, &sfCenter, &tb);
    };

    // --- 顶部导航栏 ---
    Gdiplus::SolidBrush topBarBr(Gdiplus::Color(255, 34, 34, 36));
    g.FillRectangle(&topBarBr, 0.0f, 0.0f, kBaseW, 44.0f);
    Gdiplus::Pen divPen(Gdiplus::Color(255, 64, 66, 72), 1.0f);
    g.DrawLine(&divPen, 0.0f, 44.0f, kBaseW, 44.0f);

    static constexpr const wchar_t* kTabNames[5] = {L"编辑", L"列表", L"邻近", L"五度圈", L"色彩"};
    float tx = 10.0f;
    for (int t = 0; t < 5; ++t) {
        const float tw = (t == 3) ? 60.0f : 52.0f;
        drawTab(t, tx, tw, kTabNames[t], st.activeTab == t);
        tx += tw + 4.0f;
    }

    drawPill(HitKind::PrevChordSlot, 0, "", 312.0f, 9.0f, 26.0f, 26.0f, L"←", false);
    drawPill(HitKind::NextChordSlot, 0, "", 342.0f, 9.0f, 26.0f, 26.0f, L"→", false);
    drawPill(HitKind::ToggleAutoAdvance, 0, "", 372.0f, 9.0f, 66.0f, 26.0f,
             st.autoAdvanceCursor ? L"自动后移" : L"原地修改", st.autoAdvanceCursor, 0x458A63);

    drawPill(HitKind::DurationMenu, 0, "", 442.0f, 9.0f, 96.0f, 26.0f, st.duration.Label() + L" ▾", false);
    drawPill(HitKind::BtnCreateTrack, 0, "", 542.0f, 9.0f, 64.0f, 26.0f, L"+ 和弦轨", false);
    drawPill(HitKind::BtnDetectMidi, 0, "", 610.0f, 9.0f, 68.0f, 26.0f, L"识别 MIDI", false);
    drawPill(HitKind::BtnGenMidi, 0, "", 682.0f, 9.0f, 68.0f, 26.0f, L"生成 MIDI", false);

    // --- 上下文信息卡 ---
    {
        Gdiplus::RectF card(14.0f, 52.0f, kBaseW - 28.0f, 52.0f);
        Gdiplus::GraphicsPath cp;
        AddRoundedRect(cp, card, 2.0f);
        Gdiplus::SolidBrush cardBr(Gdiplus::Color(255, 48, 50, 54));
        g.FillPath(&cardBr, &cp);
        g.DrawPath(&divPen, &cp);

        Gdiplus::SolidBrush tierBr(RgbToGdip(theory::TierAccentRgb(st.colorInfo.colorTier)));
        g.FillRectangle(&tierBr, 16.0f, 58.0f, 4.0f, 40.0f);

        std::wstring chordW = ReaperBridge::Utf8ToWide(st.currentChord.clean);
        Gdiplus::SolidBrush whiteBr(Gdiplus::Color(255, 238, 238, 238));
        Gdiplus::SolidBrush subBr(Gdiplus::Color(255, 168, 168, 168));
        g.DrawString(chordW.c_str(), -1, g_canvas.fontXlB.get(), Gdiplus::RectF(28.0f, 54.0f, 130.0f, 28.0f), &sfLeft, &whiteBr);

        std::string notesLine = theory::MaskToNoteList(st.currentChord.mask, theory::PreferFlatsForKey(st.keyRoot, st.isMinor));
        std::wstring notesW = ReaperBridge::Utf8ToWide(notesLine + "  ·  " + st.colorInfo.moodZh);
        g.DrawString(notesW.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(28.0f, 82.0f, 250.0f, 18.0f), &sfLeft, &subBr);

        char metricBuf[128];
        std::snprintf(metricBuf, sizeof(metricBuf), "谐和 %d  张力 %d  温度 %+d  五度 %d",
                      st.colorInfo.consonance, st.colorInfo.tension, st.colorInfo.temperature, st.colorInfo.fifthSpan);
        std::wstring metricW = ReaperBridge::Utf8ToWide(metricBuf);
        g.DrawString(metricW.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(158.0f, 58.0f, 250.0f, 20.0f), &sfLeft, &subBr);

        g.DrawString(L"推算调式", -1, g_canvas.fontSm.get(), Gdiplus::RectF(418.0f, 54.0f, 120.0f, 16.0f), &sfLeft, &subBr);
        float sx = 418.0f;
        for (size_t i = 0; i < st.inferredScales.size() && i < 3; ++i) {
            const auto& sc = st.inferredScales[i];
            std::wstring slabel = ReaperBridge::Utf8ToWide(sc.label);
            drawPill(HitKind::InferredScale, static_cast<int>(i), sc.scaleId, sx, 74.0f, 104.0f, 24.0f, slabel, false);
            sx += 108.0f;
        }
    }

    // --- 主画布区域 ---
    if (st.activeTab == 0) {
        Gdiplus::SolidBrush lblBr(Gdiplus::Color(255, 174, 186, 204));
        g.DrawString(L"根音", -1, g_canvas.fontMdB.get(), Gdiplus::RectF(16.0f, 118.0f, 140.0f, 20.0f), &sfLeft, &lblBr);
        for (int pc = 0; pc < 12; ++pc) {
            drawPill(HitKind::EditRoot, pc, "", 16.0f + pc * 61.0f, 142.0f, 56.0f, 28.0f,
                     ReaperBridge::Utf8ToWide(theory::MusicalNoteName(pc)), st.editRoot == pc);
        }

        g.DrawString(L"品质", -1, g_canvas.fontMdB.get(), Gdiplus::RectF(16.0f, 182.0f, 180.0f, 20.0f), &sfLeft, &lblBr);
        const auto& quals = theory::AllChordQualities();
        for (size_t i = 0; i < quals.size(); ++i) {
            const int row = static_cast<int>(i) / 6;
            const int col = static_cast<int>(i) % 6;
            std::wstring qLbl = ReaperBridge::Utf8ToWide(quals[i].id);
            drawPill(HitKind::EditQuality, static_cast<int>(i), quals[i].id,
                     16.0f + col * 122.0f, 206.0f + row * 34.0f, 115.0f, 28.0f, qLbl, st.editQualIdx == static_cast<int>(i));
        }

        g.DrawString(L"低音", -1, g_canvas.fontMdB.get(), Gdiplus::RectF(16.0f, 352.0f, 200.0f, 20.0f), &sfLeft, &lblBr);
        drawPill(HitKind::EditBass, -1, "", 16.0f, 376.0f, 58.0f, 26.0f, L"原位", st.editBass < 0);
        for (int pc = 0; pc < 12; ++pc) {
            drawPill(HitKind::EditBass, pc, "", 80.0f + pc * 55.5f, 376.0f, 50.0f, 26.0f,
                     L"/" + ReaperBridge::Utf8ToWide(theory::MusicalNoteName(pc)), st.editBass == pc);
        }

        drawPill(HitKind::EditInsert, 0, "", 16.0f, 430.0f, 186.0f, 36.0f, L"写入和弦", true, 0x3C8B4F);
        drawPill(HitKind::VoicingOpBtn, 0, "", 218.0f, 430.0f, 124.0f, 36.0f, L"上转位", false);
        drawPill(HitKind::VoicingOpBtn, 1, "", 350.0f, 430.0f, 124.0f, 36.0f, L"下转位", false);
        drawPill(HitKind::VoicingOpBtn, 2, "", 482.0f, 430.0f, 124.0f, 36.0f, L"Drop-2", false);
        drawPill(HitKind::VoicingOpBtn, 3, "", 614.0f, 430.0f, 130.0f, 36.0f, L"低音倍八度", false);
    } else if (st.activeTab == 1) {
        static constexpr const wchar_t* kListModes[4] = {L"终止式", L"共同音", L"流行爵士", L"色彩轨迹"};
        for (int m = 0; m < 4; ++m) {
            drawPill(HitKind::ListMode, m, "", 14.0f + m * 82.0f, 114.0f, 76.0f, 24.0f, kListModes[m], st.listMode == m);
        }
        drawPill(HitKind::ComplexityToggle, 0, "", 612.0f, 114.0f, 64.0f, 24.0f, st.complexity == 0 ? L"基础" : L"延伸", st.complexity == 1);
        drawPill(HitKind::MinorToggle, 0, "", 682.0f, 114.0f, 64.0f, 24.0f, st.isMinor ? L"小调" : L"大调", st.isMinor);

        Gdiplus::SolidBrush txtMain(Gdiplus::Color(255, 238, 242, 248));
        Gdiplus::SolidBrush txtSub(Gdiplus::Color(255, 166, 176, 192));
        for (size_t i = 0; i < st.listSlots.size() && i < 24; ++i) {
            const auto& slot = st.listSlots[i];
            const int col = static_cast<int>(i) / 12;
            const int row = static_cast<int>(i) % 12;
            const float rx = 14.0f + col * 370.0f;
            const float ry = 146.0f + row * 29.0f;
            const float rw = 362.0f;
            const float rh = 25.0f;

            const int zIdx = pushZone(HitKind::ChordCard, static_cast<int>(i), slot.chord, rx, ry, rw, rh);
            const bool hov = (zIdx == hoverIdx);

            Gdiplus::RectF rrf(rx, ry, rw, rh);
            Gdiplus::GraphicsPath rp;
            AddRoundedRect(rp, rrf, 2.5f);
            Gdiplus::SolidBrush rbg(hov ? Gdiplus::Color(255, 64, 64, 64) : Gdiplus::Color(255, 49, 49, 49));
            g.FillPath(&rbg, &rp);
            Gdiplus::Pen hp(hov ? Gdiplus::Color(255, 108, 152, 184) : Gdiplus::Color(255, 60, 60, 60), 1.0f);
            g.DrawPath(&hp, &rp);

            Gdiplus::RectF badgeRc(rx + 4.0f, ry + 3.0f, 68.0f, 19.0f);
            Gdiplus::GraphicsPath bp;
            AddRoundedRect(bp, badgeRc, 3.0f);
            Gdiplus::SolidBrush bbg(RgbToGdip(theory::TierBadgeRgb(slot.tier)));
            g.FillPath(&bbg, &bp);
            std::wstring cw = ReaperBridge::Utf8ToWide(slot.chord);
            g.DrawString(cw.c_str(), -1, g_canvas.fontMdB.get(), badgeRc, &sfCenter, &txtMain);

            std::wstring fw = ReaperBridge::Utf8ToWide(slot.formula);
            g.DrawString(fw.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(rx + 78.0f, ry, 196.0f, rh), &sfLeft, &txtMain);

            std::wstring rwTxt = ReaperBridge::Utf8ToWide(slot.role);
            g.DrawString(rwTxt.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(rx + 276.0f, ry, 82.0f, rh), &sfRight, &txtSub);
        }
    } else if (st.activeTab == 2) {
        drawPill(HitKind::ProxModeToggle, 0, "", 14.0f, 114.0f, 84.0f, 24.0f, L"和声距离", st.proxMode == 0);
        drawPill(HitKind::ProxModeToggle, 1, "", 104.0f, 114.0f, 84.0f, 24.0f, L"色彩极坐标", st.proxMode == 1);
        drawPill(HitKind::ComplexityToggle, 0, "", 612.0f, 114.0f, 64.0f, 24.0f, st.complexity == 0 ? L"基础" : L"延伸", st.complexity == 1);
        drawPill(HitKind::MinorToggle, 0, "", 682.0f, 114.0f, 64.0f, 24.0f, st.isMinor ? L"小调" : L"大调", st.isMinor);

        const float cx = kBaseW * 0.5f;
        const float cy = 474.0f;
        constexpr float radii[4] = {94.0f, 160.0f, 226.0f, 294.0f};
        constexpr int ringCounts[4] = {5, 6, 7, 8};

        Gdiplus::Pen arcPen(Gdiplus::Color(255, 72, 72, 72), 1.2f);
        for (int r = 0; r < 4; ++r) {
            const float rad = radii[r];
            g.DrawArc(&arcPen, cx - rad, cy - rad, rad * 2.0f, rad * 2.0f, 192.0f, 156.0f);
        }

        {
            Gdiplus::RectF hubRc(cx - 50.0f, cy - 30.0f, 100.0f, 34.0f);
            Gdiplus::GraphicsPath hp;
            AddRoundedRect(hp, hubRc, 4.0f);
            Gdiplus::SolidBrush hbg(Gdiplus::Color(255, 68, 134, 174));
            Gdiplus::SolidBrush hw(Gdiplus::Color(255, 255, 255, 255));
            g.FillPath(&hbg, &hp);
            std::wstring cw = ReaperBridge::Utf8ToWide(st.currentChord.clean);
            g.DrawString(cw.c_str(), -1, g_canvas.fontLgB.get(), hubRc, &sfCenter, &hw);
        }

        size_t nodeIdx = 0;
        for (int rg = 0; rg < 4; ++rg) {
            const int cnt = ringCounts[rg];
            const float rad = radii[rg];
            const double startDeg = 166.0 - rg * 2.0;
            const double endDeg = 14.0 + rg * 2.0;
            for (int k = 0; k < cnt && nodeIdx < st.proxNodes.size(); ++k, ++nodeIdx) {
                const auto& nd = st.proxNodes[nodeIdx];
                const double t = (cnt > 1) ? (static_cast<double>(k) / static_cast<double>(cnt - 1)) : 0.5;
                const double deg = startDeg + (endDeg - startDeg) * t;
                const double radAng = deg * kPi / 180.0;
                const float nx = cx + rad * static_cast<float>(std::cos(radAng)) - 32.0f;
                const float ny = cy - rad * static_cast<float>(std::sin(radAng)) - 13.0f;
                const float nw = 64.0f;
                const float nh = 26.0f;

                const int zIdx = pushZone(HitKind::ChordCard, static_cast<int>(nodeIdx), nd.chord, nx, ny, nw, nh);
                const bool hov = (zIdx == hoverIdx);

                Gdiplus::RectF cr(nx, ny, nw, 21.0f);
                Gdiplus::GraphicsPath cp;
                AddRoundedRect(cp, cr, 2.5f);
                Gdiplus::SolidBrush cbg(hov ? Gdiplus::Color(255, 70, 70, 70) : Gdiplus::Color(255, 52, 52, 52));
                Gdiplus::Pen cpen(hov ? Gdiplus::Color(255, 108, 162, 198) : Gdiplus::Color(255, 76, 76, 76), 1.0f);
                g.FillPath(&cbg, &cp);
                g.DrawPath(&cpen, &cp);

                Gdiplus::PointF tri[3] = {
                    {nx + nw * 0.5f - 4.0f, ny + 21.0f},
                    {nx + nw * 0.5f + 4.0f, ny + 21.0f},
                    {nx + nw * 0.5f, ny + 26.0f},
                };
                Gdiplus::SolidBrush tbr(RgbToGdip(theory::TierAccentRgb(nd.tier)));
                g.FillPolygon(&tbr, tri, 3);

                Gdiplus::SolidBrush txtBr(Gdiplus::Color(255, 236, 242, 250));
                std::wstring cw = ReaperBridge::Utf8ToWide(nd.chord);
                g.DrawString(cw.c_str(), -1, g_canvas.fontMdB.get(), cr, &sfCenter, &txtBr);
            }
        }
    } else if (st.activeTab == 3) {
        static constexpr const wchar_t* kVoicingLabels[4] = {L"三和弦", L"七和弦", L"九和弦", L"挂留"};
        for (int v = 0; v < 4; ++v) {
            drawPill(HitKind::CofVoicing, v, "", 14.0f + v * 68.0f, 114.0f, 62.0f, 24.0f, kVoicingLabels[v], st.cofVoicing == v);
        }
        drawPill(HitKind::CofRotate, -1, "", 302.0f, 114.0f, 34.0f, 24.0f, L"↺", false);
        drawPill(HitKind::CofRotate, 1, "", 340.0f, 114.0f, 34.0f, 24.0f, L"↻", false);
        drawPill(HitKind::MinorToggle, 0, "", 682.0f, 114.0f, 64.0f, 24.0f, st.isMinor ? L"小调" : L"大调", st.isMinor);

        Gdiplus::Pen wheelDiv(Gdiplus::Color(255, 42, 42, 42), 2.0f);
        for (int i = 0; i < 12; ++i) {
            const float startAng = -105.0f + i * 30.0f;
            const bool isTopKey = (i == 0);
            const bool isNeighbor = (i == 1 || i == 11);

            {
                Gdiplus::GraphicsPath wp;
                wp.AddArc(kCofCx - kCofOuterR, kCofCy - kCofOuterR, kCofOuterR * 2.0f, kCofOuterR * 2.0f, startAng, 30.0f);
                wp.AddArc(kCofCx - kCofMidR, kCofCy - kCofMidR, kCofMidR * 2.0f, kCofMidR * 2.0f, startAng + 30.0f, -30.0f);
                wp.CloseFigure();

                Gdiplus::Color col = isTopKey && !st.isMinor
                                         ? Gdiplus::Color(255, 68, 134, 174)
                                         : (isNeighbor ? Gdiplus::Color(255, 62, 74, 82) : Gdiplus::Color(255, 54, 54, 54));
                Gdiplus::SolidBrush wb(col);
                g.FillPath(&wb, &wp);
                g.DrawPath(&wheelDiv, &wp);

                const double midRad = (startAng + 15.0) * kPi / 180.0;
                const float lx = kCofCx + (kCofOuterR + kCofMidR) * 0.5f * static_cast<float>(std::cos(midRad));
                const float ly = kCofCy + (kCofOuterR + kCofMidR) * 0.5f * static_cast<float>(std::sin(midRad));
                std::wstring txt = ReaperBridge::Utf8ToWide(st.cofData.majChords[static_cast<size_t>(i)]);
                Gdiplus::SolidBrush tb(Gdiplus::Color(255, 236, 236, 236));
                g.DrawString(txt.c_str(), -1, isTopKey ? g_canvas.fontMdB.get() : g_canvas.fontMd.get(),
                             Gdiplus::RectF(lx - 26.0f, ly - 10.0f, 52.0f, 20.0f), &sfCenter, &tb);
            }

            {
                Gdiplus::GraphicsPath ip;
                ip.AddArc(kCofCx - kCofMidR, kCofCy - kCofMidR, kCofMidR * 2.0f, kCofMidR * 2.0f, startAng, 30.0f);
                ip.AddArc(kCofCx - kCofInnerR, kCofCy - kCofInnerR, kCofInnerR * 2.0f, kCofInnerR * 2.0f, startAng + 30.0f, -30.0f);
                ip.CloseFigure();

                Gdiplus::Color col = isTopKey && st.isMinor
                                         ? Gdiplus::Color(255, 68, 134, 174)
                                         : (isNeighbor ? Gdiplus::Color(255, 54, 64, 72) : Gdiplus::Color(255, 46, 46, 46));
                Gdiplus::SolidBrush ib(col);
                g.FillPath(&ib, &ip);
                g.DrawPath(&wheelDiv, &ip);

                const double midRad = (startAng + 15.0) * kPi / 180.0;
                const float lx = kCofCx + (kCofMidR + kCofInnerR) * 0.5f * static_cast<float>(std::cos(midRad));
                const float ly = kCofCy + (kCofMidR + kCofInnerR) * 0.5f * static_cast<float>(std::sin(midRad));
                std::wstring txt = ReaperBridge::Utf8ToWide(st.cofData.minChords[static_cast<size_t>(i)]);
                Gdiplus::SolidBrush tb(Gdiplus::Color(255, 204, 204, 204));
                g.DrawString(txt.c_str(), -1, g_canvas.fontSm.get(),
                             Gdiplus::RectF(lx - 22.0f, ly - 9.0f, 44.0f, 18.0f), &sfCenter, &tb);
            }
        }

        Gdiplus::SolidBrush hubBr(Gdiplus::Color(255, 34, 34, 34));
        g.FillEllipse(&hubBr, kCofCx - kCofInnerR + 2.0f, kCofCy - kCofInnerR + 2.0f,
                      (kCofInnerR - 2.0f) * 2.0f, (kCofInnerR - 2.0f) * 2.0f);
        Gdiplus::SolidBrush hubTxt(Gdiplus::Color(255, 224, 194, 110));
        std::wstring hubW = ReaperBridge::Utf8ToWide(st.cofData.hubText);
        g.DrawString(hubW.c_str(), -1, g_canvas.fontMdB.get(),
                     Gdiplus::RectF(kCofCx - 44.0f, kCofCy - 14.0f, 88.0f, 28.0f), &sfCenter, &hubTxt);

        Gdiplus::SolidBrush titleBr(Gdiplus::Color(255, 226, 226, 226));
        std::wstring titleW = ReaperBridge::Utf8ToWide(st.cofData.title);
        g.DrawString(titleW.c_str(), -1, g_canvas.fontLgB.get(), Gdiplus::RectF(442.0f, 166.0f, 300.0f, 24.0f), &sfLeft, &titleBr);

        for (int d = 0; d < 7; ++d) {
            const float dx = 442.0f;
            const float dy = 200.0f + d * 41.0f;
            const float dw = 302.0f;
            const float dh = 34.0f;
            const std::string& chStr = st.cofData.diaChords[static_cast<size_t>(d)];
            const int zIdx = pushZone(HitKind::ChordCard, 100 + d, chStr, dx, dy, dw, dh);
            const bool hov = (zIdx == hoverIdx);

            Gdiplus::RectF dr(dx, dy, dw, dh);
            Gdiplus::GraphicsPath dp;
            AddRoundedRect(dp, dr, 2.5f);
            Gdiplus::SolidBrush dbg(hov ? Gdiplus::Color(255, 64, 64, 64) : Gdiplus::Color(255, 50, 50, 50));
            Gdiplus::Pen dpen(hov ? Gdiplus::Color(255, 108, 162, 198) : Gdiplus::Color(255, 68, 68, 68), 1.0f);
            g.FillPath(&dbg, &dp);
            g.DrawPath(&dpen, &dp);

            const int tier = (d == 0 || d == 5) ? 0 : ((d == 3 || d == 1) ? 1 : ((d == 4) ? 3 : 2));
            Gdiplus::SolidBrush barBr(RgbToGdip(theory::TierAccentRgb(tier)));
            g.FillRectangle(&barBr, dx + 2.0f, dy + 5.0f, 4.0f, dh - 10.0f);

            Gdiplus::SolidBrush degBr(Gdiplus::Color(255, 162, 174, 194));
            std::wstring dwTxt = ReaperBridge::Utf8ToWide(st.cofData.diaDegrees[static_cast<size_t>(d)]);
            g.DrawString(dwTxt.c_str(), -1, g_canvas.fontMdB.get(), Gdiplus::RectF(dx + 14.0f, dy, 46.0f, dh), &sfLeft, &degBr);

            Gdiplus::SolidBrush chBr(Gdiplus::Color(255, 240, 245, 252));
            std::wstring cwTxt = ReaperBridge::Utf8ToWide(chStr);
            g.DrawString(cwTxt.c_str(), -1, g_canvas.fontLgB.get(), Gdiplus::RectF(dx + 66.0f, dy, 218.0f, dh), &sfLeft, &chBr);
        }
    } else {
        Gdiplus::SolidBrush lblBr(Gdiplus::Color(255, 170, 182, 200));

        auto drawMeter = [&](float mx, const wchar_t* name, int val, int minV, int maxV, uint32_t fillRgb, bool bipolar) {
            std::wstring hdr = std::wstring(name) + L" " + std::to_wstring(val);
            g.DrawString(hdr.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(mx, 114.0f, 224.0f, 16.0f), &sfLeft, &lblBr);
            Gdiplus::RectF track(mx, 134.0f, 224.0f, 9.0f);
            Gdiplus::GraphicsPath tp;
            AddRoundedRect(tp, track, 4.0f);
            Gdiplus::SolidBrush tbg(Gdiplus::Color(255, 20, 23, 29));
            g.FillPath(&tbg, &tp);

            if (!bipolar) {
                const float ratio = std::clamp(static_cast<float>(val - minV) / static_cast<float>(maxV - minV), 0.04f, 1.0f);
                Gdiplus::RectF fill(track.X, track.Y, track.Width * ratio, track.Height);
                Gdiplus::GraphicsPath fp;
                AddRoundedRect(fp, fill, 4.0f);
                Gdiplus::SolidBrush fb(RgbToGdip(fillRgb));
                g.FillPath(&fb, &fp);
            } else {
                const float midX = track.X + track.Width * 0.5f;
                const float halfW = track.Width * 0.5f;
                Gdiplus::SolidBrush coolBg(Gdiplus::Color(55, 74, 152, 232));
                Gdiplus::SolidBrush warmBg(Gdiplus::Color(55, 235, 132, 58));
                g.FillRectangle(&coolBg, track.X, track.Y, halfW, track.Height);
                g.FillRectangle(&warmBg, midX, track.Y, halfW, track.Height);

                const float ratio = std::clamp(static_cast<float>(val) / 100.0f, -1.0f, 1.0f);
                if (ratio >= 0.0f) {
                    Gdiplus::SolidBrush wb(Gdiplus::Color(255, 235, 132, 58));
                    g.FillRectangle(&wb, midX, track.Y, halfW * ratio, track.Height);
                } else {
                    Gdiplus::SolidBrush cb(Gdiplus::Color(255, 74, 152, 232));
                    const float fw = halfW * (-ratio);
                    g.FillRectangle(&cb, midX - fw, track.Y, fw, track.Height);
                }
                const float thumbX = midX + halfW * ratio;
                Gdiplus::SolidBrush thumbBr(Gdiplus::Color(255, 245, 248, 252));
                g.FillRectangle(&thumbBr, thumbX - 2.0f, track.Y - 1.0f, 4.0f, track.Height + 2.0f);
            }
        };

        drawMeter(16.0f, L"谐和", st.colorInfo.consonance, 0, 100, 0xC48C44, false);
        drawMeter(268.0f, L"张力", st.colorInfo.tension, 0, 100,
                  st.colorInfo.tension >= 66 ? 0xEA5E5E : (st.colorInfo.tension >= 42 ? 0xE2C64A : 0x48BC64), false);
        drawMeter(520.0f, L"温度", st.colorInfo.temperature, -100, 100, 0xEB843A, true);

        static constexpr const wchar_t* kColorModes[4] = {L"↗ 明朗", L"↘ 深邃", L"↑ 增张", L"↓ 释放"};
        static constexpr uint32_t kColorModeAccents[4] = {0xD48A34, 0x3E7BB8, 0xC45454, 0x3C8B4F};
        for (int m = 0; m < 4; ++m) {
            drawPill(HitKind::ColorMode, m, "", 16.0f + m * 88.0f, 156.0f, 82.0f, 26.0f, kColorModes[m], st.colorMode == m, kColorModeAccents[m]);
        }
        drawPill(HitKind::ComplexityToggle, 0, "", 612.0f, 156.0f, 64.0f, 26.0f, st.complexity == 0 ? L"基础" : L"延伸", st.complexity == 1);
        drawPill(HitKind::MinorToggle, 0, "", 682.0f, 156.0f, 64.0f, 26.0f, st.isMinor ? L"小调" : L"大调", st.isMinor);

        for (size_t i = 0; i < st.colorSlots.size() && i < 12; ++i) {
            const auto& slot = st.colorSlots[i];
            const int row = static_cast<int>(i) / 4;
            const int col = static_cast<int>(i) % 4;
            const float cx = 16.0f + col * 184.0f;
            const float cy = 196.0f + row * 98.0f;
            const float cw = 176.0f;
            const float ch = 88.0f;

            const int zIdx = pushZone(HitKind::ChordCard, static_cast<int>(i), slot.chord, cx, cy, cw, ch);
            const bool hov = (zIdx == hoverIdx);

            Gdiplus::RectF cr(cx, cy, cw, ch);
            Gdiplus::GraphicsPath cp;
            AddRoundedRect(cp, cr, 3.0f);
            Gdiplus::SolidBrush cbg(hov ? Gdiplus::Color(255, 64, 64, 64) : Gdiplus::Color(255, 50, 50, 50));
            Gdiplus::Pen cpen(hov ? Gdiplus::Color(255, 108, 162, 198) : Gdiplus::Color(255, 68, 68, 68), 1.0f);
            g.FillPath(&cbg, &cp);
            g.DrawPath(&cpen, &cp);

            Gdiplus::SolidBrush barBr(RgbToGdip(theory::TierAccentRgb(slot.tier)));
            g.FillRectangle(&barBr, cx + 10.0f, cy + 6.0f, cw - 20.0f, 3.5f);

            Gdiplus::SolidBrush chTxt(Gdiplus::Color(255, 244, 248, 254));
            std::wstring cwStr = ReaperBridge::Utf8ToWide(slot.chord);
            g.DrawString(cwStr.c_str(), -1, g_canvas.fontLgB.get(), Gdiplus::RectF(cx + 10.0f, cy + 16.0f, cw - 20.0f, 26.0f), &sfCenter, &chTxt);

            Gdiplus::SolidBrush roleTxt(Gdiplus::Color(255, 178, 190, 208));
            std::wstring rwStr = ReaperBridge::Utf8ToWide(slot.role);
            g.DrawString(rwStr.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(cx + 8.0f, cy + 44.0f, cw - 16.0f, 18.0f), &sfCenter, &roleTxt);

            char deltaBuf[48];
            std::snprintf(deltaBuf, sizeof(deltaBuf), "温 %+d   张 %+d", slot.deltaTemp, slot.deltaTension);
            std::wstring dwStr = ReaperBridge::Utf8ToWide(deltaBuf);
            Gdiplus::SolidBrush subTxt(Gdiplus::Color(255, 134, 148, 168));
            g.DrawString(dwStr.c_str(), -1, g_canvas.fontSm.get(), Gdiplus::RectF(cx + 8.0f, cy + 64.0f, cw - 16.0f, 16.0f), &sfCenter, &subTxt);
        }
    }

    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_hitZones = std::move(zones);
    }

    BitBlt(hdc, 0, 0, clientW, clientH, g_canvas.memDc, 0, 0, SRCCOPY);
}

Gdiplus::PointF ClientToLogical(HWND hwnd, POINT pt) {
    RECT rc = {};
    GetClientRect(hwnd, &rc);
    const float w = static_cast<float>((std::max)(1L, rc.right - rc.left));
    const float h = static_cast<float>((std::max)(1L, rc.bottom - rc.top));
    return Gdiplus::PointF(static_cast<float>(pt.x) * (kBaseW / w),
                           static_cast<float>(pt.y) * (kBaseH / h));
}

bool HitTestCofWheelLogical(Gdiplus::PointF lpt, bool& outIsMinorRing, int& outSectorIdx) {
    const double dx = static_cast<double>(lpt.X) - kCofCx;
    const double dy = static_cast<double>(lpt.Y) - kCofCy;
    const double r = std::hypot(dx, dy);
    if (r < kCofInnerR || r > kCofOuterR) return false;

    double deg = std::atan2(dy, dx) * 180.0 / kPi;
    double shifted = std::fmod(deg + 105.0 + 360.0, 360.0);
    outSectorIdx = static_cast<int>(shifted / 30.0) % 12;
    outIsMinorRing = (r < kCofMidR);
    return true;
}

bool ParseBeatCount(std::string_view text, double& beats) {
    if (text.size() >= kBeatInputSize - 1) return false;
    auto positiveNumber = [](std::string_view part, double& value) {
        while (!part.empty() && (part.front() == ' ' || part.front() == '\t')) part.remove_prefix(1);
        while (!part.empty() && (part.back() == ' ' || part.back() == '\t')) part.remove_suffix(1);
        if (part.empty()) return false;
        const char* end = part.data() + part.size();
        const auto result = std::from_chars(part.data(), end, value, std::chars_format::fixed);
        return result.ec == std::errc{} && result.ptr == end && std::isfinite(value) && value > 0;
    };
    const auto slash = text.find('/');
    double numerator = 0, denominator = 1;
    if (!positiveNumber(text.substr(0, slash), numerator)) return false;
    if (slash != std::string_view::npos && !positiveNumber(text.substr(slash + 1), denominator)) return false;
    beats = numerator / denominator;
    return beats >= 1.0 / 960.0 && beats <= 1024.0;
}

ChordDuration ReadProjectDuration() {
    const auto saved = ReaperBridge::GetProjectExt(kWorkbenchDurationKey);
    if (saved.starts_with("bars:")) {
        const auto number = saved.substr(5);
        for (const auto& preset : kDurationPresets) {
            if (preset.inBars && preset.number == number) return preset;
        }
    } else if (saved.starts_with("beats:")) {
        const auto number = saved.substr(6);
        double beats = 0;
        if (ParseBeatCount(number, beats)) return {beats, false, number};
    }
    return kDefaultDuration;
}

void RestoreWorkbenchSettings() {
    const auto saved = ReaperBridge::GetProjectExt(kWorkbenchTabKey);
    const int tab = saved.size() == 1 && saved[0] >= '0' && saved[0] <= '4' ? saved[0] - '0' : 0;
    const auto duration = ReadProjectDuration();
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        if (g_wb.activeTab == tab && g_wb.duration == duration) return;
        g_wb.activeTab = tab;
        g_wb.duration = duration;
        g_hoverZoneIdx = -1;
        g_hitZones.clear();
    }
    if (g_wbHwnd) InvalidateRect(g_wbHwnd, nullptr, FALSE);
}

bool PromptBeatCount(const char* title, ChordDuration& duration) {
    if (!GetUserInputs) return false;
    char input[kBeatInputSize]{};
    std::snprintf(input, sizeof(input), "%s", duration.number.c_str());
    while (GetUserInputs(title, 1, "拍数", input, sizeof(input))) {
        std::string number(input);
        double beats = 0;
        if (ParseBeatCount(number, beats)) {
            std::erase(number, ' ');
            std::erase(number, '\t');
            duration = {beats, false, number};
            return true;
        }
        if (ShowMessageBox) ShowMessageBox("拍数无效，有效范围为 1/960 至 1024 拍。", title, 0);
    }
    return false;
}

void ResizeCurrentChord(const ChordSlot& original) {
    if (!original.item || !SetMediaItemInfo_Value || !TimeMap2_timeToBeats || !TimeMap2_beatsToTime) return;
    const double beats = TimeMap2_timeToBeats(nullptr, original.end, nullptr, nullptr, nullptr, nullptr)
                       - TimeMap2_timeToBeats(nullptr, original.start, nullptr, nullptr, nullptr, nullptr);
    char number[48]{};
    std::snprintf(number, sizeof(number), "%.10g", beats);
    ChordDuration duration{beats, false, number};
    if (!PromptBeatCount("调整当前和弦拍数", duration)) return;

    // 模态输入结束后重新定位，避免使用失效的 Item 或过期的相邻边界。
    const auto slot = FindChordSlot(FindChordTrack(), original.start);
    if (slot.item != original.item || slot.start != original.start || slot.end != original.end) return;
    const double end = DurationEnd(slot, duration);
    if (!std::isfinite(end) || end <= slot.start + kTimeEpsilon || std::abs(end - slot.end) < kTimeEpsilon) return;
    ScopedUndoBlock undo("RMF：调整和弦拍数");
    if (!SetMediaItemInfo_Value(slot.item, "D_LENGTH", end - slot.start)) return;
    if (UpdateItemInProject) UpdateItemInProject(slot.item);
    if (UpdateArrange) UpdateArrange();
    RefreshChordTrack();
}

void ShowDurationMenu(HWND hwnd, const Gdiplus::RectF& button) {
    if (!GetCursorPositionEx || !TimeMap2_timeToBeats) return;
    ReaProject* project = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    ChordDuration duration;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        duration = g_wb.duration;
    }
    const double cursor = GetCursorPositionEx(nullptr);
    const auto slot = FindChordSlot(FindChordTrack(), cursor);
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    constexpr int kCustom = 100, kResize = 101;
    bool isPreset = false;
    for (size_t i = 0; i < std::size(kDurationPresets); ++i) {
        const auto& preset = kDurationPresets[i];
        if (i && preset.inBars != kDurationPresets[i - 1].inBars) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        const bool selected = duration.inBars == preset.inBars && duration.amount == preset.amount;
        isPreset |= selected;
        AppendMenuW(menu, MF_STRING | (selected ? MF_CHECKED : 0), i + 1, preset.Label().c_str());
    }
    AppendMenuW(menu, MF_STRING | (isPreset ? 0 : MF_CHECKED), kCustom, L"自定义拍数…");
    if (slot.item) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, kResize, L"调整当前和弦拍数…");
    }

    RECT client{};
    GetClientRect(hwnd, &client);
    POINT anchor{static_cast<LONG>(button.X * static_cast<float>(client.right) / kBaseW),
                 static_cast<LONG>(button.GetBottom() * static_cast<float>(client.bottom) / kBaseH)};
    ClientToScreen(hwnd, &anchor);
    NativeUi::PreparePopup(hwnd, menu);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, anchor.x, anchor.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == kResize) {
        ResizeCurrentChord(slot);
        return;
    }
    if (cmd == kCustom) {
        if (duration.inBars) {
            int beatsPerBar = 4;
            TimeMap2_timeToBeats(nullptr, cursor, nullptr, &beatsPerBar, nullptr, nullptr);
            char number[32]{};
            std::snprintf(number, sizeof(number), "%g", duration.amount * beatsPerBar);
            duration.number = number;
        }
        if (!PromptBeatCount("自定义拍数", duration)) return;
    } else if (cmd > 0 && cmd <= static_cast<int>(std::size(kDurationPresets))) {
        duration = kDurationPresets[cmd - 1];
    } else {
        return;
    }
    if (EnumProjects && EnumProjects(-1, nullptr, 0) != project) return;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        if (g_wb.duration == duration) return;
        g_wb.duration = duration;
    }
    // 保留原单位和分数，避免变拍号时把一小节固定成若干拍。
    ScopedUndoBlock undo("RMF：设置和弦写入时长", project, 0);
    ReaperBridge::SetProjectExt(kWorkbenchDurationKey, (duration.inBars ? "bars:" : "beats:") + duration.number, project);
}

void HandleWorkbenchClick(HWND hwnd, POINT pt, bool rightClick) {
    const Gdiplus::PointF lpt = ClientToLogical(hwnd, pt);

    int activeTab = 0;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        activeTab = g_wb.activeTab;
    }

    if (activeTab == 3) {
        bool isMinRing = false;
        int sectorIdx = 0;
        if (HitTestCofWheelLogical(lpt, isMinRing, sectorIdx)) {
            std::string chordSym;
            {
                std::lock_guard<std::mutex> lock(g_ctMutex);
                chordSym = isMinRing
                               ? g_wb.cofData.minChords[static_cast<size_t>(sectorIdx)]
                               : g_wb.cofData.majChords[static_cast<size_t>(sectorIdx)];
            }
            if (!chordSym.empty()) {
                if (rightClick) SelectReferenceChord(chordSym, true);
                else InsertChordSymbolAtCursor(chordSym, true);
            }
            return;
        }
    }

    HitZone hit;
    {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        for (const auto& z : g_hitZones) {
            if (z.rc.Contains(lpt)) {
                hit = z;
                break;
            }
        }
    }
    if (hit.kind == HitKind::None) return;

    switch (hit.kind) {
    case HitKind::Tab: {
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            if (g_wb.activeTab == hit.param) break;
            g_wb.activeTab = hit.param;
        }
        ScopedUndoBlock undo("RMF：切换和弦工作台标签", nullptr, 0);
        ReaperBridge::SetProjectExt(kWorkbenchTabKey, std::to_string(hit.param));
        break;
    }
    case HitKind::PrevChordSlot:
        NavigateChordTrackSlot(-1);
        break;
    case HitKind::NextChordSlot:
        NavigateChordTrackSlot(1);
        break;
    case HitKind::ToggleAutoAdvance: {
        bool nextVal = true;
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            g_wb.autoAdvanceCursor = !g_wb.autoAdvanceCursor;
            nextVal = g_wb.autoAdvanceCursor;
        }
        StateStore::SetBool("ct_auto_advance", nextVal, true);
        break;
    }
    case HitKind::DurationMenu:
        ShowDurationMenu(hwnd, hit.rc);
        break;
    case HitKind::BtnCreateTrack: EnsureChordTrack(nullptr); break;
    case HitKind::BtnDetectMidi: DetectSelectedMidiToChordTrack(); break;
    case HitKind::BtnGenMidi: GenerateMidiFromChordTrackToSelectedTrack(); break;
    case HitKind::InferredScale: {
        int r = 0;
        std::string scId;
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            if (hit.param >= 0 && hit.param < static_cast<int>(g_wb.inferredScales.size())) {
                r = g_wb.inferredScales[static_cast<size_t>(hit.param)].root;
                scId = g_wb.inferredScales[static_cast<size_t>(hit.param)].scaleId;
                g_wb.keyRoot = r;
                g_wb.cofCenter = r;
                g_wb.isMinor = (scId == "minor" || scId == "dorian" || scId == "phrygian" ||
                                scId == "harmonic_minor" || scId == "melodic_minor");
                MarkAllTabsDirtyLocked();
            }
        }
        if (!scId.empty()) {
            if (const auto* scale = theory::FindScaleById(scId)) {
                HarmonyContext::SetKeyScale(r, scId, scale->mask, "chord-track");
                HarmonyContext::SetFollowChordTrack(false, "chord-track");
            }
        }
        break;
    }
    case HitKind::ChordCard:
        if (rightClick) SelectReferenceChord(hit.text, true);
        else InsertChordSymbolAtCursor(hit.text, true);
        break;
    case HitKind::EditRoot: { std::lock_guard<std::mutex> lock(g_ctMutex); g_wb.editRoot = hit.param; break; }
    case HitKind::EditQuality: { std::lock_guard<std::mutex> lock(g_ctMutex); g_wb.editQualIdx = hit.param; break; }
    case HitKind::EditBass: { std::lock_guard<std::mutex> lock(g_ctMutex); g_wb.editBass = hit.param; break; }
    case HitKind::EditInsert: {
        theory::ChordSpec spec;
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            spec.root = g_wb.editRoot;
            const auto& quals = theory::AllChordQualities();
            if (g_wb.editQualIdx >= 0 && g_wb.editQualIdx < static_cast<int>(quals.size())) {
                spec.quality = quals[static_cast<size_t>(g_wb.editQualIdx)].id;
            }
            spec.bass = g_wb.editBass;
        }
        InsertChordSymbolAtCursor(spec.FormatLabel(false), true);
        break;
    }
    case HitKind::VoicingOpBtn: ApplyMidiVoicingOp(static_cast<VoicingOp>(hit.param)); break;
    case HitKind::ListMode: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.listMode = hit.param;
        g_wb.dirtyTab[1] = true;
        break;
    }
    case HitKind::ComplexityToggle: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.complexity = (g_wb.complexity == 0) ? 1 : 0;
        g_wb.dirtyTab[1] = g_wb.dirtyTab[2] = g_wb.dirtyTab[4] = true;
        break;
    }
    case HitKind::MinorToggle: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.isMinor = !g_wb.isMinor;
        MarkAllTabsDirtyLocked();
        break;
    }
    case HitKind::ProxModeToggle: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.proxMode = hit.param;
        g_wb.dirtyTab[2] = true;
        break;
    }
    case HitKind::CofVoicing: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.cofVoicing = hit.param;
        g_wb.dirtyTab[3] = true;
        break;
    }
    case HitKind::CofRotate: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.cofCenter = ((g_wb.cofCenter + hit.param) % 12 + 12) % 12;
        g_wb.dirtyTab[3] = true;
        break;
    }
    case HitKind::ColorMode: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        g_wb.colorMode = hit.param;
        g_wb.dirtyTab[4] = true;
        break;
    }
    default: break;
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT CALLBACK ChordWorkbenchProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;
    case WM_GETMINMAXINFO: {
        auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
        mmi->ptMinTrackSize.x = 760;
        mmi->ptMinTrackSize.y = 508;
        return 0;
    }
    case WM_SETCURSOR: {
        if (LOWORD(lParam) == HTCLIENT) {
            POINT pt = {};
            GetCursorPos(&pt);
            ScreenToClient(hwnd, &pt);
            const Gdiplus::PointF lpt = ClientToLogical(hwnd, pt);
            bool interactive = false;
            {
                std::lock_guard<std::mutex> lock(g_ctMutex);
                if (g_hoverZoneIdx >= 0) {
                    interactive = true;
                } else if (g_wb.activeTab == 3) {
                    bool isMin = false;
                    int sec = 0;
                    interactive = HitTestCofWheelLogical(lpt, isMin, sec);
                }
            }
            SetCursor(LoadCursorW(nullptr, interactive ? IDC_HAND : IDC_ARROW));
            return TRUE;
        }
        break;
    }
    case WM_SIZE:
        if (wParam != SIZE_MINIMIZED) {
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    case WM_EXITSIZEMOVE: {
        if (!IsZoomed(hwnd) && !IsIconic(hwnd)) {
            RECT rc = {};
            GetWindowRect(hwnd, &rc);
            StateStore::SetInt("ct_wb_w", rc.right - rc.left, false);
            StateStore::SetInt("ct_wb_h", rc.bottom - rc.top, true);
        }
        return 0;
    }
    case WM_PAINT: {
        PAINTSTRUCT ps = {};
        HDC hdc = BeginPaint(hwnd, &ps);
        PaintWorkbench(hwnd, hdc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_MOUSEMOVE: {
        POINT pt = {static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        const Gdiplus::PointF lpt = ClientToLogical(hwnd, pt);
        int hit = -1;
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            for (size_t i = 0; i < g_hitZones.size(); ++i) {
                if (g_hitZones[i].rc.Contains(lpt)) {
                    hit = static_cast<int>(i);
                    break;
                }
            }
            if (g_hoverZoneIdx != hit) {
                g_hoverZoneIdx = hit;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
        }
        TRACKMOUSEEVENT tme = {};
        tme.cbSize = sizeof(tme);
        tme.dwFlags = TME_LEAVE;
        tme.hwndTrack = hwnd;
        TrackMouseEvent(&tme);
        return 0;
    }
    case WM_MOUSELEAVE: {
        std::lock_guard<std::mutex> lock(g_ctMutex);
        if (g_hoverZoneIdx != -1) {
            g_hoverZoneIdx = -1;
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_LBUTTONUP: {
        POINT pt = {static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        HandleWorkbenchClick(hwnd, pt, false);
        return 0;
    }
    case WM_RBUTTONUP: {
        POINT pt = {static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        HandleWorkbenchClick(hwnd, pt, true);
        return 0;
    }
    case WM_CLOSE:
        // 隐藏而非销毁，再次打开工作台 <1ms 零卡顿（进程/Mod 卸载时再销毁）
        ShowWindow(hwnd, SW_HIDE);
        return 0;
    case WM_DESTROY:
        g_canvas.ReleaseSurface();
        g_wbHwnd = nullptr;
        return 0;
    default:
        break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

HICON ResolveReaperAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) {
            return ic;
        }
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) {
            return ic;
        }
    }
    if (HMODULE exeMod = GetModuleHandleW(nullptr)) {
        const int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        const int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        for (WORD id : {static_cast<WORD>(101), static_cast<WORD>(100), static_cast<WORD>(1)}) {
            if (auto ic = static_cast<HICON>(LoadImageW(exeMod, MAKEINTRESOURCEW(id), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR))) {
                return ic;
            }
        }
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

void EnsureWorkbenchWindowCreated(bool showNow) {
    if (g_wbHwnd && IsWindow(g_wbHwnd)) {
        if (showNow) {
            if (IsIconic(g_wbHwnd)) {
                ShowWindow(g_wbHwnd, SW_RESTORE);
            } else {
                ShowWindow(g_wbHwnd, SW_SHOW);
            }
            SetForegroundWindow(g_wbHwnd);
            InvalidateRect(g_wbHwnd, nullptr, FALSE);
        }
        return;
    }

    HICON iconBig = ResolveReaperAppIcon(false);
    HICON iconSmall = ResolveReaperAppIcon(true);

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = ChordWorkbenchProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon = iconBig;
    wc.hIconSm = iconSmall;
    wc.lpszClassName = kChordWndClass;
    RegisterClassExW(&wc);

    HWND parent = ReaperBridge::MainHwnd();
    HMONITOR mon = MonitorFromWindow(parent ? parent : GetDesktopWindow(), MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    const int workW = mi.rcWork.right - mi.rcWork.left;
    const int workH = mi.rcWork.bottom - mi.rcWork.top;

    const int defW = std::clamp(static_cast<int>(workW * 0.56), 980, 1360);
    const int defH = std::clamp(static_cast<int>(workH * 0.60), 650, 920);
    const int winW = StateStore::GetInt("ct_wb_w", 760, workW, defW);
    const int winH = StateStore::GetInt("ct_wb_h", 508, workH, defH);

    const int x = mi.rcWork.left + (workW - winW) / 2;
    const int y = mi.rcWork.top + (workH - winH) / 2;

    g_wbHwnd = CreateWindowExW(
        0,
        kChordWndClass,
        L"和弦工作台",
        WS_OVERLAPPEDWINDOW,
        x, y, winW, winH,
        parent,
        nullptr,
        ReaperBridge::SelfInstance(),
        nullptr);

    if (g_wbHwnd) {
        if (iconBig) SendMessageW(g_wbHwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig));
        if (iconSmall) SendMessageW(g_wbHwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall));
        BOOL dark = TRUE;
        DwmSetWindowAttribute(g_wbHwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
        COLORREF captionCol = RGB(34, 34, 34);
        COLORREF textCol = RGB(224, 224, 224);
        COLORREF borderCol = RGB(68, 68, 68);
        DwmSetWindowAttribute(g_wbHwnd, 35 /*DWMWA_CAPTION_COLOR*/, &captionCol, sizeof(captionCol));
        DwmSetWindowAttribute(g_wbHwnd, 36 /*DWMWA_TEXT_COLOR*/, &textCol, sizeof(textCol));
        DwmSetWindowAttribute(g_wbHwnd, 34 /*DWMWA_BORDER_COLOR*/, &borderCol, sizeof(borderCol));

        // 预热 GDI+ 中文字体与首标签理论缓存，消除首次点击弹出时的冷启动延迟
        g_canvas.EnsureFonts();
        {
            std::lock_guard<std::mutex> lock(g_ctMutex);
            EnsureActiveTabDataLocked();
        }
        g_wbPrewarmed = true;

        if (showNow) {
            ShowWindow(g_wbHwnd, SW_SHOW);
            SetForegroundWindow(g_wbHwnd);
            UpdateWindow(g_wbHwnd);
        }
    }
}

void ShowChordWorkbench() {
    RestoreWorkbenchSettings();
    EnsureWorkbenchWindowCreated(true);
}

// ============================================================================
// 主编排视图 (trackview, ID=1000) 子类化：
// 零闪烁拦截双击和弦块（在 REAPER 弹出「备注：空对象」前直接吞掉 WM_LBUTTONDBLCLK）
// （播放线完全交由 REAPER 原生离屏 LICE 渲染，通过 Appearance -> 播放光标宽度调节）
// ============================================================================
LRESULT CALLBACK ArrangeViewChordSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR /*uIdSubclass*/,
    DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NCDESTROY) {
        g_arrangeSubclassed = false;
        g_arrangeViewHwnd = nullptr;
        RemoveWindowSubclass(hwnd, ArrangeViewChordSubclassProc, kArrangeViewSubclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_LBUTTONDBLCLK && g_ctEnabled.load(std::memory_order_acquire) &&
        GetItemFromPoint && GetMediaItem_Track && GetMediaItemInfo_Value) {
        MediaTrack* chordTr = FindChordTrack();
        if (chordTr) {
            POINT sp{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ClientToScreen(hwnd, &sp);
            MediaItem* hitItem = GetItemFromPoint(sp.x, sp.y, true, nullptr);
            if (hitItem && GetMediaItem_Track(hitItem) == chordTr) {
                // 零闪烁直接拦截双击事件，REAPER「备注：空对象」模态框根本不会创建！
                const double pos = GetMediaItemInfo_Value(hitItem, "D_POSITION");
                if (SetEditCurPos2) {
                    SetEditCurPos2(nullptr, pos, true, false);
                }
                theory::ChordSpec spec;
                if (ReadChordFromItem(hitItem, spec)) {
                    SelectReferenceChord(spec.FormatLabel(false), false, false);
                }
                ShowChordWorkbench();
                return 0;
            }
        }
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void PrewarmWhenIdle() {
    g_prewarmTask = 0;
    if (g_wbPrewarmed || !g_ctEnabled.load(std::memory_order_acquire)) return;
    if ((GetAsyncKeyState(VK_LBUTTON) | GetAsyncKeyState(VK_RBUTTON)) & 0x8000) {
        g_prewarmTask = ReaperBridge::ScheduleUiTask(200, PrewarmWhenIdle);
        return;
    }
    EnsureWorkbenchWindowCreated(false);
}

void EnsureArrangeViewSubclassed() noexcept {
    if (g_arrangeSubclassed && g_arrangeViewHwnd && IsWindow(g_arrangeViewHwnd)) return;
    HWND tv = ProjectContext::ArrangeTrackViewHwnd();
    if (!tv || !IsWindow(tv)) return;
    if (SetWindowSubclass(tv, ArrangeViewChordSubclassProc, kArrangeViewSubclassId, 0)) {
        g_arrangeViewHwnd = tv;
        g_arrangeSubclassed = true;
    }
}

// ============================================================================
// 原生 TCP 右键菜单注入（绝不覆写 REAPER 自带右键菜单，仅无缝追加和弦轨入口）
// ============================================================================
BOOL WINAPI Hook_ChordTrackTcpMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_tcpMenuHook);
    auto orig = g_tcpMenuHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;

    if (!guard.ShouldRun() || !g_ctEnabled.load(std::memory_order_acquire) || !hMenu || !hWnd) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (!mainHwnd || (hWnd != mainHwnd && GetAncestor(hWnd, GA_ROOT) != mainHwnd)) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    // 仅识别 TCP 轨道控制区右键菜单（40001=插入新轨道, 40005=移除轨道, 40062=复制轨道）
    const bool hasInsertTrack = (GetMenuState(hMenu, 40001, MF_BYCOMMAND) != static_cast<UINT>(-1));
    const bool hasTrackOps = (GetMenuState(hMenu, 40005, MF_BYCOMMAND) != static_cast<UINT>(-1)) ||
                             (GetMenuState(hMenu, 40062, MF_BYCOMMAND) != static_cast<UINT>(-1));
    if (!hasInsertTrack && !hasTrackOps) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    // 防止重复注入
    const bool alreadyInjected =
        (g_cmdOpenWorkbench > 0 && GetMenuState(hMenu, static_cast<UINT>(g_cmdOpenWorkbench), MF_BYCOMMAND) != static_cast<UINT>(-1));
    if (!alreadyInjected && (g_cmdCreateAndOpen > 0 || g_cmdOpenWorkbench > 0)) {
        // 尽量插在“插入新轨道 (40001)”紧下方，手感与 Cubase 右键新建和弦轨完全一致
        UINT insertPos = 0;
        bool found40001 = false;
        const int itemCnt = GetMenuItemCount(hMenu);
        for (int i = 0; i < itemCnt; ++i) {
            if (GetMenuItemID(hMenu, i) == 40001) {
                insertPos = static_cast<UINT>(i + 1);
                found40001 = true;
                break;
            }
        }

        const bool hasChordTr = (FindChordTrack() != nullptr);
        if (g_cmdCreateAndOpen > 0) {
            const wchar_t* label = hasChordTr
                ? L"🎼  定位和弦轨道"
                : L"🎼  新建和弦轨道";
            InsertMenuW(hMenu, insertPos++, MF_BYPOSITION | MF_STRING, static_cast<UINT_PTR>(g_cmdCreateAndOpen), label);
        }
        if (g_cmdOpenWorkbench > 0) {
            InsertMenuW(hMenu, insertPos++, MF_BYPOSITION | MF_STRING, static_cast<UINT_PTR>(g_cmdOpenWorkbench), L"🎹  和弦工作台...");
        }
        if (!found40001) {
            InsertMenuW(hMenu, insertPos++, MF_BYPOSITION | MF_SEPARATOR, 0, nullptr);
        }
    }

    NativeUi::PreparePopup(hWnd, hMenu);
    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    if ((uFlags & TPM_RETURNCMD) != 0) {
        const int cmd = static_cast<int>(ret);
        if (cmd != 0 && cmd == g_cmdCreateAndOpen) {
            EnsureChordTrack(nullptr);
            ShowChordWorkbench();
            return 0;
        }
        if (cmd != 0 && cmd == g_cmdOpenWorkbench) {
            ShowChordWorkbench();
            return 0;
        }
    }
    return ret;
}

// ============================================================================
// 真正的和弦轨体验：拦截双击和弦块弹出的 REAPER「备注：空对象」弹窗，直接打开和弦工作台
// ============================================================================
void OnObservedWindowEvent(const WindowEvent& ev) {
    if ((ev.kind != WindowEventKind::Shown && ev.kind != WindowEventKind::Activated) ||
        !ev.isDialog || !ev.hwnd || !g_ctEnabled.load(std::memory_order_acquire)) {
        return;
    }

    static HWND s_lastDismissedNotesHwnd = nullptr;
    if (ev.hwnd == s_lastDismissedNotesHwnd) return;

    wchar_t title[256] = {};
    GetWindowTextW(ev.hwnd, title, 256);
    if (title[0] == L'\0') return;
    if (wcsstr(title, L"备注") == nullptr && wcsstr(title, L"Notes") == nullptr && wcsstr(title, L"notes") == nullptr) {
        return;
    }

    MediaTrack* chordTr = FindChordTrack();
    if (!chordTr || !CountTrackMediaItems || !GetTrackMediaItem || !GetMediaItemInfo_Value) return;

    MediaItem* selectedChordItem = nullptr;
    const int count = CountTrackMediaItems(chordTr);
    for (int i = 0; i < count; ++i) {
        MediaItem* it = GetTrackMediaItem(chordTr, i);
        if (it && GetMediaItemInfo_Value(it, "B_UISEL") > 0.5) {
            selectedChordItem = it;
            break;
        }
    }
    if (!selectedChordItem) return;

    // 立刻隐藏并取消 REAPER 文本备注对话框（在 Activated/Shown 首帧拦截，杜绝弹窗闪烁）
    s_lastDismissedNotesHwnd = ev.hwnd;
    ShowWindow(ev.hwnd, SW_HIDE);
    PostMessageW(ev.hwnd, WM_COMMAND, IDCANCEL, 0);

    const double pos = GetMediaItemInfo_Value(selectedChordItem, "D_POSITION");
    theory::ChordSpec spec;
    const bool hasSpec = ReadChordFromItem(selectedChordItem, spec);
    const std::string sym = hasSpec ? spec.FormatLabel(false) : std::string();

    ReaperBridge::PostUiTask([pos, sym]() {
        if (SetEditCurPos2) {
            SetEditCurPos2(nullptr, pos, true, false);
        }
        if (!sym.empty()) {
            SelectReferenceChord(sym, false, false);
        }
        ShowChordWorkbench();
    });
}

class ChordTrackMod final : public IMod {
public:
    const char* Id() const noexcept override { return "chord-track"; }
    const char* DisplayName() const noexcept override { return "和弦轨道"; }
    ModDomain Domain() const noexcept override { return ModDomain::Harmony; }
    int Priority() const noexcept override { return 30; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        {
            const HarmonySnapshot hs = HarmonyContext::Snapshot();
            std::lock_guard<std::mutex> lock(g_ctMutex);
            g_wb.autoAdvanceCursor = StateStore::GetBool("ct_auto_advance", true);
            g_wb.keyRoot = std::clamp(hs.keyRoot, 0, 11);
            g_wb.isMinor = (hs.scaleId.find("minor") != std::string::npos ||
                            hs.scaleId == "dorian" || hs.scaleId == "phrygian" || hs.scaleId == "locrian");
            theory::ParseChordSymbol("Cmaj7", g_wb.currentChord);
            MarkAllTabsDirtyLocked();
        }

        auto regMain = [&](const std::string& id, const std::string& desc,
                           std::function<void()> cb, const std::string& menu) -> int {
            const int cmdId = CommandRegistry::Register(ModDomain::Harmony, id, desc, std::move(cb), menu, "🎼  和弦轨道", 0);
            if (cmdId > 0) ++actions;
            return cmdId;
        };

        auto regBoth = [&](const std::string& idMain, const std::string& idMidi,
                           const std::string& desc, std::function<void()> cb, const std::string& menu) {
            actions += CommandRegistry::RegisterPair(ModDomain::Harmony, idMain, idMidi, desc,
                                                     std::move(cb), menu, "🎼  和弦轨道");
        };

        g_cmdOpenWorkbench = regMain("RMF_CT_OPEN_WORKBENCH", "RMF：打开和弦工作台",
                []() { ShowChordWorkbench(); }, "🎹  和弦工作台...");

        g_cmdCreateAndOpen = regMain("RMF_CT_CREATE_AND_OPEN", "RMF：新建 / 定位和弦轨并打开工作台",
                []() {
                    EnsureChordTrack(nullptr);
                    ShowChordWorkbench();
                }, "🎼  新建和弦轨并打开");

        regMain("RMF_CT_CREATE_TRACK", "RMF：新建 / 定位和弦轨",
                []() { EnsureChordTrack(nullptr); }, "🎯  新建 / 定位和弦轨");

        regBoth("RMF_CT_DETECT_MIDI", "RMF_CT_MIDI_DETECT",
                "RMF：从选中 MIDI 识别和弦",
                []() { DetectSelectedMidiToChordTrack(); }, "🔍  从选中 MIDI 识别和弦");

        regMain("RMF_CT_GEN_MIDI", "RMF：从和弦轨生成 MIDI",
                []() { GenerateMidiFromChordTrackToSelectedTrack(); }, "🎵  从和弦轨生成 MIDI");

        regBoth("RMF_CT_INVERT_UP", "RMF_CT_MIDI_INVERT_UP",
                "RMF：和弦上转位",
                []() { ApplyMidiVoicingOp(VoicingOp::InvertUp); }, "🔼  上转位");

        regBoth("RMF_CT_INVERT_DOWN", "RMF_CT_MIDI_INVERT_DOWN",
                "RMF：和弦下转位",
                []() { ApplyMidiVoicingOp(VoicingOp::InvertDown); }, "🔽  下转位");

        regBoth("RMF_CT_DROP2", "RMF_CT_MIDI_DROP2",
                "RMF：Drop-2 排列",
                []() { ApplyMidiVoicingOp(VoicingOp::Drop2); }, "🔀  Drop-2");

        regBoth("RMF_CT_BASS_OCT", "RMF_CT_MIDI_BASS_OCT",
                "RMF：低音倍八度",
                []() { ApplyMidiVoicingOp(VoicingOp::AddBassOctave); }, "⏬  低音倍八度");

        auto applyScaleUpdate = [](const EventPayload& ev) {
            if (ev.GetString("source") == "chord-track") return;
            {
                std::lock_guard<std::mutex> lock(g_ctMutex);
                g_wb.keyRoot = std::clamp(ev.GetInt("root", 0), 0, 11);
                const std::string scId = ev.GetString("scale_id", "major");
                g_wb.isMinor = (scId.find("minor") != std::string::npos || scId == "dorian" || scId == "phrygian" || scId == "locrian");
                MarkAllTabsDirtyLocked();
            }
            if (g_wbHwnd && IsWindow(g_wbHwnd)) {
                InvalidateRect(g_wbHwnd, nullptr, FALSE);
            }
        };
        projectToken_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            if (!g_ctEnabled.load(std::memory_order_acquire)) return;
            const bool switched = ev.GetBool("project_switched");
            if (switched) RestoreWorkbenchSettings();
            // 拖拽、录制等连续编辑合并到原有的 100 ms 窗口，工程切换立即生效。
            const auto elapsed = GetTickCount64() - g_lastTimelineSyncMs;
            if (!switched && elapsed < 100) {
                if (!g_timelineTask) {
                    g_timelineTask = ReaperBridge::ScheduleUiTask(static_cast<unsigned>(100 - elapsed), [] {
                        g_timelineTask = 0;
                        SyncChordTimelineToHarmonyContext();
                        SyncActiveChord();
                    });
                }
                return;
            }
            SyncChordTimelineToHarmonyContext();
            SyncActiveChord();
        });
        positionToken_ = EventBus::Subscribe("project.position_changed", [](const EventPayload&) {
            SyncActiveChord();
        });
        harmonyScaleSyncToken_ = EventBus::Subscribe("harmony.scale_changed", applyScaleUpdate);

        refreshToken_ = EventBus::Subscribe("chord_track.refresh", [](const EventPayload& ev) {
            const std::string firstChord = ev.GetString("first_chord");
            ReaperBridge::PostUiTask([firstChord]() {
                RefreshChordTrack();
                std::string targetSym = firstChord;
                if (targetSym.empty()) {
                    const auto timeline = HarmonyContext::SharedChordTimeline();
                    if (!timeline->empty()) targetSym = timeline->front().label;
                }
                if (!targetSym.empty()) SelectReferenceChord(targetSym, false, false);
            });
        });

        openWbToken_ = EventBus::Subscribe("chord_track.open_workbench", [](const EventPayload& ev) {
            const std::string firstChord = ev.GetString("first_chord");
            ReaperBridge::PostUiTask([firstChord]() {
                if (!firstChord.empty()) {
                    SelectReferenceChord(firstChord, false, false);
                }
                ShowChordWorkbench();
            });
        });

        dialogToken_ = Win32DialogObserver::Subscribe([](const WindowEvent& ev) {
            OnObservedWindowEvent(ev);
        });

        arrangeToken_ = EventBus::Subscribe("project.arrange_view_changed", [](const EventPayload&) {
            EnsureArrangeViewSubclassed();
        });
        EnsureArrangeViewSubclassed();
        g_wbPrewarmed = false;
        hookTask_ = ReaperBridge::ScheduleUiTask(900, [] {
            if (HMODULE user32 = GetModuleHandleW(L"user32.dll")) {
                if (void* tpmAddr = reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu"))) {
                    if (HookRegistry::RegisterHook(
                            "chord-track", "TrackPopupMenu_TCP", tpmAddr,
                            reinterpret_cast<void*>(&Hook_ChordTrackTcpMenu), g_tcpMenuHook, HookPolicy::Chainable, false)) {
                        HookRegistry::EnableModHooksBatched("chord-track");
                    }
                }
            }
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "和弦轨道",
            "",
            []() { ShowChordWorkbench(); },
            "打开工作台",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "True Chord Track (Deferred TCP Menu + Zero-Flash DblClick + Prewarmed Workbench)";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool enabled = IsEnabledInState(state);
        if (g_ctEnabled.exchange(enabled, std::memory_order_acq_rel) == enabled) return;
        if (enabled) {
            if (!g_wbPrewarmed) g_prewarmTask = ReaperBridge::ScheduleUiTask(4500, PrewarmWhenIdle);
            SyncChordTimelineToHarmonyContext();
            SyncActiveChord();
        } else {
            ReaperBridge::RemoveTimerCallback(g_timelineTask);
            ReaperBridge::RemoveTimerCallback(g_prewarmTask);
            g_timelineTask = g_prewarmTask = 0;
            HarmonyContext::SetChordTimeline({}, "chord-track");
            if (HarmonyContext::SetActiveChord(false, "", 0, 0, "major", 0.0, 0.0, "chord-track")) {
                EventBus::Publish("chord_track.active_chord_changed", {{"has_chord", "0"}, {"chord_mask", "0"}});
            }
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        ReaperBridge::RemoveTimerCallback(hookTask_);
        ReaperBridge::RemoveTimerCallback(g_timelineTask);
        ReaperBridge::RemoveTimerCallback(g_prewarmTask);
        hookTask_ = g_timelineTask = g_prewarmTask = 0;
        if (dialogToken_) {
            Win32DialogObserver::Unsubscribe(dialogToken_);
            dialogToken_ = 0;
        }
        EventBus::Unsubscribe(projectToken_);
        EventBus::Unsubscribe(arrangeToken_);
        EventBus::Unsubscribe(positionToken_);
        if (harmonyScaleSyncToken_) {
            EventBus::Unsubscribe(harmonyScaleSyncToken_);
            harmonyScaleSyncToken_ = 0;
        }
        if (refreshToken_) {
            EventBus::Unsubscribe(refreshToken_);
            refreshToken_ = 0;
        }
        if (openWbToken_) {
            EventBus::Unsubscribe(openWbToken_);
            openWbToken_ = 0;
        }
        if (g_arrangeSubclassed && g_arrangeViewHwnd && IsWindow(g_arrangeViewHwnd)) {
            RemoveWindowSubclass(g_arrangeViewHwnd, ArrangeViewChordSubclassProc, kArrangeViewSubclassId);
        }
        g_arrangeSubclassed = false;
        g_arrangeViewHwnd = nullptr;
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 300);
        if (g_wbHwnd && IsWindow(g_wbHwnd)) {
            DestroyWindow(g_wbHwnd);
            g_wbHwnd = nullptr;
        }
        g_canvas.ReleaseAll();
        g_ctEnabled.store(false, std::memory_order_release);
    }

private:
    uint64_t hookTask_ = 0;
    Win32DialogObserver::Token dialogToken_ = 0;
    EventBus::Token projectToken_ = 0;
    EventBus::Token arrangeToken_ = 0;
    EventBus::Token positionToken_ = 0;
    EventBus::Token harmonyScaleSyncToken_ = 0;
    EventBus::Token refreshToken_ = 0;
    EventBus::Token openWbToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ChordTrackMod)
