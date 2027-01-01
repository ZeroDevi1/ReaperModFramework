#include "rmf/item_edit.h"
#include <set>

namespace rmf::mods {
namespace {
using namespace ItemEdit;
enum Operation { Duplicate, Repeat, Copy, Paste, Stretch, Transpose, Split };

struct Control {
    bool selected, muted;
    double pos;
    int status, channel, number, value, shape;
    double tension;
};

struct Expression {
    std::vector<Control> controls;
    std::map<int, std::vector<Point>> curves;
    std::set<int> numbers;
};
Expression clipboard;

std::set<int> Controllers() {
    std::set<int> result{1, 11};
    int extra = StateStore::GetInt("phrase_extra_cc", 0, 119, 2);
    if (extra && extra != 32) result.insert(extra);
    return result;
}

std::vector<Control> Controls(MediaItem* item, const std::set<int>& numbers, std::vector<int>* indices = nullptr) {
    auto take = GetActiveTake(item);
    int n = 0, count = 0, text = 0;
    MIDI_CountEvts(take, &n, &count, &text);
    std::vector<Control> out;
    const double start = Start(item), length = Length(item);
    for (int i = 0; i < count; ++i) {
        Control c{};
        double ppq = 0;
        if (!MIDI_GetCC(take, i, &c.selected, &c.muted, &ppq, &c.status, &c.channel, &c.number, &c.value) ||
            c.status != 0xB0 || !numbers.contains(c.number)) continue;
        c.pos = (MIDI_GetProjTimeFromPPQPos(take, ppq) - start) / length;
        if (c.pos < -epsilon || c.pos >= 1 - epsilon) continue;
        if (indices) {
            indices->push_back(i);
            continue;
        }
        MIDI_GetCCShape(take, i, &c.shape, &c.tension);
        out.push_back(c);
    }
    return out;
}

bool PasteControls(MediaItem* item) {
    auto take = GetActiveTake(item);
    std::set<int> affected;
    for (auto& c : clipboard.controls) affected.insert(c.number);
    std::vector<int> remove;
    Controls(item, affected, &remove);
    MIDI_DisableSort(take);
    bool ok = true;
    for (auto it = remove.rbegin(); it != remove.rend(); ++it) ok &= MIDI_DeleteCC(take, *it);
    int n = 0, index = 0, text = 0;
    MIDI_CountEvts(take, &n, &index, &text);
    const bool defer = true;
    const double start = Start(item), length = Length(item);
    for (const auto& c : clipboard.controls) {
        auto ppq = MIDI_GetPPQPosFromProjTime(take, start + c.pos * length);
        if (!MIDI_InsertCC(take, c.selected, c.muted, ppq, c.status, c.channel, c.number, c.value) ||
            !MIDI_SetCCShape(take, index++, c.shape, c.tension, &defer)) {
            ok = false;
            break;
        }
    }
    MIDI_Sort(take);
    MidiEditorContext::InvalidateControllers(take);
    return ok;
}

double Sample(TrackEnvelope* env, double t) {
    double value = 0, d1 = 0, d2 = 0, d3 = 0;
    Envelope_Evaluate(env, t, 48000, 1, &value, &d1, &d2, &d3);
    return value;
}

void Edit(Operation op) {
    if (GetPlayStateEx(nullptr) & 4) return Report("正在录音");
    if (CountSelectedMediaItems(nullptr) != 1) return Report("请选择一个 MIDI Item");
    auto item = GetSelectedMediaItem(nullptr, 0);
    auto take = GetActiveTake(item);
    if (!take || !TakeIsMIDI(take) || CountTakes(item) != 1 || Locked(item))
        return Report("需要未锁定的单 Take MIDI Item");
    if ((op == Transpose || op == Paste || op == Copy) && !Independent(item))
        return Report("需要独立、未循环的 MIDI 源");
    auto track = GetMediaItem_Track(item);
    double start = Start(item), length = Length(item), end = start + length;
    if (length < 0.001) return Report("乐句过短");
    if (op == Transpose) {
        auto delta = AskNumber("乐句移调", "半音增量", 0, -48, 48, true);
        if (!delta || !*delta) return;
        auto reserved = PhraseContext::ProtectedNotes(track);
        PitchPlan plan;
        for (auto note : Notes(item)) {
            int p = note.pitch + int(*delta);
            if (p < 0 || p > 127 || reserved[p]) return Report("音高超出范围或占用键位开关");
            plan.emplace_back(note.index, p);
        }
        if (plan.empty()) return Report("没有可移调音符");
        ScopedUndoBlock undo("RMF：乐句移调");
        if (!WritePitches(item, plan)) Report("音高写入失败");
        return;
    }

    int copies = op == Duplicate ? 1 : 0;
    double ratio = 1, cursor = GetCursorPositionEx(nullptr);
    if (op == Repeat) {
        auto value = AskNumber("重复乐句", "新增次数", 2, 1, 64, true);
        if (!value) return;
        copies = int(*value);
    }
    if (op == Stretch) {
        auto value = AskNumber("拉伸乐句", "时长百分比", 150, 10, 1000);
        if (!value || *value == 100) return;
        ratio = *value / 100;
    }
    if (op == Split && (cursor <= start + epsilon || cursor >= end - epsilon))
        return Report("编辑光标在乐句外");
    if (op == Paste && clipboard.curves.empty() && clipboard.controls.empty()) return Report("没有已复制的表情");

    const auto limit = start + length * (std::max)(1.0 + copies, ratio);
    for (int i = 0; i < CountTrackMediaItems(track); ++i) {
        auto other = GetTrackMediaItem(track, i);
        if (other != item && Intersects(other, start, limit)) return Report("同轨对象重叠");
    }
    Expression data;
    data.numbers = op == Paste ? clipboard.numbers : Controllers();
    std::map<int, TrackEnvelope*> envs;
    std::set<TrackEnvelope*> used;
    for (int cc : data.numbers) {
        if (op == Paste && !clipboard.curves.contains(cc)) continue;
        auto env = PhraseContext::expression ? PhraseContext::expression(track, cc) : nullptr;
        if (!env) {
            if (op == Paste) return Report("目标轨缺少对应包络");
            continue;
        }
        if (!used.insert(env).second || CountAutomationItems(env)) return Report("包络关联冲突或包含自动化对象");
        if (limit > end + epsilon && !Points(env, end, limit).empty()) return Report("目标区间已有包络点");
        auto points = Points(env, start, end);
        if (op != Paste && points.empty()) continue;
        envs[cc] = env;
        if (op != Paste) {
            if (points.front().time > start + epsilon)
                points.insert(points.begin(), Point{start, Sample(env, start), 0, 0, false});
            if (points.back().time < end - 0.00001)
                points.push_back({end - 0.00001, Sample(env, end - 0.00001), 0, 0, false});
            for (auto& point : points) point.time = (point.time - start) / length;
            data.curves[cc] = std::move(points);
        }
    }
    if (op == Copy) {
        data.controls = Controls(item, data.numbers);
        if (data.controls.empty() && data.curves.empty()) return Report("乐句没有表情数据");
        clipboard = std::move(data);
        return;
    }
    auto chunk = copies ? Chunk(item) : std::string{};
    if (copies && chunk.empty()) return Report("无法读取乐句");
    ScopedUndoBlock undo("RMF：编辑 MIDI 乐句与表情");
    std::vector<MediaItem*> created;
    for (int i = 1; i <= copies; ++i) {
        IdMap ids;
        auto clone = Clone(track, chunk, start + length * i, ids);
        if (!clone) {
            for (auto copy : created) DeleteTrackMediaItem(track, copy);
            return Report("乐句复制失败");
        }
        created.push_back(clone);
    }
    if (op == Stretch) {
        auto rate = GetMediaItemTakeInfo_Value(take, "D_PLAYRATE");
        if (!SetMediaItemTakeInfo_Value(take, "D_PLAYRATE", rate / ratio) ||
            !SetMediaItemInfo_Value(item, "D_LENGTH", length * ratio)) return Report("乐句拉伸失败");
    }
    if (op == Split && !SplitMediaItem(item, cursor)) return Report("乐句拆分失败");
    if (op == Paste && !clipboard.controls.empty() && !PasteControls(item)) return Report("表情写入失败");
    for (auto [cc, env] : envs) {
        bool ok = true;
        if (op == Split) {
            if (Points(env, cursor, cursor + 2 * epsilon).empty())
                ok = Insert(env, {cursor, Sample(env, cursor), 0, 0, false});
        } else {
            auto& points = op == Paste ? clipboard.curves.at(cc) : data.curves.at(cc);
            double a = copies ? end : start;
            double b = start + length * (ratio + copies);
            double before = Sample(env, a - 0.000001), after = Sample(env, limit);
            bool hasEndPoint = !Points(env, b, b + 2 * epsilon).empty();
            bool hasStartGuard = !Points(env, a - 0.000001, a).empty();
            if (!copies && !Points(env, start, end).empty() &&
                !DeleteEnvelopePointRange(env, start - epsilon, end - epsilon)) return Report("包络替换失败");
            if (a > 0.000001 && !hasStartGuard)
                ok &= Insert(env, {a - 0.000001, before, 1, 0, false});
            for (int i = copies ? 1 : 0; i <= copies; ++i)
                for (auto p : points) {
                    p.time = start + length * (i + p.time * ratio);
                    ok &= Insert(env, p);
                }
            if (b < limit - epsilon || !hasEndPoint)
                ok &= Insert(env, {b, after, 0, 0, false});
        }
        Envelope_SortPoints(env);
        if (!ok) return Report("包络写入失败");
    }
    UpdateItemInProject(item);
    UpdateArrange();
}

class Phrase : public ActionMod {
public:
    const char* Id() const noexcept override { return "phrase-editing"; }
    const char* DisplayName() const noexcept override { return "MIDI 乐句"; }
    ModDomain Domain() const noexcept override { return ModDomain::MidiEditing; }
    int Priority() const noexcept override { return 31; }
    bool MidiActions() const override { return true; }
    const char* MenuIcon() const noexcept override { return "🎵"; }
    void BindActions() override {
        Bind("RMF_PHRASE_DUPLICATE", "复制到后方", [] { Edit(Duplicate); }, {}, "📋");
        Bind("RMF_PHRASE_REPEAT", "重复乐句…", [] { Edit(Repeat); }, {}, "🔁");
        Bind("RMF_PHRASE_COPY", "复制表情", [] { Edit(Copy); }, {}, "📤");
        Bind("RMF_PHRASE_PASTE", "粘贴表情", [] { Edit(Paste); }, {}, "📝");
        Bind("RMF_PHRASE_STRETCH", "拉伸乐句…", [] { Edit(Stretch); }, {}, "📏");
        Bind("RMF_PHRASE_TRANSPOSE", "乐句移调…", [] { Edit(Transpose); }, {}, "🎹");
        Bind("RMF_PHRASE_SPLIT", "在光标处拆分", [] { Edit(Split); }, {}, "✂️");
        Bind("RMF_PHRASE_CC", "设置附加 CC…", [] {
            auto cc = AskNumber("附加表情", "CC 编号", StateStore::GetInt("phrase_extra_cc", 0, 119, 2), 0, 119, true);
            if (cc && *cc != 32) StateStore::SetInt("phrase_extra_cc", int(*cc));
            else if (cc) Report("CC32 用于音色库选择");
        }, {}, "🎛️");
        Context("Media item context");
        Context("MIDI piano roll context");
    }
};
RMF_REGISTER_MOD(Phrase)
}
}
