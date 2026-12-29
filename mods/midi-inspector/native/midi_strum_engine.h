#pragma once

#include "rmf/reaper_bridge.h"

#include <cstdint>
#include <vector>

namespace rmf::strum {

enum class SpreadUnit : int {
    Milliseconds = 0, // 毫秒跨度（适合吉他拨片自然扫弦）
    BeatFraction = 1, // 节拍比例（随工程 BPM 缩放，适合竖琴与琶音）
};

struct StrumParams {
    bool noteStarts = true;
    int startStrength = 35;    // -100..+100（正=下扫 低->高，负=上扫 高->低）
    int startSlope = 0;        // -100..+100（正=渐快，负=渐慢）
    int startPosition = 100;   // -100..+100（+100首音锁定后延，0居中，-100尾音锁定前推）
    bool fixedNoteEnds = true; // 仅启用起音且关闭尾音时锁定原结束点

    bool noteEnds = false;
    int endStrength = 0;       // -100..+100
    int endSlope = 0;          // -100..+100

    SpreadUnit spreadUnit = SpreadUnit::Milliseconds;
    int maxSpreadMs = 60;      // 10..250 ms
    int maxSpreadBeatIdx = 2;  // 0=1/32, 1=1/16, 2=1/8, 3=1/4

    bool alternateDirection = false; // 多和弦连续框选时奇偶交替上下扫
    int velocitySlope = 0;           // -100..+100（沿扫弦方向力度渐变）
};

struct StrumNoteOrig {
    int curNoteIdx = 0;
    bool sel = false;
    bool muted = false;
    double origStartPpq = 0.0;
    double origEndPpq = 0.0;
    double curStartPpq = 0.0;
    double curEndPpq = 0.0;
    double origStartSec = 0.0;
    double origEndSec = 0.0;
    double origStartQn = 0.0;
    int chan = 0;
    int pitch = 60;
    int origVel = 96;
    int curVel = 96;
    int groupIdx = -1;
    int pitchRank = 0; // 在所属和弦组内按音高升序的序号 0..groupSize-1
    int groupSize = 1;
};

struct StrumSession {
    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
    std::vector<StrumNoteOrig> notes;
    int chordGroupCount = 0;
    bool dirty = false;

    bool IsActiveFor(MediaItem_Take* tk) const noexcept {
        return take != nullptr && take == tk && !notes.empty();
    }
    void Clear() noexcept {
        take = nullptr;
        item = nullptr;
        track = nullptr;
        notes.clear();
        chordGroupCount = 0;
        dirty = false;
    }
};

// 斜率非线性映射 u in [0, 1] -> [0, 1]（正值渐快，负值渐慢，供算法与迷你曲线绘制共用）
double EvalSlopeCurve(double u, int slopePct) noexcept;

// 节拍跨度档位元数据（0=1/32, 1=1/16, 2=1/8, 3=1/4）
const char* BeatSpreadLabel(int beatIdx) noexcept;
double BeatSpreadQn(int beatIdx) noexcept;

// 非破坏性预览会话：Begin -> Preview（任意次无撤销实时调整）-> Commit（单步 Undo）或 Reset
bool BeginSession(StrumSession& session, MediaItem_Take* take, MediaItem* item, MediaTrack* track);
bool PreviewSession(StrumSession& session, const StrumParams& params);
bool ResetSession(StrumSession& session);
bool CommitSession(StrumSession& session, const StrumParams& params);

// 一次性快捷扫弦（供快捷键 / 菜单直接调用，内部自动完成快照与单步 ScopedUndoBlock）
bool ApplyOneShot(MediaItem_Take* take, MediaItem* item, MediaTrack* track, const StrumParams& params);

} // namespace rmf::strum
