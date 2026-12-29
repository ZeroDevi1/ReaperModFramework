#include "midi_strum_engine.h"

#include "rmf/phrase_context.h"

#include <algorithm>
#include <cmath>
#include <numeric>

namespace rmf::strum {
namespace {

constexpr double kChordClusterToleranceQn = 0.125; // 1/32 音符容差（对齐 Cubase 16 和弦聚类阈值）
constexpr double kMinNoteDurationPpq = 15.0;       // 防止极端扫弦把短音符压扁为 0 或翻转起止

struct BeatPreset {
    const char* label;
    double qn;
};

constexpr BeatPreset kBeatPresets[] = {
    {"1/32", 0.125},
    {"1/16", 0.25},
    {"1/8", 0.5},
    {"1/4", 1.0},
};

double ResolveMaxSpreadSec(double anchorQn, double anchorSec, const StrumParams& params) noexcept {
    if (params.spreadUnit == SpreadUnit::Milliseconds) {
        return std::clamp(params.maxSpreadMs, 10, 250) / 1000.0;
    }
    const double qnSpan = BeatSpreadQn(params.maxSpreadBeatIdx);
    if (TimeMap2_QNToTime) {
        const double endSec = TimeMap2_QNToTime(nullptr, anchorQn + qnSpan);
        const double dt = endSec - anchorSec;
        if (dt > 1e-4 && dt < 4.0) return dt;
    }
    return qnSpan * 0.5; // 120 BPM 兜底
}

// MIDI_Sort 会按起音重排音符索引；每次排序后立即按当前起止 PPQ/音高/通道/力度精确回填 curNoteIdx，
// 避免连续拖动上扫/下扫或重置时因索引漂移误改其他音符。
void RemapNoteIndicesAfterSort(StrumSession& session) noexcept {
    if (!session.take || session.notes.empty() || !MIDI_CountEvts || !MIDI_GetNote) return;
    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(session.take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return;

    struct RawNote {
        bool sel = false;
        bool muted = false;
        double s = 0.0;
        double e = 0.0;
        int ch = 0;
        int p = 0;
        int v = 0;
        bool matched = false;
    };
    std::vector<RawNote> raw(static_cast<size_t>(noteCnt));
    for (int i = 0; i < noteCnt; ++i) {
        auto& r = raw[static_cast<size_t>(i)];
        MIDI_GetNote(session.take, i, &r.sel, &r.muted, &r.s, &r.e, &r.ch, &r.p, &r.v);
    }

    auto findMatch = [&](const StrumNoteOrig& n, double tolPpq) -> int {
        int bestIdx = -1;
        double bestErr = 1e30;
        for (int i = 0; i < noteCnt; ++i) {
            const auto& r = raw[static_cast<size_t>(i)];
            if (r.matched) continue;
            if (r.p != n.pitch || r.ch != n.chan || r.sel != n.sel || r.muted != n.muted || r.v != n.curVel) {
                continue;
            }
            const double err = std::fabs(r.s - n.curStartPpq) + std::fabs(r.e - n.curEndPpq);
            if (err <= tolPpq && err < bestErr) {
                bestErr = err;
                bestIdx = i;
            }
        }
        return bestIdx;
    };

    for (auto& n : session.notes) {
        int idx = findMatch(n, 0.5);
        if (idx < 0) idx = findMatch(n, 4.0);
        if (idx >= 0) {
            raw[static_cast<size_t>(idx)].matched = true;
            n.curNoteIdx = idx;
        }
    }
}

void WriteOriginalNotesRaw(StrumSession& session) noexcept {
    if (!session.take || session.notes.empty() || !MIDI_SetNote) return;
    if (MIDI_DisableSort) MIDI_DisableSort(session.take);
    bool noSort = true;
    for (auto& n : session.notes) {
        bool sel = n.sel;
        bool muted = n.muted;
        double s = n.origStartPpq;
        double e = n.origEndPpq;
        int ch = n.chan;
        int p = n.pitch;
        int v = n.origVel;
        MIDI_SetNote(session.take, n.curNoteIdx, &sel, &muted, &s, &e, &ch, &p, &v, &noSort);
        n.curStartPpq = s;
        n.curEndPpq = e;
        n.curVel = v;
    }
    if (MIDI_Sort) MIDI_Sort(session.take);
    RemapNoteIndicesAfterSort(session);
    if (session.item && UpdateItemInProject) UpdateItemInProject(session.item);
}

void ApplyParamsRaw(StrumSession& session, const StrumParams& params) noexcept {
    if (!session.take || session.notes.empty() || !MIDI_SetNote || !MIDI_GetPPQPosFromProjTime) return;

    // 预计算每个和弦组的锚点 QN 与秒数
    std::vector<double> grpAnchorQn(static_cast<size_t>((std::max)(0, session.chordGroupCount)), 0.0);
    std::vector<double> grpAnchorSec(static_cast<size_t>((std::max)(0, session.chordGroupCount)), 0.0);
    std::vector<bool> grpInit(static_cast<size_t>((std::max)(0, session.chordGroupCount)), false);
    for (const auto& n : session.notes) {
        if (n.groupIdx < 0 || n.groupIdx >= session.chordGroupCount) continue;
        const size_t gi = static_cast<size_t>(n.groupIdx);
        if (!grpInit[gi] || n.origStartQn < grpAnchorQn[gi]) {
            grpAnchorQn[gi] = n.origStartQn;
            grpAnchorSec[gi] = n.origStartSec;
            grpInit[gi] = true;
        }
    }

    if (MIDI_DisableSort) MIDI_DisableSort(session.take);
    bool noSort = true;

    for (auto& n : session.notes) {
        double newStartPpq = n.origStartPpq;
        double newEndPpq = n.origEndPpq;
        int newVel = n.origVel;

        if (n.groupSize >= 2 && n.groupIdx >= 0 && n.groupIdx < session.chordGroupCount) {
            const double denom = static_cast<double>(n.groupSize - 1);
            const bool flipOdd = params.alternateDirection && ((n.groupIdx & 1) != 0);
            const double maxSpreadSec = ResolveMaxSpreadSec(
                grpAnchorQn[static_cast<size_t>(n.groupIdx)],
                grpAnchorSec[static_cast<size_t>(n.groupIdx)],
                params);

            // 1. 起音扫弦（Note Starts）
            double startOrderU = static_cast<double>(n.pitchRank) / denom;
            if (params.noteStarts) {
                const int effStr = flipOdd ? -params.startStrength : params.startStrength;
                const bool downstroke = (effStr >= 0);
                startOrderU = downstroke
                                  ? (static_cast<double>(n.pitchRank) / denom)
                                  : (static_cast<double>(n.groupSize - 1 - n.pitchRank) / denom);

                const double mag = std::abs(effStr) / 100.0;
                const double totalSpreadSec = maxSpreadSec * mag;
                const double curved = EvalSlopeCurve(startOrderU, params.startSlope);
                // Position: +100% -> anchor=0 (首音锁定后延), 0% -> 居中, -100% -> anchor=1 (尾音锁定前推)
                const double posNorm = std::clamp(params.startPosition, -100, 100) / 100.0;
                const double anchorFrac = (1.0 - posNorm) * 0.5;
                const double deltaSec = (curved - anchorFrac) * totalSpreadSec;

                const double nextStartSec = (std::max)(0.0, n.origStartSec + deltaSec);
                newStartPpq = (std::max)(0.0, MIDI_GetPPQPosFromProjTime(session.take, nextStartSec));
            }

            // 2. 尾音处理（Fixed Note Ends vs 随起音平移 vs 独立 Note Ends 扫弦）
            if (params.noteEnds) {
                const int effEndStr = flipOdd ? -params.endStrength : params.endStrength;
                const bool endDown = (effEndStr >= 0);
                const double endU = endDown
                                        ? (static_cast<double>(n.pitchRank) / denom)
                                        : (static_cast<double>(n.groupSize - 1 - n.pitchRank) / denom);
                const double mag = std::abs(effEndStr) / 100.0;
                const double totalEndSpreadSec = maxSpreadSec * mag;
                const double curvedEnd = EvalSlopeCurve(endU, params.endSlope);
                const double deltaEndSec = (curvedEnd - 0.5) * totalEndSpreadSec;
                const double nextEndSec = (std::max)(0.0, n.origEndSec + deltaEndSec);
                newEndPpq = MIDI_GetPPQPosFromProjTime(session.take, nextEndSec);
            } else if (params.noteStarts) {
                if (params.fixedNoteEnds) {
                    newEndPpq = n.origEndPpq;
                } else {
                    const double origDur = (std::max)(kMinNoteDurationPpq, n.origEndPpq - n.origStartPpq);
                    newEndPpq = newStartPpq + origDur;
                }
            }

            if (newEndPpq < newStartPpq + kMinNoteDurationPpq) {
                newEndPpq = newStartPpq + kMinNoteDurationPpq;
            }

            // 3. 力度斜率（沿扫弦顺序平滑渐强/渐弱）
            if (params.velocitySlope != 0) {
                const double vs = std::clamp(params.velocitySlope, -100, 100) / 100.0;
                const double velDelta = (startOrderU - 0.5) * (vs * 44.0);
                newVel = std::clamp(n.origVel + static_cast<int>(std::lround(velDelta)), 1, 127);
            }
        }

        bool sel = n.sel;
        bool muted = n.muted;
        int ch = n.chan;
        int p = n.pitch;
        MIDI_SetNote(session.take, n.curNoteIdx, &sel, &muted, &newStartPpq, &newEndPpq, &ch, &p, &newVel, &noSort);
        n.curStartPpq = newStartPpq;
        n.curEndPpq = newEndPpq;
        n.curVel = newVel;
    }

    if (MIDI_Sort) MIDI_Sort(session.take);
    RemapNoteIndicesAfterSort(session);
    if (session.item && UpdateItemInProject) UpdateItemInProject(session.item);
}

} // namespace

double EvalSlopeCurve(double u, int slopePct) noexcept {
    u = std::clamp(u, 0.0, 1.0);
    const double s = std::clamp(slopePct, -100, 100) / 100.0;
    if (std::fabs(s) < 1e-4) return u;
    const double gamma = std::pow(3.2, std::fabs(s));
    // 正斜率：前宽后密（渐快加速）；负斜率：前密后宽（渐慢减速）
    return (s > 0.0) ? (1.0 - std::pow(1.0 - u, gamma)) : std::pow(u, gamma);
}

const char* BeatSpreadLabel(int beatIdx) noexcept {
    const int idx = std::clamp(beatIdx, 0, static_cast<int>(std::size(kBeatPresets)) - 1);
    return kBeatPresets[idx].label;
}

double BeatSpreadQn(int beatIdx) noexcept {
    const int idx = std::clamp(beatIdx, 0, static_cast<int>(std::size(kBeatPresets)) - 1);
    return kBeatPresets[idx].qn;
}

bool BeginSession(StrumSession& session, MediaItem_Take* take, MediaItem* item, MediaTrack* track) {
    session.Clear();
    if (!take || !TakeIsMIDI || !TakeIsMIDI(take) || !MIDI_CountEvts || !MIDI_GetNote ||
        !MIDI_GetProjTimeFromPPQPos || !MIDI_GetProjQNFromPPQPos) {
        return false;
    }

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (noteCnt <= 0) return false;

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

    const auto protectedNotes = PhraseContext::ProtectedNotes(track);
    std::vector<StrumNoteOrig> notes;
    notes.reserve(static_cast<size_t>(noteCnt));

    for (int i = 0; i < noteCnt; ++i) {
        StrumNoteOrig n{};
        n.curNoteIdx = i;
        if (!MIDI_GetNote(take, i, &n.sel, &n.muted, &n.origStartPpq, &n.origEndPpq, &n.chan, &n.pitch, &n.origVel)) {
            continue;
        }
        if (hasSelected && !n.sel) continue;
        if (n.pitch >= 0 && n.pitch < 128 && protectedNotes.test(static_cast<size_t>(n.pitch))) continue;
        n.curStartPpq = n.origStartPpq;
        n.curEndPpq = n.origEndPpq;
        n.curVel = n.origVel;
        n.origStartSec = MIDI_GetProjTimeFromPPQPos(take, n.origStartPpq);
        n.origEndSec = MIDI_GetProjTimeFromPPQPos(take, n.origEndPpq);
        n.origStartQn = MIDI_GetProjQNFromPPQPos(take, n.origStartPpq);
        notes.push_back(n);
    }

    if (notes.size() < 2) return false;

    // 按起音时间排序索引，按 1/32 音符容差聚类和弦组
    std::vector<size_t> order(notes.size());
    std::iota(order.begin(), order.end(), 0);
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (std::fabs(notes[a].origStartQn - notes[b].origStartQn) > 1e-6) {
            return notes[a].origStartQn < notes[b].origStartQn;
        }
        return notes[a].pitch < notes[b].pitch;
    });

    int groupCount = 0;
    size_t i = 0;
    while (i < order.size()) {
        const double anchorQn = notes[order[i]].origStartQn;
        size_t j = i + 1;
        while (j < order.size() && (notes[order[j]].origStartQn - anchorQn) <= kChordClusterToleranceQn) {
            ++j;
        }
        const int sz = static_cast<int>(j - i);
        if (sz >= 2) {
            std::vector<size_t> grp(order.begin() + static_cast<ptrdiff_t>(i),
                                    order.begin() + static_cast<ptrdiff_t>(j));
            std::sort(grp.begin(), grp.end(), [&](size_t a, size_t b) {
                if (notes[a].pitch != notes[b].pitch) return notes[a].pitch < notes[b].pitch;
                return notes[a].curNoteIdx < notes[b].curNoteIdx;
            });
            for (int r = 0; r < sz; ++r) {
                auto& dst = notes[grp[static_cast<size_t>(r)]];
                dst.groupIdx = groupCount;
                dst.pitchRank = r;
                dst.groupSize = sz;
            }
            ++groupCount;
        }
        i = j;
    }

    if (groupCount <= 0) return false;

    session.take = take;
    session.item = item;
    session.track = track;
    session.notes = std::move(notes);
    session.chordGroupCount = groupCount;
    session.dirty = false;
    return true;
}

bool PreviewSession(StrumSession& session, const StrumParams& params) {
    if (!session.take || session.notes.empty()) return false;
    ApplyParamsRaw(session, params);
    session.dirty = true;
    return true;
}

bool ResetSession(StrumSession& session) {
    if (!session.take || session.notes.empty()) return false;
    WriteOriginalNotesRaw(session);
    session.dirty = false;
    return true;
}

bool CommitSession(StrumSession& session, const StrumParams& params) {
    if (!session.take || session.notes.empty()) return false;
    // 先无撤销还原原始位置，再在单个 ScopedUndoBlock 内一次性写入最终结果
    if (session.dirty) {
        WriteOriginalNotesRaw(session);
    }
    {
        ScopedUndoBlock undo("RMF：MIDI 扫弦");
        ApplyParamsRaw(session, params);
    }
    MediaItem_Take* tk = session.take;
    MediaItem* it = session.item;
    MediaTrack* tr = session.track;
    session.Clear();
    // 若用户继续微调，下次操作自动以最新固化结果为新基准
    (void)tk;
    (void)it;
    (void)tr;
    return true;
}

bool ApplyOneShot(MediaItem_Take* take, MediaItem* item, MediaTrack* track, const StrumParams& params) {
    StrumSession sess{};
    if (!BeginSession(sess, take, item, track)) return false;
    return CommitSession(sess, params);
}

} // namespace rmf::strum
