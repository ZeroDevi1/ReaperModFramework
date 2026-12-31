#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace rmf::score {

enum class Hand : uint8_t {
    RH = 0,
    LH = 1,
};

struct TempoPoint {
    int tick = 0;
    double bpm = 100.0;
};

struct TimeSignaturePoint {
    int measureIndex = 0;
    int tick = 0;
    int beats = 4;
    int beatType = 4;
};

struct MeasureTimeline {
    int measureIndex = 0;
    std::string displayNumber;
    int startTick = 0;
    int endTick = 0;
    double startSec = 0.0;
    double endSec = 0.0;
    int timeBeats = 4;
    int timeBeatType = 4;
    bool isPickup = false;
    bool startRepeat = false;
    bool endRepeat = false;
    bool endDoubleBarline = false;
    bool lineBreakAfter = false;
    bool pageBreakAfter = false;
    std::vector<int> voltaNumbers;
};

struct PedalInterval {
    int startTick = 0;
    int endTick = 0;
    bool isSustain = true;
};

struct ScoreChordSymbol {
    int measureIndex = 0;
    int tick = 0;
    double sec = 0.0;
    std::string symbol;
};

struct ScoreMarker {
    int measureIndex = 0;
    int tick = 0;
    double sec = 0.0;
    std::string name;
};

struct ScoreDynamicMark {
    int measureIndex = 0;
    int tick = 0;
    double sec = 0.0;
    std::string text;
};

struct NoteEvent {
    int uid = 0;
    int measureIndex = 0;
    int onsetTick = 0;
    int offsetTicks = 0;
    int durationTick = 0;
    double onsetSec = 0.0;
    double durationSec = 0.0;
    int midi = 60;
    int8_t spelledStep = -1;  // 0=C..6=B, -1=未指定（保留原谱精准升降号拼写）
    int8_t spelledAlter = 0;  // -2..+2
    Hand hand = Hand::RH;
    int staffNumber = 1;
    int voiceIndex = 1;
    bool isGrace = false;
    int graceOrder = -1;
    bool isTieStop = false;
    bool isTieStart = false;
    int tieChainRootUid = -1; // -1 表示自身为起点
    bool isArpeggiated = false;
    int anchorFinger = 0;     // 0 表示无标注，1-5 为指法
    int velocity = 84;
    std::string lyric;
};

struct GuideNoteEvent {
    int measureIndex = 0;
    int onsetTick = 0;
    int durationTick = 0;
    double onsetSec = 0.0;
    double durationSec = 0.0;
    int midi = 60;
    bool isTieStart = false;
    bool isTieStop = false;
    std::string lyric;
    bool isSlurContinuation = false;
};

struct GuideMelodyTrack {
    std::string name = "旋律";
    std::string clef = "G"; // "G", "G8vb", "F"
    std::vector<GuideNoteEvent> notes;
};

// 保留完整多声部信息，便于在多乐器总谱中切换查看单声部或全部导入 REAPER 多轨
struct ScorePartTrack {
    std::string id;
    std::string name;
    std::string clef = "G";
    int staffCount = 1;
    bool isPiano = false;
    std::vector<NoteEvent> notes;
    std::vector<PedalInterval> pedals;
};

struct ScoreDocument {
    std::string title;
    std::string subtitle;
    std::string credits;
    std::string tempoExpression;
    std::string sourceFormat; // "mscz", "mscx", "musicxml", "mxl", "xml"
    std::wstring sourcePath;

    int ticksPerQuarter = 960;
    int keyFifths = 0; // -7..+7
    double totalDurationSec = 0.0;
    int totalTicks = 0;

    std::vector<TempoPoint> tempoPoints;
    std::vector<TimeSignaturePoint> timeSigPoints;
    std::vector<MeasureTimeline> measureTimelines;

    // 主渲染视图数据（钢琴双手 + 可选旋律引导轨，与 tactum 一致）
    std::vector<NoteEvent> noteEvents;
    std::vector<PedalInterval> pedalIntervals;
    bool hasGuideMelody = false;
    GuideMelodyTrack guideMelody;

    // 全乐谱所有声部（用于多声部切换查看 + 多轨导入 REAPER）
    std::vector<ScorePartTrack> parts;
    int primaryPianoPartIdx = -1;
    int guideMelodyPartIdx = -1;

    std::vector<ScoreMarker> markers;
    std::vector<ScoreChordSymbol> chordSymbols;
    std::vector<ScoreDynamicMark> dynamics;

    bool Empty() const noexcept { return measureTimelines.empty(); }
    int MeasureCount() const noexcept { return static_cast<int>(measureTimelines.size()); }

    double TickToSec(int tick) const noexcept {
        if (tempoPoints.empty() || ticksPerQuarter <= 0) return 0.0;
        if (tick <= 0) return 0.0;
        double sec = 0.0;
        int prevTick = 0;
        double currentBpm = (tempoPoints[0].bpm > 1.0) ? tempoPoints[0].bpm : 100.0;
        for (size_t i = 1; i < tempoPoints.size(); ++i) {
            const auto& tp = tempoPoints[i];
            if (tp.tick >= tick) break;
            sec += static_cast<double>(tp.tick - prevTick) / static_cast<double>(ticksPerQuarter) * (60.0 / currentBpm);
            prevTick = tp.tick;
            currentBpm = (tp.bpm > 1.0) ? tp.bpm : currentBpm;
        }
        sec += static_cast<double>(tick - prevTick) / static_cast<double>(ticksPerQuarter) * (60.0 / currentBpm);
        return sec;
    }

    int SecToTick(double sec) const noexcept {
        if (tempoPoints.empty() || ticksPerQuarter <= 0 || sec <= 0.0) return 0;
        double curSec = 0.0;
        int prevTick = 0;
        double currentBpm = (tempoPoints[0].bpm > 1.0) ? tempoPoints[0].bpm : 100.0;
        for (size_t i = 1; i < tempoPoints.size(); ++i) {
            const auto& tp = tempoPoints[i];
            const double segSec = static_cast<double>(tp.tick - prevTick) / static_cast<double>(ticksPerQuarter) * (60.0 / currentBpm);
            if (curSec + segSec >= sec) {
                const double rem = sec - curSec;
                return prevTick + static_cast<int>(std::llround(rem * (currentBpm / 60.0) * static_cast<double>(ticksPerQuarter)));
            }
            curSec += segSec;
            prevTick = tp.tick;
            currentBpm = (tp.bpm > 1.0) ? tp.bpm : currentBpm;
        }
        const double rem = sec - curSec;
        return prevTick + static_cast<int>(std::llround(rem * (currentBpm / 60.0) * static_cast<double>(ticksPerQuarter)));
    }

    int FindMeasureAtTick(int tick) const noexcept {
        if (measureTimelines.empty()) return 0;
        if (tick <= measureTimelines.front().startTick) return 0;
        if (tick >= measureTimelines.back().endTick) return static_cast<int>(measureTimelines.size()) - 1;
        auto it = std::upper_bound(
            measureTimelines.begin(), measureTimelines.end(), tick,
            [](int t, const MeasureTimeline& m) { return t < m.endTick; });
        if (it == measureTimelines.end()) return static_cast<int>(measureTimelines.size()) - 1;
        return it->measureIndex;
    }

    int FindMeasureAtSec(double sec) const noexcept {
        if (measureTimelines.empty()) return 0;
        if (sec <= measureTimelines.front().startSec) return 0;
        if (sec >= measureTimelines.back().endSec) return static_cast<int>(measureTimelines.size()) - 1;
        auto it = std::upper_bound(
            measureTimelines.begin(), measureTimelines.end(), sec,
            [](double s, const MeasureTimeline& m) { return s < m.endSec; });
        if (it == measureTimelines.end()) return static_cast<int>(measureTimelines.size()) - 1;
        return it->measureIndex;
    }
};

// 力度记号 -> MIDI 力度映射（用于导入 REAPER 时保持强弱动态层次）
inline int DynamicTextToVelocity(const std::string& dyn) noexcept {
    if (dyn == "ppp") return 32;
    if (dyn == "pp") return 46;
    if (dyn == "p") return 60;
    if (dyn == "mp") return 74;
    if (dyn == "mf") return 86;
    if (dyn == "f") return 100;
    if (dyn == "ff") return 112;
    if (dyn == "fff") return 122;
    if (dyn == "fp" || dyn == "sfz" || dyn == "sf") return 114;
    return 84;
}

inline std::string KeyFifthsToLabel(int fifths) {
    static constexpr const char* kNames[15] = {
        "Cb 大调", "Gb 大调", "Db 大调", "Ab 大调", "Eb 大调", "Bb 大调", "F 大调",
        "C 大调",
        "G 大调",  "D 大调",  "A 大调",  "E 大调",  "B 大调",  "F# 大调", "C# 大调",
    };
    const int idx = std::clamp(fifths, -7, 7) + 7;
    return kNames[idx];
}

inline int KeyFifthsToRootPc(int fifths) noexcept {
    const int r = (fifths * 7) % 12;
    return (r + 12) % 12;
}

} // namespace rmf::score
