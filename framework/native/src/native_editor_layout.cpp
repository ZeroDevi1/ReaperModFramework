#include "rmf/native_editor_layout.h"

#include <algorithm>
#include <commctrl.h>
#include <map>
#include <memory>
#include <set>

namespace rmf::NativeEditorLayout {
namespace {
struct Layout {
    std::map<Slot, Adjustment> adjustments;
    std::set<HWND> managedChildren;
    int reservedLeftWidth = 0;
    bool applying = false;
};
std::map<HWND, std::shared_ptr<Layout>> layouts;
constexpr UINT_PTR subclass = 0x524D464C;

LRESULT CALLBACK OnFrame(HWND editor, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_NCDESTROY) {
        layouts.erase(editor);
        RemoveWindowSubclass(editor, OnFrame, subclass);
    }
    auto result = DefSubclassProc(editor, msg, wp, lp);
    if ((msg == WM_SIZE && wp != SIZE_MINIMIZED) || msg == WM_DPICHANGED) Apply(editor);
    return result;
}
} // namespace

bool Attach(HWND editor, Slot slot, Adjustment adjust) {
    if (!IsWindow(editor) || !SetWindowSubclass(editor, OnFrame, subclass, 0)) return false;
    auto& layout = layouts[editor];
    if (!layout) layout = std::make_shared<Layout>();
    layout->adjustments[slot] = adjust;
    return true;
}

void Apply(HWND editor) {
    auto it = layouts.find(editor);
    if (it == layouts.end() || it->second->applying) return;
    auto state = it->second;
    state->applying = true;
    auto callbacks = state->adjustments;
    for (auto [slot, adjust] : callbacks) {
        if (IsWindow(editor) && state->adjustments.contains(slot)) adjust(editor);
    }
    state->applying = false;
}

void Restore(HWND editor) {
    RECT r{};
    if (GetClientRect(editor, &r) && !IsIconic(editor)) {
        SendMessageW(editor, WM_SIZE, IsZoomed(editor) ? SIZE_MAXIMIZED : SIZE_RESTORED, MAKELPARAM(r.right, r.bottom));
    }
}

void Detach(HWND editor, Slot slot) {
    auto it = layouts.find(editor);
    if (it == layouts.end()) return;
    it->second->adjustments.erase(slot);
    if (slot == Slot::Inspector) {
        it->second->reservedLeftWidth = 0;
    }
    if (it->second->adjustments.empty()) {
        layouts.erase(it);
        RemoveWindowSubclass(editor, OnFrame, subclass);
    }
    Restore(editor);
}

void SetReservedLeftWidth(HWND editor, int widthPx) noexcept {
    if (!editor) return;
    auto it = layouts.find(editor);
    if (it == layouts.end()) return;
    it->second->reservedLeftWidth = (std::max)(0, widthPx);
}

int GetReservedLeftWidth(HWND editor) noexcept {
    if (!editor) return 0;
    auto it = layouts.find(editor);
    return (it == layouts.end()) ? 0 : it->second->reservedLeftWidth;
}

void RegisterManagedChild(HWND editor, HWND child) noexcept {
    if (!editor || !child) return;
    auto& layout = layouts[editor];
    if (!layout) layout = std::make_shared<Layout>();
    layout->managedChildren.insert(child);
}

void UnregisterManagedChild(HWND editor, HWND child) noexcept {
    if (!editor || !child) return;
    auto it = layouts.find(editor);
    if (it == layouts.end()) return;
    it->second->managedChildren.erase(child);
}

bool IsManagedChild(HWND editor, HWND child) noexcept {
    if (!editor || !child) return false;
    auto it = layouts.find(editor);
    if (it == layouts.end()) return false;
    return it->second->managedChildren.contains(child);
}
} // namespace rmf::NativeEditorLayout
