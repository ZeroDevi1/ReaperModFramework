#include "musescore_backend.h"

#include "rmf/music_theory.h"
#include "rmf/reaper_bridge.h"
#include "rmf/state_store.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

#pragma comment(lib, "advapi32.lib")

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace rmf::score {
namespace {

namespace fs = std::filesystem;

constexpr int kXmlDivisions = 480; // 精确整除 32 分音符 (60) 与 16 分三连音 (80)

// ============================================================================
// 基础编码、哈希与文件 I/O 工具
// ============================================================================
std::wstring GetEnvW(const wchar_t* name) {
    wchar_t buf[32768] = {};
    const DWORD n = GetEnvironmentVariableW(name, buf, static_cast<DWORD>(std::size(buf)));
    return (n > 0 && n < std::size(buf)) ? std::wstring(buf, n) : std::wstring();
}

bool FileExistsNonEmpty(const fs::path& p) noexcept {
    std::error_code ec;
    return fs::is_regular_file(p, ec) && fs::file_size(p, ec) > 0;
}

bool ReadFileToString(const fs::path& p, std::string& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    out.assign((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    return true;
}

bool WriteStringToFile(const fs::path& p, const std::string& content) {
    std::error_code ec;
    fs::create_directories(p.parent_path(), ec);
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return ofs.good();
}

uint64_t Fnv1a64(const void* data, size_t len, uint64_t seed = 14695981039346656037ULL) noexcept {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t h = seed;
    for (size_t i = 0; i < len; ++i) {
        h ^= static_cast<uint64_t>(bytes[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

std::string HashPairHex(std::string_view data) {
    const uint64_t h1 = Fnv1a64(data.data(), data.size(), 14695981039346656037ULL);
    const uint64_t h2 = Fnv1a64(data.data(), data.size(), 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL);
    char buf[40] = {};
    std::snprintf(buf, sizeof(buf), "%016llx%016llx",
                  static_cast<unsigned long long>(h1),
                  static_cast<unsigned long long>(h2));
    return buf;
}

std::string JsonEscapeUtf8(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 16);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8] = {};
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

std::string XmlEscape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '&':  out += "&amp;"; break;
            case '<':  out += "&lt;"; break;
            case '>':  out += "&gt;"; break;
            case '"':  out += "&quot;"; break;
            case '\'': out += "&apos;"; break;
            default:   out.push_back(c); break;
        }
    }
    return out;
}

std::wstring QueryRegistryStringW(HKEY root, const wchar_t* subKey, const wchar_t* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(root, subKey, 0, KEY_READ | KEY_WOW64_64KEY, &hKey) != ERROR_SUCCESS) {
        if (RegOpenKeyExW(root, subKey, 0, KEY_READ, &hKey) != ERROR_SUCCESS) {
            return {};
        }
    }
    wchar_t buf[2048] = {};
    DWORD bytes = sizeof(buf) - sizeof(wchar_t);
    DWORD type = 0;
    std::wstring result;
    if (RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &bytes) == ERROR_SUCCESS &&
        (type == REG_SZ || type == REG_EXPAND_SZ)) {
        result.assign(buf);
        if (type == REG_EXPAND_SZ) {
            wchar_t exp[2048] = {};
            const DWORD n = ExpandEnvironmentStringsW(result.c_str(), exp, static_cast<DWORD>(std::size(exp)));
            if (n > 0 && n < std::size(exp)) result.assign(exp);
        }
    }
    RegCloseKey(hKey);
    return result;
}

// ============================================================================
// 轻量 XML 标签属性提取（专用于 MuseScore mpos / spos）
// ============================================================================
struct RawPosElement {
    int id = -1;
    double x = 0.0;
    double y = 0.0;
    double sx = 0.0;
    double sy = 0.0;
    int page = 0;
};

struct RawPosEvent {
    int elid = -1;
    int positionMs = 0;
};

bool ExtractTagAttr(std::string_view tagBody, std::string_view attrName, std::string& outVal) {
    size_t pos = 0;
    while (pos < tagBody.size()) {
        while (pos < tagBody.size() && std::isspace(static_cast<unsigned char>(tagBody[pos]))) ++pos;
        const size_t keyStart = pos;
        while (pos < tagBody.size() && tagBody[pos] != '=' &&
               !std::isspace(static_cast<unsigned char>(tagBody[pos])) &&
               tagBody[pos] != '/' && tagBody[pos] != '>') {
            ++pos;
        }
        const std::string_view key = tagBody.substr(keyStart, pos - keyStart);
        while (pos < tagBody.size() && std::isspace(static_cast<unsigned char>(tagBody[pos]))) ++pos;
        if (pos >= tagBody.size() || tagBody[pos] != '=') {
            if (pos < tagBody.size()) ++pos;
            continue;
        }
        ++pos;
        while (pos < tagBody.size() && std::isspace(static_cast<unsigned char>(tagBody[pos]))) ++pos;
        if (pos >= tagBody.size()) break;
        std::string_view val;
        if (tagBody[pos] == '"' || tagBody[pos] == '\'') {
            const char q = tagBody[pos++];
            const size_t vStart = pos;
            const size_t vEnd = tagBody.find(q, pos);
            if (vEnd == std::string_view::npos) {
                val = tagBody.substr(vStart);
                pos = tagBody.size();
            } else {
                val = tagBody.substr(vStart, vEnd - vStart);
                pos = vEnd + 1;
            }
        } else {
            const size_t vStart = pos;
            while (pos < tagBody.size() && !std::isspace(static_cast<unsigned char>(tagBody[pos])) &&
                   tagBody[pos] != '/' && tagBody[pos] != '>') {
                ++pos;
            }
            val = tagBody.substr(vStart, pos - vStart);
        }
        if (key == attrName) {
            outVal.assign(val);
            return true;
        }
    }
    return false;
}

void ParsePosFileRaw(const std::string& xml,
                     std::vector<RawPosElement>& outElements,
                     std::vector<RawPosEvent>& outEvents) {
    outElements.clear();
    outEvents.clear();
    size_t pos = 0;
    const size_t n = xml.size();
    std::string val;

    while (pos < n) {
        const size_t lt = xml.find('<', pos);
        if (lt == std::string::npos) break;
        const size_t gt = xml.find('>', lt + 1);
        if (gt == std::string::npos) break;
        pos = gt + 1;

        std::string_view tag(xml.data() + lt + 1, gt - lt - 1);
        if (tag.empty() || tag[0] == '/' || tag[0] == '?' || tag[0] == '!') continue;

        size_t nameEnd = 0;
        while (nameEnd < tag.size() && !std::isspace(static_cast<unsigned char>(tag[nameEnd])) && tag[nameEnd] != '/') {
            ++nameEnd;
        }
        const std::string_view name = tag.substr(0, nameEnd);
        const std::string_view attrs = tag.substr(nameEnd);

        if (name == "element") {
            RawPosElement el;
            if (ExtractTagAttr(attrs, "id", val)) el.id = std::atoi(val.c_str());
            if (ExtractTagAttr(attrs, "x", val)) el.x = std::atof(val.c_str());
            if (ExtractTagAttr(attrs, "y", val)) el.y = std::atof(val.c_str());
            if (ExtractTagAttr(attrs, "sx", val)) el.sx = std::atof(val.c_str());
            if (ExtractTagAttr(attrs, "sy", val)) el.sy = std::atof(val.c_str());
            if (ExtractTagAttr(attrs, "page", val)) el.page = std::atoi(val.c_str());
            if (el.id >= 0) outElements.push_back(el);
        } else if (name == "event") {
            RawPosEvent ev;
            if (ExtractTagAttr(attrs, "elid", val)) ev.elid = std::atoi(val.c_str());
            if (ExtractTagAttr(attrs, "position", val)) ev.positionMs = std::atoi(val.c_str());
            if (ev.elid >= 0) outEvents.push_back(ev);
        }
    }
}

// ============================================================================
// MusicXML 4.0 反导出辅助：和声感知拼写、节奏量化、声部拆分、标准时值输出
// ============================================================================
constexpr int kStepSemi[7] = {0, 2, 4, 5, 7, 9, 11};
constexpr char kStepChar[7] = {'C', 'D', 'E', 'F', 'G', 'A', 'B'};
constexpr int kSharpSteps[7] = {3, 0, 4, 1, 5, 2, 6}; // F C G D A E B
constexpr int kFlatSteps[7]  = {6, 2, 5, 1, 4, 0, 3}; // B E A D G C F

int KeyDefaultAlterForStep(int step, int keyFifths) noexcept {
    if (keyFifths > 0) {
        const int n = (std::min)(7, keyFifths);
        for (int i = 0; i < n; ++i) if (kSharpSteps[i] == step) return +1;
    } else if (keyFifths < 0) {
        const int n = (std::min)(7, -keyFifths);
        for (int i = 0; i < n; ++i) if (kFlatSteps[i] == step) return -1;
    }
    return 0;
}

struct SpelledPitchXml {
    char step = 'C';
    int alter = 0;
    int octave = 4;
};

struct ChordSpellHint {
    bool valid = false;
    bool preferFlats = false;
    uint16_t chordMask = 0;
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
    hint.chordMask = pc.mask;

    // 显式降号 / 降和弦根音 / 小三和弦借用（如 G 大调中的 Cm、Cm6、Ebmaj7、Fmaj7、Dm7）优先使用降号拼写
    const bool hasFlatChar = (symbol.find('b') != std::string::npos || symbol.find("♭") != std::string::npos);
    const bool hasSharpChar = (symbol.find('#') != std::string::npos || symbol.find("♯") != std::string::npos);
    if (hasFlatChar && !hasSharpChar) {
        hint.preferFlats = true;
    } else if (hasSharpChar && !hasFlatChar) {
        hint.preferFlats = false;
    } else if (pc.isMinor) {
        // Cm(0), Dm(2), Fm(5), Gm(7), Bbm(10), Ebm(3), Abm(8) 等带降三音/降七音的和弦倾向降号拼写
        static constexpr bool kMinorPrefFlats[12] = {
            true, false, true, true, false, true, false, true, true, false, true, false
        };
        hint.preferFlats = kMinorPrefFlats[((pc.root % 12) + 12) % 12];
    } else if (pc.quality == "dim") {
        hint.preferFlats = true;
    } else {
        // 属七 / 大和弦：E7/A7/B7/D7/F#7 倾向升号，F/Bb/Eb/Ab/Db/C7 倾向降号
        static constexpr bool kMajPrefFlats[12] = {
            false, true, false, true, false, true, false, false, true, false, true, false
        };
        hint.preferFlats = kMajPrefFlats[((pc.root % 12) + 12) % 12] || (keyFifths < 0 && pc.root != 4 && pc.root != 9 && pc.root != 11);
    }
    return hint;
}

SpelledPitchXml SpellMidiForXml(int midi, int keyFifths, const ChordSpellHint& hint) noexcept {
    midi = std::clamp(midi, 0, 127);
    const int pc = ((midi % 12) + 12) % 12;
    const int oct = (midi / 12) - 1;

    // 1. 优先命中当前调号的自然音级
    for (int step = 0; step < 7; ++step) {
        const int defAlt = KeyDefaultAlterForStep(step, keyFifths);
        if (((kStepSemi[step] + defAlt + 12) % 12) == pc) {
            int ao = oct;
            if (step == 0 && defAlt == -1 && pc == 11) ao = oct + 1;
            if (step == 6 && defAlt == +1 && pc == 0) ao = oct - 1;
            return SpelledPitchXml{kStepChar[step], defAlt, ao};
        }
    }
    // 2. 命中白键自然音（如 G 大调里的 F 还原音）
    for (int step = 0; step < 7; ++step) {
        if (kStepSemi[step] == pc) {
            return SpelledPitchXml{kStepChar[step], 0, oct};
        }
    }
    // 3. 变音根据和弦语境优先决定升/降号（如 G 大调 Cm 和弦里的 Eb 而非 D#）
    const bool useFlat = hint.valid ? hint.preferFlats : (keyFifths < 0);
    if (useFlat) {
        for (int step = 0; step < 7; ++step) {
            if (((kStepSemi[step] - 1 + 12) % 12) == pc) {
                return SpelledPitchXml{kStepChar[step], -1, oct};
            }
        }
    }
    for (int step = 0; step < 7; ++step) {
        if (((kStepSemi[step] + 1) % 12) == pc) {
            return SpelledPitchXml{kStepChar[step], +1, oct};
        }
    }
    return SpelledPitchXml{'C', 0, oct};
}

int SnapDivToGrid(int relDiv) noexcept {
    if (relDiv <= 0) return 0;
    constexpr int kDuple = kXmlDivisions / 8;   // 60 (32nd)
    constexpr int kTriplet = kXmlDivisions / 6; // 80 (16th triplet)
    constexpr int kTol = 22;
    const int dSnap = ((relDiv + kDuple / 2) / kDuple) * kDuple;
    const int dErr = std::abs(relDiv - dSnap);
    const int tSnap = ((relDiv + kTriplet / 2) / kTriplet) * kTriplet;
    const int tErr = std::abs(relDiv - tSnap);
    if (dErr <= kTol && dErr <= tErr) return dSnap;
    if (tErr <= kTol) return tSnap;
    return ((relDiv + 30) / 60) * 60;
}

struct XmlDurSpec {
    int div = kXmlDivisions;
    const char* type = "quarter";
    int dots = 0;
    bool isTriplet = false;
};

bool TryMatchExactXmlDur(int d, XmlDurSpec& out) noexcept {
    static constexpr XmlDurSpec kExact[] = {
        {kXmlDivisions * 4,       "whole",   0, false}, // 1920
        {kXmlDivisions * 3,       "half",    1, false}, // 1440
        {kXmlDivisions * 2,       "half",    0, false}, // 960
        {(kXmlDivisions * 7) / 4, "quarter", 2, false}, // 840
        {(kXmlDivisions * 3) / 2, "quarter", 1, false}, // 720
        {kXmlDivisions,           "quarter", 0, false}, // 480
        {(kXmlDivisions * 7) / 8, "eighth",  2, false}, // 420
        {(kXmlDivisions * 3) / 4, "eighth",  1, false}, // 360
        {(kXmlDivisions * 2) / 3, "quarter", 0, true},  // 320
        {kXmlDivisions / 2,       "eighth",  0, false}, // 240
        {(kXmlDivisions * 3) / 8, "16th",    1, false}, // 180
        {kXmlDivisions / 3,       "eighth",  0, true},  // 160
        {kXmlDivisions / 4,       "16th",    0, false}, // 120
        {kXmlDivisions / 6,       "16th",    0, true},  // 80
        {kXmlDivisions / 8,       "32nd",    0, false}, // 60
    };
    for (const auto& c : kExact) {
        if (c.div == d) {
            out = c;
            return true;
        }
    }
    return false;
}

std::vector<XmlDurSpec> DecomposeDurationForXml(int relStart, int dur, int measureDiv, int num, int den) {
    std::vector<XmlDurSpec> out;
    if (dur <= 0) return out;

    const int beatDiv = (den == 8 && (num % 3 == 0))
                            ? ((kXmlDivisions * 3) / 2)
                            : (std::max)(kXmlDivisions / 2, (kXmlDivisions * 4) / (std::max)(1, den));
    const int halfBar = (num == 4 && den == 4 && measureDiv == kXmlDivisions * 4) ? (kXmlDivisions * 2) : 0;

    // 4/4 拍中跨越第 3 拍中线的切分音（非整小节/二分整拍起点）拆分为延音线，符合出版记谱习惯
    XmlDurSpec single{};
    if (TryMatchExactXmlDur(dur, single)) {
        const bool crossesHalf = (halfBar > 0 && relStart > 0 && relStart < halfBar && relStart + dur > halfBar &&
                                  !(relStart == kXmlDivisions && dur == kXmlDivisions * 2));
        if (!crossesHalf) {
            out.push_back(single);
            return out;
        }
    }

    int cur = relStart;
    int rem = dur;
    int guard = 0;
    while (rem > 0 && ++guard <= 16) {
        // 优先在半小节边界或拍边界拆出标准时值
        if (halfBar > 0 && cur < halfBar && cur + rem > halfBar) {
            const int d1 = halfBar - cur;
            XmlDurSpec s1{};
            if (TryMatchExactXmlDur(d1, s1)) {
                out.push_back(s1);
                cur += d1;
                rem -= d1;
                continue;
            }
        }
        const int nextBeat = ((cur / beatDiv) + 1) * beatDiv;
        if (cur % beatDiv != 0 && nextBeat < cur + rem) {
            const int d1 = nextBeat - cur;
            XmlDurSpec s1{};
            if (TryMatchExactXmlDur(d1, s1)) {
                out.push_back(s1);
                cur += d1;
                rem -= d1;
                continue;
            }
        }

        XmlDurSpec exact{};
        if (TryMatchExactXmlDur(rem, exact)) {
            out.push_back(exact);
            break;
        }

        static constexpr int kGreedy[] = {
            kXmlDivisions * 4, kXmlDivisions * 3, kXmlDivisions * 2, (kXmlDivisions * 3) / 2,
            kXmlDivisions, (kXmlDivisions * 3) / 4, (kXmlDivisions * 2) / 3,
            kXmlDivisions / 2, (kXmlDivisions * 3) / 8, kXmlDivisions / 3,
            kXmlDivisions / 4, kXmlDivisions / 6, kXmlDivisions / 8
        };
        bool matched = false;
        for (int g : kGreedy) {
            if (g <= rem) {
                if (halfBar > 0 && cur < halfBar && cur + g > halfBar && g < rem) continue;
                XmlDurSpec sp{};
                if (TryMatchExactXmlDur(g, sp)) {
                    out.push_back(sp);
                    cur += g;
                    rem -= g;
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            // 极短残余归并到 32 分音符
            out.push_back(XmlDurSpec{rem, "32nd", 0, false});
            break;
        }
    }
    return out;
}

void AppendRestElementsXml(std::ostringstream& os,
                           int relStart,
                           int dur,
                           int measureDiv,
                           int num,
                           int den,
                           int voiceId,
                           int staffNum,
                           bool invisibleForward) {
    if (dur <= 0) return;
    if (invisibleForward) {
        os << "      <forward><duration>" << dur << "</duration><voice>" << voiceId << "</voice><staff>" << staffNum << "</staff></forward>\n";
        return;
    }
    if (relStart == 0 && dur == measureDiv) {
        os << "      <note><rest measure=\"yes\"/><duration>" << measureDiv << "</duration><voice>" << voiceId << "</voice><staff>" << staffNum << "</staff></note>\n";
        return;
    }
    const auto parts = DecomposeDurationForXml(relStart, dur, measureDiv, num, den);
    for (const auto& sp : parts) {
        os << "      <note><rest/><duration>" << sp.div << "</duration><voice>" << voiceId << "</voice><type>" << sp.type << "</type>";
        for (int d = 0; d < sp.dots; ++d) os << "<dot/>";
        if (sp.isTriplet) os << "<time-modification><actual-notes>3</actual-notes><normal-notes>2</normal-notes></time-modification>";
        os << "<staff>" << staffNum << "</staff></note>\n";
    }
}

struct ParsedHarmonyXml {
    bool valid = false;
    char rootStep = 'C';
    int rootAlter = 0;
    std::string kindValue = "major";
    std::string kindText;
    bool hasBass = false;
    char bassStep = 'C';
    int bassAlter = 0;
};

bool ParsePitchLetterAndAlter(std::string_view text, size_t& pos, char& outStep, int& outAlter) {
    if (pos >= text.size()) return false;
    const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(text[pos])));
    if (c < 'A' || c > 'G') return false;
    outStep = c;
    outAlter = 0;
    ++pos;
    if (pos < text.size()) {
        if (text[pos] == '#') {
            outAlter = +1;
            ++pos;
        } else if (text[pos] == 'b') {
            outAlter = -1;
            ++pos;
        } else if (pos + 2 < text.size() &&
                   static_cast<unsigned char>(text[pos]) == 0xE2 &&
                   static_cast<unsigned char>(text[pos + 1]) == 0x99) {
            if (static_cast<unsigned char>(text[pos + 2]) == 0xAF) { // ♯
                outAlter = +1;
                pos += 3;
            } else if (static_cast<unsigned char>(text[pos + 2]) == 0xAD) { // ♭
                outAlter = -1;
                pos += 3;
            }
        }
    }
    return true;
}

ParsedHarmonyXml ParseChordSymbolForMusicXml(const std::string& raw) {
    ParsedHarmonyXml h;
    size_t b = 0;
    while (b < raw.size() && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    size_t e = raw.size();
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    if (b >= e) return h;
    const std::string_view sv(raw.data() + b, e - b);

    size_t pos = 0;
    if (!ParsePitchLetterAndAlter(sv, pos, h.rootStep, h.rootAlter)) return h;

    std::string_view rest = sv.substr(pos);
    const size_t slash = rest.find('/');
    std::string_view qual = (slash == std::string_view::npos) ? rest : rest.substr(0, slash);
    if (slash != std::string_view::npos && slash + 1 < rest.size()) {
        size_t bpos = 0;
        const std::string_view bassSv = rest.substr(slash + 1);
        if (ParsePitchLetterAndAlter(bassSv, bpos, h.bassStep, h.bassAlter)) {
            h.hasBass = true;
        }
    }

    h.kindText.assign(qual);
    std::string qLow(qual);
    std::transform(qLow.begin(), qLow.end(), qLow.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    if (qLow.empty() || qLow == "maj") { h.kindValue = "major"; h.kindText = ""; }
    else if (qLow == "m" || qLow == "min" || qLow == "-") { h.kindValue = "minor"; h.kindText = "m"; }
    else if (qLow == "7") { h.kindValue = "dominant"; }
    else if (qLow == "maj7" || qLow == "m7+" || qLow == "△7") { h.kindValue = "major-seventh"; }
    else if (qLow == "m7" || qLow == "min7") { h.kindValue = "minor-seventh"; }
    else if (qLow == "dim") { h.kindValue = "diminished"; }
    else if (qLow == "dim7") { h.kindValue = "diminished-seventh"; }
    else if (qLow == "m7b5" || qLow == "m7♭5" || qLow == "ø" || qLow == "ø7") { h.kindValue = "half-diminished"; }
    else if (qLow == "aug" || qLow == "+") { h.kindValue = "augmented"; }
    else if (qLow == "6") { h.kindValue = "major-sixth"; }
    else if (qLow == "m6") { h.kindValue = "minor-sixth"; }
    else if (qLow == "9") { h.kindValue = "dominant-ninth"; }
    else if (qLow == "maj9") { h.kindValue = "major-ninth"; }
    else if (qLow == "m9") { h.kindValue = "minor-ninth"; }
    else if (qLow == "sus4") { h.kindValue = "suspended-fourth"; }
    else if (qLow == "sus2") { h.kindValue = "suspended-second"; }
    else if (qLow == "5") { h.kindValue = "power"; }
    else if (qLow == "mmaj7" || qLow == "mm7") { h.kindValue = "major-minor"; }
    else { h.kindValue = "other"; }

    h.valid = true;
    return h;
}

std::string NormalizeDynamicTag(const std::string& raw) {
    std::string d;
    for (char c : raw) {
        if (std::isalpha(static_cast<unsigned char>(c))) {
            d.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
    }
    static constexpr const char* kValid[] = {
        "ppp", "pp", "p", "mp", "mf", "f", "ff", "fff", "fp", "sf", "sfz", "sfp", "rf", "rfz", "fz"
    };
    for (const char* v : kValid) {
        if (d == v) return d;
    }
    return {};
}

// ============================================================================
// 后台 MuseScore 4 调度器状态
// ============================================================================
struct RenderJob {
    uint64_t requestId = 0;
    bool isSnapshot = false;
    bool forceRerender = false;
    std::wstring sourcePath;
    MusicXmlExportDoc snapshot;
    std::function<void(MuseScoreRenderResult)> onDone;
};

struct BackendState {
    std::mutex mutex;
    std::condition_variable cv;
    std::thread worker;
    bool workerStarted = false;
    bool stopping = false;
    bool hasPending = false;
    RenderJob pendingJob;
    uint64_t activeJobReqId = 0;
    bool activeJobIsSnapshot = false;
    std::wstring activeJobSourcePath;
    std::function<void(MuseScoreRenderResult)> activeJobOnDone;
    std::atomic<uint64_t> nextRequestId{1};
    std::atomic<uint64_t> latestRequestId{0};
    std::atomic<bool> rendering{false};

    std::mutex procMutex;
    HANDLE activeProcess = nullptr;
    HANDLE cancelEvent = nullptr;

    std::mutex exeMutex;
    bool exeProbed = false;
    std::wstring cachedExe;

    std::mutex posCacheMutex;
    std::vector<std::pair<std::string, MuseScorePositionMap>> memPosCache;
};

BackendState g_ms;

std::wstring LowerExt(const fs::path& p) {
    std::wstring ext = p.extension().wstring();
    for (wchar_t& ch : ext) {
        if (ch >= L'A' && ch <= L'Z') ch = static_cast<wchar_t>(ch - L'A' + L'a');
    }
    return ext;
}

bool IsPdfPath(const std::wstring& path) {
    return LowerExt(fs::path(path)) == L".pdf";
}

bool CopyFileToLocalCache(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    fs::create_directories(dst.parent_path(), ec);
    const fs::path tmp = dst.parent_path() / (dst.filename().wstring() + L".copytmp");
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) return false;
    if (!MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

HANDLE EnsureCancelEventLocked() {
    if (!g_ms.cancelEvent) {
        g_ms.cancelEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    }
    return g_ms.cancelEvent;
}

bool TryGetMemPosCache(const std::string& key, MuseScorePositionMap& out) {
    if (key.empty()) return false;
    std::lock_guard<std::mutex> lock(g_ms.posCacheMutex);
    for (const auto& kv : g_ms.memPosCache) {
        if (kv.first == key) {
            out = kv.second;
            return true;
        }
    }
    return false;
}

void PutMemPosCache(const std::string& key, const MuseScorePositionMap& map) {
    if (key.empty() || map.Empty()) return;
    std::lock_guard<std::mutex> lock(g_ms.posCacheMutex);
    for (auto& kv : g_ms.memPosCache) {
        if (kv.first == key) {
            kv.second = map;
            return;
        }
    }
    if (g_ms.memPosCache.size() >= 8) {
        g_ms.memPosCache.erase(g_ms.memPosCache.begin());
    }
    g_ms.memPosCache.emplace_back(key, map);
}

void PruneDiskCacheIfNeeded(const fs::path& cacheRoot, const fs::path& keepDir) {
    std::error_code ec;
    std::vector<std::pair<fs::file_time_type, fs::path>> dirs;
    for (const auto& entry : fs::directory_iterator(cacheRoot, ec)) {
        if (ec) break;
        if (!entry.is_directory(ec)) continue;
        dirs.emplace_back(entry.last_write_time(ec), entry.path());
    }
    constexpr size_t kMaxCacheDirs = 40;
    constexpr size_t kTargetCacheDirs = 32;
    if (dirs.size() <= kMaxCacheDirs) return;

    std::sort(dirs.begin(), dirs.end(), [](const auto& a, const auto& b) {
        return a.first < b.first;
    });
    size_t toRemove = dirs.size() - kTargetCacheDirs;
    for (const auto& [_, p] : dirs) {
        if (toRemove == 0) break;
        if (p == keepDir) continue;
        fs::remove_all(p, ec);
        --toRemove;
    }
}

void TerminateActiveChildProcess() {
    std::lock_guard<std::mutex> lock(g_ms.procMutex);
    if (g_ms.cancelEvent) {
        SetEvent(g_ms.cancelEvent);
    }
    if (g_ms.activeProcess) {
        TerminateProcess(g_ms.activeProcess, 1);
    }
}

bool RunMuseScoreBatchJob(const std::wstring& exePath,
                          const fs::path& inputFile,
                          const fs::path& outPdf,
                          const fs::path& outMpos,
                          const fs::path& outSpos,
                          bool exportPdf,
                          uint64_t reqId,
                          std::string& outError) {
    const fs::path dir = outMpos.parent_path();
    std::error_code ec;
    fs::create_directories(dir, ec);

    const fs::path tmpPdf = dir / L"score_tmp.pdf";
    const fs::path tmpMpos = dir / L"score_tmp.mpos";
    const fs::path tmpSpos = dir / L"score_tmp.spos";
    const fs::path jobFile = dir / L"job.json";

    if (exportPdf) fs::remove(tmpPdf, ec);
    fs::remove(tmpMpos, ec);
    fs::remove(tmpSpos, ec);

    std::string outArr;
    if (exportPdf) {
        outArr += "\"" + JsonEscapeUtf8(ReaperBridge::WideToUtf8(tmpPdf.wstring())) + "\",";
    }
    outArr += "\"" + JsonEscapeUtf8(ReaperBridge::WideToUtf8(tmpMpos.wstring())) + "\",";
    outArr += "\"" + JsonEscapeUtf8(ReaperBridge::WideToUtf8(tmpSpos.wstring())) + "\"";

    const std::string jobJson =
        "[{\"in\":\"" + JsonEscapeUtf8(ReaperBridge::WideToUtf8(inputFile.wstring())) +
        "\",\"out\":[" + outArr + "]}]\n";

    if (!WriteStringToFile(jobFile, jobJson)) {
        outError = "写入 MuseScore 任务文件失败。";
        return false;
    }

    // -F 跳过用户自定义插件/界面配置加快无头启动，-f 跳过版本兼容弹窗
    std::wstring cmdLine = L"\"" + exePath + L"\" -F -f -j \"" + jobFile.wstring() + L"\"";
    std::vector<wchar_t> cmdBuf(cmdLine.begin(), cmdLine.end());
    cmdBuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};

    HANDLE cancelEvt = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_ms.procMutex);
        cancelEvt = EnsureCancelEventLocked();
        if (cancelEvt) ResetEvent(cancelEvt);
    }

    const bool reaperPlaying = (GetPlayStateEx && (GetPlayStateEx(nullptr) & 1) != 0);
    const DWORD prioClass = reaperPlaying ? BELOW_NORMAL_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS;
    if (!CreateProcessW(exePath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                        CREATE_NO_WINDOW | prioClass, nullptr,
                        dir.wstring().c_str(), &si, &pi)) {
        outError = "无法启动 MuseScore 4 进程。";
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(g_ms.procMutex);
        g_ms.activeProcess = pi.hProcess;
        if (g_ms.stopping || g_ms.latestRequestId.load(std::memory_order_acquire) != reqId) {
            if (cancelEvt) SetEvent(cancelEvt);
        }
    }

    constexpr DWORD kTimeoutMs = 90000;
    bool cancelled = false;
    bool timedOut = false;

    if (cancelEvt) {
        HANDLE handles[2] = {pi.hProcess, cancelEvt};
        const DWORD wr = WaitForMultipleObjects(2, handles, FALSE, kTimeoutMs);
        if (wr == WAIT_OBJECT_0 + 1) {
            cancelled = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
        } else if (wr == WAIT_TIMEOUT) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
        }
    } else {
        const DWORD wr = WaitForSingleObject(pi.hProcess, kTimeoutMs);
        if (wr == WAIT_TIMEOUT) {
            timedOut = true;
            TerminateProcess(pi.hProcess, 1);
            WaitForSingleObject(pi.hProcess, 1000);
        }
    }

    DWORD exitCode = 1;
    GetExitCodeProcess(pi.hProcess, &exitCode);

    {
        std::lock_guard<std::mutex> lock(g_ms.procMutex);
        if (g_ms.activeProcess == pi.hProcess) g_ms.activeProcess = nullptr;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);

    if (cancelled || g_ms.stopping || g_ms.latestRequestId.load(std::memory_order_acquire) != reqId) {
        if (exportPdf) fs::remove(tmpPdf, ec);
        fs::remove(tmpMpos, ec);
        fs::remove(tmpSpos, ec);
        outError = "任务已取消。";
        return false;
    }
    if (timedOut) {
        outError = "MuseScore 4 导出超时。";
        return false;
    }
    if (exitCode != 0 || (exportPdf && !FileExistsNonEmpty(tmpPdf))) {
        outError = "MuseScore 4 导出失败。";
        return false;
    }

    if (exportPdf) {
        if (!MoveFileExW(tmpPdf.c_str(), outPdf.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            outError = "保存 PDF 缓存失败。";
            return false;
        }
    }
    if (FileExistsNonEmpty(tmpMpos)) {
        MoveFileExW(tmpMpos.c_str(), outMpos.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    if (FileExistsNonEmpty(tmpSpos)) {
        MoveFileExW(tmpSpos.c_str(), outSpos.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    }
    fs::remove(jobFile, ec);
    return true;
}

void DispatchResultToUi(uint64_t reqId, MuseScoreRenderResult res) {
    std::function<void(MuseScoreRenderResult)> cb;
    {
        std::lock_guard<std::mutex> lock(g_ms.mutex);
        if (g_ms.stopping) return;
        if (g_ms.latestRequestId.load(std::memory_order_acquire) != reqId) return;
        if (g_ms.activeJobReqId == reqId) cb = g_ms.activeJobOnDone;
    }
    if (!cb) return;
    auto payload = std::make_shared<MuseScoreRenderResult>(std::move(res));
    ReaperBridge::PostUiTask([cb = std::move(cb), payload = std::move(payload)]() mutable {
        cb(std::move(*payload));
    });
}

void ExecuteRenderJobOnWorker(RenderJob job) {
    MuseScoreRenderResult res;
    res.requestId = job.requestId;
    res.sourceMode = job.isSnapshot ? "reaper_midi" : "file";
    res.sourcePath = job.sourcePath;

    const std::wstring exePath = MuseScoreBackend::FindMuseScoreExe();
    fs::path inputPath;
    std::string cacheKey;
    std::string xmlText;
    bool directPdfInput = false;
    std::wstring companionPdfPath;
    std::wstring companionScorePath;

    if (job.isSnapshot) {
        if (exePath.empty()) {
            res.error = "未找到 MuseScore 4。";
        } else {
            xmlText = MuseScoreBackend::BuildMusicXmlFromSnapshot(job.snapshot);
            if (xmlText.empty()) {
                res.error = "当前轨道无可导出的乐谱数据。";
            } else {
                cacheKey = MuseScoreBackend::ComputeXmlCacheKey(xmlText, job.snapshot.title);
                const fs::path cacheDir = fs::path(MuseScoreBackend::CacheRootDir()) / ReaperBridge::Utf8ToWide(cacheKey);
                inputPath = cacheDir / L"reaper_export.musicxml";
            }
        }
    } else {
        if (!FileExistsNonEmpty(fs::path(job.sourcePath))) {
            res.error = "找不到源乐谱文件。";
        } else {
            cacheKey = MuseScoreBackend::ComputeFileCacheKey(job.sourcePath);
            directPdfInput = IsPdfPath(job.sourcePath);
            if (directPdfInput) {
                companionPdfPath = job.sourcePath;
                companionScorePath = MuseScoreBackend::FindMatchingCompanionScore(job.sourcePath);
                inputPath = companionScorePath.empty() ? fs::path() : fs::path(companionScorePath);
            } else {
                inputPath = fs::path(job.sourcePath);
                if (!job.forceRerender) {
                    companionPdfPath = MuseScoreBackend::FindMatchingCompanionPdf(job.sourcePath);
                }
            }
        }
    }

    if (res.error.empty() && !cacheKey.empty()) {
        res.cacheKey = cacheKey;
        const fs::path cacheDir = fs::path(MuseScoreBackend::CacheRootDir()) / ReaperBridge::Utf8ToWide(cacheKey);
        const fs::path pdfPath = cacheDir / L"score.pdf";
        const fs::path mposPath = cacheDir / L"score.mpos";
        const fs::path sposPath = cacheDir / L"score.spos";

        const bool hasCachedPdf = FileExistsNonEmpty(pdfPath);
        const bool hasCachedMpos = FileExistsNonEmpty(mposPath);
        const bool fullCacheHit = !job.forceRerender && hasCachedPdf && (hasCachedMpos || (directPdfInput && companionScorePath.empty()));

        if (fullCacheHit) {
            res.fromCache = true;
            res.pdfPath = pdfPath.wstring();
            if (hasCachedMpos && !TryGetMemPosCache(cacheKey, res.posMap)) {
                std::string mposXml, sposXml;
                ReadFileToString(mposPath, mposXml);
                ReadFileToString(sposPath, sposXml);
                MuseScoreBackend::ParsePositionsXml(mposXml, sposXml, res.posMap);
                PutMemPosCache(cacheKey, res.posMap);
            }
            res.ok = true;
            DispatchResultToUi(job.requestId, std::move(res));
            return;
        }

        // 两阶段秒开：存在同目录最新 PDF 或用户直接关联 PDF 时，先复制到本地缓存并 20ms 内立即可视，后台仅补导 mpos/spos
        bool pdfAlreadyReady = false;
        if (!job.isSnapshot && !companionPdfPath.empty()) {
            if (CopyFileToLocalCache(fs::path(companionPdfPath), pdfPath)) {
                pdfAlreadyReady = true;
                MuseScoreRenderResult preview = res;
                preview.ok = true;
                preview.pdfPath = pdfPath.wstring();
                preview.pdfOnlyPreview = (!inputPath.empty() && !exePath.empty());
                DispatchResultToUi(job.requestId, std::move(preview));
                if (inputPath.empty() || exePath.empty()) {
                    PruneDiskCacheIfNeeded(fs::path(MuseScoreBackend::CacheRootDir()), cacheDir);
                    return;
                }
            }
        }

        if (exePath.empty()) {
            res.error = "未找到 MuseScore 4。";
        } else if (job.isSnapshot && !WriteStringToFile(inputPath, xmlText)) {
            res.error = "写入临时 MusicXML 失败。";
        } else if (!inputPath.empty()) {
            std::string err;
            const bool needExportPdf = !pdfAlreadyReady;
            if (RunMuseScoreBatchJob(exePath, inputPath, pdfPath, mposPath, sposPath, needExportPdf, job.requestId, err)) {
                res.pdfPath = pdfPath.wstring();
                std::string mposXml, sposXml;
                ReadFileToString(mposPath, mposXml);
                ReadFileToString(sposPath, sposXml);
                MuseScoreBackend::ParsePositionsXml(mposXml, sposXml, res.posMap);
                PutMemPosCache(cacheKey, res.posMap);
                PruneDiskCacheIfNeeded(fs::path(MuseScoreBackend::CacheRootDir()), cacheDir);
                res.ok = true;
            } else {
                res.error = err;
            }
        }
    }

    if (!res.ok && res.error == "任务已取消。") return;
    DispatchResultToUi(job.requestId, std::move(res));
}

void WorkerLoop() {
    while (true) {
        RenderJob job;
        {
            std::unique_lock<std::mutex> lock(g_ms.mutex);
            g_ms.cv.wait(lock, []() { return g_ms.stopping || g_ms.hasPending; });
            if (g_ms.stopping) break;
            job = std::move(g_ms.pendingJob);
            g_ms.hasPending = false;
            g_ms.activeJobReqId = job.requestId;
            g_ms.activeJobIsSnapshot = job.isSnapshot;
            g_ms.activeJobSourcePath = job.sourcePath;
            g_ms.activeJobOnDone = std::move(job.onDone);
            g_ms.rendering.store(true, std::memory_order_release);
        }

        ExecuteRenderJobOnWorker(std::move(job));

        {
            std::lock_guard<std::mutex> lock(g_ms.mutex);
            g_ms.activeJobReqId = 0;
            g_ms.activeJobIsSnapshot = false;
            g_ms.activeJobSourcePath.clear();
            g_ms.activeJobOnDone = nullptr;
            if (!g_ms.hasPending) {
                g_ms.rendering.store(false, std::memory_order_release);
            }
        }
    }
    g_ms.rendering.store(false, std::memory_order_release);
}

void EnsureWorkerStartedLocked() {
    if (!g_ms.workerStarted && !g_ms.stopping) {
        g_ms.workerStarted = true;
        g_ms.worker = std::thread(WorkerLoop);
    }
}

} // namespace

// ============================================================================
// MuseScorePositionMap 坐标换算与系统行聚合
// ============================================================================
double MuseScorePositionMap::ResolveUnitsPerDip(double firstPageWidthDip, double firstPageHeightDip) const noexcept {
    if (firstPageWidthDip <= 1.0 || firstPageHeightDip <= 1.0) return 150.0;
    if (maxRawX > firstPageWidthDip * 80.0 || maxRawY > firstPageHeightDip * 80.0) {
        return 150.0; // MuseScore 4: 14400 units/inch -> 14400 / 96 DIP = 150.0
    }
    if (maxRawX > firstPageWidthDip * 20.0 || maxRawY > firstPageHeightDip * 20.0) {
        return 37.5;  // MuseScore 3: 3600 units/inch -> 3600 / 96 DIP = 37.5
    }
    return 1.0;
}

void MuseScorePositionMap::NormalizeToPageDips(const std::vector<std::pair<float, float>>& pageSizesDip) {
    systems.clear();
    if (measures.empty() || pageSizesDip.empty()) return;

    const double refW = static_cast<double>(pageSizesDip.front().first);
    const double refH = static_cast<double>(pageSizesDip.front().second);
    unitsPerDip = ResolveUnitsPerDip(refW, refH);
    const double inv = 1.0 / (std::max)(1e-3, unitsPerDip);

    for (auto& m : measures) {
        const size_t pIdx = static_cast<size_t>(std::clamp(m.page, 0, static_cast<int>(pageSizesDip.size()) - 1));
        const double pw = static_cast<double>(pageSizesDip[pIdx].first);
        const double ph = static_cast<double>(pageSizesDip[pIdx].second);
        m.page = static_cast<int>(pIdx);
        m.xDip = std::clamp(m.rawX * inv, 0.0, pw);
        m.yDip = std::clamp(m.rawY * inv, 0.0, ph);
        m.wDip = std::clamp(m.rawSx * inv, 1.0, (std::max)(1.0, pw - m.xDip));
        m.hDip = std::clamp(m.rawSy * inv, 4.0, (std::max)(4.0, ph - m.yDip));
    }

    for (size_t mi = 0; mi < segmentsByMeasure.size(); ++mi) {
        auto& segs = segmentsByMeasure[mi];
        for (auto& s : segs) {
            s.xDip = s.rawX * inv;
            s.wDip = (std::max)(0.0, s.rawSx * inv);
        }
        std::sort(segs.begin(), segs.end(), [](const PdfSegmentPos& a, const PdfSegmentPos& b) {
            if (std::abs(a.relU - b.relU) > 1e-4) return a.relU < b.relU;
            return a.xDip < b.xDip;
        });
    }

    // 聚合同页同一谱行（System），用于自动滚屏与下一行预判
    for (const auto& m : measures) {
        const double mTop = m.yDip;
        const double mBot = m.yDip + m.hDip;
        if (!systems.empty() && systems.back().page == m.page) {
            auto& cur = systems.back();
            const double overlap = (std::min)(cur.bottomDip, mBot) - (std::max)(cur.topDip, mTop);
            if (overlap >= -10.0) {
                cur.topDip = (std::min)(cur.topDip, mTop);
                cur.bottomDip = (std::max)(cur.bottomDip, mBot);
                cur.lastMeasure = m.measureIndex;
                continue;
            }
        }
        systems.push_back(PdfSystemRow{m.page, mTop, mBot, m.measureIndex, m.measureIndex});
    }
}

// ============================================================================
// MuseScoreBackend 公共接口
// ============================================================================
std::wstring MuseScoreBackend::FindMuseScoreExe() {
    {
        std::lock_guard<std::mutex> lock(g_ms.exeMutex);
        if (g_ms.exeProbed && !g_ms.cachedExe.empty() && FileExistsNonEmpty(fs::path(g_ms.cachedExe))) {
            return g_ms.cachedExe;
        }
    }

    std::vector<fs::path> candidates;
    const std::string configured = StateStore::GetString("score_musescore_exe");
    if (!configured.empty()) {
        candidates.emplace_back(ReaperBridge::Utf8ToWide(configured));
    }

    const std::wstring pf = GetEnvW(L"ProgramFiles");
    const std::wstring pf86 = GetEnvW(L"ProgramFiles(x86)");
    const std::wstring localApp = GetEnvW(L"LOCALAPPDATA");

    if (!pf.empty()) {
        candidates.emplace_back(fs::path(pf) / L"MuseScore 4" / L"bin" / L"MuseScore4.exe");
        candidates.emplace_back(fs::path(pf) / L"MuseScore 4" / L"bin" / L"musescore.exe");
    }
    if (!pf86.empty()) {
        candidates.emplace_back(fs::path(pf86) / L"MuseScore 4" / L"bin" / L"MuseScore4.exe");
    }
    if (!localApp.empty()) {
        candidates.emplace_back(fs::path(localApp) / L"Programs" / L"MuseScore 4" / L"bin" / L"MuseScore4.exe");
    }

    for (const wchar_t* appPathKey : {
             L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\MuseScore4.exe",
             L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\musescore.exe"}) {
        const std::wstring regExe = QueryRegistryStringW(HKEY_LOCAL_MACHINE, appPathKey, nullptr);
        if (!regExe.empty()) candidates.emplace_back(regExe);
        const std::wstring regUserExe = QueryRegistryStringW(HKEY_CURRENT_USER, appPathKey, nullptr);
        if (!regUserExe.empty()) candidates.emplace_back(regUserExe);
    }

    for (const auto& c : candidates) {
        if (FileExistsNonEmpty(c)) {
            std::lock_guard<std::mutex> lock(g_ms.exeMutex);
            g_ms.exeProbed = true;
            g_ms.cachedExe = c.wstring();
            return g_ms.cachedExe;
        }
    }

    for (const wchar_t* binName : {L"MuseScore4.exe", L"mscore.exe", L"musescore.exe"}) {
        wchar_t foundBuf[MAX_PATH * 4] = {};
        if (SearchPathW(nullptr, binName, nullptr, static_cast<DWORD>(std::size(foundBuf)), foundBuf, nullptr) > 0) {
            std::lock_guard<std::mutex> lock(g_ms.exeMutex);
            g_ms.exeProbed = true;
            g_ms.cachedExe = foundBuf;
            return g_ms.cachedExe;
        }
    }

    std::lock_guard<std::mutex> lock(g_ms.exeMutex);
    g_ms.exeProbed = true;
    g_ms.cachedExe.clear();
    return {};
}

bool MuseScoreBackend::IsAvailable() {
    return !FindMuseScoreExe().empty();
}

std::wstring MuseScoreBackend::CacheRootDir() {
    const std::wstring localApp = GetEnvW(L"LOCALAPPDATA");
    fs::path base = !localApp.empty() ? (fs::path(localApp) / L"ReaperModFramework" / L"score_cache")
                                      : (fs::temp_directory_path() / L"ReaperModFramework" / L"score_cache");
    std::error_code ec;
    fs::create_directories(base, ec);
    return base.wstring();
}

std::string MuseScoreBackend::ComputeFileCacheKey(const std::wstring& sourcePath) {
    std::error_code ec;
    const fs::path p(sourcePath);
    const auto sz = fs::file_size(p, ec);
    const auto wt = fs::last_write_time(p, ec).time_since_epoch().count();
    std::string material = "file_v1|";
    material += ReaperBridge::WideToUtf8(sourcePath);
    material += "|";
    material += std::to_string(sz);
    material += "|";
    material += std::to_string(wt);
    return "f_" + HashPairHex(material);
}

std::string MuseScoreBackend::ComputeXmlCacheKey(const std::string& xmlUtf8, const std::string& tag) {
    std::string material = "xml_v1|" + tag + "|";
    material.append(xmlUtf8);
    return "x_" + HashPairHex(material);
}

std::wstring MuseScoreBackend::FindMatchingCompanionPdf(const std::wstring& sourcePath) {
    if (sourcePath.empty()) return {};
    const fs::path src(sourcePath);
    if (IsPdfPath(sourcePath)) return FileExistsNonEmpty(src) ? sourcePath : std::wstring();
    const fs::path cand = src.parent_path() / (src.stem().wstring() + L".pdf");
    if (!FileExistsNonEmpty(cand)) return {};
    std::error_code ec1, ec2;
    const auto srcTime = fs::last_write_time(src, ec1);
    const auto pdfTime = fs::last_write_time(cand, ec2);
    // 仅当同名 PDF 不早于源文件（容忍 2 秒文件系统时间戳误差）时复用，防止展示过期乐谱
    if (!ec1 && !ec2 && pdfTime + std::chrono::seconds(2) < srcTime) {
        return {};
    }
    return cand.wstring();
}

std::wstring MuseScoreBackend::FindMatchingCompanionScore(const std::wstring& pdfPath) {
    if (pdfPath.empty()) return {};
    const fs::path p(pdfPath);
    const fs::path dir = p.parent_path();
    const std::wstring stem = p.stem().wstring();
    for (const wchar_t* ext : {L".mscz", L".mscx", L".musicxml", L".mxl", L".xml"}) {
        const fs::path cand = dir / (stem + ext);
        if (FileExistsNonEmpty(cand)) return cand.wstring();
    }
    return {};
}

bool MuseScoreBackend::ParsePositionsXml(const std::string& mposXml,
                                         const std::string& sposXml,
                                         MuseScorePositionMap& outMap) {
    outMap = {};
    if (mposXml.empty()) return false;

    std::vector<RawPosElement> mEls;
    std::vector<RawPosEvent> mEvs;
    ParsePosFileRaw(mposXml, mEls, mEvs);
    if (mEls.empty()) return false;

    std::sort(mEls.begin(), mEls.end(), [](const RawPosElement& a, const RawPosElement& b) {
        return a.id < b.id;
    });

    // 记录每个小节首次出现时的起止时间（ms）
    std::unordered_map<int, std::pair<int, int>> measureTimeMs;
    std::vector<int> durSamples;
    for (size_t i = 0; i < mEvs.size(); ++i) {
        const int id = mEvs[i].elid;
        const int t0 = mEvs[i].positionMs;
        const int t1 = (i + 1 < mEvs.size()) ? mEvs[i + 1].positionMs : -1;
        if (t1 > t0) durSamples.push_back(t1 - t0);
        if (measureTimeMs.find(id) == measureTimeMs.end()) {
            measureTimeMs[id] = {t0, (t1 > t0) ? t1 : t0};
        }
    }
    int fallbackMeasureMs = 2000;
    if (!durSamples.empty()) {
        std::sort(durSamples.begin(), durSamples.end());
        fallbackMeasureMs = (std::max)(200, durSamples[durSamples.size() / 2]);
    }

    outMap.measures.reserve(mEls.size());
    for (const auto& el : mEls) {
        PdfMeasurePos mp;
        mp.measureIndex = static_cast<int>(outMap.measures.size());
        mp.page = (std::max)(0, el.page);
        mp.rawX = el.x;
        mp.rawY = el.y;
        mp.rawSx = el.sx;
        mp.rawSy = el.sy;
        if (auto it = measureTimeMs.find(el.id); it != measureTimeMs.end()) {
            mp.startMs = it->second.first;
            mp.endMs = (it->second.second > it->second.first) ? it->second.second : (it->second.first + fallbackMeasureMs);
        } else {
            mp.startMs = mp.measureIndex * fallbackMeasureMs;
            mp.endMs = mp.startMs + fallbackMeasureMs;
        }
        outMap.maxRawX = (std::max)(outMap.maxRawX, el.x + el.sx);
        outMap.maxRawY = (std::max)(outMap.maxRawY, el.y + el.sy);
        outMap.measures.push_back(mp);
    }

    outMap.segmentsByMeasure.resize(outMap.measures.size());

    if (!sposXml.empty()) {
        std::vector<RawPosElement> sEls;
        std::vector<RawPosEvent> sEvs;
        ParsePosFileRaw(sposXml, sEls, sEvs);

        std::unordered_map<int, int> segFirstMs;
        for (const auto& ev : sEvs) {
            if (segFirstMs.find(ev.elid) == segFirstMs.end()) {
                segFirstMs[ev.elid] = ev.positionMs;
            }
        }

        // 若最后一个小节的 endMs 是估算值，尝试用其内部最大 segment 时间校准
        if (!outMap.measures.empty() && !sEvs.empty()) {
            auto& lastM = outMap.measures.back();
            const int maxSegMs = sEvs.back().positionMs;
            if (maxSegMs > lastM.startMs && maxSegMs >= lastM.endMs) {
                lastM.endMs = maxSegMs + (std::max)(250, fallbackMeasureMs / 4);
            }
        }

        // 按页索引小节，将 segment 归属匹配复杂度从 O(S * M) 降至 O(S * barsPerPage)
        std::unordered_map<int, std::vector<size_t>> measuresByPage;
        for (size_t mi = 0; mi < outMap.measures.size(); ++mi) {
            measuresByPage[outMap.measures[mi].page].push_back(mi);
        }

        for (const auto& se : sEls) {
            auto pageIt = measuresByPage.find(se.page);
            if (pageIt == measuresByPage.end()) continue;
            const int segMs = segFirstMs.count(se.id) ? segFirstMs[se.id] : -1;
            int bestMi = -1;
            double bestDist = 1e18;

            for (size_t mi : pageIt->second) {
                const auto& m = outMap.measures[mi];
                const double xTol = (std::max)(400.0, m.rawSx * 0.04);
                const double yTol = (std::max)(600.0, m.rawSy * 0.25);
                const bool inX = (se.x >= m.rawX - xTol && se.x <= m.rawX + m.rawSx + xTol);
                const bool inY = (se.y + se.sy >= m.rawY - yTol && se.y <= m.rawY + m.rawSy + yTol);
                if (!inX || !inY) continue;

                double score = 0.0;
                if (segMs >= 0 && m.endMs > m.startMs) {
                    if (segMs >= m.startMs - 5 && segMs < m.endMs + 5) {
                        score = 0.0;
                    } else {
                        score = 1e6 + std::abs(segMs - m.startMs);
                    }
                }
                const double dy = std::abs((se.y + se.sy * 0.5) - (m.rawY + m.rawSy * 0.5));
                score += dy;
                if (score < bestDist) {
                    bestDist = score;
                    bestMi = static_cast<int>(mi);
                }
            }

            if (bestMi < 0) continue;
            const auto& m = outMap.measures[static_cast<size_t>(bestMi)];
            double relU = 0.0;
            if (segMs >= 0 && m.endMs > m.startMs && segMs >= m.startMs - 5 && segMs <= m.endMs + 5) {
                relU = std::clamp(static_cast<double>(segMs - m.startMs) / static_cast<double>(m.endMs - m.startMs), 0.0, 1.0);
            } else if (m.rawSx > 1.0) {
                relU = std::clamp((se.x - m.rawX) / m.rawSx, 0.0, 1.0);
            }

            PdfSegmentPos sp;
            sp.measureIndex = bestMi;
            sp.page = m.page;
            sp.rawX = se.x;
            sp.rawY = se.y;
            sp.rawSx = se.sx;
            sp.rawSy = se.sy;
            sp.relU = relU;
            sp.positionMs = segMs;
            outMap.segmentsByMeasure[static_cast<size_t>(bestMi)].push_back(sp);
        }
    }

    return true;
}

bool MuseScoreBackend::TryLoadCachedByKey(const std::string& cacheKey,
                                          const std::wstring& sourcePath,
                                          const std::string& sourceMode,
                                          MuseScoreRenderResult& out) {
    out = {};
    if (cacheKey.empty()) return false;
    const fs::path dir = fs::path(CacheRootDir()) / ReaperBridge::Utf8ToWide(cacheKey);
    const fs::path pdfPath = dir / L"score.pdf";
    const fs::path mposPath = dir / L"score.mpos";
    const fs::path sposPath = dir / L"score.spos";
    if (!FileExistsNonEmpty(pdfPath)) return false;
    const bool hasMpos = FileExistsNonEmpty(mposPath);
    // 非纯 PDF 文件（或带同目录原谱的 PDF）需有 mpos 才视为完整缓存，避免跳过后台坐标补齐
    if (!hasMpos && (!IsPdfPath(sourcePath) || !FindMatchingCompanionScore(sourcePath).empty())) {
        return false;
    }

    if (hasMpos && !TryGetMemPosCache(cacheKey, out.posMap)) {
        std::string mposXml, sposXml;
        ReadFileToString(mposPath, mposXml);
        ReadFileToString(sposPath, sposXml);
        ParsePositionsXml(mposXml, sposXml, out.posMap);
        PutMemPosCache(cacheKey, out.posMap);
    }

    out.ok = true;
    out.fromCache = true;
    out.pdfPath = pdfPath.wstring();
    out.sourcePath = sourcePath;
    out.cacheKey = cacheKey;
    out.sourceMode = sourceMode;
    return true;
}

bool MuseScoreBackend::TryLoadCachedFile(const std::wstring& sourcePath, MuseScoreRenderResult& out) {
    if (sourcePath.empty() || !FileExistsNonEmpty(fs::path(sourcePath))) return false;
    const std::string key = ComputeFileCacheKey(sourcePath);
    return TryLoadCachedByKey(key, sourcePath, "file", out);
}

// ============================================================================
// REAPER 实时快照 -> 高质量 MusicXML 4.0 反导出
// ============================================================================
std::string MuseScoreBackend::BuildMusicXmlFromSnapshot(const MusicXmlExportDoc& doc) {
    if (doc.Empty()) return {};

    const int tpq = (std::max)(1, doc.tpq);
    const int numMeasures = static_cast<int>(doc.measures.size());

    auto toDiv = [&](int ticks) noexcept -> int {
        return static_cast<int>(std::llround(static_cast<double>(ticks) * static_cast<double>(kXmlDivisions) / static_cast<double>(tpq)));
    };

    // 预计算每小节长度（以 kXmlDivisions 为单位）与去重后的和弦 / 段落标记
    std::vector<int> measStartDiv(static_cast<size_t>(numMeasures), 0);
    std::vector<int> measLenDiv(static_cast<size_t>(numMeasures), kXmlDivisions * 4);
    int runningDiv = 0;
    for (int mi = 0; mi < numMeasures; ++mi) {
        const auto& m = doc.measures[static_cast<size_t>(mi)];
        measStartDiv[static_cast<size_t>(mi)] = runningDiv;
        const int nominal = (std::max)(kXmlDivisions / 2, (kXmlDivisions * 4 * (std::max)(1, m.num)) / (std::max)(1, m.den));
        const int actual = toDiv(m.endTick - m.startTick);
        measLenDiv[static_cast<size_t>(mi)] = (std::abs(actual - nominal) <= 24) ? nominal : (std::max)(kXmlDivisions / 2, SnapDivToGrid(actual));
        runningDiv += measLenDiv[static_cast<size_t>(mi)];
    }

    // 和弦按小节分组并去重（消除同位置或连续相同和弦叠印）
    std::vector<std::vector<std::pair<int, std::string>>> chordsByMeasure(static_cast<size_t>(numMeasures));
    {
        std::vector<ScoreChordSymbol> sorted = doc.chords;
        std::sort(sorted.begin(), sorted.end(), [](const ScoreChordSymbol& a, const ScoreChordSymbol& b) {
            return a.tick < b.tick;
        });
        std::string lastSym;
        int lastTick = -100000;
        for (const auto& ch : sorted) {
            if (ch.symbol.empty() || ch.measureIndex < 0 || ch.measureIndex >= numMeasures) continue;
            if (std::abs(ch.tick - lastTick) <= tpq / 8) continue;
            if (ch.symbol == lastSym && std::abs(ch.tick - lastTick) <= tpq * 4) continue;
            const auto& m = doc.measures[static_cast<size_t>(ch.measureIndex)];
            const int relD = std::clamp(SnapDivToGrid(toDiv(ch.tick - m.startTick)), 0, measLenDiv[static_cast<size_t>(ch.measureIndex)] - 1);
            chordsByMeasure[static_cast<size_t>(ch.measureIndex)].emplace_back(relD, ch.symbol);
            lastSym = ch.symbol;
            lastTick = ch.tick;
        }
    }

    // 预计算每个小节开头继承的和弦，保证 findActiveChordAt 恒为 O(1)
    std::vector<std::string> inheritedChordAtMeasureStart(static_cast<size_t>(numMeasures));
    {
        std::string cur;
        for (int mi = 0; mi < numMeasures; ++mi) {
            inheritedChordAtMeasureStart[static_cast<size_t>(mi)] = cur;
            const auto& list = chordsByMeasure[static_cast<size_t>(mi)];
            if (!list.empty()) cur = list.back().second;
        }
    }

    auto findActiveChordAt = [&](int mi, int relDiv) -> const std::string& {
        const auto& list = chordsByMeasure[static_cast<size_t>(mi)];
        for (auto it = list.rbegin(); it != list.rend(); ++it) {
            if (it->first <= relDiv + 20) return it->second;
        }
        return inheritedChordAtMeasureStart[static_cast<size_t>(mi)];
    };

    std::vector<std::vector<std::pair<int, std::string>>> markersByMeasure(static_cast<size_t>(numMeasures));
    std::vector<bool> doubleBarAfterMeasure(static_cast<size_t>(numMeasures), false);
    for (const auto& mk : doc.markers) {
        if (mk.name.empty() || mk.measureIndex < 0 || mk.measureIndex >= numMeasures) continue;
        const auto& m = doc.measures[static_cast<size_t>(mk.measureIndex)];
        const int relD = std::clamp(SnapDivToGrid(toDiv(mk.tick - m.startTick)), 0, measLenDiv[static_cast<size_t>(mk.measureIndex)] - 1);
        markersByMeasure[static_cast<size_t>(mk.measureIndex)].emplace_back(relD, mk.name);
        if (mk.measureIndex > 0 && relD == 0) {
            doubleBarAfterMeasure[static_cast<size_t>(mk.measureIndex - 1)] = true;
        }
    }

    std::ostringstream os;
    os << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
       << "<!DOCTYPE score-partwise PUBLIC \"-//Recordare//DTD MusicXML 4.0 Partwise//EN\" \"http://www.musicxml.org/dtds/partwise.dtd\">\n"
       << "<score-partwise version=\"4.0\">\n";

    if (!doc.title.empty()) {
        os << "  <work><work-title>" << XmlEscape(doc.title) << "</work-title></work>\n";
    }
    os << "  <identification>\n"
       << "    <encoding><software>ReaperModFramework</software></encoding>\n"
       << "  </identification>\n"
       << "  <defaults>\n"
       << "    <scaling><millimeters>7.0</millimeters><tenths>40</tenths></scaling>\n"
       << "    <page-layout>\n"
       << "      <page-height>1697.14</page-height>\n"
       << "      <page-width>1200.00</page-width>\n"
       << "      <page-margins type=\"both\">\n"
       << "        <left-margin>85.71</left-margin>\n"
       << "        <right-margin>85.71</right-margin>\n"
       << "        <top-margin>85.71</top-margin>\n"
       << "        <bottom-margin>85.71</bottom-margin>\n"
       << "      </page-margins>\n"
       << "    </page-layout>\n"
       << "    <word-font font-family=\"Edwin\" font-size=\"10\"/>\n"
       << "    <lyric-font font-family=\"SimSun\" font-size=\"10\"/>\n"
       << "  </defaults>\n";

    // Part list
    os << "  <part-list>\n";
    for (size_t ti = 0; ti < doc.tracks.size(); ++ti) {
        const auto& tr = doc.tracks[ti];
        const std::string pid = "P" + std::to_string(ti + 1);
        os << "    <score-part id=\"" << pid << "\">\n"
           << "      <part-name>" << XmlEscape(tr.name.empty() ? ("Part " + std::to_string(ti + 1)) : tr.name) << "</part-name>\n"
           << "      <part-abbreviation>" << XmlEscape(tr.name.empty() ? pid : tr.name) << "</part-abbreviation>\n"
           << "    </score-part>\n";
    }
    os << "  </part-list>\n";

    struct SegNote {
        int relStart = 0;
        int dur = 0;
        int midi = 60;
        int staff = 0;
        bool isGrace = false;
        bool tieStart = false;
        bool tieStop = false;
        std::string lyric;
        std::string finger;
    };

    for (size_t ti = 0; ti < doc.tracks.size(); ++ti) {
        const auto& tr = doc.tracks[ti];
        const std::string pid = "P" + std::to_string(ti + 1);
        const int staffCount = tr.isGrandStaff ? 2 : 1;
        os << "  <part id=\"" << pid << "\">\n";

        // 预先将本轨道音符量化并切分到各个小节（二分查找 O(log M)，自动添加跨小节延音线）
        std::vector<std::vector<SegNote>> notesByMeasure(static_cast<size_t>(numMeasures));
        auto snapAbsToMeasureDiv = [&](int rawTick, int /*hintMi*/) -> std::pair<int, int> {
            int mi = 0;
            if (rawTick <= doc.measures.front().startTick) {
                mi = 0;
            } else if (rawTick >= doc.measures.back().endTick) {
                mi = numMeasures - 1;
            } else {
                auto it = std::upper_bound(
                    doc.measures.begin(), doc.measures.end(), rawTick,
                    [](int t, const MusicXmlExportMeasure& mm) { return t < mm.endTick; });
                mi = (it == doc.measures.end()) ? (numMeasures - 1)
                                                : static_cast<int>(it - doc.measures.begin());
            }
            const auto& m = doc.measures[static_cast<size_t>(mi)];
            const int mDiv = measLenDiv[static_cast<size_t>(mi)];
            const int rel = SnapDivToGrid(std::clamp(toDiv(rawTick - m.startTick), 0, mDiv));
            if (rel >= mDiv - 20 && mi + 1 < numMeasures) {
                return {mi + 1, 0};
            }
            return {mi, (std::min)(rel, mDiv)};
        };

        for (const auto& n : tr.notes) {
            if (n.measureIndex < 0 || n.measureIndex >= numMeasures) continue;
            const int st = std::clamp(n.staff, 0, staffCount - 1);
            if (n.isGrace) {
                const auto [gMi, gRel] = snapAbsToMeasureDiv(n.onsetTick, n.measureIndex);
                SegNote sn;
                sn.relStart = gRel;
                sn.dur = 0;
                sn.midi = n.midi;
                sn.staff = st;
                sn.isGrace = true;
                sn.lyric = n.lyric;
                sn.finger = n.finger;
                notesByMeasure[static_cast<size_t>(gMi)].push_back(std::move(sn));
                continue;
            }
            const auto [sMi, sRel] = snapAbsToMeasureDiv(n.onsetTick, n.measureIndex);
            const int absStartDiv = measStartDiv[static_cast<size_t>(sMi)] + sRel;
            const int rawEndTick = n.onsetTick + (std::max)(tpq / 16, n.durTick);
            const auto [eMi, eRel] = snapAbsToMeasureDiv(rawEndTick, sMi);
            int absEndDiv = measStartDiv[static_cast<size_t>(eMi)] + eRel;
            if (absEndDiv <= absStartDiv) {
                absEndDiv = absStartDiv + (std::max)(kXmlDivisions / 8, SnapDivToGrid(toDiv(n.durTick)));
            }
            absEndDiv = (std::min)(absEndDiv, runningDiv);
            if (absEndDiv <= absStartDiv) continue;

            std::vector<std::pair<int, SegNote>> pieces;
            for (int mi = sMi; mi < numMeasures; ++mi) {
                const int mS = measStartDiv[static_cast<size_t>(mi)];
                const int mE = mS + measLenDiv[static_cast<size_t>(mi)];
                if (mS >= absEndDiv) break;
                const int segS = (std::max)(absStartDiv, mS);
                const int segE = (std::min)(absEndDiv, mE);
                if (segE - segS < kXmlDivisions / 16) continue;
                SegNote sn;
                sn.relStart = segS - mS;
                sn.dur = segE - segS;
                sn.midi = n.midi;
                sn.staff = st;
                pieces.emplace_back(mi, std::move(sn));
            }
            for (size_t pi = 0; pi < pieces.size(); ++pi) {
                pieces[pi].second.tieStop = (pi > 0);
                pieces[pi].second.tieStart = (pi + 1 < pieces.size());
                if (pi == 0) {
                    pieces[pi].second.lyric = n.lyric;
                    pieces[pi].second.finger = n.finger;
                }
                notesByMeasure[static_cast<size_t>(pieces[pi].first)].push_back(std::move(pieces[pi].second));
            }
        }

        // 预索引力度与踏板到小节
        std::vector<std::vector<std::pair<int, std::string>>> dynByMeasure(static_cast<size_t>(numMeasures));
        for (const auto& [dtk, dtxt] : tr.dynamics) {
            const std::string norm = NormalizeDynamicTag(dtxt);
            if (norm.empty()) continue;
            const auto [dMi, dRel] = snapAbsToMeasureDiv(dtk, 0);
            dynByMeasure[static_cast<size_t>(dMi)].emplace_back(dRel, norm);
        }

        struct PedalEvtXml { int relDiv = 0; const char* type = "start"; };
        std::vector<std::vector<PedalEvtXml>> pedByMeasure(static_cast<size_t>(numMeasures));
        auto emitPedalStopAtAbsDiv = [&](int absDiv) {
            auto it = std::upper_bound(measStartDiv.begin(), measStartDiv.end(), absDiv);
            const int mScan = (it == measStartDiv.begin()) ? 0 : static_cast<int>((it - measStartDiv.begin()) - 1);
            const int r = std::clamp(absDiv - measStartDiv[static_cast<size_t>(mScan)], 0, measLenDiv[static_cast<size_t>(mScan)] - 1);
            pedByMeasure[static_cast<size_t>(mScan)].push_back(PedalEvtXml{r, "stop"});
        };
        if (!tr.pedals.empty()) {
            std::vector<std::pair<int, int>> peds = tr.pedals;
            std::sort(peds.begin(), peds.end());
            int prevEndAbsDiv = -10000;
            bool pedActive = false;
            for (size_t pi = 0; pi < peds.size(); ++pi) {
                const auto [sMi, sRel] = snapAbsToMeasureDiv(peds[pi].first, 0);
                const auto [eMi, eRel] = snapAbsToMeasureDiv(peds[pi].second, sMi);
                const int sAbs = measStartDiv[static_cast<size_t>(sMi)] + sRel;
                const int eAbs = measStartDiv[static_cast<size_t>(eMi)] + eRel;
                if (eAbs <= sAbs + kXmlDivisions / 8) continue;

                if (pedActive && std::abs(sAbs - prevEndAbsDiv) <= kXmlDivisions / 2) {
                    pedByMeasure[static_cast<size_t>(sMi)].push_back(PedalEvtXml{sRel, "change"});
                } else {
                    if (pedActive) emitPedalStopAtAbsDiv(prevEndAbsDiv);
                    pedByMeasure[static_cast<size_t>(sMi)].push_back(PedalEvtXml{sRel, "start"});
                }
                pedActive = true;
                prevEndAbsDiv = eAbs;
            }
            if (pedActive) emitPedalStopAtAbsDiv(prevEndAbsDiv);
        }

        auto emitClefXml = [&](const std::string& clef, int numberAttr) {
            const std::string numStr = (numberAttr > 0) ? (" number=\"" + std::to_string(numberAttr) + "\"") : "";
            if (clef == "F") {
                os << "        <clef" << numStr << "><sign>F</sign><line>4</line></clef>\n";
            } else if (clef == "F8vb") {
                os << "        <clef" << numStr << "><sign>F</sign><line>4</line><clef-octave-change>-1</clef-octave-change></clef>\n";
            } else if (clef == "G8vb") {
                os << "        <clef" << numStr << "><sign>G</sign><line>2</line><clef-octave-change>-1</clef-octave-change></clef>\n";
            } else if (clef == "G8va") {
                os << "        <clef" << numStr << "><sign>G</sign><line>2</line><clef-octave-change>1</clef-octave-change></clef>\n";
            } else if (clef == "C3") {
                os << "        <clef" << numStr << "><sign>C</sign><line>3</line></clef>\n";
            } else if (clef == "C4") {
                os << "        <clef" << numStr << "><sign>C</sign><line>4</line></clef>\n";
            } else if (clef == "PERC") {
                os << "        <clef" << numStr << "><sign>percussion</sign><line>2</line></clef>\n";
            } else {
                os << "        <clef" << numStr << "><sign>G</sign><line>2</line></clef>\n";
            }
        };

        double lastBpm = -1.0;
        for (int mi = 0; mi < numMeasures; ++mi) {
            const auto& m = doc.measures[static_cast<size_t>(mi)];
            const int mDiv = measLenDiv[static_cast<size_t>(mi)];
            const bool showTs = (mi == 0) ||
                                (m.num != doc.measures[static_cast<size_t>(mi - 1)].num ||
                                 m.den != doc.measures[static_cast<size_t>(mi - 1)].den);
            os << "    <measure number=\"" << (mi + 1) << "\">\n";

            if (mi == 0 || showTs) {
                os << "      <attributes>\n";
                if (mi == 0) {
                    os << "        <divisions>" << kXmlDivisions << "</divisions>\n"
                       << "        <key><fifths>" << std::clamp(doc.keyFifths, -7, 7) << "</fifths></key>\n";
                }
                if (showTs) {
                    os << "        <time><beats>" << m.num << "</beats><beat-type>" << m.den << "</beat-type></time>\n";
                }
                if (mi == 0) {
                    if (tr.isGrandStaff) {
                        os << "        <staves>2</staves>\n";
                        emitClefXml("G", 1);
                        emitClefXml("F", 2);
                    } else {
                        emitClefXml(tr.clef, 0);
                    }
                }
                os << "      </attributes>\n";
            }

            // 首轨输出速度记号与段落标记
            if (ti == 0) {
                if (mi == 0 || std::abs(m.bpm - lastBpm) > 0.5) {
                    lastBpm = m.bpm;
                    os << "      <direction placement=\"above\">\n"
                       << "        <direction-type><metronome><beat-unit>quarter</beat-unit><per-minute>"
                       << static_cast<int>(std::llround(m.bpm)) << "</per-minute></metronome></direction-type>\n"
                       << "        <sound tempo=\"" << static_cast<int>(std::llround(m.bpm)) << "\"/>\n"
                       << "      </direction>\n";
                }
                for (const auto& [mkRel, mkName] : markersByMeasure[static_cast<size_t>(mi)]) {
                    os << "      <direction placement=\"above\">\n"
                       << "        <direction-type><rehearsal font-weight=\"bold\" enclosure=\"none\">"
                       << XmlEscape(mkName) << "</rehearsal></direction-type>\n";
                    if (mkRel > 0) os << "        <offset>" << mkRel << "</offset>\n";
                    os << "      </direction>\n";
                }
                // 使用 MusicXML <offset> 在游标 0 处输出本小节全部和弦，保证全休止符/长音中间的和弦精准落拍且不打断全小节休止符
                for (const auto& [chRel, chSym] : chordsByMeasure[static_cast<size_t>(mi)]) {
                    const auto ph = ParseChordSymbolForMusicXml(chSym);
                    if (!ph.valid) continue;
                    os << "      <harmony><root><root-step>" << ph.rootStep << "</root-step>";
                    if (ph.rootAlter != 0) os << "<root-alter>" << ph.rootAlter << "</root-alter>";
                    os << "</root><kind text=\"" << XmlEscape(ph.kindText) << "\">" << ph.kindValue << "</kind>";
                    if (ph.hasBass) {
                        os << "<bass><bass-step>" << ph.bassStep << "</bass-step>";
                        if (ph.bassAlter != 0) os << "<bass-alter>" << ph.bassAlter << "</bass-alter>";
                        os << "</bass>";
                    }
                    if (chRel > 0) os << "<offset>" << chRel << "</offset>";
                    os << "</harmony>\n";
                }
            }
            for (const auto& [dRel, dTag] : dynByMeasure[static_cast<size_t>(mi)]) {
                os << "      <direction placement=\"below\"><direction-type><dynamics><"
                   << dTag << "/></dynamics></direction-type>";
                if (dRel > 0) os << "<offset>" << dRel << "</offset>";
                os << "<staff>1</staff></direction>\n";
            }
            for (const auto& pe : pedByMeasure[static_cast<size_t>(mi)]) {
                const bool showSign = (std::strcmp(pe.type, "start") == 0 && mi == 0 && pe.relDiv == 0);
                os << "      <direction placement=\"below\"><direction-type><pedal type=\""
                   << pe.type << "\" line=\"yes\" sign=\"" << (showSign ? "yes" : "no")
                   << "\"/></direction-type>";
                if (pe.relDiv > 0) os << "<offset>" << pe.relDiv << "</offset>";
                os << "<staff>" << staffCount << "</staff></direction>\n";
            }

            // 按谱表拆分主声部与副声部并输出
            bool needBackupBetweenStreams = false;
            const auto& mNotes = notesByMeasure[static_cast<size_t>(mi)];

            for (int stIdx = 0; stIdx < staffCount; ++stIdx) {
                const int staffNum = stIdx + 1;
                const int baseVoice = (stIdx == 0) ? 1 : 5;

                // 收集当前谱表的音符并聚合为同拍同长和弦柱
                struct Cluster {
                    int relStart = 0;
                    int dur = 0;
                    bool isGrace = false;
                    std::vector<const SegNote*> notes;
                    double avgMidi = 60.0;
                };
                std::vector<const SegNote*> stNotes;
                for (const auto& sn : mNotes) {
                    if (sn.staff == stIdx) stNotes.push_back(&sn);
                }
                std::sort(stNotes.begin(), stNotes.end(), [](const SegNote* a, const SegNote* b) {
                    if (a->relStart != b->relStart) return a->relStart < b->relStart;
                    if (a->isGrace != b->isGrace) return a->isGrace > b->isGrace;
                    if (a->dur != b->dur) return a->dur > b->dur;
                    return a->midi < b->midi;
                });

                std::vector<Cluster> clusters;
                for (const SegNote* sn : stNotes) {
                    if (!clusters.empty() &&
                        clusters.back().relStart == sn->relStart &&
                        clusters.back().isGrace == sn->isGrace &&
                        clusters.back().dur == sn->dur) {
                        clusters.back().notes.push_back(sn);
                    } else {
                        Cluster cl;
                        cl.relStart = sn->relStart;
                        cl.dur = sn->dur;
                        cl.isGrace = sn->isGrace;
                        cl.notes.push_back(sn);
                        clusters.push_back(std::move(cl));
                    }
                }
                for (auto& cl : clusters) {
                    double sum = 0.0;
                    for (const SegNote* sn : cl.notes) sum += sn->midi;
                    cl.avgMidi = cl.notes.empty() ? 60.0 : (sum / static_cast<double>(cl.notes.size()));
                }

                // 同一拍出现不同时值簇时，高音簇排前（进 Voice 1 符干向上），低音簇排后（进 Voice 2 符干向下）
                std::stable_sort(clusters.begin(), clusters.end(), [](const Cluster& a, const Cluster& b) {
                    if (a.relStart != b.relStart) return a.relStart < b.relStart;
                    if (a.isGrace != b.isGrace) return a.isGrace > b.isGrace;
                    return a.avgMidi > b.avgMidi;
                });

                std::vector<Cluster> voiceClusters[2];
                int voiceBusyUntil[2] = {0, 0};

                for (auto& cl : clusters) {
                    if (cl.isGrace) {
                        voiceClusters[0].push_back(std::move(cl));
                        continue;
                    }
                    if (cl.relStart >= voiceBusyUntil[0]) {
                        voiceBusyUntil[0] = cl.relStart + cl.dur;
                        voiceClusters[0].push_back(std::move(cl));
                    } else if (cl.relStart >= voiceBusyUntil[1]) {
                        voiceBusyUntil[1] = cl.relStart + cl.dur;
                        voiceClusters[1].push_back(std::move(cl));
                    } else {
                        // 超过双声部时归并截断到结束更早的声部，避免小节溢出
                        const int pick = (voiceBusyUntil[0] <= voiceBusyUntil[1]) ? 0 : 1;
                        if (!voiceClusters[pick].empty()) {
                            auto& prev = voiceClusters[pick].back();
                            if (cl.relStart > prev.relStart) {
                                prev.dur = cl.relStart - prev.relStart;
                                voiceBusyUntil[pick] = cl.relStart + cl.dur;
                                voiceClusters[pick].push_back(std::move(cl));
                            }
                        }
                    }
                }

                const bool hasVoice2 = !voiceClusters[1].empty();
                const int activeVoiceCount = hasVoice2 ? 2 : 1;

                for (int vSlot = 0; vSlot < activeVoiceCount; ++vSlot) {
                    if (needBackupBetweenStreams) {
                        os << "      <backup><duration>" << mDiv << "</duration></backup>\n";
                    }
                    needBackupBetweenStreams = true;

                    const int voiceId = baseVoice + vSlot;
                    const auto& list = voiceClusters[vSlot];
                    int curDiv = 0;

                    if (list.empty()) {
                        AppendRestElementsXml(os, 0, mDiv, mDiv, m.num, m.den, voiceId, staffNum, vSlot > 0);
                        curDiv = mDiv;
                    } else {
                        for (const auto& cl : list) {
                            if (cl.relStart > curDiv) {
                                AppendRestElementsXml(os, curDiv, cl.relStart - curDiv, mDiv, m.num, m.den,
                                                      voiceId, staffNum, vSlot > 0);
                                curDiv = cl.relStart;
                            }

                            const ChordSpellHint spellHint = BuildChordSpellHint(findActiveChordAt(mi, curDiv), doc.keyFifths);

                            if (cl.isGrace) {
                                for (size_t ni = 0; ni < cl.notes.size(); ++ni) {
                                    const SegNote* sn = cl.notes[ni];
                                    const auto sp = SpellMidiForXml(sn->midi, doc.keyFifths, spellHint);
                                    os << "      <note><grace/>";
                                    if (ni > 0) os << "<chord/>";
                                    os << "<pitch><step>" << sp.step << "</step>";
                                    if (sp.alter != 0) os << "<alter>" << sp.alter << "</alter>";
                                    os << "<octave>" << sp.octave << "</octave></pitch>"
                                       << "<voice>" << voiceId << "</voice><type>16th</type><staff>" << staffNum << "</staff>";
                                    if (!sn->finger.empty()) {
                                        os << "<notations><technical><fingering>" << XmlEscape(sn->finger) << "</fingering></technical></notations>";
                                    }
                                    os << "</note>\n";
                                }
                                continue;
                            }

                            const int clippedDur = (std::min)(cl.dur, mDiv - curDiv);
                            if (clippedDur <= 0) continue;
                            const auto durParts = DecomposeDurationForXml(curDiv, clippedDur, mDiv, m.num, m.den);

                            for (size_t pi = 0; pi < durParts.size(); ++pi) {
                                const auto& dp = durParts[pi];
                                const bool segTieStop = (pi > 0);
                                const bool segTieStart = (pi + 1 < durParts.size());

                                for (size_t ni = 0; ni < cl.notes.size(); ++ni) {
                                    const SegNote* sn = cl.notes[ni];
                                    const auto sp = SpellMidiForXml(sn->midi, doc.keyFifths, spellHint);
                                    const bool tStop = segTieStop || (pi == 0 && sn->tieStop);
                                    const bool tStart = segTieStart || (pi + 1 == durParts.size() && sn->tieStart);

                                    os << "      <note>";
                                    if (ni > 0) os << "<chord/>";
                                    os << "<pitch><step>" << sp.step << "</step>";
                                    if (sp.alter != 0) os << "<alter>" << sp.alter << "</alter>";
                                    os << "<octave>" << sp.octave << "</octave></pitch>"
                                       << "<duration>" << dp.div << "</duration>";
                                    if (tStop) os << "<tie type=\"stop\"/>";
                                    if (tStart) os << "<tie type=\"start\"/>";
                                    os << "<voice>" << voiceId << "</voice><type>" << dp.type << "</type>";
                                    for (int d = 0; d < dp.dots; ++d) os << "<dot/>";
                                    if (dp.isTriplet) {
                                        os << "<time-modification><actual-notes>3</actual-notes><normal-notes>2</normal-notes></time-modification>";
                                    }
                                    if (hasVoice2) {
                                        os << "<stem>" << (vSlot == 0 ? "up" : "down") << "</stem>";
                                    }
                                    os << "<staff>" << staffNum << "</staff>";

                                    const bool hasFinger = (pi == 0 && !sn->finger.empty());
                                    if (tStop || tStart || hasFinger) {
                                        os << "<notations>";
                                        if (tStop) os << "<tied type=\"stop\"/>";
                                        if (tStart) os << "<tied type=\"start\"/>";
                                        if (hasFinger) {
                                            os << "<technical><fingering>" << XmlEscape(sn->finger) << "</fingering></technical>";
                                        }
                                        os << "</notations>";
                                    }
                                    if (pi == 0 && ni == 0 && !sn->lyric.empty()) {
                                        os << "<lyric number=\"1\"><syllabic>single</syllabic><text>"
                                           << XmlEscape(sn->lyric) << "</text></lyric>";
                                    }
                                    os << "</note>\n";
                                }
                                curDiv += dp.div;
                            }
                        }

                        if (curDiv < mDiv) {
                            AppendRestElementsXml(os, curDiv, mDiv - curDiv, mDiv, m.num, m.den,
                                                  voiceId, staffNum, vSlot > 0);
                        }
                    }
                }
            }

            if (mi + 1 == numMeasures) {
                os << "      <barline location=\"right\"><bar-style>light-heavy</bar-style></barline>\n";
            } else if (doubleBarAfterMeasure[static_cast<size_t>(mi)]) {
                os << "      <barline location=\"right\"><bar-style>light-light</bar-style></barline>\n";
            }

            os << "    </measure>\n";
        }
        os << "  </part>\n";
    }

    os << "</score-partwise>\n";
    return os.str();
}

// ============================================================================
// 异步请求管理
// ============================================================================
void MuseScoreBackend::PrewarmFile(const std::wstring& sourcePath) {
    if (sourcePath.empty() || !FileExistsNonEmpty(fs::path(sourcePath))) return;
    MuseScoreRenderResult dummy;
    if (TryLoadCachedFile(sourcePath, dummy)) return;
    // 若当前已有正式渲染在进行，不抢占；空闲时趁用户浏览导入弹窗静默预热缓存
    if (g_ms.rendering.load(std::memory_order_acquire)) return;
    if (!IsAvailable() && !IsPdfPath(sourcePath) && FindMatchingCompanionPdf(sourcePath).empty()) return;
    RequestRenderFile(sourcePath, false, nullptr);
}

uint64_t MuseScoreBackend::RequestRenderFile(const std::wstring& sourcePath,
                                             bool forceRerender,
                                             std::function<void(MuseScoreRenderResult)> onDone) {
    {
        std::lock_guard<std::mutex> lock(g_ms.mutex);
        if (g_ms.stopping) return 0;
        // 若后台预热/在途任务正在渲染完全相同的源文件，直接挂载回调复用在途进度，绝不杀死重启
        if (!forceRerender && g_ms.rendering.load(std::memory_order_acquire) &&
            !g_ms.activeJobIsSnapshot && g_ms.activeJobReqId != 0 &&
            g_ms.activeJobSourcePath == sourcePath &&
            g_ms.latestRequestId.load(std::memory_order_acquire) == g_ms.activeJobReqId) {
            if (onDone) g_ms.activeJobOnDone = std::move(onDone);
            return g_ms.activeJobReqId;
        }
        if (!forceRerender && g_ms.hasPending && !g_ms.pendingJob.isSnapshot &&
            g_ms.pendingJob.sourcePath == sourcePath) {
            if (onDone) g_ms.pendingJob.onDone = std::move(onDone);
            return g_ms.pendingJob.requestId;
        }
    }

    const uint64_t reqId = g_ms.nextRequestId.fetch_add(1, std::memory_order_acq_rel);
    g_ms.latestRequestId.store(reqId, std::memory_order_release);
    TerminateActiveChildProcess();

    {
        std::lock_guard<std::mutex> lock(g_ms.mutex);
        if (g_ms.stopping) return 0;
        EnsureWorkerStartedLocked();
        g_ms.pendingJob = RenderJob{};
        g_ms.pendingJob.requestId = reqId;
        g_ms.pendingJob.isSnapshot = false;
        g_ms.pendingJob.forceRerender = forceRerender;
        g_ms.pendingJob.sourcePath = sourcePath;
        g_ms.pendingJob.onDone = std::move(onDone);
        g_ms.hasPending = true;
        g_ms.rendering.store(true, std::memory_order_release);
    }
    g_ms.cv.notify_one();
    return reqId;
}

uint64_t MuseScoreBackend::RequestRenderSnapshot(MusicXmlExportDoc doc,
                                                 bool forceRerender,
                                                 std::function<void(MuseScoreRenderResult)> onDone) {
    const uint64_t reqId = g_ms.nextRequestId.fetch_add(1, std::memory_order_acq_rel);
    g_ms.latestRequestId.store(reqId, std::memory_order_release);
    TerminateActiveChildProcess();

    {
        std::lock_guard<std::mutex> lock(g_ms.mutex);
        if (g_ms.stopping) return 0;
        EnsureWorkerStartedLocked();
        g_ms.pendingJob = RenderJob{};
        g_ms.pendingJob.requestId = reqId;
        g_ms.pendingJob.isSnapshot = true;
        g_ms.pendingJob.forceRerender = forceRerender;
        g_ms.pendingJob.snapshot = std::move(doc);
        g_ms.pendingJob.onDone = std::move(onDone);
        g_ms.hasPending = true;
        g_ms.rendering.store(true, std::memory_order_release);
    }
    g_ms.cv.notify_one();
    return reqId;
}

bool MuseScoreBackend::IsRendering() noexcept {
    return g_ms.rendering.load(std::memory_order_acquire);
}

void MuseScoreBackend::CancelPending() {
    g_ms.latestRequestId.fetch_add(1, std::memory_order_acq_rel);
    TerminateActiveChildProcess();
    std::lock_guard<std::mutex> lock(g_ms.mutex);
    g_ms.hasPending = false;
}

void MuseScoreBackend::Shutdown() {
    {
        std::lock_guard<std::mutex> lock(g_ms.mutex);
        g_ms.stopping = true;
        g_ms.hasPending = false;
    }
    g_ms.latestRequestId.fetch_add(1, std::memory_order_acq_rel);
    TerminateActiveChildProcess();
    g_ms.cv.notify_all();
    if (g_ms.worker.joinable()) {
        g_ms.worker.join();
    }
    {
        std::lock_guard<std::mutex> lock(g_ms.procMutex);
        if (g_ms.cancelEvent) {
            CloseHandle(g_ms.cancelEvent);
            g_ms.cancelEvent = nullptr;
        }
    }
    g_ms.workerStarted = false;
    g_ms.rendering.store(false, std::memory_order_release);
}

} // namespace rmf::score
