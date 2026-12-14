#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace rmf::theory {

struct ScaleDef {
    const char* id;
    const char* nameEn;
    const char* nameZh;
    uint16_t mask; // bit 0 = tonic, bit 11 = major 7th
};

enum class DegreeStyle : int {
    Off = 0,
    Numbers = 1,   // 1, 2, 3, 4, 5, 6, 7
    Roman = 2,     // I, II, III, IV, V, VI, VII
    Solfege = 3,   // Do, Re, Mi, Fa, Sol, La, Ti
};

struct ChordSpec {
    int root = 0;                 // 0..11
    std::string quality = "maj";  // maj, m, 7, maj7, m7, m9, maj9, 9, 13, dim, dim7, m7b5, sus2, sus4, 7sus4, add9, aug, 6, m6, 7b9, 7#5, maj7#11, 5
    int bass = -1;                // -1 = root position, 0..11 = slash bass
    std::string suggestedScaleId = "major";
    std::string rawSymbol;        // 若由符号解析而来，保留整洁展示名（如 Cmaj7#11, Bb7b9）

    std::string FormatLabel(bool preferFlats = false) const;
    std::string Serialize() const;
    static bool Deserialize(const std::string& text, ChordSpec& out);
};

struct ParsedChord {
    int root = 0;
    int bass = -1;
    std::string quality = "maj"; // maj, min, dim, aug, sus2, sus4, 5th
    bool isMinor = false;
    bool isDom7 = false;
    uint16_t mask = 0x0091;      // 12-bit pitch class set (bit 0 = C)
    std::string clean = "C";
    std::vector<int> intervals;
};

struct ChordQualityDef {
    const char* id;
    const char* suffix;
    const char* displayName;
    const char* defaultScaleId;
    std::vector<int> intervals;
};

struct DiatonicChordOption {
    std::string roman;
    ChordSpec chord;
    uint32_t rgbColor;
};

// 华萃康《色彩和声》纯五跨度与极坐标量化结果
struct ChordColorAnalysis {
    ParsedChord parsed;
    int fifthSpan = 0;       // 纯五度最小覆盖跨度 S5 (0..11)
    int lowPolePc = 0;       // 下极点音
    int highPolePc = 0;      // 上极点音
    int tension = 18;        // 空间张力 T (6..98)
    int consonance = 82;     // 静态谐和度 r = 100 - T
    int temperature = 24;    // 色彩温度 W (-100 冷/幽邃 ~ +100 暖/明朗)
    double fifthBias = 0.0;  // 相对参考主调的五度偏置 (-6..+6)
    int polarAngleDeg = 0;   // 五度极角 θ (0..359)
    int colorTier = 0;       // 6 档色标 (0深翠绿 1亮草绿 2暖金黄 3琥珀橙 4珊瑚红 5清冷青蓝)
    std::string moodZh;      // 高张 / 炽暖 / 温润 / 中性 / 清冷 / 深邃
};

struct ChordTransitionInfo {
    ChordColorAnalysis from;
    ChordColorAnalysis to;
    int deltaTension = 0;
    int deltaTemp = 0;
    int commonCount = 0;
    uint16_t commonMask = 0;
    int voiceLeading = 0;
    int fifthJump = 0;
    int spatialDist = 0;
};

struct InferredScaleCandidate {
    int root = 0;
    int scaleIndex = 0;
    std::string scaleId = "major";
    int coverage = 100;
    int missing = 0;
    int score = 0;
    std::string label;
};

struct ProgressionSlot {
    std::string chord;
    std::string formula;
    std::string role;
    int tier = 0;
    double score = 0.0;
    int root = 0;
    std::string suf;
    uint16_t mask = 0;
    int deltaTemp = 0;
    int deltaTension = 0;
};

struct ProximityNode {
    std::string chord;
    int tier = 0; // 0..5
};

struct CofWheelData {
    std::array<std::string, 12> majChords;
    std::array<std::string, 12> minChords;
    std::array<std::string, 7> diaChords;
    std::array<std::string, 7> diaDegrees;
    std::string title;
    std::string hubText;
};

const std::vector<ScaleDef>& AllScales();
const ScaleDef* FindScaleById(const std::string& id);
int FindScaleIndexById(const std::string& id);

const std::vector<ChordQualityDef>& AllChordQualities();
const ChordQualityDef* FindChordQuality(const std::string& id);

const char* PitchClassName(int pc, bool preferFlats = false) noexcept;
const char* MusicalNoteName(int pc, bool preferFlats = false) noexcept;
bool PreferFlatsForKey(int rootPc, bool isMinor) noexcept;
std::string MidiNoteName(int pitch, bool preferFlats = false);
std::string MaskToNoteList(uint16_t mask, bool preferFlats = false);

// 6 档色标 RGB（严格对齐 StudioOneModFramework chord_selector.xml）
uint32_t TierBadgeRgb(int tier) noexcept;
uint32_t TierAccentRgb(int tier) noexcept;

bool IsPitchInScale(int pitch, int root, uint16_t scaleMask) noexcept;
int NearestScalePitch(int pitch, int root, uint16_t scaleMask) noexcept;
std::string FormatScaleDegree(int pitch, int root, uint16_t scaleMask, DegreeStyle style);

bool ParseChordSymbol(const std::string& rawText, ParsedChord& out);
ChordSpec ChordSpecFromSymbol(const std::string& symbol);

ChordColorAnalysis AnalyzeChordColor(const std::string& chordText, int refRoot, bool refMinor);
ChordColorAnalysis AnalyzeChordColor(const ParsedChord& parsed, int refRoot, bool refMinor);
ChordTransitionInfo AnalyzeChordTransition(const ParsedChord& from, const ParsedChord& to, int refRoot, bool refMinor);

std::vector<InferredScaleCandidate> InferBestScales(const ParsedChord& curr, const ParsedChord* prev);

// 5 标签工作台数据生成器
std::vector<ProgressionSlot> BuildProgressionListSlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int listMode, int complexity);
std::vector<ProgressionSlot> BuildColorTrajectorySlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int colorMode, int complexity, int maxCount = 12);
std::vector<ProximityNode> BuildProximityArcSlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int complexity, int proxMode);
CofWheelData BuildCofWheel(int cofCenterIndex, int voicingMode, bool isMinor);

std::vector<DiatonicChordOption> BuildDiatonicChords(int keyRoot, const std::string& scaleId, bool useSevenths);
std::vector<int> BuildChordMidiNotes(const ChordSpec& chord, int baseOctave = 4);
bool DetectChordFromPitches(const std::vector<int>& pitches, ChordSpec& out);
uint32_t FunctionalChordColor(int chordRoot, const std::string& quality, int keyRoot);

} // namespace rmf::theory
