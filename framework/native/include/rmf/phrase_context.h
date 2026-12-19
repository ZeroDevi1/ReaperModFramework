#pragma once
#include "reaper_bridge.h"
#include <bitset>

namespace rmf::PhraseContext {
// 仅由主线程命令按需解析，禁止跨工程缓存宿主指针。
using Switches = std::bitset<128>;
inline Switches (*keyswitches)(MediaTrack*) = nullptr;
inline TrackEnvelope* (*expression)(MediaTrack*, int) = nullptr;
inline Switches ProtectedNotes(MediaTrack* track) {
    return keyswitches ? keyswitches(track) : Switches{};
}
}
