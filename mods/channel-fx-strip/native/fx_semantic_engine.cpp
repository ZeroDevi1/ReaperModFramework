#include "fx_semantic_engine.h"

#include "rmf/state_store.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

namespace rmf::fxstrip {
namespace {

std::unordered_map<std::string, FxSemanticProfile> g_profileCache;

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool ContainsAny(const std::string& hay, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (n && *n && hay.find(n) != std::string::npos) return true;
    }
    return false;
}

bool ContainsWord(const std::string& hay, const char* word) {
    if (!word || !*word) return false;
    const size_t wlen = std::strlen(word);
    size_t pos = hay.find(word);
    while (pos != std::string::npos) {
        const bool leftOk = (pos == 0) || !std::isalpha(static_cast<unsigned char>(hay[pos - 1]));
        const bool rightOk = (pos + wlen >= hay.size()) || !std::isalpha(static_cast<unsigned char>(hay[pos + wlen]));
        if (leftOk && rightOk) return true;
        pos = hay.find(word, pos + 1);
    }
    return false;
}

std::string CleanFxShortTitle(const std::string& raw) {
    std::string s = raw;
    // 去掉前缀类型标签（VST3:, VST:, JS:, CLAP:, AU:）
    if (const size_t colon = s.find(": "); colon != std::string::npos && colon < 10) {
        s = s.substr(colon + 2);
    }
    // 去掉末尾厂商括号（如 "(FabFilter)" / "(Cockos)"）
    if (const size_t lp = s.rfind(" ("); lp != std::string::npos && lp >= 3) {
        s = s.substr(0, lp);
    }
    if (s.size() > 28) {
        s.resize(27);
        s += "…";
    }
    return s;
}

std::string CleanParamShortLabel(const std::string& raw) {
    std::string s = raw;
    while (!s.empty() && (s.front() == ' ' || s.front() == '-')) s.erase(s.begin());
    while (!s.empty() && (s.back() == ' ' || s.back() == ':')) s.pop_back();
    if (s.size() > 14) {
        s.resize(13);
        s += "…";
    }
    return s;
}

std::string GetFxGuidStr(MediaTrack* track, int fxIdx) {
    if (TrackFX_GetFXGUID && guidToString) {
        if (GUID* g = TrackFX_GetFXGUID(track, fxIdx)) {
            char buf[64]{};
            guidToString(g, buf);
            if (buf[0]) return std::string(buf);
        }
    }
    char fallback[64]{};
    std::snprintf(fallback, sizeof(fallback), "%p#%d", static_cast<void*>(track), fxIdx);
    return fallback;
}

std::string SanitizeIdentKey(const std::string& ident) {
    std::string out;
    out.reserve(ident.size());
    for (unsigned char c : ident) {
        if (std::isalnum(c) || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.size() > 64) out.resize(64);
    return out;
}

std::vector<int> LoadPinnedParams(const std::string& fxIdent) {
    std::vector<int> out;
    if (fxIdent.empty()) return out;
    const std::string raw = StateStore::GetString("fxstrip_pin." + SanitizeIdentKey(fxIdent), "");
    if (raw.empty()) return out;
    std::istringstream iss(raw);
    std::string tok;
    while (std::getline(iss, tok, ',')) {
        try {
            const int v = std::stoi(tok);
            if (v >= 0) out.push_back(v);
        } catch (...) {
        }
    }
    return out;
}

void SavePinnedParams(const std::string& fxIdent, const std::vector<int>& params) {
    if (fxIdent.empty()) return;
    std::ostringstream oss;
    for (size_t i = 0; i < params.size(); ++i) {
        if (i > 0) oss << ',';
        oss << params[i];
    }
    StateStore::SetString("fxstrip_pin." + SanitizeIdentKey(fxIdent), oss.str(), true);
}

struct ParamInfo {
    int idx = -1;
    std::string name;
    std::string lower;
};

bool IsMetaSystemParam(const std::string& lower) {
    // 过滤 REAPER 中英文通用系统参数以及 Pro-Q 等未启用的频段占位开关
    return lower == "bypass" || lower == "wet" || lower == "delta" ||
           lower == "旁通" || lower == "干湿" || lower == "增量" ||
           lower.find("bypass") == 0 || lower.find("旁通") != std::string::npos ||
           lower.find("增量") != std::string::npos || lower.find("midi cc") != std::string::npos ||
           lower.find("program") == 0 || lower.find(" used") != std::string::npos ||
           lower.find("unused") != std::string::npos;
}

int FindBestParam(const std::vector<ParamInfo>& params,
                  const std::unordered_set<int>& used,
                  std::initializer_list<const char*> exactOrStrong,
                  std::initializer_list<const char*> weak = {},
                  std::initializer_list<const char*> avoid = {}) {
    int bestIdx = -1;
    int bestScore = 0;
    for (const auto& p : params) {
        if (used.count(p.idx)) continue;
        if (IsMetaSystemParam(p.lower)) continue;
        bool bad = false;
        for (const char* a : avoid) {
            if (a && *a && p.lower.find(a) != std::string::npos) {
                bad = true;
                break;
            }
        }
        if (bad) continue;

        int score = 0;
        for (const char* k : exactOrStrong) {
            if (!k || !*k) continue;
            if (p.lower == k) score = (std::max)(score, 100);
            else if (p.lower.find(k) != std::string::npos) score = (std::max)(score, 70);
        }
        for (const char* k : weak) {
            if (!k || !*k) continue;
            if (p.lower.find(k) != std::string::npos) score = (std::max)(score, 35);
        }
        if (score > bestScore) {
            bestScore = score;
            bestIdx = p.idx;
        }
    }
    return bestIdx;
}

// 检测厂商与高精度分类（覆盖 REAPER 原生 + FabFilter/Waves/VSL/UVI/Toontrack/Sonible/NI/Vovious/iZotope）
void DetectVendorAndCategory(const std::string& lowerName,
                             const std::string& lowerType,
                             const std::vector<ParamInfo>& params,
                             FxSemanticProfile& prof) {
    if (lowerType == "container" || lowerName.find("container") != std::string::npos) {
        prof.isContainer = true;
        prof.category = FxCategory::SplitterContainer;
        prof.vendorTag = "REAPER";
        return;
    }

    // 1. 厂商标签
    if (ContainsAny(lowerName, {"fabfilter", "pro-q", "pro-c", "pro-l", "pro-g", "pro-r", "pro-mb", "saturn", "timeless"}))
        prof.vendorTag = "FabFilter";
    else if (ContainsAny(lowerName, {"waves", "cla-", "ssl ", "rvox", "rcomp", "h-delay", "h-reverb", "puigtec", "abbey road", "f6", "l1", "l2", "l3"}))
        prof.vendorTag = "Waves";
    else if (ContainsAny(lowerName, {"vienna", "vsl", "mir "}))
        prof.vendorTag = "VSL";
    else if (ContainsAny(lowerName, {"uvi", "sparkverb", "thorus", "relayer", "shade"}))
        prof.vendorTag = "UVI";
    else if (ContainsAny(lowerName, {"toontrack", "ezmix", "superior"}))
        prof.vendorTag = "Toontrack";
    else if (ContainsAny(lowerName, {"sonible", "smart:", "true:", "pure:"}))
        prof.vendorTag = "Sonible";
    else if (ContainsAny(lowerName, {"native instruments", "raum", "replika", "solid bus", "solid eq", "supercharger", "vc 76", "vc 2a", "vc 160", "transient master", "guitar rig"}))
        prof.vendorTag = "NI";
    else if (ContainsAny(lowerName, {"vovious"}))
        prof.vendorTag = "Vovious";
    else if (ContainsAny(lowerName, {"izotope", "ozone", "neutron", "nectar", "neoverb", "rx "}))
        prof.vendorTag = "iZotope";
    else if (ContainsAny(lowerName, {"reaeq", "reacomp", "reagate", "realimit", "readelay", "reaverb", "reaxcomp", "cockos"}))
        prof.vendorTag = "REAPER";

    // 2. 精准名称分类（先排除乐器音源 VSTi/VST3i/CLAPi/AUi，避免类似 Pianoteq 被误判为 EQ）
    const bool isInstrument =
        (!lowerType.empty() && lowerType.back() == 'i' &&
         (lowerType == "vsti" || lowerType == "vst3i" || lowerType == "clapi" || lowerType == "aui")) ||
        ContainsAny(lowerName, {"vsti:", "vst3i:", "clapi:", "pianoteq", "kontakt", "keyscape", "omnisphere", "ample guitar", "ezkeys", "modo bass", "superior drummer"});
    if (isInstrument) {
        prof.category = FxCategory::Generic;
        return;
    }

    if (lowerName.find("reaeq") != std::string::npos) {
        prof.isReaEq = true;
        prof.category = FxCategory::Eq;
        return;
    }
    if (ContainsAny(lowerName, {"vovious", "melodyne", "autotune", "auto-tune", "waves tune", "reapitch", "reatune"}) ||
        ContainsWord(lowerName, "pitch")) {
        prof.category = FxCategory::VocalPitch;
        return;
    }
    if (ContainsWord(lowerName, "eq") ||
        ContainsAny(lowerName, {"pro-q", "smart:eq", "pure:eq", "equalizer", "puigtec", "shade", "ssl e", "ssl g", "req", "q10", "solid eq"}) ||
        ContainsWord(lowerName, "f6")) {
        prof.category = FxCategory::Eq;
        return;
    }
    if (ContainsAny(lowerName, {"pro-l", "realimit", "smart:limit", "pure:limit", "maximizer", "limiter", "l1 ", "l2 ", "l3 ", "ozone maximizer"})) {
        prof.category = FxCategory::Limiter;
        return;
    }
    if (ContainsAny(lowerName, {"pro-g", "reagate", "smart:gate", "expander", "gate", "deess", "de-ess", "de-noise", "breath"})) {
        prof.category = FxCategory::ExpanderGate;
        return;
    }
    if (ContainsAny(lowerName, {"pro-c", "pro-mb", "reacomp", "reaxcomp", "smart:comp", "pure:comp", "comp", "cla-76", "cla-2a", "cla-3a", "rvox", "vc 76", "vc 2a", "vc 160", "supercharger", "dynamics", "leveler"})) {
        prof.category = FxCategory::Compressor;
        return;
    }
    if (ContainsAny(lowerName, {"pro-r", "reaverb", "smart:reverb", "pure:reverb", "neoverb", "sparkverb", "raum", "valhalla", "verb", "mir ", "plate", "hall", "chamber", "room"})) {
        prof.category = FxCategory::Reverb;
        return;
    }
    if (ContainsAny(lowerName, {"readelay", "timeless", "h-delay", "replika", "relayer", "echoboy", "delay", "echo"})) {
        prof.category = FxCategory::Delay;
        return;
    }
    if (ContainsAny(lowerName, {"saturn", "trash", "saturat", "distort", "overdrive", "exciter", "tape", "tube", "amp", "guitar rig"})) {
        prof.category = FxCategory::Saturation;
        return;
    }
    if (ContainsAny(lowerName, {"chorus", "flanger", "phaser", "thorus", "choral", "phasis", "rotary", "tremolo", "vibrato", "imager", "pan"})) {
        prof.category = FxCategory::Modulation;
        return;
    }

    // 3. 启发式参数指纹分类（零配置兜底）
    int eqHits = 0, dynHits = 0, verbHits = 0, delayHits = 0, vocalHits = 0;
    for (const auto& p : params) {
        if (ContainsAny(p.lower, {"freq", "band", "q ", "shelf", "bell", "low cut", "high cut"})) ++eqHits;
        if (ContainsAny(p.lower, {"thresh", "ratio", "attack", "release", "makeup", "knee", "ceiling"})) ++dynHits;
        if (ContainsAny(p.lower, {"decay", "reverb", "damping", "predelay", "pre-delay", "diffusion", "room size"})) ++verbHits;
        if (ContainsAny(p.lower, {"delay", "feedback", "ping", "tap", "tempo sync"})) ++delayHits;
        if (ContainsAny(p.lower, {"pitch", "formant", "retune", "vibrato", "drift", "scale"})) ++vocalHits;
    }

    const int best = (std::max)({eqHits, dynHits, verbHits, delayHits, vocalHits});
    if (best >= 2) {
        if (best == vocalHits) prof.category = FxCategory::VocalPitch;
        else if (best == eqHits) prof.category = FxCategory::Eq;
        else if (best == dynHits) prof.category = FxCategory::Compressor;
        else if (best == verbHits) prof.category = FxCategory::Reverb;
        else if (best == delayHits) prof.category = FxCategory::Delay;
    }
}

void BuildEqBands(MediaTrack* track, int fxIdx, const std::vector<ParamInfo>& params, FxSemanticProfile& prof) {
    static constexpr uint32_t kBandColors[8] = {
        0xE05252, 0xF0A038, 0xE8D448, 0x52C878, 0x3CC4C4, 0x56A0FF, 0xA878F8, 0xE868B8
    };

    if (prof.isReaEq && TrackFX_GetEQParam) {
        std::unordered_map<int, EqBandBinding> bands;
        const int nParams = TrackFX_GetNumParams ? TrackFX_GetNumParams(track, fxIdx) : 0;
        for (int p = 0; p < nParams; ++p) {
            int bType = -1, bIdx = -1, pType = -1;
            double norm = 0.0;
            if (!TrackFX_GetEQParam(track, fxIdx, p, &bType, &bIdx, &pType, &norm)) continue;
            if (bIdx < 0 || bIdx >= 12) continue;
            auto& b = bands[bIdx];
            b.bandIndex = bIdx;
            b.reaEqRawType = bType;
            b.isReaEq = true;
            b.colorRgb = kBandColors[bIdx % 8];
            // REAPER ReaEQ bandtype: 0=HP, 1=LowShelf, 2=Band, 3=Notch, 4=HighShelf, 5=LP, 8=BandAlt
            if (bType == 0) b.bandType = 1;
            else if (bType == 1) b.bandType = 3;
            else if (bType == 4) b.bandType = 4;
            else if (bType == 5) b.bandType = 0;
            else if (bType == 3) b.bandType = 5;
            else b.bandType = 2;

            if (pType == 0) b.freqParam = p;
            else if (pType == 1) b.gainParam = p;
            else if (pType == 2) b.qParam = p;
        }
        std::vector<int> keys;
        keys.reserve(bands.size());
        for (const auto& [k, _] : bands) keys.push_back(k);
        std::sort(keys.begin(), keys.end());
        for (int k : keys) {
            if (bands[k].freqParam >= 0) prof.eqBands.push_back(bands[k]);
        }
        return;
    }

    // 第三方 EQ（FabFilter Pro-Q 3/4 / Waves F6 / Sonible smart:EQ / iZotope Ozone/Neutron EQ / VSL EQ 等）
    // 严格按非数字边界匹配频段编号（支持 "band 1 "、"band 1:"、"eq: band 1 "、"node 1 "、"b1 " 等，且不把 1 误匹配为 10）
    auto hasBandToken = [](const std::string& s, int bandNum) -> bool {
        const std::string nStr = std::to_string(bandNum);
        static constexpr const char* kPrefixes[] = {"band ", "band", "node ", "filter ", "eq ", "b"};
        for (const char* pre : kPrefixes) {
            const std::string pat = std::string(pre) + nStr;
            size_t pos = s.find(pat);
            while (pos != std::string::npos) {
                const bool leftOk = (pos == 0) || !std::isalnum(static_cast<unsigned char>(s[pos - 1]));
                const size_t end = pos + pat.size();
                const bool rightOk = (end == s.size()) || !std::isalnum(static_cast<unsigned char>(s[end]));
                if (leftOk && rightOk) return true;
                pos = s.find(pat, pos + 1);
            }
        }
        return false;
    };

    for (int bandNum = 1; bandNum <= 24; ++bandNum) {
        EqBandBinding b{};
        b.bandIndex = bandNum - 1;
        b.bandType = 2; // 默认 Bell/Peak，实时优先读 shapeParam
        b.colorRgb = kBandColors[(bandNum - 1) % 8];

        for (const auto& p : params) {
            if (!hasBandToken(p.lower, bandNum)) continue;
            // 跳过动态 EQ 扩展参数（Dynamic Range / Threshold）避免覆盖主静态频响
            if (ContainsAny(p.lower, {"dynamic", "dyn ", "range", "thresh", "sidechain", "solo"})) continue;

            if (b.usedParam < 0 && ContainsWord(p.lower, "used")) {
                b.usedParam = p.idx;
            } else if (b.enableParam < 0 && ContainsAny(p.lower, {"enable", "active", "bypass"}) || (b.enableParam < 0 && ContainsWord(p.lower, "on"))) {
                b.enableParam = p.idx;
                b.enableIsBypass = (p.lower.find("bypass") != std::string::npos);
            } else if (b.shapeParam < 0 && ContainsAny(p.lower, {"shape", "type", "filter"})) {
                b.shapeParam = p.idx;
            } else if (b.freqParam < 0 && ContainsAny(p.lower, {"freq", "hz"})) {
                b.freqParam = p.idx;
            } else if (b.gainParam < 0 && ContainsAny(p.lower, {"gain", "level", "db"}) &&
                       p.lower.find("scale") == std::string::npos) {
                b.gainParam = p.idx;
            } else if (b.qParam < 0 &&
                       (ContainsWord(p.lower, "q") || p.lower.find("bw") != std::string::npos || p.lower.find("width") != std::string::npos) &&
                       p.lower.find("slope") == std::string::npos) {
                b.qParam = p.idx;
            }
        }
        if (b.freqParam >= 0 && b.gainParam >= 0) {
            prof.eqBands.push_back(b);
        }
    }

    // 若未匹配数字编号，则尝试 3/4 段命名（Low / LowMid / HighMid / High）
    if (prof.eqBands.empty()) {
        struct NamedBand {
            const char* key;
            int type;
        };
        static constexpr NamedBand kNamed[4] = {
            {"low", 3}, {"mid", 2}, {"hi", 4}, {"high", 4}
        };
        int idx = 0;
        for (const auto& nb : kNamed) {
            EqBandBinding b{};
            b.bandIndex = idx;
            b.bandType = nb.type;
            b.colorRgb = kBandColors[idx % 8];
            for (const auto& p : params) {
                if (p.lower.find(nb.key) == std::string::npos) continue;
                if (b.freqParam < 0 && ContainsAny(p.lower, {"freq", "hz"})) b.freqParam = p.idx;
                else if (b.gainParam < 0 && ContainsAny(p.lower, {"gain", "boost", "cut", "level"})) b.gainParam = p.idx;
                else if (b.qParam < 0 && ContainsAny(p.lower, {" q", "width", "bw"})) b.qParam = p.idx;
            }
            if (b.freqParam >= 0 || b.gainParam >= 0) {
                prof.eqBands.push_back(b);
                ++idx;
            }
        }
    }
}

void PopulateSemanticKnobs(const std::vector<ParamInfo>& params,
                           const std::vector<int>& pinned,
                           FxSemanticProfile& prof) {
    std::unordered_set<int> used;
    auto pushSlot = [&](int idx, const char* fallbackLabel, const char* sem, uint32_t accent) {
        if (idx < 0 || used.count(idx)) return;
        used.insert(idx);
        std::string lbl = fallbackLabel ? fallbackLabel : "";
        if (lbl.empty()) {
            for (const auto& p : params) {
                if (p.idx == idx) {
                    lbl = CleanParamShortLabel(p.name);
                    break;
                }
            }
        }
        prof.knobs.push_back({idx, lbl, sem ? sem : "", accent});
    };

    // 优先加载用户钉选参数
    for (int pIdx : pinned) {
        if (pIdx >= 0 && pIdx < static_cast<int>(params.size())) {
            pushSlot(pIdx, nullptr, "pinned", 0x62C0FF);
        }
    }

    const uint32_t acc = CategoryAccentRgb(prof.category);
    switch (prof.category) {
        case FxCategory::Limiter: {
            prof.idxThresh = FindBestParam(params, used, {"threshold", "thresh", "gain", "input gain", "drive"}, {"limit"}, {"output", "out ", "ceiling", "makeup"});
            prof.idxCeiling = FindBestParam(params, used, {"brickwall ceiling", "ceiling", "output level", "out ceiling", "max output", "output"}, {"trim", "level"});
            prof.idxAttack = FindBestParam(params, used, {"attack", "atk", "lookahead"});
            prof.idxRelease = FindBestParam(params, used, {"release", "rel"});
            const int styleIdx = FindBestParam(params, used, {"style", "mode", "character", "channel link", "true peak"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet"});

            pushSlot(prof.idxThresh, nullptr, "thresh", acc);
            pushSlot(prof.idxCeiling, "Ceiling", "ceiling", acc);
            pushSlot(prof.idxAttack, nullptr, "attack", acc);
            pushSlot(prof.idxRelease, "Release", "release", acc);
            pushSlot(styleIdx, nullptr, "style", acc);
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
        case FxCategory::Compressor:
        case FxCategory::ExpanderGate: {
            prof.idxThresh = FindBestParam(params, used, {"threshold", "thresh", "peak reduction", "comp"}, {"input", "drive"});
            prof.idxRatio = FindBestParam(params, used, {"ratio", "slope", "amount"}, {"strength", "intensity"});
            prof.idxAttack = FindBestParam(params, used, {"attack", "atk"});
            prof.idxRelease = FindBestParam(params, used, {"release", "rel", "hold"});
            prof.idxMakeup = FindBestParam(params, used, {"makeup", "output", "out gain", "gain", "trim"}, {"volume", "level"}, {"input", "in gain", "pre"});
            prof.idxRange = FindBestParam(params, used, {"range", "floor", "depth", "hysteresis"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet", "blend", "parallel"});

            pushSlot(prof.idxThresh, "Threshold", "thresh", acc);
            pushSlot(prof.idxRatio, "Ratio", "ratio", acc);
            pushSlot(prof.idxAttack, "Attack", "attack", acc);
            pushSlot(prof.idxRelease, "Release", "release", acc);
            if (prof.category == FxCategory::ExpanderGate && prof.idxRange >= 0) {
                pushSlot(prof.idxRange, "Range", "range", acc);
            } else {
                pushSlot(prof.idxMakeup, "Makeup", "makeup", acc);
            }
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
        case FxCategory::Reverb: {
            prof.idxSize = FindBestParam(params, used, {"size", "room", "space", "length", "scale"});
            prof.idxDecay = FindBestParam(params, used, {"decay", "rt60", "time", "tail", "reverb time"});
            prof.idxDamping = FindBestParam(params, used, {"damping", "damp", "high cut", "lowpass", "brightness", "color", "tone"});
            prof.idxPreDelay = FindBestParam(params, used, {"predelay", "pre-delay", "pre delay"});
            const int widthIdx = FindBestParam(params, used, {"width", "stereo", "spread", "diffusion"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet", "level"});

            pushSlot(prof.idxSize, "Size", "size", acc);
            pushSlot(prof.idxDecay, "Decay", "decay", acc);
            pushSlot(prof.idxDamping, "Damping", "damping", acc);
            pushSlot(prof.idxPreDelay, "PreDelay", "predelay", acc);
            pushSlot(widthIdx, "Width", "width", acc);
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
        case FxCategory::Delay: {
            prof.idxTime = FindBestParam(params, used, {"time", "length", "delay", "rate", "sync"});
            prof.idxFeedback = FindBestParam(params, used, {"feedback", "fb", "regen", "repeat"});
            const int lpIdx = FindBestParam(params, used, {"lowpass", "high cut", "lp", "tone", "filter", "cutoff"});
            const int hpIdx = FindBestParam(params, used, {"highpass", "low cut", "hp"});
            const int modIdx = FindBestParam(params, used, {"mod", "depth", "width", "pan", "ping"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet", "level"});

            pushSlot(prof.idxTime, "Time", "time", acc);
            pushSlot(prof.idxFeedback, "Feedback", "feedback", acc);
            pushSlot(lpIdx, "Filter", "filter", acc);
            pushSlot(hpIdx, "LowCut", "lowcut", acc);
            pushSlot(modIdx, "Mod/Pan", "mod", acc);
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
        case FxCategory::VocalPitch: {
            const int p1 = FindBestParam(params, used, {"speed", "retune", "correction", "amount", "strength"});
            const int p2 = FindBestParam(params, used, {"pitch", "shift", "transpose", "tune"});
            const int p3 = FindBestParam(params, used, {"formant", "throat", "timbre"});
            const int p4 = FindBestParam(params, used, {"drift", "vibrato", "humanize", "natural", "smooth"});
            const int p5 = FindBestParam(params, used, {"output", "gain", "level"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet"});
            pushSlot(p1, "Correct", "correct", acc);
            pushSlot(p2, "Pitch", "pitch", acc);
            pushSlot(p3, "Formant", "formant", acc);
            pushSlot(p4, "Natural", "natural", acc);
            pushSlot(p5, "Output", "output", acc);
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
        case FxCategory::Eq: {
            // EQ 卡片主体是交互式曲线，底部放核心输出/全局旋钮（排除单频段参数）
            const int outIdx = FindBestParam(params, used, {"output level", "output gain", "master gain", "global gain", "output", "trim"}, {}, {"scale", "band ", "node "});
            const int hpIdx = FindBestParam(params, used, {"high pass", "low cut", "hp freq"}, {}, {"band ", "node "});
            const int lpIdx = FindBestParam(params, used, {"low pass", "high cut", "lp freq"}, {}, {"band ", "node "});
            prof.idxMix = FindBestParam(params, used, {"gain scale", "scale", "mix", "wet", "dry/wet"}, {}, {"band ", "node "});
            pushSlot(hpIdx, "LowCut", "lowcut", acc);
            pushSlot(lpIdx, "HighCut", "highcut", acc);
            pushSlot(outIdx, "Output", "output", acc);
            pushSlot(prof.idxMix, "Scale", "mix", acc);
            break;
        }
        default: {
            // 通用/饱和/调制插件：自动抓取最有价值的前 6 个核心旋钮
            const int pDrive = FindBestParam(params, used, {"drive", "amount", "depth", "rate", "freq", "cutoff", "gain"});
            const int pTone = FindBestParam(params, used, {"tone", "color", "resonance", "q", "feedback", "width", "character"});
            const int pOut = FindBestParam(params, used, {"output", "level", "volume", "makeup", "trim"});
            prof.idxMix = FindBestParam(params, used, {"mix", "wet", "dry/wet", "blend"});
            pushSlot(pDrive, nullptr, "primary", acc);
            pushSlot(pTone, nullptr, "secondary", acc);
            pushSlot(pOut, nullptr, "output", acc);
            pushSlot(prof.idxMix, "Mix", "mix", acc);
            break;
        }
    }

    // 补齐到合理数量（最少 4 个，EQ 除外；最多 6 个），确保每个插件都有直观可调旋钮
    const size_t targetMin = (prof.category == FxCategory::Eq && !prof.eqBands.empty()) ? 2 : 4;
    const size_t targetMax = (prof.category == FxCategory::Eq && !prof.eqBands.empty()) ? 4 : 6;
    for (const auto& p : params) {
        if (prof.knobs.size() >= targetMin && prof.knobs.size() >= targetMax) break;
        if (prof.knobs.size() >= targetMin && prof.category == FxCategory::Eq) break;
        if (prof.knobs.size() >= targetMax) break;
        if (used.count(p.idx) || IsMetaSystemParam(p.lower)) continue;
        if (prof.category == FxCategory::Eq &&
            ContainsAny(p.lower, {"band ", "band1", "band2", "node ", "enable", "shape", "slope", "solo", "stereo placement"})) {
            continue;
        }
        pushSlot(p.idx, nullptr, "auto", acc);
    }
}

} // namespace

const FxSemanticProfile& AnalyzeTrackFxCached(MediaTrack* track, int fxIdx) {
    const std::string guid = GetFxGuidStr(track, fxIdx);
    auto it = g_profileCache.find(guid);
    if (it != g_profileCache.end()) {
        return it->second;
    }

    FxSemanticProfile prof{};
    prof.fxGuid = guid;

    char nameBuf[256]{};
    if (TrackFX_GetFXName) TrackFX_GetFXName(track, fxIdx, nameBuf, sizeof(nameBuf));
    prof.fxName = nameBuf;
    prof.shortTitle = CleanFxShortTitle(prof.fxName);

    char identBuf[256]{};
    if (TrackFX_GetNamedConfigParm) {
        TrackFX_GetNamedConfigParm(track, fxIdx, "fx_ident", identBuf, sizeof(identBuf));
    }
    prof.fxIdent = identBuf[0] ? std::string(identBuf) : prof.fxName;

    char typeBuf[64]{};
    if (TrackFX_GetNamedConfigParm) {
        TrackFX_GetNamedConfigParm(track, fxIdx, "fx_type", typeBuf, sizeof(typeBuf));
    }
    const std::string lowerType = ToLowerAscii(typeBuf);
    const std::string lowerName = ToLowerAscii(prof.fxName);

    // 收集参数名（支持扫描多段 EQ 如 Pro-Q 4 的 1..24 段与末尾全局参数，按 GUID 缓存只跑一次）
    std::vector<ParamInfo> params;
    const int totalParams = TrackFX_GetNumParams ? (std::min)(TrackFX_GetNumParams(track, fxIdx), 1024) : 0;
    params.reserve(static_cast<size_t>((std::max)(0, totalParams)));
    for (int p = 0; p < totalParams; ++p) {
        char pName[128]{};
        if (TrackFX_GetParamName && TrackFX_GetParamName(track, fxIdx, p, pName, sizeof(pName))) {
            params.push_back({p, pName, ToLowerAscii(pName)});
        }
    }

    DetectVendorAndCategory(lowerName, lowerType, params, prof);
    if (prof.category == FxCategory::Eq) {
        BuildEqBands(track, fxIdx, params, prof);
    }

    if (prof.category == FxCategory::Compressor ||
        prof.category == FxCategory::ExpanderGate ||
        prof.category == FxCategory::Limiter) {
        char grBuf[32]{};
        if (TrackFX_GetNamedConfigParm &&
            TrackFX_GetNamedConfigParm(track, fxIdx, "gainreduction_dB", grBuf, sizeof(grBuf))) {
            prof.hasGainReduction = true;
        }
    }

    const std::vector<int> pinned = LoadPinnedParams(prof.fxIdent);
    PopulateSemanticKnobs(params, pinned, prof);

    auto [insertedIt, _] = g_profileCache.emplace(guid, std::move(prof));
    return insertedIt->second;
}

void InvalidateProfileCache() {
    g_profileCache.clear();
}

bool PinLastTouchedParamToFx(MediaTrack* track, int fxIdx) {
    if (!track || !GetLastTouchedFX) return false;
    int trNum = 0, touchedFx = -1, paramIdx = -1;
    if (!GetLastTouchedFX(&trNum, &touchedFx, &paramIdx)) return false;
    if (paramIdx < 0) return false;

    const auto& prof = AnalyzeTrackFxCached(track, fxIdx);
    std::vector<int> pinned = LoadPinnedParams(prof.fxIdent);
    if (std::find(pinned.begin(), pinned.end(), paramIdx) == pinned.end()) {
        pinned.insert(pinned.begin(), paramIdx);
        if (pinned.size() > 6) pinned.resize(6);
        SavePinnedParams(prof.fxIdent, pinned);
        InvalidateProfileCache();
        return true;
    }
    return false;
}

void ClearPinnedParamsForFx(MediaTrack* track, int fxIdx) {
    if (!track) return;
    const auto& prof = AnalyzeTrackFxCached(track, fxIdx);
    if (!prof.fxIdent.empty()) {
        StateStore::RemoveKey("fxstrip_pin." + SanitizeIdentKey(prof.fxIdent), true);
        InvalidateProfileCache();
    }
}

std::string FormatFxParamValue(MediaTrack* track, int fxIdx, int paramIdx) {
    if (!track || fxIdx < 0 || paramIdx < 0) return {};
    char buf[96]{};
    if (TrackFX_GetFormattedParamValue &&
        TrackFX_GetFormattedParamValue(track, fxIdx, paramIdx, buf, sizeof(buf)) && buf[0]) {
        return std::string(buf);
    }
    if (TrackFX_GetParamNormalized) {
        const double v = TrackFX_GetParamNormalized(track, fxIdx, paramIdx);
        std::snprintf(buf, sizeof(buf), "%.0f%%", v * 100.0);
        return std::string(buf);
    }
    return {};
}

double ParseLeadingNumber(const std::string& formatted, double fallback) noexcept {
    const char* s = formatted.c_str();
    while (*s && !((*s >= '0' && *s <= '9') || *s == '-' || *s == '+' || *s == '.')) {
        ++s;
    }
    if (!*s) return fallback;
    char* end = nullptr;
    const double val = std::strtod(s, &end);
    if (end == s || !std::isfinite(val)) return fallback;
    return val;
}

const char* CategoryBadgeText(FxCategory cat) noexcept {
    switch (cat) {
        case FxCategory::Eq: return "EQ";
        case FxCategory::Compressor: return "COMP";
        case FxCategory::ExpanderGate: return "DYN";
        case FxCategory::Limiter: return "LIMIT";
        case FxCategory::Reverb: return "VERB";
        case FxCategory::Delay: return "DELAY";
        case FxCategory::Saturation: return "DRIVE";
        case FxCategory::Modulation: return "MOD";
        case FxCategory::VocalPitch: return "VOCAL";
        case FxCategory::SplitterContainer: return "SPLIT";
        default: return "FX";
    }
}

uint32_t CategoryAccentRgb(FxCategory cat) noexcept {
    switch (cat) {
        case FxCategory::Eq: return 0x4EC48E;
        case FxCategory::Compressor: return 0x4EA6FF;
        case FxCategory::ExpanderGate: return 0x5CC8E8;
        case FxCategory::Limiter: return 0xFF7066;
        case FxCategory::Reverb: return 0xE6B84C;
        case FxCategory::Delay: return 0xB886FF;
        case FxCategory::Saturation: return 0xFF944D;
        case FxCategory::Modulation: return 0x56D0C4;
        case FxCategory::VocalPitch: return 0xF278B8;
        case FxCategory::SplitterContainer: return 0x82B8FF;
        default: return 0x8EA2BC;
    }
}

double QueryFxGainReductionDb(MediaTrack* track, int fxIdx) noexcept {
    if (!track || fxIdx < 0 || !TrackFX_GetNamedConfigParm) return 0.0;
    char buf[32]{};
    if (!TrackFX_GetNamedConfigParm(track, fxIdx, "gainreduction_dB", buf, sizeof(buf))) return 0.0;
    const double v = std::atof(buf);
    if (!std::isfinite(v)) return 0.0;
    return (v > 0.0) ? -v : v;
}

} // namespace rmf::fxstrip
