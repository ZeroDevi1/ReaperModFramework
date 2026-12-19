#pragma once
#include "action_mod.h"
#include "phrase_context.h"
#include <algorithm>
#include <map>
#include <cstring>

namespace rmf::ItemEdit {
constexpr double epsilon = 1e-7;
inline double Start(MediaItem* item) { return GetMediaItemInfo_Value(item, "D_POSITION"); }
inline double Length(MediaItem* item) { return GetMediaItemInfo_Value(item, "D_LENGTH"); }
inline bool Locked(MediaItem* item) { return (int(GetMediaItemInfo_Value(item, "C_LOCK")) & 1) != 0; }
inline bool Intersects(MediaItem* item, double a, double b) {
    return Start(item) < b - epsilon && Start(item) + Length(item) > a + epsilon;
}

inline std::string Chunk(MediaItem* item) {
    for (int size = 65536; size <= 16 * 1024 * 1024; size *= 2) {
        std::string data(size, '\0');
        if (!GetItemStateChunk(item, data.data(), size, false)) continue;
        auto used = data.find('\0');
        if (used == std::string::npos || used + 1 >= data.size()) continue;
        data.resize(used);
        if (data.ends_with(">\n") || data.ends_with(">")) return data;
    }
    return {};
}

// 同一份源在副本内保留关联，副本与原工程分离。
using IdMap = std::map<std::string, std::string>;
inline MediaItem* Clone(MediaTrack* track, std::string data, double pos, IdMap& ids) {
    for (size_t i = 0; i < data.size();) {
        auto end = data.find('\n', i);
        if (end == std::string::npos) break;
        auto field = data.find_first_not_of(" \t", i);
        auto separator = data.find(' ', field);
        if (separator < end) {
            auto tag = data.substr(field, separator - field);
            if (tag == "GUID" || tag == "IGUID" || tag == "FXID" || tag == "EGUID" || tag == "POOLEDEVTS") {
                auto start = separator + 1;
                if (start + 38 > end || data[start] != '{' || data[start + 37] != '}') return nullptr;
                auto& replacement = ids[data.substr(start, 38)];
                if (replacement.empty()) {
                    GUID id{};
                    char buf[64]{};
                    genGuid(&id);
                    guidToString(&id, buf);
                    replacement = buf;
                }
                data.replace(start, 38, replacement);
            }
        }
        i = end + 1;
    }
    auto item = AddMediaItemToTrack(track);
    if (!item) return nullptr;
    if (!SetItemStateChunk(item, data.c_str(), false) || !SetMediaItemInfo_Value(item, "D_POSITION", pos)) {
        DeleteTrackMediaItem(track, item);
        return nullptr;
    }
    SetMediaItemSelected(item, false);
    SetMediaItemInfo_Value(item, "I_GROUPID", 0);
    UpdateItemInProject(item);
    return item;
}

// 写入 MIDI 源前排除文件、共享池与多次循环的可见片段。
inline bool Independent(MediaItem* item) {
    auto take = GetActiveTake(item);
    if (!take || !TakeIsMIDI(take) || Locked(item)) return false;
    char file[1024]{};
    GetMediaSourceFileName(GetMediaItemTake_Source(take), file, sizeof(file));
    if (*file) return false;
    if (GetMediaItemInfo_Value(item, "B_LOOPSRC")) {
        bool qn = false;
        double length = GetMediaSourceLength(GetMediaItemTake_Source(take), &qn);
        double end = MIDI_GetPPQPosFromProjTime(take, Start(item) + Length(item));
        double span = MIDI_GetProjQNFromPPQPos(take, end) - MIDI_GetProjQNFromPPQPos(take, 0);
        if (!qn || span > length + 1e-5) return false;
    }
    auto data = Chunk(item);
    if (data.empty()) return false;
    auto at = data.find("POOLEDEVTS {");
    if (at == std::string::npos) return true;
    auto pool = data.substr(at, sizeof("POOLEDEVTS ") - 1 + 38);
    if (data.find("POOLEDEVTS {", at + 1) != std::string::npos) return false;
    for (int i = 0; i < CountMediaItems(nullptr); ++i) {
        auto other = GetMediaItem(nullptr, i);
        if (other == item) continue;
        for (int j = 0; j < CountTakes(other); ++j) {
            auto t = GetTake(other, j);
            if (!t || !TakeIsMIDI(t)) continue;
            auto chunk = Chunk(other);
            if (chunk.empty() || chunk.find(pool) != std::string::npos) return false;
            break;
        }
    }
    return true;
}

struct Note {
    int index, pitch, channel;
    double time;
};

inline std::vector<Note> Notes(MediaItem* item) {
    auto take = GetActiveTake(item);
    auto protect = PhraseContext::ProtectedNotes(GetMediaItem_Track(item));
    int count = 0, controls = 0, texts = 0;
    MIDI_CountEvts(take, &count, &controls, &texts);
    std::vector<Note> result;
    for (int i = 0; i < count; ++i) {
        double ppq = 0, end = 0;
        bool selected = false, muted = false;
        int velocity = 0;
        int pitch = 0, channel = 0;
        if (!MIDI_GetNote(take, i, &selected, &muted, &ppq, &end, &channel, &pitch, &velocity) ||
            protect.test(pitch)) continue;
        double time = MIDI_GetProjTimeFromPPQPos(take, ppq);
        if (time >= Start(item) - epsilon && time < Start(item) + Length(item) - epsilon)
            result.push_back({i, pitch, channel, time});
    }
    return result;
}

using PitchPlan = std::vector<std::pair<int, int>>;
inline bool WritePitches(MediaItem* item, const PitchPlan& plan) {
    auto take = GetActiveTake(item);
    const bool defer = true;
    bool ok = true;
    for (auto [index, pitch] : plan)
        if (!MIDI_SetNote(take, index, nullptr, nullptr, nullptr, nullptr, nullptr, &pitch, nullptr, &defer)) {
            ok = false;
            break;
        }
    MIDI_Sort(take);
    UpdateItemInProject(item);
    UpdateArrange();
    return ok;
}

struct Point {
    double time, value;
    int shape;
    double tension;
    bool selected;
};
inline std::vector<Point> Points(TrackEnvelope* env, double a, double b) {
    std::vector<Point> points;
    for (int i = 0; i < CountEnvelopePoints(env); ++i) {
        Point p{};
        if (!GetEnvelopePoint(env, i, &p.time, &p.value, &p.shape, &p.tension, &p.selected)) continue;
        if (p.time >= b - epsilon) break;
        if (p.time >= a - epsilon) points.push_back(p);
    }
    return points;
}
inline bool Insert(TrackEnvelope* env, Point point) {
    bool defer = true;
    return InsertEnvelopePoint(env, point.time, point.value, point.shape, point.tension, point.selected, &defer);
}
}
