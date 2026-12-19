#include "rmf/item_edit.h"
#include <sstream>

namespace rmf::mods {
namespace {
using namespace ItemEdit;
using Region = ProjectMarkerItem;
enum Action { Audition, Append, Earlier, Later, Order };

struct Section {
    Region region;
    double offset;
    bool Contains(double time) const {
        return time >= region.startSec - epsilon && time < region.endSec - epsilon;
    }
};

void Arrange(Action action) {
    ProjectContext::RefreshNow();
    auto markers = ProjectContext::Markers();
    std::vector<Region> regions;
    int current = -1;
    auto cursor = GetCursorPositionEx(nullptr);
    for (auto& m : markers) {
        if (!m.isRegion) continue;
        if (cursor >= m.startSec && cursor < m.endSec) current = int(regions.size());
        regions.push_back(m);
    }
    if (regions.empty() || (current < 0 && action != Order)) return Report("编辑光标不在乐段内");
    if (GetPlayStateEx(nullptr) & 4) return Report("正在录音");
    if (action == Audition) {
        auto r = regions[current];
        ScopedUndoBlock undo("RMF：循环试听乐段");
        GetSet_LoopTimeRange2(nullptr, true, true, &r.startSec, &r.endSec, false);
        GetSetRepeatEx(nullptr, 1);
        SetEditCurPos2(nullptr, r.startSec, true, true);
        if (!(GetPlayStateEx(nullptr) & 1)) OnPlayButton();
        return;
    }
    bool append = action == Append;
    int first = current, last = current;
    std::vector<int> sequence;
    if (action == Order) {
        first = 0;
        last = int(regions.size()) - 1;
        std::string order;
        for (auto& r : regions) order += std::to_string(r.number) + " ";
        char text[2048]{};
        if (order.size() >= sizeof(text)) return Report("乐段过多");
        strcpy_s(text, sizeof(text), order.c_str());
        if (!GetUserInputs("编曲顺序", 1, "区域编号", text, sizeof(text))) return;
        std::istringstream input(text);
        int id;
        while (input >> id) {
            auto it = std::find_if(regions.begin(), regions.end(), [id](auto& r) { return r.number == id; });
            int index = int(it - regions.begin());
            if (it == regions.end() || std::find(sequence.begin(), sequence.end(), index) != sequence.end())
                return Report("区域编号无效或重复");
            sequence.push_back(index);
        }
        if (!input.eof() || sequence.size() != regions.size()) return Report("区域编号不完整");
    } else if (append) sequence = {current};
    else {
        if (action == Earlier) --first;
        else ++last;
        if (first < 0 || last >= int(regions.size())) return Report("没有相邻乐段");
        sequence = {last, first};
    }

    double a = regions[first].startSec, b = regions[last].endSec;
    for (int i = 0; i < int(regions.size()); ++i) {
        if ((i < first || i > last) && regions[i].startSec < b - epsilon && regions[i].endSec > a + epsilon)
            return Report("乐段重叠");
        if (i > first && i <= last && std::abs(regions[i - 1].endSec - regions[i].startSec) > epsilon)
            return Report("乐段未首尾相接");
    }
    double destination = append ? (std::max)(GetProjectLength(nullptr), b) : a;
    double next = destination;
    std::vector<Section> sections;
    for (int i : sequence) {
        sections.push_back({regions[i], next - regions[i].startSec});
        next += regions[i].endSec - regions[i].startSec;
    }
    for (int i = 0; i < CountTempoTimeSigMarkers(nullptr); ++i) {
        double time, beat, bpm;
        int measure, num, den;
        bool linear;
        if (!GetTempoTimeSigMarker(nullptr, i, &time, &measure, &beat, &bpm, &num, &den, &linear) ||
            (time < next && (time > a + epsilon || linear))) return Report("范围内有速度或拍号变化");
    }
    struct Entry { MediaItem* item; double position; std::string data; };
    std::vector<Entry> items;
    std::map<TrackEnvelope*, std::vector<Point>> curves;
    for (int i = 0; i < CountMediaItems(nullptr); ++i) {
        auto item = GetMediaItem(nullptr, i);
        if (!Intersects(item, a, b)) continue;
        auto it = std::find_if(sections.begin(), sections.end(), [&](auto& s) { return s.Contains(Start(item)); });
        if (it == sections.end() || Start(item) + Length(item) > it->region.endSec + epsilon || Locked(item))
            return Report("对象跨越乐段边界或已锁定");
        auto data = append ? Chunk(item) : std::string{};
        if (append && data.empty()) return Report("无法读取乐段对象");
        items.push_back({item, Start(item) + it->offset, std::move(data)});
    }
    for (int i = 0; i < CountTracks(nullptr); ++i) {
        auto track = GetTrack(nullptr, i);
        for (int j = 0; j < CountTrackEnvelopes(track); ++j) {
            auto env = GetTrackEnvelope(track, j);
            if (CountAutomationItems(env)) return Report("轨道含自动化对象");
            if (append && !Points(env, destination, next).empty()) return Report("目标已有包络点");
            for (auto p : Points(env, a, b))
                for (auto& s : sections) if (s.Contains(p.time)) {
                    p.time += s.offset;
                    curves[env].push_back(p);
                    break;
                }
        }
    }

    ScopedUndoBlock undo("RMF：编排乐段");
    IdMap ids;
    std::vector<MediaItem*> created;
    for (auto& entry : items) {
        if (append) {
            auto copy = Clone(GetMediaItem_Track(entry.item), entry.data, entry.position, ids);
            if (!copy) {
                for (auto c : created) DeleteTrackMediaItem(GetMediaItem_Track(c), c);
                return Report("乐段复制失败");
            }
            created.push_back(copy);
        } else if (!SetMediaItemInfo_Value(entry.item, "D_POSITION", entry.position)) return Report("对象移动失败");
    }
    bool ok = true;
    for (auto& [env, points] : curves) {
        if (!append) ok &= DeleteEnvelopePointRange(env, a - epsilon, b - epsilon);
        for (auto p : points) ok &= Insert(env, p);
        Envelope_SortPoints(env);
    }
    for (int i = 0; i < int(markers.size()); ++i) {
        auto& m = markers[i];
        for (auto& s : sections) if (s.Contains(m.startSec)) {
            double x = m.startSec + s.offset, y = m.endSec + s.offset;
            if (append) ok &= AddProjectMarker2(nullptr, m.isRegion, x, y, m.name.c_str(), -1, m.colorNative) >= 0;
            else ok &= SetProjectMarkerByIndex2(nullptr, i, m.isRegion, x, y, -1, m.name.c_str(), m.colorNative, 2);
            break;
        }
    }
    if (!append) SetProjectMarkerByIndex2(nullptr, -1, false, 0, 0, -1, "", 0, 2);
    for (auto& s : sections)
        if (s.Contains(cursor)) SetEditCurPos2(nullptr, cursor + s.offset, true, false);
    UpdateTimeline();
    UpdateArrange();
    ProjectContext::RefreshNow();
    if (!ok) Report("部分乐段数据写入失败");
}

class Arranger : public ActionMod {
public:
    const char* Id() const noexcept override { return "arranger-track"; }
    const char* DisplayName() const noexcept override { return "编曲轨"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 35; }
    const char* MenuIcon() const noexcept override { return "🗂️"; }
    void BindActions() override {
        Bind("RMF_REGION_AUDITION", "循环试听", [] { Arrange(Audition); }, {}, "🔁");
        Bind("RMF_REGION_APPEND", "复制到工程末尾", [] { Arrange(Append); }, {}, "📋");
        Bind("RMF_REGION_EARLIER", "前移乐段", [] { Arrange(Earlier); }, {}, "⏮️");
        Bind("RMF_REGION_LATER", "后移乐段", [] { Arrange(Later); }, {}, "⏭️");
        Bind("RMF_REGION_ORDER", "编曲顺序…", [] { Arrange(Order); }, {}, "📑");
        Context("Ruler/arrange context");
    }
};
RMF_REGISTER_MOD(Arranger)
}
}
