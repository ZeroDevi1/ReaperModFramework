#include "midi_strum_engine.h"
#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include "rmf/native_editor_layout.h"
#include "rmf/native_theme.h"
#include "rmf/phrase_context.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <dwmapi.h>
#include <iterator>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr wchar_t kInspectorWndClass[] = L"RMF_MidiInspectorDockWnd";
constexpr wchar_t kTabBarWndClass[] = L"RMF_MidiSidebarTabBar";
constexpr char kDockIdent[] = "RMF_MIDI_INSPECTOR";
constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdToggleTrackList = 40818;
constexpr UINT_PTR kEditorSubclassId = 0x524D4945u;    // 'RMIE'
constexpr UINT_PTR kTrackListSubclassId = 0x524D4954u; // 'RMIT'

enum class SidebarTab : int {
    Inspector = 0,
    TrackList = 1,
};

struct GridOption {
    const char* label;
    double qn; // <= 0 表示跟随当前 MIDI 编辑器网格
};

constexpr GridOption kGridOptions[] = {
    {"跟随网格", 0.0},
    {"1/4", 1.0},
    {"1/8", 0.5},
    {"1/16", 0.25},
    {"1/32", 0.125},
    {"1/8 T", 1.0 / 3.0},
    {"1/16 T", 1.0 / 6.0},
    {"1/8 .", 0.75},
    {"1/16 .", 0.375},
};

enum class HitKind : uint8_t {
    None = 0,
    SectionToggle,
    BtnDockBack,
    BtnGhost,
    BtnMultiEdit,
    BtnGridPick,
    BtnTimeQ,
    SliderStrength,
    SliderSwing,
    BtnScaleRoot,
    BtnScaleType,
    BtnScaleQ,
    BtnFollowChord,
    // Cubase 16 风格 MIDI 扫弦（Strum）控件
    BtnStrumStarts,
    BtnStrumEnds,
    SliderStrumStartStr,
    SliderStrumStartSlope,
    SliderStrumStartPos,
    SliderStrumEndStr,
    SliderStrumEndSlope,
    SliderStrumMaxSpread,
    BtnStrumUnit,
    BtnStrumFixedEnds,
    BtnStrumAlternate,
    SliderStrumVelSlope,
    BtnStrumReset,
    BtnStrumApply,
    // 力度与音符属性
    SliderVelocity,
    BtnVelDelta,
    BtnVelCompress,
    BtnVelEqualize,
    BtnLenHalf,
    BtnLenDouble,
    BtnLegato,
    BtnTranspose,
};

struct HitZone {
    RECT rc{};
    HitKind kind = HitKind::None;
    int arg = 0;
};

struct NoteVelSnapshot {
    int noteIdx = 0;
    bool sel = false;
    bool muted = false;
    double startPpq = 0.0;
    double endPpq = 0.0;
    int chan = 0;
    int pitch = 60;
    int origVel = 96;
};

struct GdiPlusGuard {
    ULONG_PTR token = 0;
    void Ensure() {
        if (token) return;
        Gdiplus::GdiplusStartupInput in{};
        Gdiplus::GdiplusStartup(&token, &in, nullptr);
    }
    void Shutdown() {
        if (token) {
            Gdiplus::GdiplusShutdown(token);
            token = 0;
        }
    }
};

GdiPlusGuard g_gdip;

struct InspectorState {
    std::atomic<bool> modEnabled{true};

    // 模式：默认内嵌在钢琴卷帘右侧（与原生轨道列表同槽切换）；支持一键弹出独立可停靠窗
    bool popoutMode = false;
    SidebarTab activeTab = SidebarTab::Inspector;
    bool openedTrackListByUs = false;

    // 独立停靠/浮动窗口状态（popoutMode == true）
    HWND floatHwnd = nullptr;
    bool floatDocked = false;

    // 钢琴卷帘内嵌状态（popoutMode == false）
    HWND editorHwnd = nullptr;
    HWND tabBarHwnd = nullptr;
    HWND embeddedHwnd = nullptr;
    HWND trackListPane = nullptr;
    HWND trackListScroll = nullptr;
    bool editorSubclassed = false;
    bool trackListSubclassed = false;
    bool scrollSubclassed = false;

    // 原生槽位缓存（客户端坐标）
    int topToolbarBottom = 0;
    int nativeSlotTop = 0;
    int nativeSlotBottom = 0;
    int slotLeft = 0;
    int slotRight = 0;
    bool slotOnRight = true;
    bool inSelfMove = false;
    bool inAutoSplitterResize = false;
    bool pendingAutoWidth = false;

    // 双标签各自记忆宽度（DIP）
    int inspectorWidthDip = 276;
    int savedTrackListWidthDip = 0;

    // 顶栏标签 hover 状态
    int tabHoverIdx = -1; // 0=检查器, 1=轨道, 2=弹出

    bool classRegistered = false;

    // 量化参数（持久化）
    int gridIdx = 3; // 默认 1/16
    int strengthPct = 100;
    int swingPct = 50;

    // Cubase 16 风格扫弦参数与非破坏性预览会话
    rmf::strum::StrumParams strum{};
    rmf::strum::StrumSession strumSession{};
    int strumSessionSelCount = -1;
    int strumSessionTotalCount = -1;

    // 面板折叠状态与垂直滚动
    bool secQuantizeOpen = true;
    bool secScaleOpen = false;
    bool secStrumOpen = true;
    bool secVelocityOpen = true;
    bool secPropsOpen = false;
    int scrollY = 0;
    int maxScrollY = 0;

    // 缓存上下文摘要
    std::string trackName;
    uint32_t trackRgb = 0x7A8694;
    MidiNoteSelectionSummary noteSum{};
    int liveVelDisplay = 96;

    // 交互状态
    std::vector<HitZone> hits;
    int hoverIndex = -1;
    bool dragging = false;
    HitKind dragKind = HitKind::None;
    RECT dragRc{};
    int dragStartVelAvg = 96;
    MediaItem_Take* velDragTake = nullptr;
    MediaItem* velDragItem = nullptr;
    std::vector<NoteVelSnapshot> velDragNotes;
    bool velDragDirty = false;

    uint64_t layoutTask = 0;
    std::vector<EventBus::Token> evTokens;
};

InspectorState g_st;

// 前向声明
void SyncEmbeddedSidebar(HWND ed, bool triggerAutoWidth = false);
void DetachEmbeddedEditor(bool restoreTrackListBounds = true);
void OpenPopoutWindow(bool forceShow);
void ClosePopoutWindow(bool updatePref);
void SwitchToEmbeddedMode();
void SetActiveSidebarTab(SidebarTab tab, bool userInitiated);

HWND ActiveInspectorHwnd() noexcept {
    if (!g_st.popoutMode && g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd)) {
        return g_st.embeddedHwnd;
    }
    if (g_st.popoutMode && g_st.floatHwnd && IsWindow(g_st.floatHwnd)) {
        return g_st.floatHwnd;
    }
    return nullptr;
}

bool IsInspectorVisibleNow() noexcept {
    if (g_st.popoutMode) {
        return g_st.floatHwnd && IsWindow(g_st.floatHwnd) && IsWindowVisible(g_st.floatHwnd) != FALSE;
    }
    return g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd) && IsWindowVisible(g_st.embeddedHwnd) != FALSE &&
           g_st.activeTab == SidebarTab::Inspector;
}

bool IsNativeTrackListOpen() noexcept {
    return GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kMidiCmdToggleTrackList) == 1;
}

bool IsCanvasWindow(HWND child, const wchar_t* cls) noexcept {
    if (_wcsicmp(cls, L"REAPERmidiview") == 0 ||
        _wcsicmp(cls, L"MIDIPianoWindow") == 0 ||
        _wcsicmp(cls, L"MIDIScoreWindow") == 0 ||
        _wcsicmp(cls, L"REAPERmidievtlist") == 0) {
        return true;
    }
    const std::wstring txt = ReaperBridge::GetWindowTextWStr(child);
    return _wcsicmp(txt.c_str(), L"midiview") == 0 ||
           _wcsicmp(txt.c_str(), L"midipianoview") == 0 ||
           _wcsicmp(txt.c_str(), L"midiscoreview") == 0 ||
           _wcsicmp(txt.c_str(), L"midievtlist") == 0;
}

Gdiplus::Color PalCol(rmf::theme::ColorRgb c, uint8_t a = 255) noexcept {
    return Gdiplus::Color(a, c.r, c.g, c.b);
}

Gdiplus::Color RgbCol(uint32_t rgb, uint8_t a = 255) noexcept {
    return Gdiplus::Color(a,
                          static_cast<BYTE>((rgb >> 16) & 0xFF),
                          static_cast<BYTE>((rgb >> 8) & 0xFF),
                          static_cast<BYTE>(rgb & 0xFF));
}

RECT MakeRect(float x, float y, float w, float h) noexcept {
    return {
        static_cast<LONG>(std::floor(x)),
        static_cast<LONG>(std::floor(y)),
        static_cast<LONG>(std::ceil(x + w)),
        static_cast<LONG>(std::ceil(y + h)),
    };
}

void PushHit(const RECT& rc, HitKind kind, int arg = 0) {
    g_st.hits.push_back({rc, kind, arg});
}

void AddRoundRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float d = (std::min)(r * 2.0f, (std::min)(w, h));
    if (d <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Brush& br) {
    Gdiplus::GraphicsPath path;
    AddRoundRect(path, x, y, w, h, r);
    g.FillPath(&br, &path);
}

void DrawRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Pen& pen) {
    Gdiplus::GraphicsPath path;
    AddRoundRect(path, x, y, w, h, r);
    g.DrawPath(&pen, &path);
}

void DrawTextUtf8(Gdiplus::Graphics& g,
                  const std::string& text,
                  const Gdiplus::Font& font,
                  const Gdiplus::RectF& rect,
                  const Gdiplus::Brush& br,
                  Gdiplus::StringAlignment hAlign = Gdiplus::StringAlignmentNear,
                  Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    const std::wstring wtext = ReaperBridge::Utf8ToWide(text);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    g.DrawString(wtext.c_str(), -1, &font, rect, &fmt, &br);
}

// 绘制 1px 矢量弹出/收回图标（免除字体字形差异）
void DrawPopIcon(Gdiplus::Graphics& g, float cx, float cy, float sz, bool popOut, const Gdiplus::Pen& pen) {
    const float half = sz * 0.5f;
    const float x1 = cx - half;
    const float y1 = cy - half;
    const float x2 = cx + half;
    const float y2 = cy + half;
    // 窗口外框（留出右上角缺口）
    g.DrawLine(&pen, x1, y1 + sz * 0.25f, x1, y2);
    g.DrawLine(&pen, x1, y2, x2 - sz * 0.25f, y2);
    g.DrawLine(&pen, x1, y1 + sz * 0.25f, x1 + sz * 0.42f, y1 + sz * 0.25f);
    g.DrawLine(&pen, x2 - sz * 0.25f, y2, x2 - sz * 0.25f, y2 - sz * 0.42f);
    if (popOut) {
        // ↗ 箭头
        g.DrawLine(&pen, cx - sz * 0.08f, cy + sz * 0.08f, x2, y1);
        g.DrawLine(&pen, x2 - sz * 0.38f, y1, x2, y1);
        g.DrawLine(&pen, x2, y1, x2, y1 + sz * 0.38f);
    } else {
        // ↙ 箭头
        g.DrawLine(&pen, x2, y1, cx - sz * 0.05f, cy + sz * 0.05f);
        g.DrawLine(&pen, cx - sz * 0.05f, cy + sz * 0.05f, cx + sz * 0.32f, cy + sz * 0.05f);
        g.DrawLine(&pen, cx - sz * 0.05f, cy + sz * 0.05f, cx - sz * 0.05f, cy - sz * 0.32f);
    }
}

void RepaintPanel() noexcept {
    if (HWND h = ActiveInspectorHwnd()) {
        InvalidateRect(h, nullptr, FALSE);
    }
    if (g_st.tabBarHwnd && IsWindow(g_st.tabBarHwnd)) {
        InvalidateRect(g_st.tabBarHwnd, nullptr, FALSE);
    }
}

void RepaintMidiCanvas() noexcept {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.midiViewHwnd && IsWindow(ms.midiViewHwnd)) InvalidateRect(ms.midiViewHwnd, nullptr, FALSE);
    if (ms.pianoViewHwnd && IsWindow(ms.pianoViewHwnd)) InvalidateRect(ms.pianoViewHwnd, nullptr, FALSE);
}

int TabBarHeightPx(HWND hwnd) noexcept {
    const double dpi = NativeUi::GetDpiScale(hwnd ? hwnd : ReaperBridge::MainHwnd());
    return static_cast<int>(std::lround(30.0 * dpi));
}

void SaveStrumParams() {
    StateStore::SetBool("midi_strum_starts", g_st.strum.noteStarts, false);
    StateStore::SetInt("midi_strum_start_str", g_st.strum.startStrength, false);
    StateStore::SetInt("midi_strum_start_slope", g_st.strum.startSlope, false);
    StateStore::SetInt("midi_strum_start_pos", g_st.strum.startPosition, false);
    StateStore::SetBool("midi_strum_fixed_ends", g_st.strum.fixedNoteEnds, false);
    StateStore::SetBool("midi_strum_ends", g_st.strum.noteEnds, false);
    StateStore::SetInt("midi_strum_end_str", g_st.strum.endStrength, false);
    StateStore::SetInt("midi_strum_end_slope", g_st.strum.endSlope, false);
    StateStore::SetInt("midi_strum_unit", static_cast<int>(g_st.strum.spreadUnit), false);
    StateStore::SetInt("midi_strum_max_ms", g_st.strum.maxSpreadMs, false);
    StateStore::SetInt("midi_strum_max_beat", g_st.strum.maxSpreadBeatIdx, false);
    StateStore::SetBool("midi_strum_alt", g_st.strum.alternateDirection, false);
    StateStore::SetInt("midi_strum_vel_slope", g_st.strum.velocitySlope, true);
}

void LoadStrumParams() {
    g_st.strum.noteStarts = StateStore::GetBool("midi_strum_starts", true);
    g_st.strum.startStrength = StateStore::GetInt("midi_strum_start_str", -100, 100, 35);
    g_st.strum.startSlope = StateStore::GetInt("midi_strum_start_slope", -100, 100, 0);
    g_st.strum.startPosition = StateStore::GetInt("midi_strum_start_pos", -100, 100, 100);
    g_st.strum.fixedNoteEnds = StateStore::GetBool("midi_strum_fixed_ends", true);
    g_st.strum.noteEnds = StateStore::GetBool("midi_strum_ends", false);
    g_st.strum.endStrength = StateStore::GetInt("midi_strum_end_str", -100, 100, 0);
    g_st.strum.endSlope = StateStore::GetInt("midi_strum_end_slope", -100, 100, 0);
    g_st.strum.spreadUnit = static_cast<rmf::strum::SpreadUnit>(StateStore::GetInt("midi_strum_unit", 0, 1, 0));
    g_st.strum.maxSpreadMs = StateStore::GetInt("midi_strum_max_ms", 10, 250, 60);
    g_st.strum.maxSpreadBeatIdx = StateStore::GetInt("midi_strum_max_beat", 0, 3, 2);
    g_st.strum.alternateDirection = StateStore::GetBool("midi_strum_alt", false);
    g_st.strum.velocitySlope = StateStore::GetInt("midi_strum_vel_slope", -100, 100, 0);
}

// ============================================================================
// MIDI 原子编辑算法（严格只修改目标属性，保持其余属性无损且统一 ScopedUndoBlock）
// ============================================================================
bool ResolveActiveTake(MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTrack) noexcept {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    outTake = ms.activeTake;
    outItem = ms.activeItem;
    outTrack = ms.activeTrack;
    return outTake && ValidatePtr2(nullptr, outTake, "MediaItem_Take*") && TakeIsMIDI && TakeIsMIDI(outTake) && MIDI_CountEvts && MIDI_GetNote && MIDI_SetNote;
}

void RefreshNoteSummary() {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.activeTrack && ValidatePtr2(nullptr, ms.activeTrack, "MediaTrack*")) {
        if (GetTrackName) {
            char nb[128]{};
            GetTrackName(ms.activeTrack, nb, sizeof(nb));
            g_st.trackName = nb[0] ? std::string(nb) : "MIDI";
        }
        const int colNative = GetTrackColor ? GetTrackColor(ms.activeTrack) : 0;
        const auto c = rmf::theme::FromNativeReaperColor(colNative, rmf::theme::CurrentPalette().textSecondary);
        g_st.trackRgb = c.PackRgb();
    } else {
        g_st.trackName.clear();
        g_st.trackRgb = rmf::theme::CurrentPalette().border.PackRgb();
    }

    g_st.noteSum = MidiEditorContext::QueryNoteSelection(ms.activeTake);
    if (!g_st.dragging || g_st.dragKind != HitKind::SliderVelocity) {
        g_st.liveVelDisplay = g_st.noteSum.selectedNotes > 0 ? g_st.noteSum.avgVelocity : 96;
    }

    if (g_st.strumSession.take &&
        (g_st.strumSession.take != ms.activeTake ||
         g_st.strumSessionSelCount != g_st.noteSum.selectedNotes ||
         g_st.strumSessionTotalCount != g_st.noteSum.totalNotes)) {
        if (g_st.strumSession.dirty && ValidatePtr2(nullptr, g_st.strumSession.take, "MediaItem_Take*")) {
            rmf::strum::CommitSession(g_st.strumSession, g_st.strum);
        } else {
            g_st.strumSession.Clear();
        }
        g_st.strumSessionSelCount = -1;
        g_st.strumSessionTotalCount = -1;
    }
}

void TriggerStrumPreview() {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    if (!g_st.strumSession.IsActiveFor(take)) {
        if (!rmf::strum::BeginSession(g_st.strumSession, take, item, track)) return;
        g_st.strumSessionSelCount = g_st.noteSum.selectedNotes;
        g_st.strumSessionTotalCount = g_st.noteSum.totalNotes;
    }
    if (rmf::strum::PreviewSession(g_st.strumSession, g_st.strum)) {
        RepaintMidiCanvas();
    }
}

void CommitOrApplyStrum() {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    if (g_st.strumSession.IsActiveFor(take) && g_st.strumSession.dirty) {
        rmf::strum::CommitSession(g_st.strumSession, g_st.strum);
    } else {
        rmf::strum::ApplyOneShot(take, item, track, g_st.strum);
        g_st.strumSession.Clear();
    }
    g_st.strumSessionSelCount = -1;
    g_st.strumSessionTotalCount = -1;
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void ResetStrumPreview() {
    if (g_st.strumSession.dirty) {
        rmf::strum::ResetSession(g_st.strumSession);
        RepaintMidiCanvas();
    }
    g_st.strumSession.Clear();
    g_st.strumSessionSelCount = -1;
    g_st.strumSessionTotalCount = -1;
    RefreshNoteSummary();
    RepaintPanel();
}

void QuickStrumDirection(bool downstroke) {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    rmf::strum::StrumParams p = g_st.strum;
    p.noteStarts = true;
    const int mag = (std::max)(20, std::abs(p.startStrength));
    p.startStrength = downstroke ? mag : -mag;
    g_st.strum.startStrength = p.startStrength;
    g_st.strum.noteStarts = true;
    SaveStrumParams();

    if (g_st.strumSession.IsActiveFor(take) && g_st.strumSession.dirty) {
        rmf::strum::CommitSession(g_st.strumSession, p);
    } else {
        rmf::strum::ApplyOneShot(take, item, track, p);
        g_st.strumSession.Clear();
    }
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void ApplyTimeQuantize() {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;
    if (!MIDI_GetProjQNFromPPQPos || !MIDI_GetPPQPosFromProjTime || !TimeMap2_QNToTime) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    bool hasSelected = false;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double s = 0, e = 0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &sel, &muted, &s, &e, &ch, &p, &v) && sel) {
            hasSelected = true;
            break;
        }
    }

    double gridQN = kGridOptions[std::clamp(g_st.gridIdx, 0, static_cast<int>(std::size(kGridOptions)) - 1)].qn;
    if (gridQN <= 0.0) {
        gridQN = (MIDI_GetGrid ? MIDI_GetGrid(take, nullptr, nullptr) : 0.25);
        if (gridQN <= 1e-5 || gridQN > 16.0) gridQN = 0.25;
    }

    const double strength = std::clamp(g_st.strengthPct, 0, 100) / 100.0;
    const double swingRatio = std::clamp(g_st.swingPct, 0, 100) / 100.0;
    const double pairLen = gridQN * 2.0;
    const auto protectedNotes = PhraseContext::ProtectedNotes(track);

    ScopedUndoBlock undo("RMF：MIDI 时值量化");
    if (MIDI_DisableSort) MIDI_DisableSort(take);

    bool noSort = true;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double startPpq = 0.0, endPpq = 0.0;
        int chan = 0, pitch = 60, vel = 96;
        if (!MIDI_GetNote(take, i, &sel, &muted, &startPpq, &endPpq, &chan, &pitch, &vel)) continue;
        if (hasSelected && !sel) continue;
        if (pitch >= 0 && pitch < 128 && protectedNotes.test(static_cast<size_t>(pitch))) continue;

        const double durPpq = (std::max)(1.0, endPpq - startPpq);
        const double origQn = MIDI_GetProjQNFromPPQPos(take, startPpq);

        const double pairIdx = std::floor(origQn / pairLen);
        const double baseQn = pairIdx * pairLen;
        const double c0 = baseQn;
        const double c1 = baseQn + pairLen * swingRatio;
        const double c2 = baseQn + pairLen;

        double targetQn = c0;
        double bestDist = std::fabs(origQn - c0);
        if (std::fabs(origQn - c1) < bestDist) {
            bestDist = std::fabs(origQn - c1);
            targetQn = c1;
        }
        if (std::fabs(origQn - c2) < bestDist) {
            targetQn = c2;
        }

        const double newQn = origQn + (targetQn - origQn) * strength;
        const double newSec = TimeMap2_QNToTime(nullptr, newQn);
        const double newStartPpq = MIDI_GetPPQPosFromProjTime(take, newSec);
        const double newEndPpq = newStartPpq + durPpq;

        MIDI_SetNote(take, i, &sel, &muted, &newStartPpq, &newEndPpq, &chan, &pitch, &vel, &noSort);
    }

    if (MIDI_Sort) MIDI_Sort(take);
    if (item && UpdateItemInProject) UpdateItemInProject(item);
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void ApplyScaleQuantize() {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    bool hasSelected = false;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double s = 0, e = 0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &sel, &muted, &s, &e, &ch, &p, &v) && sel) {
            hasSelected = true;
            break;
        }
    }

    const HarmonySnapshot hSnap = HarmonyContext::Snapshot();
    int effRoot = 0;
    uint16_t effMask = 0x0AB5;
    HarmonyContext::ResolveEffectiveScale(effRoot, effMask);
    const auto protectedNotes = PhraseContext::ProtectedNotes(track);

    ScopedUndoBlock undo("RMF：音阶吸附");
    if (MIDI_DisableSort) MIDI_DisableSort(take);

    bool noSort = true;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double startPpq = 0.0, endPpq = 0.0;
        int chan = 0, pitch = 60, vel = 96;
        if (!MIDI_GetNote(take, i, &sel, &muted, &startPpq, &endPpq, &chan, &pitch, &vel)) continue;
        if (hasSelected && !sel) continue;
        if (pitch >= 0 && pitch < 128 && protectedNotes.test(static_cast<size_t>(pitch))) continue;

        int useRoot = effRoot;
        uint16_t useMask = effMask;
        if (hSnap.followChordTrack && MIDI_GetProjTimeFromPPQPos) {
            TimedChord tc{};
            if (HarmonyContext::ChordAtTime(MIDI_GetProjTimeFromPPQPos(take, startPpq), tc)) {
                useRoot = ((tc.rootPc % 12) + 12) % 12;
                if (const auto* sc = theory::FindScaleById(tc.scaleId)) {
                    useMask = sc->mask;
                }
            }
        }

        const int snapped = std::clamp(theory::NearestScalePitch(pitch, useRoot, useMask), 0, 127);
        if (snapped != pitch) {
            MIDI_SetNote(take, i, &sel, &muted, &startPpq, &endPpq, &chan, &snapped, &vel, &noSort);
        }
    }

    if (MIDI_Sort) MIDI_Sort(take);
    if (item && UpdateItemInProject) UpdateItemInProject(item);
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void BeginVelocityDrag() {
    g_st.velDragNotes.clear();
    g_st.velDragTake = nullptr;
    g_st.velDragItem = nullptr;
    g_st.velDragDirty = false;

    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    bool hasSelected = false;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double s = 0, e = 0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &sel, &muted, &s, &e, &ch, &p, &v) && sel) {
            hasSelected = true;
            break;
        }
    }

    int64_t sum = 0;
    for (int i = 0; i < noteCnt; ++i) {
        NoteVelSnapshot ns{};
        ns.noteIdx = i;
        if (!MIDI_GetNote(take, i, &ns.sel, &ns.muted, &ns.startPpq, &ns.endPpq, &ns.chan, &ns.pitch, &ns.origVel)) {
            continue;
        }
        if (hasSelected && !ns.sel) continue;
        sum += ns.origVel;
        g_st.velDragNotes.push_back(ns);
    }
    if (g_st.velDragNotes.empty()) return;

    g_st.velDragTake = take;
    g_st.velDragItem = item;
    g_st.dragStartVelAvg = std::clamp(static_cast<int>(std::lround(static_cast<double>(sum) / g_st.velDragNotes.size())), 1, 127);
    g_st.liveVelDisplay = g_st.dragStartVelAvg;
}

void ApplyVelocityPreview(int targetVel, bool uniformFlat) {
    targetVel = std::clamp(targetVel, 1, 127);
    g_st.liveVelDisplay = targetVel;
    if (!g_st.velDragTake || g_st.velDragNotes.empty() || !MIDI_SetNote ||
        !ValidatePtr2(nullptr, g_st.velDragTake, "MediaItem_Take*")) return;

    const int delta = targetVel - g_st.dragStartVelAvg;
    if (MIDI_DisableSort) MIDI_DisableSort(g_st.velDragTake);
    bool noSort = true;
    for (const auto& n : g_st.velDragNotes) {
        const int nextV = uniformFlat ? targetVel : std::clamp(n.origVel + delta, 1, 127);
        bool sel = n.sel, muted = n.muted;
        double s = n.startPpq, e = n.endPpq;
        int ch = n.chan, p = n.pitch, v = nextV;
        MIDI_SetNote(g_st.velDragTake, n.noteIdx, &sel, &muted, &s, &e, &ch, &p, &v, &noSort);
    }
    if (MIDI_Sort) MIDI_Sort(g_st.velDragTake);
    if (g_st.velDragItem && UpdateItemInProject) UpdateItemInProject(g_st.velDragItem);
    g_st.velDragDirty = true;
    RepaintMidiCanvas();
}

void CommitVelocityDrag() {
    if (g_st.velDragDirty && g_st.velDragTake && !g_st.velDragNotes.empty() && MIDI_SetNote &&
        ValidatePtr2(nullptr, g_st.velDragTake, "MediaItem_Take*")) {
        const bool uniform = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const int targetV = g_st.liveVelDisplay;
        if (MIDI_DisableSort) MIDI_DisableSort(g_st.velDragTake);
        bool noSort = true;
        for (const auto& n : g_st.velDragNotes) {
            bool sel = n.sel, muted = n.muted;
            double s = n.startPpq, e = n.endPpq;
            int ch = n.chan, p = n.pitch, v = n.origVel;
            MIDI_SetNote(g_st.velDragTake, n.noteIdx, &sel, &muted, &s, &e, &ch, &p, &v, &noSort);
        }
        if (MIDI_Sort) MIDI_Sort(g_st.velDragTake);

        ScopedUndoBlock undo("RMF：调整音符力度");
        ApplyVelocityPreview(targetV, uniform);
    }
    g_st.velDragNotes.clear();
    g_st.velDragTake = nullptr;
    g_st.velDragItem = nullptr;
    g_st.velDragDirty = false;
    RefreshNoteSummary();
}

void ApplyVelocityTransform(int mode, int deltaArg) {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    std::vector<NoteVelSnapshot> notes;
    bool hasSel = false;
    for (int i = 0; i < noteCnt; ++i) {
        NoteVelSnapshot ns{};
        ns.noteIdx = i;
        if (MIDI_GetNote(take, i, &ns.sel, &ns.muted, &ns.startPpq, &ns.endPpq, &ns.chan, &ns.pitch, &ns.origVel)) {
            if (ns.sel) hasSel = true;
            notes.push_back(ns);
        }
    }
    int64_t sum = 0;
    int cnt = 0;
    for (const auto& n : notes) {
        if (hasSel && !n.sel) continue;
        sum += n.origVel;
        ++cnt;
    }
    if (cnt <= 0) return;
    const double mean = static_cast<double>(sum) / cnt;

    ScopedUndoBlock undo("RMF：音符力度微调");
    if (MIDI_DisableSort) MIDI_DisableSort(take);
    bool noSort = true;
    for (const auto& n : notes) {
        if (hasSel && !n.sel) continue;
        int nextV = n.origVel;
        if (mode == 0) nextV = std::clamp(n.origVel + deltaArg, 1, 127);
        else if (mode == 1) nextV = std::clamp(static_cast<int>(std::lround(mean + (n.origVel - mean) * 0.65)), 1, 127);
        else if (mode == 2) nextV = std::clamp(static_cast<int>(std::lround(mean)), 1, 127);
        bool sel = n.sel, muted = n.muted;
        double s = n.startPpq, e = n.endPpq;
        int ch = n.chan, p = n.pitch;
        MIDI_SetNote(take, n.noteIdx, &sel, &muted, &s, &e, &ch, &p, &nextV, &noSort);
    }
    if (MIDI_Sort) MIDI_Sort(take);
    if (item && UpdateItemInProject) UpdateItemInProject(item);
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void ApplyLengthOrLegato(int mode) {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    std::vector<NoteVelSnapshot> target;
    bool hasSel = false;
    for (int i = 0; i < noteCnt; ++i) {
        NoteVelSnapshot ns{};
        ns.noteIdx = i;
        if (MIDI_GetNote(take, i, &ns.sel, &ns.muted, &ns.startPpq, &ns.endPpq, &ns.chan, &ns.pitch, &ns.origVel)) {
            if (ns.sel) hasSel = true;
            target.push_back(ns);
        }
    }
    std::vector<NoteVelSnapshot> active;
    for (const auto& n : target) {
        if (!hasSel || n.sel) active.push_back(n);
    }
    if (active.empty()) return;

    std::sort(active.begin(), active.end(), [](const NoteVelSnapshot& a, const NoteVelSnapshot& b) {
        return a.startPpq < b.startPpq;
    });

    ScopedUndoBlock undo(mode == 2 ? "RMF：音符连奏" : "RMF：调整音符时值");
    if (MIDI_DisableSort) MIDI_DisableSort(take);
    bool noSort = true;
    for (size_t k = 0; k < active.size(); ++k) {
        const auto& n = active[k];
        double newEnd = n.endPpq;
        if (mode == 0) {
            newEnd = n.startPpq + (std::max)(15.0, (n.endPpq - n.startPpq) * 0.5);
        } else if (mode == 1) {
            newEnd = n.startPpq + (std::max)(30.0, (n.endPpq - n.startPpq) * 2.0);
        } else if (mode == 2) {
            for (size_t j = k + 1; j < active.size(); ++j) {
                if (active[j].startPpq > n.startPpq + 8.0) {
                    newEnd = (std::max)(n.startPpq + 15.0, active[j].startPpq - 2.0);
                    break;
                }
            }
        }
        bool sel = n.sel, muted = n.muted;
        double s = n.startPpq;
        int ch = n.chan, p = n.pitch, v = n.origVel;
        MIDI_SetNote(take, n.noteIdx, &sel, &muted, &s, &newEnd, &ch, &p, &v, &noSort);
    }
    if (MIDI_Sort) MIDI_Sort(take);
    if (item && UpdateItemInProject) UpdateItemInProject(item);
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

void ApplyTranspose(int semitones) {
    if (semitones == 0) return;
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    if (!ResolveActiveTake(take, item, track)) return;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    bool hasSel = false;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double s = 0, e = 0;
        int ch = 0, p = 0, v = 0;
        if (MIDI_GetNote(take, i, &sel, &muted, &s, &e, &ch, &p, &v) && sel) {
            hasSel = true;
            break;
        }
    }

    const auto protectedNotes = PhraseContext::ProtectedNotes(track);
    ScopedUndoBlock undo("RMF：音符移调");
    if (MIDI_DisableSort) MIDI_DisableSort(take);
    bool noSort = true;
    for (int i = 0; i < noteCnt; ++i) {
        bool sel = false, muted = false;
        double s = 0, e = 0;
        int ch = 0, p = 60, v = 96;
        if (!MIDI_GetNote(take, i, &sel, &muted, &s, &e, &ch, &p, &v)) continue;
        if (hasSel && !sel) continue;
        if (p >= 0 && p < 128 && protectedNotes.test(static_cast<size_t>(p))) continue;
        const int nextP = std::clamp(p + semitones, 0, 127);
        MIDI_SetNote(take, i, &sel, &muted, &s, &e, &ch, &nextP, &v, &noSort);
    }
    if (MIDI_Sort) MIDI_Sort(take);
    if (item && UpdateItemInProject) UpdateItemInProject(item);
    RefreshNoteSummary();
    RepaintMidiCanvas();
    RepaintPanel();
}

// ============================================================================
// 钢琴卷帘右侧同槽切换顶栏 [ 检查器 | 轨道 | ↗ ]
// ============================================================================
int TabBarHitAt(HWND hwnd, int x, int y) noexcept {
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (y < 0 || y > h || x < 0 || x > w || w <= 24) return -1;
    const double dpi = NativeUi::GetDpiScale(hwnd);
    const int popW = static_cast<int>(std::lround(30.0 * dpi));
    if (x >= w - popW) return 2;
    const int tabAreaW = (std::max)(2, w - popW);
    return (x < tabAreaW / 2) ? 0 : 1;
}

void PaintTabBar(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 4 || h <= 4) {
        EndPaint(hwnd, &ps);
        return;
    }

    g_gdip.Ensure();
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    const double dpi = NativeUi::GetDpiScale(hwnd);
    const auto& pal = rmf::theme::CurrentPalette();
    const rmf::theme::ColorRgb mutedAccent = rmf::theme::MixRgb(pal.accent, pal.textSecondary, 0.42f);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::SolidBrush barBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&barBg, 0, 0, w, h);

        const float popW = static_cast<float>(30.0 * dpi);
        const float tabAreaW = (std::max)(20.0f, static_cast<float>(w) - popW);
        const float halfW = tabAreaW * 0.5f;

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font tabFont(&fam, static_cast<Gdiplus::REAL>(12.5 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font tabInactiveFont(&fam, static_cast<Gdiplus::REAL>(12.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::SolidBrush txtPri(PalCol(pal.textPrimary));
        Gdiplus::SolidBrush txtSec(PalCol(pal.textSecondary));
        Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
        Gdiplus::Pen subDiv(PalCol(pal.borderSubtle), 1.0f);

        auto drawTab = [&](int idx, float x, float tw, const char* label) {
            const bool active = (idx == 0 && g_st.activeTab == SidebarTab::Inspector) ||
                                (idx == 1 && g_st.activeTab == SidebarTab::TrackList);
            const bool hovered = (g_st.tabHoverIdx == idx);
            if (active) {
                Gdiplus::SolidBrush actBg(PalCol(pal.panelBg));
                g.FillRectangle(&actBg, x, 0.0f, tw, static_cast<float>(h));
                Gdiplus::SolidBrush underline(PalCol(mutedAccent, 215));
                g.FillRectangle(&underline, x + 1.0f, static_cast<float>(h) - static_cast<float>(2.0 * dpi),
                                tw - 2.0f, static_cast<float>(2.0 * dpi));
            } else if (hovered) {
                Gdiplus::SolidBrush hovBg(PalCol(rmf::theme::AdjustLuma(pal.toolbarBg, pal.isDark ? 6 : -6)));
                g.FillRectangle(&hovBg, x, 0.0f, tw, static_cast<float>(h));
            }
            DrawTextUtf8(g, label, active ? tabFont : tabInactiveFont,
                         Gdiplus::RectF(x, 0.0f, tw, static_cast<float>(h) - 1.0f),
                         (active || hovered) ? txtPri : txtSec,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        };

        drawTab(0, 0.0f, halfW, "检查器");
        drawTab(1, halfW, tabAreaW - halfW, "轨道");

        // 分隔线
        g.DrawLine(&subDiv, halfW, static_cast<float>(4.0 * dpi), halfW, static_cast<float>(h) - static_cast<float>(4.0 * dpi));
        g.DrawLine(&subDiv, tabAreaW, static_cast<float>(4.0 * dpi), tabAreaW, static_cast<float>(h) - static_cast<float>(4.0 * dpi));

        // 弹出独立窗按钮 ↗
        if (g_st.tabHoverIdx == 2) {
            Gdiplus::SolidBrush hovBg(PalCol(rmf::theme::AdjustLuma(pal.toolbarBg, pal.isDark ? 8 : -8)));
            g.FillRectangle(&hovBg, tabAreaW + 1.0f, 0.0f, popW - 1.0f, static_cast<float>(h));
        }
        Gdiplus::Pen icoPen(PalCol(g_st.tabHoverIdx == 2 ? pal.textPrimary : pal.textSecondary),
                            static_cast<float>(1.25 * dpi));
        DrawPopIcon(g, tabAreaW + popW * 0.5f, static_cast<float>(h) * 0.5f, static_cast<float>(11.0 * dpi), true, icoPen);

        // 底边分隔线与左侧边界线
        g.DrawLine(&borderPen, 0.0f, static_cast<float>(h) - 1.0f, static_cast<float>(w), static_cast<float>(h) - 1.0f);
        g.DrawLine(&subDiv, 0.0f, 0.0f, 0.0f, static_cast<float>(h));
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

LRESULT CALLBACK TabBarWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintTabBar(hwnd);
            return 0;
        case WM_MOUSEMOVE: {
            const int hi = TabBarHitAt(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (hi != g_st.tabHoverIdx) {
                g_st.tabHoverIdx = hi;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_st.tabHoverIdx != -1) {
                g_st.tabHoverIdx = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            const int hi = TabBarHitAt(hwnd, GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam));
            if (hi == 0) {
                SetActiveSidebarTab(SidebarTab::Inspector, true);
            } else if (hi == 1) {
                SetActiveSidebarTab(SidebarTab::TrackList, true);
            } else if (hi == 2) {
                OpenPopoutWindow(true);
            }
            return 0;
        }
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// REAPER 原生中性暗灰/浅灰重绘（兼容钢琴卷帘右侧窄单列与独立宽屏双列）
// ============================================================================
void PaintInspector(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w <= 4 || h <= 4) {
        EndPaint(hwnd, &ps);
        return;
    }

    g_gdip.Ensure();
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HGDIOBJ oldBmp = SelectObject(memDc, memBmp);

    g_st.hits.clear();
    const double dpi = NativeUi::GetDpiScale(hwnd);
    const auto& pal = rmf::theme::CurrentPalette();
    const bool isEmbedded = (hwnd == g_st.embeddedHwnd && !g_st.popoutMode);

    const rmf::theme::ColorRgb mutedAccent = rmf::theme::MixRgb(pal.accent, pal.textSecondary, 0.42f);
    const rmf::theme::ColorRgb sliderFillIdle = rmf::theme::MixRgb(pal.textSecondary, pal.wellBg, 0.56f);
    const rmf::theme::ColorRgb sliderFillDrag = rmf::theme::MixRgb(pal.accent, pal.textSecondary, 0.35f);
    const rmf::theme::ColorRgb primaryBtnBg = rmf::theme::AdjustLuma(pal.btnActiveBg, pal.isDark ? 4 : -4);
    const rmf::theme::ColorRgb primaryBtnBorder = rmf::theme::MixRgb(pal.accent, pal.border, 0.48f);

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::SolidBrush rootBg(PalCol(pal.panelBg));
        g.FillRectangle(&rootBg, 0, 0, w, h);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font titleFont(&fam, static_cast<Gdiplus::REAL>(12.5 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font labelFont(&fam, static_cast<Gdiplus::REAL>(12.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font tinyFont(&fam, static_cast<Gdiplus::REAL>(11.2 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        const float pad = static_cast<float>((w < static_cast<int>(235.0 * dpi) ? 7.5 : 10.0) * dpi);
        Gdiplus::SolidBrush txtPri(PalCol(pal.textPrimary));
        Gdiplus::SolidBrush txtSec(PalCol(pal.textSecondary));
        Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
        Gdiplus::Pen subDiv(PalCol(pal.borderSubtle), 1.0f);

        // 内嵌左侧 1px 分隔边界线
        if (isEmbedded) {
            g.DrawLine(&subDiv, 0.0f, 0.0f, 0.0f, static_cast<float>(h));
        }

        // ---- 紧凑原生摘要栏 ----
        const float topH = static_cast<float>((isEmbedded ? 32.0 : 36.0) * dpi);
        Gdiplus::SolidBrush topBg(PalCol(isEmbedded ? pal.surfaceBg : pal.toolbarBg));
        g.FillRectangle(&topBg, isEmbedded ? 1.0f : 0.0f, 0.0f, static_cast<float>(w) - (isEmbedded ? 1.0f : 0.0f), topH);
        g.DrawLine(&subDiv, 0.0f, topH - 1.0f, static_cast<float>(w), topH - 1.0f);

        const float barY = static_cast<float>(4.0 * dpi);
        const float barH = topH - barY * 2.0f;

        float rx = static_cast<float>(w) - pad;
        if (!isEmbedded) {
            // 弹出窗口右上角：一键收回钢琴卷帘右侧按钮 ↙
            const float dockW = static_cast<float>(28.0 * dpi);
            rx -= dockW;
            const int hitIdx = static_cast<int>(g_st.hits.size());
            const bool hov = (hitIdx == g_st.hoverIndex);
            Gdiplus::SolidBrush dBg(PalCol(hov ? rmf::theme::AdjustLuma(pal.btnBg, pal.isDark ? 6 : -6) : pal.btnBg));
            FillRoundRect(g, rx, barY, dockW, barH, static_cast<float>(2 * dpi), dBg);
            DrawRoundRect(g, rx, barY, dockW, barH, static_cast<float>(2 * dpi), borderPen);
            Gdiplus::Pen icoPen(PalCol(hov ? pal.textPrimary : pal.textSecondary), static_cast<float>(1.3 * dpi));
            DrawPopIcon(g, rx + dockW * 0.5f, barY + barH * 0.5f, static_cast<float>(11.0 * dpi), false, icoPen);
            PushHit(MakeRect(rx, barY, dockW, barH), HitKind::BtnDockBack);
            rx -= static_cast<float>(5.0 * dpi);
        }

        const float ghostW = static_cast<float>((w < static_cast<int>(235.0 * dpi) ? 46.0 : 62.0) * dpi);
        rx -= ghostW;
        const bool ghostOn = MidiEditorContext::IsGhostNotesEnabled();
        Gdiplus::SolidBrush gBg(PalCol(ghostOn ? pal.btnActiveBg : pal.btnBg));
        FillRoundRect(g, rx, barY, ghostW, barH, static_cast<float>(2 * dpi), gBg);
        Gdiplus::Pen gEd(PalCol(ghostOn ? primaryBtnBorder : pal.border), 1.0f);
        DrawRoundRect(g, rx, barY, ghostW, barH, static_cast<float>(2 * dpi), gEd);
        if (ghostOn) {
            Gdiplus::SolidBrush gBar(PalCol(mutedAccent));
            g.FillRectangle(&gBar, rx + 1.0f, barY + barH - static_cast<float>(2 * dpi), ghostW - 2.0f, static_cast<float>(2 * dpi));
        }
        DrawTextUtf8(g, w < static_cast<int>(235.0 * dpi) ? "幽灵" : "幽灵音符", tinyFont,
                     Gdiplus::RectF(rx, barY, ghostW, barH),
                     ghostOn ? txtPri : txtSec, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        PushHit(MakeRect(rx, barY, ghostW, barH), HitKind::BtnGhost);

        rx -= static_cast<float>(4.0 * dpi);
        const float focusW = static_cast<float>((w < static_cast<int>(235.0 * dpi) ? 40.0 : 48.0) * dpi);
        rx -= focusW;
        const bool activeOnly = MidiEditorContext::IsActiveItemOnlyFocus();
        Gdiplus::SolidBrush fBg(PalCol(activeOnly ? pal.btnActiveBg : pal.btnBg));
        FillRoundRect(g, rx, barY, focusW, barH, static_cast<float>(2 * dpi), fBg);
        Gdiplus::Pen fEd(PalCol(activeOnly ? primaryBtnBorder : pal.border), 1.0f);
        DrawRoundRect(g, rx, barY, focusW, barH, static_cast<float>(2 * dpi), fEd);
        if (activeOnly) {
            Gdiplus::SolidBrush fBar(PalCol(mutedAccent));
            g.FillRectangle(&fBar, rx + 1.0f, barY + barH - static_cast<float>(2 * dpi), focusW - 2.0f, static_cast<float>(2 * dpi));
        }
        DrawTextUtf8(g, activeOnly ? "专注" : "共编", tinyFont,
                     Gdiplus::RectF(rx, barY, focusW, barH),
                     activeOnly ? txtPri : txtSec, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        PushHit(MakeRect(rx, barY, focusW, barH), HitKind::BtnMultiEdit);

        const bool hasChord = !g_st.noteSum.detectedChord.empty();
        const float chordW = hasChord ? static_cast<float>(56.0 * dpi) : 0.0f;

        if (isEmbedded) {
            // 内嵌紧凑摘要：左侧 3px 轨色条 + 选中/总音符数 + 实时和弦徽章
            float lx = pad;
            Gdiplus::SolidBrush trStripe(RgbCol(g_st.trackRgb));
            g.FillRectangle(&trStripe, lx, barY + 1.0f, static_cast<float>(3.0 * dpi), barH - 2.0f);
            lx += static_cast<float>(7.0 * dpi);

            char cntBuf[32]{};
            if (g_st.noteSum.selectedNotes > 0) std::snprintf(cntBuf, sizeof(cntBuf), "%d 音符", g_st.noteSum.selectedNotes);
            else std::snprintf(cntBuf, sizeof(cntBuf), "共 %d", g_st.noteSum.totalNotes);

            const float availLeft = (std::max)(20.0f, rx - lx - static_cast<float>(4 * dpi));
            if (hasChord && availLeft > chordW + static_cast<float>(42 * dpi)) {
                const float cntW = availLeft - chordW - static_cast<float>(4 * dpi);
                DrawTextUtf8(g, cntBuf, tinyFont, Gdiplus::RectF(lx, barY, cntW, barH), txtSec);
                const float cx = rx - chordW - static_cast<float>(4 * dpi);
                Gdiplus::SolidBrush cBg(PalCol(pal.wellBg));
                FillRoundRect(g, cx, barY, chordW, barH, static_cast<float>(2 * dpi), cBg);
                DrawRoundRect(g, cx, barY, chordW, barH, static_cast<float>(2 * dpi), subDiv);
                DrawTextUtf8(g, g_st.noteSum.detectedChord, titleFont, Gdiplus::RectF(cx + 2, barY, chordW - 4, barH),
                             txtPri, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            } else {
                DrawTextUtf8(g, cntBuf, tinyFont, Gdiplus::RectF(lx, barY, availLeft, barH), txtSec);
            }
        } else {
            // 独立弹出窗口顶栏：轨名槽 + 音符数 + 和弦徽章
            if (hasChord) {
                rx -= chordW + static_cast<float>(4 * dpi);
                Gdiplus::SolidBrush cBg(PalCol(pal.wellBg));
                FillRoundRect(g, rx, barY, chordW, barH, static_cast<float>(2 * dpi), cBg);
                DrawRoundRect(g, rx, barY, chordW, barH, static_cast<float>(2 * dpi), subDiv);
                DrawTextUtf8(g, g_st.noteSum.detectedChord, titleFont, Gdiplus::RectF(rx + 2, barY, chordW - 4, barH),
                             txtPri, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            }

            const float cntW = static_cast<float>(56.0 * dpi);
            rx -= cntW + static_cast<float>(4 * dpi);
            char cntBuf[32]{};
            if (g_st.noteSum.selectedNotes > 0) std::snprintf(cntBuf, sizeof(cntBuf), "%d 音符", g_st.noteSum.selectedNotes);
            else std::snprintf(cntBuf, sizeof(cntBuf), "共 %d", g_st.noteSum.totalNotes);
            DrawTextUtf8(g, cntBuf, tinyFont, Gdiplus::RectF(rx, barY, cntW, barH),
                         txtSec, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

            const float trW = std::clamp(rx - pad - static_cast<float>(6 * dpi),
                                         static_cast<float>(52.0 * dpi),
                                         static_cast<float>(168.0 * dpi));
            Gdiplus::SolidBrush trBg(PalCol(pal.wellBg));
            g.FillRectangle(&trBg, pad, barY, trW, barH);
            g.DrawRectangle(&subDiv, pad, barY, trW, barH);
            Gdiplus::SolidBrush trStripe(RgbCol(g_st.trackRgb));
            g.FillRectangle(&trStripe, pad + 1.0f, barY + 1.0f, static_cast<float>(3.0 * dpi), barH - 2.0f);
            DrawTextUtf8(g, g_st.trackName.empty() ? "无活动 MIDI" : g_st.trackName, labelFont,
                         Gdiplus::RectF(pad + static_cast<float>(7 * dpi), barY, trW - static_cast<float>(10 * dpi), barH), txtPri);
        }

        // ---- 主内容区（钢琴卷帘右侧竖向单列；独立宽屏横向停靠时自动双列） ----
        const float bodyTopY = topH;
        const float bodyAvailH = (std::max)(40.0f, static_cast<float>(h) - bodyTopY);
        const bool wideMultiCol = (!isEmbedded) && (w >= static_cast<int>(std::lround(540.0 * dpi))) && (w > h * 1.25);

        g.SetClip(Gdiplus::RectF(0.0f, bodyTopY, static_cast<float>(w), bodyAvailH));

        const float sbReserve = (!wideMultiCol && g_st.maxScrollY > 0) ? static_cast<float>(7.0 * dpi) : 0.0f;
        const float ctrlH = static_cast<float>(26.0 * dpi);
        const float microH = static_cast<float>(24.0 * dpi);
        const float qBtnW = static_cast<float>(32.0 * dpi);
        const float gap = static_cast<float>(5.5 * dpi);

        auto inVisibleBody = [&](float top, float height) noexcept -> bool {
            return (top + height) >= bodyTopY && top <= static_cast<float>(h);
        };

        auto pushBodyHit = [&](float x, float by, float bw, float bh, HitKind hk, int arg = 0) {
            if (!inVisibleBody(by, bh)) return;
            const float cy1 = (std::max)(bodyTopY, by);
            const float cy2 = (std::min)(static_cast<float>(h), by + bh);
            if (cy2 > cy1 + 1.0f) {
                PushHit(MakeRect(x, cy1, bw, cy2 - cy1), hk, arg);
            }
        };

        auto drawSectionHeader = [&](float colX, float colW, float& y, const char* name, bool open, int secId) {
            const float sh = static_cast<float>(24.0 * dpi);
            if (inVisibleBody(y, sh)) {
                Gdiplus::SolidBrush shBg(PalCol(pal.surfaceBg));
                g.FillRectangle(&shBg, colX, y, colW, sh);
                g.DrawRectangle(&subDiv, colX, y, colW, sh);
                const std::string lbl = std::string(open ? "▾ " : "▸ ") + name;
                DrawTextUtf8(g, lbl, labelFont, Gdiplus::RectF(colX + static_cast<float>(7 * dpi), y, colW - static_cast<float>(12 * dpi), sh),
                             open ? txtPri : txtSec);
                pushBodyHit(colX, y, colW, sh, HitKind::SectionToggle, secId);
            }
            y += sh + static_cast<float>(7.0 * dpi);
        };

        auto drawFlatBtn = [&](float x, float by, float bw, float bh, const std::string& label,
                               bool primary, bool active, HitKind hk, int arg = 0, bool disabled = false) {
            if (!inVisibleBody(by, bh)) return;
            const int hitIdx = static_cast<int>(g_st.hits.size());
            const bool hovered = (!disabled && hitIdx == g_st.hoverIndex);
            rmf::theme::ColorRgb bgCol = disabled ? pal.panelBg
                                                  : (primary ? primaryBtnBg
                                                             : (active ? pal.btnActiveBg
                                                                       : (hovered ? rmf::theme::AdjustLuma(pal.btnBg, pal.isDark ? 6 : -6)
                                                                                  : pal.btnBg)));
            rmf::theme::ColorRgb edCol = disabled ? pal.borderSubtle
                                                  : ((primary || active) ? primaryBtnBorder
                                                                         : (hovered ? pal.borderFocus : pal.border));
            Gdiplus::SolidBrush bg(PalCol(bgCol));
            FillRoundRect(g, x, by, bw, bh, static_cast<float>(2 * dpi), bg);
            Gdiplus::Pen ed(PalCol(edCol), 1.0f);
            DrawRoundRect(g, x, by, bw, bh, static_cast<float>(2 * dpi), ed);
            if ((active || primary) && !disabled) {
                Gdiplus::SolidBrush bar(PalCol(primary ? pal.accent : mutedAccent, primary ? 210 : 185));
                g.FillRectangle(&bar, x + 1.0f, by + bh - static_cast<float>(2 * dpi), bw - 2.0f, static_cast<float>(2 * dpi));
            }
            Gdiplus::SolidBrush tb(disabled ? PalCol(pal.textMuted)
                                            : PalCol((active || primary || hovered) ? pal.textPrimary : pal.textSecondary));
            DrawTextUtf8(g, label, primary ? titleFont : labelFont, Gdiplus::RectF(x + 1.5f, by, bw - 3.0f, bh), tb,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            if (!disabled) pushBodyHit(x, by, bw, bh, hk, arg);
        };

        auto drawSliderRow = [&](float colX, float colW, float& y, const char* label, int val, int minV, int maxV,
                                 const char* valText, HitKind hk, bool bipolar = false,
                                 const char* sideBtnLabel = nullptr, HitKind sideBtnKind = HitKind::None, float sideBtnW = 0.0f) {
            const float rowH = static_cast<float>(17.0 * dpi);
            const float trkH = static_cast<float>(19.0 * dpi);
            const float trackW = (sideBtnLabel && sideBtnW > 0.0f) ? (std::max)(44.0f, colW - sideBtnW - gap) : colW;

            if (inVisibleBody(y, rowH + trkH + 4.0f)) {
                DrawTextUtf8(g, label, tinyFont, Gdiplus::RectF(colX, y, colW * 0.56f, rowH), txtSec);
                DrawTextUtf8(g, valText, tinyFont, Gdiplus::RectF(colX + colW * 0.44f, y, colW * 0.56f, rowH),
                             txtPri, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

                const float sy = y + rowH + static_cast<float>(2.5 * dpi);
                const Gdiplus::RectF sRc(colX, sy, trackW, trkH);
                const bool draggingThis = g_st.dragging && g_st.dragKind == hk;

                Gdiplus::SolidBrush sBg(PalCol(pal.wellBg));
                FillRoundRect(g, sRc.X, sRc.Y, sRc.Width, sRc.Height, static_cast<float>(2 * dpi), sBg);
                Gdiplus::Pen sEd(PalCol(draggingThis ? primaryBtnBorder : pal.borderSubtle), 1.0f);
                DrawRoundRect(g, sRc.X, sRc.Y, sRc.Width, sRc.Height, static_cast<float>(2 * dpi), sEd);

                const float norm = std::clamp(static_cast<float>(val - minV) / (std::max)(1.0f, static_cast<float>(maxV - minV)),
                                              0.0f, 1.0f);
                const rmf::theme::ColorRgb fillRgb = draggingThis ? sliderFillDrag : sliderFillIdle;

                if (bipolar) {
                    const float midX = sRc.X + sRc.Width * 0.5f;
                    const float valX = sRc.X + 1.0f + (sRc.Width - 2.0f) * norm;
                    Gdiplus::Pen midPen(PalCol(pal.border), 1.0f);
                    g.DrawLine(&midPen, midX, sRc.Y + 2.0f, midX, sRc.Y + sRc.Height - 2.0f);
                    if (std::fabs(valX - midX) > 1.0f) {
                        Gdiplus::SolidBrush fBr(PalCol(fillRgb, draggingThis ? 210 : 185));
                        g.FillRectangle(&fBr, (std::min)(midX, valX), sRc.Y + 2.0f, std::fabs(valX - midX), sRc.Height - 4.0f);
                    }
                    const float thumbX = std::clamp(valX, sRc.X + 2.0f, sRc.X + sRc.Width - 3.0f);
                    Gdiplus::Pen tPen(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
                    g.DrawLine(&tPen, thumbX, sRc.Y + 1.0f, thumbX, sRc.Y + sRc.Height - 1.0f);
                } else {
                    const float fillW = (sRc.Width - 2.0f) * norm;
                    if (fillW > 1.0f) {
                        Gdiplus::SolidBrush fBr(PalCol(fillRgb, draggingThis ? 210 : 185));
                        g.FillRectangle(&fBr, sRc.X + 1.0f, sRc.Y + 2.0f, fillW, sRc.Height - 4.0f);
                    }
                    const float thumbX = std::clamp(sRc.X + 1.0f + fillW, sRc.X + 2.0f, sRc.X + sRc.Width - 3.0f);
                    Gdiplus::Pen tPen(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
                    g.DrawLine(&tPen, thumbX, sRc.Y + 1.0f, thumbX, sRc.Y + sRc.Height - 1.0f);
                }

                pushBodyHit(sRc.X, sRc.Y - 2.0f, sRc.Width, sRc.Height + 4.0f, hk);

                if (sideBtnLabel && sideBtnW > 0.0f) {
                    drawFlatBtn(colX + trackW + gap, sy, sideBtnW, trkH, sideBtnLabel, false, false, sideBtnKind);
                }
            }
            y += rowH + static_cast<float>(2.5 * dpi) + trkH + static_cast<float>(7.0 * dpi);
        };

        auto drawStrumMiniPreview = [&](float px, float py, float pw, float ph) {
            if (!inVisibleBody(py, ph)) return;
            Gdiplus::SolidBrush bg(PalCol(pal.wellBg));
            FillRoundRect(g, px, py, pw, ph, static_cast<float>(2 * dpi), bg);
            Gdiplus::Pen ed(PalCol(g_st.strumSession.dirty ? primaryBtnBorder : pal.borderSubtle), 1.0f);
            DrawRoundRect(g, px, py, pw, ph, static_cast<float>(2 * dpi), ed);

            constexpr int kBars = 5;
            const float padX = static_cast<float>(3.5 * dpi);
            const float padY = static_cast<float>(2.5 * dpi);
            const float innerW = (std::max)(8.0f, pw - padX * 2.0f);
            const float innerH = (std::max)(8.0f, ph - padY * 2.0f);
            const float barH = (std::max)(1.5f, innerH / kBars - 1.1f);
            const float spreadRange = innerW * 0.42f;
            const float baseStart = px + padX + innerW * 0.22f;
            const float baseEnd = px + padX + innerW * 0.86f;

            const double posNorm = std::clamp(g_st.strum.startPosition, -100, 100) / 100.0;
            const double anchorFrac = (1.0 - posNorm) * 0.5;
            const double startMag = g_st.strum.noteStarts ? (std::abs(g_st.strum.startStrength) / 100.0) : 0.0;
            const double endMag = g_st.strum.noteEnds ? (std::abs(g_st.strum.endStrength) / 100.0) : 0.0;

            Gdiplus::SolidBrush barBr(PalCol(g_st.strumSession.dirty ? mutedAccent : pal.textSecondary));
            for (int i = 0; i < kBars; ++i) {
                const double uStart = (g_st.strum.startStrength >= 0)
                                          ? (static_cast<double>(i) / (kBars - 1))
                                          : (static_cast<double>(kBars - 1 - i) / (kBars - 1));
                const double cStart = rmf::strum::EvalSlopeCurve(uStart, g_st.strum.startSlope);
                const float x1 = std::clamp(baseStart + static_cast<float>((cStart - anchorFrac) * startMag) * spreadRange,
                                            px + 2.0f, px + pw - 5.0f);
                float x2 = baseEnd;
                if (g_st.strum.noteEnds) {
                    const double uEnd = (g_st.strum.endStrength >= 0)
                                            ? (static_cast<double>(i) / (kBars - 1))
                                            : (static_cast<double>(kBars - 1 - i) / (kBars - 1));
                    const double cEnd = rmf::strum::EvalSlopeCurve(uEnd, g_st.strum.endSlope);
                    x2 = baseEnd + static_cast<float>((cEnd - 0.5) * endMag) * (spreadRange * 0.65f);
                } else if (g_st.strum.noteStarts && !g_st.strum.fixedNoteEnds) {
                    x2 = x1 + (baseEnd - baseStart);
                }
                x2 = std::clamp(x2, x1 + 3.0f, px + pw - 2.0f);
                const float by = py + padY + (kBars - 1 - i) * (innerH / kBars);
                g.FillRectangle(&barBr, x1, by, x2 - x1, barH);
            }
        };

        auto renderQuantize = [&](float cx, float cw, float& y) {
            char vb[32]{};
            drawSectionHeader(cx, cw, y, "时值量化", g_st.secQuantizeOpen, 0);
            if (!g_st.secQuantizeOpen) return;
            const int gIdx = std::clamp(g_st.gridIdx, 0, static_cast<int>(std::size(kGridOptions)) - 1);
            drawFlatBtn(cx, y, cw - qBtnW - gap, ctrlH, std::string(kGridOptions[gIdx].label) + " ▾", false, false, HitKind::BtnGridPick);
            drawFlatBtn(cx + cw - qBtnW, y, qBtnW, ctrlH, "Q", true, false, HitKind::BtnTimeQ);
            y += ctrlH + static_cast<float>(6.0 * dpi);

            std::snprintf(vb, sizeof(vb), "%d%%", g_st.strengthPct);
            drawSliderRow(cx, cw, y, "强度", g_st.strengthPct, 0, 100, vb, HitKind::SliderStrength);
            std::snprintf(vb, sizeof(vb), "%d%%", g_st.swingPct);
            drawSliderRow(cx, cw, y, "摇摆", g_st.swingPct, 0, 100, vb, HitKind::SliderSwing);
        };

        auto renderScale = [&](float cx, float cw, float& y) {
            drawSectionHeader(cx, cw, y, "音阶吸附", g_st.secScaleOpen, 1);
            if (!g_st.secScaleOpen) return;
            const HarmonySnapshot hSnap = HarmonyContext::Snapshot();
            int effRoot = 0;
            uint16_t effMask = 0x0AB5;
            std::string effScaleId = "major";
            HarmonyContext::ResolveEffectiveScale(effRoot, effMask, &effScaleId);
            const auto* scDef = theory::FindScaleById(effScaleId);
            const std::string rootTxt = theory::PitchClassName(effRoot);
            const std::string scaleTxt = scDef ? scDef->nameZh : effScaleId;

            const float rootW = static_cast<float>(40.0 * dpi);
            const float scaleW = (std::max)(40.0f, cw - rootW - qBtnW - gap * 2.0f);
            drawFlatBtn(cx, y, rootW, ctrlH, rootTxt, false, false, HitKind::BtnScaleRoot);
            drawFlatBtn(cx + rootW + gap, y, scaleW, ctrlH, scaleTxt, false, false, HitKind::BtnScaleType);
            drawFlatBtn(cx + cw - qBtnW, y, qBtnW, ctrlH, "Q", true, false, HitKind::BtnScaleQ);
            y += ctrlH + static_cast<float>(4.5 * dpi);

            const std::string followLbl = (hSnap.followChordTrack && hSnap.hasActiveChord && !hSnap.activeChordLabel.empty())
                                              ? ("跟随和弦 · " + hSnap.activeChordLabel)
                                              : "跟随和弦轨";
            drawFlatBtn(cx, y, cw, microH, followLbl, false, hSnap.followChordTrack, HitKind::BtnFollowChord);
            y += microH + static_cast<float>(6.0 * dpi);
        };

        auto renderStrum = [&](float cx, float cw, float& y) {
            char vb[32]{};
            drawSectionHeader(cx, cw, y, "扫弦", g_st.secStrumOpen, 2);
            if (!g_st.secStrumOpen) return;

            const float previewW = static_cast<float>((cw < static_cast<float>(220 * dpi) ? 44.0 : 54.0) * dpi);
            const float modeBtnW = (std::max)(34.0f, (cw - previewW - gap * 2.0f) * 0.5f);
            drawFlatBtn(cx, y, modeBtnW, ctrlH, "起音", false, g_st.strum.noteStarts, HitKind::BtnStrumStarts);
            drawFlatBtn(cx + modeBtnW + gap, y, modeBtnW, ctrlH, "尾音", false, g_st.strum.noteEnds, HitKind::BtnStrumEnds);
            drawStrumMiniPreview(cx + cw - previewW, y, previewW, ctrlH);
            y += ctrlH + static_cast<float>(6.0 * dpi);

            if (g_st.strum.noteStarts) {
                std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.startStrength);
                drawSliderRow(cx, cw, y, "强度", g_st.strum.startStrength, -100, 100, vb, HitKind::SliderStrumStartStr, true);
                std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.startSlope);
                drawSliderRow(cx, cw, y, "斜率", g_st.strum.startSlope, -100, 100, vb, HitKind::SliderStrumStartSlope, true);
                std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.startPosition);
                drawSliderRow(cx, cw, y, "对齐", g_st.strum.startPosition, -100, 100, vb, HitKind::SliderStrumStartPos, true);
            }

            if (g_st.strum.noteEnds) {
                std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.endStrength);
                drawSliderRow(cx, cw, y, "尾音强度", g_st.strum.endStrength, -100, 100, vb, HitKind::SliderStrumEndStr, true);
                std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.endSlope);
                drawSliderRow(cx, cw, y, "尾音斜率", g_st.strum.endSlope, -100, 100, vb, HitKind::SliderStrumEndSlope, true);
            }

            const float unitW = static_cast<float>(38.0 * dpi);
            const char* unitLbl = (g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds) ? "ms" : "拍";
            if (g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds) {
                std::snprintf(vb, sizeof(vb), "%d ms", g_st.strum.maxSpreadMs);
                drawSliderRow(cx, cw, y, "最大跨度", g_st.strum.maxSpreadMs, 10, 250, vb,
                              HitKind::SliderStrumMaxSpread, false, unitLbl, HitKind::BtnStrumUnit, unitW);
            } else {
                drawSliderRow(cx, cw, y, "最大跨度", g_st.strum.maxSpreadBeatIdx, 0, 3,
                              rmf::strum::BeatSpreadLabel(g_st.strum.maxSpreadBeatIdx),
                              HitKind::SliderStrumMaxSpread, false, unitLbl, HitKind::BtnStrumUnit, unitW);
            }

            const float halfW = (cw - gap) * 0.5f;
            const bool fixedAvail = g_st.strum.noteStarts && !g_st.strum.noteEnds;
            drawFlatBtn(cx, y, halfW, microH, "固定尾音", false,
                        fixedAvail && g_st.strum.fixedNoteEnds, HitKind::BtnStrumFixedEnds, 0, !fixedAvail);
            drawFlatBtn(cx + halfW + gap, y, halfW, microH, "交替扫弦", false,
                        g_st.strum.alternateDirection, HitKind::BtnStrumAlternate);
            y += microH + static_cast<float>(6.0 * dpi);

            std::snprintf(vb, sizeof(vb), "%+d%%", g_st.strum.velocitySlope);
            drawSliderRow(cx, cw, y, "力度斜率", g_st.strum.velocitySlope, -100, 100, vb, HitKind::SliderStrumVelSlope, true);

            drawFlatBtn(cx, y, halfW, ctrlH, "重置", false, false, HitKind::BtnStrumReset);
            drawFlatBtn(cx + halfW + gap, y, halfW, ctrlH, "应用", true, false, HitKind::BtnStrumApply);
            y += ctrlH + static_cast<float>(7.0 * dpi);
        };

        auto renderVelocity = [&](float cx, float cw, float& y) {
            char vb[32]{};
            drawSectionHeader(cx, cw, y, "力度", g_st.secVelocityOpen, 3);
            if (!g_st.secVelocityOpen) return;
            std::snprintf(vb, sizeof(vb), "%d", g_st.liveVelDisplay);
            drawSliderRow(cx, cw, y, "目标力度", g_st.liveVelDisplay, 1, 127, vb, HitKind::SliderVelocity);
            const float microW = (cw - gap * 3.0f) / 4.0f;
            drawFlatBtn(cx, y, microW, microH, "-10", false, false, HitKind::BtnVelDelta, -10);
            drawFlatBtn(cx + (microW + gap) * 1.0f, y, microW, microH, "+10", false, false, HitKind::BtnVelDelta, 10);
            drawFlatBtn(cx + (microW + gap) * 2.0f, y, microW, microH, "柔化", false, false, HitKind::BtnVelCompress);
            drawFlatBtn(cx + (microW + gap) * 3.0f, y, microW, microH, "均衡", false, false, HitKind::BtnVelEqualize);
            y += microH + static_cast<float>(6.0 * dpi);
        };

        auto renderProps = [&](float cx, float cw, float& y) {
            drawSectionHeader(cx, cw, y, "音符属性", g_st.secPropsOpen, 4);
            if (!g_st.secPropsOpen) return;
            const float triW = (cw - gap * 2.0f) / 3.0f;
            const float microW = (cw - gap * 3.0f) / 4.0f;
            drawFlatBtn(cx, y, triW, microH, "×½", false, false, HitKind::BtnLenHalf);
            drawFlatBtn(cx + triW + gap, y, triW, microH, "×2", false, false, HitKind::BtnLenDouble);
            drawFlatBtn(cx + (triW + gap) * 2.0f, y, triW, microH, "连奏", false, false, HitKind::BtnLegato);
            y += microH + static_cast<float>(4.5 * dpi);

            drawFlatBtn(cx, y, microW, microH, "-12", false, false, HitKind::BtnTranspose, -12);
            drawFlatBtn(cx + (microW + gap) * 1.0f, y, microW, microH, "-1", false, false, HitKind::BtnTranspose, -1);
            drawFlatBtn(cx + (microW + gap) * 2.0f, y, microW, microH, "+1", false, false, HitKind::BtnTranspose, 1);
            drawFlatBtn(cx + (microW + gap) * 3.0f, y, microW, microH, "+12", false, false, HitKind::BtnTranspose, 12);
            y += microH + static_cast<float>(7.0 * dpi);
        };

        if (wideMultiCol) {
            const float colGap = static_cast<float>(12.0 * dpi);
            const float colW = (std::max)(160.0f, (static_cast<float>(w) - pad * 2.0f - colGap - static_cast<float>(7 * dpi)) * 0.5f);
            const float col1X = pad;
            const float col2X = pad + colW + colGap;
            const float startY = bodyTopY + static_cast<float>(7.0 * dpi) - static_cast<float>(g_st.scrollY);
            float y1 = startY;
            float y2 = startY;

            renderQuantize(col1X, colW, y1);
            renderScale(col1X, colW, y1);
            renderVelocity(col1X, colW, y1);
            renderProps(col1X, colW, y1);

            renderStrum(col2X, colW, y2);

            g.DrawLine(&subDiv, col1X + colW + colGap * 0.5f, bodyTopY + 4.0f,
                       col1X + colW + colGap * 0.5f, static_cast<float>(h) - 4.0f);

            const float maxBottom = (std::max)(y1, y2);
            const float totalH = (maxBottom - startY) + static_cast<float>(10.0 * dpi);
            g_st.maxScrollY = (std::max)(0, static_cast<int>(std::ceil(totalH - bodyAvailH)));
            g_st.scrollY = std::clamp(g_st.scrollY, 0, g_st.maxScrollY);
        } else {
            const float colW = (std::max)(100.0f, static_cast<float>(w) - pad * 2.0f - sbReserve);
            const float startY = bodyTopY + static_cast<float>(7.0 * dpi) - static_cast<float>(g_st.scrollY);
            float y = startY;

            renderQuantize(pad, colW, y);
            renderStrum(pad, colW, y);
            renderVelocity(pad, colW, y);
            renderScale(pad, colW, y);
            renderProps(pad, colW, y);

            const float totalH = (y - startY) + static_cast<float>(10.0 * dpi);
            g_st.maxScrollY = (std::max)(0, static_cast<int>(std::ceil(totalH - bodyAvailH)));
            g_st.scrollY = std::clamp(g_st.scrollY, 0, g_st.maxScrollY);
        }

        g.ResetClip();
        if (g_st.maxScrollY > 0) {
            const float sbW = static_cast<float>(4.0 * dpi);
            const float sbX = static_cast<float>(w) - sbW - 2.0f;
            const float totalH = bodyAvailH + static_cast<float>(g_st.maxScrollY);
            const float thumbH = (std::max)(static_cast<float>(22.0 * dpi), bodyAvailH * (bodyAvailH / (std::max)(1.0f, totalH)));
            const float ratio = static_cast<float>(g_st.scrollY) / static_cast<float>(g_st.maxScrollY);
            const float thumbY = bodyTopY + (bodyAvailH - thumbH) * ratio;
            Gdiplus::SolidBrush sbBr(PalCol(pal.border, 190));
            FillRoundRect(g, sbX, thumbY, sbW, thumbH, sbW * 0.5f, sbBr);
        }
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

int HitIndexAt(int x, int y) noexcept {
    for (int i = static_cast<int>(g_st.hits.size()) - 1; i >= 0; --i) {
        const auto& r = g_st.hits[static_cast<size_t>(i)].rc;
        if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
            return i;
        }
    }
    return -1;
}

void ShowGridPopup(HWND hwnd, const RECT& anchor) {
    HMENU m = CreatePopupMenu();
    if (!m) return;
    for (size_t i = 0; i < std::size(kGridOptions); ++i) {
        const UINT flags = MF_STRING | (static_cast<int>(i) == g_st.gridIdx ? MF_CHECKED : 0);
        AppendMenuW(m, flags, 100u + static_cast<UINT>(i), ReaperBridge::Utf8ToWide(kGridOptions[i].label).c_str());
    }
    POINT pt{anchor.left, anchor.bottom};
    ClientToScreen(hwnd, &pt);
    NativeUi::PreparePopup(hwnd, m);
    const UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd >= 100u && cmd < 100u + std::size(kGridOptions)) {
        g_st.gridIdx = static_cast<int>(cmd - 100u);
        StateStore::SetInt("midi_inspector_grid", g_st.gridIdx, true);
        RepaintPanel();
    }
}

void ShowScaleRootPopup(HWND hwnd, const RECT& anchor) {
    int curRoot = 0;
    uint16_t curMask = 0x0AB5;
    std::string curScale = "major";
    HarmonyContext::ResolveEffectiveScale(curRoot, curMask, &curScale);

    HMENU m = CreatePopupMenu();
    if (!m) return;
    for (int pc = 0; pc < 12; ++pc) {
        const UINT flags = MF_STRING | (pc == curRoot ? MF_CHECKED : 0);
        AppendMenuW(m, flags, 200u + static_cast<UINT>(pc), ReaperBridge::Utf8ToWide(theory::PitchClassName(pc)).c_str());
    }
    POINT pt{anchor.left, anchor.bottom};
    ClientToScreen(hwnd, &pt);
    NativeUi::PreparePopup(hwnd, m);
    const UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd >= 200u && cmd < 212u) {
        const int nextRoot = static_cast<int>(cmd - 200u);
        const auto* sc = theory::FindScaleById(curScale);
        HarmonyContext::SetFollowChordTrack(false, "midi-inspector");
        HarmonyContext::SetKeyScale(nextRoot, curScale, sc ? sc->mask : 0x0AB5, "midi-inspector");
        RepaintPanel();
    }
}

void ShowScaleTypePopup(HWND hwnd, const RECT& anchor) {
    int curRoot = 0;
    uint16_t curMask = 0x0AB5;
    std::string curScale = "major";
    HarmonyContext::ResolveEffectiveScale(curRoot, curMask, &curScale);
    const auto& scales = theory::AllScales();

    HMENU m = CreatePopupMenu();
    if (!m) return;
    for (size_t i = 0; i < scales.size(); ++i) {
        const UINT flags = MF_STRING | (curScale == scales[i].id ? MF_CHECKED : 0);
        AppendMenuW(m, flags, 300u + static_cast<UINT>(i), ReaperBridge::Utf8ToWide(scales[i].nameZh).c_str());
    }
    POINT pt{anchor.left, anchor.bottom};
    ClientToScreen(hwnd, &pt);
    NativeUi::PreparePopup(hwnd, m);
    const UINT cmd = TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN, pt.x, pt.y, hwnd, nullptr);
    DestroyMenu(m);
    if (cmd >= 300u && cmd < 300u + scales.size()) {
        const auto& sc = scales[cmd - 300u];
        HarmonyContext::SetFollowChordTrack(false, "midi-inspector");
        HarmonyContext::SetKeyScale(curRoot, sc.id, sc.mask, "midi-inspector");
        RepaintPanel();
    }
}

void UpdateSliderFromX(HitKind kind, const RECT& r, int mx) {
    const double t = std::clamp(static_cast<double>(mx - r.left) / (std::max)(1.0, static_cast<double>(r.right - r.left)), 0.0, 1.0);
    if (kind == HitKind::SliderStrength) {
        g_st.strengthPct = std::clamp(static_cast<int>(std::lround(t * 100.0)), 0, 100);
        StateStore::SetInt("midi_inspector_strength", g_st.strengthPct, true);
    } else if (kind == HitKind::SliderSwing) {
        g_st.swingPct = std::clamp(static_cast<int>(std::lround(t * 100.0)), 0, 100);
        StateStore::SetInt("midi_inspector_swing", g_st.swingPct, true);
    } else if (kind == HitKind::SliderVelocity) {
        const int targetV = std::clamp(1 + static_cast<int>(std::lround(t * 126.0)), 1, 127);
        const bool uniform = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        ApplyVelocityPreview(targetV, uniform);
    } else if (kind == HitKind::SliderStrumStartStr) {
        g_st.strum.startStrength = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumStartSlope) {
        g_st.strum.startSlope = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumStartPos) {
        g_st.strum.startPosition = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumEndStr) {
        g_st.strum.endStrength = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumEndSlope) {
        g_st.strum.endSlope = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumMaxSpread) {
        if (g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds) {
            g_st.strum.maxSpreadMs = std::clamp(static_cast<int>(std::lround(10.0 + t * 240.0)), 10, 250);
        } else {
            g_st.strum.maxSpreadBeatIdx = std::clamp(static_cast<int>(std::lround(t * 3.0)), 0, 3);
        }
        TriggerStrumPreview();
    } else if (kind == HitKind::SliderStrumVelSlope) {
        g_st.strum.velocitySlope = std::clamp(static_cast<int>(std::lround(-100.0 + t * 200.0)), -100, 100);
        TriggerStrumPreview();
    }
}

bool IsStrumSlider(HitKind k) noexcept {
    return k == HitKind::SliderStrumStartStr || k == HitKind::SliderStrumStartSlope ||
           k == HitKind::SliderStrumStartPos || k == HitKind::SliderStrumEndStr ||
           k == HitKind::SliderStrumEndSlope || k == HitKind::SliderStrumMaxSpread ||
           k == HitKind::SliderStrumVelSlope;
}

LRESULT CALLBACK InspectorWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_NCHITTEST: {
            if (hwnd == g_st.embeddedHwnd && !g_st.popoutMode) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                ScreenToClient(hwnd, &pt);
                const int grabW = static_cast<int>(std::lround(5.0 * NativeUi::GetDpiScale(hwnd)));
                if (g_st.slotOnRight) {
                    if (pt.x >= 0 && pt.x < grabW) return HTTRANSPARENT;
                } else {
                    const int w = rc.right - rc.left;
                    if (pt.x >= w - grabW && pt.x < w) return HTTRANSPARENT;
                }
            }
            break;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintInspector(hwnd);
            return 0;
        case WM_SHOWWINDOW:
            if (wParam && g_st.popoutMode) {
                RefreshNoteSummary();
                RepaintPanel();
            }
            break;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEWHEEL: {
            if (g_st.maxScrollY > 0) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                const int step = static_cast<int>(std::lround(36.0 * NativeUi::GetDpiScale(hwnd)));
                g_st.scrollY = std::clamp(g_st.scrollY - (delta > 0 ? step : -step), 0, g_st.maxScrollY);
                RepaintPanel();
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            if (hwnd == g_st.floatHwnd) SetFocus(hwnd);
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const int hi = HitIndexAt(mx, my);
            if (hi < 0) return 0;
            const HitZone hz = g_st.hits[static_cast<size_t>(hi)];

            switch (hz.kind) {
                case HitKind::BtnDockBack:
                    SwitchToEmbeddedMode();
                    return 0;
                case HitKind::SectionToggle: {
                    if (hz.arg == 0) {
                        g_st.secQuantizeOpen = !g_st.secQuantizeOpen;
                        StateStore::SetBool("midi_inspector_sec_q", g_st.secQuantizeOpen, true);
                    } else if (hz.arg == 1) {
                        g_st.secScaleOpen = !g_st.secScaleOpen;
                        StateStore::SetBool("midi_inspector_sec_sc", g_st.secScaleOpen, true);
                    } else if (hz.arg == 2) {
                        g_st.secStrumOpen = !g_st.secStrumOpen;
                        StateStore::SetBool("midi_inspector_sec_st", g_st.secStrumOpen, true);
                    } else if (hz.arg == 3) {
                        g_st.secVelocityOpen = !g_st.secVelocityOpen;
                        StateStore::SetBool("midi_inspector_sec_vel", g_st.secVelocityOpen, true);
                    } else if (hz.arg == 4) {
                        g_st.secPropsOpen = !g_st.secPropsOpen;
                        StateStore::SetBool("midi_inspector_sec_prop", g_st.secPropsOpen, true);
                    }
                    RepaintPanel();
                    return 0;
                }
                case HitKind::BtnGhost:
                    MidiEditorContext::ToggleGhostNotes();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnMultiEdit:
                    MidiEditorContext::SetActiveItemOnlyFocus(!MidiEditorContext::IsActiveItemOnlyFocus(), true);
                    RepaintPanel();
                    return 0;
                case HitKind::BtnGridPick:
                    ShowGridPopup(hwnd, hz.rc);
                    return 0;
                case HitKind::BtnTimeQ:
                    ApplyTimeQuantize();
                    return 0;
                case HitKind::BtnScaleRoot:
                    ShowScaleRootPopup(hwnd, hz.rc);
                    return 0;
                case HitKind::BtnScaleType:
                    ShowScaleTypePopup(hwnd, hz.rc);
                    return 0;
                case HitKind::BtnScaleQ:
                    ApplyScaleQuantize();
                    return 0;
                case HitKind::BtnFollowChord: {
                    const bool cur = HarmonyContext::Snapshot().followChordTrack;
                    HarmonyContext::SetFollowChordTrack(!cur, "midi-inspector");
                    RepaintPanel();
                    return 0;
                }
                case HitKind::BtnStrumStarts:
                    g_st.strum.noteStarts = !g_st.strum.noteStarts;
                    SaveStrumParams();
                    TriggerStrumPreview();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnStrumEnds:
                    g_st.strum.noteEnds = !g_st.strum.noteEnds;
                    SaveStrumParams();
                    TriggerStrumPreview();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnStrumUnit:
                    g_st.strum.spreadUnit = (g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds)
                                                ? rmf::strum::SpreadUnit::BeatFraction
                                                : rmf::strum::SpreadUnit::Milliseconds;
                    SaveStrumParams();
                    TriggerStrumPreview();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnStrumFixedEnds:
                    g_st.strum.fixedNoteEnds = !g_st.strum.fixedNoteEnds;
                    SaveStrumParams();
                    TriggerStrumPreview();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnStrumAlternate:
                    g_st.strum.alternateDirection = !g_st.strum.alternateDirection;
                    SaveStrumParams();
                    TriggerStrumPreview();
                    RepaintPanel();
                    return 0;
                case HitKind::BtnStrumReset:
                    ResetStrumPreview();
                    return 0;
                case HitKind::BtnStrumApply:
                    CommitOrApplyStrum();
                    return 0;
                case HitKind::SliderStrength:
                case HitKind::SliderSwing:
                case HitKind::SliderVelocity:
                case HitKind::SliderStrumStartStr:
                case HitKind::SliderStrumStartSlope:
                case HitKind::SliderStrumStartPos:
                case HitKind::SliderStrumEndStr:
                case HitKind::SliderStrumEndSlope:
                case HitKind::SliderStrumMaxSpread:
                case HitKind::SliderStrumVelSlope:
                    g_st.dragging = true;
                    g_st.dragKind = hz.kind;
                    g_st.dragRc = hz.rc;
                    if (hz.kind == HitKind::SliderVelocity) {
                        BeginVelocityDrag();
                    }
                    UpdateSliderFromX(hz.kind, hz.rc, mx);
                    SetCapture(hwnd);
                    RepaintPanel();
                    return 0;
                case HitKind::BtnVelDelta:
                    ApplyVelocityTransform(0, hz.arg);
                    return 0;
                case HitKind::BtnVelCompress:
                    ApplyVelocityTransform(1, 0);
                    return 0;
                case HitKind::BtnVelEqualize:
                    ApplyVelocityTransform(2, 0);
                    return 0;
                case HitKind::BtnLenHalf:
                    ApplyLengthOrLegato(0);
                    return 0;
                case HitKind::BtnLenDouble:
                    ApplyLengthOrLegato(1);
                    return 0;
                case HitKind::BtnLegato:
                    ApplyLengthOrLegato(2);
                    return 0;
                case HitKind::BtnTranspose:
                    ApplyTranspose(hz.arg);
                    return 0;
                default:
                    return 0;
            }
        }
        case WM_MOUSEMOVE: {
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            if (g_st.dragging) {
                UpdateSliderFromX(g_st.dragKind, g_st.dragRc, mx);
                RepaintPanel();
                return 0;
            }
            const int hi = HitIndexAt(mx, my);
            if (hi != g_st.hoverIndex) {
                g_st.hoverIndex = hi;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                RepaintPanel();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_st.hoverIndex != -1) {
                g_st.hoverIndex = -1;
                RepaintPanel();
            }
            return 0;
        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED: {
            if (g_st.dragging) {
                const HitKind finished = g_st.dragKind;
                g_st.dragging = false;
                g_st.dragKind = HitKind::None;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (finished == HitKind::SliderVelocity) {
                    CommitVelocityDrag();
                } else if (IsStrumSlider(finished)) {
                    SaveStrumParams();
                }
                RepaintPanel();
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const int hi = HitIndexAt(mx, my);
            if (hi < 0) return 0;
            const HitZone hz = g_st.hits[static_cast<size_t>(hi)];
            if (hz.kind == HitKind::SliderStrength) {
                g_st.strengthPct = 100;
                StateStore::SetInt("midi_inspector_strength", 100, true);
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderSwing) {
                g_st.swingPct = 50;
                StateStore::SetInt("midi_inspector_swing", 50, true);
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumStartStr) {
                g_st.strum.startStrength = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumStartSlope) {
                g_st.strum.startSlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumStartPos) {
                g_st.strum.startPosition = 100;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumEndStr) {
                g_st.strum.endStrength = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumEndSlope) {
                g_st.strum.endSlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumMaxSpread) {
                g_st.strum.maxSpreadMs = 60;
                g_st.strum.maxSpreadBeatIdx = 2;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz.kind == HitKind::SliderStrumVelSlope) {
                g_st.strum.velocitySlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            }
            return 0;
        }
        case WM_COMMAND:
            if (hwnd == g_st.floatHwnd && LOWORD(wParam) == IDCANCEL) {
                ClosePopoutWindow(true);
                return 0;
            }
            break;
        case WM_SYSCOMMAND:
            if (hwnd == g_st.floatHwnd && (wParam & 0xFFF0) == SC_CLOSE) {
                ClosePopoutWindow(true);
                return 0;
            }
            break;
        case WM_CLOSE:
            if (hwnd == g_st.floatHwnd) {
                ClosePopoutWindow(true);
            }
            return 0;
        case WM_DESTROY:
            if (g_st.floatHwnd == hwnd) {
                g_st.floatHwnd = nullptr;
                g_st.floatDocked = false;
            }
            if (g_st.embeddedHwnd == hwnd) {
                g_st.embeddedHwnd = nullptr;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void EnsureWindowClasses() {
    if (g_st.classRegistered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = InspectorWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kInspectorWndClass;
    const bool ok1 = RegisterClassExW(&wc) != 0;

    WNDCLASSEXW wcTab{};
    wcTab.cbSize = sizeof(wcTab);
    wcTab.style = CS_HREDRAW | CS_VREDRAW;
    wcTab.lpfnWndProc = TabBarWndProc;
    wcTab.hInstance = ReaperBridge::SelfInstance();
    wcTab.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wcTab.lpszClassName = kTabBarWndClass;
    const bool ok2 = RegisterClassExW(&wcTab) != 0;

    if (ok1 && ok2) g_st.classRegistered = true;
}

// ============================================================================
// 钢琴卷帘右侧同槽布局引擎（复用原生 Track List 槽位 + WM_WINDOWPOSCHANGING 零闪烁）
// ============================================================================
struct TrackListScan {
    HWND pane = nullptr;
    HWND scroll = nullptr;
    RECT paneRc{};
    RECT scrollRc{};
    int topToolbarBottom = 0;
    int mainRight = 0;
    bool onRight = true;
};

TrackListScan ScanEditorTrackList(HWND ed) {
    TrackListScan out{};
    if (!ed || !IsWindow(ed)) return out;

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    const int edH = edRc.bottom - edRc.top;
    if (edW < 320 || edH < 180) return out;

    struct ChildRow {
        HWND hwnd = nullptr;
        RECT rc{};
        bool isSb = false;
        bool isCanvas = false;
        bool isTopTb = false;
    };
    struct ScanCtx {
        HWND parent = nullptr;
        int topY = 0;
        std::vector<ChildRow> rows;
    } ctx{ed, 0, {}};

    EnumChildWindows(
        ed,
        [](HWND child, LPARAM lp) -> BOOL {
            auto* c = reinterpret_cast<ScanCtx*>(lp);
            if (!child || GetParent(child) != c->parent || !IsWindowVisible(child)) return TRUE;
            if (NativeEditorLayout::IsManagedChild(c->parent, child)) return TRUE;

            RECT r{};
            GetWindowRect(child, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(c->parent, &tl);
            ScreenToClient(c->parent, &br);
            const int w = br.x - tl.x;
            const int h = br.y - tl.y;
            if (w <= 0 || h <= 0) return TRUE;

            wchar_t cls[64]{};
            GetClassNameW(child, cls, 64);
            const bool isSb = (_wcsicmp(cls, L"ScrollBar") == 0);
            const bool isCanvas = IsCanvasWindow(child, cls);
            const bool isTopTb = (!isSb && !isCanvas && tl.y >= -2 && tl.y <= 6 && h >= 22 && h <= 76 && w >= 120);
            if (isTopTb && br.y > c->topY) c->topY = br.y;
            c->rows.push_back({child, {tl.x, tl.y, br.x, br.y}, isSb, isCanvas, isTopTb});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    out.topToolbarBottom = ctx.topY;

    // 若已附着的原生 Track List 依然有效且可见，优先直接复用（防止拖至较窄或较宽时误丢句柄）
    if (g_st.trackListPane && IsWindow(g_st.trackListPane) && GetParent(g_st.trackListPane) == ed &&
        IsWindowVisible(g_st.trackListPane)) {
        RECT r{};
        GetWindowRect(g_st.trackListPane, &r);
        POINT tl{r.left, r.top}, br{r.right, r.bottom};
        ScreenToClient(ed, &tl);
        ScreenToClient(ed, &br);
        const int w = br.x - tl.x;
        const int h = br.y - tl.y;
        if (w >= 32 && h >= 48) {
            out.pane = g_st.trackListPane;
            out.paneRc = {tl.x, tl.y, br.x, br.y};
            out.onRight = (tl.x > edW / 3);
        }
    }

    // 尚未附着时扫描 REAPER 原生 Track List 主体窗（高占主区域 >=50%，紧贴右缘或左缘）
    if (!out.pane) {
        int bestArea = 0;
        for (const auto& ch : ctx.rows) {
            if (ch.isTopTb || ch.isCanvas || ch.isSb) continue;
            const int w = ch.rc.right - ch.rc.left;
            const int h = ch.rc.bottom - ch.rc.top;
            if (h < static_cast<int>((edH - ctx.topY) * 0.50)) continue;
            if (w < 32 || w > static_cast<int>(edW * 0.70)) continue;

            const bool rightSide = (ch.rc.right >= edW - 36 && ch.rc.left > edW / 3);
            const bool leftSide = (ch.rc.left <= 16 && ch.rc.right < edW * 0.70);
            if (!rightSide && !leftSide) continue;

            const int area = w * h;
            if (area > bestArea) {
                bestArea = area;
                out.pane = ch.hwnd;
                out.paneRc = ch.rc;
                out.onRight = rightSide;
            }
        }
    }

    if (!out.pane) return out;

    // 查找附属于 Track List 右边缘的垂直滚动条（如有）
    for (const auto& ch : ctx.rows) {
        if (!ch.isSb || ch.hwnd == out.pane) continue;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;
        if (h < (out.paneRc.bottom - out.paneRc.top) / 2 || w > 40) continue;
        if (ch.rc.left >= out.paneRc.right - 2 && ch.rc.left <= out.paneRc.right + 6) {
            out.scroll = ch.hwnd;
            out.scrollRc = ch.rc;
            break;
        }
    }

    // 计算主区域（midiview + 主垂直滚动条）最右边界，用于精确定位原生分隔条中心
    if (out.onRight) {
        int mr = 0;
        for (const auto& ch : ctx.rows) {
            if (ch.isTopTb || ch.hwnd == out.pane || ch.hwnd == out.scroll) continue;
            if (ch.rc.right <= out.paneRc.left + 1 && ch.rc.top < out.paneRc.bottom - 12 && ch.rc.right > mr) {
                mr = ch.rc.right;
            }
        }
        out.mainRight = (mr > 0) ? mr : out.paneRc.left;
    }
    return out;
}

void PositionManagedOverlays(HWND ed, int left, int rawTop, int right, int rawBottom) {
    if (!ed || !IsWindow(ed)) return;
    const int slotW = right - left;
    const int slotH = rawBottom - rawTop;
    if (slotW < 48 || slotH < 64) return;

    const int tabH = TabBarHeightPx(ed);
    const bool inspectorActive = (g_st.activeTab == SidebarTab::Inspector);

    g_st.slotLeft = left;
    g_st.slotRight = right;
    g_st.nativeSlotTop = rawTop;
    g_st.nativeSlotBottom = rawBottom;

    if (g_st.tabBarHwnd && IsWindow(g_st.tabBarHwnd)) {
        SetWindowPos(g_st.tabBarHwnd, HWND_TOP, left, rawTop, slotW, tabH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }

    if (g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd)) {
        if (inspectorActive) {
            SetWindowPos(g_st.embeddedHwnd, HWND_TOP, left, rawTop + tabH, slotW, (std::max)(24, slotH - tabH),
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(g_st.embeddedHwnd, nullptr, FALSE);
        } else {
            ShowWindow(g_st.embeddedHwnd, SW_HIDE);
        }
    }

    // 确保原生 Track List 严格位于 tabBar 下方且在检查器模式下处于底层不抢绘制
    if (g_st.trackListPane && IsWindow(g_st.trackListPane)) {
        g_st.inSelfMove = true;
        RECT cur{};
        GetWindowRect(g_st.trackListPane, &cur);
        POINT tl{cur.left, cur.top}, br{cur.right, cur.bottom};
        ScreenToClient(ed, &tl);
        ScreenToClient(ed, &br);

        const int desiredY = rawTop + tabH;
        const int desiredH = (std::max)(24, rawBottom - desiredY);
        const int paneW = (g_st.trackListScroll && IsWindow(g_st.trackListScroll))
                              ? (std::max)(40, static_cast<int>(br.x - tl.x))
                              : slotW;
        HWND afterHwnd = (inspectorActive && g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd))
                             ? g_st.embeddedHwnd
                             : HWND_BOTTOM;
        SetWindowPos(g_st.trackListPane, afterHwnd, left, desiredY, paneW, desiredH,
                     SWP_NOACTIVATE | (inspectorActive ? 0u : SWP_NOZORDER));
        if (g_st.trackListScroll && IsWindow(g_st.trackListScroll)) {
            RECT sCur{};
            GetWindowRect(g_st.trackListScroll, &sCur);
            const int sw = sCur.right - sCur.left;
            SetWindowPos(g_st.trackListScroll, afterHwnd, right - sw, desiredY, sw, desiredH,
                         SWP_NOACTIVATE | (inspectorActive ? 0u : SWP_NOZORDER));
        }
        g_st.inSelfMove = false;
        if (!inspectorActive) {
            InvalidateRect(g_st.trackListPane, nullptr, TRUE);
            if (g_st.trackListScroll && IsWindow(g_st.trackListScroll)) {
                InvalidateRect(g_st.trackListScroll, nullptr, TRUE);
            }
        }
    }
}

void SyncOverlaysFromCommittedTrackList(HWND ed, HWND pane) {
    if (!ed || !IsWindow(ed) || !pane || !IsWindow(pane)) return;
    if (g_st.popoutMode || !IsNativeTrackListOpen()) return;

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    RECT pr{};
    GetWindowRect(pane, &pr);
    POINT tl{pr.left, pr.top}, br{pr.right, pr.bottom};
    ScreenToClient(ed, &tl);
    ScreenToClient(ed, &br);

    const int paneW = br.x - tl.x;
    const int paneH = br.y - tl.y;
    const int tabH = TabBarHeightPx(ed);
    if (paneW < 32 || paneH < 24) {
        if (g_st.tabBarHwnd && IsWindow(g_st.tabBarHwnd)) ShowWindow(g_st.tabBarHwnd, SW_HIDE);
        if (g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd)) ShowWindow(g_st.embeddedHwnd, SW_HIDE);
        return;
    }

    const bool onRight = (tl.x > edW / 3);
    int slotRight = onRight ? edW : static_cast<int>(br.x);
    if (!onRight && g_st.trackListScroll && IsWindow(g_st.trackListScroll) && IsWindowVisible(g_st.trackListScroll)) {
        RECT sr{};
        GetWindowRect(g_st.trackListScroll, &sr);
        POINT sbr{sr.right, sr.bottom};
        ScreenToClient(ed, &sbr);
        slotRight = (std::max)(slotRight, static_cast<int>(sbr.x));
    }
    const int slotLeft = static_cast<int>(tl.x);
    const int slotW = slotRight - slotLeft;
    if (slotW < 32) return;

    const int slotTop = (g_st.nativeSlotTop >= 0 && tl.y >= g_st.nativeSlotTop + tabH - 2)
                            ? g_st.nativeSlotTop
                            : (std::max)(0, static_cast<int>(tl.y) - tabH);
    const int contentTop = slotTop + tabH;
    const int contentH = (std::max)(24, static_cast<int>(br.y) - contentTop);

    g_st.slotOnRight = onRight;
    g_st.slotLeft = slotLeft;
    g_st.slotRight = slotRight;
    g_st.nativeSlotTop = slotTop;
    g_st.nativeSlotBottom = static_cast<int>(br.y);

    if (g_st.tabBarHwnd && IsWindow(g_st.tabBarHwnd)) {
        SetWindowPos(g_st.tabBarHwnd, HWND_TOP, slotLeft, slotTop, slotW, tabH,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(g_st.tabBarHwnd, nullptr, FALSE);
    }
    if (g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd)) {
        if (g_st.activeTab == SidebarTab::Inspector) {
            SetWindowPos(g_st.embeddedHwnd, HWND_TOP, slotLeft, contentTop, slotW, contentH,
                         SWP_NOACTIVATE | SWP_SHOWWINDOW);
            InvalidateRect(g_st.embeddedHwnd, nullptr, FALSE);
        } else {
            ShowWindow(g_st.embeddedHwnd, SW_HIDE);
        }
    }
}

LRESULT CALLBACK TrackListChildSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR refData) {
    const bool isScroll = (refData != 0);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, TrackListChildSubclassProc, subclassId);
        if (g_st.trackListPane == hwnd) {
            g_st.trackListPane = nullptr;
            g_st.trackListSubclassed = false;
        }
        if (g_st.trackListScroll == hwnd) {
            g_st.trackListScroll = nullptr;
            g_st.scrollSubclassed = false;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (g_st.popoutMode || !g_st.editorHwnd || !IsWindow(g_st.editorHwnd)) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode == MidiViewMode::Notation) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    // 仅当检查器子窗确实可见覆盖在上方时吞掉底层轨道列表重绘，杜绝透绘同时防止异常白板/黑屏
    if (g_st.activeTab == SidebarTab::Inspector &&
        g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd) && IsWindowVisible(g_st.embeddedHwnd)) {
        if (msg == WM_ERASEBKGND) {
            return 1;
        }
        if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }

    if (msg == WM_WINDOWPOSCHANGING && lParam != 0 && !g_st.inSelfMove) {
        auto* wp = reinterpret_cast<WINDOWPOS*>(lParam);
        const bool hasMoveOrSize = ((wp->flags & SWP_NOMOVE) == 0) || ((wp->flags & SWP_NOSIZE) == 0);
        if (!(wp->flags & SWP_HIDEWINDOW) && hasMoveOrSize) {
            HWND ed = g_st.editorHwnd;
            const int tabH = TabBarHeightPx(ed);

            RECT cur{};
            GetWindowRect(hwnd, &cur);
            POINT tl{cur.left, cur.top}, br{cur.right, cur.bottom};
            ScreenToClient(ed, &tl);
            ScreenToClient(ed, &br);

            const int rawX = (wp->flags & SWP_NOMOVE) ? static_cast<int>(tl.x) : wp->x;
            const int rawY = (wp->flags & SWP_NOMOVE) ? static_cast<int>(tl.y) : wp->y;
            const int rawW = (wp->flags & SWP_NOSIZE) ? static_cast<int>(br.x - tl.x) : wp->cx;
            const int rawH = (wp->flags & SWP_NOSIZE) ? static_cast<int>(br.y - tl.y) : wp->cy;

            if (rawW > 0 && rawH > 0) {
                // 幂等判定：若 REAPER 传入的是原生未下移坐标，则记录原生顶底并下移 tabH
                int slotTop = g_st.nativeSlotTop;
                int slotBottom = g_st.nativeSlotBottom;
                if (!(wp->flags & SWP_NOMOVE) && rawY < g_st.topToolbarBottom + tabH / 2) {
                    slotTop = rawY;
                    if (!(wp->flags & SWP_NOSIZE)) {
                        slotBottom = rawY + rawH;
                    }
                } else if (slotBottom <= slotTop + tabH) {
                    slotTop = g_st.topToolbarBottom;
                    slotBottom = rawY + rawH;
                } else if (!(wp->flags & SWP_NOSIZE)) {
                    slotBottom = rawY + rawH;
                }

                const int shiftedY = slotTop + tabH;
                const int shiftedH = (std::max)(24, slotBottom - shiftedY);
                // 强制回填全部 4 个几何分量，严禁清除 SWP_NOMOVE/SWP_NOSIZE 时漏填 x 或 cx 导致归零
                wp->x = rawX;
                wp->y = shiftedY;
                wp->cx = rawW;
                wp->cy = shiftedH;
                wp->flags &= ~(SWP_NOMOVE | SWP_NOSIZE);

                if (!isScroll) {
                    g_st.nativeSlotTop = slotTop;
                    g_st.nativeSlotBottom = slotBottom;
                }
            }
        }
    } else if (msg == WM_WINDOWPOSCHANGED && !g_st.inSelfMove && !isScroll) {
        const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (IsWindowVisible(hwnd)) {
            SyncOverlaysFromCommittedTrackList(g_st.editorHwnd, hwnd);
        }
        return res;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK EditorFrameSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, EditorFrameSubclassProc, subclassId);
        g_st.editorSubclassed = false;
        if (g_st.editorHwnd == hwnd) {
            DetachEmbeddedEditor(false);
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    const LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
    if ((msg == WM_SIZE && wParam != SIZE_MINIMIZED) || msg == WM_DPICHANGED || msg == WM_LBUTTONUP) {
        if (!g_st.popoutMode && g_st.editorHwnd == hwnd) {
            if (msg == WM_LBUTTONUP) {
                if (g_st.trackListPane && IsWindow(g_st.trackListPane) && IsWindowVisible(g_st.trackListPane)) {
                    SyncOverlaysFromCommittedTrackList(hwnd, g_st.trackListPane);
                }
            } else {
                SyncEmbeddedSidebar(hwnd, false);
            }
        }
    }
    return res;
}

void DetachTrackListSubclasses(bool restoreBounds) {
    HWND ed = g_st.editorHwnd;
    HWND pane = g_st.trackListPane;
    HWND sb = g_st.trackListScroll;

    if (pane && IsWindow(pane) && g_st.trackListSubclassed) {
        RemoveWindowSubclass(pane, TrackListChildSubclassProc, kTrackListSubclassId);
    }
    if (sb && IsWindow(sb) && g_st.scrollSubclassed) {
        RemoveWindowSubclass(sb, TrackListChildSubclassProc, kTrackListSubclassId);
    }
    g_st.trackListPane = nullptr;
    g_st.trackListScroll = nullptr;
    g_st.trackListSubclassed = false;
    g_st.scrollSubclassed = false;

    if (restoreBounds && ed && IsWindow(ed)) {
        if (pane && IsWindow(pane) && g_st.nativeSlotBottom > g_st.nativeSlotTop + 20) {
            RECT r{};
            GetWindowRect(pane, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(ed, &tl);
            ScreenToClient(ed, &br);
            SetWindowPos(pane, nullptr, tl.x, g_st.nativeSlotTop, br.x - tl.x,
                         g_st.nativeSlotBottom - g_st.nativeSlotTop, SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(pane, nullptr, TRUE);
        }
        if (sb && IsWindow(sb) && g_st.nativeSlotBottom > g_st.nativeSlotTop + 20) {
            RECT r{};
            GetWindowRect(sb, &r);
            POINT tl{r.left, r.top}, br{r.right, r.bottom};
            ScreenToClient(ed, &tl);
            ScreenToClient(ed, &br);
            SetWindowPos(sb, nullptr, tl.x, g_st.nativeSlotTop, br.x - tl.x,
                         g_st.nativeSlotBottom - g_st.nativeSlotTop, SWP_NOZORDER | SWP_NOACTIVATE);
            InvalidateRect(sb, nullptr, TRUE);
        }
    }
}

void DetachEmbeddedEditor(bool restoreTrackListBounds) {
    if (g_st.strumSession.dirty) {
        rmf::strum::CommitSession(g_st.strumSession, g_st.strum);
        g_st.strumSessionSelCount = -1;
        g_st.strumSessionTotalCount = -1;
    }

    HWND ed = g_st.editorHwnd;
    DetachTrackListSubclasses(restoreTrackListBounds);

    if (g_st.embeddedHwnd) {
        if (ed) NativeEditorLayout::UnregisterManagedChild(ed, g_st.embeddedHwnd);
        if (IsWindow(g_st.embeddedHwnd)) DestroyWindow(g_st.embeddedHwnd);
        g_st.embeddedHwnd = nullptr;
    }
    if (g_st.tabBarHwnd) {
        if (ed) NativeEditorLayout::UnregisterManagedChild(ed, g_st.tabBarHwnd);
        if (IsWindow(g_st.tabBarHwnd)) DestroyWindow(g_st.tabBarHwnd);
        g_st.tabBarHwnd = nullptr;
    }
    if (ed && IsWindow(ed) && g_st.editorSubclassed) {
        RemoveWindowSubclass(ed, EditorFrameSubclassProc, kEditorSubclassId);
    }
    g_st.editorSubclassed = false;
    g_st.editorHwnd = nullptr;
    g_st.nativeSlotTop = 0;
    g_st.nativeSlotBottom = 0;
    g_st.slotLeft = 0;
    g_st.slotRight = 0;
    g_st.pendingAutoWidth = false;
}

void EnsureEmbeddedChildren(HWND ed) {
    EnsureWindowClasses();
    if (g_st.editorHwnd != ed) {
        DetachEmbeddedEditor(true);
        g_st.editorHwnd = ed;
        if (SetWindowSubclass(ed, EditorFrameSubclassProc, kEditorSubclassId, 0)) {
            g_st.editorSubclassed = true;
        }
    }
    if (!g_st.tabBarHwnd || !IsWindow(g_st.tabBarHwnd)) {
        g_st.tabBarHwnd = CreateWindowExW(
            0,
            kTabBarWndClass,
            L"",
            WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, 100, 24,
            ed,
            nullptr,
            ReaperBridge::SelfInstance(),
            nullptr);
        if (g_st.tabBarHwnd) {
            NativeEditorLayout::RegisterManagedChild(ed, g_st.tabBarHwnd);
        }
    }
    if (!g_st.embeddedHwnd || !IsWindow(g_st.embeddedHwnd)) {
        g_st.embeddedHwnd = CreateWindowExW(
            0,
            kInspectorWndClass,
            L"MIDI 检查器",
            WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
            0, 0, 260, 400,
            ed,
            nullptr,
            ReaperBridge::SelfInstance(),
            nullptr);
        if (g_st.embeddedHwnd) {
            NativeEditorLayout::RegisterManagedChild(ed, g_st.embeddedHwnd);
        }
    }
}

void HideEmbeddedOverlaysOnly() {
    if (g_st.tabBarHwnd && IsWindow(g_st.tabBarHwnd)) ShowWindow(g_st.tabBarHwnd, SW_HIDE);
    if (g_st.embeddedHwnd && IsWindow(g_st.embeddedHwnd)) ShowWindow(g_st.embeddedHwnd, SW_HIDE);
}

void SyncEmbeddedSidebar(HWND ed, bool /*triggerAutoWidth*/) {
    if (g_st.popoutMode || !g_st.modEnabled.load(std::memory_order_acquire)) return;
    if (!ed || !IsWindow(ed)) {
        DetachEmbeddedEditor(false);
        return;
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.mode == MidiViewMode::Notation || !IsNativeTrackListOpen()) {
        if (g_st.trackListSubclassed || g_st.scrollSubclassed) {
            DetachTrackListSubclasses(true);
        }
        HideEmbeddedOverlaysOnly();
        return;
    }

    EnsureEmbeddedChildren(ed);
    const TrackListScan sc = ScanEditorTrackList(ed);
    if (!sc.pane) {
        HideEmbeddedOverlaysOnly();
        return;
    }

    g_st.topToolbarBottom = sc.topToolbarBottom;
    g_st.slotOnRight = sc.onRight;

    const bool newlyAttachedPane = (sc.pane != g_st.trackListPane);
    if (newlyAttachedPane) {
        DetachTrackListSubclasses(true);
        g_st.trackListPane = sc.pane;
        // 为原生轨道列表开启 WS_CLIPSIBLINGS，确保被检查器覆盖时不透绘
        const LONG_PTR st = GetWindowLongPtrW(sc.pane, GWL_STYLE);
        if ((st & WS_CLIPSIBLINGS) == 0) {
            SetWindowLongPtrW(sc.pane, GWL_STYLE, st | WS_CLIPSIBLINGS);
        }
        if (SetWindowSubclass(sc.pane, TrackListChildSubclassProc, kTrackListSubclassId, 0)) {
            g_st.trackListSubclassed = true;
        }
        // 初次附着时 paneRc.top 即原生未下移的 slotTop
        g_st.nativeSlotTop = sc.paneRc.top;
        g_st.nativeSlotBottom = sc.paneRc.bottom;
        const double dpi = NativeUi::GetDpiScale(ed);
        RECT edRc{};
        GetClientRect(ed, &edRc);
        const int curW = sc.onRight ? (edRc.right - sc.paneRc.left) : (sc.paneRc.right - sc.paneRc.left);
        if (g_st.savedTrackListWidthDip <= 0 && curW > 80) {
            g_st.savedTrackListWidthDip = static_cast<int>(std::lround(curW / dpi));
        }
    }

    if (sc.scroll && sc.scroll != g_st.trackListScroll) {
        if (g_st.trackListScroll && IsWindow(g_st.trackListScroll) && g_st.scrollSubclassed) {
            RemoveWindowSubclass(g_st.trackListScroll, TrackListChildSubclassProc, kTrackListSubclassId);
        }
        g_st.trackListScroll = sc.scroll;
        const LONG_PTR st = GetWindowLongPtrW(sc.scroll, GWL_STYLE);
        if ((st & WS_CLIPSIBLINGS) == 0) {
            SetWindowLongPtrW(sc.scroll, GWL_STYLE, st | WS_CLIPSIBLINGS);
        }
        if (SetWindowSubclass(sc.scroll, TrackListChildSubclassProc, kTrackListSubclassId, 1)) {
            g_st.scrollSubclassed = true;
        }
    }

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    const int slotLeft = sc.paneRc.left;
    const int slotRight = sc.onRight ? edW : (sc.scroll ? (std::max)(sc.paneRc.right, sc.scrollRc.right) : sc.paneRc.right);
    const int tabH = TabBarHeightPx(ed);
    const int rawTop = (g_st.nativeSlotTop > 0 || sc.paneRc.top >= sc.topToolbarBottom + tabH - 2)
                           ? g_st.nativeSlotTop
                           : sc.paneRc.top;
    const int rawBottom = (std::max)(g_st.nativeSlotBottom, static_cast<int>(sc.paneRc.bottom));

    PositionManagedOverlays(ed, slotLeft, rawTop, slotRight, rawBottom);
    g_st.pendingAutoWidth = false;

    if (IsInspectorVisibleNow()) RefreshNoteSummary();
    RepaintPanel();
}

void SetActiveSidebarTab(SidebarTab tab, bool /*userInitiated*/) {
    if (g_st.popoutMode) {
        SwitchToEmbeddedMode();
    }
    g_st.activeTab = tab;
    StateStore::SetInt("midi_inspector_tab", static_cast<int>(tab), true);

    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (!ed || !IsWindow(ed)) return;

    if (!IsNativeTrackListOpen() && MIDIEditor_OnCommand) {
        MIDIEditor_OnCommand(ed, kMidiCmdToggleTrackList);
        if (tab == SidebarTab::Inspector) g_st.openedTrackListByUs = true;
    }

    SyncEmbeddedSidebar(ed, false);
}

// ============================================================================
// 独立弹出/停靠窗口（按需从钢琴卷帘右侧一键 ↗ 弹出，或一键 ↙ 收回钢琴卷帘）
// ============================================================================
void ClosePopoutWindow(bool updatePref) {
    HWND h = g_st.floatHwnd;
    if (h) {
        g_st.floatHwnd = nullptr;
        const bool wasDocked = g_st.floatDocked;
        g_st.floatDocked = false;
        if (IsWindow(h)) {
            if (wasDocked && DockWindowRemove) DockWindowRemove(h);
            DestroyWindow(h);
            if (wasDocked && DockWindowRefresh) DockWindowRefresh();
        }
    }
    if (updatePref) {
        g_st.popoutMode = false;
        StateStore::SetBool("midi_inspector_popout", false, true);
    }
}

void OpenPopoutWindow(bool forceShow) {
    EnsureWindowClasses();
    DetachEmbeddedEditor(true);
    g_st.popoutMode = true;
    StateStore::SetBool("midi_inspector_popout", true, true);

    if (!g_st.floatHwnd || !IsWindow(g_st.floatHwnd)) {
        const double dpi = NativeUi::GetDpiScale(ReaperBridge::MainHwnd());
        const int initW = static_cast<int>(std::lround(288.0 * dpi));
        const int initH = static_cast<int>(std::lround(680.0 * dpi));
        g_st.floatHwnd = CreateWindowExW(
            WS_EX_TOOLWINDOW,
            kInspectorWndClass,
            L"MIDI 检查器",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            initW,
            initH,
            ReaperBridge::MainHwnd(),
            nullptr,
            ReaperBridge::SelfInstance(),
            nullptr);
        if (!g_st.floatHwnd) return;
        NativeUi::ApplyDarkTitleBar(g_st.floatHwnd);
        if (DockWindowAddEx) {
            DockWindowAddEx(g_st.floatHwnd, "MIDI 检查器", kDockIdent, true);
            g_st.floatDocked = true;
        }
        ShowWindow(g_st.floatHwnd, SW_SHOW);
        if (DockWindowActivate) DockWindowActivate(g_st.floatHwnd);
        RepaintPanel();
        return;
    }

    const bool visible = IsWindowVisible(g_st.floatHwnd) != FALSE;
    if (visible && !forceShow) {
        ClosePopoutWindow(true);
    } else {
        if (visible) RefreshNoteSummary();
        ShowWindow(g_st.floatHwnd, SW_SHOW);
        if (DockWindowActivate) DockWindowActivate(g_st.floatHwnd);
        RepaintPanel();
    }
}

void SwitchToEmbeddedMode() {
    ClosePopoutWindow(true);
    g_st.activeTab = SidebarTab::Inspector;
    StateStore::SetInt("midi_inspector_tab", static_cast<int>(SidebarTab::Inspector), true);
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (ed && IsWindow(ed)) {
        if (!IsNativeTrackListOpen() && MIDIEditor_OnCommand) {
            MIDIEditor_OnCommand(ed, kMidiCmdToggleTrackList);
            g_st.openedTrackListByUs = true;
        }
        g_st.pendingAutoWidth = true;
        SyncEmbeddedSidebar(ed, true);
    }
}

void ToggleInspectorAction() {
    HWND ed = MidiEditorContext::ActiveEditorHwnd();
    if (g_st.popoutMode) {
        if (g_st.floatHwnd && IsWindow(g_st.floatHwnd) && IsWindowVisible(g_st.floatHwnd)) {
            ClosePopoutWindow(true);
        } else {
            OpenPopoutWindow(true);
        }
        return;
    }

    if (!ed || !IsWindow(ed)) {
        // 未打开钢琴卷帘时直接弹出独立窗口，保证操作列表触发始终有明确反馈
        OpenPopoutWindow(true);
        return;
    }

    if (!IsNativeTrackListOpen()) {
        if (MIDIEditor_OnCommand) MIDIEditor_OnCommand(ed, kMidiCmdToggleTrackList);
        g_st.openedTrackListByUs = true;
        g_st.activeTab = SidebarTab::Inspector;
        StateStore::SetInt("midi_inspector_tab", static_cast<int>(SidebarTab::Inspector), true);
        g_st.pendingAutoWidth = true;
        SyncEmbeddedSidebar(ed, true);
        return;
    }

    if (g_st.activeTab == SidebarTab::Inspector) {
        if (g_st.openedTrackListByUs) {
            g_st.openedTrackListByUs = false;
            DetachEmbeddedEditor(true);
            if (MIDIEditor_OnCommand) MIDIEditor_OnCommand(ed, kMidiCmdToggleTrackList);
        } else {
            SetActiveSidebarTab(SidebarTab::TrackList, true);
        }
    } else {
        SetActiveSidebarTab(SidebarTab::Inspector, true);
    }
}

void SyncInspectorLayout(int retries) {
    ReaperBridge::RemoveTimerCallback(g_st.layoutTask);
    g_st.layoutTask = 0;
    if (!g_st.modEnabled.load() || g_st.popoutMode) return;
    const auto ms = MidiEditorContext::Snapshot();
    if (!ms.editorHwnd || !IsWindow(ms.editorHwnd)) {
        if (g_st.editorHwnd) DetachEmbeddedEditor(false);
        return;
    }
    SyncEmbeddedSidebar(ms.editorHwnd, false);
    // 原生列表可能在布局消息之后才创建。仅在缺少子窗口时短暂重试。
    if (retries > 0 && ms.trackListOpen && ms.mode != MidiViewMode::Notation &&
        (!g_st.trackListPane || !IsWindowVisible(g_st.trackListPane))) {
        g_st.layoutTask = ReaperBridge::ScheduleUiTask(100, [retries] {
            g_st.layoutTask = 0;
            SyncInspectorLayout(retries - 1);
        });
    }
}

void UpdateInspectorSelection() {
    if (!g_st.modEnabled.load() || !IsInspectorVisibleNow()) return;
    const auto previous = g_st.noteSum;
    const auto previousTrack = g_st.trackName;
    const auto previousColor = g_st.trackRgb;
    RefreshNoteSummary();
    if (previous != g_st.noteSum || previousTrack != g_st.trackName || previousColor != g_st.trackRgb) {
        RepaintPanel();
    }
}

class MidiInspectorMod final : public IMod {
public:
    const char* Id() const noexcept override { return "midi-inspector"; }
    const char* DisplayName() const noexcept override { return "MIDI 检查器与扫弦"; }
    ModDomain Domain() const noexcept override { return ModDomain::MidiEditing; }
    int Priority() const noexcept override { return 29; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        g_st.popoutMode = StateStore::GetBool("midi_inspector_popout", false);
        g_st.activeTab = static_cast<SidebarTab>(StateStore::GetInt("midi_inspector_tab", 0, 1, 0));
        g_st.inspectorWidthDip = StateStore::GetInt("midi_inspector_width", 180, 560, 276);
        g_st.savedTrackListWidthDip = StateStore::GetInt("midi_inspector_tracklist_width", 0, 480, 0);

        g_st.gridIdx = StateStore::GetInt("midi_inspector_grid", 0, static_cast<int>(std::size(kGridOptions)) - 1, 3);
        g_st.strengthPct = StateStore::GetInt("midi_inspector_strength", 0, 100, 100);
        g_st.swingPct = StateStore::GetInt("midi_inspector_swing", 0, 100, 50);
        g_st.secQuantizeOpen = StateStore::GetBool("midi_inspector_sec_q", true);
        g_st.secScaleOpen = StateStore::GetBool("midi_inspector_sec_sc", false);
        g_st.secStrumOpen = StateStore::GetBool("midi_inspector_sec_st", true);
        g_st.secVelocityOpen = StateStore::GetBool("midi_inspector_sec_vel", true);
        g_st.secPropsOpen = StateStore::GetBool("midi_inspector_sec_prop", false);
        LoadStrumParams();

        int actions = 0;
        auto regBoth = [&](const std::string& idMain, const std::string& idMidi,
                           const std::string& desc, std::function<void()> cb,
                           const std::string& label, std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(Domain(), idMain, desc, cb, label, "🎹  钢琴卷帘", 0, toggle) > 0) ++actions;
            if (CommandRegistry::Register(Domain(), idMidi, desc, cb, "", "", kMidiSectionId, toggle) > 0) ++actions;
        };

        regBoth("RMF_MIDI_INSPECTOR_TOGGLE", "RMF_MIDI_EDITOR_INSPECTOR_TOGGLE",
                "RMF：显示/隐藏 MIDI 检查器与扫弦",
                []() { ToggleInspectorAction(); },
                "🎛️  MIDI 检查器与扫弦",
                []() -> int { return IsInspectorVisibleNow() ? 1 : 0; });

        regBoth("RMF_MIDI_INSPECTOR_POPOUT", "RMF_MIDI_EDITOR_INSPECTOR_POPOUT",
                "RMF：MIDI 检查器 - 弹出/收回独立窗口",
                []() {
                    if (g_st.popoutMode) SwitchToEmbeddedMode();
                    else OpenPopoutWindow(true);
                },
                "↗️  弹出/收回 MIDI 检查器窗口",
                []() -> int { return g_st.popoutMode ? 1 : 0; });

        regBoth("RMF_MIDI_INSPECTOR_QUANTIZE", "RMF_MIDI_EDITOR_INSPECTOR_QUANTIZE",
                "RMF：MIDI 检查器 - 执行时值量化",
                []() { ApplyTimeQuantize(); },
                "⏱️  一键时值量化 (Q)");

        regBoth("RMF_MIDI_STRUM_APPLY", "RMF_MIDI_EDITOR_STRUM_APPLY",
                "RMF：MIDI 扫弦 - 应用当前设置",
                []() { CommitOrApplyStrum(); },
                "🎸  应用扫弦");

        regBoth("RMF_MIDI_STRUM_DOWN", "RMF_MIDI_EDITOR_STRUM_DOWN",
                "RMF：MIDI 扫弦 - 一键下扫 (Downstroke)",
                []() { QuickStrumDirection(true); },
                "🎸  一键下扫 (Down)");

        regBoth("RMF_MIDI_STRUM_UP", "RMF_MIDI_EDITOR_STRUM_UP",
                "RMF：MIDI 扫弦 - 一键上扫 (Upstroke)",
                []() { QuickStrumDirection(false); },
                "🎸  一键上扫 (Up)");

        regBoth("RMF_MIDI_STRUM_RESET", "RMF_MIDI_EDITOR_STRUM_RESET",
                "RMF：MIDI 扫弦 - 重置预览",
                []() { ResetStrumPreview(); },
                "↩️  重置扫弦预览");

        g_st.evTokens.push_back(EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            const bool switched = ev.GetBool("project_switched");
            if (switched || (g_st.velDragTake && !ValidatePtr2(nullptr, g_st.velDragTake, "MediaItem_Take*"))) {
                g_st.velDragNotes.clear();
                g_st.velDragTake = nullptr;
                g_st.velDragItem = nullptr;
                g_st.velDragDirty = false;
            }
            if (switched || (g_st.strumSession.take && !ValidatePtr2(nullptr, g_st.strumSession.take, "MediaItem_Take*"))) {
                g_st.strumSession.Clear();
                g_st.strumSessionSelCount = g_st.strumSessionTotalCount = -1;
            }
        }));
        g_st.evTokens.push_back(EventBus::Subscribe("midi_editor.layout_changed", [](const EventPayload&) {
            SyncInspectorLayout(3);
        }));
        g_st.evTokens.push_back(EventBus::Subscribe("midi_editor.selection_invalidated", [](const EventPayload&) {
            UpdateInspectorSelection();
        }));
        for (const auto* topic : {"midi_editor.ghost_changed", "midi_editor.focus_mode_changed",
                                  "harmony.scale_changed", "harmony.follow_changed", "harmony.chord_changed"}) {
            g_st.evTokens.push_back(EventBus::Subscribe(topic, [](const EventPayload&) {
                if (g_st.modEnabled.load(std::memory_order_acquire) && IsInspectorVisibleNow()) RepaintPanel();
            }));
        }

        g_st.layoutTask = ReaperBridge::ScheduleUiTask(1, [] {
            g_st.layoutTask = 0;
            SyncInspectorLayout(3);
        });

        if (g_st.popoutMode) {
            ReaperBridge::PostUiTask([]() {
                if (g_st.modEnabled.load(std::memory_order_acquire) && g_st.popoutMode) {
                    OpenPopoutWindow(true);
                }
            });
        }

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "REAPER native right-sidebar MIDI Inspector & Strum (shared slot with Track List, zero keyboard flash)";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.modEnabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                ReaperBridge::RemoveTimerCallback(g_st.layoutTask);
                g_st.layoutTask = 0;
                DetachEmbeddedEditor(true);
                ClosePopoutWindow(false);
            } else {
                SyncInspectorLayout(3);
                UpdateInspectorSelection();
            }
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        ReaperBridge::RemoveTimerCallback(g_st.layoutTask);
        g_st.layoutTask = 0;
        for (auto tok : g_st.evTokens) EventBus::Unsubscribe(tok);
        g_st.evTokens.clear();
        DetachEmbeddedEditor(!isProcessTerminating);
        ClosePopoutWindow(false);
        if (!isProcessTerminating) {
            g_gdip.Shutdown();
        }
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MidiInspectorMod)
