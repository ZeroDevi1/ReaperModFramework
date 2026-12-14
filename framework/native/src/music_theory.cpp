#include "rmf/music_theory.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace rmf::theory {
namespace {

constexpr const char* kSharpNames[12] = {
    "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"
};
constexpr const char* kFlatNames[12] = {
    "C", "Db", "D", "Eb", "E", "F", "Gb", "G", "Ab", "A", "Bb", "B"
};
constexpr const char* kMusicalNames[12] = {
    "C", "Db", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"
};

// 五度圈标准顺时针顺序（0=C, 1=G, 2=D, ..., 11=F）
constexpr int kCofOrder[12] = {0, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10, 5};
constexpr int kPcToCofIndex[12] = {0, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10, 5};
constexpr const char* kCofMajNames[12] = {"C", "G", "D", "A", "E", "B", "F#", "Db", "Ab", "Eb", "Bb", "F"};
constexpr const char* kCofMinNames[12] = {"Am", "Em", "Bm", "F#m", "C#m", "G#m", "Ebm", "Bbm", "Fm", "Cm", "Gm", "Dm"};

int Mod12(int x) noexcept {
    int r = x % 12;
    return (r < 0) ? (r + 12) : r;
}

int Popcount12(uint16_t mask) noexcept {
    int n = 0;
    uint16_t m = static_cast<uint16_t>(mask & 0x0FFFu);
    while (m) {
        n += (m & 1u);
        m >>= 1;
    }
    return n;
}

uint16_t IntervalsToMask(int rootPc, const std::vector<int>& intervals) noexcept {
    uint16_t mask = 0;
    for (int iv : intervals) {
        mask |= static_cast<uint16_t>(1u << Mod12(rootPc + iv));
    }
    return mask;
}

int SignedFifthDelta(int fromPc, int toPc) noexcept {
    int d = Mod12(kPcToCofIndex[Mod12(toPc)] - kPcToCofIndex[Mod12(fromPc)]);
    return (d > 6) ? (d - 12) : d;
}

int VoiceLeadingDistance(uint16_t maskA, uint16_t maskB) noexcept {
    int notesA[12], notesB[12];
    int nA = 0, nB = 0;
    for (int i = 0; i < 12; ++i) {
        if (maskA & (1u << i)) notesA[nA++] = i;
        if (maskB & (1u << i)) notesB[nB++] = i;
    }
    if (nA == 0 || nB == 0) return 12;
    int total = 0;
    for (int a = 0; a < nA; ++a) {
        int best = 6;
        for (int b = 0; b < nB; ++b) {
            int d = std::abs(notesA[a] - notesB[b]);
            if (d > 6) d = 12 - d;
            if (d < best) best = d;
        }
        total += best;
    }
    return total;
}

struct FifthSpanResult {
    int span = 0;
    int lowPc = 0;
    int highPc = 0;
};

FifthSpanResult ComputeFifthSpan(uint16_t mask) {
    std::vector<int> pts;
    bool seen[12] = {};
    for (int pc = 0; pc < 12; ++pc) {
        if (mask & (1u << pc)) {
            int pos = kPcToCofIndex[pc];
            if (!seen[pos]) {
                seen[pos] = true;
                pts.push_back(pos);
            }
        }
    }
    if (pts.empty()) return {};
    std::sort(pts.begin(), pts.end());
    if (pts.size() == 1) {
        int p0 = kCofOrder[pts[0]];
        return {0, p0, p0};
    }
    int maxGap = -1;
    size_t maxGapIdx = 0;
    for (size_t i = 0; i < pts.size(); ++i) {
        int nextPos = (i + 1 < pts.size()) ? pts[i + 1] : (pts[0] + 12);
        int gap = nextPos - pts[i];
        if (gap > maxGap) {
            maxGap = gap;
            maxGapIdx = i;
        }
    }
    int span = 12 - maxGap;
    int lowIdx = pts[(maxGapIdx + 1) % pts.size()];
    int highIdx = pts[maxGapIdx];
    return {span, kCofOrder[lowIdx], kCofOrder[highIdx]};
}

std::string ToLowerStr(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

std::string BuildChordName(int rootPc, int offset, const char* suf, bool useFlat, int bassOffset = -1) {
    std::string name = std::string(PitchClassName(rootPc + offset, useFlat)) + (suf ? suf : "");
    if (bassOffset >= 0) {
        name += "/";
        name += PitchClassName(rootPc + bassOffset, useFlat);
    }
    return name;
}

int ClassifyHarmonicTier(const std::string& chordText, int refRoot, bool refMinor, int listIndex, int totalCount) {
    ParsedChord parsed;
    if (!ParseChordSymbol(chordText, parsed)) return 2;
    ChordColorAnalysis col = AnalyzeChordColor(parsed, refRoot, refMinor);
    const uint16_t scaleMask = refMinor ? 0x05ADu : 0x0AB5u;
    uint16_t rotMask = 0;
    for (int i = 0; i < 12; ++i) {
        if (scaleMask & (1u << i)) rotMask |= static_cast<uint16_t>(1u << Mod12(refRoot + i));
    }
    const int outNotes = Popcount12(static_cast<uint16_t>(parsed.mask & (~rotMask & 0x0FFFu)));
    if (outNotes == 0) {
        if (listIndex < 4 || col.tension <= 24) return 0;
        if (col.tension <= 46) return 1;
        return 2;
    }
    if (col.tension >= 72 || outNotes >= 2) {
        return (col.temperature <= -28 && col.tension < 78) ? 5 : 4;
    }
    if (col.temperature <= -18) return 5;
    if (listIndex >= (totalCount * 72) / 100) return 4;
    return 3;
}

} // namespace

const std::vector<ScaleDef>& AllScales() {
    static const std::vector<ScaleDef> kScales = {
        {"major", "Major", "大调 (Major)", 0x0AB5},
        {"minor", "Natural Minor", "自然小调 (Aeolian)", 0x05AD},
        {"harmonic_minor", "Harmonic Minor", "和声小调", 0x09AD},
        {"melodic_minor", "Melodic Minor", "旋律小调", 0x0AAD},
        {"dorian", "Dorian", "多利亚 (Dorian)", 0x06AD},
        {"phrygian", "Phrygian", "弗里吉亚 (Phrygian)", 0x05AB},
        {"lydian", "Lydian", "利底亚 (Lydian)", 0x0AD5},
        {"mixolydian", "Mixolydian", "混合利底亚 (Mixolydian)", 0x06B5},
        {"locrian", "Locrian", "洛克里亚 (Locrian)", 0x056B},
        {"pentatonic_major", "Major Pentatonic", "大调五声", 0x0295},
        {"pentatonic_minor", "Minor Pentatonic", "小调五声", 0x04A9},
        {"blues", "Blues", "布鲁斯 (Blues)", 0x04E9},
        {"whole_tone", "Whole Tone", "全音阶", 0x0555},
        {"diminished_wh", "Diminished (W-H)", "减音阶 (全-半)", 0x0B6D},
        {"diminished_hw", "Diminished (H-W)", "减音阶 (半-全)", 0x06DB},
        {"phrygian_dom", "Phrygian Dominant", "弗里吉亚属音阶", 0x05B3},
    };
    return kScales;
}

const ScaleDef* FindScaleById(const std::string& id) {
    for (const auto& s : AllScales()) {
        if (id == s.id) return &s;
    }
    return &AllScales()[0];
}

int FindScaleIndexById(const std::string& id) {
    const auto& scales = AllScales();
    for (size_t i = 0; i < scales.size(); ++i) {
        if (id == scales[i].id) return static_cast<int>(i);
    }
    return 0;
}

const std::vector<ChordQualityDef>& AllChordQualities() {
    static const std::vector<ChordQualityDef> kQualities = {
        {"maj", "", "Major", "major", {0, 4, 7}},
        {"m", "m", "Minor", "minor", {0, 3, 7}},
        {"7", "7", "Dominant 7", "mixolydian", {0, 4, 7, 10}},
        {"maj7", "maj7", "Major 7", "major", {0, 4, 7, 11}},
        {"m7", "m7", "Minor 7", "dorian", {0, 3, 7, 10}},
        {"m9", "m9", "Minor 9", "dorian", {0, 3, 7, 10, 14}},
        {"maj9", "maj9", "Major 9", "lydian", {0, 4, 7, 11, 14}},
        {"9", "9", "Dominant 9", "mixolydian", {0, 4, 7, 10, 14}},
        {"13", "13", "Dominant 13", "mixolydian", {0, 4, 7, 10, 14, 21}},
        {"maj7#11", "maj7#11", "Lydian Maj7", "lydian", {0, 4, 7, 11, 18}},
        {"m7b5", "m7b5", "Half-Dim 7", "locrian", {0, 3, 6, 10}},
        {"dim", "dim", "Diminished", "diminished_hw", {0, 3, 6}},
        {"dim7", "dim7", "Diminished 7", "diminished_hw", {0, 3, 6, 9}},
        {"sus2", "sus2", "Sus2", "major", {0, 2, 7}},
        {"sus4", "sus4", "Sus4", "mixolydian", {0, 5, 7}},
        {"7sus4", "7sus4", "7sus4", "mixolydian", {0, 5, 7, 10}},
        {"add9", "add9", "Add9", "major", {0, 4, 7, 14}},
        {"6", "6", "Major 6", "major", {0, 4, 7, 9}},
        {"m6", "m6", "Minor 6", "melodic_minor", {0, 3, 7, 9}},
        {"aug", "aug", "Augmented", "whole_tone", {0, 4, 8}},
        {"7b9", "7b9", "Dom 7b9", "phrygian_dom", {0, 4, 7, 10, 13}},
        {"7#5", "7#5", "Dom 7#5", "whole_tone", {0, 4, 8, 10}},
    };
    return kQualities;
}

const ChordQualityDef* FindChordQuality(const std::string& id) {
    for (const auto& q : AllChordQualities()) {
        if (id == q.id) return &q;
    }
    return &AllChordQualities()[0];
}

const char* PitchClassName(int pc, bool preferFlats) noexcept {
    const int idx = Mod12(pc);
    return preferFlats ? kFlatNames[idx] : kSharpNames[idx];
}

const char* MusicalNoteName(int pc, bool preferFlats) noexcept {
    const int idx = Mod12(pc);
    return preferFlats ? kFlatNames[idx] : kMusicalNames[idx];
}

bool PreferFlatsForKey(int rootPc, bool isMinor) noexcept {
    const int r = Mod12(rootPc);
    if (isMinor) {
        return (r == 2 || r == 7 || r == 0 || r == 5 || r == 10 || r == 3 || r == 8);
    }
    return (r == 5 || r == 10 || r == 3 || r == 8 || r == 1 || r == 6);
}

std::string MidiNoteName(int pitch, bool preferFlats) {
    const int oct = (pitch / 12) - 1;
    return std::string(PitchClassName(pitch, preferFlats)) + std::to_string(oct);
}

std::string MaskToNoteList(uint16_t mask, bool preferFlats) {
    std::string out;
    for (int i = 0; i < 12; ++i) {
        if (mask & (1u << i)) {
            if (!out.empty()) out += ", ";
            out += preferFlats ? kFlatNames[i] : kMusicalNames[i];
        }
    }
    return out;
}

uint32_t TierBadgeRgb(int tier) noexcept {
    static constexpr uint32_t kBadges[6] = {
        0x3C8B4F, 0x67A344, 0xB59C34, 0xC67A30, 0xC45454, 0x3E7BB8
    };
    return kBadges[std::clamp(tier, 0, 5)];
}

uint32_t TierAccentRgb(int tier) noexcept {
    static constexpr uint32_t kAccents[6] = {
        0x4CC868, 0x88D154, 0xE2C64A, 0xEC963E, 0xEA5E5E, 0x56A6F2
    };
    return kAccents[std::clamp(tier, 0, 5)];
}

bool IsPitchInScale(int pitch, int root, uint16_t scaleMask) noexcept {
    const int iv = Mod12(pitch - root);
    return ((scaleMask >> iv) & 1u) != 0;
}

int NearestScalePitch(int pitch, int root, uint16_t scaleMask) noexcept {
    if (IsPitchInScale(pitch, root, scaleMask)) return pitch;
    for (int d = 1; d <= 6; ++d) {
        if (pitch - d >= 0 && IsPitchInScale(pitch - d, root, scaleMask)) return pitch - d;
        if (pitch + d <= 127 && IsPitchInScale(pitch + d, root, scaleMask)) return pitch + d;
    }
    return pitch;
}

std::string FormatScaleDegree(int pitch, int root, uint16_t scaleMask, DegreeStyle style) {
    if (style == DegreeStyle::Off) return {};
    const int iv = Mod12(pitch - root);
    if (((scaleMask >> iv) & 1u) == 0) return {};

    static constexpr const char* kNumLabels[12] = {
        "1", "b2", "2", "b3", "3", "4", "#4", "5", "b6", "6", "b7", "7"
    };
    static constexpr const char* kRomanLabels[12] = {
        "I", "bII", "II", "bIII", "III", "IV", "#IV", "V", "bVI", "VI", "bVII", "VII"
    };
    static constexpr const char* kSolfegeLabels[12] = {
        "Do", "Ra", "Re", "Me", "Mi", "Fa", "Fi", "Sol", "Le", "La", "Te", "Ti"
    };

    switch (style) {
    case DegreeStyle::Numbers: return kNumLabels[iv];
    case DegreeStyle::Roman: return kRomanLabels[iv];
    case DegreeStyle::Solfege: return kSolfegeLabels[iv];
    default: return {};
    }
}

bool ParseChordSymbol(const std::string& rawText, ParsedChord& out) {
    std::string clean = rawText;
    while (!clean.empty() && std::isspace(static_cast<unsigned char>(clean.front()))) clean.erase(clean.begin());
    while (!clean.empty() && std::isspace(static_cast<unsigned char>(clean.back()))) clean.pop_back();
    if (clean.empty() || clean == "X" || clean == "-" || clean == "N.C.") return false;

    auto letterToPc = [](char c) -> int {
        switch (std::toupper(static_cast<unsigned char>(c))) {
        case 'C': return 0;
        case 'D': return 2;
        case 'E': return 4;
        case 'F': return 5;
        case 'G': return 7;
        case 'A': return 9;
        case 'B': return 11;
        default: return -1;
        }
    };

    int pc = letterToPc(clean[0]);
    if (pc < 0) return false;
    size_t idx = 1;
    if (idx < clean.size()) {
        if (clean[idx] == '#') { pc = Mod12(pc + 1); ++idx; }
        else if (clean[idx] == 'b') { pc = Mod12(pc - 1); ++idx; }
    }

    std::string rest = clean.substr(idx);
    int bassPc = -1;
    size_t slash = rest.find('/');
    if (slash != std::string::npos) {
        std::string bStr = rest.substr(slash + 1);
        rest = rest.substr(0, slash);
        if (!bStr.empty()) {
            int bp = letterToPc(bStr[0]);
            if (bp >= 0) {
                bassPc = bp;
                if (bStr.size() > 1) {
                    if (bStr[1] == '#') bassPc = Mod12(bassPc + 1);
                    else if (bStr[1] == 'b') bassPc = Mod12(bassPc - 1);
                }
            }
        }
    }

    const std::string lower = ToLowerStr(rest);
    std::string quality = "maj";
    std::vector<int> iv = {0, 4, 7};

    if (lower == "5") {
        quality = "5th";
        iv = {0, 7};
    } else if (lower.rfind("dim", 0) == 0) {
        quality = "dim";
        iv = (lower.find('7') != std::string::npos) ? std::vector<int>{0, 3, 6, 9} : std::vector<int>{0, 3, 6};
    } else if (lower.rfind("aug", 0) == 0 || lower.rfind("+", 0) == 0) {
        quality = "aug";
        iv = {0, 4, 8};
    } else if (lower.find("sus2") != std::string::npos) {
        quality = "sus2";
        iv = {0, 2, 7};
    } else if (lower.find("sus4") != std::string::npos || lower.find("sus") != std::string::npos) {
        quality = "sus4";
        iv = {0, 5, 7};
    } else if (lower.rfind("maj", 0) == 0) {
        quality = "maj";
        iv = {0, 4, 7};
    } else if (lower.rfind("min", 0) == 0 || (!rest.empty() && rest[0] == 'm')) {
        quality = "min";
        iv = (lower.find("b5") != std::string::npos) ? std::vector<int>{0, 3, 6} : std::vector<int>{0, 3, 7};
    }

    if (lower.find("#5") != std::string::npos && quality == "maj") {
        iv = {0, 4, 8};
    }
    if (lower.find("maj7") != std::string::npos || lower.find("j7") != std::string::npos || lower.find("maj9") != std::string::npos) {
        iv.push_back(11);
    } else if ((lower.find('7') != std::string::npos || lower.find("13") != std::string::npos ||
                (lower.find('9') != std::string::npos && lower.find("add9") == std::string::npos)) &&
               quality != "dim") {
        iv.push_back(10);
    }
    if (lower.find('6') != std::string::npos) iv.push_back(9);
    if (lower.find("b9") != std::string::npos) iv.push_back(13);
    else if (lower.find("#9") != std::string::npos) iv.push_back(15);
    else if (lower.find('9') != std::string::npos || lower.find("add2") != std::string::npos) iv.push_back(14);
    if (lower.find("#11") != std::string::npos) iv.push_back(18);
    else if (lower.find("11") != std::string::npos) iv.push_back(17);
    if (lower.find("b13") != std::string::npos) iv.push_back(20);
    else if (lower.find("13") != std::string::npos) iv.push_back(21);

    uint16_t mask = IntervalsToMask(pc, iv);
    if (bassPc >= 0) mask |= static_cast<uint16_t>(1u << bassPc);

    out.root = pc;
    out.bass = bassPc;
    out.quality = quality;
    out.isMinor = (quality == "min" || quality == "dim");
    out.isDom7 = (quality == "maj" &&
                  (lower.find('7') != std::string::npos || lower.find('9') != std::string::npos || lower.find("13") != std::string::npos) &&
                  lower.find("maj") == std::string::npos && lower.find("add9") == std::string::npos);
    out.mask = mask;
    out.clean = clean;
    out.intervals = std::move(iv);
    return true;
}

ChordSpec ChordSpecFromSymbol(const std::string& symbol) {
    ParsedChord parsed;
    ChordSpec spec;
    if (!ParseChordSymbol(symbol, parsed)) {
        spec.rawSymbol = "C";
        return spec;
    }
    spec.root = parsed.root;
    spec.bass = parsed.bass;
    spec.rawSymbol = parsed.clean;

    // 匹配最佳 quality ID
    const std::string lower = ToLowerStr(parsed.clean);
    if (lower.find("maj7#11") != std::string::npos) spec.quality = "maj7#11";
    else if (lower.find("7sus4") != std::string::npos) spec.quality = "7sus4";
    else if (lower.find("m7b5") != std::string::npos) spec.quality = "m7b5";
    else if (lower.find("dim7") != std::string::npos) spec.quality = "dim7";
    else if (lower.find("dim") != std::string::npos) spec.quality = "dim";
    else if (lower.find("7b9") != std::string::npos) spec.quality = "7b9";
    else if (lower.find("7#5") != std::string::npos) spec.quality = "7#5";
    else if (lower.find("maj9") != std::string::npos) spec.quality = "maj9";
    else if (lower.find("maj7") != std::string::npos) spec.quality = "maj7";
    else if (lower.find("add9") != std::string::npos) spec.quality = "add9";
    else if (lower.find("sus2") != std::string::npos) spec.quality = "sus2";
    else if (lower.find("sus4") != std::string::npos || lower.find("sus") != std::string::npos) spec.quality = "sus4";
    else if (lower.find("aug") != std::string::npos || lower.find('+') != std::string::npos) spec.quality = "aug";
    else if (parsed.isMinor && lower.find("9") != std::string::npos) spec.quality = "m9";
    else if (parsed.isMinor && lower.find("7") != std::string::npos) spec.quality = "m7";
    else if (parsed.isMinor && lower.find("6") != std::string::npos) spec.quality = "m6";
    else if (parsed.isMinor) spec.quality = "m";
    else if (lower.find("13") != std::string::npos) spec.quality = "13";
    else if (lower.find("9") != std::string::npos) spec.quality = "9";
    else if (lower.find("7") != std::string::npos) spec.quality = "7";
    else if (lower.find("6") != std::string::npos) spec.quality = "6";
    else spec.quality = "maj";

    const auto* qd = FindChordQuality(spec.quality);
    spec.suggestedScaleId = qd ? qd->defaultScaleId : "major";
    return spec;
}

ChordColorAnalysis AnalyzeChordColor(const std::string& chordText, int refRoot, bool refMinor) {
    ParsedChord p;
    if (!ParseChordSymbol(chordText, p)) {
        ParseChordSymbol("C", p);
    }
    return AnalyzeChordColor(p, refRoot, refMinor);
}

ChordColorAnalysis AnalyzeChordColor(const ParsedChord& parsed, int refRoot, bool refMinor) {
    const int root = Mod12(parsed.root);
    const int refR = Mod12(refRoot);
    const uint16_t mask = static_cast<uint16_t>(parsed.mask & 0x0FFFu);

    std::vector<int> pcs;
    for (int p = 0; p < 12; ++p) {
        if (mask & (1u << p)) pcs.push_back(p);
    }

    const auto fs = ComputeFifthSpan(mask);

    bool hasTritone = false;
    double icScore = 0.0;
    for (size_t i = 0; i < pcs.size(); ++i) {
        for (size_t j = i + 1; j < pcs.size(); ++j) {
            int d = std::abs(pcs[i] - pcs[j]);
            if (d > 6) d = 12 - d;
            if (d == 6) { hasTritone = true; icScore += 24.0; }
            else if (d == 1) icScore += 11.0;
            else if (d == 2) icScore += 7.0;
            else if (d == 3) icScore += 3.0;
            else if (d == 4) icScore += 2.0;
        }
    }
    if (hasTritone) {
        for (size_t a = 0; a < pcs.size(); ++a) {
            for (size_t b = a + 1; b < pcs.size(); ++b) {
                int d2 = std::abs(pcs[a] - pcs[b]);
                if (d2 > 6) d2 = 12 - d2;
                if (d2 == 1) icScore += 8.0;
            }
        }
    }
    const double augBonus = (parsed.quality == "aug") ? 26.0 : 0.0;
    const double sizeAdj = (static_cast<double>(pcs.size()) - 3.0) * 2.0;
    int tension = static_cast<int>(std::lround(icScore + fs.span * 3.8 + augBonus + sizeAdj));
    tension = std::clamp(tension, 6, 98);
    const int consonance = 100 - tension;

    double sumCos = 0.0, sumSin = 0.0, sumFifth = 0.0;
    const int refCof = kPcToCofIndex[refR];
    constexpr double kTwoPi = 6.28318530717958647692;
    for (int pc : pcs) {
        sumFifth += static_cast<double>(SignedFifthDelta(refR, pc));
        double ang = (static_cast<double>(Mod12(kPcToCofIndex[pc] - refCof)) / 12.0) * kTwoPi;
        sumCos += std::cos(ang);
        sumSin += std::sin(ang);
    }
    const double avgFifth = pcs.empty() ? 0.0 : (sumFifth / static_cast<double>(pcs.size()));
    const double rootFifth = static_cast<double>(SignedFifthDelta(refR, root));
    const double fifthBias = avgFifth * 0.65 + rootFifth * 0.35;
    int polarAngleDeg = static_cast<int>(std::lround(std::atan2(sumSin, sumCos) * 180.0 / 3.14159265358979323846));
    polarAngleDeg = ((polarAngleDeg % 360) + 360) % 360;

    const std::string lower = ToLowerStr(parsed.clean);
    double structTemp = 22.0;
    if (parsed.quality == "5th" || parsed.quality == "sus2" || parsed.quality == "sus4") {
        structTemp = 4.0;
    } else if (parsed.quality == "dim") {
        structTemp = -44.0;
    } else if (parsed.quality == "aug") {
        structTemp = 12.0;
    } else if (parsed.quality == "min") {
        structTemp = (lower.find("b5") != std::string::npos) ? -42.0 : -28.0;
    } else if (parsed.isDom7) {
        structTemp = (lower.find("b9") != std::string::npos || lower.find("#9") != std::string::npos) ? 6.0 : 18.0;
    } else {
        structTemp = 24.0;
        if (lower.find("maj7") != std::string::npos || lower.find("maj9") != std::string::npos) structTemp += 6.0;
        if (lower.find("#11") != std::string::npos) structTemp += 14.0;
    }
    const double minorCenterAdj = refMinor ? 10.0 : 0.0;
    int temperature = static_cast<int>(std::lround(structTemp + fifthBias * 14.0 + minorCenterAdj));
    temperature = std::clamp(temperature, -100, 100);

    int colorTier = 2;
    if (tension >= 70) colorTier = 4;
    else if (temperature <= -22) colorTier = 5;
    else if (temperature >= 54) colorTier = 3;
    else if (tension <= 24) colorTier = 0;
    else if (tension <= 44) colorTier = 1;
    else colorTier = 2;

    std::string mood = "中性";
    if (tension >= 75) mood = "高张";
    else if (temperature >= 48) mood = "炽暖";
    else if (temperature >= 18) mood = "温润";
    else if (temperature >= -14) mood = "中性";
    else if (temperature >= -44) mood = "清冷";
    else mood = "深邃";

    ChordColorAnalysis out;
    out.parsed = parsed;
    out.fifthSpan = fs.span;
    out.lowPolePc = fs.lowPc;
    out.highPolePc = fs.highPc;
    out.tension = tension;
    out.consonance = consonance;
    out.temperature = temperature;
    out.fifthBias = fifthBias;
    out.polarAngleDeg = polarAngleDeg;
    out.colorTier = colorTier;
    out.moodZh = mood;
    return out;
}

ChordTransitionInfo AnalyzeChordTransition(const ParsedChord& from, const ParsedChord& to, int refRoot, bool refMinor) {
    ChordTransitionInfo info;
    info.from = AnalyzeChordColor(from, refRoot, refMinor);
    info.to = AnalyzeChordColor(to, refRoot, refMinor);
    info.deltaTension = info.to.tension - info.from.tension;
    info.deltaTemp = info.to.temperature - info.from.temperature;
    info.commonMask = static_cast<uint16_t>((from.mask & to.mask) & 0x0FFFu);
    info.commonCount = Popcount12(info.commonMask);
    info.voiceLeading = VoiceLeadingDistance(from.mask, to.mask);
    info.fifthJump = std::abs(SignedFifthDelta(from.root, to.root));
    info.spatialDist = (std::max)(0, info.fifthJump * 8 + info.voiceLeading * 5 - info.commonCount * 6);
    return info;
}

std::vector<InferredScaleCandidate> InferBestScales(const ParsedChord& curr, const ParsedChord* prev) {
    const bool useContext = (prev != nullptr && prev->mask != curr.mask);
    const uint16_t unionMask = useContext
                                   ? static_cast<uint16_t>((curr.mask | prev->mask) & 0x0FFFu)
                                   : static_cast<uint16_t>(curr.mask & 0x0FFFu);
    const int totalNotes = (std::max)(1, Popcount12(unionMask));

    const auto& scales = AllScales();
    std::vector<InferredScaleCandidate> candidates;
    candidates.reserve(12 * scales.size());

    for (int r = 0; r < 12; ++r) {
        for (size_t s = 0; s < scales.size(); ++s) {
            const auto& preset = scales[s];
            uint16_t rot = 0;
            for (int bit = 0; bit < 12; ++bit) {
                if (preset.mask & (1u << bit)) {
                    rot |= static_cast<uint16_t>(1u << Mod12(r + bit));
                }
            }
            const int matched = Popcount12(static_cast<uint16_t>(unionMask & rot));
            const int missing = totalNotes - matched;
            const int scaleSize = Popcount12(preset.mask);
            const int coverage = static_cast<int>(std::lround((matched * 100.0) / totalNotes));

            int score = matched * 100 - missing * 180;
            if (scaleSize == 7) score += 26;
            else if (scaleSize == 5 || scaleSize == 6) score += 8;
            else if (scaleSize >= 8) score -= 18;

            if (s == 0) score += 22;
            else if (s == 1) score += 18;
            else if (s == 3 || s == 2) score += 12;
            else if (s >= 4 && s <= 7) score += 9;
            else if (s == 8) score += 2;
            else score -= 6;

            if (r == curr.root) score += (curr.isDom7 ? 12 : 22);
            if (useContext && r == prev->root) score += 14;
            if (r == Mod12(curr.root + 5)) score += (curr.isDom7 ? 30 : 12);
            if (useContext && r == Mod12(prev->root + 7) && r == Mod12(curr.root + 5)) score += 20;
            if (useContext && r == Mod12(prev->root + 10) && r == Mod12(curr.root + 5)) score += 20;
            if (useContext && r == Mod12(prev->root + 5)) score += 10;
            if (r == Mod12(curr.root + 7)) score += 10;

            if (r == curr.root) {
                const bool scaleHasMaj3 = (preset.mask & (1u << 4)) != 0;
                const bool scaleHasMin3 = (preset.mask & (1u << 3)) != 0;
                if (!curr.isMinor && scaleHasMaj3) score += 10;
                if (curr.isMinor && scaleHasMin3) score += 10;
            }

            const bool isMinScale = (s == 1 || s == 2 || s == 3 || s == 4 || s == 5 || s == 8);
            const bool flat = PreferFlatsForKey(r, isMinScale);
            std::string shortZh = preset.nameZh;
            size_t paren = shortZh.find(" (");
            if (paren != std::string::npos) shortZh.resize(paren);

            InferredScaleCandidate cand;
            cand.root = r;
            cand.scaleIndex = static_cast<int>(s);
            cand.scaleId = preset.id;
            cand.coverage = coverage;
            cand.missing = missing;
            cand.score = score;
            cand.label = std::string(PitchClassName(r, flat)) + " " + shortZh;
            candidates.push_back(std::move(cand));
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const auto& a, const auto& b) { return a.score > b.score; });

    std::vector<InferredScaleCandidate> out;
    for (const auto& c : candidates) {
        if (out.size() >= 3) break;
        out.push_back(c);
    }
    return out;
}

std::vector<ProgressionSlot> BuildColorTrajectorySlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int colorMode, int complexity, int maxCount) {
    const bool flat = PreferFlatsForKey(refRoot, refMinor);
    const std::vector<const char*> tpls = (complexity == 0)
        ? std::vector<const char*>{"", "m", "maj7", "m7", "7", "9", "sus4", "sus2", "add9", "6", "m7b5", "7b9", "7#5", "dim7", "aug"}
        : std::vector<const char*>{"maj7", "maj9", "maj7#11", "m7", "m9", "7", "9", "13", "7sus4", "7b9", "7#5", "m7b5", "dim7", "m6", "6", "aug"};

    std::vector<ProgressionSlot> scored;
    const std::string baseLower = ToLowerStr(refChord.clean);

    for (int r = 0; r < 12; ++r) {
        for (const char* suf : tpls) {
            const bool useF = flat || (SignedFifthDelta(refRoot, r) < 0);
            std::string name = std::string(MusicalNoteName(r, useF)) + suf;
            if (ToLowerStr(name) == baseLower) continue;

            ParsedChord cand;
            if (!ParseChordSymbol(name, cand)) continue;
            if (cand.mask == refChord.mask) continue;

            const auto tr = AnalyzeChordTransition(refChord, cand, refRoot, refMinor);
            const double dW = static_cast<double>(tr.deltaTemp);
            const double dT = static_cast<double>(tr.deltaTension);
            const double farPenalty = (tr.fifthJump > 3) ? ((tr.fifthJump - 3) * 18.0) : 0.0;
            const double smoothBonus = tr.commonCount * 18.0 - tr.voiceLeading * 5.0 - farPenalty;
            double score = 0.0;

            if (colorMode == 0) {
                score = (std::min)(dW, 70.0) * 1.45 + tr.to.temperature * 0.55 - (std::max)(0.0, tr.to.tension - 52.0) * 1.2 + smoothBonus;
                if (dW <= 2.0) score -= 45.0;
            } else if (colorMode == 1) {
                score = (std::min)(-dW, 75.0) * 1.35 + (std::min)(static_cast<double>(-tr.to.temperature), 70.0) * 0.55 - (std::max)(0.0, tr.to.tension - 58.0) * 1.1 + smoothBonus;
                if (dW >= -2.0) score -= 45.0;
            } else if (colorMode == 2) {
                const double clampedDt = std::clamp(dT, -12.0, 45.0);
                score = clampedDt * 1.15 + (std::min)(static_cast<double>(tr.to.tension), 84.0) * 0.95 + tr.to.fifthSpan * 4.0 + smoothBonus;
                if (tr.to.tension < 42) score -= 55.0;
            } else {
                const bool isStableTonic = (cand.quality == "maj" || cand.quality == "min") && !cand.isDom7;
                const double fifthResolve = (Mod12(refChord.root + 5) == cand.root)
                                                ? (isStableTonic ? 56.0 : 36.0)
                                                : ((Mod12(refChord.root + 11) == cand.root && isStableTonic) ? 30.0 : 0.0);
                const double diatonicNear = (std::abs(tr.to.fifthBias) <= 2.2) ? 16.0 : 0.0;
                score = (std::min)(-dT, 45.0) * 1.4 + tr.to.consonance * 1.1 + fifthResolve + diatonicNear + smoothBonus;
                if (tr.to.tension > 45) score -= 45.0;
            }

            const char* modeTag = (colorMode == 0) ? "↗ 明朗"
                                : (colorMode == 1) ? "↘ 深邃"
                                : (colorMode == 2) ? "↑ 增张"
                                                   : "↓ 释放";
            ProgressionSlot slot;
            slot.chord = name;
            slot.formula = refChord.clean + " → " + name + "  (" + MaskToNoteList(cand.mask, useF) + ")";
            slot.role = std::string(modeTag) + " · " + tr.to.moodZh;
            slot.tier = tr.to.colorTier;
            slot.score = score;
            slot.root = r;
            slot.suf = suf;
            slot.mask = cand.mask;
            slot.deltaTemp = tr.deltaTemp;
            slot.deltaTension = tr.deltaTension;
            scored.push_back(std::move(slot));
        }
    }

    std::sort(scored.begin(), scored.end(),
              [](const auto& a, const auto& b) { return a.score > b.score; });

    std::vector<ProgressionSlot> out;
    int rootCount[12] = {};
    std::unordered_map<std::string, int> sufCount;
    std::unordered_set<uint16_t> seenMask;
    const int maxPerRoot = (maxCount <= 12) ? 1 : 2;
    const int maxPerSuf = (maxCount <= 12) ? 2 : 4;

    for (const auto& s : scored) {
        if (static_cast<int>(out.size()) >= maxCount) break;
        if (seenMask.count(s.mask)) continue;
        if (rootCount[s.root] >= maxPerRoot) continue;
        if (sufCount[s.suf] >= maxPerSuf) continue;
        seenMask.insert(s.mask);
        ++rootCount[s.root];
        ++sufCount[s.suf];
        out.push_back(s);
    }
    if (static_cast<int>(out.size()) < maxCount) {
        const int fbMaxSuf = (maxCount <= 12) ? 3 : 6;
        for (const auto& s : scored) {
            if (static_cast<int>(out.size()) >= maxCount) break;
            if (seenMask.count(s.mask)) continue;
            if (sufCount[s.suf] >= fbMaxSuf) continue;
            seenMask.insert(s.mask);
            ++sufCount[s.suf];
            out.push_back(s);
        }
    }
    return out;
}

std::vector<ProgressionSlot> BuildProgressionListSlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int listMode, int complexity) {
    if (listMode == 3) {
        return BuildColorTrajectorySlots(refChord, refRoot, refMinor, 0, complexity, 24);
    }

    const bool flat = PreferFlatsForKey(refRoot, refMinor);
    const bool jazz = (complexity == 1);
    auto C = [&](int off, const char* suf, int bassOff = -1) {
        return BuildChordName(refRoot, off, suf, flat, bassOff);
    };
    auto F = [&](int off, const char* suf, int bassOff = -1) {
        return BuildChordName(refRoot, off, suf, true, bassOff);
    };

    std::vector<ProgressionSlot> out;
    auto push = [&](const std::string& chord, const std::string& formula, const std::string& role) {
        ProgressionSlot s;
        s.chord = chord;
        s.formula = formula;
        s.role = role;
        out.push_back(std::move(s));
    };

    if (listMode == 1) {
        // 共同音模式：按与参考和弦的共同音数量与声部平滑度排序，取前 24 项
        const std::vector<const char*> tpls = jazz
            ? std::vector<const char*>{"maj7", "m7", "7", "maj9", "m9", "9", "6", "m6", "m7b5", "7sus4"}
            : std::vector<const char*>{"", "m", "maj7", "m7", "7", "sus4", "add9", "6", "dim", "aug"};
        std::vector<ProgressionSlot> candList;
        for (int r = 0; r < 12; ++r) {
            for (const char* suf : tpls) {
                const bool useF = flat || (SignedFifthDelta(refRoot, r) < 0);
                std::string nm = std::string(MusicalNoteName(r, useF)) + suf;
                ParsedChord pc;
                if (!ParseChordSymbol(nm, pc) || pc.mask == refChord.mask) continue;
                const auto tr = AnalyzeChordTransition(refChord, pc, refRoot, refMinor);
                if (tr.commonCount < 2) continue;
                ProgressionSlot s;
                s.chord = nm;
                s.formula = "共同音 " + std::to_string(tr.commonCount) + " 个 (" + MaskToNoteList(tr.commonMask, useF) + ")";
                s.role = "声部步距 " + std::to_string(tr.voiceLeading) + " · " + tr.to.moodZh;
                s.tier = tr.to.colorTier;
                s.score = tr.commonCount * 24.0 - tr.voiceLeading * 6.0 - tr.fifthJump * 3.0;
                candList.push_back(std::move(s));
            }
        }
        std::sort(candList.begin(), candList.end(),
                  [](const auto& a, const auto& b) { return a.score > b.score; });
        if (candList.size() > 24) candList.resize(24);
        return candList;
    }

    if (listMode == 2) {
        // 流行 / 爵士常用和声进行（24 槽）
        if (!refMinor) {
            push(C(0, jazz ? "maj7" : ""), "I  主和弦锚定", "稳定主功能");
            push(C(7, jazz ? "7" : ""), "V → I  正格属解决", "强属解决");
            push(C(5, jazz ? "maj7" : ""), "IV  温暖下属展开", "下属推进");
            push(C(9, jazz ? "m7" : "m"), "vi  流行 1-5-6-4 抒情桥", "关系小主");
            push(C(2, jazz ? "m7" : "m"), "ii → V → I  经典二五一", "爵士前置");
            push(C(4, jazz ? "m7" : "m"), "iii  柔和过渡中音", "主功能替代");
            push(C(7, jazz ? "9" : "sus4"), "Vsus4 / V9  悬留蓄力", "属延留");
            push(C(0, "add9"), "Iadd9  通透现代流行主音", "现代色彩");
            push(C(5, "m"), "iv  同主音小下属借用", "伤感色彩");
            push(F(10, jazz ? "9" : ""), "bVII  摇滚/流行下属属音", "混合利底亚");
            push(F(8, jazz ? "maj7" : ""), "bVI  史诗电影感平行借用", "平行小调");
            push(C(4, "7"), "V7/vi  强推进入 vi 级", "副属和弦");
            push(C(9, "7"), "V7/ii  推向 ii-V-I 链条", "副属和弦");
            push(C(2, "7"), "V7/V  重属提亮色彩", "重属和弦");
            push(C(0, "7"), "V7/IV  蓝调/福音推向 IV", "副属下属");
            push(C(5, "maj7#11"), "IVmaj7#11  空灵利底亚悬浮", "爵士色彩");
            push(C(2, "m9"), "ii9  R&B/Neo-Soul 丝滑二步", "现代爵士");
            push(C(7, "13"), "V13  饱满高叠属十三", "现代爵士");
            push(C(11, "m7b5"), "viiø7  半减导音过渡", "导七和弦");
            push(F(1, "7"), "bII7  三全音替代属七", "三全音替代");
            push(C(3, "dim7"), "#iio7  经过减七半音上行", "半音经过");
            push(C(6, "dim7"), "#ivo7  经过减七推向 V", "半音经过");
            push(C(7, "7b9"), "V7b9  强烈戏剧属张力", "高张变化属");
            push(C(7, "7#5"), "V7#5  增属扩张解决", "增属和弦");
        } else {
            push(C(0, jazz ? "m7" : "m"), "i  小调主和弦", "稳定小主");
            push(C(5, jazz ? "m7" : "m"), "iv  深邃小下属", "小调下属");
            push(C(7, jazz ? "7" : ""), "V(7)  和声小调强属解决", "强属解决");
            push(C(8, jazz ? "maj7" : ""), "bVI  大调色彩展开", "抒情对比");
            push(C(10, jazz ? "9" : ""), "bVII  自然小调推进", "史诗推进");
            push(C(3, jazz ? "maj7" : ""), "bIII  关系大调明亮转折", "关系大主");
            push(C(2, "m7b5"), "iiø7 → V7 → i  小调二五一", "小调前置");
            push(C(7, "7b9"), "V7b9 → i  极强小调属张力", "高张解决");
            push(C(5, jazz ? "9" : ""), "IV  多利亚明朗借用", "Dorian 借用");
            push(C(7, "m7"), "v7  柔和自然小属", "柔和过渡");
            push(C(0, "m9"), "i9  氛围小调主音", "现代小主");
            push(C(0, "m6"), "im6  电影黑色悬疑色彩", "旋律小调");
            push(F(1, jazz ? "maj7" : ""), "bII  拿波里弗里吉亚色彩", "拿波里和弦");
            push(C(11, "dim7"), "viio7  和声小调导减七", "导减七");
            push(C(0, "7"), "V7/iv  副属推入 iv", "副属和弦");
            push(C(10, "7"), "V7/bIII  副属推入关系大调", "副属和弦");
            push(C(3, "7"), "V7/bVI  副属推入 bVI", "副属和弦");
            push(C(2, "7"), "V7/V  重属推入属和弦", "重属和弦");
            push(C(0, ""), "I  皮卡第大三终止", "皮卡第明亮");
            push(C(7, "7sus4"), "V7sus4  悬留属准备", "属延留");
            push(C(7, "7#5"), "V7#5  增属扩张解决", "变化属");
            push(F(1, "7"), "bII7  三全音替代解决到 i", "三全音替代");
            push(C(9, "m7b5"), "viø7  多利亚半减过渡", "旋律小调");
            push(C(5, "m9"), "iv9  细腻 R&B 小下属", "现代爵士");
        }
    } else {
        // 终止式 / 经典和声进行列表（24 槽，对齐 Cubase 风格终止反推）
        if (!refMinor) {
            push(C(7, jazz ? "7" : ""), "V → I  正格全终止", "完全终止");
            push(C(2, jazz ? "m7" : "m"), "ii → V → I  前置下属", "全终止链");
            push(C(5, jazz ? "maj7" : ""), "IV → I  变格宗教终止", "变格终止");
            push(C(9, jazz ? "m7" : "m"), "V → vi  经典阻碍终止", "阻碍终止");
            push(C(0, jazz ? "maj7" : ""), "I  回归主和弦", "主和弦");
            push(C(4, jazz ? "m7" : "m"), "iii → vi  下行五度链", "模进链");
            push(C(7, "sus4"), "Vsus4 → V  延留半终止", "半终止");
            push(C(5, "m"), "iv → I  小变格抒情终止", "小变格");
            push(F(10, ""), "bVII → I  后门/摇滚终止", "后门终止");
            push(F(10, "7"), "bVII7 → I  爵士后门终止", "爵士后门");
            push(F(8, "maj7"), "bVI → bVII → I  马里奥终止", "史诗终止");
            push(C(2, "7"), "II7 → V  重属半终止", "重属准备");
            push(C(11, "m7b5"), "viiø7 → I  导音解决", "导音终止");
            push(C(0, "", 4), "I/3  第一转位平滑低音", "转位连接");
            push(C(7, "", 11), "V/7  导音低音上行至 I", "转位解决");
            push(C(5, "", 9), "IV/6  低音下行过渡", "低音线条");
            push(C(4, "7"), "III7 → vi  副属阻碍准备", "副属进行");
            push(C(9, "7"), "VI7 → ii  属链循环起点", "五度链");
            push(F(1, "7"), "bII7 → I  半音下行替代终止", "三全音解决");
            push(C(7, "13"), "V13 → Imaj9  饱满爵士解决", "爵士终止");
            push(C(2, "m7b5"), "iiø7 → V7b9 → I  借用二五一", "小调借用");
            push(C(7, "7b9"), "V7b9 → I  戏剧高张解决", "高张终止");
            push(C(6, "dim7"), "#ivo7 → V  半音逼近属音", "半音逼近");
            push(C(0, "6"), "I6  温暖爵士结束和弦", "稳定落脚");
        } else {
            push(C(7, "7"), "V7 → i  和声小调全终止", "完全终止");
            push(C(2, "m7b5"), "iiø7 → V7 → i  小调二五一", "全终止链");
            push(C(5, jazz ? "m7" : "m"), "iv → i  小调变格终止", "变格终止");
            push(C(8, jazz ? "maj7" : ""), "V7 → bVI  小调阻碍终止", "阻碍终止");
            push(C(0, jazz ? "m7" : "m"), "i  小调主和弦", "主和弦");
            push(C(10, ""), "bVII → i  自然小调终止", "自然终止");
            push(C(3, jazz ? "maj7" : ""), "bIII  转向关系大调", "调性转换");
            push(F(1, "maj7"), "bII → V7 → i  拿波里终止", "拿波里");
            push(C(7, "7b9"), "V7b9 → i  高张属解决", "高张终止");
            push(C(11, "dim7"), "viio7 → i  导减七解决", "导音解决");
            push(C(7, "m"), "v → i  柔和自然小属", "柔和终止");
            push(C(5, ""), "IV → i  多利亚大下属终止", "多利亚");
            push(C(0, ""), "I  皮卡第大三终止", "明亮结束");
            push(C(0, "m", 3), "i/b3  第一转位连接", "转位连接");
            push(C(5, "m", 8), "iv/b6  低音半音下行至 V", "弗里吉亚半终止");
            push(C(7, "7sus4"), "V7sus4 → V7  属悬留", "半终止");
            push(C(2, "7"), "II7 → V7  重属半终止", "重属准备");
            push(C(10, "7"), "bVII7 → bIII  进入关系大调", "副属进行");
            push(F(1, "7"), "bII7 → i  三全音替代解决", "三全音解决");
            push(C(7, "7#5"), "V7#5 → i  增属解决", "增属终止");
            push(C(0, "m9"), "im9  现代抒情落脚", "现代小主");
            push(C(0, "m6"), "im6  悬疑爵士落脚", "爵士小主");
            push(C(9, "m7b5"), "viø7  旋律小调色彩", "旋律小调");
            push(C(3, "aug"), "bIII+  和声小调增三张力", "增三色彩");
        }
    }

    const int total = static_cast<int>(out.size());
    for (int i = 0; i < total; ++i) {
        out[static_cast<size_t>(i)].tier = ClassifyHarmonicTier(out[static_cast<size_t>(i)].chord, refRoot, refMinor, i, total);
    }
    return out;
}

std::vector<ProximityNode> BuildProximityArcSlots(
    const ParsedChord& refChord, int refRoot, bool refMinor, int complexity, int proxMode) {
    const bool flat = PreferFlatsForKey(refRoot, refMinor);
    const bool jazz = (complexity == 1);
    auto C = [&](int off, const char* suf) { return BuildChordName(refRoot, off, suf, flat); };
    auto F = [&](int off, const char* suf) { return BuildChordName(refRoot, off, suf, true); };

    if (proxMode == 1) {
        // 色彩极坐标模式：极径 r = 张力 T（内低→外高），极角 θ = 温度 W（每层左冷→右暖）
        const std::vector<const char*> poolTpls = jazz
            ? std::vector<const char*>{"maj9", "m9", "maj7", "m7", "6", "m6", "7sus4", "9", "13", "7b9", "m7b5", "dim7", "aug"}
            : std::vector<const char*>{"", "m", "sus4", "sus2", "maj7", "m7", "7", "add9", "m7b5", "dim", "aug"};

        struct PolarCand {
            std::string chord;
            int tension = 0;
            int temperature = 0;
            int tier = 0;
            double rel = 0.0;
            int root = 0;
        };
        std::vector<PolarCand> all;
        const std::string baseLower = ToLowerStr(refChord.clean);

        for (int r = 0; r < 12; ++r) {
            const bool useF = flat || (SignedFifthDelta(refRoot, r) < 0);
            for (const char* suf : poolTpls) {
                std::string nm = std::string(MusicalNoteName(r, useF)) + suf;
                if (ToLowerStr(nm) == baseLower) continue;
                ParsedChord pc;
                if (!ParseChordSymbol(nm, pc)) continue;
                const auto info = AnalyzeChordColor(pc, refRoot, refMinor);
                const auto tr = AnalyzeChordTransition(refChord, pc, refRoot, refMinor);
                const double rel = tr.commonCount * 10.0 - tr.voiceLeading * 2.0 - std::abs(info.fifthBias) * 3.0;
                all.push_back(PolarCand{nm, info.tension, info.temperature, info.colorTier, rel, r});
            }
        }

        struct RingLimit { int count; int minT; int maxT; };
        constexpr RingLimit kRings[4] = {{5, 0, 28}, {6, 28, 48}, {7, 48, 68}, {8, 68, 101}};
        std::unordered_set<std::string> used;
        std::vector<ProximityNode> out;

        for (const auto& lim : kRings) {
            std::vector<PolarCand> bucket;
            for (const auto& it : all) {
                if (used.count(it.chord)) continue;
                if (it.tension >= lim.minT && it.tension < lim.maxT) bucket.push_back(it);
            }
            if (static_cast<int>(bucket.size()) < lim.count) {
                const double midT = (lim.minT + lim.maxT) * 0.5;
                std::vector<PolarCand> fb;
                for (const auto& it : all) {
                    if (!used.count(it.chord)) fb.push_back(it);
                }
                std::sort(fb.begin(), fb.end(), [midT](const auto& a, const auto& b) {
                    return std::abs(a.tension - midT) < std::abs(b.tension - midT);
                });
                for (const auto& it : fb) {
                    if (static_cast<int>(bucket.size()) >= lim.count * 2) break;
                    bucket.push_back(it);
                }
            }
            std::sort(bucket.begin(), bucket.end(), [](const auto& a, const auto& b) { return a.rel > b.rel; });
            std::vector<PolarCand> picked;
            int rCnt[12] = {};
            for (const auto& item : bucket) {
                if (static_cast<int>(picked.size()) >= lim.count) break;
                if (used.count(item.chord)) continue;
                if (rCnt[item.root] >= 2) continue;
                ++rCnt[item.root];
                used.insert(item.chord);
                picked.push_back(item);
            }
            std::sort(picked.begin(), picked.end(),
                      [](const auto& a, const auto& b) { return a.temperature < b.temperature; });
            for (const auto& p : picked) {
                out.push_back(ProximityNode{p.chord, p.tier});
            }
        }
        return out;
    }

    // 和声距离模式：4 层同心弧 5 + 6 + 7 + 8 = 26 节点
    std::vector<std::string> names;
    if (!refMinor) {
        if (!jazz) {
            names = {
                C(2, "m"), C(5, ""), C(0, ""), C(7, ""), C(9, "m"),
                C(2, "m7"), C(5, "maj7"), C(0, "maj7"), C(7, "sus4"), C(7, "7"), C(4, "m"),
                C(5, "m"), F(10, ""), C(5, "6"), C(0, "add9"), C(9, "m7"), C(4, "m7"), C(2, "7"),
                F(3, ""), F(8, ""), C(2, "m7b5"), C(4, "7"), C(9, "7"), C(11, "dim"), F(1, "7"), C(6, "dim7")
            };
        } else {
            names = {
                C(2, "m9"), C(5, "maj9"), C(0, "maj9"), C(7, "13"), C(9, "m9"),
                C(2, "m11"), C(5, "6"), C(0, "6"), C(7, "7sus4"), C(7, "9"), C(4, "m7"),
                C(5, "m9"), F(10, "9"), C(5, "maj7#11"), C(0, "9"), C(9, "m11"), C(11, "m7b5"), C(2, "9"),
                F(3, "maj7"), F(8, "maj7"), F(1, "maj7"), C(4, "7b9"), C(9, "7b9"), C(7, "7#5"), F(1, "7"), C(6, "m7b5")
            };
        }
    } else {
        if (!jazz) {
            names = {
                C(5, "m"), C(8, ""), C(0, "m"), C(7, ""), C(3, ""),
                C(5, "m7"), C(8, "maj7"), C(0, "m7"), C(7, "sus4"), C(7, "7"), C(10, ""),
                C(2, "m7b5"), C(5, "m6"), C(5, ""), C(3, "maj7"), C(10, "7"), C(7, "m"), C(0, ""),
                F(1, ""), F(1, "maj7"), C(9, "m7b5"), C(0, "7"), C(2, "7"), C(3, "7"), C(11, "dim7"), F(1, "7")
            };
        } else {
            names = {
                C(5, "m9"), C(8, "maj9"), C(0, "m9"), C(7, "7b9"), C(3, "maj9"),
                C(5, "m11"), C(8, "6"), C(0, "m11"), C(7, "7sus4"), C(7, "13"), C(10, "9"),
                C(2, "m7b5"), C(5, "9"), C(0, "m6"), C(3, "6"), C(10, "13"), C(7, "m7"), C(0, "maj9"),
                F(1, "maj7"), C(9, "m7b5"), C(0, "9"), C(2, "9"), C(3, "7"), C(7, "7#5"), C(11, "dim7"), F(1, "7")
            };
        }
    }

    std::vector<ProximityNode> out;
    out.reserve(26);
    for (size_t i = 0; i < names.size() && i < 26; ++i) {
        int tier = 0;
        if (i < 5) tier = 0;
        else if (i < 11) tier = 1;
        else if (i < 18) {
            const auto info = AnalyzeChordColor(names[i], refRoot, refMinor);
            tier = (info.temperature <= -24) ? 5 : 2;
        } else {
            const auto info = AnalyzeChordColor(names[i], refRoot, refMinor);
            tier = (info.tension >= 66) ? 4 : ((info.temperature <= -28) ? 5 : 3);
        }
        out.push_back(ProximityNode{names[i], tier});
    }
    return out;
}

CofWheelData BuildCofWheel(int cofCenterIndex, int voicingMode, bool isMinor) {
    CofWheelData data;
    const int center = Mod12(cofCenterIndex);
    for (int i = 0; i < 12; ++i) {
        const int idx = Mod12(center + i);
        std::string majRoot = kCofMajNames[idx];
        std::string minBase = kCofMinNames[idx];
        std::string majChord = majRoot;
        std::string minChord = minBase;

        if (voicingMode == 1) {
            majChord = majRoot + (i == 1 ? "7" : "maj7");
            minChord = minBase + "7";
        } else if (voicingMode == 2) {
            majChord = majRoot + (i == 1 ? "9" : "add9");
            minChord = minBase + "9";
        } else if (voicingMode == 3) {
            majChord = majRoot + "sus4";
            minChord = minBase.substr(0, minBase.size() - 1) + "sus2";
        }
        data.majChords[static_cast<size_t>(i)] = majChord;
        data.minChords[static_cast<size_t>(i)] = minChord;
    }

    const int majTonicPc = kCofOrder[center];
    const int minTonicPc = Mod12(majTonicPc + 9);

    if (!isMinor) {
        const bool flatM = PreferFlatsForKey(majTonicPc, false);
        constexpr int offsets[7] = {0, 2, 4, 5, 7, 9, 11};
        static constexpr const char* sufs[4][7] = {
            {"", "m", "m", "", "", "m", "dim"},
            {"maj7", "m7", "m7", "maj7", "7", "m7", "m7b5"},
            {"add9", "m9", "m7", "maj9", "9", "m9", "m7b5"},
            {"sus4", "sus2", "m7", "sus2", "sus4", "m7", "dim"},
        };
        static constexpr const char* degs[7] = {"I", "ii", "iii", "IV", "V", "vi", "vii°"};
        const int vm = std::clamp(voicingMode, 0, 3);
        for (int d = 0; d < 7; ++d) {
            data.diaChords[static_cast<size_t>(d)] = BuildChordName(majTonicPc, offsets[d], sufs[vm][d], flatM);
            data.diaDegrees[static_cast<size_t>(d)] = degs[d];
        }
        data.title = std::string(kCofMajNames[center]) + " 大调 · 顺阶";
        data.hubText = std::string(kCofMajNames[center]) + " / " + kCofMinNames[center];
    } else {
        const bool flatm = PreferFlatsForKey(minTonicPc, true);
        constexpr int offsets[7] = {0, 2, 3, 5, 7, 8, 10};
        static constexpr const char* sufs[4][7] = {
            {"m", "dim", "", "m", "m", "", ""},
            {"m7", "m7b5", "maj7", "m7", "7", "maj7", "7"},
            {"m9", "m7b5", "maj9", "m9", "7b9", "maj9", "9"},
            {"sus2", "dim", "sus2", "sus4", "sus4", "maj7", "sus4"},
        };
        const int vm = std::clamp(voicingMode, 0, 3);
        const char* degs[7] = {"i", "ii°", "bIII", "iv", (vm == 1 || vm == 2) ? "V7" : "v", "bVI", "bVII"};
        for (int d = 0; d < 7; ++d) {
            data.diaChords[static_cast<size_t>(d)] = BuildChordName(minTonicPc, offsets[d], sufs[vm][d], flatm);
            data.diaDegrees[static_cast<size_t>(d)] = degs[d];
        }
        data.title = std::string(kCofMinNames[center]) + " 小调 · 顺阶";
        data.hubText = std::string(kCofMinNames[center]) + " / " + kCofMajNames[center];
    }
    return data;
}

std::string ChordSpec::FormatLabel(bool preferFlats) const {
    if (!rawSymbol.empty()) return rawSymbol;
    const ChordQualityDef* q = FindChordQuality(quality);
    std::string out = PitchClassName(root, preferFlats);
    out += q ? q->suffix : "";
    if (bass >= 0 && Mod12(bass) != Mod12(root)) {
        out += "/";
        out += PitchClassName(bass, preferFlats);
    }
    return out;
}

std::string ChordSpec::Serialize() const {
    std::ostringstream oss;
    oss << Mod12(root) << "|" << quality << "|" << bass << "|" << suggestedScaleId << "|" << FormatLabel(false);
    return oss.str();
}

bool ChordSpec::Deserialize(const std::string& text, ChordSpec& out) {
    std::vector<std::string> parts;
    std::istringstream iss(text);
    std::string token;
    while (std::getline(iss, token, '|')) parts.push_back(token);
    if (parts.size() < 2) return false;
    try {
        out.root = Mod12(std::stoi(parts[0]));
        out.quality = parts[1];
        out.bass = (parts.size() >= 3 && !parts[2].empty()) ? std::stoi(parts[2]) : -1;
        out.suggestedScaleId = (parts.size() >= 4 && !parts[3].empty())
                                   ? parts[3]
                                   : FindChordQuality(out.quality)->defaultScaleId;
        out.rawSymbol = (parts.size() >= 5) ? parts[4] : "";
        return true;
    } catch (...) {
        return false;
    }
}

uint32_t FunctionalChordColor(int chordRoot, const std::string& quality, int keyRoot) {
    const int iv = Mod12(chordRoot - keyRoot);
    if (iv == 0) return 0xD99B38;
    if (iv == 9 || iv == 4) return 0x8F79B8;
    if (iv == 5 || iv == 2) return 0x3A9D8F;
    if (iv == 7 || iv == 11) return 0xD4625A;
    if (quality == "7" || quality == "9" || quality == "13") return 0xC77C48;
    return 0x5B85C9;
}

std::vector<DiatonicChordOption> BuildDiatonicChords(int keyRoot, const std::string& scaleId, bool useSevenths) {
    const ScaleDef* scale = FindScaleById(scaleId);
    const uint16_t mask = scale ? scale->mask : AllScales()[0].mask;

    std::vector<int> degrees;
    for (int iv = 0; iv < 12; ++iv) {
        if ((mask >> iv) & 1u) degrees.push_back(iv);
    }

    static constexpr const char* kUpperRoman[7] = {"I", "II", "III", "IV", "V", "VI", "VII"};
    static constexpr const char* kLowerRoman[7] = {"i", "ii", "iii", "iv", "v", "vi", "vii"};

    std::vector<DiatonicChordOption> result;
    if (degrees.size() == 7) {
        for (size_t i = 0; i < 7; ++i) {
            const int r = Mod12(keyRoot + degrees[i]);
            const int third = Mod12(degrees[(i + 2) % 7] - degrees[i]);
            const int fifth = Mod12(degrees[(i + 4) % 7] - degrees[i]);
            const int seventh = Mod12(degrees[(i + 6) % 7] - degrees[i]);

            std::string q = "maj";
            std::string roman = kUpperRoman[i];
            if (third == 4 && fifth == 7) {
                q = useSevenths ? (seventh == 11 ? "maj7" : "7") : "maj";
                roman = kUpperRoman[i];
                if (useSevenths) roman += (seventh == 11 ? "maj7" : "7");
            } else if (third == 3 && fifth == 7) {
                q = useSevenths ? "m7" : "m";
                roman = kLowerRoman[i];
                if (useSevenths) roman += "7";
            } else if (third == 3 && fifth == 6) {
                q = useSevenths ? (seventh == 9 ? "dim7" : "m7b5") : "dim";
                roman = std::string(kLowerRoman[i]) + (useSevenths ? (seventh == 9 ? "o7" : "ø7") : "°");
            } else if (third == 4 && fifth == 8) {
                q = "aug";
                roman = std::string(kUpperRoman[i]) + "+";
            }

            ChordSpec spec;
            spec.root = r;
            spec.quality = q;
            spec.suggestedScaleId = scaleId;
            result.push_back(DiatonicChordOption{roman, spec, FunctionalChordColor(r, q, keyRoot)});
        }
    }
    return result;
}

std::vector<int> BuildChordMidiNotes(const ChordSpec& chord, int baseOctave) {
    ParsedChord parsed;
    const std::string sym = chord.FormatLabel(false);
    const int baseRoot = (baseOctave + 1) * 12 + Mod12(chord.root);
    std::vector<int> notes;

    if (chord.bass >= 0 && Mod12(chord.bass) != Mod12(chord.root)) {
        int bassNote = baseOctave * 12 + Mod12(chord.bass);
        if (bassNote >= baseRoot) bassNote -= 12;
        if (bassNote >= 24) notes.push_back(bassNote);
    }

    if (ParseChordSymbol(sym, parsed) && !parsed.intervals.empty()) {
        for (int iv : parsed.intervals) {
            int p = baseRoot + iv;
            if (p >= 0 && p <= 127) notes.push_back(p);
        }
        return notes;
    }

    const ChordQualityDef* q = FindChordQuality(chord.quality);
    if (q) {
        for (int iv : q->intervals) {
            int p = baseRoot + iv;
            if (p >= 0 && p <= 127) notes.push_back(p);
        }
    }
    return notes;
}

bool DetectChordFromPitches(const std::vector<int>& pitches, ChordSpec& out) {
    if (pitches.size() < 2) return false;
    int lowestPitch = *std::min_element(pitches.begin(), pitches.end());
    int lowestPc = Mod12(lowestPitch);

    uint16_t pitchMask = 0;
    int uniqueCount = 0;
    for (int p : pitches) {
        int pc = Mod12(p);
        if (((pitchMask >> pc) & 1u) == 0) {
            pitchMask |= static_cast<uint16_t>(1u << pc);
            ++uniqueCount;
        }
    }
    if (uniqueCount < 2) return false;

    int bestScore = -9999;
    ChordSpec best;

    for (int root = 0; root < 12; ++root) {
        if (((pitchMask >> root) & 1u) == 0) continue;
        for (const auto& q : AllChordQualities()) {
            uint16_t qMask = IntervalsToMask(root, q.intervals);
            const int nMatch = Popcount12(static_cast<uint16_t>(pitchMask & qMask));
            const int nMissing = Popcount12(static_cast<uint16_t>(qMask & ~pitchMask));
            const int nExtra = Popcount12(static_cast<uint16_t>(pitchMask & ~qMask));

            int score = nMatch * 12 - nMissing * 9 - nExtra * 11;
            if (root == lowestPc) score += 6;
            if (nMissing == 0 && nExtra == 0) score += 10;

            if (score > bestScore) {
                bestScore = score;
                best.root = root;
                best.quality = q.id;
                best.bass = (root != lowestPc) ? lowestPc : -1;
                best.suggestedScaleId = q.defaultScaleId;
                best.rawSymbol.clear();
            }
        }
    }
    if (bestScore < 10) return false;
    out = best;
    return true;
}

} // namespace rmf::theory
