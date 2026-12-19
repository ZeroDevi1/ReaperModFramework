#pragma once
#include <windows.h>

namespace rmf::NativeEditorLayout {
enum class Slot { TrackList, Toolbar };
using Adjustment = void (*)(HWND);
bool Attach(HWND editor, Slot slot, Adjustment adjust);
void Detach(HWND editor, Slot slot);
void Apply(HWND editor);
void Restore(HWND editor);
}
