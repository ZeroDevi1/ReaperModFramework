#include "rmf/mod_api.h"

#include <atomic>
#include <commctrl.h>
#include <cwctype>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_set>

namespace rmf::mods {
namespace {

constexpr UINT_PTR kMainMenuIconSubclassId = 0x524D4D49u; // 'RMMI'
constexpr UINT_PTR kMidiMenuIconSubclassId = 0x524D4D4Au; // 'RMMJ'

std::atomic<bool> g_enabled{true};
std::mutex g_hwndMutex;
HWND g_mainHwnd = nullptr;
std::unordered_set<HWND> g_midiHwnds;

bool IsIconLikeCodeUnit(wchar_t ch) noexcept {
    // UTF-16 surrogate pair (covers all SMP emojis U+1F000..U+1FAFF)
    if (ch >= 0xD800 && ch <= 0xDBFF) return true;
    // BMP symbol/dingbat/arrow/misc blocks (excludes ASCII, general punctuation, and CJK)
    if (ch >= 0x2190 && ch <= 0x2BFF) return true;
    // Emoji-style letterlike/punctuation symbols outside 0x2190..0x2BFF (e.g. ℹ️ U+2139, ™️ U+2122)
    switch (ch) {
        case 0x00A9:
        case 0x00AE:
        case 0x203C:
        case 0x2049:
        case 0x2122:
        case 0x2139:
        case 0x3030:
        case 0x303D:
        case 0x3297:
        case 0x3299:
            return true;
        default:
            return false;
    }
}

bool HasLeadingIcon(const std::wstring& text) noexcept {
    if (text.empty()) return false;
    if (!IsIconLikeCodeUnit(text[0])) return false;
    const size_t limit = (text.size() < 8) ? text.size() : 8;
    for (size_t i = 1; i < limit; ++i) {
        if (text[i] == L' ') return true;
    }
    return false;
}

bool ShouldSkipItem(const std::wstring& raw) noexcept {
    if (raw.size() <= 1) return true;
    const wchar_t first = raw.front();
    if (first == L'<' || first == L'[' || first == L'(' || first == L'\uFF08' || first == L'-') {
        return true;
    }
    const size_t tabPos = raw.find(L'\t');
    std::wstring_view core = (tabPos == std::wstring::npos)
                                 ? std::wstring_view(raw)
                                 : std::wstring_view(raw).substr(0, tabPos);
    while (!core.empty() && std::iswspace(core.back())) core.remove_suffix(1);
    if (core.size() <= 1) return true;
    const wchar_t last = core.back();
    if (last == L':' || last == L'\uFF1A') return true; // Section header ending with ':'

    // Skip numbered recent-project / raw media file paths (e.g. "1 C:\...\song.rpp")
    if (core.size() >= 4 && std::iswdigit(core[0])) {
        if (core.find(L":\\") != std::wstring_view::npos || core.find(L":/") != std::wstring_view::npos) {
            return true;
        }
    }
    auto endsWithCI = [&](const wchar_t* suf) -> bool {
        const std::wstring_view sv(suf);
        if (core.size() < sv.size()) return false;
        const size_t off = core.size() - sv.size();
        for (size_t i = 0; i < sv.size(); ++i) {
            if (std::towlower(core[off + i]) != std::towlower(sv[i])) return false;
        }
        return true;
    };
    if (endsWithCI(L".rpp") || endsWithCI(L".rpp-bak") || endsWithCI(L".wav") ||
        endsWithCI(L".mp3") || endsWithCI(L".flac") || endsWithCI(L".ogg")) {
        return true;
    }
    return false;
}

std::wstring ToLowerWithoutShortcut(const std::wstring& raw) {
    const size_t tabPos = raw.find(L'\t');
    const size_t len = (tabPos == std::wstring::npos) ? raw.size() : tabPos;
    std::wstring out;
    out.reserve(len);
    for (size_t i = 0; i < len; ++i) {
        const wchar_t ch = raw[i];
        if (ch == L'&') continue;
        out.push_back(static_cast<wchar_t>(std::towlower(ch)));
    }
    return out;
}

const wchar_t* PickSemanticIcon(const std::wstring& raw, bool isSubmenu) noexcept {
    const std::wstring s = ToLowerWithoutShortcut(raw);
    auto has = [&](const wchar_t* kw) -> bool { return s.find(kw) != std::wstring::npos; };

    // Well-known REAPER extensions & brand entries
    if (has(L"reapack") || has(L"package") || has(L"repositor")) return L"\U0001F4E6"; // 📦
    if (has(L"reakeys") || has(L"chord") || has(L"scale") || has(L"midi")) return L"\U0001F3B9"; // 🎹
    if (has(L"reaweb") || has(L"web") || has(L"http") || has(L"cloud") || has(L"url")) return L"\U0001F310"; // 🌐
    if (has(L"reaim") || has(L"imgui")) return L"\U0001FA9F"; // 🪟
    if (has(L"reaconsole") || has(L"console") || has(L"控制台")) return L"\U0001F4BB"; // 💻
    if (has(L"reapermodframework") || has(L"rmf")) return L"\u2699\uFE0F"; // ⚙️

    // High-priority DAW actions
    if (has(L"startup") || has(L"启动") || has(L"render") || has(L"渲染") || has(L"freeze") || has(L"冻结")) return L"\U0001F680"; // 🚀
    if (has(L"lock") || has(L"锁定") || has(L"解锁")) return L"\U0001F512"; // 🔒
    if (has(L"color") || has(L"theme") || has(L"颜色") || has(L"着色") || has(L"主题")) return L"\U0001F3A8"; // 🎨
    if (has(L"snapshot") || has(L"快照") || has(L"screenshot")) return L"\U0001F4F7"; // 📷
    if (has(L"notation") || has(L"score") || has(L"clef") || has(L"staff") || has(L"乐谱") || has(L"谱表") || has(L"谱号")) return L"\U0001F3BC"; // 🎼
    if (has(L"zoom") || has(L"缩放") || has(L"放大") || has(L"缩小")) return L"\U0001F50D"; // 🔍
    if (has(L"transport") || has(L"走带")) return L"\u23EF\uFE0F"; // ⏯️
    if (has(L"performance") || has(L"性能") || has(L"cpu") || has(L"loudness") || has(L"meter") || has(L"peak") || has(L"响度") || has(L"音量表") || has(L"峰值")) return L"\U0001F4CA"; // 📊
    if (has(L"go to") || has(L"goto") || has(L"转到") || has(L"跳转")) return L"\U0001F9ED"; // 🧭
    if (has(L"fullscreen") || has(L"full screen") || has(L"全屏")) return L"\U0001F5A5\uFE0F"; // 🖥️
    if (has(L"cycle") || has(L"sync") || has(L"refresh") || has(L"update") || has(L"循环") || has(L"同步") || has(L"刷新") || has(L"更新")) return L"\U0001F504"; // 🔄
    if (has(L"cue bus") || has(L"send") || has(L"routing") || has(L"bus") || has(L"发送") || has(L"路由") || has(L"母线")) return L"\U0001F500"; // 🔀
    if (has(L"marker") || has(L"region") || has(L"标记") || has(L"区域") || has(L"区间")) return L"\U0001F6A9"; // 🚩
    if (has(L"note") || has(L"notes") || has(L"label") || has(L"备注") || has(L"标签")) return L"\U0001F4DD"; // 📝
    if (has(L"tempo") || has(L"time") || has(L"clock") || has(L"groove") || has(L"metronome") || has(L"速度") || has(L"时钟") || has(L"节拍")) return L"\u23F1\uFE0F"; // ⏱️
    if (has(L"envelope") || has(L"lfo") || has(L"automation") || has(L"包络") || has(L"自动化") || has(L"低频振荡器") || has(L"振荡")) return L"\U0001F4C8"; // 📈
    if (has(L"fx") || has(L"plugin") || has(L"vst") || has(L"effect") || has(L"效果") || has(L"插件")) return L"\U0001F50C"; // 🔌
    if (has(L"browse") || has(L"search") || has(L"find") || has(L"filter") || has(L"浏览") || has(L"搜索") || has(L"查找") || has(L"筛选")) return L"\U0001F50D"; // 🔍
    if (has(L"import") || has(L"open") || has(L"load") || has(L"导入") || has(L"打开") || has(L"加载")) return L"\U0001F4C2"; // 📂
    if (has(L"export") || has(L"导出")) return L"\U0001F4E4"; // 📤
    if (has(L"save") || has(L"保存")) return L"\U0001F4BE"; // 💾
    if (has(L"folder") || has(L"resource") || has(L"directory") || has(L"path") || has(L"文件夹") || has(L"目录")) return L"\U0001F4C1"; // 📁
    if (has(L"manage") || has(L"manager") || has(L"project") || has(L"工程") || has(L"管理")) return L"\U0001F4CB"; // 📋
    if (has(L"track") || has(L"mixer") || has(L"volume") || has(L"pan") || has(L"轨道") || has(L"混音") || has(L"调音")) return L"\U0001F39A\uFE0F"; // 🎚️
    if (has(L"live") || has(L"config") || has(L"option") || has(L"setting") || has(L"pref") || has(L"设置") || has(L"配置") || has(L"选项")) return L"\u2699\uFE0F"; // ⚙️
    if (has(L"about") || has(L"help") || has(L"info") || has(L"check") || has(L"propert") || has(L"关于") || has(L"帮助") || has(L"属性")) return L"\u2139\uFE0F"; // ℹ️
    if (has(L"layout") || has(L"window") || has(L"screen") || has(L"view") || has(L"布局") || has(L"窗口") || has(L"视图")) return L"\U0001FA9F"; // 🪟
    if (has(L"delete") || has(L"remove") || has(L"clear") || has(L"删除") || has(L"移除") || has(L"清除")) return L"\U0001F9F9"; // 🧹
    if (has(L"custom") || has(L"edit") || has(L"自定义") || has(L"编辑")) return L"\u270F\uFE0F"; // ✏️
    if (has(L"script") || has(L"脚本")) return L"\U0001F9E9"; // 🧩
    if (has(L"sws") || has(L"s&m") || has(L"fng") || has(L"nf") || has(L"br") || has(L"wol")) return L"\U0001F9F0"; // 🧰

    return isSubmenu ? L"\U0001F9F0" : L"\U0001F9E9"; // 🧰 / 🧩
}

void PolishPopupMenuIcons(HMENU hMenu) {
    if (!hMenu || !g_enabled.load(std::memory_order_acquire)) return;
    const int count = GetMenuItemCount(hMenu);
    if (count <= 0 || count > 512) return;

    for (int i = 0; i < count; ++i) {
        MENUITEMINFOW mii{};
        mii.cbSize = sizeof(mii);
        mii.fMask = MIIM_FTYPE | MIIM_STRING | MIIM_SUBMENU;
        mii.dwTypeData = nullptr;
        if (!GetMenuItemInfoW(hMenu, static_cast<UINT>(i), TRUE, &mii)) continue;
        if ((mii.fType & (MFT_SEPARATOR | MFT_OWNERDRAW | MFT_BITMAP)) != 0) continue;
        if (mii.cch == 0 || mii.cch > 512) continue;

        std::wstring text(static_cast<size_t>(mii.cch) + 1, L'\0');
        mii.dwTypeData = text.data();
        mii.cch = static_cast<UINT>(text.size());
        if (!GetMenuItemInfoW(hMenu, static_cast<UINT>(i), TRUE, &mii)) continue;
        text.resize(mii.cch);

        if (HasLeadingIcon(text) || ShouldSkipItem(text)) continue;

        const wchar_t* icon = PickSemanticIcon(text, mii.hSubMenu != nullptr);
        std::wstring updated;
        updated.reserve(text.size() + 6);
        updated.append(icon);
        updated.append(L"  ");
        updated.append(text);

        MENUITEMINFOW setMii{};
        setMii.cbSize = sizeof(setMii);
        setMii.fMask = MIIM_STRING;
        setMii.dwTypeData = updated.data();
        SetMenuItemInfoW(hMenu, static_cast<UINT>(i), TRUE, &setMii);
    }
}

LRESULT CALLBACK MenuIconSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR uIdSubclass,
    DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NCDESTROY) {
        {
            std::lock_guard<std::mutex> lock(g_hwndMutex);
            if (uIdSubclass == kMainMenuIconSubclassId && g_mainHwnd == hwnd) {
                g_mainHwnd = nullptr;
            } else if (uIdSubclass == kMidiMenuIconSubclassId) {
                g_midiHwnds.erase(hwnd);
            }
        }
        RemoveWindowSubclass(hwnd, MenuIconSubclassProc, uIdSubclass);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (msg == WM_INITMENUPOPUP && HIWORD(lParam) == 0) {
        LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
        if (g_enabled.load(std::memory_order_acquire)) {
            PolishPopupMenuIcons(reinterpret_cast<HMENU>(wParam));
        }
        return res;
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void AttachMainWindow(HWND mainHwnd) {
    if (!mainHwnd || !IsWindow(mainHwnd)) return;
    std::lock_guard<std::mutex> lock(g_hwndMutex);
    if (g_mainHwnd == mainHwnd) return;
    if (SetWindowSubclass(mainHwnd, MenuIconSubclassProc, kMainMenuIconSubclassId, 0)) {
        g_mainHwnd = mainHwnd;
    }
}

void AttachMidiEditorIfNeeded(HWND edHwnd) {
    if (!edHwnd || !IsWindow(edHwnd)) return;
    std::lock_guard<std::mutex> lock(g_hwndMutex);
    if (g_midiHwnds.find(edHwnd) != g_midiHwnds.end()) return;
    if (SetWindowSubclass(edHwnd, MenuIconSubclassProc, kMidiMenuIconSubclassId, 0)) {
        g_midiHwnds.insert(edHwnd);
    }
}

class MenuIconPolishMod final : public IMod {
public:
    const char* Id() const noexcept override { return "menu-icon-polish"; }
    const char* DisplayName() const noexcept override { return "菜单图标补全"; }
    ModDomain Domain() const noexcept override { return ModDomain::NativeUi; }
    int Priority() const noexcept override { return 15; }

    ModActivationResult Activate(const ModContext& ctx) override {
        ModActivationResult res;
        g_enabled.store(StateStore::GetBool("mod_menu_icon_polish_enabled", true), std::memory_order_release);

        int actions = 0;
        if (CommandRegistry::Register(
                ModDomain::NativeUi,
                "RMF_MENU_ICON_POLISH_TOGGLE",
                "RMF：补全动态菜单图标",
                []() {
                    const bool next = !StateStore::GetBool("mod_menu_icon_polish_enabled", true);
                    StateStore::SetBool("mod_menu_icon_polish_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🎨  补全动态菜单图标",
                "🎨  菜单图标",
                0,
                []() -> int { return g_enabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        AttachMainWindow(ctx.mainHwnd ? ctx.mainHwnd : ReaperBridge::MainHwnd());
        AttachMidiEditorIfNeeded(MidiEditorContext::Snapshot().editorHwnd);

        midiEvtToken_ = EventBus::Subscribe("midi_editor.changed", [](const EventPayload&) {
            ReaperBridge::PostUiTask([]() {
                AttachMainWindow(ReaperBridge::MainHwnd());
                AttachMidiEditorIfNeeded(MidiEditorContext::Snapshot().editorHwnd);
            });
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "菜单图标补全",
            "",
            []() {
                const bool next = !StateStore::GetBool("mod_menu_icon_polish_enabled", true);
                StateStore::SetBool("mod_menu_icon_polish_enabled", next, true);
                StateStore::NotifyListeners();
            },
            "切换开关",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native WM_INITMENUPOPUP dynamic menu icon completion active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_enabled.store(state.GetBool("mod_menu_icon_polish_enabled", true), std::memory_order_release);
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (midiEvtToken_) {
            EventBus::Unsubscribe(midiEvtToken_);
            midiEvtToken_ = 0;
        }
        std::lock_guard<std::mutex> lock(g_hwndMutex);
        if (g_mainHwnd && IsWindow(g_mainHwnd)) {
            RemoveWindowSubclass(g_mainHwnd, MenuIconSubclassProc, kMainMenuIconSubclassId);
        }
        g_mainHwnd = nullptr;
        for (HWND h : g_midiHwnds) {
            if (h && IsWindow(h)) {
                RemoveWindowSubclass(h, MenuIconSubclassProc, kMidiMenuIconSubclassId);
            }
        }
        g_midiHwnds.clear();
    }

private:
    EventBus::Token midiEvtToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MenuIconPolishMod)
