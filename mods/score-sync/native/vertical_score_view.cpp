#include "rmf/context_services.h"
#include "vertical_score_view.h"

#include "score_parsers.h"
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
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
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
constexpr double kGrandInnerGap = 42.0;       // 钢琴大谱表高低音谱表间距
constexpr double kTrackStaffGap = 42.0;       // 不同乐器谱表间距
constexpr double kSystemGap = 30.0;           // 上下两行总谱间距
constexpr double kPageDeskPad = 24.0;         // 纸张外围桌面留白
constexpr double kPageGapY = 26.0;            // 分页模式上下页距
constexpr double kPageMarginLeftFirst = 88.0; // 首行左侧留给乐器名称与钢琴大括号
constexpr double kPageMarginLeft = 46.0;      // 第 2 行起与右侧对称的 A4 出版页边距
constexpr double kPageMarginRight = 46.0;
constexpr double kPageMarginTop = 36.0;
constexpr double kPageMarginBottom = 36.0;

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

struct ChordSpellHint {
    bool valid = false;
    bool preferFlats = false;
};

ChordSpellHint BuildChordSpellHint(const std::string& symbol, int keyFifths) {
    ChordSpellHint hint;
    if (symbol.empty()) {
        hint.preferFlats = (keyFifths < 0);
        return hint;
    }
    theory::ParsedChord pc;
    if (!theory::ParseChordSymbol(symbol, pc)) {
        hint.preferFlats = (keyFifths < 0);
        return hint;
    }
    hint.valid = true;
    const bool hasFlatChar = (symbol.find('b') != std::string::npos || symbol.find("♭") != std::string::npos);
    const bool hasSharpChar = (symbol.find('#') != std::string::npos || symbol.find("♯") != std::string::npos);
    if (hasFlatChar && !hasSharpChar) {
        hint.preferFlats = true;
    } else if (hasSharpChar && !hasFlatChar) {
        hint.preferFlats = false;
    } else if (pc.isMinor) {
        static constexpr bool kMinorPrefFlats[12] = {
            true, false, true, true, false, true, false, true, true, false, true, false
        };
        hint.preferFlats = kMinorPrefFlats[((pc.root % 12) + 12) % 12];
    } else if (pc.quality == "dim") {
        hint.preferFlats = true;
    } else {
        static constexpr bool kMajPrefFlats[12] = {
            false, true, false, true, false, true, false, false, true, false, true, false
        };
        hint.preferFlats = kMajPrefFlats[((pc.root % 12) + 12) % 12] ||
                           (keyFifths < 0 && pc.root != 4 && pc.root != 9 && pc.root != 11);
    }
    return hint;
}

std::pair<int, int> SpellMidiContextual(int midi,
                                        int8_t spelledStep,
                                        int8_t spelledAlter,
                                        int keyFifths,
                                        const ChordSpellHint& hint) noexcept {
    midi = std::clamp(midi, 0, 127);
    if (spelledStep >= 0 && spelledStep < 7) {
        const int rawSemis = kStepSemitone[spelledStep] + static_cast<int>(spelledAlter);
        const int oct = static_cast<int>(std::llround(static_cast<double>(midi - rawSemis) / 12.0)) - 1;
        return {oct * 7 + static_cast<int>(spelledStep), static_cast<int>(spelledAlter)};
    }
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
    const bool useFlat = hint.valid ? hint.preferFlats : (keyFifths < 0);
    if (useFlat) {
        for (int step = 0; step < 7; ++step) {
            if (((kStepSemitone[step] - 1 + 12) % 12) == pc) return {oct * 7 + step, -1};
        }
    }
    for (int step = 0; step < 7; ++step) {
        if (((kStepSemitone[step] + 1) % 12) == pc) return {oct * 7 + step, +1};
    }
    return {oct * 7, 0};
}

std::wstring EncodeSmuflTimeSig(int val) {
    const std::wstring s = std::to_wstring((std::max)(0, val));
    std::wstring out;
    out.reserve(s.size());
    for (wchar_t ch : s) {
        if (ch >= L'0' && ch <= L'9') {
            out.push_back(static_cast<wchar_t>(0xE080 + (ch - L'0')));
        }
    }
    return out;
}

std::wstring MapDynamicToSmufl(const std::string& raw) {
    std::string d;
    for (char c : raw) {
        if (std::isalpha(static_cast<unsigned char>(c))) {
            d.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    if (d == "ppp") return L"\xE529";
    if (d == "pp")  return L"\xE52A";
    if (d == "p")   return L"\xE520";
    if (d == "mp")  return L"\xE52B";
    if (d == "mf")  return L"\xE52C";
    if (d == "f")   return L"\xE522";
    if (d == "ff")  return L"\xE52F";
    if (d == "fff") return L"\xE530";
    if (d == "fp")  return L"\xE52E";
    if (d == "sf")  return L"\xE536";
    if (d == "sfp") return L"\xE537";
    if (d == "sfz") return L"\xE539";
    if (d == "rfz") return L"\xE53D";
    if (d == "rf")  return L"\xE53C";
    if (d == "fz")  return L"\xE535";
    return {};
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
    return 16.0 + 24.5 * std::pow(q, 0.58);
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
    int8_t spelledStep = -1; // 0=C..6=B, -1=按和声语境自动拼写
    int8_t spelledAlter = 0;
    int staff = 0;           // 0 = 主谱/右手, 1 = 大谱表左手
    int voiceSlot = 0;       // 0 = Voice 1 (双声部符干朝上), 1 = Voice 2 (双声部符干朝下)
    int measureIndex = 0;
    int velocity = 84;
    std::string lyric;
    std::string finger;
    bool isGrace = false;
    bool explicitTieStart = false;
    bool explicitTieStop = false;
    bool hasExplicitTies = false;
};

struct LiveTrackPart {
    std::string guid;
    MediaTrack* trackPtr = nullptr;
    MediaItem* firstItem = nullptr;
    std::vector<MediaItem*> items;
    std::string name;
    std::string clef = "G"; // "G", "G8vb", "G8va", "F", "F8vb", "C3", "C4", "PERC"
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
    bool startRepeat = false;
    bool endRepeat = false;
    bool endDoubleBarline = false;
    bool lineBreakAfter = false;
    bool pageBreakAfter = false;
    std::vector<int> voltaNumbers;
};

struct LiveScoreSnapshot {
    std::string title;
    std::string subtitle;
    std::string credits;
    std::string tempoExpression;
    bool fromSourceFile = false;
    std::wstring sourceFilePath;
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

bool NameSuggestsRightHand(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("右手") != std::string::npos ||
           lo.find("right hand") != std::string::npos ||
           lo.find("(rh)") != std::string::npos ||
           lo.find(" rh") != std::string::npos ||
           lo.find("_rh") != std::string::npos ||
           lo.find("-rh") != std::string::npos ||
           lo.find("r.h") != std::string::npos ||
           (lo.size() >= 2 && lo.compare(lo.size() - 2, 2, "rh") == 0);
}

bool NameSuggestsLeftHand(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("左手") != std::string::npos ||
           lo.find("left hand") != std::string::npos ||
           lo.find("(lh)") != std::string::npos ||
           lo.find(" lh") != std::string::npos ||
           lo.find("_lh") != std::string::npos ||
           lo.find("-lh") != std::string::npos ||
           lo.find("l.h") != std::string::npos ||
           (lo.size() >= 2 && lo.compare(lo.size() - 2, 2, "lh") == 0);
}

bool NameSuggestsBass(const std::string& name) {
    std::string lo = name;
    std::transform(lo.begin(), lo.end(), lo.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return name.find("贝斯") != std::string::npos ||
           name.find("低音") != std::string::npos ||
           name.find("大提琴") != std::string::npos ||
           lo.find("bass") != std::string::npos ||
           lo.find("cello") != std::string::npos ||
           lo.find("tuba") != std::string::npos ||
           lo.find("trombone") != std::string::npos ||
           lo.find("contrabass") != std::string::npos;
}

bool NameSuggestsPiano(const std::string& name) {
    if (NameSuggestsRightHand(name) || NameSuggestsLeftHand(name)) return false;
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
                    while (!f.empty() && std::isspace(static_cast<unsigned char>(f.front()))) f.erase(f.begin());
                    if (!f.empty() && f.front() == '"') {
                        const size_t qEnd = f.find('"', 1);
                        f = (qEnd != std::string::npos) ? f.substr(1, qEnd - 1) : f.substr(1);
                    } else if (auto sp = f.find_first_of(" \t\r\n"); sp != std::string::npos) {
                        f.resize(sp);
                    }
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
        if (IsChordOrLyricHelperTrack(tr, trName)) continue;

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
            if (TakeIsMIDI && !TakeIsMIDI(take)) return;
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

    auto secToTick = [&](double s) -> int { return doc.SecToTick(s); };

    // 直读 .mscz / MusicXML 原谱时仅需小节时间轴、轨道句柄与表达映射演奏法，跳过全量 MIDI 扫描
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
            part.isGrandStaff = NameSuggestsPiano(rt.name);
            part.accentRgb = rt.rgb;
            part.hiddenByUser = (!followTrackList && hiddenGuids.count(rt.guid) > 0);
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
        return doc;
    }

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

        // 自动判定谱号与钢琴大谱表分谱（支持单手钢琴轨防空谱表及普通多轨智能谱号）
        bool hasExplicitStaff0 = false;
        bool hasExplicitStaff1 = false;
        for (const auto& ln : part.notes) {
            if (ln.staff == 0) hasExplicitStaff0 = true;
            else if (ln.staff == 1) hasExplicitStaff1 = true;
        }
        const bool isRhNamed = NameSuggestsRightHand(part.name);
        const bool isLhNamed = NameSuggestsLeftHand(part.name);
        if (isRhNamed && !hasExplicitStaff1) {
            part.isGrandStaff = false;
            if (part.clef != "PERC") part.clef = "G";
        } else if (isLhNamed && !hasExplicitStaff0) {
            part.isGrandStaff = false;
            if (part.clef != "PERC") part.clef = "F";
        }

        const double avgPitch = static_cast<double>(pitchSum) / static_cast<double>(part.notes.size());
        if (!part.isGrandStaff && part.clef != "PERC") {
            if (NameSuggestsPiano(part.name) && minPitch < 55 && maxPitch > 64) {
                part.isGrandStaff = true;
                part.clef = "G";
            } else if (part.clef == "G" && NameSuggestsBass(part.name)) {
                part.clef = "F";
            } else if (part.clef == "G" && NameSuggestsMelodyOrVocal(part.name) && avgPitch < 60.0 && maxPitch < 76) {
                // 男声/吉他等低八度旋律轨使用 G8vb 高音谱号，避免音符落到下加 3-4 线
                part.clef = "G8vb";
            } else if (part.clef == "G" && !isRhNamed && avgPitch < 54.0 && maxPitch < 68) {
                part.clef = "F";
            }
        }
        for (auto& ln : part.notes) {
            if (!part.isGrandStaff) {
                ln.staff = 0;
            } else if (ln.staff < 0) {
                ln.staff = (ln.midi < 60) ? 1 : 0;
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
    const auto sharedChords = HarmonyContext::SharedChordTimeline();
    if (!sharedChords->empty()) {
        for (const auto& c : *sharedChords) {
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

    // 5. 读取共享 ProjectContext 缓存的段落标记与工程 Regions（去重并在段落/Region 边界自动补双小节线）
    const auto sharedMarkers = ProjectContext::SharedMarkers();
    for (const auto& mk : *sharedMarkers) {
        if (!mk.name.empty()) {
            const int mi = doc.FindMeasureAtSec(mk.startSec);
            const int tk = secToTick(mk.startSec);
            bool dup = false;
            for (const auto& ex : doc.markers) {
                if (ex.measureIndex == mi && ex.name == mk.name) {
                    dup = true;
                    break;
                }
            }
            if (!dup) {
                doc.markers.push_back(ScoreMarker{mi, tk, mk.startSec, mk.name});
            }
            if (mi > 0 && mi < static_cast<int>(doc.measures.size()) &&
                std::abs(tk - doc.measures[static_cast<size_t>(mi)].startTick) <= kTPQ / 4) {
                doc.measures[static_cast<size_t>(mi - 1)].endDoubleBarline = true;
            }
            if (mk.isRegion && mk.endSec > mk.startSec + 0.05) {
                const int endTk = secToTick(mk.endSec);
                const int endMi = doc.FindMeasureAtSec(mk.endSec);
                if (endMi > 0 && endMi < static_cast<int>(doc.measures.size()) &&
                    std::abs(endTk - doc.measures[static_cast<size_t>(endMi)].startTick) <= kTPQ / 4) {
                    doc.measures[static_cast<size_t>(endMi - 1)].endDoubleBarline = true;
                }
            }
        }
    }
    std::stable_sort(doc.markers.begin(), doc.markers.end(),
                     [](const ScoreMarker& a, const ScoreMarker& b) { return a.tick < b.tick; });

    // 6. 自动检测单谱表内的双声部重叠（如左手低音持续二分音符 + 上方八分音符伴奏）
    for (auto& part : doc.tracks) {
        const int scnt = part.isGrandStaff ? 2 : 1;
        for (int st = 0; st < scnt; ++st) {
            std::vector<size_t> idxs;
            for (size_t i = 0; i < part.notes.size(); ++i) {
                if (part.notes[i].staff == st && !part.notes[i].isGrace) idxs.push_back(i);
            }
            // 按小节与起音聚合不同时值簇，将低音长音归入 Voice 2
            size_t k = 0;
            while (k < idxs.size()) {
                const int mi = part.notes[idxs[k]].measureIndex;
                size_t endK = k + 1;
                while (endK < idxs.size() && part.notes[idxs[endK]].measureIndex == mi) ++endK;

                struct RawCluster {
                    int onset = 0;
                    int dur = 0;
                    double avgMidi = 60.0;
                    std::vector<size_t> noteIdxs;
                };
                std::vector<RawCluster> clusters;
                for (size_t i = k; i < endK; ++i) {
                    const auto& n = part.notes[idxs[i]];
                    bool merged = false;
                    for (auto& cl : clusters) {
                        if (std::abs(cl.onset - n.onsetTick) <= kTPQ / 24 &&
                            std::abs(cl.dur - n.durTick) <= kTPQ / 8) {
                            cl.noteIdxs.push_back(idxs[i]);
                            merged = true;
                            break;
                        }
                    }
                    if (!merged) {
                        clusters.push_back(RawCluster{n.onsetTick, n.durTick, static_cast<double>(n.midi), {idxs[i]}});
                    }
                }
                for (auto& cl : clusters) {
                    double s = 0.0;
                    for (size_t ni : cl.noteIdxs) s += part.notes[ni].midi;
                    cl.avgMidi = s / static_cast<double>(cl.noteIdxs.size());
                }
                std::stable_sort(clusters.begin(), clusters.end(), [](const RawCluster& a, const RawCluster& b) {
                    if (std::abs(a.onset - b.onset) > kTPQ / 24) return a.onset < b.onset;
                    return a.avgMidi > b.avgMidi;
                });
                int v0End = -1;
                for (const auto& cl : clusters) {
                    if (cl.onset >= v0End - kTPQ / 16) {
                        v0End = (std::max)(v0End, cl.onset + cl.dur);
                        for (size_t ni : cl.noteIdxs) part.notes[ni].voiceSlot = 0;
                    } else {
                        for (size_t ni : cl.noteIdxs) part.notes[ni].voiceSlot = 1;
                    }
                }
                k = endK;
            }
        }
    }

    return doc;
}

bool IsDirectScoreFilePath(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext == L".mscz" || ext == L".mscx" || ext == L".musicxml" || ext == L".mxl" || ext == L".xml";
}

// 直接从解析后的原谱 ScoreDocument 构造无损 MuseScore 视图快照，并与 REAPER 实时时间轴及轨道绑定同步
LiveScoreSnapshot BuildLiveScoreFromSourceDoc(const ScoreDocument& srcDoc,
                                              const LiveScoreSnapshot& reaperRef,
                                              bool followTrackList,
                                              const std::unordered_set<std::string>& hiddenGuids,
                                              bool preferLiveChords) {
    LiveScoreSnapshot doc;
    if (srcDoc.Empty()) return reaperRef;

    doc.fromSourceFile = true;
    doc.sourceFilePath = srcDoc.sourcePath;
    doc.title = !srcDoc.title.empty() ? srcDoc.title : reaperRef.title;
    doc.subtitle = srcDoc.subtitle;
    doc.credits = srcDoc.credits;
    doc.tempoExpression = srcDoc.tempoExpression;
    doc.keyFifths = srcDoc.keyFifths;
    doc.initialBpm = !srcDoc.tempoPoints.empty()
                         ? srcDoc.tempoPoints.front().bpm
                         : (reaperRef.initialBpm > 1.0 ? reaperRef.initialBpm : 100.0);

    const double tickScale = static_cast<double>(kTPQ) / static_cast<double>((std::max)(1, srcDoc.ticksPerQuarter));
    auto scaleTick = [&](int rawTick) noexcept -> int {
        return static_cast<int>(std::llround(static_cast<double>(rawTick) * tickScale));
    };

    const int numMeasures = static_cast<int>(srcDoc.measureTimelines.size());
    doc.measures.reserve(static_cast<size_t>(numMeasures));
    for (int mi = 0; mi < numMeasures; ++mi) {
        const auto& sm = srcDoc.measureTimelines[static_cast<size_t>(mi)];
        LiveMeasure lm;
        lm.index = mi;
        lm.startTick = scaleTick(sm.startTick);
        lm.endTick = (std::max)(lm.startTick + kTPQ / 4, scaleTick(sm.endTick));
        lm.num = (sm.timeBeats > 0) ? sm.timeBeats : 4;
        lm.den = (sm.timeBeatType > 0) ? sm.timeBeatType : 4;
        lm.startRepeat = sm.startRepeat;
        lm.endRepeat = sm.endRepeat;
        lm.endDoubleBarline = sm.endDoubleBarline;
        lm.lineBreakAfter = sm.lineBreakAfter;
        lm.pageBreakAfter = sm.pageBreakAfter;
        lm.voltaNumbers = sm.voltaNumbers;
        if (mi < static_cast<int>(reaperRef.measures.size())) {
            const auto& rm = reaperRef.measures[static_cast<size_t>(mi)];
            lm.startQn = rm.startQn;
            lm.endQn = rm.endQn;
            lm.startSec = rm.startSec;
            lm.endSec = rm.endSec;
            lm.bpm = rm.bpm;
            if (mi == 0 && rm.bpm > 1.0) doc.initialBpm = rm.bpm;
        } else {
            lm.startQn = static_cast<double>(lm.startTick) / static_cast<double>(kTPQ);
            lm.endQn = static_cast<double>(lm.endTick) / static_cast<double>(kTPQ);
            lm.startSec = sm.startSec;
            lm.endSec = (std::max)(sm.startSec + 0.05, sm.endSec);
            lm.bpm = doc.initialBpm;
        }
        doc.measures.push_back(std::move(lm));
    }

    // 若 REAPER 普通轨道比原谱延伸出更多小节，自动补齐尾部小节时间轴以免普通轨音符被裁切
    if (reaperRef.measures.size() > doc.measures.size()) {
        int tailTick = doc.measures.empty() ? 0 : doc.measures.back().endTick;
        for (size_t mi = doc.measures.size(); mi < reaperRef.measures.size(); ++mi) {
            LiveMeasure extra = reaperRef.measures[mi];
            const int durTicks = (std::max)(kTPQ / 4, extra.endTick - extra.startTick);
            extra.index = static_cast<int>(mi);
            extra.startTick = tailTick;
            extra.endTick = tailTick + durTicks;
            tailTick = extra.endTick;
            doc.measures.push_back(std::move(extra));
        }
    }
    const int totalMeasures = static_cast<int>(doc.measures.size());

    auto findMeasureForTick = [&](int scaledTick) noexcept -> int {
        if (doc.measures.empty()) return 0;
        if (scaledTick <= doc.measures.front().startTick) return 0;
        if (scaledTick >= doc.measures.back().endTick) return static_cast<int>(doc.measures.size()) - 1;
        auto it = std::upper_bound(doc.measures.begin(), doc.measures.end(), scaledTick,
                                   [](int t, const LiveMeasure& m) { return t < m.endTick; });
        return (it == doc.measures.end()) ? (static_cast<int>(doc.measures.size()) - 1) : it->index;
    };

    auto tickToProjSec = [&](int scaledTick) noexcept -> double {
        if (doc.measures.empty()) return 0.0;
        const int mi = findMeasureForTick(scaledTick);
        const auto& m = doc.measures[static_cast<size_t>(mi)];
        const double u = std::clamp(static_cast<double>(scaledTick - m.startTick) /
                                        static_cast<double>((std::max)(1, m.endTick - m.startTick)),
                                    0.0, 1.0);
        return m.startSec + u * (m.endSec - m.startSec);
    };

    // 检测工程是否存在导入乐谱轨，确保混合工程中普通 MIDI 轨不会误匹配并被原谱声部顶替
    bool projectHasScoreTracks = false;
    if (CountTracks && GetTrack) {
        ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
        const int tc = CountTracks(proj);
        for (int ti = 0; ti < tc; ++ti) {
            if (IsScoreImportedTrack(GetTrack(proj, ti))) {
                projectHasScoreTracks = true;
                break;
            }
        }
    }
    auto canMatchTrack = [&](size_t ri) noexcept -> bool {
        if (!projectHasScoreTracks) return true;
        return IsScoreImportedTrack(reaperRef.tracks[ri].trackPtr);
    };

    // 将原谱每个声部匹配回 REAPER 工程轨道（支持跟随轨道列表、混合普通多轨、双击回钢琴卷帘与表达映射联动）
    std::vector<bool> reaperUsed(reaperRef.tracks.size(), false);
    std::vector<int> matchedReaperIdx(srcDoc.parts.size(), -1);
    std::vector<int> reaperToSrcPart(reaperRef.tracks.size(), -1);
    for (size_t pIdx = 0; pIdx < srcDoc.parts.size(); ++pIdx) {
        const auto& pt = srcDoc.parts[pIdx];
        if (pt.notes.empty()) continue;
        for (size_t ri = 0; ri < reaperRef.tracks.size(); ++ri) {
            if (reaperUsed[ri] || !canMatchTrack(ri)) continue;
            if (reaperRef.tracks[ri].name == pt.name) {
                matchedReaperIdx[pIdx] = static_cast<int>(ri);
                reaperToSrcPart[ri] = static_cast<int>(pIdx);
                reaperUsed[ri] = true;
                break;
            }
        }
    }
    for (size_t pIdx = 0; pIdx < srcDoc.parts.size(); ++pIdx) {
        if (matchedReaperIdx[pIdx] >= 0 || srcDoc.parts[pIdx].notes.empty()) continue;
        const bool ptGrand = (srcDoc.parts[pIdx].staffCount >= 2 || srcDoc.parts[pIdx].isPiano);
        for (size_t ri = 0; ri < reaperRef.tracks.size(); ++ri) {
            if (reaperUsed[ri] || !canMatchTrack(ri)) continue;
            if (reaperRef.tracks[ri].isGrandStaff == ptGrand) {
                matchedReaperIdx[pIdx] = static_cast<int>(ri);
                reaperToSrcPart[ri] = static_cast<int>(pIdx);
                reaperUsed[ri] = true;
                break;
            }
        }
    }
    for (size_t pIdx = 0; pIdx < srcDoc.parts.size(); ++pIdx) {
        if (matchedReaperIdx[pIdx] >= 0 || srcDoc.parts[pIdx].notes.empty()) continue;
        for (size_t ri = 0; ri < reaperRef.tracks.size(); ++ri) {
            if (reaperUsed[ri] || !canMatchTrack(ri)) continue;
            matchedReaperIdx[pIdx] = static_cast<int>(ri);
            reaperToSrcPart[ri] = static_cast<int>(pIdx);
            reaperUsed[ri] = true;
            break;
        }
    }

    int anyMatchedCount = 0;
    for (int idx : matchedReaperIdx) if (idx >= 0) ++anyMatchedCount;

    // 若工程含导入轨，但当前用户仅在查看普通 MIDI 轨（未勾选任何导入轨），直接返回实时多轨快照
    if (projectHasScoreTracks && anyMatchedCount == 0 && !reaperRef.tracks.empty()) {
        return reaperRef;
    }

    const int primaryDynPartIdx = (srcDoc.primaryPianoPartIdx >= 0) ? srcDoc.primaryPianoPartIdx : 0;

    auto buildPartFromSrc = [&](size_t pIdx, int rIdx) -> LiveTrackPart {
        const auto& pt = srcDoc.parts[pIdx];
        LiveTrackPart part;
        if (rIdx >= 0 && rIdx < static_cast<int>(reaperRef.tracks.size())) {
            const auto& rt = reaperRef.tracks[static_cast<size_t>(rIdx)];
            part.guid = rt.guid;
            part.trackPtr = rt.trackPtr;
            part.firstItem = rt.firstItem;
            part.items = rt.items;
            part.accentRgb = rt.accentRgb;
            part.articulations = rt.articulations;
            part.hiddenByUser = (!followTrackList && hiddenGuids.count(rt.guid) > 0);
        } else {
            part.guid = "src_" + std::to_string(pIdx);
            part.hiddenByUser = (!followTrackList && hiddenGuids.count(part.guid) > 0);
        }

        part.name = pt.name;
        part.isGrandStaff = (pt.staffCount >= 2 || pt.isPiano);
        if (part.isGrandStaff) {
            part.clef = "G";
        } else {
            const std::string& c = pt.clef;
            if (c == "F" || c == "F4" || c == "bass") part.clef = "F";
            else if (c == "F8vb") part.clef = "F8vb";
            else if (c == "G8vb" || c == "G-8" || c == "treble-8") part.clef = "G8vb";
            else if (c == "G8va" || c == "G+8" || c == "treble+8") part.clef = "G8va";
            else if (c == "C3" || c == "alto") part.clef = "C3";
            else if (c == "C4" || c == "tenor") part.clef = "C4";
            else if (c == "PERC" || c == "percussion") part.clef = "PERC";
            else part.clef = "G";
        }

        part.notes.reserve(pt.notes.size());
        for (const auto& n : pt.notes) {
            LiveStaffNote ln;
            ln.onsetTick = scaleTick(n.onsetTick);
            ln.durTick = n.isGrace ? (kTPQ / 4) : (std::max)(kTPQ / 16, scaleTick(n.durationTick));
            ln.onsetSec = tickToProjSec(ln.onsetTick);
            ln.endSec = tickToProjSec(ln.onsetTick + ln.durTick);
            ln.midi = std::clamp(n.midi, 0, 127);
            ln.spelledStep = n.spelledStep;
            ln.spelledAlter = n.spelledAlter;
            ln.staff = (part.isGrandStaff && (n.hand == Hand::LH || n.staffNumber >= 2)) ? 1 : 0;
            const int localVoice = (n.voiceIndex > 0) ? ((n.voiceIndex - 1) % 4) : 0;
            ln.voiceSlot = (localVoice > 0) ? 1 : 0;
            ln.measureIndex = (n.measureIndex >= 0 && n.measureIndex < totalMeasures)
                                  ? n.measureIndex
                                  : findMeasureForTick(ln.onsetTick);
            ln.velocity = std::clamp(n.velocity, 1, 127);
            ln.lyric = n.lyric;
            if (n.anchorFinger >= 1 && n.anchorFinger <= 5) {
                ln.finger = std::to_string(n.anchorFinger);
            }
            ln.isGrace = n.isGrace;
            ln.explicitTieStart = n.isTieStart;
            ln.explicitTieStop = n.isTieStop;
            ln.hasExplicitTies = true;
            part.notes.push_back(std::move(ln));
        }

        for (const auto& ped : pt.pedals) {
            const int sTk = scaleTick(ped.startTick);
            const int eTk = scaleTick(ped.endTick);
            if (eTk > sTk + kTPQ / 16) part.pedals.emplace_back(sTk, eTk);
        }
        std::sort(part.pedals.begin(), part.pedals.end());

        if (static_cast<int>(pIdx) == primaryDynPartIdx) {
            for (const auto& dy : srcDoc.dynamics) {
                if (!dy.text.empty()) part.dynamics.emplace_back(scaleTick(dy.tick), dy.text);
            }
        }
        return part;
    };

    if (!reaperRef.tracks.empty()) {
        // 按 REAPER 工程轨道顺序融合：已匹配轨用无损原谱，额外普通 MIDI 轨（如自建分轨）直接实时渲染
        for (size_t ri = 0; ri < reaperRef.tracks.size(); ++ri) {
            const int pIdx = reaperToSrcPart[ri];
            if (pIdx >= 0) {
                doc.tracks.push_back(buildPartFromSrc(static_cast<size_t>(pIdx), static_cast<int>(ri)));
            } else if (!reaperRef.tracks[ri].notes.empty()) {
                LiveTrackPart livePart = reaperRef.tracks[ri];
                if (totalMeasures > 0) {
                    for (auto& ln : livePart.notes) {
                        ln.measureIndex = std::clamp(ln.measureIndex, 0, totalMeasures - 1);
                    }
                }
                doc.tracks.push_back(std::move(livePart));
            }
        }
    }
    if (doc.tracks.empty()) {
        for (size_t pIdx = 0; pIdx < srcDoc.parts.size(); ++pIdx) {
            if (srcDoc.parts[pIdx].notes.empty()) continue;
            doc.tracks.push_back(buildPartFromSrc(pIdx, matchedReaperIdx[pIdx]));
        }
    }

    if (preferLiveChords && !reaperRef.chords.empty()) {
        doc.chords = reaperRef.chords;
    } else if (!srcDoc.chordSymbols.empty()) {
        doc.chords.reserve(srcDoc.chordSymbols.size());
        for (const auto& c : srcDoc.chordSymbols) {
            if (c.symbol.empty()) continue;
            const int tk = scaleTick(c.tick);
            const int mi = (c.measureIndex >= 0 && c.measureIndex < numMeasures) ? c.measureIndex : findMeasureForTick(tk);
            doc.chords.push_back(ScoreChordSymbol{mi, tk, tickToProjSec(tk), c.symbol});
        }
    } else {
        doc.chords = reaperRef.chords;
    }

    if (!srcDoc.markers.empty()) {
        doc.markers.reserve(srcDoc.markers.size());
        for (const auto& mk : srcDoc.markers) {
            if (mk.name.empty()) continue;
            const int tk = scaleTick(mk.tick);
            const int mi = (mk.measureIndex >= 0 && mk.measureIndex < numMeasures) ? mk.measureIndex : findMeasureForTick(tk);
            doc.markers.push_back(ScoreMarker{mi, tk, tickToProjSec(tk), mk.name});
            if (mi > 0 && mi < numMeasures &&
                std::abs(tk - doc.measures[static_cast<size_t>(mi)].startTick) <= kTPQ / 4 &&
                !doc.measures[static_cast<size_t>(mi - 1)].endRepeat) {
                doc.measures[static_cast<size_t>(mi - 1)].endDoubleBarline = true;
            }
        }
    } else {
        doc.markers = reaperRef.markers;
    }

    return doc;
}

// ============================================================================
// Direct2D + DirectWrite MuseScore 4 出版级风格实时多轨总谱渲染器
// ============================================================================
class VerticalScoreRenderer {
public:
    VerticalScoreRenderer() = default;
    ~VerticalScoreRenderer() { Shutdown(); }

    bool Initialize(HWND hwnd, const VerticalScorePrefs& initialPrefs) {
        hwnd_ = hwnd;
        prefs_ = initialPrefs;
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
        if (!EnsureDeviceResources()) {
            Shutdown();
            return false;
        }
        return true;
    }

    void Shutdown() {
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

    bool UpdateDpiScale() {
        if (!hwnd_ || !IsWindow(hwnd_)) return false;
        const double nextDpi = NativeUi::GetDpiScale(hwnd_);
        if (nextDpi >= 0.75 && nextDpi <= 4.0 && std::abs(nextDpi - dpiScale_) > 0.01) {
            dpiScale_ = nextDpi;
            ClearGlyphLayouts();
            SafeRelease(emptyLayout_);
            if (doc_ && !doc_->Empty()) {
                RebuildLayout();
            }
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
        if ((pageWidthChanged || dpiChanged) && doc_ && !doc_->Empty()) {
            RebuildLayout();
        }
    }

    void SetData(const LiveScoreSnapshot* doc, const VerticalScorePrefs& prefs) {
        doc_ = doc;
        prefs_ = prefs;
        RebuildLayout();
    }

    void UpdateVisualPrefs(const VerticalScorePrefs& prefs) noexcept {
        prefs_.theme = prefs.theme;
        prefs_.followPlayback = prefs.followPlayback;
    }

    void SetScroll(float sx, float sy) noexcept {
        scrollX_ = sx;
        scrollY_ = sy;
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
            return;
        }
        const int mi = doc_->FindMeasureAtSec(posSec);
        curMeasure_ = mi;
        curTick_ = doc_->SecToTick(posSec);
        const auto& m = doc_->measures[static_cast<size_t>(mi)];
        const int tk = std::clamp(curTick_, m.startTick, m.endTick);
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

    bool SetLoopRange(double startSec, double endSec) noexcept {
        if (loopStartSec_ == startSec && loopEndSec_ == endSec) return false;
        loopStartSec_ = startSec;
        loopEndSec_ = endSec;
        return true;
    }

    float DocWidth() const noexcept { return docW_; }
    float DocHeight() const noexcept { return docH_; }
    int CurrentMeasure() const noexcept { return curMeasure_; }
    uint64_t LayoutVersion() const noexcept { return layoutVersion_; }

    bool ComputeAutoScrollTarget(int measureIndex, float viewH, float baseScrollY, float& outTargetY) const noexcept {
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

        rt_->BeginDraw();
        rt_->SetTransform(MakeIdentity());
        rt_->Clear(pal.deskBg);

        centerOffsetX_ = (viewW_ > docW_) ? std::floor((viewW_ - docW_) * 0.5f) : 0.0f;

        if (!doc_ || doc_->Empty()) {
            DrawEmptyCanvas(pal);
            if (rt_->EndDraw() == D2DERR_RECREATE_TARGET) DiscardDeviceResources();
            return true;
        }

        const float visTop = scrollY_ - 80.0f * dpi;
        const float visBot = scrollY_ + viewH_ + 80.0f * dpi;

        const float tx = std::round(centerOffsetX_ - scrollX_);
        const float ty = std::round(-scrollY_);
        rt_->SetTransform(MakeTranslation(tx, ty));
        rt_->SetTextAntialiasMode(PreferredTextAaMode());

        // 1. 绘制纸张背景与立体投影（MuseScore 4 A4 出版页眉：主标题 / 副标题 / 作曲 / 页码）
        for (const auto& pg : pages_) {
            if (pg.bottom < visTop || pg.top > visBot) continue;
            brush_->SetColor(pal.shadowOuter);
            rt_->FillRectangle(D2D1::RectF(pg.left + 4.0f * dpi, pg.top + 6.0f * dpi, pg.right + 6.0f * dpi, pg.bottom + 8.0f * dpi), brush_);
            brush_->SetColor(pal.shadowInner);
            rt_->FillRectangle(D2D1::RectF(pg.left + 1.0f * dpi, pg.top + 2.0f * dpi, pg.right + 2.5f * dpi, pg.bottom + 3.5f * dpi), brush_);
            brush_->SetColor(pal.paperBg);
            rt_->FillRectangle(D2D1::RectF(pg.left, pg.top, pg.right, pg.bottom), brush_);
            brush_->SetColor(pal.paperBorder);
            rt_->DrawRectangle(D2D1::RectF(pg.left, pg.top, pg.right, pg.bottom), brush_, (std::max)(1.0f, dpi));

            if (pg.pageNum == 1) {
                float hy = pg.top + 20.0f * sc;
                if (titleLayout_) {
                    brush_->SetColor(pal.ink);
                    rt_->DrawTextLayout(
                        D2D1::Point2F(std::round(pg.left + 24.0f * sc), std::round(hy)),
                        titleLayout_, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    hy += 34.0f * sc;
                }
                if (subtitleLayout_) {
                    brush_->SetColor(pal.ink);
                    rt_->DrawTextLayout(
                        D2D1::Point2F(std::round(pg.left + 24.0f * sc), std::round(hy)),
                        subtitleLayout_, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                    hy += 20.0f * sc;
                }
                if (creditsLayout_) {
                    brush_->SetColor(pal.ink);
                    rt_->DrawTextLayout(
                        D2D1::Point2F(std::round(pg.left + 24.0f * sc), std::round(hy)),
                        creditsLayout_, brush_, D2D1_DRAW_TEXT_OPTIONS_CLIP);
                }
            }
            if (prefs_.layout == VerticalScoreLayout::PagedDorico && pg.pageNum > 1 && pg.numLayout) {
                brush_->SetColor(pal.ink);
                const float numX = (pg.pageNum % 2 == 0)
                                       ? (pg.left + static_cast<float>(kPageMarginLeft * scale_))
                                       : pg.left;
                rt_->DrawTextLayout(
                    D2D1::Point2F(std::round(numX), std::round(pg.top + 16.0f * sc)),
                    pg.numLayout, brush_, D2D1_DRAW_TEXT_OPTIONS_NONE);
            }
        }

        // 2. 绘制循环选区顶部指示条（保持纯白纸面不被蓝色蒙层覆盖）
        if (loopEndSec_ > loopStartSec_ + 0.05) {
            brush_->SetColor(pal.loopFill);
            const float barH = (std::max)(2.5f, 3.0f * sc);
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
                const float topY = mb.sysTop - 16.0f * sc;
                rt_->FillRectangle(D2D1::RectF(x1, topY, x2, topY + barH), brush_);
            }
        }

        // 3. 仅在播放时绘制极淡活动小节高亮（静止阅读保持 100% 纯白纸面）
        if (playheadValid_ && isPlaying_) {
            if (auto it = measureBoxes_.find(curMeasure_); it != measureBoxes_.end()) {
                const auto& mb = it->second;
                if (mb.sysBottom >= visTop && mb.sysTop <= visBot) {
                    brush_->SetColor(pal.activeMeasureWash);
                    rt_->FillRectangle(D2D1::RectF(mb.left, mb.sysTop - 6.0f * sc, mb.right, mb.sysBottom + 6.0f * sc), brush_);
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

        // 6. 右侧自绘滚动条（物理像素空间）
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
        bool isDot = false;
        uint8_t headKind = 2; // 0=whole, 1=half, 2=black
        float glyphSize = 0.0f;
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
    struct BoxItem {
        float left = 0.0f, top = 0.0f, right = 0.0f, bottom = 0.0f, thickness = 1.0f;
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
        std::vector<BoxItem> boxes;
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
                Rgba(34, 36, 42),
                Rgba(62, 65, 74),
                Rgba(0, 0, 0, 75),
                Rgba(0, 0, 0, 110),
                Rgba(142, 148, 162),
                Rgba(214, 220, 232),
                Rgba(238, 241, 246),
                Rgba(154, 160, 174),
                Rgba(236, 240, 248),
                Rgba(222, 228, 238),
                Rgba(82, 184, 255),
                Rgba(80, 155, 255, 18),
                Rgba(82, 176, 255, 190),
                Rgba(255, 168, 56, 235),
                Rgba(110, 182, 255, 210),
                Rgba(255, 255, 255, 18),
                Rgba(190, 198, 214, 96),
                Rgba(210, 218, 235, 168),
            };
        }
        // MuseScore 4 出版级纸白高对比配色：纯白纸面、深黑五线谱/小节线/和弦/歌词
        return Palette{
            Rgba(222, 226, 232),
            Rgba(255, 255, 255),
            Rgba(192, 196, 204),
            Rgba(24, 28, 36, 24),
            Rgba(24, 28, 36, 40),
            Rgba(36, 38, 42),
            Rgba(16, 18, 22),
            Rgba(14, 16, 20),
            Rgba(76, 80, 88),
            Rgba(16, 18, 22),
            Rgba(20, 22, 26),
            Rgba(28, 114, 224),
            Rgba(46, 128, 235, 10),
            Rgba(46, 128, 235, 165),
            Rgba(228, 112, 28, 225),
            Rgba(36, 114, 220, 205),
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
                   ? std::clamp(availLogicW, 780.0, 1008.0)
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
        SafeRelease(brush_);
        SafeRelease(rt_);
    }

    void ClearGlyphLayouts() noexcept {
        for (auto& [_, entry] : glyphLayoutCache_) {
            SafeRelease(entry.layout);
        }
        glyphLayoutCache_.clear();
    }

    void ClearBuckets() noexcept {
        SafeRelease(titleLayout_);
        SafeRelease(subtitleLayout_);
        SafeRelease(creditsLayout_);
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
        // 优先使用 MuseScore 4 官方 Leland SMuFL 音乐字体
        static constexpr const wchar_t* kCandidates[] = {
            L"Leland", L"Bravura", L"Petaluma", L"MuseJazz", L"Gonville", L"Finale Maestro",
        };
        for (const wchar_t* name : kCandidates) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(col->FindFamilyName(name, &idx, &exists)) && exists) {
                smuflFont_ = name;
                break;
            }
        }
        // 优先匹配 MuseScore 4 官方文本字体 Edwin，其次 Georgia
        serifFont_ = L"Georgia";
        for (const wchar_t* name : {L"Edwin", L"Times New Roman", L"Georgia"}) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(col->FindFamilyName(name, &idx, &exists)) && exists) {
                serifFont_ = name;
                break;
            }
        }
        cjkSerifFont_ = L"Microsoft YaHei UI";
        for (const wchar_t* name : {L"SimSun", L"NSimSun", L"Microsoft YaHei UI"}) {
            UINT32 idx = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(col->FindFamilyName(name, &idx, &exists)) && exists) {
                cjkSerifFont_ = name;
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
        const std::wstring fam = hasNonAscii
                                     ? (serif ? cjkSerifFont_ : L"Microsoft YaHei UI")
                                     : (serif ? serifFont_ : L"Segoe UI");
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
        if (!sys.boxes.empty()) {
            brush_->SetColor(pal.ink);
            for (const auto& bx : sys.boxes) {
                rt_->DrawRectangle(D2D1::RectF(bx.left, bx.top, bx.right, bx.bottom), brush_, bx.thickness);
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

        // 4. 符头与附点绘制（优先使用 Leland SMuFL 出版书法符头，无 SMuFL 时回退预编译几何合批）
        brush_->SetColor(pal.ink);
        if (sys.filledHeadsGeo) {
            rt_->FillGeometry(sys.filledHeadsGeo, brush_);
        }
        if (sys.hollowHeadsGeo) {
            rt_->DrawGeometry(sys.hollowHeadsGeo, brush_, sys.hollowStrokeW);
        }
        if (!smuflFont_.empty()) {
            rt_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
            bool curSoundingColor = false;
            brush_->SetColor(pal.ink);
            for (const auto& nh : sys.heads) {
                if (nh.isDot) continue;
                const bool sounding = isPlaying_ && (curTick_ >= nh.onsetTick && curTick_ < nh.endTick);
                if (sounding != curSoundingColor) {
                    curSoundingColor = sounding;
                    brush_->SetColor(sounding ? pal.soundingNote : pal.ink);
                }
                const wchar_t* glyph = (nh.headKind == 0) ? L"\xE0A2" : ((nh.headKind == 1) ? L"\xE0A3" : L"\xE0A4");
                const float gsz = (nh.glyphSize > 1.0f) ? nh.glyphSize : static_cast<float>(kStaffH * scale_);
                if (const auto* entry = GetGlyphLayout(smuflFont_, glyph, gsz)) {
                    const float dx = nh.cx - entry->width * 0.5f;
                    const float dy = nh.cy - entry->baseline;
                    rt_->DrawTextLayout(D2D1::Point2F(dx, dy), entry->layout, brush_, D2D1_DRAW_TEXT_OPTIONS_NONE);
                }
            }
        } else if (isPlaying_) {
            D2D1_MATRIX_3X2_F baseTf{};
            bool tfSaved = false;
            brush_->SetColor(pal.soundingNote);
            for (const auto& nh : sys.heads) {
                if (nh.isDot || curTick_ < nh.onsetTick || curTick_ >= nh.endTick) continue;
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
                const bool useSmuflHeads = !smuflFont_.empty();
                bool hasFilled = false;
                bool hasHollow = false;
                for (const auto& nh : sys.heads) {
                    if (nh.isDot) {
                        hasFilled = true;
                    } else if (!useSmuflHeads) {
                        if (nh.hollow) {
                            hasHollow = true;
                            sys.hollowStrokeW = (std::max)(1.4f, nh.ry * 0.45f);
                        } else {
                            hasFilled = true;
                        }
                    }
                }
                if (hasFilled) {
                    ID2D1PathGeometry* geo = nullptr;
                    if (SUCCEEDED(d2dFactory_->CreatePathGeometry(&geo)) && geo) {
                        ID2D1GeometrySink* sink = nullptr;
                        if (SUCCEEDED(geo->Open(&sink)) && sink) {
                            for (const auto& nh : sys.heads) {
                                if (nh.isDot || (!useSmuflHeads && !nh.hollow)) {
                                    AddRotatedEllipseToSink(sink, nh.cx, nh.cy, nh.rx, nh.ry,
                                                            nh.isDot ? 0.0f : -22.0f, D2D1_FIGURE_BEGIN_FILLED);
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
                                if (!nh.isDot && nh.hollow) {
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
        subtitleW_ = ReaperBridge::Utf8ToWide(doc_->subtitle);
        creditsW_ = ReaperBridge::Utf8ToWide(doc_->credits);
        const std::wstring tempoExprW = ReaperBridge::Utf8ToWide(doc_->tempoExpression);

        // 收集可见乐器轨
        std::vector<const LiveTrackPart*> activeTracks;
        for (const auto& t : doc_->tracks) {
            if (!t.hiddenByUser) activeTracks.push_back(&t);
        }
        if (activeTracks.empty()) {
            for (const auto& t : doc_->tracks) activeTracks.push_back(&t);
        }

        // 计算每条乐器在系统内的相对 Y 布局（结合极端上下加线/向上符干/指法/歌词/踏板动态分层）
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

        // 预扫描第 0 轨向上伸出高度（上加线 + 向上连杠/符干 + 指法），决定和弦与方框段落标记的安全高度
        double topTrackUpReach = 14.0;
        if (!activeTracks.empty()) {
            const auto* tr0 = activeTracks.front();
            const std::string topClef0 = tr0->isGrandStaff ? "G" : tr0->clef;
            const double midRelY = kLineGap * 2.0;
            bool topHasFinger = false;
            for (const auto& n : tr0->notes) {
                if (n.staff != 0 || topClef0 == "PERC") continue;
                if (prefs_.showFingerings && !n.finger.empty()) topHasFinger = true;
                const auto [dia, _alt] = SpellMidi(n.midi, doc_->keyFifths);
                const double relY = DiatonicToStaffY(dia, topClef0, 0.0);
                if (relY < 0.0) {
                    topTrackUpReach = (std::max)(topTrackUpReach, -relY + 10.0);
                }
                if (relY > midRelY + 0.5) {
                    const double stemTopRel = relY - 26.0;
                    if (stemTopRel < 0.0) {
                        topTrackUpReach = (std::max)(topTrackUpReach, -stemTopRel + 4.0);
                    }
                } else if (n.durTick <= static_cast<int>(kTPQ * 0.62) && relY >= kLineGap * 0.5) {
                    const double estBeamTop = relY - 24.0;
                    if (estBeamTop < 0.0) {
                        topTrackUpReach = (std::max)(topTrackUpReach, -estBeamTop + 4.0);
                    }
                }
            }
            if (topHasFinger) topTrackUpReach += 14.0;
        }
        topTrackUpReach = std::clamp(topTrackUpReach, 12.0, 36.0);
        const double chordAboveStaff = topTrackUpReach + 14.0;
        const double markerAboveStaff = chordAboveStaff + (hasChords ? 22.0 : 6.0);

        double curOff = (hasChords || hasMarkers)
                            ? (markerAboveStaff + 6.0)
                            : (topTrackUpReach + 14.0);
        bool anyGrandStaff = false;
        bool prevTrackHasLyrics = false;

        for (size_t i = 0; i < activeTracks.size(); ++i) {
            const auto* tr = activeTracks[i];
            if (tr->isGrandStaff) anyGrandStaff = true;

            double maxAboveTopStaff = 0.0;
            double maxBelowBottomStaff = 0.0;
            bool trHasLyrics = false;
            bool trHasTopFingers = false;
            bool trHasBotFingers = false;
            const std::string topClef = tr->isGrandStaff ? "G" : tr->clef;
            const std::string botClef = tr->isGrandStaff ? "F" : tr->clef;
            const int botStaffIdx = tr->isGrandStaff ? 1 : 0;
            for (const auto& n : tr->notes) {
                if (prefs_.showLyrics && !n.lyric.empty()) trHasLyrics = true;
                if (prefs_.showFingerings && !n.finger.empty()) {
                    if (n.staff == 0) trHasTopFingers = true;
                    if (n.staff == botStaffIdx) trHasBotFingers = true;
                }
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
                double extraHigh = std::clamp(maxAboveTopStaff, 0.0, 22.0);
                if (trHasTopFingers) extraHigh += prevTrackHasLyrics ? 22.0 : 16.0;
                if (extraHigh > 6.0) {
                    curOff += (extraHigh - 6.0);
                }
            }
            double extraLow = std::clamp(maxBelowBottomStaff, 0.0, 32.0);
            if (tr->isGrandStaff && trHasBotFingers) extraLow += 16.0;
            const bool trHasPedals = prefs_.showPedals && !tr->pedals.empty();
            const bool trHasDynamics = prefs_.showDynamics && !tr->dynamics.empty();

            TrackSlotLayout sl;
            sl.track = tr;
            sl.topOff = curOff;
            sl.staff0Off = curOff;
            if (tr->isGrandStaff) {
                double grandInnerGap = kGrandInnerGap;
                if (trHasDynamics) {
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
                            grandInnerGap = (std::max)(grandInnerGap, rhLow + lhHigh + 22.0);
                        }
                    }
                    grandInnerGap = std::clamp(grandInnerGap, kGrandInnerGap, 76.0);
                }
                sl.staff1Off = curOff + kStaffH + grandInnerGap;
                sl.bottomOff = sl.staff1Off + kStaffH;
                sl.dynamicOff = sl.staff0Off + kStaffH + (grandInnerGap - 14.0) * 0.5;
            } else {
                sl.bottomOff = sl.staff0Off + kStaffH;
                sl.dynamicOff = sl.bottomOff + (std::max)(8.0, extraLow + 5.0);
            }

            double nextBelow = sl.bottomOff + (std::max)(11.0, extraLow + 6.0);
            if (!tr->isGrandStaff && trHasDynamics) {
                sl.dynamicOff = nextBelow;
                nextBelow += 15.0;
            }
            sl.lyricOff = nextBelow;
            if (trHasLyrics) {
                nextBelow += 17.0;
            }
            sl.pedalOff = nextBelow;
            if (trHasPedals) {
                nextBelow += 16.0;
            }

            slots.push_back(sl);
            prevTrackHasLyrics = trHasLyrics;
            curOff = (std::max)(sl.bottomOff + kTrackStaffGap, nextBelow + 18.0);
        }
        const double sysInnerH = slots.empty() ? kStaffH : (slots.back().bottomOff - slots.front().topOff);
        const double sysTotalH = slots.empty() ? 100.0 : (curOff - 6.0);

        // MuseScore 4 标准 A4 纸张比例 (210:297 ≈ 1.4142)
        const double pageLogicW = ComputePageLogicW(viewW_, dpiScale_, prefs_);
        lastPageLogicW_ = pageLogicW;
        const double pageLogicH = (prefs_.layout == VerticalScoreLayout::PagedDorico)
                                      ? (std::max)(pageLogicW * 1.4142, sysTotalH + kPageMarginTop + kPageMarginBottom + 84.0)
                                      : 1e9;

        // 预索引和弦与段落标记到小节（同时用于和声感知临时升降号拼写）
        const int numMeasures = static_cast<int>(doc_->measures.size());
        std::vector<std::vector<const ScoreChordSymbol*>> chordsByMeasure(static_cast<size_t>(numMeasures));
        for (const auto& c : doc_->chords) {
            if (c.measureIndex >= 0 && c.measureIndex < numMeasures) {
                chordsByMeasure[static_cast<size_t>(c.measureIndex)].push_back(&c);
            }
        }
        std::vector<std::string> inheritedChordAtMeasureStart(static_cast<size_t>(numMeasures));
        {
            std::string curCh;
            for (int mi = 0; mi < numMeasures; ++mi) {
                inheritedChordAtMeasureStart[static_cast<size_t>(mi)] = curCh;
                const auto& cl = chordsByMeasure[static_cast<size_t>(mi)];
                if (!cl.empty()) curCh = cl.back()->symbol;
            }
        }
        auto findActiveChordAt = [&](int mi, int absTick) -> const std::string& {
            const auto& cl = chordsByMeasure[static_cast<size_t>(mi)];
            for (auto it = cl.rbegin(); it != cl.rend(); ++it) {
                if ((*it)->tick <= absTick + kTPQ / 16) return (*it)->symbol;
            }
            return inheritedChordAtMeasureStart[static_cast<size_t>(mi)];
        };
        std::vector<std::vector<const ScoreMarker*>> markersByMeasure(static_cast<size_t>(numMeasures));
        for (const auto& mk : doc_->markers) {
            if (mk.measureIndex >= 0 && mk.measureIndex < numMeasures) {
                markersByMeasure[static_cast<size_t>(mk.measureIndex)].push_back(&mk);
            }
        }

        // 预先将音符量化、按小节边界与非标准复合时值切分为 DisplayNoteSeg，并保留原谱拼写、双声部与指法
        struct DisplayNoteSeg {
            int onsetTick = 0;
            int durTick = 0;
            int midi = 60;
            int8_t spelledStep = -1;
            int8_t spelledAlter = 0;
            int staff = 0;
            int voiceSlot = 0;
            bool isGrace = false;
            bool tieLeft = false;
            bool tieRight = false;
            std::string lyric;
            std::string finger;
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
                    seg.spelledStep = n.spelledStep;
                    seg.spelledAlter = n.spelledAlter;
                    seg.staff = st;
                    seg.voiceSlot = n.voiceSlot;
                    seg.isGrace = true;
                    seg.lyric = n.lyric;
                    seg.finger = n.finger;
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
                        seg.spelledStep = n.spelledStep;
                        seg.spelledAlter = n.spelledAlter;
                        seg.staff = st;
                        seg.voiceSlot = n.voiceSlot;
                        seg.nv = ClassifyNoteDuration(pd);
                        pieces.emplace_back(mi, std::move(seg));
                        cur += pd;
                    }
                }
                for (size_t pi = 0; pi < pieces.size(); ++pi) {
                    pieces[pi].second.tieLeft = (pi > 0) || (n.hasExplicitTies && pi == 0 && n.explicitTieStop);
                    pieces[pi].second.tieRight = (pi + 1 < pieces.size()) || (n.hasExplicitTies && pi + 1 == pieces.size() && n.explicitTieStart);
                    if (pi == 0) {
                        pieces[pi].second.lyric = n.lyric;
                        pieces[pi].second.finger = n.finger;
                    }
                    segsByTrackMeasure[ti][static_cast<size_t>(pieces[pi].first)].push_back(std::move(pieces[pi].second));
                }
            }

            for (int mi = 0; mi < numMeasures; ++mi) {
                auto& list = segsByTrackMeasure[ti][static_cast<size_t>(mi)];
                std::sort(list.begin(), list.end(), [](const DisplayNoteSeg& a, const DisplayNoteSeg& b) {
                    if (a.onsetTick != b.onsetTick) return a.onsetTick < b.onsetTick;
                    if (a.isGrace != b.isGrace) return a.isGrace > b.isGrace;
                    if (a.voiceSlot != b.voiceSlot) return a.voiceSlot < b.voiceSlot;
                    const int ka = (a.nv.baseType == 1) ? 0 : (a.nv.hollow ? 1 : 2);
                    const int kb = (b.nv.baseType == 1) ? 0 : (b.nv.hollow ? 1 : 2);
                    if (ka != kb) return ka < kb;
                    return a.midi < b.midi;
                });

                const auto& m = doc_->measures[static_cast<size_t>(mi)];
                const int mTicks = (std::max)(1, m.endTick - m.startTick);
                for (int st = 0; st < scnt; ++st) {
                    bool hasAnyV0 = false;
                    bool hasAnyAll = false;
                    for (const auto& seg : list) {
                        if (seg.staff != st || seg.isGrace) continue;
                        hasAnyAll = true;
                        if (seg.voiceSlot == 0) hasAnyV0 = true;
                    }
                    if (!hasAnyAll) continue;
                    const int restVoiceFilter = hasAnyV0 ? 0 : -1;
                    int coveredUntil = m.startTick;
                    auto& rOut = restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(st)];
                    for (const auto& seg : list) {
                        if (seg.staff != st || seg.isGrace) continue;
                        if (restVoiceFilter >= 0 && seg.voiceSlot != restVoiceFilter) continue;
                        if (seg.onsetTick > coveredUntil) {
                            FillGapWithRests(coveredUntil - m.startTick, seg.onsetTick - m.startTick,
                                             mTicks, m.num, m.den, m.startTick, rOut);
                        }
                        coveredUntil = (std::max)(coveredUntil, seg.onsetTick + seg.durTick);
                    }
                    if (coveredUntil < m.endTick) {
                        FillGapWithRests(coveredUntil - m.startTick, mTicks,
                                         mTicks, m.num, m.den, m.startTick, rOut);
                    }
                }
            }
        }

        // 按全总谱共享时间槽预计算每小节的光学水平间距
        struct SlotNeed {
            double left = 0.0;
            double right = 0.0;
        };
        struct MeasureSpacing {
            bool isEmpty = true;
            double leftPad = 12.0;
            double rightPad = 8.0;
            double sumSegW = 0.0;
            double naturalW = 84.0;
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
                    sn.left = (std::max)(sn.left, 6.2);
                    sn.right = (std::max)(sn.right, seg.nv.baseType == 1 ? 7.2 : 6.2);
                    if (seg.nv.dots > 0) {
                        sn.right = (std::max)(sn.right, 14.0 + static_cast<double>(seg.nv.dots - 1) * 4.5);
                    }
                    if (seg.nv.beamCount > 0) {
                        sn.right = (std::max)(sn.right, 9.5);
                    }
                    if (clef != "PERC") {
                        const ChordSpellHint hint = BuildChordSpellHint(findActiveChordAt(mi, seg.onsetTick), doc_->keyFifths);
                        const auto [dia, alt] = SpellMidiContextual(seg.midi, seg.spelledStep, seg.spelledAlter, doc_->keyFifths, hint);
                        if (prevTick[st] == seg.onsetTick && std::abs(dia - prevDia[st]) <= 1) {
                            sn.right = (std::max)(sn.right, 14.5);
                        }
                        prevTick[st] = seg.onsetTick;
                        prevDia[st] = dia;
                        const int step = ((dia % 7) + 7) % 7;
                        const int curAlt = accSim[st].count(dia) ? accSim[st][dia] : KeyDefaultAlter(step, doc_->keyFifths);
                        if (alt != curAlt) {
                            accSim[st][dia] = alt;
                            sn.left = (std::max)(sn.left, 16.0);
                        }
                    }
                    if (prefs_.showLyrics && !seg.lyric.empty()) {
                        const double lw = EstimateLyricWidth(ReaperBridge::Utf8ToWide(seg.lyric));
                        sn.left = (std::max)(sn.left, lw * 0.5 + 1.5);
                        sn.right = (std::max)(sn.right, lw * 0.5 + 1.5);
                    }
                }
                for (int st = 0; st < scnt; ++st) {
                    for (const auto& r : restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(st)]) {
                        auto& sn = slotMap[r.onsetTick];
                        sn.left = (std::max)(sn.left, 5.5);
                        sn.right = (std::max)(sn.right, r.dots > 0 ? 12.0 : 5.5);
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
                ms.naturalW = 84.0;
            } else {
                ms.segW.resize(ms.ticks.size() - 1);
                ms.sumSegW = 0.0;
                for (size_t k = 0; k + 1 < ms.ticks.size(); ++k) {
                    const double optW = ComputeOpticalSegWidth(ms.ticks[k + 1] - ms.ticks[k]);
                    const double minW = needs[k].right + needs[k + 1].left + 3.0;
                    ms.segW[k] = (std::max)(optW, minW);
                    ms.sumSegW += ms.segW[k];
                }
                ms.leftPad = (std::max)(12.0, needs.front().left + 6.0);
                ms.rightPad = 8.0;
                ms.naturalW = std::clamp(ms.leftPad + ms.sumSegW + ms.rightPad, 118.0, 480.0);
            }
        }

        std::vector<bool> measureShowsTs(static_cast<size_t>(numMeasures), false);
        for (int mi = 0; mi < numMeasures; ++mi) {
            measureShowsTs[static_cast<size_t>(mi)] =
                (mi == 0) ||
                (doc_->measures[static_cast<size_t>(mi)].num != doc_->measures[static_cast<size_t>(mi - 1)].num ||
                 doc_->measures[static_cast<size_t>(mi)].den != doc_->measures[static_cast<size_t>(mi - 1)].den);
        }

        const double keySigW = static_cast<double>(std::abs(doc_->keyFifths)) * 7.8 + (doc_->keyFifths != 0 ? 7.0 : 0.0);
        const double baseSysHeaderW = 40.0 + keySigW;

        auto measureLeadW = [&](int mi, bool isFirstInSys) noexcept -> double {
            const bool ts = measureShowsTs[static_cast<size_t>(mi)];
            const double repExtra = doc_->measures[static_cast<size_t>(mi)].startRepeat ? 12.0 : 0.0;
            if (isFirstInSys) return baseSysHeaderW + (ts ? 25.0 : 8.0) + repExtra;
            return (ts ? 28.0 : 8.0) + repExtra;
        };

        bool hasExplicitLineBreaks = false;
        for (const auto& m : doc_->measures) {
            if (m.lineBreakAfter || m.pageBreakAfter) {
                hasExplicitLineBreaks = true;
                break;
            }
        }

        struct SysSpan {
            int firstM = 0;
            int lastM = 0;
            bool pageBreakAfter = false;
            std::vector<double> weights;
        };
        std::vector<SysSpan> sysSpans;
        int mCursor = 0;
        while (mCursor < numMeasures) {
            const double curSysW = pageLogicW - (sysSpans.empty() ? kPageMarginLeftFirst : kPageMarginLeft) - kPageMarginRight;
            SysSpan sp;
            sp.firstM = mCursor;
            double accW = 0.0;
            int count = 0;
            int nonEmptyCount = 0;
            while (mCursor < numMeasures) {
                const auto& curM = doc_->measures[static_cast<size_t>(mCursor)];
                const auto& ms = measureSpacings[static_cast<size_t>(mCursor)];
                const double w = ms.naturalW;
                const double lead = measureLeadW(mCursor, count == 0);
                const int maxBars = (nonEmptyCount <= 1) ? 5 : 4;
                if (count > 0 && (accW + lead + w > curSysW || count >= maxBars)) break;
                accW += lead + w;
                sp.weights.push_back(w);
                ++count;
                if (!ms.isEmpty) ++nonEmptyCount;
                ++mCursor;
                if (curM.pageBreakAfter) {
                    sp.pageBreakAfter = true;
                    break;
                }
                if (curM.lineBreakAfter) {
                    break;
                }
                if (!hasExplicitLineBreaks && curM.endDoubleBarline && count >= 2) {
                    break;
                }
            }
            sp.lastM = mCursor - 1;
            sysSpans.push_back(std::move(sp));
        }

        // 开始分页排版每个 System（所有逻辑坐标经 Z 统一映射到物理像素）
        auto Z = [&](double v) noexcept -> float { return static_cast<float>(v * scale_); };

        int curPage = 1;
        double pageTopY = kPageDeskPad;
        double headerExtraH = 4.0;
        if (!titleW_.empty()) headerExtraH += 34.0;
        if (!subtitleW_.empty()) headerExtraH += 20.0;
        if (!creditsW_.empty()) headerExtraH += 18.0;
        double curY = pageTopY + kPageMarginTop + headerExtraH;
        const double pageLeftX = kPageDeskPad;
        const double pageRightX = pageLeftX + pageLogicW;

        auto finishPage = [&](double bottomY) {
            pages_.push_back(PageRect{curPage, Z(pageLeftX), Z(pageTopY), Z(pageRightX), Z(bottomY)});
        };

        auto emitRehearsalBox = [&](SystemBucket& bkt, const std::string& name, double x, double y) -> double {
            const std::wstring wName = ReaperBridge::Utf8ToWide(name);
            double estW = 0.0;
            for (wchar_t ch : wName) estW += (ch > 0x7F) ? 13.5 : 8.0;
            const double boxW = (std::max)(30.0, estW) + 12.0;
            const double boxH = 21.0;
            bkt.boxes.push_back(BoxItem{
                Z(x), Z(y - 2.0), Z(x + boxW), Z(y + boxH - 2.0), (std::max)(1.0f, Z(1.15))
            });
            bkt.texts.push_back(TextItem{
                wName, Z(x), Z(y), Z(boxW), (std::max)(11.5f, Z(13.0)), 1, true, false, true, 0, false, nullptr,
            });
            return boxW;
        };

        for (size_t sIdx = 0; sIdx < sysSpans.size(); ++sIdx) {
            const bool prevForcedPageBreak = (sIdx > 0 && sysSpans[sIdx - 1].pageBreakAfter);
            if (prefs_.layout == VerticalScoreLayout::PagedDorico &&
                sIdx > 0 && (prevForcedPageBreak || (curY + sysTotalH + kPageMarginBottom > pageTopY + pageLogicH))) {
                finishPage(pageTopY + pageLogicH);
                ++curPage;
                pageTopY = pageTopY + pageLogicH + kPageGapY;
                curY = pageTopY + kPageMarginTop;
            }

            const auto& sp = sysSpans[sIdx];
            SystemBucket bucket;
            const bool showPartNames = (sIdx == 0);
            const double curLeftMargin = showPartNames ? kPageMarginLeftFirst : kPageMarginLeft;
            const double sysLeft = pageLeftX + curLeftMargin;
            const double sysRight = pageRightX - kPageMarginRight;
            const double sysTopStaffY = curY + slots.front().staff0Off;
            const double sysBotStaffY = curY + slots.back().bottomOff;
            bucket.minY = Z(curY - 26.0);
            bucket.maxY = Z(curY + sysTotalH + 20.0);
            bucket.contentTop = Z(curY);
            bucket.contentBottom = Z(curY + sysTotalH);

            // 1. 绘制本系统五线谱线、左端连谱线、钢琴大括号、首行乐器名、谱号与调号（遵循 MuseScore 4 出版规范）
            if (activeTracks.size() >= 3 && !anyGrandStaff) {
                bucket.brackets.push_back(BracketItem{Z(sysLeft - 7.0), Z(sysTopStaffY), Z(sysBotStaffY)});
            }
            bucket.lines.push_back(LineItem{Z(sysLeft), Z(sysTopStaffY), Z(sysLeft), Z(sysBotStaffY), (std::max)(1.0f, Z(1.2)), false});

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

                // 左侧乐器名称仅在第 1 行显示（与 MuseScore 4 出版 PDF 一致，第 2 行起无重复乐器名且全幅对齐）
                if (showPartNames) {
                    const double labelMidY = curY + (sl.topOff + sl.bottomOff) * 0.5 - 8.0;
                    const double labelRightPad = anyGrandStaff ? 22.0 : 14.0;
                    bucket.texts.push_back(TextItem{
                        ReaperBridge::Utf8ToWide(sl.track->name),
                        Z(pageLeftX + 6.0), Z(labelMidY), Z(curLeftMargin - labelRightPad),
                        (std::max)(11.0f, Z(12.2)), 2, false, false, true, 0, true, nullptr,
                    });
                }

                // 谱号与调号
                auto emitClefAndKey = [&](const std::string& clef, double stY) {
                    if (!smuflFont_.empty()) {
                        if (clef == "F") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE062", Z(sysLeft + 5.5), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "F8vb") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE064", Z(sysLeft + 5.5), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "G8vb") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE052", Z(sysLeft + 4.5), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
                        } else if (clef == "G8va") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE053", Z(sysLeft + 4.5), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
                        } else if (clef == "C3") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE05C", Z(sysLeft + 5.5), Z(stY + kLineGap * 2.0), Z(kStaffH), false, false});
                        } else if (clef == "C4") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE05C", Z(sysLeft + 5.5), Z(stY + kLineGap * 1.0), Z(kStaffH), false, false});
                        } else if (clef == "PERC") {
                            bucket.glyphs.push_back(GlyphItem{L"\xE069", Z(sysLeft + 5.5), Z(stY + kLineGap * 2.0), Z(kStaffH), false, false});
                        } else {
                            bucket.glyphs.push_back(GlyphItem{L"\xE050", Z(sysLeft + 4.5), Z(stY + kLineGap * 3.0), Z(kStaffH), false, false});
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
                        bucket.glyphs.push_back(GlyphItem{tag, Z(sysLeft + 4.5), Z(stY), Z(kStaffH), false, false});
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
                            const double ax = sysLeft + 30.5 + ki * 7.5;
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

            // 首小节左侧小节号（第 2 行起显示，黑体斜体贴近顶线，符合 MuseScore 4 PDF）
            if (sp.firstM > 0) {
                wchar_t mbuf[16] = {};
                std::swprintf(mbuf, 16, L"%d", sp.firstM + 1);
                bucket.texts.push_back(TextItem{mbuf, Z(sysLeft), Z(sysTopStaffY - 15.0), Z(34.0), (std::max)(9.2f, Z(10.0)), 0, false, true, true, 0, false, nullptr});
            }

            // 第 1 行顶部：方框段落标记（置于拍号上方）+ 速度表情与 ♩ = BPM
            bool bar0FirstMarkerEmitted = false;
            double tempoRightLogicX = sysLeft;
            if (sIdx == 0) {
                const double topMarkY = sysTopStaffY - markerAboveStaff;
                double tempoStartX = sysLeft + baseSysHeaderW - 4.0;
                if (!markersByMeasure[0].empty()) {
                    const double bw = emitRehearsalBox(bucket, markersByMeasure[0].front()->name, tempoStartX, topMarkY - 1.0);
                    tempoStartX += bw + 14.0;
                    bar0FirstMarkerEmitted = true;
                }
                double metX = tempoStartX;
                auto emitQuarterGlyph = [&](double gx) {
                    if (!smuflFont_.empty()) {
                        bucket.glyphs.push_back(GlyphItem{L"\xECA5", Z(gx), Z(topMarkY + 12.5), Z(17.5), false, false});
                    } else {
                        bucket.heads.push_back(NoteheadItem{Z(gx + 3.6), Z(topMarkY + 11.0), Z(3.2), Z(2.3), false, -1, -1, false, 2, Z(14.0)});
                        bucket.lines.push_back(LineItem{Z(gx + 6.4), Z(topMarkY + 10.7), Z(gx + 6.4), Z(topMarkY + 1.5), (std::max)(1.0f, Z(1.05)), false});
                    }
                };
                auto estTextWidth = [](const std::wstring& ws) noexcept -> double {
                    double w = 0.0;
                    for (wchar_t ch : ws) w += (ch > 0x7F) ? 12.6 : ((ch == L' ') ? 4.2 : 6.8);
                    return w;
                };
                auto trimWide = [](std::wstring s) -> std::wstring {
                    size_t b = 0;
                    while (b < s.size() && (s[b] == L' ' || s[b] == L'\t')) ++b;
                    size_t e = s.size();
                    while (e > b && (s[e - 1] == L' ' || s[e - 1] == L'\t')) --e;
                    return s.substr(b, e - b);
                };
                if (!tempoExprW.empty()) {
                    const size_t qPos = tempoExprW.find(L'\x2669'); // '♩'
                    if (qPos != std::wstring::npos) {
                        const std::wstring prefix = trimWide(tempoExprW.substr(0, qPos));
                        const std::wstring suffix = trimWide(tempoExprW.substr(qPos + 1));
                        if (!prefix.empty()) {
                            const double pw = estTextWidth(prefix);
                            bucket.texts.push_back(TextItem{
                                prefix, Z(metX), Z(topMarkY), Z(pw + 10.0), (std::max)(11.2f, Z(12.5)), 0, false, false, true, 0, false, nullptr,
                            });
                            metX += pw + 4.0;
                        }
                        emitQuarterGlyph(metX);
                        metX += 10.5;
                        const std::wstring sufText = suffix.empty() ? (L"= " + std::to_wstring(static_cast<int>(std::llround(doc_->initialBpm)))) : suffix;
                        const double sw = estTextWidth(sufText);
                        bucket.texts.push_back(TextItem{
                            sufText, Z(metX), Z(topMarkY), Z(sw + 14.0), (std::max)(11.2f, Z(12.2)), 0, false, false, true, 0, false, nullptr,
                        });
                        tempoRightLogicX = metX + sw + 6.0;
                    } else {
                        const std::wstring cleanExpr = trimWide(tempoExprW);
                        const double exprW = estTextWidth(cleanExpr);
                        const bool exprHasEq = (cleanExpr.find(L'=') != std::wstring::npos);
                        bucket.texts.push_back(TextItem{
                            cleanExpr, Z(metX), Z(topMarkY), Z(exprW + 20.0), (std::max)(11.2f, Z(12.5)), 0, false, false, true, 0, false, nullptr,
                        });
                        metX += exprW + 6.0;
                        tempoRightLogicX = metX;
                        if (!exprHasEq) {
                            emitQuarterGlyph(metX);
                            wchar_t tbuf[32] = {};
                            std::swprintf(tbuf, 32, L"= %.0f", doc_->initialBpm);
                            bucket.texts.push_back(TextItem{tbuf, Z(metX + 10.5), Z(topMarkY), Z(76.0), (std::max)(11.2f, Z(12.2)), 0, false, false, true, 0, false, nullptr});
                            tempoRightLogicX = metX + 64.0;
                        }
                    }
                } else {
                    emitQuarterGlyph(metX);
                    wchar_t tbuf[32] = {};
                    std::swprintf(tbuf, 32, L"= %.0f", doc_->initialBpm);
                    bucket.texts.push_back(TextItem{tbuf, Z(metX + 10.5), Z(topMarkY), Z(76.0), (std::max)(11.2f, Z(12.2)), 0, false, false, true, 0, false, nullptr});
                    tempoRightLogicX = metX + 64.0;
                }
            }

            // 按轨道维护整行歌词右边界，防止极端密集汉字粘连重叠
            std::vector<double> lastLyricRightByTrack(slots.size(), -1e9);
            std::vector<std::pair<int, double>> sysTickAnchors;
            double sysFirstNoteLeft = sysLeft + baseSysHeaderW;

            struct TieEndpoint {
                size_t ti = 0;
                int stIdx = 0;
                int voiceSlot = 0;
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
                if (isFirstInSys) sysFirstNoteLeft = noteLeft;
                mx = mRight;

                // 构造本小节非线性时间槽 -> 逻辑 X 映射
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
                for (const auto& anchor : logicAnchors) {
                    if (sysTickAnchors.empty() || anchor.first > sysTickAnchors.back().first) {
                        sysTickAnchors.push_back(anchor);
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

                // 拍号（优先使用 Leland SMuFL 拍号字形 \xE080-\xE089）
                if (showTimeSig) {
                    const double tsCenterX = isFirstInSys ? (noteLeft - (m.startRepeat ? 23.0 : 12.0)) : (mLeft + 12.0);
                    const std::wstring smuflNum = EncodeSmuflTimeSig(m.num);
                    const std::wstring smuflDen = EncodeSmuflTimeSig(m.den);
                    const std::wstring wNum = std::to_wstring(m.num);
                    const std::wstring wDen = std::to_wstring(m.den);
                    for (const auto& sl : slots) {
                        auto drawTs = [&](double stY) {
                            if (!smuflFont_.empty() && !smuflNum.empty() && !smuflDen.empty()) {
                                bucket.glyphs.push_back(GlyphItem{smuflNum, Z(tsCenterX), Z(stY + kLineGap * 1.0), Z(kStaffH), false, true});
                                bucket.glyphs.push_back(GlyphItem{smuflDen, Z(tsCenterX), Z(stY + kLineGap * 3.0), Z(kStaffH), false, true});
                            } else {
                                bucket.texts.push_back(TextItem{wNum, Z(tsCenterX - 9.0), Z(stY - 2.0), Z(18.0), Z(16.0), 1, true, false, true, 0});
                                bucket.texts.push_back(TextItem{wDen, Z(tsCenterX - 9.0), Z(stY + kLineGap * 2.0 - 2.0), Z(18.0), Z(16.0), 1, true, false, true, 0});
                            }
                        };
                        drawTs(curY + sl.staff0Off);
                        if (sl.track->isGrandStaff) drawTs(curY + sl.staff1Off);
                    }
                }

                // 起始反复记号（粗线 + 细线 + 反复点）
                if (m.startRepeat) {
                    const double rx = noteLeft - 9.0;
                    bucket.lines.push_back(LineItem{Z(rx), Z(sysTopStaffY), Z(rx), Z(sysBotStaffY), (std::max)(2.4f, Z(3.0)), false});
                    bucket.lines.push_back(LineItem{Z(rx + 4.2), Z(sysTopStaffY), Z(rx + 4.2), Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                    for (const auto& sl : slots) {
                        auto emitRepDots = [&](double stY) {
                            bucket.heads.push_back(NoteheadItem{Z(rx + 8.0), Z(stY + kLineGap * 1.5), Z(1.65), Z(1.65), false, -1, -1, true});
                            bucket.heads.push_back(NoteheadItem{Z(rx + 8.0), Z(stY + kLineGap * 2.5), Z(1.65), Z(1.65), false, -1, -1, true});
                        };
                        emitRepDots(curY + sl.staff0Off);
                        if (sl.track->isGrandStaff) emitRepDots(curY + sl.staff1Off);
                    }
                }

                // 方框段落标记（MuseScore 4 样式：[主歌 A]、[主歌 B]）
                for (size_t mkIdx = 0; mkIdx < markersByMeasure[static_cast<size_t>(mi)].size(); ++mkIdx) {
                    if (mi == 0 && mkIdx == 0 && bar0FirstMarkerEmitted) continue;
                    const auto* mk = markersByMeasure[static_cast<size_t>(mi)][mkIdx];
                    const double mkX = (mi == 0) ? (std::max)(noteLeft, tempoRightLogicX + 8.0) : (isFirstInSys ? sysLeft : (mLeft - 2.0));
                    emitRehearsalBox(bucket, mk->name, mkX, sysTopStaffY - markerAboveStaff - 1.0);
                }

                // 和弦标注（MuseScore 4 出版 Edwin 衬线常规字重黑字）
                if (prefs_.showChords) {
                    double lastChordRightX = -1e9;
                    const double maxChordRightX = pageRightX - 8.0;
                    for (const auto* ch : chordsByMeasure[static_cast<size_t>(mi)]) {
                        double cx = tickToLogicX(ch->tick);
                        if (cx < lastChordRightX + 6.0) cx = lastChordRightX + 6.0;
                        const double estW = (std::max)(26.0, static_cast<double>(ch->symbol.size()) * 7.6);
                        if (mi == sp.lastM && cx + estW > maxChordRightX) {
                            cx = (std::max)(noteLeft, maxChordRightX - estW);
                        }
                        lastChordRightX = cx + estW;
                        bucket.texts.push_back(TextItem{
                            ReaperBridge::Utf8ToWide(ch->symbol),
                            Z(cx - 2.0), Z(sysTopStaffY - chordAboveStaff - 1.0), Z(104.0), (std::max)(11.5f, Z(12.6)), 0, false, false, true, 2, false, nullptr,
                        });
                    }
                }

                // 按拍号计算连杠分组周期
                const int beamGroupTicks = ComputeBeatTicks(m.num, m.den);

                // 逐轨道、逐谱表绘制音符 / 休止符 / 符干 / 双声部连杠 / 临时升降号 / 加线 / 指法 / 歌词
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

                        bool hasVoice0 = false;
                        bool hasVoice1 = false;
                        for (const auto& seg : mSegs) {
                            if (seg.staff != stIdx || seg.isGrace) continue;
                            if (seg.voiceSlot == 0) hasVoice0 = true;
                            else hasVoice1 = true;
                        }
                        const bool hasTwoVoices = (hasVoice0 && hasVoice1);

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
                            int voiceSlot = 0;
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
                            const int vs = hasTwoVoices ? seg.voiceSlot : 0;
                            bool merged = false;
                            for (auto it = cols.rbegin(); it != cols.rend(); ++it) {
                                if (std::abs(seg.onsetTick - it->onsetTick) > kTPQ / 32) break;
                                if (it->isGrace == seg.isGrace && it->voiceKind == vk && it->voiceSlot == vs) {
                                    it->segs.push_back(&seg);
                                    it->maxEndTick = (std::max)(it->maxEndTick, seg.onsetTick + seg.durTick);
                                    if (vk == 2) it->beamCount = (std::max)(it->beamCount, seg.nv.beamCount);
                                    merged = true;
                                    break;
                                }
                            }
                            if (!merged) {
                                ChordCol cc;
                                cc.onsetTick = seg.onsetTick;
                                cc.maxEndTick = seg.onsetTick + seg.durTick;
                                cc.voiceKind = vk;
                                cc.voiceSlot = vs;
                                cc.beamCount = (vk == 2) ? seg.nv.beamCount : 0;
                                cc.isGrace = seg.isGrace;
                                cc.x = tickToLogicX(seg.onsetTick) + (seg.isGrace ? -11.0 : 0.0);
                                cc.segs.push_back(&seg);
                                cols.push_back(std::move(cc));
                            }
                        }

                        if (cols.empty()) {
                            const double rx = noteLeft + (mRight - noteLeft) * 0.5;
                            const double ry = stY + kLineGap * 1.0;
                            bucket.beams.push_back(BeamQuad{
                                D2D1::Point2F(Z(rx - 4.8), Z(ry)),
                                D2D1::Point2F(Z(rx + 4.8), Z(ry)),
                                D2D1::Point2F(Z(rx + 4.8), Z(ry + kLineGap * 0.50)),
                                D2D1::Point2F(Z(rx - 4.8), Z(ry + kLineGap * 0.50)),
                            });
                            continue;
                        }

                        // 本小节休止符
                        const auto& staffRests = restsByTrackMeasureStaff[ti][static_cast<size_t>(mi)][static_cast<size_t>(stIdx)];
                        for (const auto& r : staffRests) {
                            const double rx = tickToLogicX(r.onsetTick);
                            if (r.baseType == 2) {
                                const double ry = stY + kLineGap * 2.0;
                                bucket.beams.push_back(BeamQuad{
                                    D2D1::Point2F(Z(rx - 4.8), Z(ry - kLineGap * 0.50)),
                                    D2D1::Point2F(Z(rx + 4.8), Z(ry - kLineGap * 0.50)),
                                    D2D1::Point2F(Z(rx + 4.8), Z(ry)),
                                    D2D1::Point2F(Z(rx - 4.8), Z(ry)),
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
                                    Z(rx + 7.2), Z(stY + kLineGap * 1.5), Z(1.55), Z(1.55), false, -1, -1, true
                                });
                            }
                        }

                        std::unordered_map<int, int> activeAcc;
                        const float headRx = Z(4.8);
                        const float headRy = Z(3.55);

                        for (auto& cc : cols) {
                            const double hScale = cc.isGrace ? 0.68 : 1.0;
                            const ChordSpellHint spellHint = BuildChordSpellHint(findActiveChordAt(mi, cc.onsetTick), doc_->keyFifths);
                            cc.spelled.reserve(cc.segs.size());
                            for (const auto* seg : cc.segs) {
                                const auto [dia, alt] = SpellMidiContextual(
                                    seg->midi, seg->spelledStep, seg->spelledAlter, doc_->keyFifths, spellHint);
                                const double ny = (clef == "PERC")
                                                      ? (stY + kLineGap * (1.0 + (seg->midi % 5) * 0.5))
                                                      : DiatonicToStaffY(dia, clef, stY);
                                cc.spelled.push_back(SpelledNote{seg, dia, alt, ny, 0.0});
                                cc.minY = (std::min)(cc.minY, ny);
                                cc.maxY = (std::max)(cc.maxY, ny);
                                cc.sumY += ny;
                            }

                            const double avgY = cc.sumY / static_cast<double>(cc.spelled.size());
                            if (cc.isGrace) {
                                cc.stemUp = true;
                            } else if (hasTwoVoices) {
                                cc.stemUp = (cc.voiceSlot == 0);
                            } else {
                                cc.stemUp = (avgY > midLineY + 0.5);
                            }
                            const double stemOff = (cc.voiceKind == 1 ? 4.55 : 4.48) * hScale;
                            cc.stemX = cc.stemUp ? (cc.x + stemOff) : (cc.x - stemOff);
                            const double baseStemLen = cc.isGrace ? 18.0 : ((cc.beamCount >= 3) ? 31.0 : ((cc.beamCount == 2) ? 28.0 : 26.0));
                            cc.stemTipY = cc.stemUp ? (cc.minY - baseStemLen) : (cc.maxY + baseStemLen);
                            if (!cc.isGrace && !hasTwoVoices) {
                                if (cc.stemUp && cc.stemTipY > midLineY) cc.stemTipY = midLineY;
                                if (!cc.stemUp && cc.stemTipY < midLineY) cc.stemTipY = midLineY;
                            }

                            std::sort(cc.spelled.begin(), cc.spelled.end(), [](const SpelledNote& a, const SpelledNote& b) {
                                return a.dia < b.dia;
                            });
                            bool prevShifted = false;
                            double maxHeadRightOff = 0.0;
                            double minHeadLeftOff = 0.0;
                            for (size_t si = 1; si < cc.spelled.size(); ++si) {
                                if (clef != "PERC" && (cc.spelled[si].dia - cc.spelled[si - 1].dia) <= 1 && !prevShifted) {
                                    cc.spelled[si].xOff = (cc.stemUp ? 8.95 : -8.95) * hScale;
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
                                const float rx = headRx * static_cast<float>((isWhole ? 1.2 : 1.0) * hScale);
                                const float ry = headRy * static_cast<float>(hScale);
                                const uint8_t hk = isWhole ? 0u : (seg->nv.hollow ? 1u : 2u);
                                bucket.heads.push_back(NoteheadItem{
                                    Z(hx), Z(sn.ny), rx, ry,
                                    seg->nv.hollow, seg->onsetTick, seg->onsetTick + seg->durTick,
                                    false, hk, Z(kStaffH * hScale)
                                });

                                if (clef != "PERC") {
                                    const double lw = 7.5 * hScale;
                                    for (double ly = stY - kLineGap; ly >= sn.ny - 0.5; ly -= kLineGap) {
                                        bucket.lines.push_back(LineItem{Z(hx - lw), Z(ly), Z(hx + lw), Z(ly), (std::max)(0.9f, Z(1.0)), false});
                                    }
                                    for (double ly = stY + kStaffH + kLineGap; ly <= sn.ny + 0.5; ly += kLineGap) {
                                        bucket.lines.push_back(LineItem{Z(hx - lw), Z(ly), Z(hx + lw), Z(ly), (std::max)(0.9f, Z(1.0)), false});
                                    }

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

                                // 歌词（MuseScore 4 宋体清晰排布 + 水平字距避让）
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
                                        Z(lyrX), Z(curY + sl.lyricOff), Z(estW + 8.0), (std::max)(10.8f, Z(11.8)), 0, false, false, true, 3, false, nullptr,
                                    });
                                }
                            }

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
                                            sn.seg->onsetTick, sn.seg->onsetTick + sn.seg->durTick, true
                                        });
                                    }
                                }
                            }
                        }

                        // 单声部中同拍空心/实心共存时反向符干
                        if (!hasTwoVoices) {
                            for (size_t i = 0; i < cols.size(); ++i) {
                                if (cols[i].voiceKind != 1 || cols[i].isGrace) continue;
                                for (size_t j = 0; j < cols.size(); ++j) {
                                    if (cols[j].voiceKind == 2 && !cols[j].isGrace && cols[j].onsetTick == cols[i].onsetTick) {
                                        cols[i].stemUp = (cols[i].sumY / cols[i].spelled.size()) < (cols[j].sumY / cols[j].spelled.size());
                                        cols[i].stemX = cols[i].stemUp ? (cols[i].x + 4.55) : (cols[i].x - 4.55);
                                        cols[i].stemTipY = cols[i].stemUp ? (cols[i].minY - 25.0) : (cols[i].maxY + 25.0);
                                        break;
                                    }
                                }
                            }
                        }

                        auto drawSingleStemAndFlag = [&](const ChordCol& c0) {
                            if (c0.voiceKind == 0) return;
                            const double inset = 0.9 * (c0.isGrace ? 0.68 : 1.0);
                            const double baseY = c0.stemUp ? (c0.maxY - inset) : (c0.minY + inset);
                            bucket.lines.push_back(LineItem{
                                Z(c0.stemX), Z(baseY), Z(c0.stemX), Z(c0.stemTipY),
                                (std::max)(0.95f, Z(c0.isGrace ? 0.85 : 1.05)), false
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
                        if (hasTwoVoices) {
                            std::stable_sort(filledIdx.begin(), filledIdx.end(), [&](size_t a, size_t b) {
                                if (cols[a].voiceSlot != cols[b].voiceSlot) return cols[a].voiceSlot < cols[b].voiceSlot;
                                return cols[a].onsetTick < cols[b].onsetTick;
                            });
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
                                    if (hasTwoVoices && curC.voiceSlot != c0.voiceSlot) break;
                                    if (((curC.onsetTick - m.startTick) / beamGroupTicks) != beatIdx) break;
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
                                    if (hasTwoVoices) {
                                        grpUp = (c0.voiceSlot == 0);
                                    } else {
                                        if (maxAbove > maxBelow + 1.0) grpUp = false;
                                        else if (maxBelow > maxAbove + 1.0) grpUp = true;
                                    }

                                    const double minClear = (maxBeams >= 3) ? 31.0 : ((maxBeams == 2) ? 26.0 : 21.0);
                                    const double xA = grpUp ? (cols[filledIdx[fi]].x + 4.48) : (cols[filledIdx[fi]].x - 4.48);
                                    const double xB = grpUp ? (cols[filledIdx[fj - 1]].x + 4.48) : (cols[filledIdx[fj - 1]].x - 4.48);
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
                                        const double sx = grpUp ? (ck.x + 4.48) : (ck.x - 4.48);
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
                                    if (!hasTwoVoices) {
                                        if (grpUp && (std::max)(yStart, yEnd) > midLineY) {
                                            const double d = (std::max)(yStart, yEnd) - midLineY;
                                            yStart -= d; yEnd -= d;
                                        } else if (!grpUp && (std::min)(yStart, yEnd) < midLineY) {
                                            const double d = midLineY - (std::min)(yStart, yEnd);
                                            yStart += d; yEnd += d;
                                        }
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
                                        const double sx = grpUp ? (ck.x + 4.48) : (ck.x - 4.48);
                                        ck.stemX = sx;
                                        ck.stemTipY = beamYAt(sx);
                                        const double baseY = grpUp ? (ck.maxY - 0.9) : (ck.minY + 0.9);
                                        bucket.lines.push_back(LineItem{Z(sx), Z(baseY), Z(sx), Z(ck.stemTipY), (std::max)(0.95f, Z(1.05)), false});
                                    }

                                    const double stemHalf = 0.52;
                                    emitBeamSeg(xA - stemHalf, xB + stemHalf, 0.0, 3.65);

                                    for (int lvl = 1; lvl < maxBeams && lvl <= 2; ++lvl) {
                                        const double yOff = static_cast<double>(lvl) * 6.0;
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
                                                const double sx1 = grpUp ? (cols[filledIdx[k]].x + 4.48) : (cols[filledIdx[k]].x - 4.48);
                                                const double sx2 = grpUp ? (cols[filledIdx[rEnd - 1]].x + 4.48) : (cols[filledIdx[rEnd - 1]].x - 4.48);
                                                emitBeamSeg(sx1 - stemHalf, sx2 + stemHalf, yOff, subThick);
                                            } else {
                                                const auto& ck = cols[filledIdx[k]];
                                                const double sx = grpUp ? (ck.x + 4.48) : (ck.x - 4.48);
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

                        // MuseScore 4 钢琴指法紧密堆叠标注（Edwin 衬线小号黑字，右手贴近谱表上方，左手贴近谱表下方）
                        if (prefs_.showFingerings) {
                            for (const auto& cc : cols) {
                                std::vector<std::wstring> fingers;
                                for (const auto& sn : cc.spelled) {
                                    if (!sn.seg->finger.empty()) {
                                        fingers.push_back(ReaperBridge::Utf8ToWide(sn.seg->finger));
                                    }
                                }
                                if (fingers.empty()) continue;
                                if (stIdx == 0) {
                                    double baseY = (std::min)(stY - 10.5, cc.minY - 12.5);
                                    if (cc.stemUp && cc.voiceKind != 0) {
                                        baseY = (std::min)(baseY, cc.stemTipY - 10.5);
                                    }
                                    for (size_t fiIdx = 0; fiIdx < fingers.size(); ++fiIdx) {
                                        const double fy = baseY - static_cast<double>(fiIdx) * 7.5;
                                        bucket.texts.push_back(TextItem{
                                            fingers[fiIdx], Z(cc.x - 7.5), Z(fy), Z(15.0),
                                            (std::max)(8.4f, Z(9.1)), 1, false, false, true, 0, false, nullptr,
                                        });
                                    }
                                } else {
                                    double baseY = (std::max)(stY + kStaffH + 2.0, cc.maxY + 4.5);
                                    if (!cc.stemUp && cc.voiceKind != 0) {
                                        baseY = (std::max)(baseY, cc.stemTipY + 2.0);
                                    }
                                    for (size_t ri = fingers.size(); ri-- > 0;) {
                                        const size_t stepIdx = (fingers.size() - 1) - ri;
                                        const double fy = baseY + static_cast<double>(stepIdx) * 7.5;
                                        bucket.texts.push_back(TextItem{
                                            fingers[ri], Z(cc.x - 7.5), Z(fy), Z(15.0),
                                            (std::max)(8.4f, Z(9.1)), 1, false, false, true, 0, false, nullptr,
                                        });
                                    }
                                }
                            }
                        }

                        // 记录跨小节/复合时值延音线端点
                        for (const auto& cc : cols) {
                            if (cc.isGrace) continue;
                            for (const auto& sn : cc.spelled) {
                                if (!sn.seg->tieLeft && !sn.seg->tieRight) continue;
                                sysTieEndpoints.push_back(TieEndpoint{
                                    ti, stIdx, cc.voiceSlot, sn.seg->midi,
                                    sn.seg->onsetTick, sn.seg->onsetTick + sn.seg->durTick,
                                    cc.x + sn.xOff, sn.ny, cc.stemUp,
                                    noteLeft, mRight,
                                    sn.seg->tieLeft, sn.seg->tieRight,
                                });
                            }
                        }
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

                    // 表达映射演奏法标注
                    for (const auto& [atk, atxt] : sl.track->articulations) {
                        if (atk < m.startTick || atk >= m.endTick) continue;
                        bucket.texts.push_back(TextItem{
                            ReaperBridge::Utf8ToWide(atxt),
                            Z(tickToLogicX(atk)), Z(curY + sl.staff0Off - 14.5), Z(68.0), (std::max)(10.0f, Z(11.0)), 0, false, true, true, 1, false, nullptr,
                        });
                    }

                    // 力度标注（优先使用 Leland SMuFL 出版力度字形 \xE520-\xE53D）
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
                            const std::wstring smuflDyn = MapDynamicToSmufl(dtxt);
                            if (!smuflFont_.empty() && !smuflDyn.empty()) {
                                bucket.glyphs.push_back(GlyphItem{
                                    smuflDyn, Z(dx), Z(dy + 11.5), Z(kStaffH * 0.94), false, true
                                });
                            } else {
                                bucket.texts.push_back(TextItem{
                                    ReaperBridge::Utf8ToWide(dtxt),
                                    Z(dx), Z(dy), Z(48.0), (std::max)(11.5f, Z(12.5)), 0, true, true, true, 0, false, nullptr,
                                });
                            }
                        }
                    }
                }

                // 贯通全部谱表的小节线（反复结束线 / 段落双小节线 / 终止双粗线 / 普通小节线）
                const bool isLastMeasure = (mi + 1 == numMeasures);
                const float bx = Z(mRight);
                if (m.endRepeat) {
                    bucket.lines.push_back(LineItem{bx - Z(4.8), Z(sysTopStaffY), bx - Z(4.8), Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(2.8f, Z(3.2)), false});
                    for (const auto& sl : slots) {
                        auto emitEndDots = [&](double stY) {
                            bucket.heads.push_back(NoteheadItem{bx - Z(8.5), Z(stY + kLineGap * 1.5), Z(1.65), Z(1.65), false, -1, -1, true});
                            bucket.heads.push_back(NoteheadItem{bx - Z(8.5), Z(stY + kLineGap * 2.5), Z(1.65), Z(1.65), false, -1, -1, true});
                        };
                        emitEndDots(curY + sl.staff0Off);
                        if (sl.track->isGrandStaff) emitEndDots(curY + sl.staff1Off);
                    }
                } else if (isLastMeasure) {
                    bucket.lines.push_back(LineItem{bx - Z(4.8), Z(sysTopStaffY), bx - Z(4.8), Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(2.8f, Z(3.2)), false});
                } else if (m.endDoubleBarline) {
                    bucket.lines.push_back(LineItem{bx - Z(3.6), Z(sysTopStaffY), bx - Z(3.6), Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                } else {
                    bucket.lines.push_back(LineItem{bx, Z(sysTopStaffY), bx, Z(sysBotStaffY), (std::max)(1.0f, Z(1.1)), false});
                }
            }

            // MuseScore 4 延音踏板括号线（首段 Ped. ────┘，后续各段独立方钩 └────────┘ 留清晰换踏板间隙）
            if (prefs_.showPedals && !sysTickAnchors.empty()) {
                const int sysStartTick = doc_->measures[static_cast<size_t>(sp.firstM)].startTick;
                const int sysEndTick = doc_->measures[static_cast<size_t>(sp.lastM)].endTick;
                auto sysTickToLogicX = [&](int tk) noexcept -> double {
                    if (tk <= sysTickAnchors.front().first) return sysTickAnchors.front().second;
                    if (tk >= sysTickAnchors.back().first) return sysTickAnchors.back().second;
                    auto it = std::lower_bound(
                        sysTickAnchors.begin(), sysTickAnchors.end(), tk,
                        [](const std::pair<int, double>& a, int t) { return a.first < t; });
                    if (it != sysTickAnchors.end() && it->first == tk) return it->second;
                    if (it != sysTickAnchors.begin() && it != sysTickAnchors.end()) {
                        const auto& p0 = *(it - 1);
                        const auto& p1 = *it;
                        const double u = static_cast<double>(tk - p0.first) / static_cast<double>((std::max)(1, p1.first - p0.first));
                        return p0.second + (p1.second - p0.second) * u;
                    }
                    return sysTickAnchors.back().second;
                };

                for (const auto& sl : slots) {
                    const auto& peds = sl.track->pedals;
                    if (peds.empty()) continue;
                    const double pedY = curY + sl.pedalOff + 8.5;
                    const double hookH = 5.4;
                    const float pedStroke = (std::max)(0.85f, Z(0.88));

                    for (size_t pi = 0; pi < peds.size(); ++pi) {
                        const int ps = peds[pi].first;
                        const int pe = peds[pi].second;
                        if (pe <= sysStartTick || ps >= sysEndTick) continue;

                        const bool startsInSys = (ps >= sysStartTick);
                        const bool endsInSys = (pe <= sysEndTick);
                        const bool prevRetake = (pi > 0 && startsInSys &&
                                                 std::abs(ps - peds[pi - 1].second) <= kTPQ / 2 &&
                                                 peds[pi - 1].second > sysStartTick);
                        const bool nextRetake = (pi + 1 < peds.size() && endsInSys &&
                                                 std::abs(peds[pi + 1].first - pe) <= kTPQ / 2 &&
                                                 peds[pi + 1].first < sysEndTick);

                        const double xStart = startsInSys ? sysTickToLogicX(ps) : sysFirstNoteLeft;
                        const double xEnd = endsInSys ? sysTickToLogicX(pe) : (sysRight - 1.5);
                        double lineX1 = xStart + (prevRetake ? 2.2 : 0.0);
                        double lineX2 = xEnd - (nextRetake ? 2.2 : 0.0);

                        if (startsInSys) {
                            const bool showPedGlyph = (pi == 0);
                            if (showPedGlyph) {
                                if (!smuflFont_.empty()) {
                                    bucket.glyphs.push_back(GlyphItem{L"\xE650", Z(xStart - 2.0), Z(pedY + 0.5), Z(kStaffH * 0.80), false, false});
                                } else {
                                    bucket.texts.push_back(TextItem{
                                        L"Ped.", Z(xStart - 2.0), Z(pedY - 11.5), Z(26.0), (std::max)(10.0f, Z(11.0)), 0, false, true, true, 0, false, nullptr,
                                    });
                                }
                                lineX1 = xStart + 21.0;
                            } else {
                                bucket.lines.push_back(LineItem{Z(lineX1), Z(pedY - hookH), Z(lineX1), Z(pedY), pedStroke, false});
                            }
                        }

                        if (lineX2 > lineX1 + 1.5) {
                            bucket.lines.push_back(LineItem{Z(lineX1), Z(pedY), Z(lineX2), Z(pedY), pedStroke, false});
                        }
                        if (endsInSys && lineX2 > lineX1 + 1.5) {
                            bucket.lines.push_back(LineItem{Z(lineX2), Z(pedY), Z(lineX2), Z(pedY - hookH), pedStroke, false});
                        }
                    }
                }
            }

            // 生成本系统内的延音线（含跨行折断时的起/止半弧）
            if (!sysTieEndpoints.empty()) {
                std::vector<bool> matchedLeft(sysTieEndpoints.size(), false);
                for (size_t i = 0; i < sysTieEndpoints.size(); ++i) {
                    const auto& src = sysTieEndpoints[i];
                    if (!src.tieRight) continue;
                    size_t bestJ = sysTieEndpoints.size();
                    int bestDiff = kTPQ / 8 + 1;
                    for (size_t j = 0; j < sysTieEndpoints.size(); ++j) {
                        if (j == i || matchedLeft[j]) continue;
                        const auto& dst = sysTieEndpoints[j];
                        if (!dst.tieLeft || dst.ti != src.ti || dst.stIdx != src.stIdx ||
                            dst.voiceSlot != src.voiceSlot || dst.midi != src.midi) continue;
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

        // 收尾最后一页并预编译 MuseScore 4 出版级标题、副标题、作曲与页码布局
        const double finalPageBot = (prefs_.layout == VerticalScoreLayout::PagedDorico)
                                        ? (pageTopY + pageLogicH)
                                        : (curY + kPageMarginBottom);
        finishPage(finalPageBot);

        const float sc = static_cast<float>(scale_);
        if (!pages_.empty()) {
            const float hdrW = (std::max)(40.0f, (pages_.front().right - pages_.front().left) - 48.0f * sc);
            if (!titleW_.empty()) {
                titleLayout_ = CreateLayoutForText(titleW_, hdrW, 42.0f * sc, (std::max)(20.0f, 26.0f * sc),
                                                   1, false, false, true, true);
            }
            if (!subtitleW_.empty()) {
                subtitleLayout_ = CreateLayoutForText(subtitleW_, hdrW, 26.0f * sc, (std::max)(11.5f, 13.5f * sc),
                                                      1, false, false, true, true);
            }
            if (!creditsW_.empty()) {
                const float crW = (std::max)(40.0f, (pages_.front().right - pages_.front().left) - static_cast<float>((kPageMarginRight + 24.0) * scale_));
                creditsLayout_ = CreateLayoutForText(creditsW_, crW, 24.0f * sc, (std::max)(10.5f, 11.5f * sc),
                                                     2, false, false, true, true);
            }
        }
        if (prefs_.layout == VerticalScoreLayout::PagedDorico) {
            for (auto& pg : pages_) {
                if (pg.pageNum <= 1) continue;
                wchar_t pnum[16] = {};
                std::swprintf(pnum, 16, L"%d", pg.pageNum);
                const bool evenPage = (pg.pageNum % 2 == 0);
                const float boxW = evenPage
                                       ? (std::max)(40.0f, 60.0f * sc)
                                       : (std::max)(40.0f, (pg.right - pg.left) - static_cast<float>(kPageMarginRight * scale_));
                pg.numLayout = CreateLayoutForText(pnum, boxW, 24.0f * sc, (std::max)(10.5f, 12.2f * sc),
                                                   evenPage ? 0 : 2, true, false, true, false);
            }
        }

        docW_ = Z(pageLogicW + kPageDeskPad * 2.0);
        docH_ = Z(finalPageBot + kPageDeskPad);
        ++layoutVersion_;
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
    IDWriteTextLayout* subtitleLayout_ = nullptr;
    IDWriteTextLayout* creditsLayout_ = nullptr;
    IDWriteTextLayout* emptyLayout_ = nullptr;
    std::map<FmtKey, IDWriteTextFormat*> fmtCache_;
    std::map<GlyphLayoutKey, GlyphLayoutEntry> glyphLayoutCache_;
    std::wstring smuflFont_;
    std::wstring serifFont_ = L"Georgia";
    std::wstring cjkSerifFont_ = L"Microsoft YaHei UI";

    const LiveScoreSnapshot* doc_ = nullptr;
    VerticalScorePrefs prefs_;
    std::wstring titleW_;
    std::wstring subtitleW_;
    std::wstring creditsW_;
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
    uint64_t lastProjectVersion = 0;
    uint64_t lastScaleVersion = 0;
    uint64_t lastHarmonyTimelineVer = 0;
    uint64_t lastArtVer = 0;
    uint64_t lastVisibleTakesVersion = 0;
    HWND lastTakeEditor = nullptr;
    std::vector<MediaItem_Take*> lastVisibleTakes;
    bool lastFollowTrackList = true;
    uint64_t rebuildTask = 0;
    uint64_t prefsSaveTask = 0;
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

    // 原谱直读内存缓存（按路径 + 文件大小/修改时间命中，避免重复解析，0ms 秒开）
    std::wstring activeSourcePath;
    bool sourceLinkExplicitlyCleared = false;
    bool harmonyEditedSinceSourceLoad = false;
    std::wstring cachedSourcePath;
    uintmax_t cachedSourceSize = 0;
    int64_t cachedSourceMtime = 0;
    ScoreDocument cachedSourceDoc;
    bool localLinksLoaded = false;
    std::vector<std::pair<std::string, std::wstring>> localProjectLinks;

    uint64_t syncTask = 0;
    uint64_t guardTask = 0;
    uint64_t loopTimer = 0;
    EventBus::Token layoutEvtToken = 0;
    EventBus::Token editorEvtToken = 0;
    EventBus::Token projectEvtToken = 0;
    EventBus::Token positionEvtToken = 0;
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
            MidiEditorContext::RefreshNow();
            NativeNotationVerticalHook::SyncNow();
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
    StateStore::SetInt("score_vertical_layout", static_cast<int>(p.layout), false);
    StateStore::SetInt("score_vertical_theme", static_cast<int>(p.theme), false);
    StateStore::SetBool("score_vertical_follow_tracklist", p.followEditorTrackList, false);
    StateStore::SetBool("score_vertical_follow", p.followPlayback, false);
    StateStore::SetBool("score_vertical_chords", p.showChords, false);
    StateStore::SetBool("score_vertical_lyrics", p.showLyrics, false);
    StateStore::SetBool("score_vertical_dynamics", p.showDynamics, false);
    StateStore::SetBool("score_vertical_pedals", p.showPedals, false);
    StateStore::SetBool("score_vertical_fingerings", p.showFingerings, false);
    StateStore::SetInt("score_vertical_zoom_pct", static_cast<int>(std::lround(p.zoom * 100.0)), true);
}

VerticalScorePrefs LoadPrefsFromStore() {
    VerticalScorePrefs p;
    p.enabled = StateStore::GetBool("score_vertical_hook_enabled", true);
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
    p.showFingerings = StateStore::GetBool("score_vertical_fingerings", true);
    p.zoom = static_cast<double>(StateStore::GetInt("score_vertical_zoom_pct", 55, 185, 100)) / 100.0;
    return p;
}

void ClampScroll();

std::wstring GetProjectFilePathW(ReaProject* proj) {
    if (!EnumProjects) return {};
    char buf[2048] = {};
    ReaProject* cur = EnumProjects(-1, buf, static_cast<int>(sizeof(buf)));
    if (!proj || cur == proj) {
        return buf[0] ? ReaperBridge::Utf8ToWide(buf) : std::wstring();
    }
    for (int i = 0; i < 64; ++i) {
        buf[0] = '\0';
        ReaProject* p = EnumProjects(i, buf, static_cast<int>(sizeof(buf)));
        if (!p) break;
        if (p == proj) {
            return buf[0] ? ReaperBridge::Utf8ToWide(buf) : std::wstring();
        }
    }
    return {};
}

std::filesystem::path LocalScoreLinksFilePath() {
    wchar_t buf[32768] = {};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, static_cast<DWORD>(std::size(buf)));
    std::filesystem::path base = (n > 0 && n < std::size(buf))
                                     ? (std::filesystem::path(std::wstring(buf, n)) / L"ReaperModFramework")
                                     : (std::filesystem::temp_directory_path() / L"ReaperModFramework");
    std::error_code ec;
    std::filesystem::create_directories(base, ec);
    return base / L"score_links.tsv";
}

std::string NormalizeProjPathKey(const std::wstring& path) {
    if (path.empty()) return {};
    std::string u = ReaperBridge::WideToUtf8(path);
    for (char& c : u) {
        if (c == '/') c = '\\';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        else if (c == '\t' || c == '\r' || c == '\n') c = ' ';
    }
    return u;
}

void EnsureLocalProjectLinksLoaded() {
    if (g_vh.localLinksLoaded) return;
    g_vh.localLinksLoaded = true;
    std::ifstream ifs(LocalScoreLinksFilePath(), std::ios::binary);
    if (!ifs.is_open()) return;
    std::string line;
    while (std::getline(ifs, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const size_t tab = line.find('\t');
        if (tab == std::string::npos || tab == 0) continue;
        std::string key = line.substr(0, tab);
        std::wstring val = ReaperBridge::Utf8ToWide(line.substr(tab + 1));
        if (IsDirectScoreFilePath(val)) {
            g_vh.localProjectLinks.emplace_back(std::move(key), std::move(val));
        }
    }
}

void SaveLocalProjectScoreLink(const std::wstring& projectPath, const std::wstring& scorePath) {
    const std::string key = NormalizeProjPathKey(projectPath);
    if (key.empty()) return;
    EnsureLocalProjectLinksLoaded();
    for (auto it = g_vh.localProjectLinks.begin(); it != g_vh.localProjectLinks.end(); ++it) {
        if (it->first == key) {
            g_vh.localProjectLinks.erase(it);
            break;
        }
    }
    if (IsDirectScoreFilePath(scorePath)) {
        g_vh.localProjectLinks.emplace_back(key, scorePath);
        if (g_vh.localProjectLinks.size() > 64) {
            g_vh.localProjectLinks.erase(g_vh.localProjectLinks.begin());
        }
    }
    std::ostringstream os;
    for (const auto& [k, v] : g_vh.localProjectLinks) {
        std::string vu = ReaperBridge::WideToUtf8(v);
        for (char& c : vu) if (c == '\t' || c == '\r' || c == '\n') c = ' ';
        os << k << '\t' << vu << '\n';
    }
    const auto dst = LocalScoreLinksFilePath();
    const auto tmp = dst.parent_path() / L"score_links.tsv.tmp";
    std::ofstream ofs(tmp, std::ios::binary | std::ios::trunc);
    if (ofs.is_open()) {
        const std::string data = os.str();
        ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
        ofs.close();
        if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
        }
    }
}

std::wstring ResolveProjectSourceScorePath(ReaProject* proj) {
    if (g_vh.sourceLinkExplicitlyCleared) return {};
    const std::string extPath = ReaperBridge::GetProjectExt("score_sync_source_path", proj);
    const std::string extMode = ReaperBridge::GetProjectExt("score_sync_source_mode", proj);
    if (extMode == "reaper_midi") return {};
    if (!extPath.empty()) {
        std::wstring w = ReaperBridge::Utf8ToWide(extPath);
        if (IsDirectScoreFilePath(w)) return w;
    }
    const std::wstring projPath = GetProjectFilePathW(proj);
    const std::string key = NormalizeProjPathKey(projPath);
    if (!key.empty()) {
        EnsureLocalProjectLinksLoaded();
        for (auto it = g_vh.localProjectLinks.rbegin(); it != g_vh.localProjectLinks.rend(); ++it) {
            if (it->first == key && IsDirectScoreFilePath(it->second)) {
                return it->second;
            }
        }
    }
    return {};
}

const ScoreDocument* LoadCachedSourceScore(const std::wstring& sourcePath) {
    if (!IsDirectScoreFilePath(sourcePath)) return nullptr;
    std::error_code ec;
    const std::filesystem::path p(sourcePath);
    if (!std::filesystem::is_regular_file(p, ec)) return nullptr;
    const uintmax_t sz = std::filesystem::file_size(p, ec);
    if (ec || sz == 0) return nullptr;
    const int64_t mt = std::filesystem::last_write_time(p, ec).time_since_epoch().count();

    if (g_vh.cachedSourcePath == sourcePath &&
        g_vh.cachedSourceSize == sz &&
        g_vh.cachedSourceMtime == mt &&
        !g_vh.cachedSourceDoc.Empty()) {
        return &g_vh.cachedSourceDoc;
    }

    ScoreDocument parsed;
    std::string err;
    if (!ParseScoreFile(sourcePath, parsed, err) || parsed.Empty()) {
        return nullptr;
    }
    g_vh.cachedSourcePath = sourcePath;
    g_vh.cachedSourceSize = sz;
    g_vh.cachedSourceMtime = mt;
    g_vh.cachedSourceDoc = std::move(parsed);
    g_vh.harmonyEditedSinceSourceLoad = false;
    return &g_vh.cachedSourceDoc;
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

void SyncVerticalScoreOverlayTick();
void QueueScoreSync() {
    if (g_vh.syncTask) return;
    g_vh.syncTask = ReaperBridge::ScheduleUiTask(1, [] {
        g_vh.syncTask = 0;
        SyncVerticalScoreOverlayTick();
    });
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

    const bool useSharedTakes = refEditor && refEditor == ms.editorHwnd && ms.projectVersion == ps.version;
    const bool followChanged = prefs.followEditorTrackList != g_vh.lastFollowTrackList;
    const bool projectSwitched = ps.project != g_vh.lastProject;
    bool takesChanged = false;
    if (prefs.followEditorTrackList) {
        // 焦点离开 MIDI 编辑器后，仍可显示原窗口的谱面，此时才单独查询该窗口。
        if (!useSharedTakes || force || followChanged || projectSwitched ||
            g_vh.lastTakeEditor != refEditor || g_vh.lastVisibleTakesVersion != ms.visibleTakesVersion) {
            auto takes = useSharedTakes ? MidiEditorContext::VisibleTakes() : CollectEditorVisibleTakes(refEditor);
            if (useSharedTakes) {
                std::sort(takes.begin(), takes.end());
                takes.erase(std::unique(takes.begin(), takes.end()), takes.end());
            }
            takesChanged = takes != g_vh.lastVisibleTakes;
            g_vh.lastVisibleTakes = std::move(takes);
            g_vh.lastTakeEditor = refEditor;
            g_vh.lastVisibleTakesVersion = ms.visibleTakesVersion;
        }
    }
    const uint64_t artVer = ArticulationContext::Version();
    const bool stateDirty = (ps.version != g_vh.lastProjectVersion) ||
                            (hs.scaleVersion != g_vh.lastScaleVersion) ||
                            (hs.timelineVersion != g_vh.lastHarmonyTimelineVer) ||
                            (artVer != g_vh.lastArtVer);

    if (projectSwitched) {
        g_vh.sourceLinkExplicitlyCleared = false;
        g_vh.harmonyEditedSinceSourceLoad = false;
        g_vh.activeSourcePath.clear();
    }

    if (!force && !g_vh.forceRebuild && !projectSwitched && !followChanged && !takesChanged && !stateDirty) return;
    ReaperBridge::RemoveTimerCallback(g_vh.rebuildTask);
    g_vh.rebuildTask = 0;
    g_vh.forceRebuild = false;
    g_vh.lastProject = ps.project;
    g_vh.lastProjectVersion = ps.version;
    g_vh.lastScaleVersion = hs.scaleVersion;
    g_vh.lastHarmonyTimelineVer = hs.timelineVersion;
    g_vh.lastArtVer = artVer;
    g_vh.lastFollowTrackList = prefs.followEditorTrackList;
    if (!prefs.followEditorTrackList) g_vh.lastVisibleTakes.clear();
    // 首帧也可能由窗口消息同步触发，此时宿主可能已在本次定时器采集后切换工程。
    const auto visTakes = useSharedTakes && prefs.followEditorTrackList && !ProjectContext::IsCurrent(ps)
                              ? CollectEditorVisibleTakes(refEditor)
                              : g_vh.lastVisibleTakes;

    const std::wstring srcPath = ResolveProjectSourceScorePath(ps.project);
    g_vh.activeSourcePath = srcPath;
    const ScoreDocument* srcDoc = !srcPath.empty() ? LoadCachedSourceScore(srcPath) : nullptr;

    if (srcDoc) {
        // 若存在未标记导入轨的普通 MIDI 轨可见，则同步扫描其实时音符以便混合多轨总谱完整呈现
        bool anyNonScoreMidiTrack = false;
        if (prefs.followEditorTrackList) {
            for (MediaItem_Take* tk : visTakes) {
                if (!tk) continue;
                if (TakeIsMIDI && !TakeIsMIDI(tk)) continue;
                MediaTrack* tr = GetMediaItemTake_Track ? GetMediaItemTake_Track(tk) : nullptr;
                if (!tr) continue;
                char nbuf[256] = {};
                if (GetSetMediaTrackInfo_String) GetSetMediaTrackInfo_String(tr, "P_NAME", nbuf, false);
                if (!IsChordOrLyricHelperTrack(tr, nbuf) && !IsScoreImportedTrack(tr)) {
                    anyNonScoreMidiTrack = true;
                    break;
                }
            }
        } else if (CountTracks && GetTrack) {
            const int tc = CountTracks(ps.project);
            for (int ti = 0; ti < tc && !anyNonScoreMidiTrack; ++ti) {
                MediaTrack* tr = GetTrack(ps.project, ti);
                if (!tr || IsScoreImportedTrack(tr)) continue;
                char nbuf[256] = {};
                if (GetSetMediaTrackInfo_String) GetSetMediaTrackInfo_String(tr, "P_NAME", nbuf, false);
                if (IsChordOrLyricHelperTrack(tr, nbuf)) continue;
                const int ic = CountTrackMediaItems ? CountTrackMediaItems(tr) : 0;
                for (int ii = 0; ii < ic; ++ii) {
                    MediaItem* it = GetTrackMediaItem ? GetTrackMediaItem(tr, ii) : nullptr;
                    MediaItem_Take* tk = (it && GetActiveTake) ? GetActiveTake(it) : nullptr;
                    if (tk && (!TakeIsMIDI || TakeIsMIDI(tk))) {
                        anyNonScoreMidiTrack = true;
                        break;
                    }
                }
            }
        }

        const bool timelineOnly = (!g_vh.harmonyEditedSinceSourceLoad && !anyNonScoreMidiTrack);
        LiveScoreSnapshot reaperRef = BuildLiveScoreFromReaper(
            prefs.followEditorTrackList, visTakes, g_vh.hiddenTrackGuids, timelineOnly);
        g_vh.liveDoc = BuildLiveScoreFromSourceDoc(
            *srcDoc, reaperRef, prefs.followEditorTrackList, g_vh.hiddenTrackGuids, g_vh.harmonyEditedSinceSourceLoad);
    } else {
        g_vh.liveDoc = BuildLiveScoreFromReaper(prefs.followEditorTrackList, visTakes, g_vh.hiddenTrackGuids, false);
    }

    if (g_vh.renderer) {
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
    const double curSec = ps.ReferencePositionSec();
    g_vh.renderer->UpdatePlayhead(curSec, transportActive);
    g_vh.lastDrawnSec = curSec;
    g_vh.lastDrawnPlaying = transportActive;
    ClampScroll();
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
    }
}


void ApplyPrefsUpdate(const VerticalScorePrefs& nextPrefs, bool deferDiskSave) {
    VerticalScorePrefs prevPrefs;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        prevPrefs = g_vh.prefs;
        g_vh.prefs = nextPrefs;
        ReaperBridge::RemoveTimerCallback(g_vh.prefsSaveTask);
        g_vh.prefsSaveTask = 0;
        if (!deferDiskSave) {
            SavePrefsToStore(g_vh.prefs);
        } else {
            g_vh.prefsSaveTask = ReaperBridge::ScheduleUiTask(300, [] {
                std::lock_guard<std::mutex> guard(g_vh.mutex);
                g_vh.prefsSaveTask = 0;
                SavePrefsToStore(g_vh.prefs);
            });
        }
    }

    const bool enabledChanged = (prevPrefs.enabled != nextPrefs.enabled);
    const bool sourceChanged = (prevPrefs.followEditorTrackList != nextPrefs.followEditorTrackList);
    const bool layoutChanged = (prevPrefs.layout != nextPrefs.layout) ||
                               (prevPrefs.showChords != nextPrefs.showChords) ||
                               (prevPrefs.showLyrics != nextPrefs.showLyrics) ||
                               (prevPrefs.showDynamics != nextPrefs.showDynamics) ||
                               (prevPrefs.showPedals != nextPrefs.showPedals) ||
                               (prevPrefs.showFingerings != nextPrefs.showFingerings) ||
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

    if (sourceChanged) {
        RebuildLiveScoreIfNeeded(true);
    } else if (layoutChanged) {
        ApplyLayoutOnlyRefresh();
    } else if (visualChanged) {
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
    AppendMenuW(menu, MF_STRING | (p.showFingerings ? MF_CHECKED : 0), 126, L"🖐️  指法");
    AppendMenuW(menu, MF_STRING | (p.followPlayback ? MF_CHECKED : 0), 125, L"🔄  跟随播放自动滚动");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);

    AppendMenuW(menu, MF_STRING, 131, L"🔍  放大");
    AppendMenuW(menu, MF_STRING, 132, L"🔎  缩小");
    AppendMenuW(menu, MF_STRING, 133, L"🎯  重置缩放");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(menu, MF_STRING, 153, L"📎  关联原谱...");
    if (g_vh.liveDoc.fromSourceFile) {
        AppendMenuW(menu, MF_STRING, 154, L"🎹  使用实时轨道 MIDI");
    }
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
    else if (cmd == 126) { p.showFingerings = !p.showFingerings; changed = true; }
    else if (cmd == 131) { p.zoom = std::clamp(p.zoom + 0.12, 0.55, 1.85); changed = true; }
    else if (cmd == 132) { p.zoom = std::clamp(p.zoom - 0.12, 0.55, 1.85); changed = true; }
    else if (cmd == 133) { p.zoom = 1.0; changed = true; }
    else if (cmd == 153) { NativeNotationVerticalHook::PickAndLinkSourceScoreFile(); return; }
    else if (cmd == 154) { NativeNotationVerticalHook::ClearSourceScoreLink(); return; }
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
                    if (IsScoreImportedTrack(hit.trackPtr)) {
                        g_vh.lastScoreModeCmd = kMidiCmdModePianoRoll;
                    } else if (hit.trackPtr) {
                        g_vh.lastNormalModeCmd = kMidiCmdModePianoRoll;
                    }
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
            ReaperBridge::RemoveTimerCallback(g_vh.loopTimer);
            g_vh.loopTimer = 0;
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
    ReaperBridge::RemoveTimerCallback(g_vh.loopTimer);
    g_vh.loopTimer = 0;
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

void RefreshLoopRange() {
    if (!g_vh.canvasVisible || !g_vh.renderer || !g_vh.canvasHwnd || !IsWindowVisible(g_vh.canvasHwnd)) return;
    double start = 0.0, end = 0.0;
    if (GetSet_LoopTimeRange2) GetSet_LoopTimeRange2(nullptr, false, true, &start, &end, false);
    if (g_vh.renderer->SetLoopRange(start, end)) InvalidateRect(g_vh.canvasHwnd, nullptr, FALSE);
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
    if (!g_vh.loopTimer) g_vh.loopTimer = ReaperBridge::AddTimerCallback(RefreshLoopRange, 150);
    RefreshLoopRange();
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
    if (msg == WM_SHOWWINDOW && wp == TRUE) {
        if (NativeNotationVerticalHook::IsEnabled() && !g_vh.canvasVisible) {
            ActivateCanvasOverlayOnHost(hwnd);
        }
    } else if (msg == WM_WINDOWPOSCHANGING && lp != 0) {
        auto* pos = reinterpret_cast<const WINDOWPOS*>(lp);
        if ((pos->flags & SWP_SHOWWINDOW) != 0 &&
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
    ReaperBridge::RemoveTimerCallback(g_vh.loopTimer);
    g_vh.loopTimer = 0;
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
    if (!renderer->Initialize(cv, NativeNotationVerticalHook::GetPrefs())) {
        // D2D 初始化失败时立即安全回退，绝不留下空白子窗口遮死原生乐谱视图
        DestroyWindow(cv);
        RemoveWindowSubclass(midiViewHwnd, MidiViewSizeSubclassProc, kMidiViewHookSubclassId);
        return false;
    }

    g_vh.hookedEditor = editorHwnd;
    g_vh.hookedMidiView = midiViewHwnd;
    g_vh.canvasHwnd = cv;
    g_vh.renderer = std::move(renderer);
    g_vh.renderer->Resize(w, h);
    g_vh.lastDrawnSec = -1.0;
    g_vh.forceRebuild = true;
    return true;
}

void UpdateScorePlayhead();
void SyncVerticalScoreOverlayTick() {
    VerticalScorePrefs p;
    {
        std::lock_guard<std::mutex> lock(g_vh.mutex);
        p = g_vh.prefs;
    }

    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();

    if (ms.editorHwnd && SyncEditorTrackMode(ms.editorHwnd, ms.activeTrack, ms.scoreViewHwnd)) {
        if (!IsScoreImportedTrack(ms.activeTrack ? ms.activeTrack : GetEditorActiveTrack(ms.editorHwnd))) {
            HideCanvasOverlay();
            return;
        }
    }

    // 只要 MIDI 编辑器存在 midiscoreview（无论导入谱轨还是普通多轨），提前预挂载隐藏画布与子类化，
    // 确保切入乐谱模式收到 WM_SHOWWINDOW 的同一毫秒即刻接管，彻底消除先闪一帧原生视图。
    const bool suppressed = ms.editorHwnd && ShouldSuppressNotationOverlay(ms.editorHwnd);
    if (suppressed && !g_vh.guardTask && g_vh.seenEditors.contains(ms.editorHwnd) &&
        GetTickCount64() - g_vh.seenEditors.at(ms.editorHwnd).firstSeenMs <= kNewEditorPianoRollGuardMs) {
        g_vh.guardTask = ReaperBridge::ScheduleUiTask(static_cast<unsigned>(kNewEditorPianoRollGuardMs + 1), [] {
            g_vh.guardTask = 0;
            SyncVerticalScoreOverlayTick();
        });
    }
    if (p.enabled && ms.editorHwnd && !suppressed &&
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

    // 默认打开模式隔离由 SyncEditorTrackMode 负责；一旦处于乐谱模式，所有普通多轨与导入轨均启用 MuseScore 纵向渲染
    const bool wantOverlay = p.enabled && targetEditor != nullptr && targetHost != nullptr &&
                             !(targetEditor == ms.editorHwnd ? suppressed : ShouldSuppressNotationOverlay(targetEditor));

    if (!wantOverlay) {
        HideCanvasOverlay();
        return;
    }

    if (!EnsureCanvasAttached(targetEditor, targetHost)) return;
    if (!g_vh.canvasHwnd || !IsWindow(g_vh.canvasHwnd)) return;

    if (!g_vh.canvasVisible) {
        ActivateCanvasOverlayOnHost(targetHost);
    } else {
        RebuildLiveScoreIfNeeded(false);
        RefreshLoopRange();
    }
    UpdateScorePlayhead();
}

// 播放只推进指针与滚动，不探测窗口、不枚举 Take，也不检查排谱数据。
void UpdateScorePlayhead() {
    if (!g_vh.canvasVisible || !g_vh.canvasHwnd || !IsWindowVisible(g_vh.canvasHwnd)) return;
    const auto ps = ProjectContext::Snapshot();
    if (g_vh.renderer) {
        const bool transportActive = ps.isPlaying || ps.isPaused;
        const double curSec = ps.ReferencePositionSec();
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
        bool followPlayback = false;
        if (ps.isPlaying && !manualScrollCooldown) {
            std::lock_guard<std::mutex> lock(g_vh.mutex);
            followPlayback = g_vh.prefs.followPlayback;
        }
        if (followPlayback &&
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

        if (needPlayheadRedraw || scrolled) {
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

    g_vh.layoutEvtToken = EventBus::Subscribe("midi_editor.layout_changed", [](const EventPayload&) { QueueScoreSync(); });
    g_vh.editorEvtToken = EventBus::Subscribe("midi_editor.changed", [](const EventPayload&) { QueueScoreSync(); });
    g_vh.positionEvtToken = EventBus::Subscribe("project.position_changed", [](const EventPayload&) { UpdateScorePlayhead(); });
    g_vh.projectEvtToken = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
        if (ev.GetBool("project_switched")) {
            QueueScoreSync();
        } else if (g_vh.canvasVisible && !g_vh.rebuildTask) {
            g_vh.rebuildTask = ReaperBridge::ScheduleUiTask(120, [] {
                g_vh.rebuildTask = 0;
                if (g_vh.canvasVisible) SyncVerticalScoreOverlayTick();
            });
        }
    });
    g_vh.takesEvtToken = EventBus::Subscribe("midi_editor.takes_changed", [](const EventPayload& ev) {
        if (ev.GetBool("visible_changed", true)) QueueScoreSync();
    });
    g_vh.harmEvtToken = EventBus::Subscribe("harmony.timeline_changed", [](const EventPayload&) {
        if (g_vh.canvasVisible && g_vh.liveDoc.fromSourceFile) {
            g_vh.harmonyEditedSinceSourceLoad = true;
        }
        NativeNotationVerticalHook::RequestRebuild();
    });
    g_vh.harmScaleEvtToken = EventBus::Subscribe("harmony.scale_changed", [](const EventPayload&) {
        NativeNotationVerticalHook::RequestRebuild();
    });
    g_vh.artEvtToken = EventBus::Subscribe("articulation.changed", [](const EventPayload&) {
        NativeNotationVerticalHook::RequestRebuild();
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
    QueueScoreSync();
}

void NativeNotationVerticalHook::Shutdown(bool isProcessTerminating) {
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
        if (g_vh.prefsSaveTask) {
            ReaperBridge::RemoveTimerCallback(g_vh.prefsSaveTask);
            g_vh.prefsSaveTask = 0;
            SavePrefsToStore(g_vh.prefs);
        }
    }
    ReaperBridge::RemoveTimerCallback(g_vh.syncTask);
    ReaperBridge::RemoveTimerCallback(g_vh.guardTask);
    ReaperBridge::RemoveTimerCallback(g_vh.rebuildTask);
    g_vh.syncTask = g_vh.guardTask = g_vh.rebuildTask = 0;
    EventBus::Unsubscribe(g_vh.layoutEvtToken);
    EventBus::Unsubscribe(g_vh.editorEvtToken);
    EventBus::Unsubscribe(g_vh.projectEvtToken);
    EventBus::Unsubscribe(g_vh.positionEvtToken);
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
        ReaperBridge::RemoveTimerCallback(g_vh.prefsSaveTask);
        g_vh.prefsSaveTask = 0;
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
    if (g_vh.canvasVisible) QueueScoreSync();
}

void NativeNotationVerticalHook::SyncNow() {
    SyncVerticalScoreOverlayTick();
}

void NativeNotationVerticalHook::SetImportCallback(std::function<void()> cb) {
    g_vh.onImportCb = std::move(cb);
}

void NativeNotationVerticalHook::NotifyScoreImported(const std::wstring& sourcePath) {
    if (!IsDirectScoreFilePath(sourcePath)) return;
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    g_vh.sourceLinkExplicitlyCleared = false;
    g_vh.harmonyEditedSinceSourceLoad = false;
    g_vh.activeSourcePath = sourcePath;
    ReaperBridge::SetProjectExt("score_sync_source_path", ReaperBridge::WideToUtf8(sourcePath), proj);
    ReaperBridge::SetProjectExt("score_sync_source_mode", "file", proj);
    SaveLocalProjectScoreLink(GetProjectFilePathW(proj), sourcePath);
    LoadCachedSourceScore(sourcePath);
    g_vh.forceRebuild = true;
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        RebuildLiveScoreIfNeeded(true);
    }
}

void NativeNotationVerticalHook::LinkSourceScoreFile(const std::wstring& sourcePath) {
    NotifyScoreImported(sourcePath);
}

void NativeNotationVerticalHook::PickAndLinkSourceScoreFile() {
    std::wstring initDir;
    if (!g_vh.activeSourcePath.empty()) {
        const size_t slash = g_vh.activeSourcePath.find_last_of(L"\\/");
        if (slash != std::wstring::npos) initDir = g_vh.activeSourcePath.substr(0, slash);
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
        L"MuseScore / MusicXML (*.mscz; *.mscx; *.musicxml; *.xml; *.mxl)\0*.mscz;*.mscx;*.musicxml;*.xml;*.mxl\0"
        L"MuseScore (*.mscz; *.mscx)\0*.mscz;*.mscx\0"
        L"MusicXML (*.musicxml; *.xml; *.mxl)\0*.musicxml;*.xml;*.mxl\0"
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

void NativeNotationVerticalHook::ClearSourceScoreLink() {
    ReaProject* proj = EnumProjects ? EnumProjects(-1, nullptr, 0) : nullptr;
    g_vh.sourceLinkExplicitlyCleared = true;
    g_vh.activeSourcePath.clear();
    ReaperBridge::SetProjectExt("score_sync_source_mode", "reaper_midi", proj);
    ReaperBridge::SetProjectExt("score_sync_source_path", "", proj);
    SaveLocalProjectScoreLink(GetProjectFilePathW(proj), L"");
    g_vh.forceRebuild = true;
    if (g_vh.canvasHwnd && g_vh.canvasVisible) {
        RebuildLiveScoreIfNeeded(true);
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
