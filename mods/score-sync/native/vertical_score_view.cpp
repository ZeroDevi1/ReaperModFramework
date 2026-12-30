#include "rmf/context_services.h"
#include "vertical_score_view.h"

#include "musescore_backend.h"
#include "pdf_score_renderer.h"
#include "rmf/music_theory.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <commdlg.h>
#include <d2d1.h>
#include <dwrite.h>

#pragma comment(lib, "comdlg32.lib")

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace rmf::score {
namespace {

using D2D1CreateFactoryFn = HRESULT(WINAPI*)(D2D1_FACTORY_TYPE, REFIID, const D2D1_FACTORY_OPTIONS*, void**);
using DWriteCreateFactoryFn = HRESULT(WINAPI*)(DWRITE_FACTORY_TYPE, REFIID, IUnknown**);

constexpr UINT_PTR kMidiViewHookSubclassId = 0x524D5653u; // "RMVS"
constexpr UINT_PTR kEditorGuardSubclassId = 0x524D5654u; // "RMVT"
constexpr UINT_PTR kScoreViewSuppressSubclassId = 0x524D5655u; // "RMVU"
constexpr UINT_PTR kMidiViewKeepVisibleSubclassId = 0x524D5656u; // "RMVV"
constexpr wchar_t kCanvasWndClass[] = L"RMF_NativeVerticalScoreCanvas";
constexpr UINT kMsgDpiChanged = 0x02E0u;
constexpr UINT kMsgForcePianoRoll = WM_APP + 0x41u;
constexpr int kMidiSectionId = 32060;
constexpr int kMidiCmdModePianoRoll = 40042;
constexpr int kMidiCmdModeNamedNotes = 40043;
constexpr int kMidiCmdModeEventList = 40056;
constexpr int kMidiCmdModeNotation = 40954;
constexpr int kMainCmdPlayStop = 40044;
constexpr int kMainCmdOpenMidiEditor = 40153;
constexpr int kMainCmdUnselectAllItems = 40289;

template <typename T>
void SafeRelease(T*& p) noexcept {
    if (p) {
        p->Release();
        p = nullptr;
    }
}

constexpr D2D1_COLOR_F Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return D2D1_COLOR_F{r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
}

D2D1_MATRIX_3X2_F MakeIdentity() noexcept {
    return D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f};
}

D2D1_MATRIX_3X2_F MakeTranslation(float tx, float ty) noexcept {
    return D2D1_MATRIX_3X2_F{1.0f, 0.0f, 0.0f, 1.0f, tx, ty};
}

D2D1_MATRIX_3X2_F MakeRotation(float deg, float cx, float cy) noexcept {
    constexpr float kRad = 3.14159265358979323846f / 180.0f;
    const float r = deg * kRad;
    const float c = std::cos(r);
    const float s = std::sin(r);
    return D2D1_MATRIX_3X2_F{c, s, -s, c, cx - cx * c + cy * s, cy - cx * s - cy * c};
}

D2D1_MATRIX_3X2_F MulMatrix(const D2D1_MATRIX_3X2_F& a, const D2D1_MATRIX_3X2_F& b) noexcept {
    return D2D1_MATRIX_3X2_F{
        a._11 * b._11 + a._12 * b._21,
        a._11 * b._12 + a._12 * b._22,
        a._21 * b._11 + a._22 * b._21,
        a._21 * b._12 + a._22 * b._22,
        a._31 * b._11 + a._32 * b._21 + b._31,
        a._31 * b._12 + a._32 * b._22 + b._32,
    };
}

// ============================================================================
// 音乐记谱基础常数与拼写
// ============================================================================
constexpr int kTPQ = 960;
constexpr double kLineGap = 8.4;              // 五线谱线距
constexpr double kStaffH = kLineGap * 4.0;    // 33.6 logical px
constexpr double kGrandInnerGap = 44.0;       // 钢琴大谱表高低音谱表间距
constexpr double kTrackStaffGap = 50.0;       // 不同乐器谱表间距
constexpr double kSystemGap = 54.0;           // 上下两行总谱间距
constexpr double kPageDeskPad = 24.0;         // 纸张外围桌面留白
constexpr double kPageGapY = 26.0;            // 分页模式上下页距
constexpr double kPageMarginLeft = 116.0;     // 左侧留给乐器名称、总谱方括号与钢琴大括号
constexpr double kPageMarginRight = 36.0;
constexpr double kPageMarginTop = 44.0;
constexpr double kPageMarginBottom = 42.0;

constexpr int kStepSemitone[7] = {0, 2, 4, 5, 7, 9, 11};
constexpr int kSharpStepOrder[7] = {3, 0, 4, 1, 5, 2, 6}; // F C G D A E B
constexpr int kFlatStepOrder[7] = {6, 2, 5, 1, 4, 0, 3};  // B E A D G C F

int KeyDefaultAlter(int step, int keyFifths) noexcept {
    if (keyFifths > 0) {
        const int n = (std::min)(7, keyFifths);
        for (int i = 0; i < n; ++i) if (kSharpStepOrder[i] == step) return +1;
    } else if (keyFifths < 0) {
        const int n = (std::min)(7, -keyFifths);
        for (int i = 0; i < n; ++i) if (kFlatStepOrder[i] == step) return -1;
    }
    return 0;
}

std::pair<int, int> SpellMidi(int midi, int keyFifths) noexcept {
    const int pc = ((midi % 12) + 12) % 12;
    const int oct = (midi / 12) - 1;
    for (int step = 0; step < 7; ++step) {
        const int defAlt = KeyDefaultAlter(step, keyFifths);
        if (((kStepSemitone[step] + defAlt + 12) % 12) == pc) {
            int ao = oct;
            if (step == 0 && defAlt == -1 && pc == 11) ao = oct + 1;
            if (step == 6 && defAlt == +1 && pc == 0) ao = oct - 1;
            return {ao * 7 + step, defAlt};
        }
    }
    for (int step = 0; step < 7; ++step) {
        if (kStepSemitone[step] == pc) return {oct * 7 + step, 0};
    }
    // 升/降号优先跟随调号方向
    if (keyFifths < 0) {
        for (int step = 0; step < 7; ++step) {
            if (((kStepSemitone[step] - 1 + 12) % 12) == pc) return {oct * 7 + step, -1};
        }
    }
    for (int step = 0; step < 7; ++step) {
        if (((kStepSemitone[step] + 1) % 12) == pc) return {oct * 7 + step, +1};
    }
    return {oct * 7, 0};
}

// 谱表线位置映射：底线 stepIndex = 0，顶线 stepIndex = 8
// 高音谱号底线 E4 = 30；G8vb 底线 E3 = 23；G8va 底线 E5 = 37；低音谱号底线 G2 = 18；F8vb 底线 G1 = 11
int ClefBottomDiatonic(const std::string& clef) noexcept {
    if (clef == "G8vb" || clef == "G-8" || clef == "treble-8") return 23;
    if (clef == "G8va" || clef == "G+8" || clef == "treble+8") return 37;
    if (clef == "F8vb" || clef == "bass-8") return 11;
    if (clef == "F" || clef == "bass") return 18;
    if (clef == "C3" || clef == "alto") return 24;
    if (clef == "C4" || clef == "tenor") return 22;
    return 30;
}

double DiatonicToStaffY(int diatonic, const std::string& clef, double staffTopY) noexcept {
    const int bottomDia = ClefBottomDiatonic(clef);
    const int stepsFromBottom = diatonic - bottomDia; // 0 = 底线, 8 = 顶线
    const double bottomY = staffTopY + kStaffH;
    return bottomY - static_cast<double>(stepsFromBottom) * (kLineGap * 0.5);
}

int RootPcToFifths(int rootPc) noexcept {
    static constexpr int kMap[12] = {0, -5, 2, -3, 4, -1, 6, 1, -4, 3, -2, 5};
    return kMap[((rootPc % 12) + 12) % 12];
}

int ScaleToKeyFifths(int rootPc, const std::string& scaleId) noexcept {
    const int r = ((rootPc % 12) + 12) % 12;
    if (scaleId.find("minor") != std::string::npos || scaleId == "aeolian") {
        return RootPcToFifths((r + 3) % 12);
    }
    return RootPcToFifths(r);
}

// ============================================================================
// 节奏量化、统一时值分类、休止符切分与光学水平间距
// ============================================================================
int SnapRelTickToGrid(int relTick) noexcept {
    if (relTick <= 0) return 0;
    constexpr int kDuple = kTPQ / 8;   // 120 (32nd)
    constexpr int kTriplet = kTPQ / 6; // 160 (16th triplet)
    constexpr int kTol = 42;
    const int dSnap = ((relTick + kDuple / 2) / kDuple) * kDuple;
    const int dErr = std::abs(relTick - dSnap);
    const int tSnap = ((relTick + kTriplet / 2) / kTriplet) * kTriplet;
    const int tErr = std::abs(relTick - tSnap);
    if (dErr <= kTol && dErr <= tErr) return dSnap;
    if (tErr <= kTol) return tSnap;
    return relTick;
}

struct NoteValue {
    int baseType = 4;  // 1, 2, 4, 8, 16, 32
    int dots = 0;      // 0, 1, 2
    int beamCount = 0; // 0 for >=4, 1 for 8th, 2 for 16th, 3 for 32nd
    bool hollow = false;
    bool hasStem = true;
    int nominalTicks = kTPQ;
};

NoteValue ClassifyNoteDuration(int durTick) noexcept {
    if (durTick <= 0) return NoteValue{32, 0, 3, false, true, kTPQ / 8};
    // 优先匹配常见三连音时值，避免被误判为普通附点
    if (std::abs(durTick - (kTPQ * 2) / 3) <= 24) return NoteValue{4, 0, 0, false, true, (kTPQ * 2) / 3};
    if (std::abs(durTick - kTPQ / 3) <= 20) return NoteValue{8, 0, 1, false, true, kTPQ / 3};
    if (std::abs(durTick - kTPQ / 6) <= 16) return NoteValue{16, 0, 2, false, true, kTPQ / 6};

    static constexpr NoteValue kTable[] = {
        {1,  0, 0, true,  false, kTPQ * 4},       // 3840 whole
        {2,  1, 0, true,  true,  kTPQ * 3},       // 2880 dotted half
        {2,  0, 0, true,  true,  kTPQ * 2},       // 1920 half
        {4,  1, 0, false, true,  (kTPQ * 3) / 2}, // 1440 dotted quarter
        {4,  0, 0, false, true,  kTPQ},           // 960  quarter
        {8,  1, 1, false, true,  (kTPQ * 3) / 4}, // 720  dotted eighth
        {8,  0, 1, false, true,  kTPQ / 2},       // 480  eighth
        {16, 1, 2, false, true,  (kTPQ * 3) / 8}, // 360  dotted 16th
        {16, 0, 2, false, true,  kTPQ / 4},       // 240  16th
        {32, 0, 3, false, true,  kTPQ / 8},       // 120  32nd
    };
    const double ld = std::log(static_cast<double>(durTick));
    double bestDist = 1e9;
    NoteValue best = kTable[4];
    for (const auto& c : kTable) {
        const double dist = std::abs(ld - std::log(static_cast<double>(c.nominalTicks)));
        if (dist < bestDist) {
            bestDist = dist;
            best = c;
        }
    }
    return best;
}

bool IsCloseToStandardDuration(int durTick, const NoteValue& nv) noexcept {
    const int tol = (std::max)(42, nv.nominalTicks / 12);
    return std::abs(durTick - nv.nominalTicks) <= tol;
}

int ComputeBeatTicks(int num, int den) noexcept {
    if (den == 8 && (num % 3 == 0)) return (kTPQ * 3) / 2;
    return (std::max)(kTPQ / 2, (kTPQ * 4) / (std::max)(1, den));
}

std::vector<int> SplitCompoundDurationInMeasure(int relStart, int dur, int measureTicks, int num, int den) {
    if (dur <= 0) return {dur};
    const NoteValue nv = ClassifyNoteDuration(dur);
    if (IsCloseToStandardDuration(dur, nv)) return {dur};

    const int beatTicks = ComputeBeatTicks(num, den);
    const int halfBar = (num == 4 && den == 4 && measureTicks == kTPQ * 4) ? (kTPQ * 2) : 0;
    auto trySplit = [&](int d1) -> bool {
        const int d2 = dur - d1;
        if (d1 < kTPQ / 8 || d2 < kTPQ / 8) return false;
        return IsCloseToStandardDuration(d1, ClassifyNoteDuration(d1)) &&
               IsCloseToStandardDuration(d2, ClassifyNoteDuration(d2));
    };

    if (halfBar > 0 && relStart < halfBar && relStart + dur > halfBar) {
        const int d1 = halfBar - relStart;
        if (trySplit(d1)) return {d1, dur - d1};
    }
    const int nextBeat = ((relStart / beatTicks) + 1) * beatTicks;
    if (nextBeat > relStart && nextBeat < relStart + dur) {
        const int d1 = nextBeat - relStart;
        if (trySplit(d1)) return {d1, dur - d1};
    }
    static constexpr int kStdDurs[] = {kTPQ * 3, kTPQ * 2, (kTPQ * 3) / 2, kTPQ, (kTPQ * 3) / 4, kTPQ / 2, kTPQ / 4};
    for (int d1 : kStdDurs) {
        if (trySplit(d1)) return {d1, dur - d1};
    }
    return {dur};
}

struct RestSeg {
    int onsetTick = 0;
    int durTick = 0;
    int baseType = 4; // 2, 4, 8, 16, 32
    int dots = 0;
};

void FillGapWithRests(int gapStartRel, int gapEndRel, int measureTicks, int num, int den,
                      int mStartTick, std::vector<RestSeg>& out) {
    gapStartRel = (std::max)(0, gapStartRel);
    gapEndRel = (std::min)(measureTicks, gapEndRel);
    if (gapEndRel - gapStartRel < kTPQ / 8) return;

    const bool compound = (den == 8 && (num % 3 == 0));
    const int beatTicks = ComputeBeatTicks(num, den);
    const int halfBarTicks = (num == 4 && den == 4 && measureTicks == kTPQ * 4) ? (kTPQ * 2) : 0;

    static constexpr std::pair<int, int> kRests[] = {
        {kTPQ * 2, 2},
        {kTPQ,     4},
        {kTPQ / 2, 8},
        {kTPQ / 4, 16},
        {kTPQ / 8, 32},
    };

    int cur = gapStartRel;
    int guard = 0;
    while (cur + kTPQ / 8 <= gapEndRel && ++guard <= 64) {
        const int rem = gapEndRel - cur;
        if (halfBarTicks > 0 && (cur == 0 || cur == halfBarTicks) && rem >= halfBarTicks) {
            out.push_back(RestSeg{mStartTick + cur, halfBarTicks, 2, 0});
            cur += halfBarTicks;
            continue;
        }
        if (compound && (cur % beatTicks == 0) && rem >= beatTicks) {
            out.push_back(RestSeg{mStartTick + cur, beatTicks, 4, 1});
            cur += beatTicks;
            continue;
        }

        bool emitted = false;
        for (const auto& [rTicks, rType] : kRests) {
            if (rTicks > rem) continue;
            if (rTicks == kTPQ * 2 && (compound || den > 2 || (cur % beatTicks != 0))) continue;
            if (halfBarTicks > 0 && cur < halfBarTicks && cur + rTicks > halfBarTicks) continue;
            if (cur % rTicks != 0) continue;
            if (rTicks < beatTicks && (cur / beatTicks) != ((cur + rTicks - 1) / beatTicks)) continue;
            if (rTicks == beatTicks && (cur % beatTicks != 0)) continue;
            out.push_back(RestSeg{mStartTick + cur, rTicks, rType, 0});
            cur += rTicks;
            emitted = true;
            break;
        }
        if (emitted) continue;

        bool fb = false;
        for (const auto& [rTicks, rType] : kRests) {
            if (rTicks > kTPQ || rTicks > rem) continue;
            out.push_back(RestSeg{mStartTick + cur, rTicks, rType, 0});
            cur += rTicks;
            fb = true;
            break;
        }
        if (!fb) break;
    }
}

double ComputeOpticalSegWidth(int dtTicks) noexcept {
    const double q = static_cast<double>((std::max)(kTPQ / 16, dtTicks)) / static_cast<double>(kTPQ);
    return 10.5 + 17.5 * std::pow(q, 0.56);
}

double EstimateLyricWidth(const std::wstring& wLyr) noexcept {
    double estW = 0.0;
    for (wchar_t ch : wLyr) {
        estW += (ch > 0x7F) ? 12.0 : 6.6;
    }
    return (std::max)(11.5, estW);
}

// ============================================================================
// 实时多轨工程快照数据模型（面向垂直多轨总谱排版）
// ============================================================================
struct LiveStaffNote {
    int onsetTick = 0;
    int durTick = 480;
    double onsetSec = 0.0;
    double endSec = 0.25;
    int midi = 60;
    int staff = 0; // 0 = 主谱/右手, 1 = 大谱表左手
    int measureIndex = 0;
    int velocity = 84;
    std::string lyric;
    std::string finger;
    bool isGrace = false;
};

struct LiveTrackPart {
    std::string guid;
    MediaTrack* trackPtr = nullptr;
    MediaItem* firstItem = nullptr;
    std::vector<MediaItem*> items;
    std::string name;
    std::string clef = "G"; // "G", "F", "C3", "C4", "PERC"
    bool isGrandStaff = false;
    bool hiddenByUser = false;
    uint32_t accentRgb = 0x355C8C;
    std::vector<LiveStaffNote> notes;
    std::vector<std::pair<int, std::string>> dynamics;      // (tick, text)
    std::vector<std::pair<int, std::string>> articulations; // (tick, shortName) 来自 ArticulationContext
    std::vector<std::pair<int, int>> pedals;                // (startTick, endTick)
};

struct LiveMeasure {
    int index = 0;
    int startTick = 0;
    int endTick = kTPQ * 4;
    double startQn = 0.0;
    double endQn = 4.0;
    double startSec = 0.0;
    double endSec = 2.0;
    int num = 4;
    int den = 4;
    double bpm = 120.0;
};

struct LiveScoreSnapshot {
    std::string title;
    int keyFifths = 0;
    double initialBpm = 120.0;
    std::vector<LiveMeasure> measures;
    std::vector<LiveTrackPart> tracks;
    std::vector<ScoreChordSymbol> chords;
    std::vector<ScoreMarker> markers;

    bool Empty() const noexcept { return measures.empty() || tracks.empty(); }

    int FindMeasureAtSec(double sec) const noexcept {
        if (measures.empty()) return 0;
        constexpr double kSecEps = 1e-5; // 容忍非整除速度在 .rpp 中的浮点向下舍入
        if (sec <= measures.front().startSec) return 0;
        if (sec >= measures.back().endSec - kSecEps) return static_cast<int>(measures.size()) - 1;
        auto it = std::upper_bound(measures.begin(), measures.end(), sec + kSecEps,
                                   [](double s, const LiveMeasure& m) { return s < m.endSec; });
        if (it == measures.end()) return static_cast<int>(measures.size()) - 1;
        return it->index;
    }

    int SecToTick(double sec) const noexcept {
        if (measures.empty()) return 0;
        const int mi = FindMeasureAtSec(sec);
        const auto& m = measures[static_cast<size_t>(mi)];
        const double span = (std::max)(1e-6, m.endSec - m.startSec);
        const double t = std::clamp((sec - m.startSec) / span, 0.0, 1.0);
        return m.startTick + static_cast<int>(std::llround(t * static_cast<double>(m.endTick - m.startTick)));
    }

    int FindMeasureAtQn(double qn) const noexcept {
        if (measures.empty()) return 0;
        constexpr double kQnEps = 1e-6;
        if (qn <= measures.front().startQn) return 0;
        if (qn >= measures.back().endQn - kQnEps) return static_cast<int>(measures.size()) - 1;
        auto it = std::upper_bound(measures.begin(), measures.end(), qn + kQnEps,
                                   [](double q, const LiveMeasure& m) { return q < m.endQn; });
        if (it == measures.end()) return static_cast<int>(measures.size()) - 1;
        return it->index;
    }

    int QnToTick(double qn) const noexcept {
        if (measures.empty()) return 0;
        const int mi = FindMeasureAtQn(qn);
        const auto& m = measures[static_cast<size_t>(mi)];
        const double span = (std::max)(1e-6, m.endQn - m.startQn);
        const double t = std::clamp((qn - m.startQn) / span, 0.0, 1.0);
        return m.startTick + static_cast<int>(std::llround(t * static_cast<double>(m.endTick - m.startTick)));
    }
};

std::string TrackGuidStr(MediaTrack* tr) {
    if (!tr || !GetTrackGUID || !guidToString) return {};
    GUID* g = GetTrackGUID(tr);
    if (!g) return {};
    char buf[64] = {};
    guidToString(g, buf);
    return buf;
}

bool IsScoreImportedTrack(MediaTrack* tr) noexcept {
    if (!tr || !GetSetMediaTrackInfo_String) return false;
    char ext[16] = {};
    if (!GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_SCORE_TRACK", ext, false) || ext[0] != '1') {
        return false;
    }
    char chordExt[16] = {};
    if (GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", chordExt, false) && chordExt[0] == '1') {
        return false;
    }
    return true;
}

bool IsChordOrLyricHelperTrack(MediaTrack* tr, const std::string& name) {
    if (tr && GetSetMediaTrackInfo_String) {
        char ext[16] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_EXT:RMF_CHORD_TRACK", ext, false) && ext[0] == '1') {
            return true;
        }
    }
    if (name == "RMF Chord Track" || name == "和弦轨" || name == "歌词") return true;
    return false;
}

bool NameSuggestsPiano(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("钢琴") != std::string::npos ||
           lo.find("piano") != std::string::npos ||
           lo.find("keys") != std::string::npos ||
           lo.find("grand") != std::string::npos;
}

bool NameSuggestsDrums(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("鼓") != std::string::npos ||
           lo.find("drum") != std::string::npos ||
           lo.find("perc") != std::string::npos;
}

bool NameSuggestsMelodyOrVocal(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("旋律") != std::string::npos ||
           name.find("人声") != std::string::npos ||
           name.find("主唱") != std::string::npos ||
           name.find("男声") != std::string::npos ||
           lo.find("vocal") != std::string::npos ||
           lo.find("voice") != std::string::npos ||
           lo.find("melody") != std::string::npos ||
           lo.find("tenor") != std::string::npos ||
           lo.find("guitar") != std::string::npos;
}

// 按 Take 内部原始 PPQ 解析 REAPER 原生 NOTE / TRAC / KSIG 记号（消除 secToTick 边界误差与跨 Item 键冲突）
inline int64_t PpqBucket(double ppq) noexcept {
    return static_cast<int64_t>(std::llround(ppq / 8.0));
}

inline int64_t MakePpqPitchKey(int64_t bucket, int pitch) noexcept {
    return (bucket << 8) | static_cast<int64_t>(pitch & 0xFF);
}

void ParseTakeNotationEvents(MediaItem_Take* take,
                             LiveTrackPart& part,
                             int& outKeyFifths,
                             bool& outHasKey,
                             std::unordered_map<int64_t, int>& outNoteStaffMap,
                             std::unordered_map<int64_t, std::string>& outNoteFingerMap,
                             std::unordered_set<int64_t>& outGraceSet,
                             std::unordered_map<int64_t, std::string>& outLyricByPpq,
                             std::vector<ScoreChordSymbol>& outNotationChords,
                             const std::function<int(double)>& secToTick) {
    if (!take || !MIDI_CountEvts || !MIDI_GetTextSysexEvt || !MIDI_GetProjTimeFromPPQPos) return;
    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (textCnt <= 0) return;

    char buf[512] = {};
    for (int i = 0; i < textCnt; ++i) {
        bool sel = false, muted = false;
        double ppq = 0.0;
        int type = 0;
        int bufSz = static_cast<int>(sizeof(buf) - 1);
        buf[0] = '\0';
        if (!MIDI_GetTextSysexEvt(take, i, &sel, &muted, &ppq, &type, buf, &bufSz)) continue;
        if (muted || bufSz <= 0) continue;
        buf[(std::min)(bufSz, static_cast<int>(sizeof(buf) - 1))] = '\0';
        std::string msg(buf);
        const double sec = MIDI_GetProjTimeFromPPQPos(take, ppq);
        const int tick = secToTick(sec);
        const int64_t bucket = PpqBucket(ppq);

        if (type == 5) { // MIDI Lyric
            if (!msg.empty()) outLyricByPpq[bucket] = msg;
            continue;
        }
        if (type != 15) continue;

        if (msg.rfind("TRAC ", 0) == 0) {
            if (msg.find("clef treble+bass") != std::string::npos) {
                part.isGrandStaff = true;
                part.clef = "G";
            } else if (msg.find("clef treble-8") != std::string::npos) {
                part.clef = "G8vb";
            } else if (msg.find("clef treble+8") != std::string::npos) {
                part.clef = "G8va";
            } else if (msg.find("clef bass-8") != std::string::npos) {
                part.clef = "F8vb";
            } else if (msg.find("clef bass") != std::string::npos) {
                part.clef = "F";
            } else if (msg.find("clef alto") != std::string::npos) {
                part.clef = "C3";
            } else if (msg.find("clef tenor") != std::string::npos) {
                part.clef = "C4";
            } else if (msg.find("clef percussion") != std::string::npos) {
                part.clef = "PERC";
            } else if (auto dp = msg.find("dynamic "); dp != std::string::npos) {
                std::string d = msg.substr(dp + 8);
                if (d.size() >= 2 && d.front() == '"' && d.back() == '"') d = d.substr(1, d.size() - 2);
                if (!d.empty()) part.dynamics.emplace_back(tick, d);
            } else if (auto tp = msg.find("text "); tp != std::string::npos) {
                std::string t = msg.substr(tp + 5);
                if (t.size() >= 2 && t.front() == '"' && t.back() == '"') t = t.substr(1, t.size() - 2);
                theory::ParsedChord pc;
                if (!t.empty() && theory::ParseChordSymbol(t, pc)) {
                    outNotationChords.push_back(ScoreChordSymbol{0, tick, sec, t});
                }
            }
        } else if (msg.rfind("KSIG ", 0) == 0 && !outHasKey) {
            int root = 0;
            int dir = 0;
            if (auto rp = msg.find("root "); rp != std::string::npos) {
                root = std::atoi(msg.c_str() + rp + 5);
            }
            if (auto dp = msg.find("dir "); dp != std::string::npos) {
                dir = std::atoi(msg.c_str() + dp + 4);
            }
            int fifths = RootPcToFifths(root);
            if (dir > 0 && fifths < 0) fifths += 12;
            if (dir < 0 && fifths > 0) fifths -= 12;
            outKeyFifths = std::clamp(fifths, -7, 7);
            outHasKey = true;
        } else if (msg.rfind("NOTE ", 0) == 0) {
            int ch = 0, pitch = -1;
            if (sscanf_s(msg.c_str() + 5, "%d %d", &ch, &pitch) == 2 && pitch >= 0 && pitch <= 127) {
                const int64_t key = MakePpqPitchKey(bucket, pitch);
                if (msg.find("staff 2") != std::string::npos) {
                    outNoteStaffMap[key] = 1;
                    part.isGrandStaff = true;
                } else if (msg.find("staff 1") != std::string::npos) {
                    outNoteStaffMap[key] = 0;
                }
                if (msg.find("gracenote") != std::string::npos) {
                    outGraceSet.insert(key);
                }
                if (auto fp = msg.find("text "); fp != std::string::npos) {
                    std::string f = msg.substr(fp + 5);
                    if (f.size() == 1 && f[0] >= '1' && f[0] <= '5') {
                        outNoteFingerMap[key] = f;
                    }
                }
            }
        }
    }
}

bool ContainsNonAscii(const std::wstring& s) noexcept {
    for (wchar_t ch : s) {
        if (static_cast<unsigned int>(ch) > 0x7Fu) return true;
    }
    return false;
}

std::vector<MediaItem_Take*> CollectEditorVisibleTakes(HWND editorHwnd) {
    std::vector<MediaItem_Take*> out;
    if (!editorHwnd || !IsWindow(editorHwnd)) return out;
    if (MIDIEditor_EnumTakes) {
        for (int i = 0; i < 256; ++i) {
            MediaItem_Take* tk = MIDIEditor_EnumTakes(editorHwnd, i, false);
            if (!tk) break;
            out.push_back(tk);
        }
    } else if (MIDIEditor_GetTake) {
        if (MediaItem_Take* tk = MIDIEditor_GetTake(editorHwnd)) {
            out.push_back(tk);
        }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

LiveScoreSnapshot BuildLiveScoreFromReaper(bool followTrackList,
                                           const std::vector<MediaItem_Take*>& visibleTakes,
                                           const std::unordered_set<std::string>& hiddenGuids,
                                           bool timelineOnly = false) {
    LiveScoreSnapshot doc;
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;

    if (GetProjectName) {
        char pbuf[512] = {};
        GetProjectName(proj, pbuf, static_cast<int>(sizeof(pbuf)));
        std::string nm(pbuf);
        if (auto slash = nm.find_last_of("\\/"); slash != std::string::npos) nm = nm.substr(slash + 1);
        if (auto dot = nm.rfind('.'); dot != std::string::npos) nm = nm.substr(0, dot);
        doc.title = nm;
    }

    // 1. 收集目标轨道与 MIDI Item/Take（跟随 MIDI 编辑器右侧列表时精确按可见 Take 过滤，并保持工程轨道顺序）
    const int trCount = CountTracks ? CountTracks(proj) : 0;
    double maxEndSec = 0.0;

    struct RawItemTake {
        MediaItem* item = nullptr;
        MediaItem_Take* take = nullptr;
        double pos = 0.0;
    };
    struct RawTrackRef {
        MediaTrack* tr = nullptr;
        std::string guid;
        std::string name;
        uint32_t rgb = 0x355C8C;
        std::vector<RawItemTake> itemTakes;
    };
    std::vector<RawTrackRef> rawTracks;

    std::unordered_map<MediaTrack*, std::vector<RawItemTake>> visibleByTrack;
    if (followTrackList) {
        if (visibleTakes.empty()) return doc;
        for (MediaItem_Take* tk : visibleTakes) {
            if (!tk) continue;
            MediaTrack* tr = GetMediaItemTake_Track ? GetMediaItemTake_Track(tk) : nullptr;
            MediaItem* item = GetMediaItemTake_Item ? GetMediaItemTake_Item(tk) : nullptr;
            if (!tr || !item) continue;
            const double pos = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_POSITION") : 0.0;
            visibleByTrack[tr].push_back(RawItemTake{item, tk, pos});
        }
        if (visibleByTrack.empty()) return doc;
    }

    for (int ti = 0; ti < trCount; ++ti) {
        MediaTrack* tr = GetTrack ? GetTrack(proj, ti) : nullptr;
        if (!tr) continue;

        auto visIt = visibleByTrack.end();
        if (followTrackList) {
            visIt = visibleByTrack.find(tr);
            if (visIt == visibleByTrack.end()) continue;
        }

        char nbuf[256] = {};
        if (GetSetMediaTrackInfo_String) {
            GetSetMediaTrackInfo_String(tr, "P_NAME", nbuf, false);
        }
        std::string trName = nbuf[0] ? std::string(nbuf) : ("Track " + std::to_string(ti + 1));
        if (IsChordOrLyricHelperTrack(tr, trName) || !IsScoreImportedTrack(tr)) continue;

        RawTrackRef ref;
        ref.tr = tr;
        ref.guid = TrackGuidStr(tr);
        ref.name = trName;
        if (GetTrackColor) {
            const int c = GetTrackColor(tr);
            if (c != 0) {
                const int r = c & 0xFF;
                const int g = (c >> 8) & 0xFF;
                const int b = (c >> 16) & 0xFF;
                ref.rgb = (static_cast<uint32_t>(r) << 16) | (static_cast<uint32_t>(g) << 8) | static_cast<uint32_t>(b);
            }
        }

        auto acceptTake = [&](MediaItem* item, MediaItem_Take* take, double pos) {
            if (!item || !take || !MIDI_CountEvts) return;
            int nc = 0, cc = 0, tc = 0;
            MIDI_CountEvts(take, &nc, &cc, &tc);
            if (nc <= 0) return;
            ref.itemTakes.push_back(RawItemTake{item, take, pos});
            if (GetMediaItemInfo_Value) {
                const double len = GetMediaItemInfo_Value(item, "D_LENGTH");
                if (pos + len > maxEndSec) maxEndSec = pos + len;
            }
        };

        if (followTrackList) {
            auto& list = visIt->second;
            std::sort(list.begin(), list.end(),
                      [](const RawItemTake& a, const RawItemTake& b) { return a.pos < b.pos; });
            for (const auto& entry : list) {
                acceptTake(entry.item, entry.take, entry.pos);
            }
        } else {
            const int ic = CountTrackMediaItems ? CountTrackMediaItems(tr) : 0;
            for (int ii = 0; ii < ic; ++ii) {
                MediaItem* item = GetTrackMediaItem ? GetTrackMediaItem(tr, ii) : nullptr;
                if (!item) continue;
                MediaItem_Take* take = GetActiveTake ? GetActiveTake(item) : nullptr;
                const double pos = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_POSITION") : 0.0;
                acceptTake(item, take, pos);
            }
        }

        if (!ref.itemTakes.empty()) {
            rawTracks.push_back(std::move(ref));
        }
    }

    if (rawTracks.empty()) return doc;
    if (maxEndSec < 2.0) maxEndSec = 8.0;

    // 2. 基于 REAPER 速度/拍号图构造精确小节时间轴（优先 TimeMap_GetMeasureInfo 以准确处理不完整小节与变速）
    int mIdx = 0;
    int curTick = 0;
    double curSec = 0.0;
    constexpr int kMaxMeasures = 2000;
    if (TimeMap_GetMeasureInfo && TimeMap2_QNToTime) {
        while (curSec < maxEndSec + 0.05 && mIdx < kMaxMeasures) {
            double qnStart = 0.0, qnEnd = 4.0, bpm = 120.0;
            int num = 4, den = 4;
            const double startSec = TimeMap_GetMeasureInfo(proj, mIdx, &qnStart, &qnEnd, &num, &den, &bpm);
            if (num <= 0) num = 4;
            if (den <= 0) den = 4;
            if (bpm <= 1.0) bpm = 120.0;
            if (mIdx == 0) doc.initialBpm = bpm;

            const double measureQn = (qnEnd > qnStart + 1e-4)
                                         ? (qnEnd - qnStart)
                                         : (static_cast<double>(num) * (4.0 / static_cast<double>(den)));
            double endSec = TimeMap2_QNToTime(proj, qnStart + measureQn);
            if (endSec <= startSec + 0.02) {
                endSec = startSec + measureQn * (60.0 / bpm);
            }
            const int measureTicks = (std::max)(kTPQ / 4, static_cast<int>(std::llround(measureQn * kTPQ)));

            LiveMeasure m;
            m.index = mIdx;
            m.startTick = curTick;
            m.endTick = curTick + measureTicks;
            m.startQn = qnStart;
            m.endQn = qnStart + measureQn;
            m.startSec = startSec;
            m.endSec = endSec;
            m.num = num;
            m.den = den;
            m.bpm = bpm;
            doc.measures.push_back(m);

            curTick = m.endTick;
            curSec = endSec;
            ++mIdx;
        }
    } else {
        double curQn = 0.0;
        while (curSec < maxEndSec + 0.05 && mIdx < kMaxMeasures) {
            int num = 4, den = 4;
            double bpm = 120.0;
            if (TimeMap_GetTimeSigAtTime) {
                TimeMap_GetTimeSigAtTime(proj, curSec + 0.001, &num, &den, &bpm);
            }
            if (num <= 0) num = 4;
            if (den <= 0) den = 4;
            if (bpm <= 1.0) bpm = 120.0;
            if (mIdx == 0) doc.initialBpm = bpm;

            const double measureQn = static_cast<double>(num) * (4.0 / static_cast<double>(den));
            const int measureTicks = (std::max)(kTPQ / 2, static_cast<int>(std::llround(measureQn * kTPQ)));
            double nextSec = curSec + measureQn * (60.0 / bpm);
            if (TimeMap2_timeToQN && TimeMap2_QNToTime) {
                const double q0 = TimeMap2_timeToQN(proj, curSec);
                const double s1 = TimeMap2_QNToTime(proj, q0 + measureQn);
                if (s1 > curSec + 0.05) nextSec = s1;
            }

            LiveMeasure m;
            m.index = mIdx;
            m.startTick = curTick;
            m.endTick = curTick + measureTicks;
            m.startQn = curQn;
            m.endQn = curQn + measureQn;
            m.startSec = curSec;
            m.endSec = nextSec;
            m.num = num;
            m.den = den;
            m.bpm = bpm;
            doc.measures.push_back(m);

            curTick = m.endTick;
            curQn = m.endQn;
            curSec = nextSec;
            ++mIdx;
        }
    }

    // 出版级 PDF 视图激活时仅需小节时间轴与轨道句柄（供播放头映射与双击跳转），跳过全部音符/CC/记号遍历
    if (timelineOnly) {
        doc.tracks.reserve(rawTracks.size());
        for (const auto& rt : rawTracks) {
            LiveTrackPart part;
            part.guid = rt.guid;
            part.trackPtr = rt.tr;
            part.firstItem = rt.itemTakes.front().item;
            part.items.reserve(rt.itemTakes.size());
            for (const auto& entry : rt.itemTakes) part.items.push_back(entry.item);
            part.name = rt.name;
            part.accentRgb = rt.rgb;
            part.hiddenByUser = (!followTrackList && hiddenGuids.count(rt.guid) > 0);
            doc.tracks.push_back(std::move(part));
        }
        return doc;
    }

    auto secToTick = [&](double s) -> int { return doc.SecToTick(s); };

    // 3. 确定调号（优先 KSIG，其次共享 HarmonyContext）
    bool hasKeyFromKsig = false;
    int ksigFifths = 0;
    std::vector<ScoreChordSymbol> notationChords;

    for (const auto& rt : rawTracks) {
        LiveTrackPart part;
        part.guid = rt.guid;
        part.trackPtr = rt.tr;
        part.firstItem = rt.itemTakes.front().item;
        part.items.reserve(rt.itemTakes.size());
        for (const auto& entry : rt.itemTakes) part.items.push_back(entry.item);
        part.name = rt.name;
        part.accentRgb = rt.rgb;
        part.hiddenByUser = (!followTrackList && hiddenGuids.count(rt.guid) > 0);
        if (NameSuggestsDrums(rt.name)) part.clef = "PERC";

        int minPitch = 127, maxPitch = 0;
        long long pitchSum = 0;

        for (const auto& entry : rt.itemTakes) {
            MediaItem* item = entry.item;
            MediaItem_Take* take = entry.take;
            if (!item || !take) continue;

            // 每个 Take 独立按原始 PPQ 建表，避免跨 Item 冲突与 secToTick 舍入边界失配
            std::unordered_map<int64_t, int> staffMap;
            std::unordered_map<int64_t, std::string> fingerMap;
            std::unordered_set<int64_t> graceSet;
            std::unordered_map<int64_t, std::string> lyricByPpq;

            ParseTakeNotationEvents(take, part, ksigFifths, hasKeyFromKsig,
                                    staffMap, fingerMap, graceSet, lyricByPpq, notationChords, secToTick);

            if (MIDI_CountEvts && MIDI_GetNote && MIDI_GetProjTimeFromPPQPos) {
                int nc = 0, cc = 0, tc = 0;
                MIDI_CountEvts(take, &nc, &cc, &tc);
                const double itemPos = GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_POSITION") : 0.0;
                const double itemEnd = itemPos + (GetMediaItemInfo_Value ? GetMediaItemInfo_Value(item, "D_LENGTH") : 1e6);

                auto lookupStaff = [&](int64_t b, int p) -> int {
                    for (int64_t d = 0; d <= 1; ++d) {
                        if (auto it = staffMap.find(MakePpqPitchKey(b + d, p)); it != staffMap.end()) return it->second;
                        if (d > 0) {
                            if (auto it = staffMap.find(MakePpqPitchKey(b - d, p)); it != staffMap.end()) return it->second;
                        }
                    }
                    return -1;
                };
                auto lookupFinger = [&](int64_t b, int p) -> std::string {
                    for (int64_t d = 0; d <= 1; ++d) {
                        if (auto it = fingerMap.find(MakePpqPitchKey(b + d, p)); it != fingerMap.end()) return it->second;
                        if (d > 0) {
                            if (auto it = fingerMap.find(MakePpqPitchKey(b - d, p)); it != fingerMap.end()) return it->second;
                        }
                    }
                    return {};
                };
                auto lookupGrace = [&](int64_t b, int p) -> bool {
                    return graceSet.count(MakePpqPitchKey(b, p)) > 0 ||
                           graceSet.count(MakePpqPitchKey(b - 1, p)) > 0 ||
                           graceSet.count(MakePpqPitchKey(b + 1, p)) > 0;
                };
                auto takeLyric = [&](int64_t b) -> std::string {
                    for (int64_t off : {int64_t{0}, int64_t{-1}, int64_t{1}}) {
                        if (auto it = lyricByPpq.find(b + off); it != lyricByPpq.end()) {
                            std::string out = std::move(it->second);
                            lyricByPpq.erase(it);
                            return out;
                        }
                    }
                    return {};
                };

                for (int ni = 0; ni < nc; ++ni) {
                    bool sel = false, muted = false;
                    double sp = 0.0, ep = 0.0;
                    int ch = 0, pitch = 60, vel = 80;
                    if (!MIDI_GetNote(take, ni, &sel, &muted, &sp, &ep, &ch, &pitch, &vel)) continue;
                    if (muted) continue;
                    const double sSec = MIDI_GetProjTimeFromPPQPos(take, sp);
                    const double eSec = (std::max)(sSec + 0.03, MIDI_GetProjTimeFromPPQPos(take, ep));
                    if (sSec < itemPos - 0.01 || sSec > itemEnd + 0.01) continue;

                    int sTick = 0;
                    int eTick = 0;
                    int noteMeasure = 0;
                    if (MIDI_GetProjQNFromPPQPos) {
                        const double sQn = MIDI_GetProjQNFromPPQPos(take, sp);
                        const double eQn = MIDI_GetProjQNFromPPQPos(take, ep);
                        sTick = doc.QnToTick(sQn);
                        eTick = (std::max)(sTick + kTPQ / 16, doc.QnToTick(eQn));
                        noteMeasure = doc.FindMeasureAtQn(sQn);
                    } else {
                        sTick = secToTick(sSec);
                        eTick = (std::max)(sTick + kTPQ / 16, secToTick(eSec));
                        noteMeasure = doc.FindMeasureAtSec(sSec);
                    }
                    const int64_t bucket = PpqBucket(sp);

                    LiveStaffNote ln;
                    ln.onsetTick = sTick;
                    ln.durTick = eTick - sTick;
                    ln.onsetSec = sSec;
                    ln.endSec = eSec;
                    ln.midi = std::clamp(pitch, 0, 127);
                    ln.velocity = std::clamp(vel, 1, 127);
                    ln.measureIndex = noteMeasure;
                    ln.staff = lookupStaff(bucket, ln.midi);
                    ln.finger = lookupFinger(bucket, ln.midi);
                    ln.isGrace = lookupGrace(bucket, ln.midi);
                    ln.lyric = takeLyric(bucket);

                    minPitch = (std::min)(minPitch, ln.midi);
                    maxPitch = (std::max)(maxPitch, ln.midi);
                    pitchSum += ln.midi;
                    part.notes.push_back(std::move(ln));
                }

                // 读取 CC64 延音踏板
                if (MIDI_GetCC && cc > 0) {
                    int pedStart = -1;
                    for (int ci = 0; ci < cc; ++ci) {
                        bool sel = false, muted = false;
                        double ppq = 0.0;
                        int chanmsg = 0, ch = 0, msg2 = 0, msg3 = 0;
                        if (!MIDI_GetCC(take, ci, &sel, &muted, &ppq, &chanmsg, &ch, &msg2, &msg3)) continue;
                        if (muted || (chanmsg & 0xF0) != 0xB0 || msg2 != 64) continue;
                        const int tk = MIDI_GetProjQNFromPPQPos
                                           ? doc.QnToTick(MIDI_GetProjQNFromPPQPos(take, ppq))
                                           : secToTick(MIDI_GetProjTimeFromPPQPos(take, ppq));
                        if (msg3 >= 64) {
                            if (pedStart < 0) pedStart = tk;
                        } else if (pedStart >= 0) {
                            if (tk > pedStart + kTPQ / 8) part.pedals.emplace_back(pedStart, tk);
                            pedStart = -1;
                        }
                    }
                }
            }
        }

        if (part.notes.empty()) continue;

        // 自动判定谱号与钢琴大谱表分谱
        const double avgPitch = static_cast<double>(pitchSum) / static_cast<double>(part.notes.size());
        if (!part.isGrandStaff && part.clef != "PERC") {
            if (NameSuggestsPiano(part.name) && minPitch < 55 && maxPitch > 64) {
                part.isGrandStaff = true;
                part.clef = "G";
            } else if (part.clef == "G" && NameSuggestsMelodyOrVocal(part.name) && avgPitch < 60.0 && maxPitch < 76) {
                // 男声/吉他等低八度旋律轨使用 G8vb 高音谱号，避免音符落到下加 3-4 线
                part.clef = "G8vb";
            } else if (part.clef == "G" && avgPitch < 54.0 && maxPitch < 68) {
                part.clef = "F";
            }
        }
        for (auto& ln : part.notes) {
            if (ln.staff < 0) {
                ln.staff = (part.isGrandStaff && ln.midi < 60) ? 1 : 0;
            }
        }
        std::sort(part.notes.begin(), part.notes.end(), [](const LiveStaffNote& a, const LiveStaffNote& b) {
            if (a.onsetTick != b.onsetTick) return a.onsetTick < b.onsetTick;
            return a.midi < b.midi;
        });

        // 融合共享 ArticulationContext（表达映射演奏法自动同步到对应乐器谱表上方）
        const auto sharedArts = ArticulationContext::TrackArticulations(part.guid);
        if (!sharedArts.empty()) {
            std::string prevLbl;
            for (const auto& a : sharedArts) {
                const std::string& lbl = a.shortName.empty() ? a.name : a.shortName;
                if (lbl.empty() || lbl == prevLbl) continue;
                prevLbl = lbl;
                part.articulations.emplace_back(secToTick(a.startSec), lbl);
            }
        }
        doc.tracks.push_back(std::move(part));
    }

    if (hasKeyFromKsig) {
        doc.keyFifths = ksigFifths;
    } else {
        const HarmonySnapshot hs = HarmonyContext::Snapshot();
        doc.keyFifths = ScaleToKeyFifths(hs.keyRoot, hs.scaleId);
    }

    // 4. 融合共享 HarmonyContext 的和弦轨时间线（修改和弦轨实时反映在总谱顶部！）
    const auto sharedChords = HarmonyContext::ChordTimeline();
    if (!sharedChords.empty()) {
        for (const auto& c : sharedChords) {
            if (c.label.empty()) continue;
            doc.chords.push_back(ScoreChordSymbol{
                doc.FindMeasureAtSec(c.startSec),
                secToTick(c.startSec),
                c.startSec,
                c.label,
            });
        }
    } else {
        for (auto& c : notationChords) {
            c.measureIndex = doc.FindMeasureAtSec(c.sec);
        }
        doc.chords = std::move(notationChords);
    }
    // 消除重复导入导致的同位置/同小节连续重复和弦叠印（如 Cm Cm Cm）
    if (!doc.chords.empty()) {
        std::sort(doc.chords.begin(), doc.chords.end(),
                  [](const ScoreChordSymbol& a, const ScoreChordSymbol& b) { return a.tick < b.tick; });
        std::vector<ScoreChordSymbol> dedup;
        dedup.reserve(doc.chords.size());
        for (auto& c : doc.chords) {
            if (!dedup.empty()) {
                const auto& prev = dedup.back();
                if (std::abs(c.tick - prev.tick) <= kTPQ / 8) continue;
                if (c.measureIndex == prev.measureIndex && c.symbol == prev.symbol) continue;
            }
            dedup.push_back(std::move(c));
        }
        doc.chords = std::move(dedup);
    }

    // 5. 读取共享 ProjectContext 缓存的段落标记（避免重复枚举）
    for (const auto& mk : ProjectContext::Markers()) {
        if (!mk.name.empty()) {
            doc.markers.push_back(ScoreMarker{doc.FindMeasureAtSec(mk.startSec), secToTick(mk.startSec), mk.startSec, mk.name});
        }
    }

    return doc;
}

MusicXmlExportDoc ConvertSnapshotToMusicXmlDoc(const LiveScoreSnapshot& doc, const VerticalScorePrefs& prefs) {
    MusicXmlExportDoc out;
    out.title = doc.title;
    out.keyFifths = doc.keyFifths;
    out.initialBpm = doc.initialBpm;
    out.tpq = kTPQ;
    out.measures.reserve(doc.measures.size());
    for (const auto& m : doc.measures) {
        out.measures.push_back(MusicXmlExportMeasure{
            m.index, m.startTick, m.endTick, m.num, m.den, m.bpm
        });
    }
    bool anyVisible = false;
    for (const auto& t : doc.tracks) {
        if (!t.hiddenByUser) { anyVisible = true; break; }
    }
    for (const auto& t : doc.tracks) {
        if (anyVisible && t.hiddenByUser) continue;
        MusicXmlExportTrack et;
        et.name = t.name;
        et.clef = t.clef;
        et.isGrandStaff = t.isGrandStaff;
        if (prefs.showDynamics) et.dynamics = t.dynamics;
        et.articulations = t.articulations;
        if (prefs.showPedals) et.pedals = t.pedals;
        et.notes.reserve(t.notes.size());
        for (const auto& n : t.notes) {
            et.notes.push_back(MusicXmlExportNote{
                n.onsetTick, n.durTick, n.midi, n.staff, n.measureIndex,
                n.velocity, prefs.showLyrics ? n.lyric : std::string(), n.finger, n.isGrace
            });
        }
        out.tracks.push_back(std::move(et));
    }
    if (prefs.showChords) out.chords = doc.chords;
    out.markers = doc.markers;
    return out;
}

// ============================================================================
// Direct2D + DirectWrite 多轨垂直总谱渲染器（Dorico / forScore 风格）
// ============================================================================
class VerticalScoreRenderer {
public:
    VerticalScoreRenderer() = default;
    ~VerticalScoreRenderer() { Shutdown(); }

    bool Initialize(HWND hwnd) {
        hwnd_ = hwnd;
        dpiScale_ = NativeUi::GetDpiScale(hwnd);
        if (dpiScale_ < 0.75 || dpiScale_ > 4.0) dpiScale_ = 1.0;

        d2dMod_ = LoadLibraryW(L"d2d1.dll");
        dwriteMod_ = LoadLibraryW(L"dwrite.dll");
        if (!d2dMod_ || !dwriteMod_) {
            Shutdown();
            return false;
        }

        auto d2dCreate = reinterpret_cast<D2D1CreateFactoryFn>(GetProcAddress(d2dMod_, "D2D1CreateFactory"));
        auto dwCreate = reinterpret_cast<DWriteCreateFactoryFn>(GetProcAddress(dwriteMod_, "DWriteCreateFactory"));
        if (!d2dCreate || !dwCreate) {
            Shutdown();
            return false;
        }

        if (FAILED(d2dCreate(D2D1_FACTORY_TYPE_SINGLE_THREADED, __uuidof(ID2D1Factory), nullptr,
                             reinterpret_cast<void**>(&d2dFactory_)))) {
            Shutdown();
            return false;
        }
        if (FAILED(dwCreate(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                            reinterpret_cast<IUnknown**>(&dwriteFactory_)))) {
            Shutdown();
            return false;
        }
        DetectSmuflFont();
        pdfRenderer_.Initialize();
        if (!EnsureDeviceResources()) {
            Shutdown();
            return false;
        }
        return true;
    }

    void Shutdown() {
        pdfRenderer_.Shutdown();
        ClearBuckets();
        ClearGlyphLayouts();
        SafeRelease(emptyLayout_);
        for (auto& [_, fmt] : fmtCache_) SafeRelease(fmt);
        fmtCache_.clear();
        DiscardDeviceResources();
        SafeRelease(textRenderParams_);
        SafeRelease(dwriteFactory_);
        SafeRelease(d2dFactory_);
        if (dwriteMod_) { FreeLibrary(dwriteMod_); dwriteMod_ = nullptr; }
        if (d2dMod_) { FreeLibrary(d2dMod_); d2dMod_ = nullptr; }
        hwnd_ = nullptr;
    }

    void SetPdfPageReadyCallback(std::function<void()> cb) {
        pdfRenderer_.SetPageReadyCallback(std::move(cb));
    }

    void LoadPdfScoreAsync(const std::wstring& pdfPath,
                           MuseScorePositionMap posMap,
                           std::function<void(bool)> onLoaded = nullptr) {
        const bool dark = (prefs_.theme == VerticalScoreTheme::DarkStudio);
        pdfRenderer_.LoadDocumentAsync(pdfPath, std::move(posMap), dark, std::move(onLoaded));
    }

    bool CommitPendingPdfLoad() {
        if (!pdfRenderer_.CommitPendingDocumentLoad()) return false;
        SyncPdfViewport(false);
        SyncPdfPlayheadAndLoop();
        return true;
    }

    bool LoadPdfScore(const std::wstring& pdfPath, MuseScorePositionMap posMap) {
        if (!pdfRenderer_.LoadDocument(pdfPath, std::move(posMap))) return false;
        SyncPdfViewport(false);
        SyncPdfPlayheadAndLoop();
        return true;
    }

    void UnloadPdfScore() noexcept {
        pdfRenderer_.UnloadDocument();
    }

    bool HasPdfScore() const noexcept { return pdfRenderer_.HasDocument(); }
    bool IsPdfBackendAvailable() const noexcept { return pdfRenderer_.IsBackendAvailable(); }
    bool IsPdfActive() const noexcept {
        return prefs_.renderEngine == ScoreRenderEngine::MuseScorePdf && pdfRenderer_.HasDocument();
    }
    bool NeedsDeferredPdfCrispRedraw() const noexcept {
        return IsPdfActive() && pdfRenderer_.NeedsDeferredCrispRedraw();
    }
    void MarkPdfZoomSettled() noexcept {
        pdfRenderer_.MarkZoomSettled();
    }
    void UpdatePdfZoomInteractive(const VerticalScorePrefs& prefs) {
        prefs_.zoom = prefs.zoom;
        prefs_.layout = prefs.layout;
        prefs_.renderEngine = prefs.renderEngine;
        SyncPdfViewport(true);
        SyncPdfPlayheadAndLoop();
    }

    bool UpdateDpiScale() {
        if (!hwnd_ || !IsWindow(hwnd_)) return false;
        const double nextDpi = NativeUi::GetDpiScale(hwnd_);
        if (nextDpi >= 0.75 && nextDpi <= 4.0 && std::abs(nextDpi - dpiScale_) > 0.01) {
            dpiScale_ = nextDpi;
            ClearGlyphLayouts();
            SafeRelease(emptyLayout_);
            if (IsPdfActive()) {
                builtinLayoutDirty_ = true;
            } else if (doc_ && !doc_->Empty()) {
                RebuildLayout();
                builtinLayoutDirty_ = false;
            }
            SyncPdfViewport(false);
            SyncPdfPlayheadAndLoop();
            return true;
        }
        return false;
    }

    void Resize(int w, int h) {
        if (w <= 0 || h <= 0) return;
        const bool dpiChanged = UpdateDpiScale();
        viewW_ = static_cast<float>(w);
        viewH_ = static_cast<float>(h);
        if (rt_) {
            D2D1_SIZE_U sz = D2D1::SizeU(static_cast<UINT32>(w), static_cast<UINT32>(h));
            if (FAILED(rt_->Resize(sz))) {
                DiscardDeviceResources();
            } else {
                rt_->SetDpi(96.0f, 96.0f);
            }
        }
        const double nextPageLogicW = ComputePageLogicW(viewW_, dpiScale_, prefs_);
        const bool pageWidthChanged = std::abs(nextPageLogicW - lastPageLogicW_) > 2.0;
        if (pageWidthChanged || dpiChanged) {
            if (IsPdfActive()) {
                builtinLayoutDirty_ = true;
            } else if (doc_ && !doc_->Empty()) {
                RebuildLayout();
                builtinLayoutDirty_ = false;
            }
        }
        SyncPdfViewport(false);
        SyncPdfPlayheadAndLoop();
    }

    void SetData(const LiveScoreSnapshot* doc, const VerticalScorePrefs& prefs) {
        doc_ = doc;
        prefs_ = prefs;
        if (IsPdfActive()) {
            builtinLayoutDirty_ = true;
        } else {
            RebuildLayout();
            builtinLayoutDirty_ = false;
        }
        SyncPdfViewport(false);
        SyncPdfPlayheadAndLoop();
    }

    void UpdateVisualPrefs(const VerticalScorePrefs& prefs) noexcept {
        prefs_.theme = prefs.theme;
        prefs_.followPlayback = prefs.followPlayback;
        prefs_.renderEngine = prefs.renderEngine;
    }

    void SetScroll(float sx, float sy) noexcept {
        scrollX_ = sx;
        scrollY_ = sy;
        pdfRenderer_.SetScroll(sx, sy);
    }

    void SetScrollbarState(bool hovered, bool dragging) noexcept {
        scrollHovered_ = hovered;
        scrollDragging_ = dragging;
    }

    struct ScrollbarMetrics {
        bool visible = false;
        D2D1_RECT_F track{};
        D2D1_RECT_F thumb{};
        float maxScrollY = 0.0f;
    };

    ScrollbarMetrics ComputeScrollbar() const noexcept {
        ScrollbarMetrics sm;
        const float activeDocH = DocHeight();
        const float maxY = activeDocH - viewH_;
        if (maxY <= 2.0f || viewW_ < 80.0f || viewH_ < 60.0f) return sm;
        sm.visible = true;
        sm.maxScrollY = maxY;
        const float dpi = static_cast<float>(dpiScale_);
        const float margin = 4.0f * dpi;
        const float barW = (scrollHovered_ || scrollDragging_) ? (10.0f * dpi) : (7.0f * dpi);
        const float top = 8.0f * dpi;
        const float bot = viewH_ - 8.0f * dpi;
        const float trackH = (std::max)(24.0f * dpi, bot - top);
        const float thumbH = std::clamp(trackH * (viewH_ / (std::max)(viewH_, activeDocH)), 28.0f * dpi, trackH);
        const float ratio = std::clamp(scrollY_ / maxY, 0.0f, 1.0f);
        const float thumbTop = top + ratio * (trackH - thumbH);

        sm.track = D2D1::RectF(viewW_ - margin - barW - 4.0f * dpi, top, viewW_ - margin + 2.0f * dpi, bot);
        sm.thumb = D2D1::RectF(viewW_ - margin - barW, thumbTop, viewW_ - margin, thumbTop + thumbH);
        return sm;
    }

    float DpiScale() const noexcept { return static_cast<float>(dpiScale_); }

    void UpdatePlayhead(double posSec, bool playing) noexcept {
        playPosSec_ = posSec;
        isPlaying_ = playing;
        if (!doc_ || doc_->Empty()) {
            playheadValid_ = false;
            pdfRenderer_.ClearPlayhead();
            return;
        }
        const int mi = doc_->FindMeasureAtSec(posSec);
        curMeasure_ = mi;
        curTick_ = doc_->SecToTick(posSec);
        const auto& m = doc_->measures[static_cast<size_t>(mi)];
        const int tk = std::clamp(curTick_, m.startTick, m.endTick);
        if (pdfRenderer_.HasDocument()) {
            const double span = static_cast<double>((std::max)(1, m.endTick - m.startTick));
            const double relU = std::clamp(static_cast<double>(tk - m.startTick) / span, 0.0, 1.0);
            pdfRenderer_.UpdatePlayhead(mi, relU, playing);
        }
        auto it = measureBoxes_.find(mi);
        if (it == measureBoxes_.end()) {
            playheadValid_ = false;
            return;
        }
        const auto& mb = it->second;
        playheadX_ = mb.TickToX(tk);
        playheadTop_ = mb.sysTop;
        playheadBot_ = mb.sysBottom;
        playheadValid_ = true;
    }

    void SetLoopRange(double startSec, double endSec) noexcept {
        loopStartSec_ = startSec;
        loopEndSec_ = endSec;
        SyncPdfPlayheadAndLoop();
    }

    float DocWidth() const noexcept { return IsPdfActive() ? pdfRenderer_.DocWidth() : docW_; }
    float DocHeight() const noexcept { return IsPdfActive() ? pdfRenderer_.DocHeight() : docH_; }
    int CurrentMeasure() const noexcept { return IsPdfActive() ? pdfRenderer_.CurrentMeasure() : curMeasure_; }
    uint64_t LayoutVersion() const noexcept {
        return IsPdfActive() ? (0x8000000000000000ULL | pdfRenderer_.LayoutVersion()) : layoutVersion_;
    }

    bool ComputeAutoScrollTarget(int measureIndex, float viewH, float baseScrollY, float& outTargetY) const noexcept {
        if (IsPdfActive()) {
            return pdfRenderer_.ComputeAutoScrollTarget(measureIndex, viewH, baseScrollY, outTargetY);
        }
        outTargetY = baseScrollY;
        if (viewH <= 1.0f || docH_ <= viewH + 1.0f) return false;
        auto it = measureBoxes_.find(measureIndex);
        if (it == measureBoxes_.end()) return false;
        const auto& mb = it->second;
        const float dpi = static_cast<float>(dpiScale_);
        const float maxScrollY = (std::max)(0.0f, docH_ - viewH);

        float curTop = mb.sysTop;
        float curBot = mb.sysBottom;
        float lookaheadBot = curBot;
        bool hasNextSys = false;
        const int sysIdx = mb.sysIndex;
        if (sysIdx >= 0 && sysIdx < static_cast<int>(systems_.size())) {
            const auto& curSys = systems_[static_cast<size_t>(sysIdx)];
            curTop = curSys.contentTop;
            curBot = curSys.contentBottom;
            if (sysIdx + 1 < static_cast<int>(systems_.size())) {
                hasNextSys = true;
                lookaheadBot = systems_[static_cast<size_t>(sysIdx + 1)].contentBottom;
            } else {
                lookaheadBot = curBot;
            }
        }

        const float topPad = std::clamp(viewH * 0.035f, 10.0f * dpi, 24.0f * dpi);
        const float botPad = std::clamp(viewH * 0.04f, 12.0f * dpi, 28.0f * dpi);
        const float visTop = baseScrollY + topPad;
        const float visBot = baseScrollY + viewH - botPad;

        // 当前行被顶/底裁切，或下一谱行尚未完整露出时立即提前滚动，保证视奏余量
        const bool curOutTop = (curTop < visTop - 1.0f);
        const bool curOutBot = (curBot > visBot + 1.0f);
        const bool nextOutBot = hasNextSys && (lookaheadBot > visBot + 1.0f);
        if (!curOutTop && !curOutBot && !nextOutBot) {
            return false;
        }

        float desiredY = curTop - topPad;
        if (sysIdx == 0 && lookaheadBot <= viewH - botPad) {
            desiredY = 0.0f;
        } else if (prefs_.layout == VerticalScoreLayout::PagedDorico) {
            // 分页模式下仅当对齐页顶即可同时容纳当前行与下一行时保留完整页眉
            for (const auto& pg : pages_) {
                if (curTop >= pg.top - 4.0f * dpi && curTop <= pg.bottom + 4.0f * dpi) {
                    const float pageAlignedY = (std::max)(0.0f, pg.top - 12.0f * dpi);
                    if (curTop >= pageAlignedY + topPad && lookaheadBot <= pageAlignedY + viewH - botPad) {
                        desiredY = pageAlignedY;
                    }
                    break;
                }
            }
        }

        desiredY = std::clamp(desiredY, 0.0f, maxScrollY);
        if (std::abs(desiredY - baseScrollY) <= 1.5f) {
            return false;
        }
        outTargetY = desiredY;
        return true;
    }

    struct HitInfo {
        bool hit = false;
        int measureIndex = -1;
        double sec = 0.0;
        MediaTrack* trackPtr = nullptr;
        MediaItem* firstItem = nullptr;
    };

    HitInfo HitTest(float clientX, float clientY) const noexcept {
        HitInfo out;
        if (!doc_ || doc_->Empty()) return out;
        if (IsPdfActive()) {
            const PdfHitResult ph = pdfRenderer_.HitTest(clientX, clientY);
            if (!ph.hit) return out;
            const int mi = std::clamp(ph.measureIndex, 0, static_cast<int>(doc_->measures.size()) - 1);
            const auto& m = doc_->measures[static_cast<size_t>(mi)];
            out.hit = true;
            out.measureIndex = mi;
            out.sec = m.startSec + std::clamp(ph.relU, 0.0, 1.0) * (m.endSec - m.startSec);
            for (const auto& t : doc_->tracks) {
                if (!t.hiddenByUser) {
                    out.trackPtr = t.trackPtr;
                    out.firstItem = t.firstItem;
                    break;
                }
            }
            if (!out.trackPtr && !doc_->tracks.empty()) {
                out.trackPtr = doc_->tracks.front().trackPtr;
                out.firstItem = doc_->tracks.front().firstItem;
            }
            return out;
        }
        const float docX = clientX - centerOffsetX_ + scrollX_;
        const float docY = clientY + scrollY_;

        const float padY = 16.0f * static_cast<float>(dpiScale_);
        const float padX = 4.0f * static_cast<float>(dpiScale_);
        const float bandPad = 12.0f * static_cast<float>(dpiScale_);
        for (const auto& [mi, mb] : measureBoxes_) {
            if (docY >= mb.sysTop - padY && docY <= mb.sysBottom + padY &&
                docX >= mb.left - padX && docX <= mb.right + padX) {
                out.hit = true;
                out.measureIndex = mi;
                const auto& m = doc_->measures[static_cast<size_t>(mi)];
                const int hitTk = mb.XToTick(docX);
                const double tSpan = static_cast<double>((std::max)(1, m.endTick - m.startTick));
                const double u = std::clamp(static_cast<double>(hitTk - m.startTick) / tSpan, 0.0, 1.0);
                out.sec = m.startSec + u * (m.endSec - m.startSec);
                // 识别双击或点击落在哪条乐器谱表上
                for (const auto& st : mb.staffBands) {
                    if (docY >= st.top - bandPad && docY <= st.bottom + bandPad) {
                        out.trackPtr = st.trackPtr;
                        out.firstItem = st.firstItem;
                        break;
                    }
                }
                return out;
            }
        }
        return out;
    }

    bool Render() {
        if (!EnsureDeviceResources() || !rt_ || !brush_) return false;

        const Palette pal = GetPalette();
        const float sc = static_cast<float>(scale_);
        const float dpi = static_cast<float>(dpiScale_);
        const bool showBusyBar = (prefs_.renderEngine == ScoreRenderEngine::MuseScorePdf && MuseScoreBackend::IsRendering());

        rt_->BeginDraw();
        rt_->SetTransform(MakeIdentity());
        rt_->Clear(pal.deskBg);

        // 若后台异步加载的 PDF 已就绪，先原位提交以消除额外一帧等待
        CommitPendingPdfLoad();

        // 出版级 MuseScore PDF 视图路径（像素级还原 + mpos/spos 精准播放头与交互）
        if (IsPdfActive()) {
            const bool dark = (prefs_.theme == VerticalScoreTheme::DarkStudio);
            PdfRenderColors pc{};
            pc.deskBg = pal.deskBg;
            pc.paperBg = pal.paperBg;
            pc.paperBorder = pal.paperBorder;
            pc.shadowOuter = pal.shadowOuter;
            pc.shadowInner = pal.shadowInner;
            pc.activeMeasureWash = pal.activeMeasureWash;
            pc.loopFill = pal.loopFill;
            pc.playheadActive = pal.playheadActive;
            pc.playheadIdle = pal.playheadIdle;
            pc.accentProgress = dark ? Rgba(96, 178, 255, 225) : Rgba(36, 118, 228, 220);

            pdfRenderer_.Render(rt_, brush_, pc, dark, showBusyBar);

            rt_->SetTransform(MakeIdentity());
            const ScrollbarMetrics sb = ComputeScrollbar();
            if (sb.visible) {
                const float radius = (sb.thumb.right - sb.thumb.left) * 0.5f;
                if (scrollHovered_ || scrollDragging_) {
                    brush_->SetColor(pal.scrollTrack);
                    rt_->FillRoundedRectangle(D2D1::RoundedRect(sb.track, radius, radius), brush_);
                }
                brush_->SetColor((scrollHovered_ || scrollDragging_) ? pal.scrollThumbHover : pal.scrollThumb);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(sb.thumb, radius, radius), brush_);
            }
            if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
                DiscardDeviceResources();
            }
            return true;
        }

        if (builtinLayoutDirty_ && doc_ && !doc_->Empty()) {
            RebuildLayout();
            builtinLayoutDirty_ = false;
        }

        centerOffsetX_ = (viewW_ > docW_) ? std::floor((viewW_ - docW_) * 0.5f) : 0.0f;

        if (!doc_ || doc_->Empty()) {
            DrawEmptyCanvas(pal);
            if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
            return true;
        }

        const float visTop = scrollY_ - 80.0f * dpi;
        const float visBot = scrollY_ + viewH_ + 80.0f * dpi;

        // 平移量对齐整数像素，避免小字号文本与 1px 五线谱线发生亚像素发虚
        const float tx = std::round(centerOffsetX_ - scrollX_);
        const float ty = std::round(-scrollY_);
        rt_->SetTransform(MakeTranslation(tx, ty));
        rt_->SetTextAntialiasMode(PreferredTextAaMode());

        // 1. 绘制纸张背景与立体投影（Dorico / forScore 风格）
        for (const auto& pg : pages_) {
            if (pg.bottom < visTop || pg.top > visBot) continue;
            // 柔和双层阴影
            brush_->SetColor(pal.shadowOuter);
            rt_->FillRectangle(D2D1::RectF(pg.left + 4.0f * dpi, pg.top + 6.0f * dpi, pg.right + 6.0f * dpi, pg.bottom + 8.0f * dpi), brush_);
            brush_->SetColor(pal.shadowInner);
            rt_->FillRectangle(D2D1::RectF(pg.left + 1.0f * dpi, pg.top + 2.0f * dpi, pg.right + 2.5f * dpi, pg.bottom + 3.5f * dpi), brush_);
            // 纸面
            brush_->SetColor(pal.paperBg);
            rt_->FillRectangle(D2D1::RectF(pg.left, pg.top, pg.right, pg.bottom), brush_);
            brush_->SetColor(pal.paperBorder);
            rt_->DrawRectangle(D2D1::RectF(pg.left, pg.top, pg.right, pg.bottom), brush_, (std::max)(1.0f, dpi));

            // 预编译页眉 / 页码布局（零逐帧 DirectWrite 重排）
            if (pg.pageNum == 1 && titleLayout_) {
                brush_->SetColor(pal.ink);
                rt_->DrawTextLayout(
                    D2D1::Point2F(std::round(pg.left + 20.0f * sc), std::round(pg.top + 14.0f * sc)),
                    titleLayout_, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
            }
            if (prefs_.layout == VerticalScoreLayout::PagedDorico && pg.numLayout) {
                brush_->SetColor(pal.muted);
                rt_->DrawTextLayout(
                    D2D1::Point2F(std::round(pg.left), std::round(pg.top + 12.0f * sc)),
                    pg.numLayout, brush_, D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }

        // 2. 绘制循环选区底色
        if (loopEndSec_ > loopStartSec_ + 0.05) {
            brush_->SetColor(pal.loopFill);
            for (const auto& [mi, mb] : measureBoxes_) {
                if (mb.sysBottom < visTop || mb.sysTop > visBot) continue;
                const auto& m = doc_->measures[static_cast<size_t>(mi)];
                if (m.endSec <= loopStartSec_ || m.startSec >= loopEndSec_) continue;
                const double span = (std::max)(1e-6, m.endSec - m.startSec);
                const int mTicks = (std::max)(1, m.endTick - m.startTick);
                const int t1 = m.startTick + static_cast<int>(std::llround(std::clamp((loopStartSec_ - m.startSec) / span, 0.0, 1.0) * mTicks));
                const int t2 = m.startTick + static_cast<int>(std::llround(std::clamp((loopEndSec_ - m.startSec) / span, 0.0, 1.0) * mTicks));
                const float x1 = mb.TickToX(t1);
                const float x2 = mb.TickToX(t2);
                rt_->FillRectangle(D2D1::RectF(x1, mb.sysTop - 6.0f * sc, x2, mb.sysBottom + 6.0f * sc), brush_);
            }
        }

        // 3. 绘制当前活动小节淡高亮
        if (playheadValid_) {
            if (auto it = measureBoxes_.find(curMeasure_); it != measureBoxes_.end()) {
                const auto& mb = it->second;
                if (mb.sysBottom >= visTop && mb.sysTop <= visBot) {
                    brush_->SetColor(pal.activeMeasureWash);
                    rt_->FillRectangle(D2D1::RectF(mb.left, mb.sysTop - 8.0f * sc, mb.right, mb.sysBottom + 8.0f * sc), brush_);
                }
            }
        }

        // 4. 视口裁切绘制各个总谱系统（SystemBucket）
        for (const auto& sys : systems_) {
            if (sys.maxY < visTop || sys.minY > visBot) continue;
            DrawSystem(sys, pal);
        }

        // 5. 播放指针
        if (playheadValid_ && playheadBot_ >= visTop && playheadTop_ <= visBot) {
            brush_->SetColor(isPlaying_ ? pal.playheadActive : pal.playheadIdle);
            const float halfW = (std::max)(1.4f, 1.4f * dpi);
            rt_->FillRectangle(
                D2D1::RectF(playheadX_ - halfW, playheadTop_ - 10.0f * sc, playheadX_ + halfW, playheadBot_ + 10.0f * sc),
                brush_);
        }

        // 6. 后台出版级重排时的顶部 2.5px 极简进度条 & 右侧自绘滚动条（物理像素空间）
        rt_->SetTransform(MakeIdentity());
        if (showBusyBar) {
            const ULONGLONG t = GetTickCount64();
            const float barW = (std::max)(80.0f * dpi, viewW_ * 0.24f);
            const float phase = static_cast<float>(t % 1200ULL) / 1200.0f;
            const float x = -barW + phase * (viewW_ + barW);
            brush_->SetColor(prefs_.theme == VerticalScoreTheme::DarkStudio ? Rgba(96, 178, 255, 225) : Rgba(36, 118, 228, 220));
            rt_->FillRectangle(D2D1::RectF(x, 0.0f, x + barW, (std::max)(2.5f, 2.5f * dpi)), brush_);
        }
        const ScrollbarMetrics sb = ComputeScrollbar();
        if (sb.visible) {
            const float radius = (sb.thumb.right - sb.thumb.left) * 0.5f;
            if (scrollHovered_ || scrollDragging_) {
                brush_->SetColor(pal.scrollTrack);
                rt_->FillRoundedRectangle(D2D1::RoundedRect(sb.track, radius, radius), brush_);
            }
            brush_->SetColor((scrollHovered_ || scrollDragging_) ? pal.scrollThumbHover : pal.scrollThumb);
            rt_->FillRoundedRectangle(D2D1::RoundedRect(sb.thumb, radius, radius), brush_);
        }

        if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) {
            DiscardDeviceResources();
        }
        return true;
    }

private:
    struct Palette {
        D2D1_COLOR_F deskBg;
        D2D1_COLOR_F paperBg;
        D2D1_COLOR_F paperBorder;
        D2D1_COLOR_F shadowOuter;
        D2D1_COLOR_F shadowInner;
        D2D1_COLOR_F staffLine;
        D2D1_COLOR_F barline;
        D2D1_COLOR_F ink;
        D2D1_COLOR_F muted;
        D2D1_COLOR_F chordInk;
        D2D1_COLOR_F lyricInk;
        D2D1_COLOR_F soundingNote;
        D2D1_COLOR_F activeMeasureWash;
        D2D1_COLOR_F loopFill;
        D2D1_COLOR_F playheadActive;
        D2D1_COLOR_F playheadIdle;
        D2D1_COLOR_F scrollTrack;
        D2D1_COLOR_F scrollThumb;
        D2D1_COLOR_F scrollThumbHover;
    };

    struct PageRect {
        int pageNum = 1;
        float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f;
        IDWriteTextLayout* numLayout = nullptr;
    };
    struct StaffBand {
        float top = 0.0f, bottom = 0.0f;
        MediaTrack* trackPtr = nullptr;
        MediaItem* firstItem = nullptr;
    };
    struct MeasureBox {
        float left = 0.0f;
        float noteLeft = 0.0f;
        float right = 0.0f;
        float sysTop = 0.0f;
        float sysBottom = 0.0f;
        int sysIndex = -1;
        int startTick = 0;
        int endTick = kTPQ * 4;
        std::vector<std::pair<int, float>> tickAnchors;
        std::vector<StaffBand> staffBands;

        float TickToX(int tick) const noexcept {
            if (tickAnchors.size() >= 2) {
                if (tick <= tickAnchors.front().first) return tickAnchors.front().second;
                if (tick >= tickAnchors.back().first) return tickAnchors.back().second;
                auto it = std::lower_bound(
                    tickAnchors.begin(), tickAnchors.end(), tick,
                    [](const std::pair<int, float>& a, int t) { return a.first < t; });
                if (it != tickAnchors.end() && it->first == tick) return it->second;
                if (it != tickAnchors.begin() && it != tickAnchors.end()) {
                    const auto& p0 = *(it - 1);
                    const auto& p1 = *it;
                    const float dt = static_cast<float>((std::max)(1, p1.first - p0.first));
                    const float u = static_cast<float>(tick - p0.first) / dt;
                    return p0.second + (p1.second - p0.second) * u;
                }
            }
            const float dt = static_cast<float>((std::max)(1, endTick - startTick));
            const float u = std::clamp(static_cast<float>(tick - startTick) / dt, 0.0f, 1.0f);
            return noteLeft + u * (right - noteLeft);
        }

        int XToTick(float docX) const noexcept {
            if (tickAnchors.size() >= 2) {
                if (docX <= tickAnchors.front().second) return tickAnchors.front().first;
                if (docX >= tickAnchors.back().second) return tickAnchors.back().first;
                auto it = std::lower_bound(
                    tickAnchors.begin(), tickAnchors.end(), docX,
                    [](const std::pair<int, float>& a, float x) { return a.second < x; });
                if (it != tickAnchors.begin() && it != tickAnchors.end()) {
                    const auto& p0 = *(it - 1);
                    const auto& p1 = *it;
                    const float dx = (std::max)(0.01f, p1.second - p0.second);
                    const float u = std::clamp((docX - p0.second) / dx, 0.0f, 1.0f);
                    return p0.first + static_cast<int>(std::llround(u * static_cast<float>(p1.first - p0.first)));
                }
            }
            const float dx = (std::max)(1.0f, right - noteLeft);
            const float u = std::clamp((docX - noteLeft) / dx, 0.0f, 1.0f);
            return startTick + static_cast<int>(std::llround(u * static_cast<float>(endTick - startTick)));
        }
    };
    struct LineItem {
        float x1, y1, x2, y2, thickness;
        bool isStaff = false;
    };
    struct NoteheadItem {
        float cx, cy, rx, ry;
        bool hollow = false;
        int onsetTick = 0;
        int endTick = 0;
    };
    struct GlyphItem {
        std::wstring glyph;
        float x, baselineY, size;
        bool muted = false;
        bool center = false;
    };
    struct TextItem {
        std::wstring text;
        float x, y, w, size;
        int align = 0; // 0=L, 1=C, 2=R
        bool bold = false;
        bool italic = false;
        bool serif = false;
        uint8_t colorRole = 0; // 0=ink, 1=muted, 2=chord, 3=lyric
        bool trimEllipsis = false;
        IDWriteTextLayout* layout = nullptr;
    };
    struct BeamQuad {
        D2D1_POINT_2F p0, p1, p2, p3;
    };
    struct TieItem {
        float x1 = 0.0f, y1 = 0.0f, x2 = 0.0f, y2 = 0.0f;
        bool curveUp = true;
    };
    struct BraceItem {
        float x, topY, botY;
    };
    struct BracketItem {
        float x, topY, botY;
    };
    struct SystemBucket {
        float minY = 0.0f;
        float maxY = 0.0f;
        float contentTop = 0.0f;
        float contentBottom = 0.0f;
        std::vector<LineItem> staffLines;
        std::vector<LineItem> lines;
        std::vector<NoteheadItem> heads;
        std::vector<GlyphItem> glyphs;
        std::vector<TextItem> texts;
        std::vector<BeamQuad> beams;
        std::vector<TieItem> ties;
        std::vector<BraceItem> braces;
        std::vector<BracketItem> brackets;
        ID2D1PathGeometry* beamGeo = nullptr;
        ID2D1PathGeometry* tieGeo = nullptr;
        ID2D1PathGeometry* braceGeo = nullptr;
        ID2D1PathGeometry* filledHeadsGeo = nullptr;
        ID2D1PathGeometry* hollowHeadsGeo = nullptr;
        float hollowStrokeW = 1.5f;
    };
    struct FmtKey {
        std::wstring family;
        std::wstring locale;
        int sizeT = 120;
        bool bold = false;
        bool italic = false;
        int align = 0;
        bool trimEllipsis = false;
        bool operator<(const FmtKey& o) const noexcept {
            if (sizeT != o.sizeT) return sizeT < o.sizeT;
            if (bold != o.bold) return bold < o.bold;
            if (italic != o.italic) return italic < o.italic;
            if (align != o.align) return align < o.align;
            if (trimEllipsis != o.trimEllipsis) return trimEllipsis < o.trimEllipsis;
            if (locale != o.locale) return locale < o.locale;
            return family < o.family;
        }
    };
    struct GlyphLayoutKey {
        std::wstring family;
        std::wstring glyph;
        int sizeT = 120;
        bool operator<(const GlyphLayoutKey& o) const noexcept {
            if (sizeT != o.sizeT) return sizeT < o.sizeT;
            if (glyph != o.glyph) return glyph < o.glyph;
            return family < o.family;
        }
    };
    struct GlyphLayoutEntry {
        IDWriteTextLayout* layout = nullptr;
        float baseline = 0.0f;
        float width = 0.0f;
    };

    Palette GetPalette() const noexcept {
        if (prefs_.theme == VerticalScoreTheme::DarkStudio) {
            return Palette{
                Rgba(24, 25, 29),
                Rgba(35, 37, 43),
                Rgba(62, 65, 74),
                Rgba(0, 0, 0, 75),
                Rgba(0, 0, 0, 110),
                Rgba(122, 128, 142),
                Rgba(168, 174, 188),
                Rgba(234, 237, 242),
                Rgba(148, 154, 168),
                Rgba(110, 188, 255),
                Rgba(196, 206, 224),
                Rgba(82, 184, 255),
                Rgba(80, 155, 255, 28),
                Rgba(74, 160, 255, 42),
                Rgba(255, 168, 56, 235),
                Rgba(110, 182, 255, 210),
                Rgba(255, 255, 255, 18),
                Rgba(190, 198, 214, 96),
                Rgba(210, 218, 235, 168),
            };
        }
        return Palette{
            Rgba(226, 229, 235),
            Rgba(254, 254, 252),
            Rgba(196, 200, 208),
            Rgba(24, 28, 36, 24),
            Rgba(24, 28, 36, 40),
            Rgba(96, 100, 108),
            Rgba(36, 38, 44),
            Rgba(20, 22, 26),
            Rgba(106, 112, 124),
            Rgba(26, 86, 158),
            Rgba(44, 52, 66),
            Rgba(28, 114, 224),
            Rgba(46, 128, 235, 20),
            Rgba(52, 134, 235, 38),
            Rgba(228, 112, 28, 225),
            Rgba(36, 114, 220, 210),
            Rgba(30, 36, 46, 20),
            Rgba(70, 78, 92, 92),
            Rgba(52, 60, 76, 168),
        };
    }

    static double ComputePageLogicW(float viewW, double dpiScale, const VerticalScorePrefs& prefs) noexcept {
        const double dpi = (dpiScale >= 0.75 && dpiScale <= 4.0) ? dpiScale : 1.0;
        const double zm = std::clamp(prefs.zoom, 0.55, 1.85);
        const double viewLogicW = static_cast<double>(viewW) / dpi;
        const double availLogicW = (std::max)(740.0, (viewLogicW - kPageDeskPad * 2.0 - 14.0) / zm);
        return (prefs.layout == VerticalScoreLayout::PagedDorico)
                   ? std::clamp(availLogicW, 820.0, 1180.0)
                   : std::clamp(availLogicW, 820.0, 1400.0);
    }

    D2D1_TEXT_ANTIALIAS_MODE PreferredTextAaMode() const noexcept {
        // HiDPI 屏或暗色主题使用灰度抗锯齿消除彩边，1x 浅色纸面使用 ClearType 保持锐利
        if (dpiScale_ >= 1.24 || prefs_.theme == VerticalScoreTheme::DarkStudio) {
            return D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE;
        }
        return D2D1_TEXT_ANTIALIAS_MODE_CLEARTYPE;
    }

    bool EnsureDeviceResources() {
        if (!d2dFactory_ || !hwnd_ || !IsWindow(hwnd_)) return false;
        if (rt_) return true;
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        const UINT32 w = static_cast<UINT32>((std::max)(1L, rc.right - rc.left));
        const UINT32 h = static_cast<UINT32>((std::max)(1L, rc.bottom - rc.top));
        viewW_ = static_cast<float>(w);
        viewH_ = static_cast<float>(h);
        // 强制 96 DPI 使 D2D 坐标 1:1 等于物理像素，D2D1_PRESENT_OPTIONS_IMMEDIATELY 避免在 REAPER UI 线程上阻塞等待 VSync
        D2D1_RENDER_TARGET_PROPERTIES rtProps = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT, D2D1::PixelFormat(), 96.0f, 96.0f);
        D2D1_HWND_RENDER_TARGET_PROPERTIES hwndProps = D2D1::HwndRenderTargetProperties(
            hwnd_, D2D1::SizeU(w, h), D2D1_PRESENT_OPTIONS_IMMEDIATELY);
        if (FAILED(d2dFactory_->CreateHwndRenderTarget(rtProps, hwndProps, &rt_))) {
            return false;
        }
        rt_->SetDpi(96.0f, 96.0f);
        rt_->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt_->SetTextAntialiasMode(PreferredTextAaMode());

        // 显式启用 NATURAL_SYMMETRIC，避免 96 DPI 声明下小字号中文退化为粗糙的 GDI Classic / 点阵字形
        if (!textRenderParams_ && dwriteFactory_) {
            IDWriteRenderingParams* defParams = nullptr;
            if (SUCCEEDED(dwriteFactory_->CreateRenderingParams(&defParams)) && defParams) {
                dwriteFactory_->CreateCustomRenderingParams(
                    defParams->GetGamma(),
                    defParams->GetEnhancedContrast(),
                    defParams->GetClearTypeLevel(),
                    defParams->GetPixelGeometry(),
                    DWRITE_RENDERING_MODE_NATURAL_SYMMETRIC,
                    &textRenderParams_);
                defParams->Release();
            }
        }
        if (textRenderParams_) {
            rt_->SetTextRenderingParams(textRenderParams_);
        }

        if (FAILED(rt_->CreateSolidColorBrush(Rgba(0, 0, 0), &brush_))) {
            DiscardDeviceResources();
            return false;
        }
        return true;
    }

    void DiscardDeviceResources() noexcept {
        pdfRenderer_.DiscardD2DBitmaps();
        SafeRelease(brush_);
        SafeRelease(rt_);
    }

    void SyncPdfViewport(bool interactiveZoom) {
        pdfRenderer_.UpdateViewport(
            viewW_, viewH_, dpiScale_, prefs_.zoom,
            prefs_.layout == VerticalScoreLayout::PagedDorico, interactiveZoom);
        pdfRenderer_.SetScroll(scrollX_, scrollY_);
    }

    void SyncPdfPlayheadAndLoop() noexcept {
        if (!pdfRenderer_.HasDocument() || !doc_ || doc_->measures.empty()) return;
        if (playheadValid_ || playPosSec_ >= 0.0) {
            const int mi = doc_->FindMeasureAtSec(playPosSec_);
            const auto& m = doc_->measures[static_cast<size_t>(mi)];
            const int tk = std::clamp(doc_->SecToTick(playPosSec_), m.startTick, m.endTick);
            const double span = static_cast<double>((std::max)(1, m.endTick - m.startTick));
            const double relU = std::clamp(static_cast<double>(tk - m.startTick) / span, 0.0, 1.0);
            pdfRenderer_.UpdatePlayhead(mi, relU, isPlaying_);
        }
        if (loopEndSec_ > loopStartSec_ + 0.05) {
            const int m1 = doc_->FindMeasureAtSec(loopStartSec_);
            const int m2 = doc_->FindMeasureAtSec(loopEndSec_);
            const auto& ma = doc_->measures[static_cast<size_t>(m1)];
            const auto& mb = doc_->measures[static_cast<size_t>(m2)];
            const double u1 = std::clamp((loopStartSec_ - ma.startSec) / (std::max)(1e-6, ma.endSec - ma.startSec), 0.0, 1.0);
            const double u2 = std::clamp((loopEndSec_ - mb.startSec) / (std::max)(1e-6, mb.endSec - mb.startSec), 0.0, 1.0);
            pdfRenderer_.SetLoopRange(true, m1, u1, m2, u2);
        } else {
            pdfRenderer_.SetLoopRange(false, 0, 0.0, 0, 0.0);
        }
    }

    void ClearGlyphLayouts() noexcept {
        for (auto& [_, entry] : glyphLayoutCache_) {
            SafeRelease(entry.layout);
        }
        glyphLayoutCache_.clear();
    }

    void ClearBuckets() noexcept {
        SafeRelease(titleLayout_);
        for (auto& pg : pages_) {
            SafeRelease(pg.numLayout);
        }
        for (auto& s : systems_) {
            SafeRelease(s.beamGeo);
            SafeRelease(s.tieGeo);
            SafeRelease(s.braceGeo);
            SafeRelease(s.filledHeadsGeo);
            SafeRelease(s.hollowHeadsGeo);
            for (auto& t : s.texts) {
                SafeRelease(t.layout);
            }
        }
        systems_.clear();
        pages_.clear();
        measureBoxes_.clear();
    }

    void DetectSmuflFont() {
        if (!dwriteFactory_) return;
        IDWriteFontCollection* col = nullptr;
        if (FAILED(dwriteFactory_->GetSystemFontCollection(&col)) || !col) return;
        static constexpr const wchar_t* kCandidates[] = {
            L"Bravura", L"Leland", L"Petaluma", L"MuseJazz", L"Gonville", L"Finale Maestro",
        };
        for (const wchar_t* name : kCandidates) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(col->FindFamilyName(name, &idx, &exists)) && exists) {
                smuflFont_ = name;
                break;
            }
        }
        col->Release();
    }

    IDWriteTextFormat* GetFormat(const std::wstring& family,
                                 float sizePx,
                                 bool bold,
                                 bool italic,
                                 int align,
                                 const std::wstring& locale = L"zh-CN",
                                 bool trimEllipsis = false) {
        if (!dwriteFactory_) return nullptr;
        FmtKey key{family, locale, static_cast<int>(std::lround(sizePx * 10.0f)), bold, italic, align, trimEllipsis};
        if (auto it = fmtCache_.find(key); it != fmtCache_.end()) return it->second;
        IDWriteTextFormat* fmt = nullptr;
        if (FAILED(dwriteFactory_->CreateTextFormat(
                family.c_str(), nullptr,
                bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
                italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
                DWRITE_FONT_STRETCH_NORMAL,
                (std::max)(6.0f, sizePx), locale.c_str(), &fmt)) || !fmt) {
            return nullptr;
        }
        fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        fmt->SetTextAlignment(align == 1 ? DWRITE_TEXT_ALIGNMENT_CENTER
                                         : (align == 2 ? DWRITE_TEXT_ALIGNMENT_TRAILING : DWRITE_TEXT_ALIGNMENT_LEADING));
        if (trimEllipsis) {
            IDWriteInlineObject* sign = nullptr;
            if (SUCCEEDED(dwriteFactory_->CreateEllipsisTrimmingSign(fmt, &sign)) && sign) {
                DWRITE_TRIMMING trim{DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0};
                fmt->SetTrimming(&trim, sign);
                sign->Release();
            }
        }
        fmtCache_[key] = fmt;
        return fmt;
    }

    IDWriteTextLayout* CreateLayoutForText(const std::wstring& text,
                                           float maxW,
                                           float maxH,
                                           float sizePx,
                                           int align,
                                           bool bold,
                                           bool italic,
                                           bool serif,
                                           bool trimEllipsis = false) {
        if (!dwriteFactory_ || text.empty()) return nullptr;
        const bool hasNonAscii = ContainsNonAscii(text);
        const std::wstring fam = hasNonAscii ? L"Microsoft YaHei UI"
                                             : (serif ? L"Georgia" : L"Segoe UI");
        const std::wstring loc = hasNonAscii ? L"zh-CN" : L"en-US";
        IDWriteTextFormat* fmt = GetFormat(fam, sizePx, bold, italic, align, loc, trimEllipsis);
        if (!fmt) return nullptr;
        IDWriteTextLayout* layout = nullptr;
        if (FAILED(dwriteFactory_->CreateTextLayout(
                text.c_str(), static_cast<UINT32>(text.size()), fmt,
                (std::max)(4.0f, maxW), (std::max)(sizePx * 1.4f, maxH), &layout)) || !layout) {
            return nullptr;
        }
        return layout;
    }

    const GlyphLayoutEntry* GetGlyphLayout(const std::wstring& family, const std::wstring& glyph, float sizePx) {
        if (!dwriteFactory_ || family.empty() || glyph.empty()) return nullptr;
        GlyphLayoutKey key{family, glyph, static_cast<int>(std::lround(sizePx * 10.0f))};
        if (auto it = glyphLayoutCache_.find(key); it != glyphLayoutCache_.end()) {
            return &it->second;
        }
        IDWriteTextFormat* fmt = GetFormat(family, sizePx, false, false, 0);
        if (!fmt) return nullptr;
        IDWriteTextLayout* layout = nullptr;
        const float box = (std::max)(64.0f, sizePx * 6.0f);
        if (FAILED(dwriteFactory_->CreateTextLayout(
                glyph.c_str(), static_cast<UINT32>(glyph.size()), fmt, box, box, &layout)) || !layout) {
            return nullptr;
        }
        DWRITE_LINE_METRICS lm{};
        UINT32 lineCnt = 0;
        float baseline = sizePx;
        if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &lineCnt)) && lineCnt > 0) {
            baseline = lm.baseline;
        }
        DWRITE_TEXT_METRICS tm{};
        float width = sizePx * 0.6f;
        if (SUCCEEDED(layout->GetMetrics(&tm))) {
            width = tm.widthIncludingTrailingWhitespace;
        }
        auto [it, _] = glyphLayoutCache_.emplace(std::move(key), GlyphLayoutEntry{layout, baseline, width});
        return &it->second;
    }

    void DrawEmptyCanvas(const Palette& pal) {
        if (!emptyLayout_ && dwriteFactory_) {
            emptyLayout_ = CreateLayoutForText(L"无音符", 240.0f * static_cast<float>(dpiScale_),
                                               40.0f * static_cast<float>(dpiScale_),
                                               static_cast<float>(15.0 * dpiScale_), 1, false, false, false);
        }
        if (emptyLayout_) {
            rt_->SetTextAntialiasMode(PreferredTextAaMode());
            brush_->SetColor(pal.muted);
            const float boxW = 240.0f * static_cast<float>(dpiScale_);
            rt_->DrawTextLayout(
                D2D1::Point2F(std::round((viewW_ - boxW) * 0.5f), std::round(viewH_ * 0.45f)),
                emptyLayout_, brush_, D2D1_DRAW_TEXT_OPTIONS_NONE);
        }
    }

    // 绘制多轨总谱左括号 [
    void DrawSystemBracket(const BracketItem& bk, const Palette& pal) {
        const float thick = (std::max)(2.2f, static_cast<float>(3.0 * scale_));
        const float hook = static_cast<float>(7.0 * scale_);
        const float pad = static_cast<float>(2.0 * scale_);
        const float hookY = static_cast<float>(6.0 * scale_);
        brush_->SetColor(pal.ink);
        rt_->FillRectangle(D2D1::RectF(bk.x - thick, bk.topY - pad, bk.x, bk.botY + pad), brush_);
        rt_->DrawLine(D2D1::Point2F(bk.x - thick * 0.5f, bk.topY - pad),
                      D2D1::Point2F(bk.x + hook, bk.topY - hookY), brush_, thick * 0.7f);
        rt_->DrawLine(D2D1::Point2F(bk.x - thick * 0.5f, bk.botY + pad),
                      D2D1::Point2F(bk.x + hook, bk.botY + hookY), brush_, thick * 0.7f);
    }

    // 无 SMuFL 字体时的精致矢量谱号绘制
    void DrawFallbackClef(const std::wstring& tag, float x, float staffTopY, float lineGap, const Palette& pal) {
        brush_->SetColor(pal.ink);
        const float staffH = lineGap * 4.0f;
        if (tag == L"CLEF_G" || tag == L"CLEF_G8vb" || tag == L"CLEF_G8va") {
            const float gLineY = staffTopY + lineGap * 3.0f;
            const float cx = x + lineGap * 1.15f;
            rt_->DrawLine(D2D1::Point2F(cx, staffTopY - lineGap * 1.15f),
                          D2D1::Point2F(cx, staffTopY + staffH + lineGap * 1.1f), brush_, (std::max)(1.3f, lineGap * 0.16f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, gLineY), lineGap * 0.92f, lineGap * 0.98f),
                             brush_, (std::max)(1.4f, lineGap * 0.18f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx + lineGap * 0.18f, staffTopY + lineGap * 0.25f),
                                           lineGap * 0.48f, lineGap * 1.05f),
                             brush_, (std::max)(1.2f, lineGap * 0.15f));
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - lineGap * 0.35f, staffTopY + staffH + lineGap * 1.05f),
                                           lineGap * 0.28f, lineGap * 0.28f),
                             brush_);
            if (tag == L"CLEF_G8vb" || tag == L"CLEF_G8va") {
                if (auto* fmt = GetFormat(L"Georgia", (std::max)(8.0f, lineGap * 1.05f), false, true, 1)) {
                    const float oy = (tag == L"CLEF_G8vb") ? (staffTopY + staffH + lineGap * 1.1f) : (staffTopY - lineGap * 2.25f);
                    rt_->DrawTextW(L"8", 1, fmt, D2D1::RectF(cx - lineGap, oy, cx + lineGap, oy + lineGap * 1.5f), brush_);
                }
            }
        } else if (tag == L"CLEF_F" || tag == L"CLEF_F8vb") {
            const float fLineY = staffTopY + lineGap * 1.0f;
            const float cx = x + lineGap * 1.05f;
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx - lineGap * 0.45f, fLineY), lineGap * 0.34f, lineGap * 0.34f), brush_);
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx - lineGap * 0.05f, fLineY + lineGap * 0.45f),
                                           lineGap * 0.85f, lineGap * 1.15f),
                             brush_, (std::max)(1.6f, lineGap * 0.22f));
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + lineGap * 1.25f, staffTopY + lineGap * 0.55f),
                                           lineGap * 0.22f, lineGap * 0.22f), brush_);
            rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx + lineGap * 1.25f, staffTopY + lineGap * 1.45f),
                                           lineGap * 0.22f, lineGap * 0.22f), brush_);
            if (tag == L"CLEF_F8vb") {
                if (auto* fmt = GetFormat(L"Georgia", (std::max)(8.0f, lineGap * 1.05f), false, true, 1)) {
                    const float oy = staffTopY + staffH + lineGap * 0.3f;
                    rt_->DrawTextW(L"8", 1, fmt, D2D1::RectF(cx - lineGap, oy, cx + lineGap, oy + lineGap * 1.5f), brush_);
                }
            }
        } else if (tag == L"CLEF_C3" || tag == L"CLEF_C4") {
            // 中音 / 次中音 C 谱号
            const float midY = (tag == L"CLEF_C4") ? (staffTopY + lineGap * 1.0f) : (staffTopY + lineGap * 2.0f);
            const float lx = x + lineGap * 0.55f;
            rt_->FillRectangle(D2D1::RectF(lx, staffTopY, lx + lineGap * 0.38f, staffTopY + staffH), brush_);
            rt_->DrawLine(D2D1::Point2F(lx + lineGap * 0.62f, staffTopY),
                          D2D1::Point2F(lx + lineGap * 0.62f, staffTopY + staffH), brush_, (std::max)(1.1f, lineGap * 0.14f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx + lineGap * 1.15f, midY - lineGap * 0.85f),
                                           lineGap * 0.55f, lineGap * 0.72f), brush_, (std::max)(1.3f, lineGap * 0.18f));
            rt_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(lx + lineGap * 1.15f, midY + lineGap * 0.85f),
                                           lineGap * 0.55f, lineGap * 0.72f), brush_, (std::max)(1.3f, lineGap * 0.18f));
        } else {
            // 打击乐谱号
            const float rx = x + lineGap * 0.7f;
            rt_->FillRectangle(D2D1::RectF(rx, staffTopY + lineGap, rx + lineGap * 0.35f, staffTopY + lineGap * 3.0f), brush_);
            rt_->FillRectangle(D2D1::RectF(rx + lineGap * 0.65f, staffTopY + lineGap, rx + lineGap * 1.0f, staffTopY + lineGap * 3.0f), brush_);
        }
    }

    // 无 SMuFL 字体时的矢量休止符绘制（x 为水平中心，midY 为第 3 线）
    void DrawFallbackRest(const std::wstring& tag, float cx, float midY, float lineGap, const Palette& pal) {
        brush_->SetColor(pal.ink);
        const float sw = (std::max)(1.2f, lineGap * 0.17f);
        if (tag == L"REST_4") {
            rt_->DrawLine(D2D1::Point2F(cx - lineGap * 0.25f, midY - lineGap * 1.15f),
                          D2D1::Point2F(cx + lineGap * 0.30f, midY - lineGap * 0.35f), brush_, sw * 1.15f);
            rt_->DrawLine(D2D1::Point2F(cx + lineGap * 0.30f, midY - lineGap * 0.35f),
                          D2D1::Point2F(cx - lineGap * 0.30f, midY + lineGap * 0.35f), brush_, sw * 1.35f);
            rt_->DrawLine(D2D1::Point2F(cx - lineGap * 0.30f, midY + lineGap * 0.35f),
                          D2D1::Point2F(cx + lineGap * 0.25f, midY + lineGap * 1.05f), brush_, sw * 1.05f);
        } else {
            const int flags = (tag == L"REST_32") ? 3 : ((tag == L"REST_16") ? 2 : 1);
            const float topY = midY - lineGap * (0.45f + (flags - 1) * 0.45f);
            const float botY = midY + lineGap * 1.15f;
            rt_->DrawLine(D2D1::Point2F(cx + lineGap * 0.35f, topY),
                          D2D1::Point2F(cx - lineGap * 0.22f, botY), brush_, sw);
            for (int f = 0; f < flags; ++f) {
                const float fy = topY + f * lineGap * 0.65f;
                const float fx = cx + lineGap * 0.35f - f * lineGap * 0.14f;
                rt_->FillEllipse(D2D1::Ellipse(D2D1::Point2F(fx - lineGap * 0.55f, fy + lineGap * 0.12f),
                                               lineGap * 0.24f, lineGap * 0.20f), brush_);
                rt_->DrawLine(D2D1::Point2F(fx - lineGap * 0.45f, fy + lineGap * 0.22f),
                              D2D1::Point2F(fx, fy + lineGap * 0.05f), brush_, sw * 0.9f);
            }
        }
    }

    static void AddRotatedEllipseToSink(ID2D1GeometrySink* sink,
                                        float cx,
                                        float cy,
                                        float rx,
                                        float ry,
                                        float deg,
                                        D2D1_FIGURE_BEGIN figBegin) noexcept {
        constexpr float kRad = 3.14159265358979323846f / 180.0f;
        constexpr float kKappa = 0.55228475f;
        const float r = deg * kRad;
        const float c = std::cos(r);
        const float s = std::sin(r);
        const float ux = rx * c;
        const float uy = rx * s;
        const float vx = -ry * s;
        const float vy = ry * c;
        const D2D1_POINT_2F p0{cx + ux, cy + uy};
        const D2D1_POINT_2F p1{cx + vx, cy + vy};
        const D2D1_POINT_2F p2{cx - ux, cy - uy};
        const D2D1_POINT_2F p3{cx - vx, cy - vy};
        sink->BeginFigure(p0, figBegin);
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(p0.x + kKappa * vx, p0.y + kKappa * vy),
            D2D1::Point2F(p1.x + kKappa * ux, p1.y + kKappa * uy), p1));
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(p1.x - kKappa * ux, p1.y - kKappa * uy),
            D2D1::Point2F(p2.x + kKappa * vx, p2.y + kKappa * vy), p2));
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(p2.x - kKappa * vx, p2.y - kKappa * vy),
            D2D1::Point2F(p3.x - kKappa * ux, p3.y - kKappa * uy), p3));
        sink->AddBezier(D2D1::BezierSegment(
            D2D1::Point2F(p3.x + kKappa * ux, p3.y + kKappa * uy),
            D2D1::Point2F(p0.x - kKappa * vx, p0.y - kKappa * vy), p0));
        sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    }

    void DrawSystem(const SystemBucket& sys, const Palette& pal) {
        // 1. 分组绘制五线谱线与小节线/符干（减少逐线切色开销）
        if (!sys.staffLines.empty()) {
            brush_->SetColor(pal.staffLine);
            for (const auto& l : sys.staffLines) {
                rt_->DrawLine(D2D1::Point2F(l.x1, l.y1), D2D1::Point2F(l.x2, l.y2), brush_, l.thickness);
            }
        }
        if (!sys.lines.empty()) {
            brush_->SetColor(pal.barline);
            for (const auto& l : sys.lines) {
                rt_->DrawLine(D2D1::Point2F(l.x1, l.y1), D2D1::Point2F(l.x2, l.y2), brush_, l.thickness);
            }
        }

        // 2. 总谱方括号 & 预编译钢琴大括号
        for (const auto& bk : sys.brackets) DrawSystemBracket(bk, pal);
        if (sys.braceGeo) {
            brush_->SetColor(pal.ink);
            rt_->FillGeometry(sys.braceGeo, brush_);
        }

        // 3. 预编译连杠与延音线几何
        if (sys.beamGeo) {
            brush_->SetColor(pal.ink);
            rt_->FillGeometry(sys.beamGeo, brush_);
        }
        if (sys.tieGeo) {
            brush_->SetColor(pal.ink);
            rt_->FillGeometry(sys.tieGeo, brush_);
        }

        // 4. 预编译静态符头（2 次 Geometry 合批绘制，彻底消除逐符头 SetTransform）
        brush_->SetColor(pal.ink);
        if (sys.filledHeadsGeo) {
            rt_->FillGeometry(sys.filledHeadsGeo, brush_);
        }
        if (sys.hollowHeadsGeo) {
            rt_->DrawGeometry(sys.hollowHeadsGeo, brush_, sys.hollowStrokeW);
        }
        // 仅在播放时叠加高亮当前发声的少数音符
        if (isPlaying_) {
            D2D1_MATRIX_3X2_F baseTf{};
            bool tfSaved = false;
            brush_->SetColor(pal.soundingNote);
            for (const auto& nh : sys.heads) {
                if (curTick_ < nh.onsetTick || curTick_ >= nh.endTick) continue;
                if (!tfSaved) {
                    rt_->GetTransform(&baseTf);
                    tfSaved = true;
                }
                rt_->SetTransform(MulMatrix(MakeRotation(-22.0f, nh.cx, nh.cy), baseTf));
                const D2D1_ELLIPSE el = D2D1::Ellipse(D2D1::Point2F(nh.cx, nh.cy), nh.rx, nh.ry);
                if (nh.hollow) {
                    rt_->DrawEllipse(el, brush_, (std::max)(1.4f, nh.ry * 0.45f));
                } else {
                    rt_->FillEllipse(el, brush_);
                }
            }
            if (tfSaved) {
                rt_->SetTransform(baseTf);
            }
        }

        // 5. 谱号 / 记号字形（SMuFL 使用灰度抗锯齿消除彩边，精确对齐 baseline）
        if (!sys.glyphs.empty()) {
            rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            for (const auto& g : sys.glyphs) {
                if (g.glyph.rfind(L"CLEF_", 0) == 0) {
                    DrawFallbackClef(g.glyph, g.x, g.baselineY, static_cast<float>(kLineGap * scale_), pal);
                    continue;
                }
                if (g.glyph.rfind(L"REST_", 0) == 0) {
                    DrawFallbackRest(g.glyph, g.x, g.baselineY, static_cast<float>(kLineGap * scale_), pal);
                    continue;
                }
                if (!smuflFont_.empty()) {
                    if (const auto* entry = GetGlyphLayout(smuflFont_, g.glyph, g.size)) {
                        brush_->SetColor(g.muted ? pal.muted : pal.ink);
                        const float dx = g.center ? (g.x - entry->width * 0.5f) : g.x;
                        const float dy = g.baselineY - entry->baseline;
                        rt_->DrawTextLayout(D2D1::Point2F(std::round(dx), std::round(dy)),
                                            entry->layout, brush_, D2D1_DRAW_TEXT_OPTIONS_NONE);
                    }
                }
            }
        }

        // 6. 预编译文本布局（乐器名 / 拍号 / 小节号 / 和弦 / 歌词 / 力度 / 踏板，零逐帧排字开销）
        if (!sys.texts.empty()) {
            rt_->SetTextAntialiasMode(PreferredTextAaMode());
            uint8_t lastRole = 255;
            for (const auto& t : sys.texts) {
                if (!t.layout) continue;
                if (t.colorRole != lastRole) {
                    lastRole = t.colorRole;
                    if (t.colorRole == 1) brush_->SetColor(pal.muted);
                    else if (t.colorRole == 2) brush_->SetColor(pal.chordInk);
                    else if (t.colorRole == 3) brush_->SetColor(pal.lyricInk);
                    else brush_->SetColor(pal.ink);
                }
                rt_->DrawTextLayout(
                    D2D1::Point2F(t.x, t.y), t.layout, brush_,
                    t.trimEllipsis ? D2D1_DRAW_TEXT_OPTIONS_CLIP : D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }
    }

    void CompileSystemGeometries(SystemBucket& sys) {
        if (d2dFactory_) {
            if (!sys.beams.empty()) {
                ID2D1PathGeometry* geo = nullptr;
                if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                    ID2D1GeometrySink* sink = nullptr;
                    if (SUCCEEDED(geo->Open(&sink)) && sink) {
                        for (const auto& q : sys.beams) {
                            sink->BeginFigure(q.p0, D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddLine(q.p1);
                            sink->AddLine(q.p2);
                            sink->AddLine(q.p3);
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        }
                        sink->Close();
                        sink->Release();
                        sys.beamGeo = geo;
                    } else {
                        geo->Release();
                    }
                }
            }
            if (!sys.ties.empty()) {
                ID2D1PathGeometry* geo = nullptr;
                if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                    ID2D1GeometrySink* sink = nullptr;
                    if (SUCCEEDED(geo->Open(&sink)) && sink) {
                        const float sc = static_cast<float>(scale_);
                        for (const auto& t : sys.ties) {
                            const float dx = t.x2 - t.x1;
                            if (dx < 2.0f) continue;
                            const float dir = t.curveUp ? -1.0f : 1.0f;
                            const float h = std::clamp(dx * 0.24f, 4.2f * sc, 9.8f * sc);
                            const float thick = (std::max)(1.1f, 1.55f * sc);
                            const float c1x = t.x1 + dx * 0.28f;
                            const float c2x = t.x1 + dx * 0.72f;
                            const float tipY = (t.y1 + t.y2) * 0.5f;
                            const D2D1_POINT_2F p0{t.x1, t.y1 + dir * 2.8f * sc};
                            const D2D1_POINT_2F p1{t.x2, t.y2 + dir * 2.8f * sc};
                            sink->BeginFigure(p0, D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(c1x, tipY + dir * (2.8f * sc + h + thick)),
                                D2D1::Point2F(c2x, tipY + dir * (2.8f * sc + h + thick)), p1));
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(c2x, tipY + dir * (2.8f * sc + h)),
                                D2D1::Point2F(c1x, tipY + dir * (2.8f * sc + h)), p0));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        }
                        sink->Close();
                        sink->Release();
                        sys.tieGeo = geo;
                    } else {
                        geo->Release();
                    }
                }
            }
            if (!sys.braces.empty()) {
                ID2D1PathGeometry* geo = nullptr;
                if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                    ID2D1GeometrySink* sink = nullptr;
                    if (SUCCEEDED(geo->Open(&sink)) && sink) {
                        const float w = (std::max)(6.0f, static_cast<float>(9.5 * scale_));
                        for (const auto& br : sys.braces) {
                            const float midY = (br.topY + br.botY) * 0.5f;
                            const float h = br.botY - br.topY;
                            const float x0 = br.x;
                            sink->BeginFigure(D2D1::Point2F(x0, br.topY), D2D1_FIGURE_BEGIN_FILLED);
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(x0 - w * 1.05f, br.topY + h * 0.08f),
                                D2D1::Point2F(x0 - w * 0.15f, midY - h * 0.08f),
                                D2D1::Point2F(x0 - w * 1.15f, midY)));
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(x0 - w * 0.15f, midY + h * 0.08f),
                                D2D1::Point2F(x0 - w * 1.05f, br.botY - h * 0.08f),
                                D2D1::Point2F(x0, br.botY)));
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(x0 - w * 0.65f, br.botY - h * 0.10f),
                                D2D1::Point2F(x0 + w * 0.10f, midY + h * 0.09f),
                                D2D1::Point2F(x0 - w * 0.72f, midY)));
                            sink->AddBezier(D2D1::BezierSegment(
                                D2D1::Point2F(x0 + w * 0.10f, midY - h * 0.09f),
                                D2D1::Point2F(x0 - w * 0.65f, br.topY + h * 0.10f),
                                D2D1::Point2F(x0, br.topY)));
                            sink->EndFigure(D2D1_FIGURE_END_CLOSED);
                        }
                        sink->Close();
                        sink->Release();
                        sys.braceGeo = geo;
                    } else {
                        geo->Release();
                    }
                }
            }
            if (!sys.heads.empty()) {
                bool hasFilled = false;
                bool hasHollow = false;
                for (const auto& nh : sys.heads) {
                    if (nh.hollow) {
                        hasHollow = true;
                        sys.hollowStrokeW = (std::max)(1.4f, nh.ry * 0.45f);
                    } else {
                        hasFilled = true;
                    }
                }
                if (hasFilled) {
                    ID2D1PathGeometry* geo = nullptr;
                    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                        ID2D1GeometrySink* sink = nullptr;
                        if (SUCCEEDED(geo->Open(&sink)) && sink) {
                            for (const auto& nh : sys.heads) {
                                if (!nh.hollow) {
                                    AddRotatedEllipseToSink(sink, nh.cx, nh.cy, nh.rx, nh.ry, -22.0f, D2D1_FIGURE_BEGIN_FILLED);
                                }
                            }
                            sink->Close();
                            sink->Release();
                            sys.filledHeadsGeo = geo;
                        } else {
                            geo->Release();
                        }
                    }
                }
                if (hasHollow) {
                    ID2D1PathGeometry* geo = nullptr;
                    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                        ID2D1GeometrySink* sink = nullptr;
                        if (SUCCEEDED(geo->Open(&sink)) && sink) {
                            for (const auto& nh : sys.heads) {
                                if (nh.hollow) {
                                    AddRotatedEllipseToSink(sink, nh.cx, nh.cy, nh.rx, nh.ry, -22.0f, D2D1_FIGURE_BEGIN_HOLLOW);
                                }
                            }
                            sink->Close();
                            sink->Release();
                            sys.hollowHeadsGeo = geo;
                        } else {
                            geo->Release();
                        }
                    }
                }
            }
        }

        // 预编译本系统全部文本布局，避免每帧 DrawTextW 反复创建与回退查表
        for (auto& t : sys.texts) {
            t.x = std::round(t.x);
            t.y = std::round(t.y);
            t.layout = CreateLayoutForText(t.text, t.w, t.size * 1.65f, t.size,
                                           t.align, t.bold, t.italic, t.serif, t.trimEllipsis);
        }
    }

    void RebuildLayout() {
        ClearBuckets();
        if (!doc_ || doc_->Empty()) {
            docW_ = (std::max)(400.0f, viewW_);
            docH_ = (std::max)(300.0f, viewH_);
            return;
        }

        zoom_ = std::clamp(prefs_.zoom, 0.55, 1.85);
        if (dpiScale_ < 0.75 || dpiScale_ > 4.0) dpiScale_ = 1.0;
        scale_ = zoom_ * dpiScale_;
        if (fmtCache_.size() > 192) {
            for (auto& [_, fmt] : fmtCache_) SafeRelease(fmt);
            fmtCache_.clear();
        }
        if (glyphLayoutCache_.size() > 192) {
            ClearGlyphLayouts();
        }
        titleW_ = ReaperBridge::Utf8ToWide(doc_->title);

        // 收集可见乐器轨
        std::vector<const LiveTrackPart*> activeTracks;
        for (const auto& t : doc_->tracks) {
            if (!t.hiddenByUser) activeTracks.push_back(&t);
        }
        if (activeTracks.empty()) {
            for (const auto& t : doc_->tracks) activeTracks.push_back(&t);
        }

        // 计算每条乐器在系统内的相对 Y 布局（结合极端上下加线/向上符干/歌词/踏板动态分层，彻底消除文本遮挡）
        struct TrackSlotLayout {
            const LiveTrackPart* track = nullptr;
            double topOff = 0.0;
            double bottomOff = 0.0;
            double staff0Off = 0.0;
            double staff1Off = 0.0; // 仅 isGrandStaff 有效
            double lyricOff = 0.0;
            double dynamicOff = 0.0;
            double pedalOff = 0.0;
        };
        std::vector<TrackSlotLayout> slots;
        const bool hasChords = prefs_.showChords && !doc_->chords.empty();
        const bool hasMarkers = !doc_->markers.empty();

        // 预扫描第 0 轨向上伸出高度（上加线 + 向上连杠/符干），决定和弦与段落标记的安全高度
        double topTrackUpReach = 14.0;
        if (!activeTracks.empty()) {
            const auto* tr0 = activeTracks.front();
            const std::string topClef0 = tr0->isGrandStaff ? "G" : tr0->clef;
            const double midRelY = kLineGap * 2.0;
            for (const auto& n : tr0->notes) {
                if (n.staff != 0 || topClef0 == "PERC") continue;
                const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                const double relY = DiatonicToStaffY(dia, topClef0, 0.0);
                if (relY < 0.0) {
                    topTrackUpReach = (std::max)(topTrackUpReach, -relY + 10.0);
                }
                // 中线以下音符符干向上，或复音/短音符连杠向上可伸出顶线
                if (relY > midRelY + 0.5) {
                    const double stemTopRel = relY - 26.0;
                    if (stemTopRel < 0.0) {
                        topTrackUpReach = (std::max)(topTrackUpReach, -stemTopRel + 4.0);
                    }
                } else if (n.durTick <= static_cast<int>(kTPQ * 0.62) && relY >= kLineGap * 0.5) {
                    // 短音符编组可能被同组低音拖成向上连杠，预留安全高度
                    const double estBeamTop = relY - 24.0;
                    if (estBeamTop < 0.0) {
                        topTrackUpReach = (std::max)(topTrackUpReach, -estBeamTop + 4.0);
                    }
                }
            }
        }
        topTrackUpReach = std::clamp(topTrackUpReach, 14.0, 34.0);
        const double chordAboveStaff = topTrackUpReach + 16.0;
        const double markerAboveStaff = chordAboveStaff + (hasChords ? 17.0 : 4.0);

        double curOff = (hasChords || hasMarkers)
                            ? (markerAboveStaff + 6.0)
                            : (topTrackUpReach + 16.0);
        bool anyGrandStaff = false;

        for (size_t i = 0; i < activeTracks.size(); ++i) {
            const auto* tr = activeTracks[i];
            if (tr->isGrandStaff) anyGrandStaff = true;

            // 预扫描轨道上下加线极值与歌词/踏板占用，确保上下轨之间也留足安全空白
            double maxAboveTopStaff = 0.0;
            double maxBelowBottomStaff = 0.0;
            bool trHasLyrics = false;
            const std::string topClef = tr->isGrandStaff ? "G" : tr->clef;
            const std::string botClef = tr->isGrandStaff ? "F" : tr->clef;
            const int botStaffIdx = tr->isGrandStaff ? 1 : 0;
            for (const auto& n : tr->notes) {
                if (prefs_.showLyrics && !n.lyric.empty()) trHasLyrics = true;
                if (n.staff == 0 && topClef != "PERC") {
                    const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                    const double relY = DiatonicToStaffY(dia, topClef, 0.0);
                    if (relY < 0.0) {
                        maxAboveTopStaff = (std::max)(maxAboveTopStaff, -relY);
                    }
                }
                if (n.staff == botStaffIdx && botClef != "PERC") {
                    const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                    const double relY = DiatonicToStaffY(dia, botClef, 0.0);
                    if (relY > kStaffH) {
                        maxBelowBottomStaff = (std::max)(maxBelowBottomStaff, relY - kStaffH);
                    }
                }
            }
            if (i > 0) {
                const double extraHigh = std::clamp(maxAboveTopStaff, 0.0, 26.0);
                if (extraHigh > 8.0) {
                    curOff += (extraHigh - 8.0);
                }
            }
            const double extraLow = std::clamp(maxBelowBottomStaff, 0.0, 38.0);
            const bool trHasPedals = prefs_.showPedals && !tr->pedals.empty();
            const bool trHasDynamics = prefs_.showDynamics && !tr->dynamics.empty();

            TrackSlotLayout sl;
            sl.track = tr;
            sl.topOff = curOff;
            sl.staff0Off = curOff;
            if (tr->isGrandStaff) {
                double grandInnerGap = kGrandInnerGap;
                if (trHasDynamics) {
                    // 仅按力度记号邻近的右手下加线与左手上加线按需扩距，避免孤立极值过度拉大谱表
                    for (const auto& [dtk, _dtxt] : tr->dynamics) {
                        double rhLow = 0.0;
                        double lhHigh = 0.0;
                        for (const auto& n : tr->notes) {
                            if (std::abs(n.onsetTick - dtk) > kTPQ / 2) continue;
                            if (n.staff == 0) {
                                const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                                const double relY = DiatonicToStaffY(dia, "G", 0.0);
                                if (relY > kStaffH) rhLow = (std::max)(rhLow, relY - kStaffH + 5.0);
                            } else if (n.staff == 1) {
                                const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                                const double relY = DiatonicToStaffY(dia, "F", 0.0);
                                if (relY < 0.0) lhHigh = (std::max)(lhHigh, -relY + 5.0);
                            }
                        }
                        if (rhLow > 0.0 || lhHigh > 0.0) {
                            grandInnerGap = (std::max)(grandInnerGap, rhLow + lhHigh + 24.0);
                        }
                    }
                    grandInnerGap = std::clamp(grandInnerGap, kGrandInnerGap, 84.0);
                }
                sl.staff1Off = curOff + kStaffH + grandInnerGap;
                sl.bottomOff = sl.staff1Off + kStaffH;
                // 钢琴大谱表力度按出版规范居中排在高低音谱表之间，远离左手低音与踏板
                sl.dynamicOff = sl.staff0Off + kStaffH + (grandInnerGap - 14.0) * 0.5;
            } else {
                sl.bottomOff = sl.staff0Off + kStaffH;
                sl.dynamicOff = sl.bottomOff + (std::max)(8.0, extraLow + 6.0);
            }

            double nextBelow = sl.bottomOff + (std::max)(12.0, extraLow + 8.0);
            if (!tr->isGrandStaff && trHasDynamics) {
                sl.dynamicOff = nextBelow;
                nextBelow += 16.0;
            }
            sl.lyricOff = nextBelow;
            if (trHasLyrics) {
                nextBelow += 18.0;
            }
            sl.pedalOff = nextBelow;
            if (trHasPedals) {
                nextBelow += 16.0;
            }

            slots.push_back(sl);
            curOff = (std::max)(sl.bottomOff + kTrackStaffGap, nextBelow + 24.0);
        }
        const double sysInnerH = slots.empty() ? kStaffH : (slots.back().bottomOff - slots.front().topOff);
        const double sysTotalH = slots.empty() ? 100.0 : (curOff - 6.0);

        // 估算纸张逻辑宽度（先按 dpiScale_ 折算为逻辑像素，杜绝高分屏双重放大）
        const double pageLogicW = ComputePageLogicW(viewW_, dpiScale_, prefs_);
        lastPageLogicW_ = pageLogicW;
        const double contentW = pageLogicW - kPageMarginLeft - kPageMarginRight;
        const double pageLogicH = (prefs_.layout == VerticalScoreLayout::PagedDorico)
                                      ? (std::max)(pageLogicW * 1.28, sysTotalH + kPageMarginTop + kPageMarginBottom + 76.0)
                                      : 1e9;

        // 预先将音符量化、按小节边界与非标准复合时值切分为 DisplayNoteSeg，并计算各谱表休止符
        const int numMeasures = static_cast<int>(doc_->measures.size());
        struct DisplayNoteSeg {
            int onsetTick = 0;
            int durTick = 0;
            int midi = 60;
            int staff = 0;
            bool isGrace = false;
            bool tieLeft = false;
            bool tieRight = false;
            std::string lyric;
            NoteValue nv{};
        };

        std::vector<std::vector<std::vector<DisplayNoteSeg>>> segsByTrackMeasure(
            activeTracks.size(), std::vector<std::vector<DisplayNoteSeg>>(static_cast<size_t>(numMeasures)));
        std::vector<std::vector<std::vector<std::vector<RestSeg>>>> restsByTrackMeasureStaff(
            activeTracks.size(),
            std::vector<std::vector<std::vector<RestSeg>>>(static_cast<size_t>(numMeasures)));
        for (size_t ti = 0; ti < activeTracks.size(); ++ti) {
            const int scnt = activeTracks[ti]->isGrandStaff ? 2 : 1;
            for (int mi = 0; mi < numMeasures; ++mi) {
                restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)].resize(static_cast<size_t>(scnt));
            }
        }

        auto snapAbsTick = [&](int rawTick, int hintMi) -> std::pair<int, int> {
            int mi = std::clamp(hintMi, 0, numMeasures - 1);
            while (mi + 1 < numMeasures && rawTick >= doc_->measures[static_cast<size_t>(mi)].endTick) ++mi;
            while (mi > 0 && rawTick < doc_->measures[static_cast<size_t>(mi)].startTick) --mi;
            const auto& m = doc_->measures[static_cast<size_t>(mi)];
            const int mTicks = (std::max)(1, m.endTick - m.startTick);
            const int rel = SnapRelTickToGrid(std::clamp(rawTick - m.startTick, 0, mTicks));
            if (rel >= mTicks - 24 && mi + 1 < numMeasures) {
                return {mi + 1, doc_->measures[static_cast<size_t>(mi + 1)].startTick};
            }
            return {mi, m.startTick + (std::min)(rel, mTicks)};
        };

        for (size_t ti = 0; ti < activeTracks.size(); ++ti) {
            const int scnt = activeTracks[ti]->isGrandStaff ? 2 : 1;
            for (const auto& n : activeTracks[ti]->notes) {
                if (n.measureIndex < 0 || n.measureIndex >= numMeasures) continue;
                const int st = std::clamp(n.staff, 0, scnt - 1);
                if (n.isGrace) {
                    const auto [gMi, gTick] = snapAbsTick(n.onsetTick, n.measureIndex);
                    DisplayNoteSeg seg;
                    seg.onsetTick = gTick;
                    seg.durTick = kTPQ / 4;
                    seg.midi = n.midi;
                    seg.staff = st;
                    seg.isGrace = true;
                    seg.lyric = n.lyric;
                    seg.nv = NoteValue{16, 0, 2, false, true, kTPQ / 4};
                    segsByTrackMeasure[ti][static_cast<size_t>(gMi)].push_back(std::move(seg));
                    continue;
                }
                const auto [sMi, sTick] = snapAbsTick(n.onsetTick, n.measureIndex);
                const int rawEnd = n.onsetTick + (std::max)(kTPQ / 16, n.durTick);
                const auto [eMiHint, eTickSnapped] = snapAbsTick(rawEnd, sMi);
                (void)eMiHint;
                int eTick = eTickSnapped;
                if (eTick <= sTick) eTick = sTick + (std::max)(kTPQ / 8, SnapRelTickToGrid(n.durTick));
                const int totalEnd = doc_->measures.back().endTick;
                if (eTick > totalEnd) eTick = totalEnd;
                if (eTick <= sTick) continue;

                std::vector<std::pair<int, DisplayNoteSeg>> pieces;
                for (int mi = sMi; mi < numMeasures; ++mi) {
                    const auto& m = doc_->measures[static_cast<size_t>(mi)];
                    if (m.startTick >= eTick) break;
                    const int segS = (std::max)(sTick, m.startTick);
                    const int segE = (std::min)(eTick, m.endTick);
                    if (segE - segS < kTPQ / 16) continue;
                    const int mTicks = (std::max)(1, m.endTick - m.startTick);
                    const auto parts = SplitCompoundDurationInMeasure(segS - m.startTick, segE - segS, mTicks, m.num, m.den);
                    int cur = segS;
                    for (int pd : parts) {
                        if (pd < kTPQ / 16) continue;
                        DisplayNoteSeg seg;
                        seg.onsetTick = cur;
                        seg.durTick = pd;
                        seg.midi = n.midi;
                        seg.staff = st;
                        seg.nv = ClassifyNoteDuration(pd);
                        pieces.emplace_back(mi, std::move(seg));
                        cur += pd;
                    }
                }
                for (size_t pi = 0; pi < pieces.size(); ++pi) {
                    pieces[pi].second.tieLeft = (pi > 0);
                    pieces[pi].second.tieRight = (pi + 1 < pieces.size());
                    if (pi == 0) pieces[pi].second.lyric = n.lyric;
                    segsByTrackMeasure[ti][static_cast<size_t>(pieces[pi].first)].push_back(std::move(pieces[pi].second));
                }
            }

            for (int mi = 0; mi < numMeasures; ++mi) {
                auto& list = segsByTrackMeasure[ti][static_cast<size_t>(mi)];
                std::sort(list.begin(), list.end(), [](const DisplayNoteSeg& a, const DisplayNoteSeg& b) {
                    if (a.onsetTick != b.onsetTick) return a.onsetTick < b.onsetTick;
                    if (a.isGrace != b.isGrace) return a.isGrace > b.isGrace;
                    const int ka = (a.nv.baseType == 1) ? 0 : (a.nv.hollow ? 1 : 2);
                    const int kb = (b.nv.baseType == 1) ? 0 : (b.nv.hollow ? 1 : 2);
                    if (ka != kb) return ka < kb;
                    return a.midi < b.midi;
                });

                const auto& m = doc_->measures[static_cast<size_t>(mi)];
                const int mTicks = (std::max)(1, m.endTick - m.startTick);
                for (int st = 0; st < scnt; ++st) {
                    bool hasAny = false;
                    int coveredUntil = m.startTick;
                    auto& rOut = restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(st)];
                    for (const auto& seg : list) {
                        if (seg.staff != st || seg.isGrace) continue;
                        hasAny = true;
                        if (seg.onsetTick > coveredUntil) {
                            FillGapWithRests(coveredUntil - m.startTick, seg.onsetTick - m.startTick,
                                             mTicks, m.num, m.den, m.startTick, rOut);
                        }
                        coveredUntil = (std::max)(coveredUntil, seg.onsetTick + seg.durTick);
                    }
                    if (hasAny && coveredUntil < m.endTick) {
                        FillGapWithRests(coveredUntil - m.startTick, mTicks,
                                         mTicks, m.num, m.den, m.startTick, rOut);
                    }
                }
            }
        }

        // 按全总谱共享时间槽预计算每小节的光学水平间距（确保多轨对齐、紧凑且不挤压十六分音符/歌词/附点）
        struct SlotNeed {
            double left = 0.0;
            double right = 0.0;
        };
        struct MeasureSpacing {
            bool isEmpty = true;
            double leftPad = 10.0;
            double rightPad = 6.0;
            double sumSegW = 0.0;
            double naturalW = 68.0;
            std::vector<int> ticks;
            std::vector<double> segW;
        };
        std::vector<MeasureSpacing> measureSpacings(static_cast<size_t>(numMeasures));
        for (int mi = 0; mi < numMeasures; ++mi) {
            const auto& m = doc_->measures[static_cast<size_t>(mi)];
            auto& ms = measureSpacings[static_cast<size_t>(mi)];
            std::map<int, SlotNeed> slotMap;
            slotMap[m.startTick] = SlotNeed{};
            slotMap[m.endTick] = SlotNeed{};

            for (size_t ti = 0; ti < activeTracks.size(); ++ti) {
                const auto* tr = activeTracks[ti];
                const int scnt = tr->isGrandStaff ? 2 : 1;
                const auto& list = segsByTrackMeasure[ti][static_cast<size_t>(mi)];
                std::unordered_map<int, int> accSim[2];
                int prevTick[2] = {-1, -1};
                int prevDia[2] = {-999, -999};

                for (const auto& seg : list) {
                    ms.isEmpty = false;
                    const int st = std::clamp(seg.staff, 0, scnt - 1);
                    const std::string clef = tr->isGrandStaff ? (st == 0 ? "G" : "F") : tr->clef;
                    auto& sn = slotMap[seg.onsetTick];
                    if (seg.isGrace) {
                        sn.left = (std::max)(sn.left, 14.0);
                        continue;
                    }
                    sn.left = (std::max)(sn.left, 5.8);
                    sn.right = (std::max)(sn.right, seg.nv.baseType == 1 ? 6.8 : 5.8);
                    if (seg.nv.dots > 0) {
                        sn.right = (std::max)(sn.right, 13.5 + static_cast<double>(seg.nv.dots - 1) * 4.5);
                    }
                    if (seg.nv.beamCount > 0) {
                        sn.right = (std::max)(sn.right, 9.0);
                    }
                    if (clef != "PERC") {
                        const auto [dia, alt] = SpellMidi(seg.midi, doc_->keyFifths);
                        if (prevTick[st] == seg.onsetTick && std::abs(dia - prevDia[st]) <= 1) {
                            sn.right = (std::max)(sn.right, 14.0);
                        }
                        prevTick[st] = seg.onsetTick;
                        prevDia[st] = dia;
                        const int step = ((dia % 7) + 7) % 7;
                        const int curAlt = accSim[st].count(dia) ? accSim[st][dia] : KeyDefaultAlter(step, doc_->keyFifths);
                        if (alt != curAlt) {
                            accSim[st][dia] = alt;
                            sn.left = (std::max)(sn.left, 15.5);
                        }
                    }
                    if (prefs_.showLyrics && !seg.lyric.empty()) {
                        const double lw = EstimateLyricWidth(ReaperBridge::Utf8ToWide(seg.lyric));
                        sn.left = (std::max)(sn.left, lw * 0.5 + 1.0);
                        sn.right = (std::max)(sn.right, lw * 0.5 + 1.0);
                    }
                }
                for (int st = 0; st < scnt; ++st) {
                    for (const auto& r : restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(st)]) {
                        auto& sn = slotMap[r.onsetTick];
                        sn.left = (std::max)(sn.left, 5.2);
                        sn.right = (std::max)(sn.right, r.dots > 0 ? 11.5 : 5.2);
                    }
                }
            }

            ms.ticks.reserve(slotMap.size());
            std::vector<SlotNeed> needs;
            needs.reserve(slotMap.size());
            for (const auto& [tk, nd] : slotMap) {
                ms.ticks.push_back(tk);
                needs.push_back(nd);
            }
            if (ms.isEmpty || ms.ticks.size() < 2) {
                ms.naturalW = 68.0;
            } else {
                ms.segW.resize(ms.ticks.size() - 1);
                ms.sumSegW = 0.0;
                for (size_t k = 0; k + 1 < ms.ticks.size(); ++k) {
                    const double optW = ComputeOpticalSegWidth(ms.ticks[k + 1] - ms.ticks[k]);
                    const double minW = needs[k].right + needs[k + 1].left + 2.5;
                    ms.segW[k] = (std::max)(optW, minW);
                    ms.sumSegW += ms.segW[k];
                }
                ms.leftPad = (std::max)(11.0, needs.front().left + 5.0);
                ms.rightPad = 6.0;
                ms.naturalW = std::clamp(ms.leftPad + ms.sumSegW + ms.rightPad, 96.0, 440.0);
            }
        }

        std::vector<bool> measureShowsTs(static_cast<size_t>(numMeasures), false);
        for (int mi = 0; mi < numMeasures; ++mi) {
            measureShowsTs[static_cast<size_t>(mi)] =
                (mi == 0) ||
                (doc_->measures[static_cast<size_t>(mi)].num != doc_->measures[static_cast<size_t>(mi - 1)].num ||
                 doc_->measures[static_cast<size_t>(mi)].den != doc_->measures[static_cast<size_t>(mi - 1)].den);
        }

        const double keySigW = static_cast<double>(std::abs(doc_->keyFifths)) * 7.5 + (doc_->keyFifths != 0 ? 6.0 : 0.0);
        const double baseSysHeaderW = 34.0 + keySigW;

        auto measureLeadW = [&](int mi, bool isFirstInSys) noexcept -> double {
            const bool ts = measureShowsTs[static_cast<size_t>(mi)];
            if (isFirstInSys) return baseSysHeaderW + (ts ? 22.0 : 8.0);
            return ts ? 26.0 : 8.0;
        };

        struct SysSpan {
            int firstM = 0;
            int lastM = 0;
            std::vector<double> weights;
        };
        std::vector<SysSpan> sysSpans;
        int mCursor = 0;
        while (mCursor < numMeasures) {
            SysSpan sp;
            sp.firstM = mCursor;
            double accW = 0.0;
            int count = 0;
            int nonEmptyCount = 0;
            while (mCursor < numMeasures) {
                const auto& ms = measureSpacings[static_cast<size_t>(mCursor)];
                const double w = ms.naturalW;
                const double lead = measureLeadW(mCursor, count == 0);
                const int maxBars = (nonEmptyCount <= 1) ? 8 : 6;
                if (count > 0 && (accW + lead + w > contentW || count >= maxBars)) break;
                accW += lead + w;
                sp.weights.push_back(w);
                ++count;
                if (!ms.isEmpty) ++nonEmptyCount;
                ++mCursor;
            }
            sp.lastM = mCursor - 1;
            sysSpans.push_back(std::move(sp));
        }

        // 预索引和弦与段落标记到小节
        std::vector<std::vector<const ScoreChordSymbol*>> chordsByMeasure(static_cast<size_t>(numMeasures));
        for (const auto& c : doc_->chords) {
            if (c.measureIndex >= 0 && c.measureIndex < numMeasures) {
                chordsByMeasure[static_cast<size_t>(c.measureIndex)].push_back(&c);
            }
        }
        std::vector<std::vector<const ScoreMarker*>> markersByMeasure(static_cast<size_t>(numMeasures));
        for (const auto& mk : doc_->markers) {
            if (mk.measureIndex >= 0 && mk.measureIndex < numMeasures) {
                markersByMeasure[static_cast<size_t>(mk.measureIndex)].push_back(&mk);
            }
        }

        // 开始分页排版每个 System（所有逻辑坐标经 Z 统一映射到物理像素）
        auto Z = [&](double v) noexcept -> float { return static_cast<float>(v * scale_); };

        int curPage = 1;
        double pageTopY = kPageDeskPad;
        double curY = pageTopY + kPageMarginTop + (titleW_.empty() ? 8.0 : 42.0);
        const double pageLeftX = kPageDeskPad;
        const double pageRightX = pageLeftX + pageLogicW;

        auto finishPage = [&](double bottomY) {
            pages_.push_back(PageRect{curPage, Z(pageLeftX), Z(pageTopY), Z(pageRightX), Z(bottomY)});
        };

        for (size_t sIdx = 0; sIdx < sysSpans.size(); ++sIdx) {
            if (prefs_.layout == VerticalScoreLayout::PagedDorico &&
                sIdx > 0 && (curY + sysTotalH + kPageMarginBottom > pageTopY + pageLogicH)) {
                finishPage(pageTopY + pageLogicH);
                ++curPage;
                pageTopY = pageTopY + pageLogicH + kPageGapY;
                curY = pageTopY + kPageMarginTop;
            }

            const auto& sp = sysSpans[sIdx];
            SystemBucket bucket;
            const double sysLeft = pageLeftX + kPageMarginLeft;
            const double sysRight = pageRightX - kPageMarginRight;
            const double sysTopStaffY = curY + slots.front().staff0Off;
            const double sysBotStaffY = curY + slots.back().bottomOff;
            bucket.minY = Z(curY - 26.0);
            bucket.maxY = Z(curY + sysTotalH + 18.0);
            bucket.contentTop = Z(curY);
            bucket.contentBottom = Z(curY + sysTotalH);

            // 1. 绘制本系统所有五线谱线、左端连谱线、总谱方括号、钢琴大括号、乐器名、谱号与调号
            if (activeTracks.size() >= 2) {
                const double bracketX = anyGrandStaff ? (sysLeft - 16.0) : (sysLeft - 7.0);
                bucket.brackets.push_back(BracketItem{Z(bracketX), Z(sysTopStaffY), Z(sysBotStaffY)});
            }
            bucket.lines.push_back(LineItem{Z(sysLeft), Z(sysTopStaffY), Z(sysLeft), Z(sysBotStaffY), (std::max)(1.2f, Z(1.4)), false});

            for (const auto& sl : slots) {
                const double s0Y = curY + sl.staff0Off;
                const float staffStroke = (std::max)(1.0f, std::round(Z(0.95)));
                for (int li = 0; li < 5; ++li) {
                    const float ly = std::floor(Z(s0Y + li * kLineGap)) + 0.5f;
                    bucket.staffLines.push_back(LineItem{std::round(Z(sysLeft)), ly, std::round(Z(sysRight)), ly, staffStroke, true});
                }
                if (sl.track->isGrandStaff) {
                    const double s1Y = curY + sl.staff1Off;
                    for (int li = 0; li < 5; ++li) {
                        const float ly = std::floor(Z(s1Y + li * kLineGap)) + 0.5f;
                        bucket.staffLines.push_back(LineItem{std::round(Z(sysLeft)), ly, std::round(Z(sysRight)), ly, staffStroke, true});
                    }
                    bucket.braces.push_back(BraceItem{Z(sysLeft - 2.0), Z(s0Y), Z(s1Y + kStaffH)});
                }

                // 左侧乐器名称（右对齐 + 省略号裁切，中文字体清晰可读并自动避让总谱括号）
                const double labelMidY = curY + (sl.topOff + sl.bottomOff) * 0.5 - 8.5;
                const double labelRightPad = anyGrandStaff ? 30.0 : 20.0;
                bucket.texts.push_back(TextItem{
                    ReaperBridge::Utf8ToWide(sl.track->name),
                    Z(pageLeftX + 6.0), Z(labelMidY), Z(kPageMarginLeft - labelRightPad),
                    (std::max)(11.5f, Z(12.5)), 2, false, false, false, 0, true, nullptr,
                });

                // 谱号与调号
                auto emitClefAndKey = [&](const std::string& clef, double stY) {
                    if (!smuflFont_.empty()) {
                        if (clef == "F") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE062", Z(sysLeft + 6.0), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "F8vb") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE064", Z(sysLeft + 6.0), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "G8vb") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE052", Z(sysLeft + 5.0), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
                        } else if (clef == "G8va") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE053", Z(sysLeft + 5.0), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
                        } else if (clef == "C3") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE05C", Z(sysLeft + 6.0), Z(stY + kLineGap * 2.0), Z(kStaffH), false, false});
                        } else if (clef == "C4") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE05C", Z(sysLeft + 6.0), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "PERC") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE069", Z(sysLeft + 6.0), Z(stY + kLineGap * 2.0), Z(kStaffH), false, false});
                        } else {
                            bucket.glyphs.push_back(GlyphItem{L"\xE050", Z(sysLeft + 5.0), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
                        }
                    } else {
                        std::wstring tag = L"CLEF_G";
                        if (clef == "F") tag = L"CLEF_F";
                        else if (clef == "F8vb") tag = L"CLEF_F8vb";
                        else if (clef == "G8vb") tag = L"CLEF_G8vb";
                        else if (clef == "G8va") tag = L"CLEF_G8va";
                        else if (clef == "C3") tag = L"CLEF_C3";
                        else if (clef == "C4") tag = L"CLEF_C4";
                        else if (clef == "PERC") tag = L"CLEF_P";
                        bucket.glyphs.push_back(GlyphItem{tag, Z(sysLeft + 5.0), Z(stY), Z(kStaffH), false, false});
                    }
                    if (doc_->keyFifths != 0 && clef != "PERC") {
                        static constexpr int kSharpG[7] = {38, 35, 39, 36, 33, 37, 34};
                        static constexpr int kFlatG[7]  = {34, 37, 33, 36, 32, 35, 31};
                        const int cnt = (std::min)(7, std::abs(doc_->keyFifths));
                        const bool isSharp = doc_->keyFifths > 0;
                        int shift = 0;
                        if (clef == "F") shift = -14;
                        else if (clef == "F8vb") shift = -21;
                        else if (clef == "G8vb") shift = -7;
                        else if (clef == "G8va") shift = +7;
                        else if (clef == "C3") shift = -7;
                        else if (clef == "C4") shift = -7;
                        for (int ki = 0; ki < cnt; ++ki) {
                            const int dia = (isSharp ? kSharpG[ki] : kFlatG[ki]) + shift;
                            const double ay = DiatonicToStaffY(dia, clef, stY);
                            const double ax = sysLeft + 27.0 + ki * 7.2;
                            if (!smuflFont_.empty()) {
                                bucket.glyphs.push_back(GlyphItem{isSharp ? L"\xE262" : L"\xE260", Z(ax), Z(ay), Z(kStaffH * 0.92), false, true});
                            } else {
                                bucket.texts.push_back(TextItem{isSharp ? L"♯" : L"♭", Z(ax - 5.0), Z(ay - 8.5), Z(12.0), Z(13.0), 1, false, false, false, 0});
                            }
                        }
                    }
                };
                emitClefAndKey(sl.track->isGrandStaff ? "G" : sl.track->clef, s0Y);
                if (sl.track->isGrandStaff) {
                    emitClefAndKey("F", curY + sl.staff1Off);
                }
            }

            // 首小节左侧小节号（置于高音谱号左上方避开谱号顶环）& 第 1 行速度标记（顶层，高于和弦）
            {
                wchar_t mbuf[16] = {};
                std::swprintf(mbuf, 16, L"%d", sp.firstM + 1);
                bucket.texts.push_back(TextItem{mbuf, Z(sysLeft - 4.0), Z(sysTopStaffY - 26.0), Z(34.0), (std::max)(10.0f, Z(10.8)), 0, false, true, true, 1, false, nullptr});
            }
            double tempoRightLogicX = sysLeft;
            if (sIdx == 0) {
                const double tempoY = sysTopStaffY - markerAboveStaff;
                if (!smuflFont_.empty()) {
                    bucket.glyphs.push_back(GlyphItem{L"\xECA5", Z(sysLeft), Z(tempoY + 11.5), Z(18.0), false, false});
                } else {
                    // 无 SMuFL 字体时用矢量四分音符代替 Unicode ♩ 回退字形
                    bucket.heads.push_back(NoteheadItem{Z(sysLeft + 3.6), Z(tempoY + 10.5), Z(3.2), Z(2.3), false, -1, -1});
                    bucket.lines.push_back(LineItem{Z(sysLeft + 6.4), Z(tempoY + 10.2), Z(sysLeft + 6.4), Z(tempoY + 1.0), (std::max)(1.0f, Z(1.1)), false});
                }
                wchar_t tbuf[32] = {};
                std::swprintf(tbuf, 32, L"= %.0f", doc_->initialBpm);
                bucket.texts.push_back(TextItem{tbuf, Z(sysLeft + 11.0), Z(tempoY - 1.0), Z(76.0), (std::max)(11.0f, Z(12.0)), 0, true, false, false, 0, false, nullptr});
                tempoRightLogicX = sysLeft + 66.0;
            }

            // 按轨道维护整行歌词右边界，防止极端密集汉字粘连重叠
            std::vector<double> lastLyricRightByTrack(slots.size(), -1e9);

            struct TieEndpoint {
                size_t ti = 0;
                int stIdx = 0;
                int midi = 0;
                int tick = 0;
                int endTick = 0;
                double x = 0.0;
                double y = 0.0;
                bool stemUp = true;
                double noteLeft = 0.0;
                double mRight = 0.0;
                bool tieLeft = false;
                bool tieRight = false;
            };
            std::vector<TieEndpoint> sysTieEndpoints;

            // 2. 扣除各小节固定头宽后按权重分配音符净宽，确保非行首拍号不越界且行末齐平
            double sumW = 0.0;
            double sumLeads = 0.0;
            for (int mi = sp.firstM; mi <= sp.lastM; ++mi) {
                sumW += sp.weights[static_cast<size_t>(mi - sp.firstM)];
                sumLeads += measureLeadW(mi, mi == sp.firstM);
            }
            const bool isLastSys = (sIdx + 1 == sysSpans.size());
            const double usableW = (std::max)(80.0, (sysRight - sysLeft) - sumLeads);
            const double scaleW = (sumW > 1.0) ? ((isLastSys && sumW < usableW * 0.72) ? 1.0 : (usableW / sumW)) : 1.0;

            double mx = sysLeft;
            for (int mi = sp.firstM; mi <= sp.lastM; ++mi) {
                const bool isFirstInSys = (mi == sp.firstM);
                const bool showTimeSig = measureShowsTs[static_cast<size_t>(mi)];
                const auto& m = doc_->measures[static_cast<size_t>(mi)];
                const double lead = measureLeadW(mi, isFirstInSys);
                const double rawW = sp.weights[static_cast<size_t>(mi - sp.firstM)] * scaleW;
                const double mLeft = mx;
                const double noteLeft = mLeft + lead;
                const double mRight = mLeft + lead + rawW;
                mx = mRight;

                // 构造本小节非线性时间槽 -> 逻辑 X 映射，供音符/休止符/和弦/踏板/播放头/点击共用
                const auto& ms = measureSpacings[static_cast<size_t>(mi)];
                std::vector<std::pair<int, double>> logicAnchors;
                MeasureBox mb;
                mb.left = Z(mLeft);
                mb.noteLeft = Z(noteLeft);
                mb.right = Z(mRight);
                mb.sysTop = Z(sysTopStaffY);
                mb.sysBottom = Z(sysBotStaffY);
                mb.sysIndex = static_cast<int>(sIdx);
                mb.startTick = m.startTick;
                mb.endTick = m.endTick;
                if (ms.isEmpty || ms.ticks.size() < 2 || ms.sumSegW <= 1e-3) {
                    logicAnchors.emplace_back(m.startTick, noteLeft);
                    logicAnchors.emplace_back(m.endTick, mRight);
                    mb.tickAnchors.emplace_back(m.startTick, Z(noteLeft));
                    mb.tickAnchors.emplace_back(m.endTick, Z(mRight));
                } else {
                    const double x0 = noteLeft + ms.leftPad;
                    const double usableNoteW = (std::max)(20.0, (mRight - ms.rightPad) - x0);
                    const double segScale = usableNoteW / ms.sumSegW;
                    double curX = x0;
                    logicAnchors.reserve(ms.ticks.size());
                    mb.tickAnchors.reserve(ms.ticks.size());
                    for (size_t k = 0; k < ms.ticks.size(); ++k) {
                        logicAnchors.emplace_back(ms.ticks[k], curX);
                        mb.tickAnchors.emplace_back(ms.ticks[k], Z(curX));
                        if (k + 1 < ms.ticks.size()) curX += ms.segW[k] * segScale;
                    }
                }
                for (const auto& sl : slots) {
                    mb.staffBands.push_back(StaffBand{
                        Z(curY + sl.topOff), Z(curY + sl.bottomOff), sl.track->trackPtr, sl.track->firstItem
                    });
                }
                measureBoxes_[mi] = std::move(mb);

                auto tickToLogicX = [&](int tk) noexcept -> double {
                    if (logicAnchors.size() < 2) return noteLeft;
                    if (tk <= logicAnchors.front().first) return logicAnchors.front().second;
                    if (tk >= logicAnchors.back().first) return logicAnchors.back().second;
                    auto it = std::lower_bound(
                        logicAnchors.begin(), logicAnchors.end(), tk,
                        [](const std::pair<int, double>& a, int t) { return a.first < t; });
                    if (it != logicAnchors.end() && it->first == tk) return it->second;
                    if (it != logicAnchors.begin() && it != logicAnchors.end()) {
                        const auto& p0 = *(it - 1);
                        const auto& p1 = *it;
                        const double u = static_cast<double>(tk - p0.first) / static_cast<double>((std::max)(1, p1.first - p0.first));
                        return p0.second + (p1.second - p0.second) * u;
                    }
                    return logicAnchors.back().second;
                };

                // 拍号（行首画在调号之后、非行首画在小节线右侧内部，绝不压过左侧小节线）
                if (showTimeSig) {
                    const std::wstring wNum = std::to_wstring(m.num);
                    const std::wstring wDen = std::to_wstring(m.den);
                    const double tx = isFirstInSys ? (noteLeft - 20.0) : (mLeft + 4.0);
                    for (const auto& sl : slots) {
                        auto drawTs = [&](double stY) {
                            bucket.texts.push_back(TextItem{wNum, Z(tx), Z(stY - 2.0), Z(18.0), Z(16.0), 1, true, false, true, 0});
                            bucket.texts.push_back(TextItem{wDen, Z(tx), Z(stY + kLineGap * 2.0 - 2.0), Z(18.0), Z(16.0), 1, true, false, true, 0});
                        };
                        drawTs(curY + sl.staff0Off);
                        if (sl.track->isGrandStaff) drawTs(curY + sl.staff1Off);
                    }
                }

                // 段落标记（顶层，位于和弦之上且第 1 小节自动避让速度标记）
                for (const auto* mk : markersByMeasure[static_cast<size_t>(mi)]) {
                    const double mkX = (mi == 0) ? (std::max)(noteLeft, tempoRightLogicX + 8.0) : noteLeft;
                    bucket.texts.push_back(TextItem{
                        ReaperBridge::Utf8ToWide(mk->name),
                        Z(mkX), Z(sysTopStaffY - markerAboveStaff - 1.5), Z(160.0), (std::max)(11.0f, Z(12.0)), 0, true, false, false, 0, false, nullptr,
                    });
                }

                // 共享和弦轨和弦标注（动态抬高至所有上加线与向上符干/连杠之上，杜绝横穿遮挡）
                if (prefs_.showChords) {
                    double lastChordRightX = -1e9;
                    const double maxChordRightX = pageRightX - 8.0;
                    for (const auto* ch : chordsByMeasure[static_cast<size_t>(mi)]) {
                        double cx = tickToLogicX(ch->tick);
                        if (cx < lastChordRightX + 6.0) cx = lastChordRightX + 6.0;
                        const double estW = (std::max)(26.0, static_cast<double>(ch->symbol.size()) * 7.8);
                        if (mi == sp.lastM && cx + estW > maxChordRightX) {
                            cx = (std::max)(noteLeft, maxChordRightX - estW);
                        }
                        lastChordRightX = cx + estW;
                        bucket.texts.push_back(TextItem{
                            ReaperBridge::Utf8ToWide(ch->symbol),
                            Z(cx - 2.0), Z(sysTopStaffY - chordAboveStaff - 1.0), Z(104.0), (std::max)(11.5f, Z(12.5)), 0, true, false, false, 2, false, nullptr,
                        });
                    }
                }

                // 按拍号计算连杠分组周期（支持 3/8, 6/8, 9/8, 12/8 复拍子 3+3 分组）
                const int beamGroupTicks = ComputeBeatTicks(m.num, m.den);

                // 逐轨道、逐谱表绘制音符 / 休止符 / 符干 / 连杠 / 半连杠 / 临时升降号 / 加线 / 歌词
                for (size_t ti = 0; ti < slots.size(); ++ti) {
                    const auto& sl = slots[ti];
                    const auto& mSegs = segsByTrackMeasure[ti][static_cast<size_t>(mi)];
                    const int staffCount = sl.track->isGrandStaff ? 2 : 1;
                    struct StaffNoteBox { double left, right, top, bot; };
                    std::vector<StaffNoteBox> staffNoteBoxes[2];

                    for (int stIdx = 0; stIdx < staffCount; ++stIdx) {
                        const double stY = curY + (stIdx == 0 ? sl.staff0Off : sl.staff1Off);
                        const std::string clef = sl.track->isGrandStaff ? (stIdx == 0 ? "G" : "F") : sl.track->clef;
                        const int bottomDia = ClefBottomDiatonic(clef);
                        const double midLineY = stY + kLineGap * 2.0;

                        struct SpelledNote {
                            const DisplayNoteSeg* seg = nullptr;
                            int dia = 0;
                            int alt = 0;
                            double ny = 0.0;
                            double xOff = 0.0;
                        };
                        struct ChordCol {
                            int onsetTick = 0;
                            int maxEndTick = 0;
                            int voiceKind = 2; // 0=whole, 1=half, 2=filled
                            int beamCount = 0;
                            bool isGrace = false;
                            double x = 0.0;
                            std::vector<const DisplayNoteSeg*> segs;
                            std::vector<SpelledNote> spelled;
                            double minY = 1e9;
                            double maxY = -1e9;
                            double sumY = 0.0;
                            bool stemUp = true;
                            double stemX = 0.0;
                            double stemTipY = 0.0;
                        };
                        std::vector<ChordCol> cols;
                        for (const auto& seg : mSegs) {
                            if (seg.staff != stIdx) continue;
                            const int vk = seg.isGrace ? 2 : ((seg.nv.baseType == 1) ? 0 : (seg.nv.hollow ? 1 : 2));
                            if (!cols.empty() &&
                                cols.back().isGrace == seg.isGrace &&
                                cols.back().voiceKind == vk &&
                                std::abs(seg.onsetTick - cols.back().onsetTick) <= kTPQ / 32) {
                                cols.back().segs.push_back(&seg);
                                cols.back().maxEndTick = (std::max)(cols.back().maxEndTick, seg.onsetTick + seg.durTick);
                                if (vk == 2) cols.back().beamCount = (std::max)(cols.back().beamCount, seg.nv.beamCount);
                            } else {
                                ChordCol cc;
                                cc.onsetTick = seg.onsetTick;
                                cc.maxEndTick = seg.onsetTick + seg.durTick;
                                cc.voiceKind = vk;
                                cc.beamCount = (vk == 2) ? seg.nv.beamCount : 0;
                                cc.isGrace = seg.isGrace;
                                cc.x = tickToLogicX(seg.onsetTick) + (seg.isGrace ? -11.0 : 0.0);
                                cc.segs.push_back(&seg);
                                cols.push_back(std::move(cc));
                            }
                        }

                        if (cols.empty()) {
                            // 全小节休止符（居中悬挂于第 4 线下方）
                            const double rx = noteLeft + (mRight - noteLeft) * 0.5;
                            const double ry = stY + kLineGap * 1.0;
                            bucket.beams.push_back(BeamQuad{
                                D2D1::Point2F(Z(rx - 5.5), Z(ry)),
                                D2D1::Point2F(Z(rx + 5.5), Z(ry)),
                                D2D1::Point2F(Z(rx + 5.5), Z(ry + kLineGap * 0.48)),
                                D2D1::Point2F(Z(rx - 5.5), Z(ry + kLineGap * 0.48)),
                            });
                            continue;
                        }

                        // 绘制本小节该谱表内的休止符（按节拍层级切分，避免跨拍错误合并）
                        const auto& staffRests = restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(stIdx)];
                        for (const auto& r : staffRests) {
                            const double rx = tickToLogicX(r.onsetTick);
                            if (r.baseType == 2) {
                                const double ry = stY + kLineGap * 2.0;
                                bucket.beams.push_back(BeamQuad{
                                    D2D1::Point2F(Z(rx - 5.2), Z(ry - kLineGap * 0.48)),
                                    D2D1::Point2F(Z(rx + 5.2), Z(ry - kLineGap * 0.48)),
                                    D2D1::Point2F(Z(rx + 5.2), Z(ry)),
                                    D2D1::Point2F(Z(rx - 5.2), Z(ry)),
                                });
                            } else if (!smuflFont_.empty()) {
                                const wchar_t* g = L"\xE4E5";
                                if (r.baseType == 8) g = L"\xE4E6";
                                else if (r.baseType == 16) g = L"\xE4E7";
                                else if (r.baseType == 32) g = L"\xE4E8";
                                bucket.glyphs.push_back(GlyphItem{g, Z(rx), Z(midLineY), Z(kStaffH), false, true});
                            } else {
                                const wchar_t* tag = L"REST_4";
                                if (r.baseType == 8) tag = L"REST_8";
                                else if (r.baseType == 16) tag = L"REST_16";
                                else if (r.baseType == 32) tag = L"REST_32";
                                bucket.glyphs.push_back(GlyphItem{tag, Z(rx), Z(midLineY), Z(kStaffH), false, true});
                            }
                            if (r.dots > 0) {
                                bucket.heads.push_back(NoteheadItem{
                                    Z(rx + 7.2), Z(stY + kLineGap * 1.5), Z(1.55), Z(1.55), false, -1, -1
                                });
                            }
                        }

                        std::unordered_map<int, int> activeAcc;
                        const float headRx = Z(4.7);
                        const float headRy = Z(3.55);

                        for (auto& cc : cols) {
                            const double hScale = cc.isGrace ? 0.68 : 1.0;
                            cc.spelled.reserve(cc.segs.size());
                            for (const auto* seg : cc.segs) {
                                const auto [dia, alt] = SpellMidi(seg->midi, doc_->keyFifths);
                                const double ny = (clef == "PERC")
                                                      ? (stY + kLineGap * (1.0 + (seg->midi % 5) * 0.5))
                                                      : DiatonicToStaffY(dia, clef, stY);
                                cc.spelled.push_back(SpelledNote{seg, dia, alt, ny, 0.0});
                                cc.minY = (std::min)(cc.minY, ny);
                                cc.maxY = (std::max)(cc.maxY, ny);
                                cc.sumY += ny;
                            }

                            const double avgY = cc.sumY / static_cast<double>(cc.spelled.size());
                            cc.stemUp = cc.isGrace ? true : (avgY > midLineY + 0.5);
                            cc.stemX = cc.stemUp ? (cc.x + 4.3 * hScale) : (cc.x - 4.3 * hScale);
                            const double baseStemLen = cc.isGrace ? 18.0 : ((cc.beamCount >= 3) ? 31.0 : ((cc.beamCount == 2) ? 28.0 : 26.0));
                            cc.stemTipY = cc.stemUp ? (cc.minY - baseStemLen) : (cc.maxY + baseStemLen);
                            if (!cc.isGrace) {
                                // 极端高/低音单符干至少延伸至中线
                                if (cc.stemUp && cc.stemTipY > midLineY) cc.stemTipY = midLineY;
                                if (!cc.stemUp && cc.stemTipY < midLineY) cc.stemTipY = midLineY;
                            }

                            // 二度音程符头防重叠水平错位（自下而上检测相邻 diatonic <= 1）
                            std::sort(cc.spelled.begin(), cc.spelled.end(), [](const SpelledNote& a, const SpelledNote& b) {
                                return a.dia < b.dia;
                            });
                            bool prevShifted = false;
                            double maxHeadRightOff = 0.0;
                            double minHeadLeftOff = 0.0;
                            for (size_t si = 1; si < cc.spelled.size(); ++si) {
                                if (clef != "PERC" && (cc.spelled[si].dia - cc.spelled[si - 1].dia) <= 1 && !prevShifted) {
                                    cc.spelled[si].xOff = (cc.stemUp ? 8.6 : -8.6) * hScale;
                                    prevShifted = true;
                                } else {
                                    prevShifted = false;
                                }
                                maxHeadRightOff = (std::max)(maxHeadRightOff, cc.spelled[si].xOff);
                                minHeadLeftOff = (std::min)(minHeadLeftOff, cc.spelled[si].xOff);
                            }

                            bool anyWhole = false;
                            for (const auto& sn : cc.spelled) {
                                const auto* seg = sn.seg;
                                const double hx = cc.x + sn.xOff;
                                const bool isWhole = (seg->nv.baseType == 1);
                                if (isWhole) anyWhole = true;
                                const float rx = headRx * static_cast<float>((isWhole ? 1.18 : 1.0) * hScale);
                                const float ry = headRy * static_cast<float>(hScale);
                                bucket.heads.push_back(NoteheadItem{
                                    Z(hx), Z(sn.ny), rx, ry,
                                    seg->nv.hollow, seg->onsetTick, seg->onsetTick + seg->durTick
                                });

                                // 上/下加线（Ledger lines）
                                if (clef != "PERC") {
                                    const double lw = 7.5 * hScale;
                                    for (double ly = stY - kLineGap; ly >= sn.ny - 0.5; ly -= kLineGap) {
                                        bucket.lines.push_back(LineItem{Z(hx - lw), Z(ly), Z(hx + lw), Z(ly), (std::max)(0.9f, Z(1.0)), false});
                                    }
                                    for (double ly = stY + kStaffH + kLineGap; ly <= sn.ny + 0.5; ly += kLineGap) {
                                        bucket.lines.push_back(LineItem{Z(hx - lw), Z(ly), Z(hx + lw), Z(ly), (std::max)(0.9f, Z(1.0)), false});
                                    }

                                    // 临时变音记号
                                    const int step = ((sn.dia % 7) + 7) % 7;
                                    const int curAlt = activeAcc.count(sn.dia) ? activeAcc[sn.dia] : KeyDefaultAlter(step, doc_->keyFifths);
                                    if (sn.alt != curAlt) {
                                        activeAcc[sn.dia] = sn.alt;
                                        const double accX = cc.x + minHeadLeftOff - 10.5 * hScale;
                                        if (!smuflFont_.empty()) {
                                            const wchar_t* g = (sn.alt > 0) ? L"\xE262" : ((sn.alt < 0) ? L"\xE260" : L"\xE261");
                                            bucket.glyphs.push_back(GlyphItem{g, Z(accX), Z(sn.ny), Z(kStaffH * 0.88 * hScale), false, true});
                                        } else {
                                            const wchar_t* accTxt = (sn.alt > 0) ? L"♯" : ((sn.alt < 0) ? L"♭" : L"♮");
                                            bucket.texts.push_back(TextItem{
                                                accTxt, Z(accX - 5.5), Z(sn.ny - 8.0), Z(12.0), Z(12.0 * hScale), 1, false, false, false, 0
                                            });
                                        }
                                    }
                                }

                                // 歌词（居中对齐音符列 + 水平字距避让）
                                if (prefs_.showLyrics && !seg->lyric.empty()) {
                                    const std::wstring wLyr = ReaperBridge::Utf8ToWide(seg->lyric);
                                    const double estW = EstimateLyricWidth(wLyr);
                                    double lyrX = cc.x - estW * 0.5;
                                    if (lyrX < lastLyricRightByTrack[ti] + 2.2) {
                                        lyrX = lastLyricRightByTrack[ti] + 2.2;
                                    }
                                    const double maxLyrX = (std::max)(mLeft + 2.0, sysRight - estW - 2.0);
                                    lyrX = std::clamp(lyrX, mLeft + 2.0, maxLyrX);
                                    lastLyricRightByTrack[ti] = lyrX + estW;
                                    bucket.texts.push_back(TextItem{
                                        wLyr,
                                        Z(lyrX), Z(curY + sl.lyricOff), Z(estW + 8.0), (std::max)(10.5f, Z(11.5)), 0, false, false, false, 3, false, nullptr,
                                    });
                                }
                            }

                            // 附点（由统一 NoteValue.dots 驱动；自上而下放置，线上音符移入相邻间并避让二度碰撞）
                            if (!cc.isGrace) {
                                std::unordered_set<int> usedDotSteps;
                                const double dotBaseX = cc.x + maxHeadRightOff + (anyWhole ? 9.8 : 8.6);
                                for (size_t ri = cc.spelled.size(); ri-- > 0;) {
                                    const auto& sn = cc.spelled[ri];
                                    const int dots = sn.seg->nv.dots;
                                    if (dots <= 0) continue;
                                    double dotY = sn.ny - 1.0;
                                    if (clef != "PERC") {
                                        const int sfb = sn.dia - bottomDia;
                                        int dStep = sfb;
                                        if ((sfb & 1) == 0) {
                                            dStep = sfb + 1;
                                            if (usedDotSteps.count(dStep) > 0 && usedDotSteps.count(sfb - 1) == 0) {
                                                dStep = sfb - 1;
                                            }
                                        }
                                        usedDotSteps.insert(dStep);
                                        dotY = (stY + kStaffH) - static_cast<double>(dStep) * (kLineGap * 0.5);
                                    }
                                    for (int di = 0; di < dots; ++di) {
                                        bucket.heads.push_back(NoteheadItem{
                                            Z(dotBaseX + static_cast<double>(di) * 4.6), Z(dotY),
                                            Z(1.65), Z(1.65), false,
                                            sn.seg->onsetTick, sn.seg->onsetTick + sn.seg->durTick
                                        });
                                    }
                                }
                            }
                        }

                        // 同拍空心/实心音符共存时反向符干，避免多声部符干重合
                        for (size_t i = 0; i < cols.size(); ++i) {
                            if (cols[i].voiceKind != 1 || cols[i].isGrace) continue;
                            for (size_t j = 0; j < cols.size(); ++j) {
                                if (cols[j].voiceKind == 2 && !cols[j].isGrace && cols[j].onsetTick == cols[i].onsetTick) {
                                    cols[i].stemUp = (cols[i].sumY / cols[i].spelled.size()) < (cols[j].sumY / cols[j].spelled.size());
                                    cols[i].stemX = cols[i].stemUp ? (cols[i].x + 4.3) : (cols[i].x - 4.3);
                                    cols[i].stemTipY = cols[i].stemUp ? (cols[i].minY - 25.0) : (cols[i].maxY + 25.0);
                                    break;
                                }
                            }
                        }

                        auto drawSingleStemAndFlag = [&](const ChordCol& c0) {
                            if (c0.voiceKind == 0) return;
                            const double baseY = c0.stemUp ? c0.maxY : c0.minY;
                            bucket.lines.push_back(LineItem{
                                Z(c0.stemX), Z(baseY), Z(c0.stemX), Z(c0.stemTipY),
                                (std::max)(0.95f, Z(c0.isGrace ? 0.9 : 1.15)), false
                            });
                            if (c0.beamCount <= 0) return;
                            if (!smuflFont_.empty()) {
                                const wchar_t* fg = c0.stemUp ? L"\xE240" : L"\xE241";
                                if (c0.beamCount == 2) fg = c0.stemUp ? L"\xE242" : L"\xE243";
                                else if (c0.beamCount >= 3) fg = c0.stemUp ? L"\xE244" : L"\xE245";
                                bucket.glyphs.push_back(GlyphItem{
                                    fg, Z(c0.stemX), Z(c0.stemTipY), Z(kStaffH * (c0.isGrace ? 0.72 : 1.0)), false, false
                                });
                            } else {
                                const double fy = c0.stemTipY;
                                const double d = c0.stemUp ? 1.0 : -1.0;
                                const double fs = c0.isGrace ? 0.72 : 1.0;
                                for (int fl = 0; fl < (std::min)(3, c0.beamCount); ++fl) {
                                    bucket.lines.push_back(LineItem{
                                        Z(c0.stemX), Z(fy + d * fl * 5.0 * fs),
                                        Z(c0.stemX + 7.2 * fs), Z(fy + d * (9.5 + fl * 5.0) * fs),
                                        (std::max)(1.3f, Z(1.7 * fs)), false
                                    });
                                }
                            }
                        };

                        // 二分音符与倚音独立绘符干；实心音符按拍分组自动连杠（含附点八分+十六分、半连杠、跨休止符断开）
                        std::vector<size_t> filledIdx;
                        filledIdx.reserve(cols.size());
                        for (size_t i = 0; i < cols.size(); ++i) {
                            if (cols[i].voiceKind == 0) continue;
                            if (cols[i].voiceKind == 1 || cols[i].isGrace) {
                                drawSingleStemAndFlag(cols[i]);
                            } else {
                                filledIdx.push_back(i);
                            }
                        }

                        size_t fi = 0;
                        while (fi < filledIdx.size()) {
                            auto& c0 = cols[filledIdx[fi]];
                            if (c0.beamCount > 0) {
                                const int beatIdx = (c0.onsetTick - m.startTick) / beamGroupTicks;
                                size_t fj = fi + 1;
                                while (fj < filledIdx.size()) {
                                    const auto& prevC = cols[filledIdx[fj - 1]];
                                    const auto& curC = cols[filledIdx[fj]];
                                    if (curC.beamCount <= 0) break;
                                    if (((curC.onsetTick - m.startTick) / beamGroupTicks) != beatIdx) break;
                                    // 遇休止符间隙时断开连杠
                                    if (curC.onsetTick > prevC.maxEndTick + kTPQ / 12) break;
                                    if ((curC.x - prevC.x) > 150.0) break;
                                    ++fj;
                                }
                                if (fj - fi >= 2) {
                                    int upVotes = 0;
                                    int maxBeams = 1;
                                    double maxAbove = 0.0;
                                    double maxBelow = 0.0;
                                    for (size_t k = fi; k < fj; ++k) {
                                        const auto& ck = cols[filledIdx[k]];
                                        upVotes += ck.stemUp ? 1 : -1;
                                        maxBeams = (std::max)(maxBeams, ck.beamCount);
                                        maxAbove = (std::max)(maxAbove, midLineY - ck.minY);
                                        maxBelow = (std::max)(maxBelow, ck.maxY - midLineY);
                                    }
                                    bool grpUp = (upVotes >= 0);
                                    if (maxAbove > maxBelow + 1.0) grpUp = false;
                                    else if (maxBelow > maxAbove + 1.0) grpUp = true;

                                    const double minClear = (maxBeams >= 3) ? 31.0 : ((maxBeams == 2) ? 26.0 : 21.0);
                                    const double xA = grpUp ? (cols[filledIdx[fi]].x + 4.3) : (cols[filledIdx[fi]].x - 4.3);
                                    const double xB = grpUp ? (cols[filledIdx[fj - 1]].x + 4.3) : (cols[filledIdx[fj - 1]].x - 4.3);
                                    double yStart = grpUp ? (cols[filledIdx[fi]].minY - minClear - 3.5) : (cols[filledIdx[fi]].maxY + minClear + 3.5);
                                    double yEnd = grpUp ? (cols[filledIdx[fj - 1]].minY - minClear - 3.5) : (cols[filledIdx[fj - 1]].maxY + minClear + 3.5);
                                    const double maxSlope = (std::min)(10.0, (xB - xA) * 0.24);
                                    if (std::abs(yEnd - yStart) > maxSlope) {
                                        const bool slopeDown = (yEnd > yStart);
                                        const double mid = (yStart + yEnd) * 0.5;
                                        yStart = mid + (slopeDown ? -maxSlope * 0.5 : maxSlope * 0.5);
                                        yEnd = mid + (slopeDown ? maxSlope * 0.5 : -maxSlope * 0.5);
                                    }
                                    for (size_t k = fi; k < fj; ++k) {
                                        const auto& ck = cols[filledIdx[k]];
                                        const double sx = grpUp ? (ck.x + 4.3) : (ck.x - 4.3);
                                        const double u = (xB > xA + 0.1) ? ((sx - xA) / (xB - xA)) : 0.0;
                                        const double by = yStart + (yEnd - yStart) * u;
                                        if (grpUp && by > ck.minY - minClear) {
                                            const double d = by - (ck.minY - minClear);
                                            yStart -= d; yEnd -= d;
                                        } else if (!grpUp && by < ck.maxY + minClear) {
                                            const double d = (ck.maxY + minClear) - by;
                                            yStart += d; yEnd += d;
                                        }
                                    }
                                    if (grpUp && (std::max)(yStart, yEnd) > midLineY) {
                                        const double d = (std::max)(yStart, yEnd) - midLineY;
                                        yStart -= d; yEnd -= d;
                                    } else if (!grpUp && (std::min)(yStart, yEnd) < midLineY) {
                                        const double d = midLineY - (std::min)(yStart, yEnd);
                                        yStart += d; yEnd += d;
                                    }

                                    auto beamYAt = [&](double x) noexcept -> double {
                                        const double u = (xB > xA + 0.1) ? ((x - xA) / (xB - xA)) : 0.0;
                                        return yStart + (yEnd - yStart) * u;
                                    };
                                    auto emitBeamSeg = [&](double lx, double rx, double yOff, double thick) {
                                        const double dir = grpUp ? 1.0 : -1.0;
                                        const double y1 = beamYAt(lx) + dir * yOff;
                                        const double y2 = beamYAt(rx) + dir * yOff;
                                        bucket.beams.push_back(BeamQuad{
                                            D2D1::Point2F(Z(lx), Z(y1)),
                                            D2D1::Point2F(Z(rx), Z(y2)),
                                            D2D1::Point2F(Z(rx), Z(y2 + dir * thick)),
                                            D2D1::Point2F(Z(lx), Z(y1 + dir * thick)),
                                        });
                                    };

                                    for (size_t k = fi; k < fj; ++k) {
                                        auto& ck = cols[filledIdx[k]];
                                        ck.stemUp = grpUp;
                                        const double sx = grpUp ? (ck.x + 4.3) : (ck.x - 4.3);
                                        ck.stemX = sx;
                                        ck.stemTipY = beamYAt(sx);
                                        const double baseY = grpUp ? ck.maxY : ck.minY;
                                        bucket.lines.push_back(LineItem{Z(sx), Z(baseY), Z(sx), Z(ck.stemTipY), (std::max)(1.0f, Z(1.15)), false});
                                    }

                                    const double stemHalf = 0.55;
                                    emitBeamSeg(xA - stemHalf, xB + stemHalf, 0.0, 3.9);

                                    // 十六分/三十二分副连杠与孤立音符半连杠（beamlet）
                                    for (int lvl = 1; lvl < maxBeams && lvl <= 2; ++lvl) {
                                        const double yOff = static_cast<double>(lvl) * 6.4;
                                        const double subThick = 3.1;
                                        size_t k = fi;
                                        while (k < fj) {
                                            if (cols[filledIdx[k]].beamCount <= lvl) {
                                                ++k;
                                                continue;
                                            }
                                            size_t rEnd = k + 1;
                                            while (rEnd < fj && cols[filledIdx[rEnd]].beamCount > lvl) ++rEnd;
                                            if (rEnd - k >= 2) {
                                                const double sx1 = grpUp ? (cols[filledIdx[k]].x + 4.3) : (cols[filledIdx[k]].x - 4.3);
                                                const double sx2 = grpUp ? (cols[filledIdx[rEnd - 1]].x + 4.3) : (cols[filledIdx[rEnd - 1]].x - 4.3);
                                                emitBeamSeg(sx1 - stemHalf, sx2 + stemHalf, yOff, subThick);
                                            } else {
                                                const auto& ck = cols[filledIdx[k]];
                                                const double sx = grpUp ? (ck.x + 4.3) : (ck.x - 4.3);
                                                bool pointRight = false;
                                                if (k == fi) {
                                                    pointRight = true;
                                                } else if (k + 1 == fj) {
                                                    pointRight = false;
                                                } else {
                                                    const int subUnit = (std::max)(kTPQ / 4, kTPQ / (1 << lvl));
                                                    const int curSub = (ck.onsetTick - m.startTick) / subUnit;
                                                    const int prevSub = (cols[filledIdx[k - 1]].onsetTick - m.startTick) / subUnit;
                                                    const int nextSub = (cols[filledIdx[k + 1]].onsetTick - m.startTick) / subUnit;
                                                    if (curSub == prevSub && curSub != nextSub) pointRight = false;
                                                    else if (curSub == nextSub && curSub != prevSub) pointRight = true;
                                                    else {
                                                        const int dl = ck.onsetTick - cols[filledIdx[k - 1]].onsetTick;
                                                        const int dr = cols[filledIdx[k + 1]].onsetTick - ck.onsetTick;
                                                        pointRight = (dr < dl);
                                                    }
                                                }
                                                const double neighborDx = pointRight
                                                                              ? (cols[filledIdx[k + 1]].x - ck.x)
                                                                              : (ck.x - cols[filledIdx[k - 1]].x);
                                                const double stubLen = std::clamp(neighborDx * 0.44, 5.2, 9.2);
                                                if (pointRight) emitBeamSeg(sx - stemHalf, sx + stubLen, yOff, subThick);
                                                else emitBeamSeg(sx - stubLen, sx + stemHalf, yOff, subThick);
                                            }
                                            k = rEnd;
                                        }
                                    }
                                    fi = fj;
                                    continue;
                                }
                            }
                            drawSingleStemAndFlag(c0);
                            ++fi;
                        }

                        // 记录跨小节/复合时值延音线端点（使用最终确定后的符干方向）
                        for (const auto& cc : cols) {
                            if (cc.isGrace) continue;
                            for (const auto& sn : cc.spelled) {
                                if (!sn.seg->tieLeft && !sn.seg->tieRight) continue;
                                sysTieEndpoints.push_back(TieEndpoint{
                                    ti, stIdx, sn.seg->midi,
                                    sn.seg->onsetTick, sn.seg->onsetTick + sn.seg->durTick,
                                    cc.x + sn.xOff, sn.ny, cc.stemUp,
                                    noteLeft, mRight,
                                    sn.seg->tieLeft, sn.seg->tieRight,
                                });
                            }
                        }
                        // 记录本谱表音符列外包盒，供力度记号做局部避让
                        if (stIdx < 2) {
                            staffNoteBoxes[stIdx].reserve(cols.size());
                            for (const auto& cc : cols) {
                                const double padX = cc.isGrace ? 6.0 : 8.5;
                                const double padY = cc.isGrace ? 3.5 : 4.5;
                                double topY = cc.minY - padY;
                                double botY = cc.maxY + padY;
                                if (cc.voiceKind != 0) {
                                    topY = (std::min)(topY, cc.stemTipY - 1.5);
                                    botY = (std::max)(botY, cc.stemTipY + 1.5);
                                }
                                staffNoteBoxes[stIdx].push_back(StaffNoteBox{cc.x - padX, cc.x + padX, topY, botY});
                            }
                        }
                    }

                    // 表达映射演奏法标注（来自共享 ArticulationContext，位于本轨顶谱表上方）
                    for (const auto& [atk, atxt] : sl.track->articulations) {
                        if (atk < m.startTick || atk >= m.endTick) continue;
                        bucket.texts.push_back(TextItem{
                            ReaperBridge::Utf8ToWide(atxt),
                            Z(tickToLogicX(atk)), Z(curY + sl.staff0Off - 14.5), Z(68.0), (std::max)(10.0f, Z(11.0)), 0, false, true, true, 1, false, nullptr,
                        });
                    }

                    // 力度与踏板标注（钢琴力度居中于高低音谱表之间并避让邻近音符/加线/符干，Ped. 位于动态低音避让线之下）
                    if (prefs_.showDynamics) {
                        constexpr double kDynH = 13.5;
                        for (const auto& [dtk, dtxt] : sl.track->dynamics) {
                            if (dtk < m.startTick || dtk >= m.endTick) continue;
                            const double dx = tickToLogicX(dtk);
                            const double estW = (std::max)(12.0, static_cast<double>(dtxt.size()) * 7.5);
                            double dy = curY + sl.dynamicOff - 1.0;
                            if (sl.track->isGrandStaff) {
                                double topLimit = curY + sl.staff0Off + kStaffH + 2.0;
                                double botLimit = curY + sl.staff1Off - 2.0;
                                for (const auto& nb : staffNoteBoxes[0]) {
                                    if (nb.right >= dx - 2.0 && nb.left <= dx + estW + 2.0) {
                                        topLimit = (std::max)(topLimit, nb.bot + 2.5);
                                    }
                                }
                                for (const auto& nb : staffNoteBoxes[1]) {
                                    if (nb.right >= dx - 2.0 && nb.left <= dx + estW + 2.0) {
                                        botLimit = (std::min)(botLimit, nb.top - 2.5);
                                    }
                                }
                                if (topLimit + kDynH <= botLimit) {
                                    dy = std::clamp(dy, topLimit, botLimit - kDynH);
                                } else {
                                    dy = topLimit + (botLimit - topLimit - kDynH) * 0.5;
                                }
                            } else {
                                for (const auto& nb : staffNoteBoxes[0]) {
                                    if (nb.right >= dx - 2.0 && nb.left <= dx + estW + 2.0) {
                                        dy = (std::max)(dy, nb.bot + 3.0);
                                    }
                                }
                            }
                            bucket.texts.push_back(TextItem{
                                ReaperBridge::Utf8ToWide(dtxt),
                                Z(dx), Z(dy), Z(48.0), (std::max)(11.5f, Z(12.5)), 0, true, true, true, 0, false, nullptr,
                            });
                        }
                    }
                    if (prefs_.showPedals) {
                        for (const auto& [ps, pe] : sl.track->pedals) {
                            if (ps >= m.startTick && ps < m.endTick) {
                                bucket.texts.push_back(TextItem{
                                    L"Ped.", Z(tickToLogicX(ps)), Z(curY + sl.pedalOff), Z(44.0), (std::max)(10.5f, Z(11.5)), 0, false, true, true, 1, false, nullptr,
                                });
                            }
                        }
                    }
                }

                // 贯通全部谱表的小节线（终小节画双粗终线）
                const bool isLastMeasure = (mi + 1 == numMeasures);
                const float bx = Z(mRight);
                if (isLastMeasure) {
                    bucket.lines.push_back(LineItem{bx - Z(4.5), Z(sysTopStaffY), bx - Z(4.5), Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(2.8f, Z(3.2)), false});
                } else {
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                }
            }

            // 生成本系统内的延音线（含跨行折断时的起/止半弧）
            if (!sysTieEndpoints.empty()) {
                std::vector<bool> matchedLeft(sysTieEndpoints.size(), false);
                for (size_t i = 0; i < sysTieEndpoints.size(); ++i) {
                    const auto& src = sysTieEndpoints[i];
                    if (!src.tieRight) continue;
                    size_t bestJ = sysTieEndpoints.size();
                    int bestDiff = 17;
                    for (size_t j = 0; j < sysTieEndpoints.size(); ++j) {
                        if (j == i || matchedLeft[j]) continue;
                        const auto& dst = sysTieEndpoints[j];
                        if (!dst.tieLeft || dst.ti != src.ti || dst.stIdx != src.stIdx || dst.midi != src.midi) continue;
                        const int diff = std::abs(dst.tick - src.endTick);
                        if (diff < bestDiff) {
                            bestDiff = diff;
                            bestJ = j;
                        }
                    }
                    if (bestJ < sysTieEndpoints.size() && sysTieEndpoints[bestJ].x > src.x + 2.0) {
                        matchedLeft[bestJ] = true;
                        bucket.ties.push_back(TieItem{
                            Z(src.x + 5.2), Z(src.y),
                            Z(sysTieEndpoints[bestJ].x - 5.2), Z(sysTieEndpoints[bestJ].y),
                            !src.stemUp
                        });
                    } else {
                        bucket.ties.push_back(TieItem{
                            Z(src.x + 5.2), Z(src.y),
                            Z((std::max)(src.x + 12.0, src.mRight - 1.5)), Z(src.y),
                            !src.stemUp
                        });
                    }
                }
                for (size_t j = 0; j < sysTieEndpoints.size(); ++j) {
                    if (matchedLeft[j] || !sysTieEndpoints[j].tieLeft) continue;
                    const auto& dst = sysTieEndpoints[j];
                    const double lx = (std::max)(dst.noteLeft - 6.0, dst.x - 16.0);
                    if (dst.x - 5.2 > lx + 2.0) {
                        bucket.ties.push_back(TieItem{
                            Z(lx), Z(dst.y), Z(dst.x - 5.2), Z(dst.y), !dst.stemUp
                        });
                    }
                }
            }

            CompileSystemGeometries(bucket);
            systems_.push_back(std::move(bucket));
            curY += sysTotalH + kSystemGap;
        }

        // 收尾最后一页并预编译标题与页码文本布局
        const double finalPageBot = (prefs_.layout == VerticalScoreLayout::PagedDorico)
                                        ? (pageTopY + pageLogicH)
                                        : (curY + kPageMarginBottom);
        finishPage(finalPageBot);

        const float sc = static_cast<float>(scale_);
        if (!titleW_.empty() && !pages_.empty()) {
            const float titleW = (std::max)(40.0f, (pages_.front().right - pages_.front().left) - 40.0f * sc);
            titleLayout_ = CreateLayoutForText(titleW_, titleW, 38.0f * sc, (std::max)(16.0f, 22.0f * sc),
                                               1, true, false, true, true);
        }
        if (prefs_.layout == VerticalScoreLayout::PagedDorico) {
            const int totalPages = static_cast<int>(pages_.size());
            for (auto& pg : pages_) {
                wchar_t pnum[32] = {};
                std::swprintf(pnum, 32, L"%d / %d", pg.pageNum, totalPages);
                const float boxW = (std::max)(40.0f, (pg.right - pg.left) - 24.0f * sc);
                pg.numLayout = CreateLayoutForText(pnum, boxW, 24.0f * sc, (std::max)(10.5f, 11.5f * sc),
                                                   2, false, false, false, false);
            }
        }

        docW_ = Z(pageLogicW + kPageDeskPad * 2.0);
        docH_ = Z(finalPageBot + kPageDeskPad);
        ++layoutVersion_;
        // 布局重建后立即重算播放头与当前小节高亮，避免缩放/重开后消失
        if (playheadValid_ || playPosSec_ >= 0.0) {
            UpdatePlayhead(playPosSec_, isPlaying_);
        }
        (void)sysInnerH;
    }

    HWND hwnd_ = nullptr;
    HMODULE d2dMod_ = nullptr;
    HMODULE dwriteMod_ = nullptr;
    ID2D1Factory* d2dFactory_ = nullptr;
    IDWriteFactory* dwriteFactory_ = nullptr;
    IDWriteRenderingParams* textRenderParams_ = nullptr;
    ID2D1HwndRenderTarget* rt_ = nullptr;
    ID2D1SolidColorBrush* brush_ = nullptr;
    IDWriteTextLayout* titleLayout_ = nullptr;
    IDWriteTextLayout* emptyLayout_ = nullptr;
    std::map<FmtKey, IDWriteTextFormat*> fmtCache_;
    std::map<GlyphLayoutKey, GlyphLayoutEntry> glyphLayoutCache_;
    std::wstring smuflFont_;

    const LiveScoreSnapshot* doc_ = nullptr;
    VerticalScorePrefs prefs_;
    std::wstring titleW_;
    double zoom_ = 1.0;
    double dpiScale_ = 1.0;
    double scale_ = 1.0;
    double lastPageLogicW_ = 0.0;
    float viewW_ = 1000.0f;
    float viewH_ = 700.0f;
    float scrollX_ = 0.0f;
    float scrollY_ = 0.0f;
    uint64_t layoutVersion_ = 0;
    float centerOffsetX_ = 0.0f;
    float docW_ = 1000.0f;
    float docH_ = 800.0f;
    bool scrollHovered_ = false;
    bool scrollDragging_ = false;

    std::vector<PageRect> pages_;
    std::vector<SystemBucket> systems_;
    std::unordered_map<int, MeasureBox> measureBoxes_;

    bool playheadValid_ = false;
    bool isPlaying_ = false;
    double playPosSec_ = 0.0;
    int curMeasure_ = 0;
    int curTick_ = 0;
    float playheadX_ = 0.0f;
    float playheadTop_ = 0.0f;
    float playheadBot_ = 0.0f;
    double loopStartSec_ = 0.0;
    double loopEndSec_ = 0.0;
    bool builtinLayoutDirty_ = true;
    PdfScoreRenderer pdfRenderer_;
};

// ============================================================================
// 原生 REAPER 乐谱视图就地 Hook 宿主管理器
// ============================================================================
struct VerticalHookState {
    std::mutex mutex;
    VerticalScorePrefs prefs;
    bool canvasClsReg = false;

    HWND hookedEditor = nullptr;
    HWND hookedMidiView = nullptr;
    HWND canvasHwnd = nullptr;
    bool canvasVisible = false;
    bool midiViewHadClipChildren = false;
    bool midiViewClipApplied = false;

    std::unique_ptr<VerticalScoreRenderer> renderer;
    LiveScoreSnapshot liveDoc;
    std::unordered_set<std::string> hiddenTrackGuids;

    ReaProject* lastProject = nullptr;
    int lastProjStateCount = -2;
    uint64_t lastHarmonyVer = 0;
    uint64_t lastHarmonyTimelineVer = 0;
    uint64_t lastArtVer = 0;
    std::vector<MediaItem_Take*> lastVisibleTakes;
    bool lastFollowTrackList = true;
    ULONGLONG pendingRebuildSinceMs = 0;
    ULONGLONG prefsSaveDueMs = 0;
    bool forceRebuild = true;

    float scrollX = 0.0f;
    float scrollY = 0.0f;
    bool draggingLoop = false;
    double dragStartSec = 0.0;
    bool draggingScrollbar = false;
    bool hoveringScrollbar = false;
    bool trackingMouseLeave = false;
    float scrollbarGrabOffsetY = 0.0f;

    double lastDrawnSec = -1.0;
    bool lastDrawnPlaying = false;
    ULONGLONG lastManualScrollMs = 0;
    bool autoScrollActive = false;
    float autoScrollTargetY = 0.0f;
    ULONGLONG lastAutoScrollTickMs = 0;
    uint64_t lastAutoScrollLayoutVer = 0;
    bool lastTickPlaying = false;
    bool lastPdfBusyBarDrawn = false;
    ULONGLONG lastBusyBarPaintMs = 0;
    bool liveDocIsFull = false;
    std::atomic<bool> pdfPageInvalidatePosted{false};

    ReaProject* pdfSyncedProject = nullptr;
    std::string activePdfCacheKey;
    std::wstring activePdfSourcePath;
    std::string activePdfSourceMode; // "file" | "reaper_midi"
    uint64_t activePdfReqId = 0;
    bool pdfAutoTriggeredForProject = false;
    bool hasPendingPdfResult = false;
    MuseScoreRenderResult pendingPdfResult;

    uint64_t timerToken = 0;
    EventBus::Token modeEvtToken = 0;
    EventBus::Token takesEvtToken = 0;
    EventBus::Token harmEvtToken = 0;
    EventBus::Token harmScaleEvtToken = 0;
    EventBus::Token artEvtToken = 0;
    std::function<void()> onImportCb;

    struct EditorOpenGuard {
        ULONGLONG firstSeenMs = 0;
        bool handled = false;
        bool suppressNotation = false;
        bool notationAttempted = false;
        bool forcePosted = false;
        int restoreModeCmd = 0;
        MediaTrack* lastTrack = nullptr;
        bool hasLastTrack = false;
        bool lastTrackWasScore = false;
        HWND scoreView = nullptr;
        HWND midiView = nullptr;
        HWND pianoView = nullptr;
    };
    std::unordered_map<HWND, EditorOpenGuard> seenEditors;
    std::atomic<ULONGLONG> allowNotationUntilMs{0};
    int lastNormalModeCmd = kMidiCmdModePianoRoll; // 普通 MIDI 轨最近一次模式（跟随 REAPER）
    int lastScoreModeCmd = kMidiCmdModeNotation;   // 导入乐谱轨最近一次模式（默认乐谱视图）
    bool scorePollutedEditor = false;              // 单工程编辑器是否曾被导入乐谱轨切入乐谱模式
    bool inInternalModeSwitch = false;
    bool preCmdHookRegistered = false;
    bool postCmdHookRegistered = false;
    HHOOK cbtHook = nullptr;
};

VerticalHookState g_vh;

constexpr ULONGLONG kNewEditorPianoRollGuardMs = 450;

bool IsModeCommand(int cmd) noexcept {
    return cmd == kMidiCmdModePianoRoll || cmd == kMidiCmdModeNamedNotes ||
           cmd == kMidiCmdModeEventList || cmd == kMidiCmdModeNotation;
}

MediaTrack* GetEditorActiveTrack(HWND ed) noexcept {
    if (!ed || !IsWindow(ed) || !MIDIEditor_GetTake || !GetMediaItemTake_Track) return nullptr;
    MediaItem_Take* tk = MIDIEditor_GetTake(ed);
    return tk ? GetMediaItemTake_Track(tk) : nullptr;
}

bool IsSelectedTargetScoreTrack() noexcept {
    if (!CountSelectedMediaItems || !GetSelectedMediaItem || !GetMediaItem_Track) return false;
    const int cnt = CountSelectedMediaItems(nullptr);
    for (int i = 0; i < cnt; ++i) {
        MediaItem* item = GetSelectedMediaItem(nullptr, i);
        if (!item) continue;
        MediaItem_Take* tk = GetActiveTake ? GetActiveTake(item) : nullptr;
        if (tk && TakeIsMIDI && !TakeIsMIDI(tk)) continue;
        return IsScoreImportedTrack(GetMediaItem_Track(item));
    }
    return false;
}

bool IsNotationOpenAllowed() noexcept {
    const ULONGLONG until = g_vh.allowNotationUntilMs.load(std::memory_order_acquire);
    return until != 0 && GetTickCount64() <= until;
}

void PruneDeadSeenEditors() {
    for (auto it = g_vh.seenEditors.begin(); it != g_vh.seenEditors.end(); ) {
        if (!it->first || !IsWindow(it->first)) {
            it = g_vh.seenEditors.erase(it);
        } else {
            ++it;
        }
    }
}

void MarkEditorGuardHandled(HWND ed) {
    if (!ed || !IsWindow(ed)) return;
    auto& guard = g_vh.seenEditors[ed];
    if (guard.firstSeenMs == 0) guard.firstSeenMs = GetTickCount64();
    guard.handled = true;
    guard.suppressNotation = false;
    guard.notationAttempted = false;
    guard.forcePosted = false;
    guard.restoreModeCmd = 0;
}

void ArmEditorSuppression(HWND ed, int restoreCmd) {
    if (!ed || !IsWindow(ed)) return;
    auto& guard = g_vh.seenEditors[ed];
    guard.firstSeenMs = GetTickCount64();
    guard.handled = false;
    guard.suppressNotation = (restoreCmd != 0 && restoreCmd != kMidiCmdModeNotation);
    guard.notationAttempted = false;
    guard.forcePosted = false;
    guard.restoreModeCmd = restoreCmd;
}

bool IsEditorInNotationMode(HWND ed, HWND knownScoreView = nullptr) noexcept {
    if (!ed || !IsWindow(ed)) return false;
    if (knownScoreView && IsWindow(knownScoreView) && IsWindowVisible(knownScoreView)) return true;
    if (MIDIEditor_GetMode && MIDIEditor_GetMode(ed) == 4) return true;
    if (MIDIEditor_GetActive && MIDIEditor_GetActive() == ed &&
        GetToggleCommandStateEx && GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeNotation) == 1) {
        return true;
    }
    return false;
}

int QueryEditorModeCmd(HWND ed, HWND knownScoreView = nullptr) noexcept {
    if (!ed || !IsWindow(ed)) return kMidiCmdModePianoRoll;
    if (IsEditorInNotationMode(ed, knownScoreView)) return kMidiCmdModeNotation;
    if (MIDIEditor_GetActive && MIDIEditor_GetActive() == ed && GetToggleCommandStateEx) {
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeEventList) == 1) return kMidiCmdModeEventList;
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModeNamedNotes) == 1) return kMidiCmdModeNamedNotes;
        if (GetToggleCommandStateEx(kMidiSectionId, kMidiCmdModePianoRoll) == 1) return kMidiCmdModePianoRoll;
    }
    if (MIDIEditor_GetMode) {
        const int m = MIDIEditor_GetMode(ed);
        if (m == 1 || m == 2) return kMidiCmdModeEventList;
    }
    return kMidiCmdModePianoRoll;
}

bool ShouldSuppressNotationOverlay(HWND ed) {
    if (!ed || !IsWindow(ed) || IsNotationOpenAllowed()) return false;
    if (IsScoreImportedTrack(GetEditorActiveTrack(ed))) return false;
    auto it = g_vh.seenEditors.find(ed);
    if (it == g_vh.seenEditors.end()) return false;
    if (it->second.handled || !it->second.suppressNotation) return false;
    if (it->second.notationAttempted) return true;
    return (GetTickCount64() - it->second.firstSeenMs) <= kNewEditorPianoRollGuardMs;
}

bool ShouldKeepMidiViewVisible(HWND ed) {
    if (!ShouldSuppressNotationOverlay(ed)) return false;
    auto it = g_vh.seenEditors.find(ed);
    if (it != g_vh.seenEditors.end() && it->second.restoreModeCmd == kMidiCmdModeEventList) return false;
    if (it != g_vh.seenEditors.end() && it->second.notationAttempted) return true;
    return IsEditorInNotationMode(ed);
}

bool ApplyEditorModeCmd(HWND ed, int cmd) {
    if (!ed || !IsWindow(ed) || !MIDIEditor_OnCommand || !IsModeCommand(cmd)) return false;
    if (g_vh.inInternalModeSwitch) return false;
    g_vh.inInternalModeSwitch = true;
    MIDIEditor_OnCommand(ed, cmd);
    g_vh.inInternalModeSwitch = false;
    return true;
}

void RecordUserModeChoice(HWND ed, int cmd) {
    if (g_vh.inInternalModeSwitch || !IsModeCommand(cmd)) return;
    MediaTrack* tr = GetEditorActiveTrack(ed);
    if (IsScoreImportedTrack(tr)) {
        g_vh.lastScoreModeCmd = cmd;
        if (cmd == kMidiCmdModeNotation) {
            g_vh.scorePollutedEditor = true;
            NativeNotationVerticalHook::AllowNextNotationOpen(600);
            MarkEditorGuardHandled(ed);
        }
    } else if (tr != nullptr) {
        g_vh.lastNormalModeCmd = cmd;
        g_vh.scorePollutedEditor = false;
        if (cmd == kMidiCmdModeNotation) {
            NativeNotationVerticalHook::AllowNextNotationOpen(600);
            MarkEditorGuardHandled(ed);
        }
    }
}

void ScheduleRestoreNormalMode(HWND ed) {
    if (!ed || !IsWindow(ed)) return;
    auto& guard = g_vh.seenEditors[ed];
    const int targetCmd = guard.restoreModeCmd ? guard.restoreModeCmd : g_vh.lastNormalModeCmd;
    if (targetCmd == kMidiCmdModeNotation) {
        MarkEditorGuardHandled(ed);
        return;
    }
    if (guard.firstSeenMs == 0) guard.firstSeenMs = GetTickCount64();
    guard.notationAttempted = true;
    if (targetCmd == kMidiCmdModePianoRoll || targetCmd == kMidiCmdModeNamedNotes) {
        if (guard.midiView && IsWindow(guard.midiView) && !IsWindowVisible(guard.midiView)) {
            ShowWindow(guard.midiView, SW_SHOWNA);
        }
        if (guard.pianoView && IsWindow(guard.pianoView) && !IsWindowVisible(guard.pianoView)) {
            ShowWindow(guard.pianoView, SW_SHOWNA);
        }
    }
    if (!guard.forcePosted) {
        guard.forcePosted = true;
        // PostMessageW 优先级高于 WM_PAINT，可在首帧绘制前无重入地恢复普通轨模式
        PostMessageW(ed, kMsgForcePianoRoll, 0, 0);
    }
}

LRESULT CALLBACK EditorGuardSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR /*ref*/) {
    if (msg == kMsgForcePianoRoll) {
        auto it = g_vh.seenEditors.find(hwnd);
        if (it != g_vh.seenEditors.end()) {
            const int targetCmd = it->second.restoreModeCmd ? it->second.restoreModeCmd : g_vh.lastNormalModeCmd;
            it->second.forcePosted = false;
            if (!IsNotationOpenAllowed() && !IsScoreImportedTrack(GetEditorActiveTrack(hwnd)) &&
                targetCmd != kMidiCmdModeNotation &&
                (it->second.notationAttempted || IsEditorInNotationMode(hwnd, it->second.scoreView))) {
                ApplyEditorModeCmd(hwnd, targetCmd);
                g_vh.scorePollutedEditor = false;
            }
            MarkEditorGuardHandled(hwnd);
        }
        return 0;
    }
    if (msg == WM_COMMAND && IsModeCommand(static_cast<int>(LOWORD(wp)))) {
        RecordUserModeChoice(hwnd, static_cast<int>(LOWORD(wp)));
    } else if (msg == WM_CLOSE) {
        // 仅当关闭导入乐谱轨且处于乐谱模式时静默恢复普通轨模式，避免污染单工程编辑器
        MediaTrack* tr = GetEditorActiveTrack(hwnd);
        if (IsScoreImportedTrack(tr) && IsEditorInNotationMode(hwnd)) {
            if (g_vh.lastNormalModeCmd != kMidiCmdModeNotation) {
                SendMessageW(hwnd, WM_SETREDRAW, FALSE, 0);
                ApplyEditorModeCmd(hwnd, g_vh.lastNormalModeCmd);
                g_vh.scorePollutedEditor = false;
            } else {
                g_vh.scorePollutedEditor = true;
            }
        }
    } else if (msg == WM_NCDESTROY) {
        g_vh.seenEditors.erase(hwnd);
        RemoveWindowSubclass(hwnd, EditorGuardSubclassProc, uid);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK ScoreViewSuppressSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR /*ref*/) {
    HWND ownerEditor = GetParent(hwnd);
    if (msg == WM_NCDESTROY) {
        auto it = g_vh.seenEditors.find(ownerEditor);
        if (it != g_vh.seenEditors.end() && it->second.scoreView == hwnd) {
            it->second.scoreView = nullptr;
        }
        RemoveWindowSubclass(hwnd, ScoreViewSuppressSubclassProc, uid);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (ShouldSuppressNotationOverlay(ownerEditor)) {
        if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
            auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
            if ((pos->flags & SWP_SHOWWINDOW) != 0) {
                pos->flags &= ~SWP_SHOWWINDOW;
                pos->flags |= SWP_NOZORDER | SWP_NOACTIVATE;
                ScheduleRestoreNormalMode(ownerEditor);
            }
            return DefSubclassProc(hwnd, msg, wp, lp);
        }
        if (msg == WM_SHOWWINDOW && wp == TRUE) {
            ScheduleRestoreNormalMode(ownerEditor);
            return 0;
        }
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
    return DefSubclassProc(hwnd, msg, wp, lp);
}

LRESULT CALLBACK MidiViewKeepVisibleSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR uid, DWORD_PTR /*ref*/) {
    HWND ownerEditor = GetParent(hwnd);
    if (msg == WM_NCDESTROY) {
        auto it = g_vh.seenEditors.find(ownerEditor);
        if (it != g_vh.seenEditors.end()) {
            if (it->second.midiView == hwnd) it->second.midiView = nullptr;
            if (it->second.pianoView == hwnd) it->second.pianoView = nullptr;
        }
        RemoveWindowSubclass(hwnd, MidiViewKeepVisibleSubclassProc, uid);
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    if (ShouldKeepMidiViewVisible(ownerEditor)) {
        if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
            auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
            if ((pos->flags & SWP_HIDEWINDOW) != 0) {
                pos->flags &= ~SWP_HIDEWINDOW;
            }
        } else if (msg == WM_SHOWWINDOW && wp == FALSE) {
            return 0;
        }
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void EnsureEditorGuardAttached(HWND ed) {
    if (!ed || !IsWindow(ed)) return;
    if (g_vh.seenEditors.find(ed) == g_vh.seenEditors.end()) {
        auto& guard = g_vh.seenEditors[ed];
        guard.firstSeenMs = GetTickCount64();
        MediaTrack* tr = GetEditorActiveTrack(ed);
        const bool targetIsScore = tr ? IsScoreImportedTrack(tr) : IsSelectedTargetScoreTrack();
        if (!targetIsScore && g_vh.scorePollutedEditor &&
            g_vh.lastNormalModeCmd != kMidiCmdModeNotation && !IsNotationOpenAllowed()) {
            guard.suppressNotation = true;
            guard.restoreModeCmd = g_vh.lastNormalModeCmd;
            guard.handled = false;
        } else {
            guard.suppressNotation = false;
            guard.handled = true;
        }
    }
    SetWindowSubclass(ed, EditorGuardSubclassProc, kEditorGuardSubclassId, 0);
}

LRESULT CALLBACK ScoreCbtProc(int nCode, WPARAM wp, LPARAM lp) {
    if (nCode == HCBT_CREATEWND && wp != 0 && lp != 0) {
        HWND hwnd = reinterpret_cast<HWND>(wp);
        auto* cw = reinterpret_cast<CBT_CREATEWNDW*>(lp);
        CREATESTRUCTW* cs = cw ? cw->lpcs : nullptr;
        if (cs) {
            wchar_t clsBuf[64] = {};
            const wchar_t* cls = nullptr;
            if (cs->lpszClass && !IS_INTRESOURCE(cs->lpszClass)) {
                cls = cs->lpszClass;
            } else if (GetClassNameW(hwnd, clsBuf, static_cast<int>(std::size(clsBuf))) > 0) {
                cls = clsBuf;
            }
            const wchar_t* name = (cs->lpszName && !IS_INTRESOURCE(cs->lpszName)) ? cs->lpszName : nullptr;

            if (cls && _wcsicmp(cls, L"REAPERmidieditorwnd") == 0) {
                EnsureEditorGuardAttached(hwnd);
            } else if ((cls && _wcsicmp(cls, L"MIDIScoreWindow") == 0) ||
                       (name && _wcsicmp(name, L"midiscoreview") == 0)) {
                HWND parent = cs->hwndParent;
                if (parent && IsWindow(parent)) {
                    EnsureEditorGuardAttached(parent);
                    g_vh.seenEditors[parent].scoreView = hwnd;
                    SetWindowSubclass(hwnd, ScoreViewSuppressSubclassProc, kScoreViewSuppressSubclassId, 0);
                    if (ShouldSuppressNotationOverlay(parent) && (cs->style & WS_VISIBLE) != 0) {
                        cs->style &= ~WS_VISIBLE;
                        ScheduleRestoreNormalMode(parent);
                    }
                }
            } else if ((cls && _wcsicmp(cls, L"REAPERmidiview") == 0) ||
                       (name && _wcsicmp(name, L"midiview") == 0)) {
                HWND parent = cs->hwndParent;
                auto it = g_vh.seenEditors.find(parent);
                if (it != g_vh.seenEditors.end()) {
                    it->second.midiView = hwnd;
                    SetWindowSubclass(hwnd, MidiViewKeepVisibleSubclassProc, kMidiViewKeepVisibleSubclassId, 0);
                }
            } else if ((cls && _wcsicmp(cls, L"REAPERpianoview") == 0) ||
                       (name && _wcsicmp(name, L"midipianoview") == 0)) {
                HWND parent = cs->hwndParent;
                auto it = g_vh.seenEditors.find(parent);
                if (it != g_vh.seenEditors.end()) {
                    it->second.pianoView = hwnd;
                    SetWindowSubclass(hwnd, MidiViewKeepVisibleSubclassProc, kMidiViewKeepVisibleSubclassId, 0);
                }
            }
        }
    }
    return CallNextHookEx(g_vh.cbtHook, nCode, wp, lp);
}

// 方案 A：仅对 P_EXT:RMF_SCORE_TRACK=1 的导入轨启用乐谱模式/垂直总谱；
// 普通 MIDI 轨完全跟随 REAPER 自身设置，并在跨轨或重开时隔离掉导入乐谱轨留下的模式污染。
bool SyncEditorTrackMode(HWND ed, MediaTrack* activeTrack, HWND knownScoreView) {
    if (!ed || !IsWindow(ed)) return false;
    PruneDeadSeenEditors();
    EnsureEditorGuardAttached(ed);
    auto& guard = g_vh.seenEditors[ed];
    if (knownScoreView && IsWindow(knownScoreView) && guard.scoreView != knownScoreView) {
        guard.scoreView = knownScoreView;
        SetWindowSubclass(knownScoreView, ScoreViewSuppressSubclassProc, kScoreViewSuppressSubclassId, 0);
    }

    if (!activeTrack) activeTrack = GetEditorActiveTrack(ed);
    const bool isScore = IsScoreImportedTrack(activeTrack);
    bool switched = false;

    if (guard.hasLastTrack && guard.lastTrack != activeTrack && activeTrack != nullptr) {
        if (guard.lastTrackWasScore && !isScore) {
            // 导入乐谱轨 -> 普通 MIDI 轨：恢复普通轨最近模式，避免沿用乐谱视图
            if (IsEditorInNotationMode(ed, knownScoreView) && g_vh.lastNormalModeCmd != kMidiCmdModeNotation) {
                if (PreventUIRefresh) PreventUIRefresh(1);
                switched = ApplyEditorModeCmd(ed, g_vh.lastNormalModeCmd);
                if (PreventUIRefresh) PreventUIRefresh(-1);
                g_vh.scorePollutedEditor = false;
            }
            MarkEditorGuardHandled(ed);
        } else if (!guard.lastTrackWasScore && isScore) {
            // 普通 MIDI 轨 -> 导入乐谱轨：保存普通轨模式并按导入轨上次模式展开
            g_vh.lastNormalModeCmd = QueryEditorModeCmd(ed, knownScoreView);
            if (g_vh.lastScoreModeCmd == kMidiCmdModeNotation && !IsEditorInNotationMode(ed, knownScoreView)) {
                NativeNotationVerticalHook::AllowNextNotationOpen(600);
                switched = ApplyEditorModeCmd(ed, kMidiCmdModeNotation);
            }
            MarkEditorGuardHandled(ed);
        }
    } else if (!guard.hasLastTrack && activeTrack != nullptr) {
        if (isScore) {
            MarkEditorGuardHandled(ed);
            if (!IsNotationOpenAllowed() && g_vh.lastScoreModeCmd == kMidiCmdModeNotation &&
                !IsEditorInNotationMode(ed, knownScoreView)) {
                NativeNotationVerticalHook::AllowNextNotationOpen(600);
                switched = ApplyEditorModeCmd(ed, kMidiCmdModeNotation);
            }
        } else {
            if (!guard.handled && guard.suppressNotation) {
                if (guard.notationAttempted || IsEditorInNotationMode(ed, knownScoreView)) {
                    const int targetCmd = guard.restoreModeCmd ? guard.restoreModeCmd : g_vh.lastNormalModeCmd;
                    MarkEditorGuardHandled(ed);
                    if (targetCmd != kMidiCmdModeNotation) {
                        switched = ApplyEditorModeCmd(ed, targetCmd);
                    }
                    g_vh.scorePollutedEditor = false;
                } else if (GetTickCount64() - guard.firstSeenMs > kNewEditorPianoRollGuardMs) {
                    MarkEditorGuardHandled(ed);
                    g_vh.scorePollutedEditor = false;
                }
            } else {
                // 未受导入乐谱轨污染时，忠实记录并跟随 REAPER 自身的打开模式
                g_vh.lastNormalModeCmd = QueryEditorModeCmd(ed, knownScoreView);
            }
        }
    }

    if (activeTrack != nullptr) {
        guard.lastTrack = activeTrack;
        guard.hasLastTrack = true;
        guard.lastTrackWasScore = isScore;
        if (isScore && IsEditorInNotationMode(ed, knownScoreView)) {
            g_vh.scorePollutedEditor = true;
        }
    }
    return switched;
}

bool OnScorePreCommand2(KbdSectionInfo* sec, int command, int /*val*/, int /*val2*/, int /*relmode*/, HWND /*hwnd*/) {
    const int secId = sec ? sec->uniqueID : 0;
    if (secId == kMidiSectionId && IsModeCommand(command)) {
        if (HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr) {
            RecordUserModeChoice(ed, command);
        }
        return false;
    }
    if (secId == 0 && command == kMainCmdOpenMidiEditor && !IsNotationOpenAllowed() && Main_OnCommandEx) {
        static bool s_inOpenCmd = false;
        if (s_inOpenCmd) return false;
        HWND prevEd = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr;
        const bool targetIsScore = IsSelectedTargetScoreTrack();
        const bool prevWasScore = prevEd && IsWindow(prevEd) && IsScoreImportedTrack(GetEditorActiveTrack(prevEd));

        if (targetIsScore) {
            if (prevEd && IsWindow(prevEd) && !prevWasScore) {
                g_vh.lastNormalModeCmd = QueryEditorModeCmd(prevEd);
            }
            if (g_vh.lastScoreModeCmd != kMidiCmdModeNotation) return false;
            s_inOpenCmd = true;
            NativeNotationVerticalHook::AllowNextNotationOpen(800);
            if (PreventUIRefresh) PreventUIRefresh(1);
            Main_OnCommandEx(kMainCmdOpenMidiEditor, 0, nullptr);
            if (HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr; ed && IsWindow(ed)) {
                EnsureEditorGuardAttached(ed);
                MarkEditorGuardHandled(ed);
                if (!IsEditorInNotationMode(ed)) {
                    ApplyEditorModeCmd(ed, kMidiCmdModeNotation);
                }
                g_vh.scorePollutedEditor = true;
            }
            if (PreventUIRefresh) PreventUIRefresh(-1);
            s_inOpenCmd = false;
            return true;
        }

        // 普通 MIDI 轨：仅在编辑器曾被导入乐谱轨污染时介入恢复，否则完全交给 REAPER
        if ((g_vh.scorePollutedEditor || prevWasScore) && g_vh.lastNormalModeCmd != kMidiCmdModeNotation) {
            s_inOpenCmd = true;
            if (prevEd && IsWindow(prevEd)) {
                EnsureEditorGuardAttached(prevEd);
                ArmEditorSuppression(prevEd, g_vh.lastNormalModeCmd);
            }
            if (PreventUIRefresh) PreventUIRefresh(1);
            Main_OnCommandEx(kMainCmdOpenMidiEditor, 0, nullptr);
            if (HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr; ed && IsWindow(ed)) {
                EnsureEditorGuardAttached(ed);
                if (IsEditorInNotationMode(ed)) {
                    ApplyEditorModeCmd(ed, g_vh.lastNormalModeCmd);
                }
                MarkEditorGuardHandled(ed);
                g_vh.scorePollutedEditor = false;
            }
            if (PreventUIRefresh) PreventUIRefresh(-1);
            s_inOpenCmd = false;
            return true;
        }
    }
    return false;
}

void OnScorePostCommand2(
    KbdSectionInfo* sec,
    int actionCommandID,
    int /*val*/,
    int /*valhw*/,
    int /*relmode*/,
    HWND /*hwnd*/,
    ReaProject* /*proj*/) {
    const int secId = sec ? sec->uniqueID : 0;
    if (secId == kMidiSectionId && IsModeCommand(actionCommandID)) {
        if (HWND ed = MIDIEditor_GetActive ? MIDIEditor_GetActive() : nullptr) {
            RecordUserModeChoice(ed, actionCommandID);
        }
    }
}

void ApplyMidiViewClipStyle(HWND mv, bool enable) {
    if (!mv || !IsWindow(mv)) return;
    if (enable) {
        if (!g_vh.midiViewClipApplied) {
            const LONG_PTR style = GetWindowLongPtrW(mv, GWL_STYLE);
            g_vh.midiViewHadClipChildren = (style & WS_CLIPCHILDREN) != 0;
            if (!g_vh.midiViewHadClipChildren) {
                SetWindowLongPtrW(mv, GWL_STYLE, style | WS_CLIPCHILDREN);
            }
            g_vh.midiViewClipApplied = true;
        }
    } else if (g_vh.midiViewClipApplied) {
        if (!g_vh.midiViewHadClipChildren) {
            const LONG_PTR style = GetWindowLongPtrW(mv, GWL_STYLE);
            if ((style & WS_CLIPCHILDREN) != 0) {
                SetWindowLongPtrW(mv, GWL_STYLE, style & ~static_cast<LONG_PTR>(WS_CLIPCHILDREN));
            }
        }
        g_vh.midiViewClipApplied = false;
        g_vh.midiViewHadClipChildren = false;
    }
}

MediaItem* ResolveTrackItemAtSec(MediaTrack* tr, MediaItem* fallbackItem, double sec) {
    if (tr) {
        for (const auto& part : g_vh.liveDoc.tracks) {
            if (part.trackPtr != tr) continue;
            MediaItem* nearest = part.firstItem;
            double bestDist = 1e18;
            for (MediaItem* it : part.items) {
                if (!it || !GetMediaItemInfo_Value) continue;
                const double pos = GetMediaItemInfo_Value(it, "D_POSITION");
                const double len = GetMediaItemInfo_Value(it, "D_LENGTH");
                if (sec >= pos - 0.05 && sec <= pos + len + 0.05) {
                    return it;
                }
                const double dist = (sec < pos) ? (pos - sec) : (sec - (pos + len));
                if (dist < bestDist) {
                    bestDist = dist;
                    nearest = it;
                }
            }
            if (nearest) return nearest;
        }
    }
    return fallbackItem;
}

void SavePrefsToStore(const VerticalScorePrefs& p) {
    StateStore::SetBool("score_vertical_hook_enabled", p.enabled, false);
    StateStore::SetInt("score_vertical_engine", static_cast<int>(p.renderEngine), false);
    StateStore::SetInt("score_vertical_layout", static_cast<int>(p.layout), false);
    StateStore::SetInt("score_vertical_theme", static_cast<int>(p.theme), false);
    StateStore::SetBool("score_vertical_follow_tracklist", p.followEditorTrackList, false);
    StateStore::SetBool("score_vertical_follow", p.followPlayback, false);
    StateStore::SetBool("score_vertical_chords", p.showChords, false);
    StateStore::SetBool("score_vertical_lyrics", p.showLyrics, false);
    StateStore::SetBool("score_vertical_dynamics", p.showDynamics, false);
    StateStore::SetBool("score_vertical_pedals", p.showPedals, false);
    StateStore::SetInt("score_vertical_zoom_pct", static_cast<int>(std::lround(p.zoom * 100.0)), true);
}

VerticalScorePrefs LoadPrefsFromStore() {
    VerticalScorePrefs p;
    p.enabled = StateStore::GetBool("score_vertical_hook_enabled", true);
    p.renderEngine = (StateStore::GetInt("score_vertical_engine", 0, 1, 0) == 1)
                         ? ScoreRenderEngine::BuiltinLive
                         : ScoreRenderEngine::MuseScorePdf;
    p.layout = (StateStore::GetInt("score_vertical_layout", 0, 1, 0) == 1)
                   ? VerticalScoreLayout::ContinuousFlow
                   : VerticalScoreLayout::PagedDorico;
    p.theme = (StateStore::GetInt("score_vertical_theme", 0, 1, 0) == 1)
                  ? VerticalScoreTheme::DarkStudio
                  : VerticalScoreTheme::LightPaper;
    p.followEditorTrackList = StateStore::GetBool("score_vertical_follow_tracklist", true);
    p.followPlayback = StateStore::GetBool("score_vertical_follow", true);
    p.showChords = StateStore::GetBool("score_vertical_chords", true);
    p.showLyrics = StateStore::GetBool("score_vertical_lyrics", true);
    p.showDynamics = StateStore::GetBool("score_vertical_dynamics", true);
    p.showPedals = StateStore::GetBool("score_vertical_pedals", true);
    p.zoom = static_cast<double>(StateStore::GetInt("score_vertical_zoom_pct", 55, 185, 100)) / 100.0;
    return p;
}

void ClampScroll();

void ApplyPdfResultToRenderer(MuseScoreRenderResult res, bool persistToProject) {
    if (!res.ok || res.pdfPath.empty()) return;

    g_vh.activePdfCacheKey = res.cacheKey;
    g_vh.activePdfSourceMode = res.sourceMode;
    if (res.sourceMode == "file" && !res.sourcePath.empty()) {
        g_vh.activePdfSourcePath = res.sourcePath;
    }

    if (persistToProject) {
        ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
        ReaperBridge::SetProjectExt("score_sync_source_mode", res.sourceMode, proj);
        if (!res.pdfOnlyPreview) {
            ReaperBridge::SetProjectExt("score_sync_pdf_cache_key", res.cacheKey, proj);
        }
        if (res.sourceMode == "file" && !res.sourcePath.empty()) {
            ReaperBridge::SetProjectExt("score_sync_source_path", ReaperBridge::WideToUtf8(res.sourcePath), proj);
        }
    }

    if (g_vh.renderer) {
        g_vh.renderer->LoadPdfScoreAsync(res.pdfPath, std::move(res.posMap), [](bool ok) {
            if (!ok || !g_vh.renderer) return;
            const ProjectSnapshot ps = ProjectContext::Snapshot();
            const bool transportActive = ps.isPlaying || ps.isPaused;
            const double curSec = transportActive ? ps.playPosSec : ps.editCursorSec;
            g_vh.renderer->UpdatePlayhead(curSec, transportActive);
            ClampScroll();
            if (g_vh.canvasHwnd && g_vh.canvasVisible) {
                InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
            }
        });
    } else {
        g_vh.pendingPdfResult = std::move(res);
        g_vh.hasPendingPdfResult = true;
    }
}

void StartMuseScoreFileRender(const std::wstring& sourcePath, bool forceRerender) {
    if (sourcePath.empty()) return;
    if (!forceRerender) {
        MuseScoreRenderResult cached;
        if (MuseScoreBackend::TryLoadCachedFile(sourcePath, cached)) {
            ApplyPdfResultToRenderer(std::move(cached), true);
            return;
        }
    }
    const bool hasCompanionPdf = !forceRerender && !MuseScoreBackend::FindMatchingCompanionPdf(sourcePath).empty();
    if (!MuseScoreBackend::IsAvailable() && !hasCompanionPdf) return;

    g_vh.activePdfSourcePath = sourcePath;
    g_vh.activePdfSourceMode = "file";
    g_vh.activePdfReqId = MuseScoreBackend::RequestRenderFile(
        sourcePath, forceRerender, [](MuseScoreRenderResult res) {
            if (res.requestId != g_vh.activePdfReqId) return;
            if (res.ok) {
                ApplyPdfResultToRenderer(std::move(res), true);
            } else if (g_vh.canvasHwnd && g_vh.canvasVisible) {
                InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
            }
        });
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
    }
}

void StartMuseScoreMidiRender(bool forceRerender) {
    if (!MuseScoreBackend::IsAvailable()) return;
    VerticalScorePrefs prefs = NativeNotationVerticalHook::GetPrefs();
    if (g_vh.liveDoc.Empty() || !g_vh.liveDocIsFull) {
        const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
        HWND refEd = (ms.editorHwnd && IsWindow(ms.editorHwnd))
                         ? ms.editorHwnd
                         : ((g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) ? g_vh.hookedEditor : nullptr);
        std::vector<MediaItem_Take*> visTakes;
        if (prefs.followEditorTrackList) visTakes = CollectEditorVisibleTakes(refEd);
        g_vh.liveDoc = BuildLiveScoreFromReaper(prefs.followEditorTrackList, visTakes, g_vh.hiddenTrackGuids, false);
        g_vh.liveDocIsFull = true;
    }
    if (g_vh.liveDoc.Empty()) return;

    MusicXmlExportDoc xmlDoc = ConvertSnapshotToMusicXmlDoc(g_vh.liveDoc, prefs);
    if (xmlDoc.Empty()) return;

    g_vh.activePdfSourceMode = "reaper_midi";
    g_vh.activePdfReqId = MuseScoreBackend::RequestRenderSnapshot(
        std::move(xmlDoc), forceRerender, [](MuseScoreRenderResult res) {
            if (res.requestId != g_vh.activePdfReqId) return;
            if (res.ok) {
                ApplyPdfResultToRenderer(std::move(res), true);
            } else if (g_vh.canvasHwnd && g_vh.canvasVisible) {
                InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
            }
        });
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
    }
}

void SyncPdfSourceForCurrentProject(bool allowAutoExportMidi) {
    VerticalScorePrefs prefs = NativeNotationVerticalHook::GetPrefs();
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;

    if (proj != g_vh.pdfSyncedProject) {
        g_vh.pdfSyncedProject = proj;
        g_vh.pdfAutoTriggeredForProject = false;
        g_vh.activePdfCacheKey.clear();
        g_vh.activePdfSourcePath.clear();
        g_vh.activePdfSourceMode.clear();
        g_vh.hasPendingPdfResult = false;
        MuseScoreBackend::CancelPending();
        if (g_vh.renderer) g_vh.renderer->UnloadPdfScore();
    }

    if (prefs.renderEngine != ScoreRenderEngine::MuseScorePdf) return;
    if (g_vh.renderer && !g_vh.renderer->IsPdfBackendAvailable()) return;
    if (g_vh.renderer && g_vh.renderer->HasPdfScore()) return;
    if (MuseScoreBackend::IsRendering()) return;

    const std::string savedPathUtf8 = ReaperBridge::GetProjectExt("score_sync_source_path", proj);
    const std::string savedMode = ReaperBridge::GetProjectExt("score_sync_source_mode", proj);
    const std::string savedCacheKey = ReaperBridge::GetProjectExt("score_sync_pdf_cache_key", proj);
    const std::wstring savedPathW = ReaperBridge::Utf8ToWide(savedPathUtf8);

    if (!savedPathW.empty()) g_vh.activePdfSourcePath = savedPathW;
    if (!savedMode.empty()) g_vh.activePdfSourceMode = savedMode;

    // 1. 优先尝试直接命中已关联原谱的缓存（或源文件改动后自动后台刷新）
    if ((savedMode.empty() || savedMode == "file") && !savedPathW.empty()) {
        MuseScoreRenderResult cached;
        if (MuseScoreBackend::TryLoadCachedFile(savedPathW, cached)) {
            ApplyPdfResultToRenderer(std::move(cached), false);
            return;
        }
        if (!g_vh.pdfAutoTriggeredForProject &&
            (MuseScoreBackend::IsAvailable() || !MuseScoreBackend::FindMatchingCompanionPdf(savedPathW).empty())) {
            g_vh.pdfAutoTriggeredForProject = true;
            StartMuseScoreFileRender(savedPathW, false);
            return;
        }
    }

    // 2. 尝试命中上次 REAPER MIDI 反导出重排的缓存
    if (!savedCacheKey.empty()) {
        MuseScoreRenderResult cached;
        if (MuseScoreBackend::TryLoadCachedByKey(savedCacheKey, savedPathW,
                                                 savedMode.empty() ? "reaper_midi" : savedMode, cached)) {
            ApplyPdfResultToRenderer(std::move(cached), false);
            return;
        }
    }

    // 3. 尚未关联原谱的既有/纯 MIDI 工程：首次打开自动从当前 REAPER 轨道反导出 MusicXML 交由 MuseScore 4 排版
    if (allowAutoExportMidi && !g_vh.pdfAutoTriggeredForProject && !g_vh.liveDoc.Empty() &&
        MuseScoreBackend::IsAvailable()) {
        g_vh.pdfAutoTriggeredForProject = true;
        StartMuseScoreMidiRender(false);
    }
}

void ClampScroll() {
    if (!g_vh.renderer || !g_vh.canvasHwnd) return;
    RECT rc{};
    GetClientRect(g_vh.canvasHwnd, &rc);
    const float vw = static_cast<float>((std::max)(1L, rc.right - rc.left));
    const float vh = static_cast<float>((std::max)(1L, rc.bottom - rc.top));
    const float maxX = (std::max)(0.0f, g_vh.renderer->DocWidth() - vw);
    const float maxY = (std::max)(0.0f, g_vh.renderer->DocHeight() - vh);
    g_vh.scrollX = std::clamp(g_vh.scrollX, 0.0f, maxX);
    g_vh.scrollY = std::clamp(g_vh.scrollY, 0.0f, maxY);
    g_vh.autoScrollTargetY = std::clamp(g_vh.autoScrollTargetY, 0.0f, maxY);
    g_vh.renderer->SetScroll(g_vh.scrollX, g_vh.scrollY);
}

void RebuildLiveScoreIfNeeded(bool force) {
    VerticalScorePrefs prefs;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        prefs = g_vh.prefs;
    }

    const ProjectSnapshot ps = ProjectContext::Snapshot();
    const HarmonySnapshot hs = HarmonyContext::Snapshot();
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    HWND refEditor = (ms.editorHwnd && IsWindow(ms.editorHwnd))
                         ? ms.editorHwnd
                         : ((g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) ? g_vh.hookedEditor : nullptr);

    std::vector<MediaItem_Take*> visTakes;
    if (prefs.followEditorTrackList) {
        visTakes = CollectEditorVisibleTakes(refEditor);
    }

    const uint64_t artVer = ArticulationContext::Version();
    const bool projectSwitched = (ps.project != g_vh.lastProject);
    const bool followChanged = (prefs.followEditorTrackList != g_vh.lastFollowTrackList);
    const bool takesChanged = prefs.followEditorTrackList && (visTakes != g_vh.lastVisibleTakes);
    const bool stateDirty = (ps.stateChangeCount != g_vh.lastProjStateCount) ||
                            (hs.version != g_vh.lastHarmonyVer) ||
                            (hs.timelineVersion != g_vh.lastHarmonyTimelineVer) ||
                            (artVer != g_vh.lastArtVer);

    // 打开已缓存工程时先尝试零耗时命中 PDF 缓存，命中后直接走轻量时间轴快路径，免去一次全量 MIDI 扫描与内置排版
    if (projectSwitched || (g_vh.renderer && !g_vh.renderer->HasPdfScore() &&
                            prefs.renderEngine == ScoreRenderEngine::MuseScorePdf)) {
        SyncPdfSourceForCurrentProject(false);
    }

    const bool pdfActiveNow = (prefs.renderEngine == ScoreRenderEngine::MuseScorePdf &&
                               g_vh.renderer && g_vh.renderer->HasPdfScore());
    const bool needFullNotes = !pdfActiveNow;
    const bool missingFullNotes = needFullNotes && !g_vh.liveDocIsFull;

    // 轨道/Item 眼睛开关与模式切换即时生效；PDF 模式下提高防抖间隔且播放中忽略无关工程脏标记
    if (!force && !g_vh.forceRebuild && !projectSwitched && !followChanged && !takesChanged && !missingFullNotes) {
        if (!stateDirty) {
            g_vh.pendingRebuildSinceMs = 0;
            return;
        }
        if (pdfActiveNow && ps.isPlaying) {
            return;
        }
        const ULONGLONG now = GetTickCount64();
        if (g_vh.pendingRebuildSinceMs == 0) {
            g_vh.pendingRebuildSinceMs = now;
            return;
        }
        const ULONGLONG debounceMs = pdfActiveNow ? 220ULL : 120ULL;
        if (now - g_vh.pendingRebuildSinceMs < debounceMs) {
            return;
        }
    }

    g_vh.pendingRebuildSinceMs = 0;
    g_vh.forceRebuild = false;
    g_vh.lastProject = ps.project;
    g_vh.lastProjStateCount = ps.stateChangeCount;
    g_vh.lastHarmonyVer = hs.version;
    g_vh.lastHarmonyTimelineVer = hs.timelineVersion;
    g_vh.lastArtVer = artVer;
    g_vh.lastFollowTrackList = prefs.followEditorTrackList;
    g_vh.lastVisibleTakes = visTakes;
    const bool useTimelineOnly = pdfActiveNow;
    g_vh.liveDoc = BuildLiveScoreFromReaper(prefs.followEditorTrackList, visTakes, g_vh.hiddenTrackGuids, useTimelineOnly);
    g_vh.liveDocIsFull = !useTimelineOnly;

    if (g_vh.renderer) {
        g_vh.renderer->SetData(&g_vh.liveDoc, prefs);
        SyncPdfSourceForCurrentProject(true);
        const bool transportActive = ps.isPlaying || ps.isPaused;
        const double curSec = transportActive ? ps.playPosSec : ps.editCursorSec;
        g_vh.renderer->UpdatePlayhead(curSec, transportActive);
        g_vh.lastDrawnSec = curSec;
        g_vh.lastDrawnPlaying = transportActive;
        ClampScroll();
        if (g_vh.canvasHwnd && g_vh.canvasVisible) {
            InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
        }
    }
}

void ApplyLayoutOnlyRefresh() {
    if (!g_vh.renderer) return;
    VerticalScorePrefs prefs;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        prefs = g_vh.prefs;
    }
    const ProjectSnapshot ps = ProjectContext::Snapshot();
    g_vh.renderer->SetData(&g_vh.liveDoc, prefs);
    const bool transportActive = ps.isPlaying || ps.isPaused;
    const double curSec = transportActive ? ps.playPosSec : ps.editCursorSec;
    g_vh.renderer->UpdatePlayhead(curSec, transportActive);
    g_vh.lastDrawnSec = curSec;
    g_vh.lastDrawnPlaying = transportActive;
    ClampScroll();
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
    }
}

void SyncVerticalScoreOverlayTick();

void ApplyPrefsUpdate(const VerticalScorePrefs& nextPrefs, bool deferDiskSave) {
    VerticalScorePrefs prevPrefs;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        prevPrefs = g_vh.prefs;
        g_vh.prefs = nextPrefs;
        if (!deferDiskSave) {
            g_vh.prefsSaveDueMs = 0;
            SavePrefsToStore(g_vh.prefs);
        } else {
            g_vh.prefsSaveDueMs = GetTickCount64() + 300;
        }
    }

    const bool enabledChanged = (prevPrefs.enabled != nextPrefs.enabled);
    const bool engineChanged = (prevPrefs.renderEngine != nextPrefs.renderEngine);
    const bool sourceChanged = (prevPrefs.followEditorTrackList != nextPrefs.followEditorTrackList);
    const bool zoomOnlyChanged = (std::abs(prevPrefs.zoom - nextPrefs.zoom) > 1e-4) &&
                                 (prevPrefs.layout == nextPrefs.layout) &&
                                 (prevPrefs.showChords == nextPrefs.showChords) &&
                                 (prevPrefs.showLyrics == nextPrefs.showLyrics) &&
                                 (prevPrefs.showDynamics == nextPrefs.showDynamics) &&
                                 (prevPrefs.showPedals == nextPrefs.showPedals);
    const bool layoutChanged = (prevPrefs.layout != nextPrefs.layout) ||
                               (prevPrefs.showChords != nextPrefs.showChords) ||
                               (prevPrefs.showLyrics != nextPrefs.showLyrics) ||
                               (prevPrefs.showDynamics != nextPrefs.showDynamics) ||
                               (prevPrefs.showPedals != nextPrefs.showPedals) ||
                               (std::abs(prevPrefs.zoom - nextPrefs.zoom) > 1e-4);
    const bool visualChanged = (prevPrefs.theme != nextPrefs.theme) ||
                               (prevPrefs.followPlayback != nextPrefs.followPlayback);

    if (enabledChanged) {
        SyncVerticalScoreOverlayTick();
        return;
    }
    if (!g_vh.canvasVisible || !g_vh.renderer) {
        if (sourceChanged) g_vh.forceRebuild = true;
        return;
    }

    if (deferDiskSave && zoomOnlyChanged && !sourceChanged && !engineChanged && g_vh.renderer->IsPdfActive()) {
        // 出版级 PDF 模式下 Ctrl+滚轮缩放走交互快路径，滚轮停稳 120ms 后自动高清重绘
        g_vh.renderer->UpdatePdfZoomInteractive(nextPrefs);
        ClampScroll();
        if (g_vh.canvasHwnd) InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
        return;
    }

    if (sourceChanged) {
        RebuildLiveScoreIfNeeded(true);
    } else if (engineChanged) {
        g_vh.renderer->UpdateVisualPrefs(nextPrefs);
        if (nextPrefs.renderEngine == ScoreRenderEngine::MuseScorePdf) {
            SyncPdfSourceForCurrentProject(true);
            ApplyLayoutOnlyRefresh();
        } else if (!g_vh.liveDocIsFull) {
            RebuildLiveScoreIfNeeded(true);
        } else {
            ApplyLayoutOnlyRefresh();
        }
    } else if (layoutChanged) {
        // 仅变更缩放/分页/标注开关时直接重排，不重扫工程 MIDI
        ApplyLayoutOnlyRefresh();
    } else if (visualChanged) {
        // 仅变更主题或跟随翻页时直接重绘，不重扫 MIDI 也不重建布局
        g_vh.renderer->UpdateVisualPrefs(nextPrefs);
        if (g_vh.canvasHwnd) {
            InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
        }
    }
}

void ShowCanvasContextMenu(HWND hwnd, POINT screenPt) {
    HMENU menu = CreatePopupMenu();
    HMENU trkSub = CreatePopupMenu();
    if (!menu || !trkSub) {
        if (menu) DestroyMenu(menu);
        if (trkSub) DestroyMenu(trkSub);
        return;
    }

    VerticalScorePrefs p;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        p = g_vh.prefs;
    }

    const bool msAvail = MuseScoreBackend::IsAvailable();
    const bool pdfReady = g_vh.renderer && g_vh.renderer->HasPdfScore();
    const UINT pubFlags = MF_STRING |
                          (p.renderEngine == ScoreRenderEngine::MuseScorePdf ? MF_CHECKED : 0) |
                          ((!msAvail && !pdfReady) ? MF_GRAYED : 0);
    AppendMenuW(menu, pubFlags, 151, L"🏛️  出版级视图");
    AppendMenuW(menu, MF_STRING | (p.renderEngine == ScoreRenderEngine::BuiltinLive ? MF_CHECKED : 0),
                152, L"✏️  实时视图");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (p.layout == VerticalScoreLayout::PagedDorico ? MF_CHECKED : 0),
                101, L"📄  分页总谱");
    AppendMenuW(menu, MF_STRING | (p.layout == VerticalScoreLayout::ContinuousFlow ? MF_CHECKED : 0),
                102, L"📜  连续总谱");
    AppendMenuW(menu, MF_STRING, 103, L"🔄  原生水平乐谱");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (p.theme == VerticalScoreTheme::LightPaper ? MF_CHECKED : 0),
                111, L"☀️  纸白主题");
    AppendMenuW(menu, MF_STRING | (p.theme == VerticalScoreTheme::DarkStudio ? MF_CHECKED : 0),
                112, L"🌙  暗色主题");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    // 多轨乐器筛选子菜单（默认与右侧原生轨道/对象列表实时联动）
    AppendMenuW(trkSub, MF_STRING | (p.followEditorTrackList ? MF_CHECKED : 0), 500, L"👁️  跟随轨道列表");
    AppendMenuW(trkSub, MF_STRING | ((!p.followEditorTrackList && g_vh.hiddenTrackGuids.empty()) ? MF_CHECKED : 0),
                501, L"☑️  显示全部轨道");
    if (!p.followEditorTrackList && !g_vh.liveDoc.tracks.empty()) {
        AppendMenuW(trkSub, MF_SEPARATOR, 0, nullptr);
        for (size_t i = 0; i < g_vh.liveDoc.tracks.size() && i < 64; ++i) {
            const auto& t = g_vh.liveDoc.tracks[i];
            const bool vis = (g_vh.hiddenTrackGuids.count(t.guid) == 0);
            const std::wstring wName = L"🎚️  " + ReaperBridge::Utf8ToWide(t.name);
            AppendMenuW(trkSub, MF_STRING | (vis ? MF_CHECKED : 0), 510 + i, wName.c_str());
        }
    }
    AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(trkSub), L"🎼  显示乐器");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING | (p.showChords ? MF_CHECKED : 0), 121, L"🏷️  和弦");
    AppendMenuW(menu, MF_STRING | (p.showLyrics ? MF_CHECKED : 0), 122, L"📝  歌词");
    AppendMenuW(menu, MF_STRING | (p.showDynamics ? MF_CHECKED : 0), 123, L"🎚️  力度");
    AppendMenuW(menu, MF_STRING | (p.showPedals ? MF_CHECKED : 0), 124, L"🦶  踏板");
    AppendMenuW(menu, MF_STRING | (p.followPlayback ? MF_CHECKED : 0), 125, L"🔄  跟随播放自动滚动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, 131, L"🔍  放大");
    AppendMenuW(menu, MF_STRING, 132, L"🔎  缩小");
    AppendMenuW(menu, MF_STRING, 133, L"🎯  重置缩放");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 153, L"📎  关联原谱...");
    AppendMenuW(menu, MF_STRING | (!msAvail ? MF_GRAYED : 0), 154, L"🎹  从当前轨道重排");
    AppendMenuW(menu, MF_STRING | (!msAvail ? MF_GRAYED : 0), 155, L"🔄  刷新出版级总谱");
    if (g_vh.onImportCb) {
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, 141, L"📂  导入乐谱...");
    }

    NativeUi::PreparePopup(hwnd, menu);
    const int cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                   screenPt.x, screenPt.y, 0, hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == 0) return;

    bool changed = false;
    if (cmd == 101) { p.layout = VerticalScoreLayout::PagedDorico; changed = true; }
    else if (cmd == 102) { p.layout = VerticalScoreLayout::ContinuousFlow; changed = true; }
    else if (cmd == 103) {
        NativeNotationVerticalHook::SetEnabled(false);
        return;
    } else if (cmd == 111) { p.theme = VerticalScoreTheme::LightPaper; changed = true; }
    else if (cmd == 112) { p.theme = VerticalScoreTheme::DarkStudio; changed = true; }
    else if (cmd == 121) { p.showChords = !p.showChords; changed = true; }
    else if (cmd == 122) { p.showLyrics = !p.showLyrics; changed = true; }
    else if (cmd == 123) { p.showDynamics = !p.showDynamics; changed = true; }
    else if (cmd == 124) { p.showPedals = !p.showPedals; changed = true; }
    else if (cmd == 125) { p.followPlayback = !p.followPlayback; changed = true; }
    else if (cmd == 131) { p.zoom = std::clamp(p.zoom + 0.12, 0.55, 1.85); changed = true; }
    else if (cmd == 132) { p.zoom = std::clamp(p.zoom - 0.12, 0.55, 1.85); changed = true; }
    else if (cmd == 133) { p.zoom = 1.0; changed = true; }
    else if (cmd == 151) { p.renderEngine = ScoreRenderEngine::MuseScorePdf; changed = true; }
    else if (cmd == 152) { p.renderEngine = ScoreRenderEngine::BuiltinLive; changed = true; }
    else if (cmd == 153) { NativeNotationVerticalHook::PickAndLinkSourceScoreFile(); return; }
    else if (cmd == 154) { NativeNotationVerticalHook::RerenderFromReaperMidi(true); return; }
    else if (cmd == 155) { NativeNotationVerticalHook::RefreshPublicationScore(true); return; }
    else if (cmd == 141 && g_vh.onImportCb) { g_vh.onImportCb(); return; }
    else if (cmd == 500) {
        p.followEditorTrackList = true;
        ApplyPrefsUpdate(p, false);
        return;
    } else if (cmd == 501) {
        g_vh.hiddenTrackGuids.clear();
        if (p.followEditorTrackList) {
            p.followEditorTrackList = false;
            ApplyPrefsUpdate(p, false);
        } else {
            for (auto& t : g_vh.liveDoc.tracks) t.hiddenByUser = false;
            ApplyLayoutOnlyRefresh();
        }
        return;
    } else if (cmd >= 510 && cmd < 510 + static_cast<int>(g_vh.liveDoc.tracks.size())) {
        auto& trk = g_vh.liveDoc.tracks[static_cast<size_t>(cmd - 510)];
        if (g_vh.hiddenTrackGuids.count(trk.guid)) {
            g_vh.hiddenTrackGuids.erase(trk.guid);
            trk.hiddenByUser = false;
        } else {
            g_vh.hiddenTrackGuids.insert(trk.guid);
            trk.hiddenByUser = true;
        }
        ApplyLayoutOnlyRefresh();
        return;
    }

    if (changed) {
        NativeNotationVerticalHook::SetPrefs(p);
    }
}

LRESULT CALLBACK VerticalCanvasWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            const bool ok = g_vh.renderer && g_vh.renderer->Render();
            if (!ok && dc) {
                VerticalScorePrefs prefs = NativeNotationVerticalHook::GetPrefs();
                HBRUSH br = CreateSolidBrush(prefs.theme == VerticalScoreTheme::DarkStudio ? RGB(24, 25, 29) : RGB(226, 229, 235));
                if (br) {
                    FillRect(dc, &ps.rcPaint, br);
                    DeleteObject(br);
                }
            }
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE: {
            const int w = LOWORD(lp);
            const int h = HIWORD(lp);
            if (g_vh.renderer && w > 0 && h > 0) {
                g_vh.renderer->Resize(w, h);
                ClampScroll();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case kMsgDpiChanged: {
            if (g_vh.renderer && g_vh.renderer->UpdateDpiScale()) {
                ClampScroll();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wp);
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const bool shift = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const float dpi = g_vh.renderer ? g_vh.renderer->DpiScale() : 1.0f;
            if (ctrl) {
                VerticalScorePrefs p = NativeNotationVerticalHook::GetPrefs();
                p.zoom = std::clamp(p.zoom + (delta > 0 ? 0.08 : -0.08), 0.55, 1.85);
                ApplyPrefsUpdate(p, true);
            } else if (shift) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollX -= static_cast<float>(delta) * 0.75f * dpi;
                ClampScroll();
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY -= static_cast<float>(delta) * 0.85f * dpi;
                ClampScroll();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            SetFocus(hwnd);
            if (!g_vh.renderer) return 0;
            const float x = static_cast<float>(GET_X_LPARAM(lp));
            const float y = static_cast<float>(GET_Y_LPARAM(lp));

            // 1. 优先判定自绘垂直滚动条拖拽与轨道点击跳转
            const auto sb = g_vh.renderer->ComputeScrollbar();
            if (sb.visible && x >= sb.track.left && x <= sb.track.right && y >= sb.track.top && y <= sb.track.bottom) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.draggingScrollbar = true;
                g_vh.hoveringScrollbar = true;
                g_vh.renderer->SetScrollbarState(true, true);
                SetCapture(hwnd);
                const float thumbH = sb.thumb.bottom - sb.thumb.top;
                const float trackSpan = (std::max)(1.0f, (sb.track.bottom - sb.track.top) - thumbH);
                if (y >= sb.thumb.top && y <= sb.thumb.bottom) {
                    g_vh.scrollbarGrabOffsetY = y - sb.thumb.top;
                } else {
                    g_vh.scrollbarGrabOffsetY = thumbH * 0.5f;
                    const float newTop = std::clamp(y - g_vh.scrollbarGrabOffsetY, sb.track.top, sb.track.bottom - thumbH);
                    g_vh.scrollY = ((newTop - sb.track.top) / trackSpan) * sb.maxScrollY;
                    ClampScroll();
                }
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            // 2. 谱面点击定位光标并允许拖拽设置循环选区
            const auto hit = g_vh.renderer->HitTest(x, y);
            if (hit.hit) {
                g_vh.draggingLoop = true;
                g_vh.dragStartSec = hit.sec;
                SetCapture(hwnd);
                if (SetEditCurPos2) SetEditCurPos2(nullptr, hit.sec, true, false);
                const bool playing = ProjectContext::Snapshot().isPlaying;
                g_vh.renderer->UpdatePlayhead(hit.sec, playing);
                g_vh.lastDrawnSec = hit.sec;
                g_vh.lastDrawnPlaying = playing;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!g_vh.renderer) return 0;
            const float x = static_cast<float>(GET_X_LPARAM(lp));
            const float y = static_cast<float>(GET_Y_LPARAM(lp));

            if (!g_vh.trackingMouseLeave) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme)) g_vh.trackingMouseLeave = true;
            }

            if (g_vh.draggingScrollbar) {
                const auto sb = g_vh.renderer->ComputeScrollbar();
                if (sb.visible) {
                    g_vh.lastManualScrollMs = GetTickCount64();
                    const float thumbH = sb.thumb.bottom - sb.thumb.top;
                    const float trackSpan = (std::max)(1.0f, (sb.track.bottom - sb.track.top) - thumbH);
                    const float newTop = std::clamp(y - g_vh.scrollbarGrabOffsetY, sb.track.top, sb.track.bottom - thumbH);
                    g_vh.scrollY = ((newTop - sb.track.top) / trackSpan) * sb.maxScrollY;
                    ClampScroll();
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            if (g_vh.draggingLoop && GetSet_LoopTimeRange2) {
                const auto hit = g_vh.renderer->HitTest(x, y);
                if (hit.hit && std::abs(hit.sec - g_vh.dragStartSec) > 0.15) {
                    double s1 = (std::min)(g_vh.dragStartSec, hit.sec);
                    double s2 = (std::max)(g_vh.dragStartSec, hit.sec);
                    GetSet_LoopTimeRange2(nullptr, true, true, &s1, &s2, false);
                    g_vh.renderer->SetLoopRange(s1, s2);
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
                return 0;
            }

            // 滚动条悬停反馈
            const auto sb = g_vh.renderer->ComputeScrollbar();
            const bool overSb = sb.visible && x >= sb.track.left && x <= sb.track.right &&
                                y >= sb.track.top && y <= sb.track.bottom;
            if (overSb != g_vh.hoveringScrollbar) {
                g_vh.hoveringScrollbar = overSb;
                g_vh.renderer->SetScrollbarState(overSb, false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE: {
            g_vh.trackingMouseLeave = false;
            if (g_vh.hoveringScrollbar && !g_vh.draggingScrollbar) {
                g_vh.hoveringScrollbar = false;
                if (g_vh.renderer) g_vh.renderer->SetScrollbarState(false, false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            if (g_vh.draggingScrollbar) {
                g_vh.draggingScrollbar = false;
                if (g_vh.renderer) g_vh.renderer->SetScrollbarState(g_vh.hoveringScrollbar, false);
                if (GetCapture() == hwnd) ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (g_vh.draggingLoop) {
                g_vh.draggingLoop = false;
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            return 0;
        }
        case WM_CAPTURECHANGED: {
            g_vh.draggingLoop = false;
            if (g_vh.draggingScrollbar) {
                g_vh.draggingScrollbar = false;
                if (g_vh.renderer) g_vh.renderer->SetScrollbarState(false, false);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            // 双击某条谱表小节 -> 精确选中该轨对应 MIDI Item、定位光标并切回原生钢琴卷帘直接编辑
            if (g_vh.renderer) {
                const float x = static_cast<float>(GET_X_LPARAM(lp));
                const float y = static_cast<float>(GET_Y_LPARAM(lp));
                const auto hit = g_vh.renderer->HitTest(x, y);
                if (hit.hit) {
                    MediaItem* targetItem = ResolveTrackItemAtSec(hit.trackPtr, hit.firstItem, hit.sec);
                    if (hit.trackPtr && SetOnlyTrackSelected) {
                        SetOnlyTrackSelected(hit.trackPtr);
                    }
                    g_vh.lastScoreModeCmd = kMidiCmdModePianoRoll;
                    if (targetItem && Main_OnCommandEx && SetMediaItemSelected) {
                        Main_OnCommandEx(kMainCmdUnselectAllItems, 0, nullptr);
                        SetMediaItemSelected(targetItem, true);
                        if (UpdateArrange) UpdateArrange();
                        Main_OnCommandEx(kMainCmdOpenMidiEditor, 0, nullptr);
                    }
                    if (SetEditCurPos2) SetEditCurPos2(nullptr, hit.sec, true, false);
                    HWND ed = (MIDIEditor_GetActive && MIDIEditor_GetActive()) ? MIDIEditor_GetActive() : g_vh.hookedEditor;
                    if (ed && IsWindow(ed) && MIDIEditor_OnCommand) {
                        ApplyEditorModeCmd(ed, kMidiCmdModePianoRoll);
                    }
                }
            }
            return 0;
        }
        case WM_RBUTTONUP: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ClientToScreen(hwnd, &pt);
            ShowCanvasContextMenu(hwnd, pt);
            return 0;
        }
        case WM_KEYDOWN: {
            const bool ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
            const float dpi = g_vh.renderer ? g_vh.renderer->DpiScale() : 1.0f;
            if (wp == VK_SPACE && Main_OnCommandEx) {
                Main_OnCommandEx(kMainCmdPlayStop, 0, nullptr);
                return 0;
            }
            if (ctrl && (wp == VK_OEM_PLUS || wp == VK_ADD)) {
                VerticalScorePrefs p = NativeNotationVerticalHook::GetPrefs();
                p.zoom = std::clamp(p.zoom + 0.10, 0.55, 1.85);
                NativeNotationVerticalHook::SetPrefs(p);
                return 0;
            }
            if (ctrl && (wp == VK_OEM_MINUS || wp == VK_SUBTRACT)) {
                VerticalScorePrefs p = NativeNotationVerticalHook::GetPrefs();
                p.zoom = std::clamp(p.zoom - 0.10, 0.55, 1.85);
                NativeNotationVerticalHook::SetPrefs(p);
                return 0;
            }
            if (ctrl && (wp == '0' || wp == VK_NUMPAD0)) {
                VerticalScorePrefs p = NativeNotationVerticalHook::GetPrefs();
                p.zoom = 1.0;
                NativeNotationVerticalHook::SetPrefs(p);
                return 0;
            }
            if (wp == VK_PRIOR) {
                RECT rc{}; GetClientRect(hwnd, &rc);
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY -= static_cast<float>(rc.bottom - rc.top) * 0.85f;
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_NEXT) {
                RECT rc{}; GetClientRect(hwnd, &rc);
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY += static_cast<float>(rc.bottom - rc.top) * 0.85f;
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_UP) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY -= 64.0f * dpi;
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_DOWN) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY += 64.0f * dpi;
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_HOME) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY = 0.0f;
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wp == VK_END && g_vh.renderer) {
                g_vh.lastManualScrollMs = GetTickCount64();
                g_vh.scrollY = g_vh.renderer->DocHeight();
                ClampScroll(); InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) {
                PostMessageW(g_vh.hookedEditor, msg, wp, lp);
                return 0;
            }
            break;
        }
        case WM_SYSKEYDOWN: {
            // 直接响应 Alt+1/2/3 原生视图切换，避免焦点在子画布时被吞键
            if (g_vh.hookedEditor && IsWindow(g_vh.hookedEditor) && MIDIEditor_OnCommand) {
                if (wp == '1') { RecordUserModeChoice(g_vh.hookedEditor, kMidiCmdModePianoRoll); ApplyEditorModeCmd(g_vh.hookedEditor, kMidiCmdModePianoRoll); return 0; }
                if (wp == '2') { RecordUserModeChoice(g_vh.hookedEditor, kMidiCmdModeNamedNotes); ApplyEditorModeCmd(g_vh.hookedEditor, kMidiCmdModeNamedNotes); return 0; }
                if (wp == '3') { RecordUserModeChoice(g_vh.hookedEditor, kMidiCmdModeEventList); ApplyEditorModeCmd(g_vh.hookedEditor, kMidiCmdModeEventList); return 0; }
            }
            if (g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) {
                PostMessageW(g_vh.hookedEditor, msg, wp, lp);
                return 0;
            }
            break;
        }
        case WM_DESTROY: {
            if (g_vh.renderer) g_vh.renderer->Shutdown();
            g_vh.renderer.reset();
            g_vh.canvasHwnd = nullptr;
            g_vh.canvasVisible = false;
            g_vh.draggingLoop = false;
            g_vh.draggingScrollbar = false;
            g_vh.hoveringScrollbar = false;
            g_vh.trackingMouseLeave = false;
            return 0;
        }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void HideCanvasOverlay() {
    if (g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd)) {
        if (GetCapture() == g_vh.canvasHwnd) ReleaseCapture();
        if (g_vh.canvasVisible) {
            ShowWindow(g_vh.canvasHwnd, SW_HIDE);
        }
    }
    const bool wasVisible = g_vh.canvasVisible;
    g_vh.canvasVisible = false;
    g_vh.draggingLoop = false;
    g_vh.draggingScrollbar = false;
    g_vh.hoveringScrollbar = false;
    g_vh.trackingMouseLeave = false;
    if (g_vh.hookedMidiView && IsWindow(g_vh.hookedMidiView)) {
        ApplyMidiViewClipStyle(g_vh.hookedMidiView, false);
        if (wasVisible) {
            InvalidateRect(g_vh.hookedMidiView, nullptr, TRUE);
        }
    }
}

void ActivateCanvasOverlayOnHost(HWND host) {
    static thread_local bool s_inActivate = false;
    if (s_inActivate) return;
    if (!host || !IsWindow(host) || !g_vh.canvasHwnd || !IsWindow(g_vh.canvasHwnd)) return;

    s_inActivate = true;
    ApplyMidiViewClipStyle(host, true);
    RECT rc{};
    GetClientRect(host, &rc);
    const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));
    SetWindowPos(g_vh.canvasHwnd, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_NOCOPYBITS);
    if (g_vh.renderer) {
        g_vh.renderer->Resize(w, h);
    }
    g_vh.canvasVisible = true;
    g_vh.lastDrawnSec = -1.0;
    // 在显示画布之前同步完成首次数据构建，避免首帧闪白板
    if (g_vh.liveDoc.Empty() || g_vh.forceRebuild) {
        RebuildLiveScoreIfNeeded(true);
    } else {
        RebuildLiveScoreIfNeeded(false);
    }
    ShowWindow(g_vh.canvasHwnd, SW_SHOWNA);
    RedrawWindow(g_vh.canvasHwnd, nullptr, nullptr, RDW_INVALIDATE | RDW_UPDATENOW);
    s_inActivate = false;
}

LRESULT CALLBACK MidiViewSizeSubclassProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR /*uid*/, DWORD_PTR /*ref*/) {
    // 在 midiscoreview 即将显示瞬间（首帧 WM_PAINT 之前）同步激活垂直总谱覆盖层，杜绝先闪原生水平乐谱
    HWND ownerEditor = GetParent(hwnd);
    if (ShouldSuppressNotationOverlay(ownerEditor)) {
        if (g_vh.canvasVisible) HideCanvasOverlay();
        if (msg == WM_SHOWWINDOW && wp == TRUE) {
            ScheduleRestoreNormalMode(ownerEditor);
            return 0;
        }
        if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
            auto* pos = reinterpret_cast<WINDOWPOS*>(lp);
            if ((pos->flags & SWP_SHOWWINDOW) != 0) {
                pos->flags &= ~SWP_SHOWWINDOW;
                pos->flags |= SWP_NOZORDER | SWP_NOACTIVATE;
                ScheduleRestoreNormalMode(ownerEditor);
            }
        } else if (msg == WM_ERASEBKGND) {
            return 1;
        } else if (msg == WM_PAINT) {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
        return DefSubclassProc(hwnd, msg, wp, lp);
    }
    const bool ownerIsScoreTrack = IsScoreImportedTrack(GetEditorActiveTrack(ownerEditor));
    if (msg == WM_SHOWWINDOW && wp == TRUE) {
        if (ownerIsScoreTrack && NativeNotationVerticalHook::IsEnabled() && !g_vh.canvasVisible) {
            ActivateCanvasOverlayOnHost(hwnd);
        } else if (!ownerIsScoreTrack && g_vh.canvasVisible) {
            HideCanvasOverlay();
        }
    } else if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
        auto* pos = reinterpret_cast<const WINDOWPOS*>(lp);
        if ((pos->flags & SWP_SHOWWINDOW) != 0 && ownerIsScoreTrack &&
            NativeNotationVerticalHook::IsEnabled() && !g_vh.canvasVisible) {
            ActivateCanvasOverlayOnHost(hwnd);
        } else if ((pos->flags & SWP_HIDEWINDOW) != 0 && g_vh.canvasVisible) {
            HideCanvasOverlay();
        }
    }

    const bool overlayActive = g_vh.canvasVisible && g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd);
    if (overlayActive) {
        if (msg == WM_ERASEBKGND) {
            return 1;
        }
        if (msg == WM_PAINT) {
            // 覆盖激活时吃掉宿主 midiscoreview 自身 LICE BitBlt 重绘，彻底杜绝 D2D/GDI 互相冲刷闪烁
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            EndPaint(hwnd, &ps);
            return 0;
        }
    }

    if (msg == WM_SIZE || msg == WM_WINDOWPOSCHANGED) {
        const LRESULT ret = DefSubclassProc(hwnd, msg, wp, lp);
        if (g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd)) {
            RECT rc{};
            GetClientRect(hwnd, &rc);
            const int w = static_cast<int>(rc.right - rc.left);
            const int h = static_cast<int>(rc.bottom - rc.top);
            if (w > 0 && h > 0) {
                SetWindowPos(g_vh.canvasHwnd, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_NOCOPYBITS);
            }
        }
        return ret;
    }

    if (msg == WM_SHOWWINDOW && wp == FALSE && g_vh.canvasVisible) {
        HideCanvasOverlay();
    } else if (msg == WM_NCDESTROY) {
        g_vh.midiViewClipApplied = false;
        g_vh.midiViewHadClipChildren = false;
        if (g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd)) {
            DestroyWindow(g_vh.canvasHwnd);
        }
        g_vh.hookedMidiView = nullptr;
        g_vh.hookedEditor = nullptr;
        RemoveWindowSubclass(hwnd, MidiViewSizeSubclassProc, kMidiViewHookSubclassId);
    }
    return DefSubclassProc(hwnd, msg, wp, lp);
}

void DetachHookedMidiView(bool isProcessTerminating) {
    if (!isProcessTerminating) {
        if (g_vh.hookedMidiView && IsWindow(g_vh.hookedMidiView)) {
            ApplyMidiViewClipStyle(g_vh.hookedMidiView, false);
        }
        if (g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd)) {
            DestroyWindow(g_vh.canvasHwnd);
        }
        if (g_vh.hookedMidiView && IsWindow(g_vh.hookedMidiView)) {
            RemoveWindowSubclass(g_vh.hookedMidiView, MidiViewSizeSubclassProc, kMidiViewHookSubclassId);
            InvalidateRect(g_vh.hookedMidiView, nullptr, TRUE);
        }
    }
    g_vh.canvasHwnd = nullptr;
    g_vh.canvasVisible = false;
    g_vh.midiViewClipApplied = false;
    g_vh.midiViewHadClipChildren = false;
    g_vh.hookedMidiView = nullptr;
    g_vh.hookedEditor = nullptr;
    g_vh.lastDrawnSec = -1.0;
    g_vh.lastDrawnPlaying = false;
    g_vh.renderer.reset();
}

bool EnsureCanvasAttached(HWND editorHwnd, HWND midiViewHwnd) {
    if (g_vh.hookedMidiView == midiViewHwnd && g_vh.canvasHwnd && IsWindow(g_vh.canvasHwnd) && g_vh.renderer) {
        g_vh.hookedEditor = editorHwnd;
        RECT rc{};
        GetClientRect(midiViewHwnd, &rc);
        RECT crc{};
        GetClientRect(g_vh.canvasHwnd, &crc);
        const int w = static_cast<int>(rc.right - rc.left);
        const int h = static_cast<int>(rc.bottom - rc.top);
        if (w > 0 && h > 0 &&
            (w != (crc.right - crc.left) || h != (crc.bottom - crc.top))) {
            SetWindowPos(g_vh.canvasHwnd, HWND_TOP, 0, 0, w, h, SWP_NOACTIVATE | SWP_NOCOPYBITS);
        }
        return true;
    }

    DetachHookedMidiView(false);
    if (!midiViewHwnd || !IsWindow(midiViewHwnd)) return false;

    HINSTANCE hi = ReaperBridge::SelfInstance();
    if (!g_vh.canvasClsReg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_DBLCLKS;
        wc.lpfnWndProc = VerticalCanvasWndProc;
        wc.hInstance = hi;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kCanvasWndClass;
        if (RegisterClassExW(&wc) || GetLastError() == ERROR_CLASS_ALREADY_EXISTS) {
            g_vh.canvasClsReg = true;
        }
    }

    SetWindowSubclass(midiViewHwnd, MidiViewSizeSubclassProc, kMidiViewHookSubclassId, 0);
    RECT rc{};
    GetClientRect(midiViewHwnd, &rc);
    const int w = (std::max)(1, static_cast<int>(rc.right - rc.left));
    const int h = (std::max)(1, static_cast<int>(rc.bottom - rc.top));

    HWND cv = CreateWindowExW(
        0, kCanvasWndClass, L"",
        WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | WS_TABSTOP,
        0, 0, w, h,
        midiViewHwnd, nullptr, hi, nullptr);
    if (!cv) {
        RemoveWindowSubclass(midiViewHwnd, MidiViewSizeSubclassProc, kMidiViewHookSubclassId);
        return false;
    }

    auto renderer = std::make_unique<VerticalScoreRenderer>();
    if (!renderer->Initialize(cv)) {
        // D2D 初始化失败时立即安全回退，绝不留下空白子窗口遮死原生乐谱视图
        DestroyWindow(cv);
        RemoveWindowSubclass(midiViewHwnd, MidiViewSizeSubclassProc, kMidiViewHookSubclassId);
        return false;
    }

    g_vh.hookedEditor = editorHwnd;
    g_vh.hookedMidiView = midiViewHwnd;
    g_vh.canvasHwnd = cv;
    renderer->SetPdfPageReadyCallback([]() {
        if (!g_vh.pdfPageInvalidatePosted.exchange(true, std::memory_order_acq_rel)) {
            ReaperBridge::PostUiTask([]() {
                g_vh.pdfPageInvalidatePosted.store(false, std::memory_order_release);
                if (g_vh.renderer) {
                    g_vh.renderer->CommitPendingPdfLoad();
                }
                if (g_vh.canvasHwnd && g_vh.canvasVisible && IsWindow(g_vh.canvasHwnd)) {
                    InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
                }
            });
        }
    });
    g_vh.renderer = std::move(renderer);
    g_vh.renderer->Resize(w, h);
    if (g_vh.hasPendingPdfResult) {
        MuseScoreRenderResult pending = std::move(g_vh.pendingPdfResult);
        g_vh.hasPendingPdfResult = false;
        g_vh.renderer->LoadPdfScoreAsync(pending.pdfPath, std::move(pending.posMap), [](bool ok) {
            if (!ok || !g_vh.renderer) return;
            const ProjectSnapshot ps = ProjectContext::Snapshot();
            const bool transportActive = ps.isPlaying || ps.isPaused;
            const double curSec = transportActive ? ps.playPosSec : ps.editCursorSec;
            g_vh.renderer->UpdatePlayhead(curSec, transportActive);
            ClampScroll();
            if (g_vh.canvasHwnd && g_vh.canvasVisible) {
                InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
            }
        });
    }
    g_vh.lastDrawnSec = -1.0;
    g_vh.forceRebuild = true;
    return true;
}

void SyncVerticalScoreOverlayTick() {
    VerticalScorePrefs p;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        p = g_vh.prefs;
        if (g_vh.prefsSaveDueMs != 0 && GetTickCount64() >= g_vh.prefsSaveDueMs) {
            g_vh.prefsSaveDueMs = 0;
            SavePrefsToStore(g_vh.prefs);
        }
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();

    if (ms.editorHwnd && SyncEditorTrackMode(ms.editorHwnd, ms.activeTrack, ms.scoreViewHwnd)) {
        if (!IsScoreImportedTrack(ms.activeTrack ? ms.activeTrack : GetEditorActiveTrack(ms.editorHwnd))) {
            HideCanvasOverlay();
            return;
        }
    }

    // 只要 MIDI 编辑器存在 midiscoreview（哪怕当前还在钢琴卷帘模式），提前预挂载隐藏画布与子类化，
    // 确保切入乐谱模式收到 WM_SHOWWINDOW 的同一毫秒即刻接管，彻底消除先闪一帧原生视图。
    if (p.enabled && ms.editorHwnd && !ShouldSuppressNotationOverlay(ms.editorHwnd) &&
        IsScoreImportedTrack(ms.activeTrack ? ms.activeTrack : GetEditorActiveTrack(ms.editorHwnd)) &&
        ms.scoreViewHwnd && IsWindow(ms.scoreViewHwnd) &&
        g_vh.hookedMidiView != ms.scoreViewHwnd) {
        EnsureCanvasAttached(ms.editorHwnd, ms.scoreViewHwnd);
    }

    HWND targetEditor = ms.editorHwnd;
    HWND targetHost = nullptr;
    if (ms.scoreViewHwnd && IsWindow(ms.scoreViewHwnd) && IsWindowVisible(ms.scoreViewHwnd)) {
        targetHost = ms.scoreViewHwnd;
    } else if (ms.mode == MidiViewMode::Notation &&
               ms.midiViewHwnd && IsWindow(ms.midiViewHwnd) && IsWindowVisible(ms.midiViewHwnd)) {
        targetHost = ms.midiViewHwnd;
    } else if (!ms.editorHwnd &&
               g_vh.hookedEditor && IsWindow(g_vh.hookedEditor) &&
               g_vh.hookedMidiView && IsWindow(g_vh.hookedMidiView) && IsWindowVisible(g_vh.hookedMidiView)) {
        // 焦点临时切到主窗口/混音台等非 MIDI 编辑器面板时，只要原 midiscoreview 仍可见则保持画面不闪烁
        targetEditor = g_vh.hookedEditor;
        targetHost = g_vh.hookedMidiView;
    }

    const bool activeIsScore = IsScoreImportedTrack(
        ms.activeTrack ? ms.activeTrack : GetEditorActiveTrack(targetEditor));
    const bool wantOverlay = p.enabled && activeIsScore && targetEditor != nullptr && targetHost != nullptr;

    if (!wantOverlay) {
        HideCanvasOverlay();
        return;
    }

    if (!EnsureCanvasAttached(targetEditor, targetHost)) return;
    if (!g_vh.canvasHwnd || !IsWindow(g_vh.canvasHwnd)) return;

    if (!g_vh.canvasVisible) {
        ActivateCanvasOverlayOnHost(targetHost);
    }

    RebuildLiveScoreIfNeeded(false);

    // 同步循环区与实时播放指针（取消函数内 static 节流，保证重开/缩放后立即可见）
    const ProjectSnapshot ps = ProjectContext::Snapshot();
    if (g_vh.renderer) {
        double ls = 0.0, le = 0.0;
        if (GetSet_LoopTimeRange2) GetSet_LoopTimeRange2(nullptr, false, true, &ls, &le, false);
        g_vh.renderer->SetLoopRange(ls, le);

        const bool transportActive = ps.isPlaying || ps.isPaused;
        const double curSec = transportActive ? ps.playPosSec : ps.editCursorSec;
        const bool needPlayheadRedraw = (std::abs(curSec - g_vh.lastDrawnSec) > 0.004) ||
                                        (transportActive != g_vh.lastDrawnPlaying);
        bool scrolled = false;
        if (needPlayheadRedraw) {
            g_vh.lastDrawnSec = curSec;
            g_vh.lastDrawnPlaying = transportActive;
            g_vh.renderer->UpdatePlayhead(curSec, transportActive);
        }

        const ULONGLONG nowMs = GetTickCount64();
        const uint64_t curLayoutVer = g_vh.renderer->LayoutVersion();
        if (curLayoutVer != g_vh.lastAutoScrollLayoutVer) {
            g_vh.lastAutoScrollLayoutVer = curLayoutVer;
            g_vh.autoScrollActive = false;
        }
        if (ps.isPlaying && !g_vh.lastTickPlaying) {
            g_vh.lastManualScrollMs = 0;
            g_vh.autoScrollActive = false;
            g_vh.lastAutoScrollTickMs = nowMs;
        }
        g_vh.lastTickPlaying = ps.isPlaying;

        const bool manualScrollCooldown = (g_vh.lastManualScrollMs != 0) && ((nowMs - g_vh.lastManualScrollMs) < 2500);
        if (ps.isPlaying && p.followPlayback && !manualScrollCooldown &&
            !g_vh.draggingScrollbar && !g_vh.draggingLoop) {
            RECT rc{};
            GetClientRect(g_vh.canvasHwnd, &rc);
            const float viewH = static_cast<float>(rc.bottom - rc.top);
            // 动画进行中以已锁定的目标位置判定是否需要再翻滚，避免进入死区后提前中止
            const float baseY = g_vh.autoScrollActive ? g_vh.autoScrollTargetY : g_vh.scrollY;
            float nextTargetY = baseY;
            if (g_vh.renderer->ComputeAutoScrollTarget(
                    g_vh.renderer->CurrentMeasure(), viewH, baseY, nextTargetY)) {
                g_vh.autoScrollTargetY = nextTargetY;
                g_vh.autoScrollActive = true;
            }
            if (g_vh.autoScrollActive) {
                const float diff = g_vh.autoScrollTargetY - g_vh.scrollY;
                if (std::abs(diff) <= 0.75f) {
                    g_vh.scrollY = g_vh.autoScrollTargetY;
                    g_vh.autoScrollActive = false;
                } else {
                    const float dtSec = (g_vh.lastAutoScrollTickMs != 0)
                                            ? std::clamp(static_cast<float>(nowMs - g_vh.lastAutoScrollTickMs) * 0.001f, 0.008f, 0.08f)
                                            : 0.033f;
                    const float alpha = 1.0f - std::exp(-11.0f * dtSec);
                    g_vh.scrollY += diff * alpha;
                }
                ClampScroll();
                scrolled = true;
            }
            g_vh.lastAutoScrollTickMs = nowMs;
        } else {
            g_vh.autoScrollActive = false;
            g_vh.lastAutoScrollTickMs = 0;
        }

        const bool busyRendering = (p.renderEngine == ScoreRenderEngine::MuseScorePdf && MuseScoreBackend::IsRendering());
        bool needCrispZoom = false;
        if (g_vh.renderer->NeedsDeferredPdfCrispRedraw()) {
            g_vh.renderer->MarkPdfZoomSettled();
            needCrispZoom = true;
        }
        bool needBusyAnim = false;
        if (busyRendering) {
            if (nowMs - g_vh.lastBusyBarPaintMs >= 48) {
                g_vh.lastBusyBarPaintMs = nowMs;
                needBusyAnim = true;
            }
        } else if (g_vh.lastPdfBusyBarDrawn) {
            needBusyAnim = true;
        }
        g_vh.lastPdfBusyBarDrawn = busyRendering;

        if (needPlayheadRedraw || scrolled || needCrispZoom || needBusyAnim) {
            InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
        }
    }
}

} // namespace

void NativeNotationVerticalHook::Initialize() {
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        g_vh.prefs = LoadPrefsFromStore();
    }
    g_vh.forceRebuild = true;

    g_vh.modeEvtToken = EventBus::Subscribe("midi_editor.mode_changed", [](const EventPayload&) {
        ReaperBridge::PostUiTask([]() { SyncVerticalScoreOverlayTick(); });
    });
    g_vh.takesEvtToken = EventBus::Subscribe("midi_editor.takes_changed", [](const EventPayload&) {
        ReaperBridge::PostUiTask([]() { SyncVerticalScoreOverlayTick(); });
    });
    g_vh.harmEvtToken = EventBus::Subscribe("harmony.timeline_changed", [](const EventPayload&) {
        g_vh.forceRebuild = true;
    });
    g_vh.harmScaleEvtToken = EventBus::Subscribe("harmony.scale_changed", [](const EventPayload&) {
        g_vh.forceRebuild = true;
    });
    g_vh.artEvtToken = EventBus::Subscribe("articulation.changed", [](const EventPayload&) {
        g_vh.forceRebuild = true;
    });
    if (!g_vh.cbtHook) {
        const DWORD mainTid = ReaperBridge::MainThreadId() ? ReaperBridge::MainThreadId() : GetCurrentThreadId();
        g_vh.cbtHook = SetWindowsHookExW(WH_CBT, &ScoreCbtProc, nullptr, mainTid);
    }
    if (plugin_register && !g_vh.preCmdHookRegistered) {
        plugin_register("hookcommand2", reinterpret_cast<void*>(&OnScorePreCommand2));
        g_vh.preCmdHookRegistered = true;
    }
    if (plugin_register && !g_vh.postCmdHookRegistered) {
        plugin_register("hookpostcommand2", reinterpret_cast<void*>(&OnScorePostCommand2));
        g_vh.postCmdHookRegistered = true;
    }
    g_vh.timerToken = ReaperBridge::AddTimerCallback([]() {
        SyncVerticalScoreOverlayTick();
    });
}

void NativeNotationVerticalHook::Shutdown(bool isProcessTerminating) {
    MuseScoreBackend::Shutdown();
    if (g_vh.cbtHook) {
        UnhookWindowsHookEx(g_vh.cbtHook);
        g_vh.cbtHook = nullptr;
    }
    if (!isProcessTerminating && plugin_register && g_vh.preCmdHookRegistered) {
        plugin_register("-hookcommand2", reinterpret_cast<void*>(&OnScorePreCommand2));
        g_vh.preCmdHookRegistered = false;
    }
    if (!isProcessTerminating && plugin_register && g_vh.postCmdHookRegistered) {
        plugin_register("-hookpostcommand2", reinterpret_cast<void*>(&OnScorePostCommand2));
        g_vh.postCmdHookRegistered = false;
    }
    if (!isProcessTerminating) {
        for (const auto& kv : g_vh.seenEditors) {
            if (kv.second.scoreView && IsWindow(kv.second.scoreView)) {
                RemoveWindowSubclass(kv.second.scoreView, ScoreViewSuppressSubclassProc, kScoreViewSuppressSubclassId);
            }
            if (kv.second.midiView && IsWindow(kv.second.midiView)) {
                RemoveWindowSubclass(kv.second.midiView, MidiViewKeepVisibleSubclassProc, kMidiViewKeepVisibleSubclassId);
            }
            if (kv.second.pianoView && IsWindow(kv.second.pianoView)) {
                RemoveWindowSubclass(kv.second.pianoView, MidiViewKeepVisibleSubclassProc, kMidiViewKeepVisibleSubclassId);
            }
            if (kv.first && IsWindow(kv.first)) {
                RemoveWindowSubclass(kv.first, EditorGuardSubclassProc, kEditorGuardSubclassId);
            }
        }
    }
    g_vh.seenEditors.clear();
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        if (g_vh.prefsSaveDueMs != 0) {
            g_vh.prefsSaveDueMs = 0;
            SavePrefsToStore(g_vh.prefs);
        }
    }
    if (g_vh.timerToken) {
        ReaperBridge::RemoveTimerCallback(g_vh.timerToken);
        g_vh.timerToken = 0;
    }
    if (g_vh.modeEvtToken) {
        EventBus::Unsubscribe(g_vh.modeEvtToken);
        g_vh.modeEvtToken = 0;
    }
    if (g_vh.takesEvtToken) {
        EventBus::Unsubscribe(g_vh.takesEvtToken);
        g_vh.takesEvtToken = 0;
    }
    if (g_vh.harmEvtToken) {
        EventBus::Unsubscribe(g_vh.harmEvtToken);
        g_vh.harmEvtToken = 0;
    }
    if (g_vh.harmScaleEvtToken) {
        EventBus::Unsubscribe(g_vh.harmScaleEvtToken);
        g_vh.harmScaleEvtToken = 0;
    }
    if (g_vh.artEvtToken) {
        EventBus::Unsubscribe(g_vh.artEvtToken);
        g_vh.artEvtToken = 0;
    }
    DetachHookedMidiView(isProcessTerminating);
}

bool NativeNotationVerticalHook::IsEnabled() noexcept {
    std::lock_guard<std::mutex> lock(g_vh.mutex);
    return g_vh.prefs.enabled;
}

void NativeNotationVerticalHook::SetEnabled(bool enabled) {
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        g_vh.prefs.enabled = enabled;
        g_vh.prefsSaveDueMs = 0;
        SavePrefsToStore(g_vh.prefs);
    }
    SyncVerticalScoreOverlayTick();
}

VerticalScorePrefs NativeNotationVerticalHook::GetPrefs() {
    std::lock_guard<std::mutex> lock(g_vh.mutex);
    return g_vh.prefs;
}

void NativeNotationVerticalHook::SetPrefs(const VerticalScorePrefs& prefs) {
    ApplyPrefsUpdate(prefs, false);
}

void NativeNotationVerticalHook::RequestRebuild() {
    g_vh.forceRebuild = true;
}

void NativeNotationVerticalHook::SyncNow() {
    SyncVerticalScoreOverlayTick();
}

void NativeNotationVerticalHook::SetImportCallback(std::function<void()> cb) {
    g_vh.onImportCb = std::move(cb);
}

void NativeNotationVerticalHook::NotifyScoreImported(const std::wstring& sourcePath) {
    if (sourcePath.empty()) return;
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    g_vh.pdfSyncedProject = proj;
    g_vh.pdfAutoTriggeredForProject = true;
    g_vh.activePdfSourcePath = sourcePath;
    g_vh.activePdfSourceMode = "file";
    ReaperBridge::SetProjectExt("score_sync_source_path", ReaperBridge::WideToUtf8(sourcePath), proj);
    ReaperBridge::SetProjectExt("score_sync_source_mode", "file", proj);

    const VerticalScorePrefs p = GetPrefs();
    if (p.renderEngine == ScoreRenderEngine::MuseScorePdf) {
        StartMuseScoreFileRender(sourcePath, false);
    }
}

void NativeNotationVerticalHook::LinkSourceScoreFile(const std::wstring& sourcePath) {
    if (sourcePath.empty()) return;
    VerticalScorePrefs p = GetPrefs();
    if (p.renderEngine != ScoreRenderEngine::MuseScorePdf) {
        p.renderEngine = ScoreRenderEngine::MuseScorePdf;
        ApplyPrefsUpdate(p, false);
    }
    NotifyScoreImported(sourcePath);
}

void NativeNotationVerticalHook::PickAndLinkSourceScoreFile() {
    std::wstring initDir;
    if (!g_vh.activePdfSourcePath.empty()) {
        const size_t slash = g_vh.activePdfSourcePath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) initDir = g_vh.activePdfSourcePath.substr(0, slash);
    }
    if (initDir.empty()) {
        initDir = ReaperBridge::Utf8ToWide(StateStore::GetString("score_last_dir"));
    }

    wchar_t buf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) ? g_vh.hookedEditor : ReaperBridge::MainHwnd();
    ofn.lpstrFile = buf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(buf));
    if (!initDir.empty()) ofn.lpstrInitialDir = initDir.c_str();
    ofn.lpstrFilter =
        L"乐谱与 PDF (*.mscz; *.mscx; *.musicxml; *.xml; *.mxl; *.pdf)\0*.mscz;*.mscx;*.musicxml;*.xml;*.mxl;*.pdf\0"
        L"MuseScore (*.mscz; *.mscx)\0*.mscz;*.mscx\0"
        L"MusicXML (*.musicxml; *.xml; *.mxl)\0*.musicxml;*.xml;*.mxl\0"
        L"PDF 乐谱 (*.pdf)\0*.pdf\0"
        L"所有文件 (*.*)\0*.*\0";
    ofn.nFilterIndex = 1;
    ofn.lpstrTitle = L"关联原谱";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    const std::wstring chosen(buf);
    const size_t slash = chosen.find_last_of(L"\\/");
    if (slash != std::wstring::npos) {
        StateStore::SetString("score_last_dir", ReaperBridge::WideToUtf8(chosen.substr(0, slash)), true);
    }
    LinkSourceScoreFile(chosen);
}

void NativeNotationVerticalHook::RerenderFromReaperMidi(bool forceRerender) {
    if (!MuseScoreBackend::IsAvailable()) return;
    VerticalScorePrefs p = GetPrefs();
    if (p.renderEngine != ScoreRenderEngine::MuseScorePdf) {
        p.renderEngine = ScoreRenderEngine::MuseScorePdf;
        ApplyPrefsUpdate(p, false);
    }
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    g_vh.pdfSyncedProject = proj;
    g_vh.pdfAutoTriggeredForProject = true;
    // 先刷新实时工程快照，再将其反导出为 MusicXML 交由 MuseScore 4 重排
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    HWND refEd = (ms.editorHwnd && IsWindow(ms.editorHwnd))
                     ? ms.editorHwnd
                     : ((g_vh.hookedEditor && IsWindow(g_vh.hookedEditor)) ? g_vh.hookedEditor : nullptr);
    std::vector<MediaItem_Take*> visTakes;
    if (p.followEditorTrackList) visTakes = CollectEditorVisibleTakes(refEd);
    g_vh.liveDoc = BuildLiveScoreFromReaper(p.followEditorTrackList, visTakes, g_vh.hiddenTrackGuids, false);
    g_vh.liveDocIsFull = true;
    if (g_vh.renderer) {
        g_vh.renderer->SetData(&g_vh.liveDoc, p);
    }
    StartMuseScoreMidiRender(forceRerender);
}

void NativeNotationVerticalHook::RefreshPublicationScore(bool forceRerender) {
    if (!MuseScoreBackend::IsAvailable()) return;
    VerticalScorePrefs p = GetPrefs();
    if (p.renderEngine != ScoreRenderEngine::MuseScorePdf) {
        p.renderEngine = ScoreRenderEngine::MuseScorePdf;
        ApplyPrefsUpdate(p, false);
    }
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    const std::string mode = !g_vh.activePdfSourceMode.empty()
                                 ? g_vh.activePdfSourceMode
                                 : ReaperBridge::GetProjectExt("score_sync_source_mode", proj);
    const std::wstring srcW = !g_vh.activePdfSourcePath.empty()
                                  ? g_vh.activePdfSourcePath
                                  : ReaperBridge::Utf8ToWide(ReaperBridge::GetProjectExt("score_sync_source_path", proj));
    if (mode == "file" && !srcW.empty()) {
        StartMuseScoreFileRender(srcW, forceRerender);
    } else {
        RerenderFromReaperMidi(forceRerender);
    }
}

void NativeNotationVerticalHook::AllowNextNotationOpen(uint64_t durationMs) noexcept {
    const ULONGLONG nowMs = GetTickCount64();
    const ULONGLONG nextUntil = nowMs + durationMs;
    ULONGLONG cur = g_vh.allowNotationUntilMs.load(std::memory_order_acquire);
    while (nextUntil > cur && !g_vh.allowNotationUntilMs.compare_exchange_weak(cur, nextUntil, std::memory_order_acq_rel)) {
    }
}

} // namespace rmf::score
