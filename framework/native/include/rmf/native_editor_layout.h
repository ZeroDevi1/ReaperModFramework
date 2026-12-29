#pragma once
#include <windows.h>

namespace rmf::NativeEditorLayout {
// 执行顺序：Inspector (左侧检查器占位) -> TrackList (原生轨道列表左置) -> Toolbar (顶栏居中)
enum class Slot { Inspector = 0, TrackList = 1, Toolbar = 2 };
using Adjustment = void (*)(HWND);

bool Attach(HWND editor, Slot slot, Adjustment adjust);
void Detach(HWND editor, Slot slot);
void Apply(HWND editor);
void Restore(HWND editor);

// 跨 Mod 左侧保留宽度与托管子窗口协同（防止 Inspector 与 TrackList 布局冲突）
void SetReservedLeftWidth(HWND editor, int widthPx) noexcept;
int GetReservedLeftWidth(HWND editor) noexcept;
void RegisterManagedChild(HWND editor, HWND child) noexcept;
void UnregisterManagedChild(HWND editor, HWND child) noexcept;
bool IsManagedChild(HWND editor, HWND child) noexcept;
} // namespace rmf::NativeEditorLayout
