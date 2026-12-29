#include "midi_strum_engine.h"
#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include "rmf/native_editor_layout.h"
#include "rmf/native_theme.h"
#include "rmf/phrase_context.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <iterator>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <vector>
#include <windowsx.h>

namespace rmf::mods {
namespace {

constexpr wchar_t kInspectorWndClass[] = L"RMF_MidiInspectorPane";
constexpr int kMidiSectionId = 32060;
constexpr int kMinWidthDip = 172;
constexpr int kMaxWidthDip = 264;
constexpr int kDefaultWidthDip = 196;
constexpr int kSplitterHitPx = 5;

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
    Splitter,
    SectionToggle,
    BtnGhost,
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
    bool panelOpen = true;
    int widthDip = kDefaultWidthDip;

    HWND editorHwnd = nullptr;
    HWND panelHwnd = nullptr;
    bool classRegistered = false;

    // 量化参数（持久化）
    int gridIdx = 3;      // 默认 1/16
    int strengthPct = 100;
    int swingPct = 50;    // 50% = 平直，66.7% = 三连音摇摆

    // Cubase 16 风格扫弦参数与非破坏性预览会话
    rmf::strum::StrumParams strum{};
    rmf::strum::StrumSession strumSession{};
    int strumSessionSelCount = -1;
    int strumSessionTotalCount = -1;

    // 面板折叠状态与垂直滚动
    bool secQuantizeOpen = true;
    bool secScaleOpen = true;
    bool secStrumOpen = true;
    bool secVelocityOpen = true;
    bool secPropsOpen = true;
    int scrollY = 0;
    int maxScrollY = 0;

    // 缓存上下文摘要
    std::string trackName;
    uint32_t trackRgb = 0x5A88C8;
    MidiNoteSelectionSummary noteSum{};
    int liveVelDisplay = 96;

    // 交互状态
    std::vector<HitZone> hits;
    bool dragging = false;
    HitKind dragKind = HitKind::None;
    RECT dragRc{};
    POINT dragStartScr{};
    int dragStartWidthDip = kDefaultWidthDip;
    int dragStartVelAvg = 96;
    MediaItem_Take* velDragTake = nullptr;
    MediaItem* velDragItem = nullptr;
    std::vector<NoteVelSnapshot> velDragNotes;
    bool velDragDirty = false;

    ULONGLONG lastPollMs = 0;
    uint64_t timerToken = 0;
    std::vector<EventBus::Token> evTokens;
};

InspectorState g_st;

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

void RepaintPanel() noexcept {
    if (g_st.panelHwnd && IsWindow(g_st.panelHwnd)) {
        InvalidateRect(g_st.panelHwnd, nullptr, FALSE);
    }
}

void RepaintMidiCanvas() noexcept {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.midiViewHwnd && IsWindow(ms.midiViewHwnd)) InvalidateRect(ms.midiViewHwnd, nullptr, FALSE);
    if (ms.pianoViewHwnd && IsWindow(ms.pianoViewHwnd)) InvalidateRect(ms.pianoViewHwnd, nullptr, FALSE);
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
    return outTake && TakeIsMIDI && TakeIsMIDI(outTake) && MIDI_CountEvts && MIDI_GetNote && MIDI_SetNote;
}

void RefreshNoteSummary() {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.activeTrack) {
        if (GetTrackName) {
            char nb[128]{};
            GetTrackName(ms.activeTrack, nb, sizeof(nb));
            g_st.trackName = nb[0] ? std::string(nb) : "MIDI";
        }
        const int colNative = GetTrackColor ? GetTrackColor(ms.activeTrack) : 0;
        const auto c = rmf::theme::FromNativeReaperColor(colNative, rmf::theme::CurrentPalette().accent);
        g_st.trackRgb = c.PackRgb();
    } else {
        g_st.trackName.clear();
    }

    g_st.noteSum = MidiEditorContext::QueryNoteSelection(ms.activeTake);
    if (!g_st.dragging || g_st.dragKind != HitKind::SliderVelocity) {
        g_st.liveVelDisplay = g_st.noteSum.selectedNotes > 0 ? g_st.noteSum.avgVelocity : 96;
    }

    // 切换活动 Take 或选区数量变化时自动固化未提交的扫弦预览，避免跨选区错位
    if (g_st.strumSession.take &&
        (g_st.strumSession.take != ms.activeTake ||
         g_st.strumSessionSelCount != g_st.noteSum.selectedNotes ||
         g_st.strumSessionTotalCount != g_st.noteSum.totalNotes)) {
        if (g_st.strumSession.dirty) {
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
    const double swingRatio = std::clamp(g_st.swingPct, 0, 100) / 100.0; // 0.5 = straight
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

        // 仅修改起止 PPQ，100% 保留原有力度、音高与通道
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
    if (!g_st.velDragTake || g_st.velDragNotes.empty() || !MIDI_SetNote) return;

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
    if (g_st.velDragDirty && g_st.velDragTake && !g_st.velDragNotes.empty() && MIDI_SetNote) {
        const bool uniform = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        const int targetV = g_st.liveVelDisplay;
        // 先无撤销还原拖动前初值，再在单个 ScopedUndoBlock 内写入目标值，保证 Ctrl+Z 一步完整撤销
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
    // mode: 0=delta, 1=compress(35%), 2=equalize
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
    // mode: 0=x0.5, 1=x2.0, 2=legato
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
            // 延伸至下一个不同起音点的音符起点（留 2 ticks 避免同音重叠吞音）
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
// REAPER 原生风格渲染（严格跟随 rmf::theme::CurrentPalette，零说明文案）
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

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        Gdiplus::SolidBrush rootBg(PalCol(pal.panelBg));
        g.FillRectangle(&rootBg, 0, 0, w, h);

        // 右侧 1px 原生分隔线 + 拖拽热区
        Gdiplus::Pen borderPen(PalCol(pal.border), 1.0f);
        g.DrawLine(&borderPen, static_cast<float>(w - 1), 0.0f, static_cast<float>(w - 1), static_cast<float>(h));
        PushHit(RECT{w - kSplitterHitPx, 0, w, h}, HitKind::Splitter);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font titleFont(&fam, static_cast<Gdiplus::REAL>(10.5 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font labelFont(&fam, static_cast<Gdiplus::REAL>(10.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font tinyFont(&fam, static_cast<Gdiplus::REAL>(9.2 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        const float pad = static_cast<float>(8.0 * dpi);
        const float cw = (std::max)(40.0f, static_cast<float>(w) - pad * 2.0f - 1.0f);
        float y = 0.0f;

        // 顶部 3px 轨道色带
        Gdiplus::SolidBrush trBar(RgbCol(g_st.trackRgb));
        g.FillRectangle(&trBar, 0.0f, 0.0f, static_cast<float>(w - 1), static_cast<float>(3.0 * dpi));
        y += static_cast<float>(3.0 * dpi);

        // 头部栏（轨名 + 选中音符计数 + 识别和弦 + 幽灵音符一键开关）
        const float hdrH = static_cast<float>(48.0 * dpi);
        Gdiplus::SolidBrush hdrBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&hdrBg, 0.0f, y, static_cast<float>(w - 1), hdrH);
        Gdiplus::Pen subDiv(PalCol(pal.borderSubtle), 1.0f);
        g.DrawLine(&subDiv, 0.0f, y + hdrH - 1.0f, static_cast<float>(w - 1), y + hdrH - 1.0f);

        Gdiplus::SolidBrush txtPri(PalCol(pal.textPrimary));
        Gdiplus::SolidBrush txtSec(PalCol(pal.textSecondary));
        const std::string title = g_st.trackName.empty() ? "MIDI 检查器" : g_st.trackName;
        DrawTextUtf8(g, title, titleFont,
                     Gdiplus::RectF(pad, y + static_cast<float>(4 * dpi), cw * 0.60f, static_cast<float>(18 * dpi)), txtPri);

        char cntBuf[32]{};
        if (g_st.noteSum.selectedNotes > 0) std::snprintf(cntBuf, sizeof(cntBuf), "%d 音符", g_st.noteSum.selectedNotes);
        else std::snprintf(cntBuf, sizeof(cntBuf), "共 %d", g_st.noteSum.totalNotes);
        DrawTextUtf8(g, cntBuf, tinyFont,
                     Gdiplus::RectF(pad + cw * 0.58f, y + static_cast<float>(4 * dpi), cw * 0.42f, static_cast<float>(18 * dpi)),
                     txtSec, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

        const float row2Y = y + static_cast<float>(24 * dpi);
        const float pillH = static_cast<float>(19 * dpi);

        // 一键幽灵音符切换键
        const bool ghostOn = MidiEditorContext::IsGhostNotesEnabled();
        const float ghostW = static_cast<float>(62 * dpi);
        Gdiplus::SolidBrush gBg(PalCol(ghostOn ? pal.btnActiveBg : pal.btnBg));
        FillRoundRect(g, pad, row2Y, ghostW, pillH, static_cast<float>(2 * dpi), gBg);
        Gdiplus::Pen gEd(PalCol(ghostOn ? pal.accent : pal.border), 1.0f);
        DrawRoundRect(g, pad, row2Y, ghostW, pillH, static_cast<float>(2 * dpi), gEd);
        if (ghostOn) {
            Gdiplus::SolidBrush gBar(PalCol(pal.accent));
            g.FillRectangle(&gBar, pad + 1, row2Y + pillH - static_cast<float>(2 * dpi), ghostW - 2, static_cast<float>(2 * dpi));
        }
        DrawTextUtf8(g, "幽灵音符", tinyFont, Gdiplus::RectF(pad, row2Y, ghostW, pillH),
                     ghostOn ? txtPri : txtSec, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        PushHit(MakeRect(pad, row2Y, ghostW, pillH), HitKind::BtnGhost);

        // 实时和弦识别徽章（仅当选中 2+ 音符识别到和弦时显示）
        if (!g_st.noteSum.detectedChord.empty()) {
            const float cx = pad + ghostW + static_cast<float>(5 * dpi);
            const float remW = (std::max)(36.0f, cw - ghostW - static_cast<float>(5 * dpi));
            Gdiplus::SolidBrush cBg(PalCol(pal.wellBg));
            FillRoundRect(g, cx, row2Y, remW, pillH, static_cast<float>(2 * dpi), cBg);
            Gdiplus::Pen cEd(PalCol(pal.borderSubtle), 1.0f);
            DrawRoundRect(g, cx, row2Y, remW, pillH, static_cast<float>(2 * dpi), cEd);
            Gdiplus::SolidBrush cTxt(PalCol(pal.accent));
            DrawTextUtf8(g, g_st.noteSum.detectedChord, titleFont, Gdiplus::RectF(cx + 3, row2Y, remW - 6, pillH),
                         cTxt, Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
        }

        y += hdrH;
        const float bodyTopY = y;
        const float bodyAvailH = (std::max)(40.0f, static_cast<float>(h) - bodyTopY);
        const float sbReserve = (g_st.maxScrollY > 0) ? static_cast<float>(6.0 * dpi) : 0.0f;
        const float bodyCw = (std::max)(40.0f, cw - sbReserve);

        // 主内容区启用剪裁与垂直滚动（顶部轨名/音符数/幽灵开关始终固定置顶）
        g.SetClip(Gdiplus::RectF(0.0f, bodyTopY, static_cast<float>(w - 1), bodyAvailH));
        y = bodyTopY + static_cast<float>(7.0 * dpi) - static_cast<float>(g_st.scrollY);
        const float contentStartY = y;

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

        auto drawSectionHeader = [&](const char* name, bool open, int secId) {
            const float sh = static_cast<float>(17 * dpi);
            const std::string lbl = std::string(open ? "▾ " : "▸ ") + name;
            if (inVisibleBody(y, sh)) {
                DrawTextUtf8(g, lbl, tinyFont, Gdiplus::RectF(pad, y, bodyCw, sh), open ? txtPri : txtSec);
                pushBodyHit(pad, y, bodyCw, sh, HitKind::SectionToggle, secId);
            }
            y += sh + static_cast<float>(4 * dpi);
        };

        auto drawFlatBtn = [&](float x, float by, float bw, float bh, const std::string& label,
                               bool accentFill, bool active, HitKind hk, int arg = 0, bool disabled = false) {
            if (inVisibleBody(by, bh)) {
                Gdiplus::SolidBrush bg(disabled
                                           ? PalCol(pal.panelBg)
                                           : (accentFill ? PalCol(pal.accent, 215)
                                                         : PalCol(active ? pal.btnActiveBg : pal.btnBg)));
                FillRoundRect(g, x, by, bw, bh, static_cast<float>(2 * dpi), bg);
                Gdiplus::Pen ed(PalCol(disabled ? pal.borderSubtle
                                                : (accentFill ? pal.accent : (active ? pal.borderFocus : pal.border))), 1.0f);
                DrawRoundRect(g, x, by, bw, bh, static_cast<float>(2 * dpi), ed);
                if (active && !accentFill && !disabled) {
                    Gdiplus::SolidBrush bar(PalCol(pal.accent));
                    g.FillRectangle(&bar, x + 1, by + bh - static_cast<float>(2 * dpi), bw - 2, static_cast<float>(2 * dpi));
                }
                Gdiplus::SolidBrush tb(disabled
                                           ? PalCol(pal.textMuted)
                                           : (accentFill ? Gdiplus::Color(255, 248, 250, 252)
                                                         : PalCol(active ? pal.textPrimary : pal.textSecondary)));
                DrawTextUtf8(g, label, accentFill ? titleFont : labelFont, Gdiplus::RectF(x + 2, by, bw - 4, bh), tb,
                             Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                if (!disabled) pushBodyHit(x, by, bw, bh, hk, arg);
            }
        };

        auto drawSlider = [&](const char* label, int val, int minV, int maxV, const char* customValText,
                              HitKind hk, bool bipolar = false, float customW = -1.0f) {
            const float sw = (customW > 0.0f) ? customW : bodyCw;
            const float rowH = static_cast<float>(14 * dpi);
            const float trkH = static_cast<float>(13 * dpi);
            if (inVisibleBody(y, rowH + trkH + 4.0f)) {
                DrawTextUtf8(g, label, tinyFont, Gdiplus::RectF(pad, y, sw * 0.56f, rowH), txtSec);
                DrawTextUtf8(g, customValText, tinyFont, Gdiplus::RectF(pad + sw * 0.44f, y, sw * 0.56f, rowH),
                             txtPri, Gdiplus::StringAlignmentFar, Gdiplus::StringAlignmentCenter);

                const float sy = y + rowH + static_cast<float>(2 * dpi);
                const Gdiplus::RectF sRc(pad, sy, sw, trkH);
                Gdiplus::SolidBrush sBg(PalCol(pal.wellBg));
                FillRoundRect(g, sRc.X, sRc.Y, sRc.Width, sRc.Height, static_cast<float>(2 * dpi), sBg);
                Gdiplus::Pen sEd(PalCol(g_st.dragging && g_st.dragKind == hk ? pal.borderFocus : pal.borderSubtle), 1.0f);
                DrawRoundRect(g, sRc.X, sRc.Y, sRc.Width, sRc.Height, static_cast<float>(2 * dpi), sEd);

                const float norm = std::clamp(static_cast<float>(val - minV) / (std::max)(1.0f, static_cast<float>(maxV - minV)),
                                              0.0f, 1.0f);
                if (bipolar) {
                    const float midX = sRc.X + sRc.Width * 0.5f;
                    const float valX = sRc.X + 1.0f + (sRc.Width - 2.0f) * norm;
                    Gdiplus::Pen midPen(PalCol(pal.border), 1.0f);
                    g.DrawLine(&midPen, midX, sRc.Y + 1.0f, midX, sRc.Y + sRc.Height - 1.0f);
                    if (std::fabs(valX - midX) > 1.0f) {
                        Gdiplus::SolidBrush fBr(PalCol(pal.accent, 155));
                        g.FillRectangle(&fBr, (std::min)(midX, valX), sRc.Y + 1.0f, std::fabs(valX - midX), sRc.Height - 2.0f);
                    }
                    const float thumbX = std::clamp(valX, sRc.X + 2.0f, sRc.X + sRc.Width - 3.0f);
                    Gdiplus::Pen tPen(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
                    g.DrawLine(&tPen, thumbX, sRc.Y + 1.0f, thumbX, sRc.Y + sRc.Height - 1.0f);
                } else {
                    const float fillW = (sRc.Width - 2.0f) * norm;
                    if (fillW > 1.0f) {
                        Gdiplus::SolidBrush fBr(PalCol(pal.accent, 155));
                        g.FillRectangle(&fBr, sRc.X + 1.0f, sRc.Y + 1.0f, fillW, sRc.Height - 2.0f);
                    }
                    const float thumbX = std::clamp(sRc.X + 1.0f + fillW, sRc.X + 2.0f, sRc.X + sRc.Width - 3.0f);
                    Gdiplus::Pen tPen(PalCol(pal.textPrimary), static_cast<float>(1.6 * dpi));
                    g.DrawLine(&tPen, thumbX, sRc.Y + 1.0f, thumbX, sRc.Y + sRc.Height - 1.0f);
                }

                pushBodyHit(sRc.X, sRc.Y - 2.0f, sRc.Width, sRc.Height + 4.0f, hk);
            }
            y += rowH + static_cast<float>(2 * dpi) + trkH + static_cast<float>(6 * dpi);
        };

        auto drawStrumMiniPreview = [&](float px, float py, float pw, float ph) {
            if (!inVisibleBody(py, ph)) return;
            Gdiplus::SolidBrush bg(PalCol(pal.wellBg));
            FillRoundRect(g, px, py, pw, ph, static_cast<float>(2 * dpi), bg);
            Gdiplus::Pen ed(PalCol(g_st.strumSession.dirty ? pal.accent : pal.borderSubtle), 1.0f);
            DrawRoundRect(g, px, py, pw, ph, static_cast<float>(2 * dpi), ed);

            constexpr int kBars = 5;
            const float padX = static_cast<float>(4.0 * dpi);
            const float padY = static_cast<float>(3.0 * dpi);
            const float innerW = (std::max)(10.0f, pw - padX * 2.0f);
            const float innerH = (std::max)(8.0f, ph - padY * 2.0f);
            const float barH = (std::max)(1.5f, innerH / kBars - 1.2f);
            const float spreadRange = innerW * 0.42f;
            const float baseStart = px + padX + innerW * 0.22f;
            const float baseEnd = px + padX + innerW * 0.86f;

            const double posNorm = std::clamp(g_st.strum.startPosition, -100, 100) / 100.0;
            const double anchorFrac = (1.0 - posNorm) * 0.5;
            const double startMag = g_st.strum.noteStarts ? (std::abs(g_st.strum.startStrength) / 100.0) : 0.0;
            const double endMag = g_st.strum.noteEnds ? (std::abs(g_st.strum.endStrength) / 100.0) : 0.0;

            Gdiplus::SolidBrush barBr(PalCol(pal.accent));
            for (int i = 0; i < kBars; ++i) {
                // i=0 最底行(低音), i=kBars-1 最顶行(高音)
                const double uStart = (g_st.strum.startStrength >= 0)
                                          ? (static_cast<double>(i) / (kBars - 1))
                                          : (static_cast<double>(kBars - 1 - i) / (kBars - 1));
                const double cStart = rmf::strum::EvalSlopeCurve(uStart, g_st.strum.startSlope);
                const float x1 = std::clamp(baseStart + static_cast<float>((cStart - anchorFrac) * startMag) * spreadRange,
                                            px + 2.0f, px + pw - 6.0f);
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

        auto drawDivider = [&]() {
            if (inVisibleBody(y, 2.0f)) {
                g.DrawLine(&subDiv, pad, y, pad + bodyCw, y);
            }
            y += static_cast<float>(7 * dpi);
        };

        const float ctrlH = static_cast<float>(21 * dpi);
        const float microH = static_cast<float>(19 * dpi);
        const float qBtnW = static_cast<float>(26 * dpi);
        const float gap = static_cast<float>(4 * dpi);
        char vbuf[32]{};

        // ---- 1. 时值量化 ----
        drawSectionHeader("时值量化", g_st.secQuantizeOpen, 0);
        if (g_st.secQuantizeOpen) {
            const int gIdx = std::clamp(g_st.gridIdx, 0, static_cast<int>(std::size(kGridOptions)) - 1);
            drawFlatBtn(pad, y, bodyCw - qBtnW - gap, ctrlH, std::string(kGridOptions[gIdx].label) + " ▾", false, false, HitKind::BtnGridPick);
            drawFlatBtn(pad + bodyCw - qBtnW, y, qBtnW, ctrlH, "Q", true, false, HitKind::BtnTimeQ);
            y += ctrlH + static_cast<float>(6 * dpi);

            std::snprintf(vbuf, sizeof(vbuf), "%d%%", g_st.strengthPct);
            drawSlider("强度", g_st.strengthPct, 0, 100, vbuf, HitKind::SliderStrength);
            std::snprintf(vbuf, sizeof(vbuf), "%d%%", g_st.swingPct);
            drawSlider("摇摆", g_st.swingPct, 0, 100, vbuf, HitKind::SliderSwing);
        }
        drawDivider();

        // ---- 2. 音阶吸附（联动 HarmonyContext） ----
        drawSectionHeader("音阶吸附", g_st.secScaleOpen, 1);
        if (g_st.secScaleOpen) {
            const HarmonySnapshot hSnap = HarmonyContext::Snapshot();
            int effRoot = 0;
            uint16_t effMask = 0x0AB5;
            std::string effScaleId = "major";
            HarmonyContext::ResolveEffectiveScale(effRoot, effMask, &effScaleId);
            const auto* scDef = theory::FindScaleById(effScaleId);
            const std::string rootTxt = theory::PitchClassName(effRoot);
            const std::string scaleTxt = scDef ? scDef->nameZh : effScaleId;

            const float rootW = static_cast<float>(34 * dpi);
            const float scaleW = (std::max)(36.0f, bodyCw - rootW - qBtnW - gap * 2.0f);
            drawFlatBtn(pad, y, rootW, ctrlH, rootTxt, false, false, HitKind::BtnScaleRoot);
            drawFlatBtn(pad + rootW + gap, y, scaleW, ctrlH, scaleTxt, false, false, HitKind::BtnScaleType);
            drawFlatBtn(pad + bodyCw - qBtnW, y, qBtnW, ctrlH, "Q", true, false, HitKind::BtnScaleQ);
            y += ctrlH + static_cast<float>(5 * dpi);

            const std::string followLbl = (hSnap.followChordTrack && hSnap.hasActiveChord && !hSnap.activeChordLabel.empty())
                                              ? ("跟随和弦 · " + hSnap.activeChordLabel)
                                              : "跟随和弦轨";
            drawFlatBtn(pad, y, bodyCw, microH, followLbl, false, hSnap.followChordTrack, HitKind::BtnFollowChord);
            y += microH + static_cast<float>(6 * dpi);
        }
        drawDivider();

        // ---- 3. 扫弦（Cubase 16 Strum） ----
        drawSectionHeader("扫弦", g_st.secStrumOpen, 2);
        if (g_st.secStrumOpen) {
            const float previewW = static_cast<float>(44 * dpi);
            const float modeBtnW = (std::max)(34.0f, (bodyCw - previewW - gap * 2.0f) * 0.5f);
            drawFlatBtn(pad, y, modeBtnW, ctrlH, "起音", false, g_st.strum.noteStarts, HitKind::BtnStrumStarts);
            drawFlatBtn(pad + modeBtnW + gap, y, modeBtnW, ctrlH, "尾音", false, g_st.strum.noteEnds, HitKind::BtnStrumEnds);
            drawStrumMiniPreview(pad + bodyCw - previewW, y, previewW, ctrlH);
            y += ctrlH + static_cast<float>(6 * dpi);

            if (g_st.strum.noteStarts) {
                std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.startStrength);
                drawSlider("强度", g_st.strum.startStrength, -100, 100, vbuf, HitKind::SliderStrumStartStr, true);
                std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.startSlope);
                drawSlider("斜率", g_st.strum.startSlope, -100, 100, vbuf, HitKind::SliderStrumStartSlope, true);
                std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.startPosition);
                drawSlider("对齐", g_st.strum.startPosition, -100, 100, vbuf, HitKind::SliderStrumStartPos, true);
            }

            if (g_st.strum.noteEnds) {
                std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.endStrength);
                drawSlider("尾音强度", g_st.strum.endStrength, -100, 100, vbuf, HitKind::SliderStrumEndStr, true);
                std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.endSlope);
                drawSlider("尾音斜率", g_st.strum.endSlope, -100, 100, vbuf, HitKind::SliderStrumEndSlope, true);
            }

            // 最大跨度 + 毫秒/节拍单位切换
            const float unitW = static_cast<float>(34 * dpi);
            const float spreadSliderW = (std::max)(60.0f, bodyCw - unitW - gap);
            const float spreadTopY = y;
            if (g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds) {
                std::snprintf(vbuf, sizeof(vbuf), "%d ms", g_st.strum.maxSpreadMs);
                drawSlider("最大跨度", g_st.strum.maxSpreadMs, 10, 250, vbuf, HitKind::SliderStrumMaxSpread, false, spreadSliderW);
            } else {
                drawSlider("最大跨度", g_st.strum.maxSpreadBeatIdx, 0, 3,
                           rmf::strum::BeatSpreadLabel(g_st.strum.maxSpreadBeatIdx),
                           HitKind::SliderStrumMaxSpread, false, spreadSliderW);
            }
            const float unitBtnY = spreadTopY + static_cast<float>(12 * dpi);
            drawFlatBtn(pad + bodyCw - unitW, unitBtnY, unitW, static_cast<float>(18 * dpi),
                        g_st.strum.spreadUnit == rmf::strum::SpreadUnit::Milliseconds ? "ms" : "拍",
                        false, false, HitKind::BtnStrumUnit);

            // 固定尾音（仅起音开且尾音关时可用）+ 交替上下扫
            const float halfW = (bodyCw - gap) * 0.5f;
            const bool fixedAvail = g_st.strum.noteStarts && !g_st.strum.noteEnds;
            drawFlatBtn(pad, y, halfW, microH, "固定尾音", false,
                        fixedAvail && g_st.strum.fixedNoteEnds, HitKind::BtnStrumFixedEnds, 0, !fixedAvail);
            drawFlatBtn(pad + halfW + gap, y, halfW, microH, "交替扫弦", false,
                        g_st.strum.alternateDirection, HitKind::BtnStrumAlternate);
            y += microH + static_cast<float>(6 * dpi);

            std::snprintf(vbuf, sizeof(vbuf), "%+d%%", g_st.strum.velocitySlope);
            drawSlider("力度斜率", g_st.strum.velocitySlope, -100, 100, vbuf, HitKind::SliderStrumVelSlope, true);

            drawFlatBtn(pad, y, halfW, ctrlH, "重置", false, false, HitKind::BtnStrumReset);
            drawFlatBtn(pad + halfW + gap, y, halfW, ctrlH, "应用", true, false, HitKind::BtnStrumApply);
            y += ctrlH + static_cast<float>(6 * dpi);
        }
        drawDivider();

        // ---- 4. 音符力度 ----
        drawSectionHeader("力度", g_st.secVelocityOpen, 3);
        if (g_st.secVelocityOpen) {
            std::snprintf(vbuf, sizeof(vbuf), "%d", g_st.liveVelDisplay);
            drawSlider("目标力度", g_st.liveVelDisplay, 1, 127, vbuf, HitKind::SliderVelocity);
            const float microW = (bodyCw - gap * 3.0f) / 4.0f;
            drawFlatBtn(pad, y, microW, microH, "-10", false, false, HitKind::BtnVelDelta, -10);
            drawFlatBtn(pad + (microW + gap) * 1.0f, y, microW, microH, "+10", false, false, HitKind::BtnVelDelta, 10);
            drawFlatBtn(pad + (microW + gap) * 2.0f, y, microW, microH, "柔化", false, false, HitKind::BtnVelCompress);
            drawFlatBtn(pad + (microW + gap) * 3.0f, y, microW, microH, "均衡", false, false, HitKind::BtnVelEqualize);
            y += microH + static_cast<float>(6 * dpi);
        }
        drawDivider();

        // ---- 5. 音符属性 ----
        drawSectionHeader("音符属性", g_st.secPropsOpen, 4);
        if (g_st.secPropsOpen) {
            const float triW = (bodyCw - gap * 2.0f) / 3.0f;
            const float microW = (bodyCw - gap * 3.0f) / 4.0f;
            drawFlatBtn(pad, y, triW, microH, "×½", false, false, HitKind::BtnLenHalf);
            drawFlatBtn(pad + triW + gap, y, triW, microH, "×2", false, false, HitKind::BtnLenDouble);
            drawFlatBtn(pad + (triW + gap) * 2.0f, y, triW, microH, "连奏", false, false, HitKind::BtnLegato);
            y += microH + static_cast<float>(4 * dpi);

            drawFlatBtn(pad, y, microW, microH, "-12", false, false, HitKind::BtnTranspose, -12);
            drawFlatBtn(pad + (microW + gap) * 1.0f, y, microW, microH, "-1", false, false, HitKind::BtnTranspose, -1);
            drawFlatBtn(pad + (microW + gap) * 2.0f, y, microW, microH, "+1", false, false, HitKind::BtnTranspose, 1);
            drawFlatBtn(pad + (microW + gap) * 3.0f, y, microW, microH, "+12", false, false, HitKind::BtnTranspose, 12);
            y += microH + static_cast<float>(8 * dpi);
        }

        // 计算滚动范围并绘制极细 REAPER 原生滚动条指示
        const float totalContentH = (y - contentStartY) + static_cast<float>(10 * dpi);
        g_st.maxScrollY = (std::max)(0, static_cast<int>(std::ceil(totalContentH - bodyAvailH)));
        g_st.scrollY = std::clamp(g_st.scrollY, 0, g_st.maxScrollY);

        g.ResetClip();
        if (g_st.maxScrollY > 0) {
            const float sbW = static_cast<float>(4.0 * dpi);
            const float sbX = static_cast<float>(w) - sbW - 2.0f;
            const float thumbH = (std::max)(static_cast<float>(20.0 * dpi), bodyAvailH * (bodyAvailH / (std::max)(1.0f, totalContentH)));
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

const HitZone* HitAt(int x, int y) noexcept {
    for (auto it = g_st.hits.rbegin(); it != g_st.hits.rend(); ++it) {
        if (x >= it->rc.left && x <= it->rc.right && y >= it->rc.top && y <= it->rc.bottom) {
            return &(*it);
        }
    }
    return nullptr;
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
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintInspector(hwnd);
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
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                if (g_st.dragging && g_st.dragKind == HitKind::Splitter) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
                if (const HitZone* hz = HitAt(pt.x, pt.y); hz && hz->kind == HitKind::Splitter) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        case WM_LBUTTONDOWN: {
            const int mx = GET_X_LPARAM(lParam);
            const int my = GET_Y_LPARAM(lParam);
            const HitZone* hz = HitAt(mx, my);
            if (!hz) return 0;

            switch (hz->kind) {
                case HitKind::Splitter:
                    g_st.dragging = true;
                    g_st.dragKind = HitKind::Splitter;
                    GetCursorPos(&g_st.dragStartScr);
                    g_st.dragStartWidthDip = g_st.widthDip;
                    SetCapture(hwnd);
                    return 0;
                case HitKind::SectionToggle: {
                    if (hz->arg == 0) {
                        g_st.secQuantizeOpen = !g_st.secQuantizeOpen;
                        StateStore::SetBool("midi_inspector_sec_q", g_st.secQuantizeOpen, true);
                    } else if (hz->arg == 1) {
                        g_st.secScaleOpen = !g_st.secScaleOpen;
                        StateStore::SetBool("midi_inspector_sec_sc", g_st.secScaleOpen, true);
                    } else if (hz->arg == 2) {
                        g_st.secStrumOpen = !g_st.secStrumOpen;
                        StateStore::SetBool("midi_inspector_sec_st", g_st.secStrumOpen, true);
                    } else if (hz->arg == 3) {
                        g_st.secVelocityOpen = !g_st.secVelocityOpen;
                        StateStore::SetBool("midi_inspector_sec_vel", g_st.secVelocityOpen, true);
                    } else if (hz->arg == 4) {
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
                case HitKind::BtnGridPick:
                    ShowGridPopup(hwnd, hz->rc);
                    return 0;
                case HitKind::BtnTimeQ:
                    ApplyTimeQuantize();
                    return 0;
                case HitKind::BtnScaleRoot:
                    ShowScaleRootPopup(hwnd, hz->rc);
                    return 0;
                case HitKind::BtnScaleType:
                    ShowScaleTypePopup(hwnd, hz->rc);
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
                    g_st.dragKind = hz->kind;
                    g_st.dragRc = hz->rc;
                    if (hz->kind == HitKind::SliderVelocity) {
                        BeginVelocityDrag();
                    }
                    UpdateSliderFromX(hz->kind, hz->rc, mx);
                    SetCapture(hwnd);
                    RepaintPanel();
                    return 0;
                case HitKind::BtnVelDelta:
                    ApplyVelocityTransform(0, hz->arg);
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
                    ApplyTranspose(hz->arg);
                    return 0;
                default:
                    return 0;
            }
        }
        case WM_MOUSEMOVE: {
            if (!g_st.dragging) return 0;
            if (g_st.dragKind == HitKind::Splitter) {
                POINT scr{};
                GetCursorPos(&scr);
                const double dpi = NativeUi::GetDpiScale(hwnd);
                const int dxDip = static_cast<int>(std::lround((scr.x - g_st.dragStartScr.x) / dpi));
                const int nextW = std::clamp(g_st.dragStartWidthDip + dxDip, kMinWidthDip, kMaxWidthDip);
                if (nextW != g_st.widthDip) {
                    g_st.widthDip = nextW;
                    StateStore::SetInt("midi_inspector_width", nextW, true);
                    if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                        NativeEditorLayout::Restore(g_st.editorHwnd);
                    }
                }
                return 0;
            }
            const int mx = GET_X_LPARAM(lParam);
            UpdateSliderFromX(g_st.dragKind, g_st.dragRc, mx);
            RepaintPanel();
            return 0;
        }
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
            const HitZone* hz = HitAt(mx, my);
            if (!hz) return 0;
            if (hz->kind == HitKind::SliderStrength) {
                g_st.strengthPct = 100;
                StateStore::SetInt("midi_inspector_strength", 100, true);
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderSwing) {
                g_st.swingPct = 50;
                StateStore::SetInt("midi_inspector_swing", 50, true);
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumStartStr) {
                g_st.strum.startStrength = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumStartSlope) {
                g_st.strum.startSlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumStartPos) {
                g_st.strum.startPosition = 100;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumEndStr) {
                g_st.strum.endStrength = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumEndSlope) {
                g_st.strum.endSlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumMaxSpread) {
                g_st.strum.maxSpreadMs = 60;
                g_st.strum.maxSpreadBeatIdx = 2;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            } else if (hz->kind == HitKind::SliderStrumVelSlope) {
                g_st.strum.velocitySlope = 0;
                SaveStrumParams();
                TriggerStrumPreview();
                RepaintPanel();
            }
            return 0;
        }
        case WM_DESTROY:
            if (g_st.panelHwnd == hwnd) {
                g_st.panelHwnd = nullptr;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// NativeEditorLayout::Slot::Inspector 协同布局（与左置 TrackList / 居中顶栏零冲突）
// ============================================================================
bool IsCanvasChild(HWND child, const wchar_t* cls) noexcept {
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

bool IsPianoKeyChild(HWND child, const wchar_t* cls) noexcept {
    if (_wcsicmp(cls, L"MIDIPianoWindow") == 0) return true;
    const std::wstring txt = ReaperBridge::GetWindowTextWStr(child);
    return _wcsicmp(txt.c_str(), L"midipianoview") == 0;
}

void ApplyInspectorLayout(HWND ed) {
    if (!ed || !IsWindow(ed) || !g_st.panelHwnd || !IsWindow(g_st.panelHwnd)) return;

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    const bool wantVisible = g_st.modEnabled.load(std::memory_order_acquire) &&
                             g_st.panelOpen &&
                             ms.mode != MidiViewMode::Notation;

    RECT edRc{};
    GetClientRect(ed, &edRc);
    const int edW = edRc.right - edRc.left;
    const int edH = edRc.bottom - edRc.top;
    const double dpi = NativeUi::GetDpiScale(ed);
    const int panelW = std::clamp(static_cast<int>(std::lround(g_st.widthDip * dpi)),
                                  static_cast<int>(std::lround(kMinWidthDip * dpi)),
                                  static_cast<int>(std::lround(kMaxWidthDip * dpi)));

    if (!wantVisible || edW < panelW + static_cast<int>(std::lround(300.0 * dpi)) || edH < 180) {
        if (IsWindowVisible(g_st.panelHwnd)) ShowWindow(g_st.panelHwnd, SW_HIDE);
        NativeEditorLayout::SetReservedLeftWidth(ed, 0);
        return;
    }

    struct ChildRec {
        HWND hwnd = nullptr;
        RECT rc{};
        bool isSb = false;
        bool isTopTb = false;
        bool isCanvas = false;
        bool isPianoKeys = false;
    };
    struct ScanCtx {
        HWND parent = nullptr;
        int topY = 0;
        std::vector<ChildRec> items;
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
            const bool isCanvas = IsCanvasChild(child, cls);
            const bool isPiano = IsPianoKeyChild(child, cls);
            const bool isTopTb = (!isSb && !isCanvas && tl.y >= -2 && tl.y <= 6 && h >= 22 && h <= 76 && w >= 120);
            if (isTopTb && br.y > c->topY) c->topY = br.y;

            c->items.push_back({child, {tl.x, tl.y, br.x, br.y}, isSb, isTopTb, isCanvas, isPiano});
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));

    SetWindowPos(g_st.panelHwnd, HWND_TOP, 0, ctx.topY, panelW, (std::max)(40, edH - ctx.topY),
                 SWP_NOACTIVATE | SWP_SHOWWINDOW);
    NativeEditorLayout::SetReservedLeftWidth(ed, panelW);

    // 幂等检查：若原生子控件最左侧已让出 panelW，不再重复右移
    int minNonTopLeft = edW;
    for (const auto& ch : ctx.items) {
        if (ch.isTopTb) continue;
        if (ch.rc.left < minNonTopLeft) minNonTopLeft = ch.rc.left;
    }
    if (minNonTopLeft >= panelW - 2) {
        RepaintPanel();
        return;
    }

    // 识别尚未左移的右侧原生 Track List（保留给 Slot::TrackList 处理）
    int rightTrackListLeft = edW;
    bool foundRightTrackList = false;
    for (const auto& ch : ctx.items) {
        if (ch.isTopTb || ch.isCanvas || ch.isSb) continue;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;
        if (h >= static_cast<int>((edH - ctx.topY) * 0.65) &&
            w >= 56 && w <= static_cast<int>(edW * 0.48) &&
            ch.rc.right >= edW - 28 &&
            ch.rc.left > edW / 2) {
            if (ch.rc.left < rightTrackListLeft) rightTrackListLeft = ch.rc.left;
            foundRightTrackList = true;
        }
    }

    int mainRight = edW;
    if (foundRightTrackList) {
        int mr = 0;
        for (const auto& ch : ctx.items) {
            if (ch.isTopTb) continue;
            if (ch.rc.right <= rightTrackListLeft + 1 && ch.rc.right > mr) mr = ch.rc.right;
        }
        mainRight = (mr > 80 && mr < edW - 40) ? mr : rightTrackListLeft;
    }

    const int rightPinTol = static_cast<int>(std::lround(44.0 * dpi));
    HDWP hdwp = BeginDeferWindowPos(static_cast<int>(ctx.items.size()));
    for (const auto& ch : ctx.items) {
        if (ch.isTopTb) continue;
        if (foundRightTrackList && ch.rc.left >= rightTrackListLeft - 2) continue;
        if (ch.rc.right > mainRight + 2) continue;

        const int x = ch.rc.left;
        const int y = ch.rc.top;
        const int w = ch.rc.right - ch.rc.left;
        const int h = ch.rc.bottom - ch.rc.top;

        // 紧贴 mainRight 的细竖滚动条与缩放按钮保持右对齐不动
        if (x >= mainRight - rightPinTol && w <= rightPinTol) continue;

        int nx = x + panelW;
        int nw = w;
        const bool isHorizSb = ch.isSb && (w > h * 2);
        const bool isMainElasticCanvas = (ch.isCanvas && !ch.isPianoKeys);
        const bool isWideSpan = (w >= static_cast<int>(mainRight * 0.45));

        if (isMainElasticCanvas || isHorizSb || isWideSpan) {
            nw = (std::max)(60, w - panelW);
        } else if (nx + nw > mainRight) {
            nw = (std::max)(12, mainRight - nx);
        }

        if (nx != x || nw != w) {
            if (hdwp) {
                hdwp = DeferWindowPos(hdwp, ch.hwnd, nullptr, nx, y, nw, h, SWP_NOZORDER | SWP_NOACTIVATE);
            } else {
                SetWindowPos(ch.hwnd, nullptr, nx, y, nw, h, SWP_NOZORDER | SWP_NOACTIVATE);
            }
        }
    }
    if (hdwp) EndDeferWindowPos(hdwp);
    RepaintPanel();
}

void EnsurePanelClass() {
    if (g_st.classRegistered) return;
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = InspectorWndProc;
    wc.hInstance = ReaperBridge::SelfInstance();
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.lpszClassName = kInspectorWndClass;
    if (RegisterClassExW(&wc)) g_st.classRegistered = true;
}

void DetachEditor() {
    HWND oldEd = g_st.editorHwnd;
    HWND oldPane = g_st.panelHwnd;
    g_st.editorHwnd = nullptr;
    g_st.panelHwnd = nullptr;
    if (oldEd && IsWindow(oldEd)) {
        if (oldPane) NativeEditorLayout::UnregisterManagedChild(oldEd, oldPane);
        NativeEditorLayout::SetReservedLeftWidth(oldEd, 0);
        NativeEditorLayout::Detach(oldEd, NativeEditorLayout::Slot::Inspector);
    }
    if (oldPane && IsWindow(oldPane)) {
        DestroyWindow(oldPane);
    }
}

void AttachEditor(HWND ed) {
    if (!ed || !IsWindow(ed) || ed == g_st.editorHwnd) return;
    DetachEditor();
    EnsurePanelClass();

    HWND pane = CreateWindowExW(
        0,
        kInspectorWndClass,
        L"",
        WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, kDefaultWidthDip, 400,
        ed,
        nullptr,
        ReaperBridge::SelfInstance(),
        nullptr);
    if (!pane) return;

    g_st.editorHwnd = ed;
    g_st.panelHwnd = pane;
    NativeEditorLayout::RegisterManagedChild(ed, pane);
    NativeEditorLayout::Attach(ed, NativeEditorLayout::Slot::Inspector, ApplyInspectorLayout);
    RefreshNoteSummary();
    NativeEditorLayout::Restore(ed);
}

void OnTimerTick() {
    if (!g_st.modEnabled.load(std::memory_order_acquire)) return;
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.editorHwnd && IsWindow(ms.editorHwnd)) {
        if (ms.editorHwnd != g_st.editorHwnd) {
            AttachEditor(ms.editorHwnd);
        } else if (g_st.panelOpen && g_st.panelHwnd && IsWindowVisible(g_st.panelHwnd)) {
            const ULONGLONG now = GetTickCount64();
            if (now - g_st.lastPollMs >= 160) {
                g_st.lastPollMs = now;
                const int prevSel = g_st.noteSum.selectedNotes;
                const int prevTot = g_st.noteSum.totalNotes;
                const int prevVel = g_st.noteSum.avgVelocity;
                const std::string prevChord = g_st.noteSum.detectedChord;
                RefreshNoteSummary();
                if (prevSel != g_st.noteSum.selectedNotes || prevTot != g_st.noteSum.totalNotes ||
                    prevVel != g_st.noteSum.avgVelocity || prevChord != g_st.noteSum.detectedChord) {
                    RepaintPanel();
                }
            }
        }
    } else if (g_st.editorHwnd) {
        DetachEditor();
    }
}

class MidiInspectorMod final : public IMod {
public:
    const char* Id() const noexcept override { return "midi-inspector"; }
    const char* DisplayName() const noexcept override { return "钢琴卷帘 MIDI 检查器"; }
    ModDomain Domain() const noexcept override { return ModDomain::MidiEditing; }
    int Priority() const noexcept override { return 29; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        g_st.panelOpen = StateStore::GetBool("midi_inspector_open", true);
        g_st.widthDip = StateStore::GetInt("midi_inspector_width", kMinWidthDip, kMaxWidthDip, kDefaultWidthDip);
        g_st.gridIdx = StateStore::GetInt("midi_inspector_grid", 0, static_cast<int>(std::size(kGridOptions)) - 1, 3);
        g_st.strengthPct = StateStore::GetInt("midi_inspector_strength", 0, 100, 100);
        g_st.swingPct = StateStore::GetInt("midi_inspector_swing", 0, 100, 50);
        g_st.secQuantizeOpen = StateStore::GetBool("midi_inspector_sec_q", true);
        g_st.secScaleOpen = StateStore::GetBool("midi_inspector_sec_sc", true);
        g_st.secStrumOpen = StateStore::GetBool("midi_inspector_sec_st", true);
        g_st.secVelocityOpen = StateStore::GetBool("midi_inspector_sec_vel", true);
        g_st.secPropsOpen = StateStore::GetBool("midi_inspector_sec_prop", true);
        LoadStrumParams();

        int actions = 0;
        auto regBoth = [&](const std::string& idMain, const std::string& idMidi,
                           const std::string& desc, std::function<void()> cb,
                           const std::string& label, std::function<int()> toggle = nullptr) {
            if (CommandRegistry::Register(Domain(), idMain, desc, cb, label, "🎹  钢琴卷帘", 0, toggle) > 0) ++actions;
            if (CommandRegistry::Register(Domain(), idMidi, desc, cb, "", "", kMidiSectionId, toggle) > 0) ++actions;
        };

        regBoth("RMF_MIDI_INSPECTOR_TOGGLE", "RMF_MIDI_EDITOR_INSPECTOR_TOGGLE",
                "RMF：钢琴卷帘 - 左侧 MIDI 检查器",
                []() {
                    g_st.panelOpen = !g_st.panelOpen;
                    StateStore::SetBool("midi_inspector_open", g_st.panelOpen, true);
                    if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                        NativeEditorLayout::Restore(g_st.editorHwnd);
                    }
                },
                "🎛️  左侧 MIDI 检查器",
                []() -> int { return g_st.panelOpen ? 1 : 0; });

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

        auto sub = [&](const std::string& topic) {
            g_st.evTokens.push_back(EventBus::Subscribe(topic, [](const EventPayload&) {
                if (!g_st.modEnabled.load(std::memory_order_acquire)) return;
                RefreshNoteSummary();
                if (g_st.editorHwnd && IsWindow(g_st.editorHwnd)) {
                    ApplyInspectorLayout(g_st.editorHwnd);
                }
                RepaintPanel();
            }));
        };
        sub("midi_editor.changed");
        sub("midi_editor.mode_changed");
        sub("midi_editor.ghost_changed");
        sub("harmony.scale_changed");
        sub("harmony.follow_changed");
        sub("harmony.chord_changed");

        g_st.timerToken = ReaperBridge::AddTimerCallback(OnTimerTick);

        ModActivationResult res;
        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native docked left MIDI Inspector active via NativeEditorLayout";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_st.modEnabled.exchange(next, std::memory_order_acq_rel);
        if (prev != next) {
            if (!next) {
                DetachEditor();
            } else {
                OnTimerTick();
            }
        }
    }

    void Shutdown(bool isProcessTerminating) override {
        if (g_st.timerToken != 0) {
            ReaperBridge::RemoveTimerCallback(g_st.timerToken);
            g_st.timerToken = 0;
        }
        for (auto tok : g_st.evTokens) EventBus::Unsubscribe(tok);
        g_st.evTokens.clear();
        DetachEditor();
        if (!isProcessTerminating) {
            g_gdip.Shutdown();
        }
    }
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MidiInspectorMod)
