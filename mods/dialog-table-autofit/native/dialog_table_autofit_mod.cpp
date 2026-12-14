#include "rmf/mod_api.h"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace rmf::mods {
namespace {

constexpr UINT_PTR kListViewSubclassId = 0x524D4601;

struct PendingFitTask {
    HWND dialogHwnd = nullptr;
    ULONGLONG dueTick = 0;
    int pass = 0;
    bool forceAutoFit = false;
};

struct SubclassedListInfo {
    HWND dialogHwnd = nullptr;
    std::string storageKey;
};

std::atomic<bool> g_modEnabled{true};
std::atomic<bool> g_autoWidenDialog{true};
std::atomic<int> g_minColPx{36};
std::atomic<int> g_maxColPx{440};

std::mutex g_dtaMutex;
std::deque<PendingFitTask> g_pendingTasks;
std::unordered_map<HWND, SubclassedListInfo> g_subclassedLists;
std::unordered_set<HWND> g_fittedDialogs;
std::unordered_map<HWND, int> g_widenedDialogWidth;

double GetDpiScaleForWindow(HWND hwnd) {
    UINT dpi = 96;
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
        auto fn = reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(user32, "GetDpiForWindow"));
        if (fn && hwnd) {
            UINT d = fn(hwnd);
            if (d >= 72 && d <= 480) dpi = d;
        }
    }
    return static_cast<double>(dpi) / 96.0;
}

std::string NormalizeDialogTitle(const std::wstring& rawTitle, const std::wstring& clsName) {
    std::string utf8 = ReaperBridge::WideToUtf8(rawTitle);
    auto cutAt = [&](const char* marker) {
        size_t pos = utf8.find(marker);
        if (pos != std::string::npos && pos >= 3) {
            utf8.resize(pos);
        }
    };
    cutAt(" - ");
    cutAt(" [");
    cutAt(" (");

    std::string key;
    key.reserve(utf8.size() + 24);
    for (unsigned char c : utf8) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            key.push_back(static_cast<char>(c));
        } else if (c >= 0x80) {
            char hex[4];
            std::snprintf(hex, sizeof(hex), "%02x", c);
            key += hex;
        } else if (c == ' ' || c == '/' || c == ':') {
            if (!key.empty() && key.back() != '_') key.push_back('_');
        }
    }
    if (key.empty()) {
        key = ReaperBridge::WideToUtf8(clsName);
    }
    if (key.size() > 64) {
        key.resize(64);
    }
    return key;
}

std::string MakeListStorageKey(HWND dialogHwnd, HWND listHwnd) {
    const std::wstring title = ReaperBridge::GetWindowTextWStr(dialogHwnd);
    const std::wstring cls = ReaperBridge::GetWindowClassWStr(dialogHwnd);
    const int ctrlId = GetDlgCtrlID(listHwnd);
    return "dta_cols." + NormalizeDialogTitle(title, cls) + ".id" + std::to_string(ctrlId);
}

std::vector<int> ParseSavedWidths(const std::string& raw) {
    std::vector<int> widths;
    if (raw.empty()) return widths;
    std::istringstream iss(raw);
    std::string tok;
    while (std::getline(iss, tok, ',')) {
        try {
            int w = std::stoi(tok);
            if (w >= 16 && w <= 2400) {
                widths.push_back(w);
            }
        } catch (...) {
        }
    }
    return widths;
}

std::string FormatWidths(const std::vector<int>& widths) {
    std::ostringstream oss;
    for (size_t i = 0; i < widths.size(); ++i) {
        if (i > 0) oss << ',';
        oss << widths[i];
    }
    return oss.str();
}

void SaveCurrentColumnWidths(HWND listHwnd, const std::string& storageKey) {
    if (!listHwnd || !IsWindow(listHwnd) || storageKey.empty()) return;
    HWND hdr = ListView_GetHeader(listHwnd);
    if (!hdr) return;
    const int colCount = Header_GetItemCount(hdr);
    if (colCount <= 0 || colCount > 64) return;

    std::vector<int> widths;
    widths.reserve(static_cast<size_t>(colCount));
    for (int i = 0; i < colCount; ++i) {
        int w = ListView_GetColumnWidth(listHwnd, i);
        widths.push_back(std::clamp(w, 16, 2400));
    }
    StateStore::SetString(storageKey, FormatWidths(widths), true);
    Diagnostics::LogFormat("[DialogTableAutoFit] Saved %d col widths -> %s", colCount, storageKey.c_str());
}

LRESULT CALLBACK ListViewSubclassProc(
    HWND hwnd,
    UINT msg,
    WPARAM wParam,
    LPARAM lParam,
    UINT_PTR uIdSubclass,
    DWORD_PTR /*dwRefData*/) {
    if (msg == WM_NOTIFY && g_modEnabled.load(std::memory_order_acquire)) {
        const auto* nm = reinterpret_cast<const NMHDR*>(lParam);
        if (nm && (nm->code == HDN_ENDTRACKW || nm->code == HDN_ENDTRACKA)) {
            std::string key;
            {
                std::lock_guard<std::mutex> lock(g_dtaMutex);
                auto it = g_subclassedLists.find(hwnd);
                if (it != g_subclassedLists.end()) {
                    key = it->second.storageKey;
                }
            }
            if (!key.empty()) {
                ReaperBridge::PostUiTask([hwnd, key]() {
                    SaveCurrentColumnWidths(hwnd, key);
                });
            }
        }
    } else if (msg == WM_NCDESTROY) {
        {
            std::lock_guard<std::mutex> lock(g_dtaMutex);
            g_subclassedLists.erase(hwnd);
        }
        RemoveWindowSubclass(hwnd, ListViewSubclassProc, uIdSubclass);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void EnsureListViewSubclassed(HWND dialogHwnd, HWND listHwnd, const std::string& storageKey) {
    std::lock_guard<std::mutex> lock(g_dtaMutex);
    auto it = g_subclassedLists.find(listHwnd);
    if (it != g_subclassedLists.end()) {
        it->second.storageKey = storageKey;
        return;
    }
    if (SetWindowSubclass(listHwnd, ListViewSubclassProc, kListViewSubclassId, 0)) {
        g_subclassedLists[listHwnd] = SubclassedListInfo{dialogHwnd, storageKey};
    }
}

int MeasureTextPx(HDC hdc, const wchar_t* text) {
    if (!text || !text[0]) return 0;
    RECT rc = {0, 0, 0, 0};
    DrawTextW(hdc, text, -1, &rc, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
    return rc.right - rc.left;
}

bool IsLikelyPrimaryNameHeader(const std::wstring& h) {
    return h.find(L"名称") != std::wstring::npos ||
           h.find(L"描述") != std::wstring::npos ||
           h.find(L"名称") != std::wstring::npos ||
           _wcsicmp(h.c_str(), L"Name") == 0 ||
           _wcsicmp(h.c_str(), L"Description") == 0 ||
           _wcsicmp(h.c_str(), L"Action") == 0;
}

int AutoFitListView(HWND dialogHwnd, HWND listHwnd, bool forceAutoFit) {
    if (!listHwnd || !IsWindow(listHwnd)) return 0;
    const LONG_PTR style = GetWindowLongPtrW(listHwnd, GWL_STYLE);
    if ((style & LVS_TYPEMASK) != LVS_REPORT) {
        return 0;
    }

    HWND hdr = ListView_GetHeader(listHwnd);
    if (!hdr || !IsWindow(hdr)) return 0;
    const int colCount = Header_GetItemCount(hdr);
    if (colCount <= 0 || colCount > 64) return 0;

    const std::string storageKey = MakeListStorageKey(dialogHwnd, listHwnd);
    EnsureListViewSubclassed(dialogHwnd, listHwnd, storageKey);

    // 优先应用用户手工拉宽并保存过的列宽
    if (!forceAutoFit) {
        const auto saved = ParseSavedWidths(StateStore::GetString(storageKey));
        if (static_cast<int>(saved.size()) == colCount) {
            int total = 0;
            SendMessageW(listHwnd, WM_SETREDRAW, FALSE, 0);
            for (int i = 0; i < colCount; ++i) {
                ListView_SetColumnWidth(listHwnd, i, saved[static_cast<size_t>(i)]);
                total += saved[static_cast<size_t>(i)];
            }
            SendMessageW(listHwnd, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(listHwnd, nullptr, FALSE);
            return total;
        }
    }

    const double dpi = GetDpiScaleForWindow(listHwnd);
    const int absMinW = static_cast<int>(g_minColPx.load(std::memory_order_acquire) * dpi);
    const int maxW = static_cast<int>(g_maxColPx.load(std::memory_order_acquire) * dpi);
    // 给表头留足左右边距 + 排序箭头空间，彻底避免中文表头被截断成 "分..."
    const int headerPad = static_cast<int>(28.0 * dpi);
    const int cellPad = static_cast<int>(20.0 * dpi);

    HDC hdc = GetDC(listHwnd);
    if (!hdc) return 0;

    HFONT lvFont = reinterpret_cast<HFONT>(SendMessageW(listHwnd, WM_GETFONT, 0, 0));
    HFONT hdrFont = reinterpret_cast<HFONT>(SendMessageW(hdr, WM_GETFONT, 0, 0));
    HFONT fallbackFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    if (!lvFont) lvFont = fallbackFont;
    if (!hdrFont) hdrFont = lvFont;
    HGDIOBJ oldFont = SelectObject(hdc, hdrFont);

    const int itemCount = ListView_GetItemCount(listHwnd);
    const int sampleRows = (std::min)(itemCount, 160);

    std::vector<int> computed(static_cast<size_t>(colCount), absMinW);
    wchar_t hdrBuf[256] = {};
    wchar_t cellBuf[512] = {};

    // 先保存原列宽，避免隐藏列（宽度=0）被错误展开
    std::vector<int> origWidths(static_cast<size_t>(colCount), 0);
    for (int col = 0; col < colCount; ++col) {
        origWidths[static_cast<size_t>(col)] = ListView_GetColumnWidth(listHwnd, col);
    }

    SendMessageW(listHwnd, WM_SETREDRAW, FALSE, 0);

    for (int col = 0; col < colCount; ++col) {
        // 尊重用户或 REAPER 隐藏的 0 宽列
        if (origWidths[static_cast<size_t>(col)] == 0) {
            computed[static_cast<size_t>(col)] = 0;
            continue;
        }

        // 1. 独立缓冲测量表头文本宽度，同时采样 Windows 原生 LVSCW_AUTOSIZE_USEHEADER 结果取较大值
        SelectObject(hdc, hdrFont);
        HDITEMW hdi = {};
        hdi.mask = HDI_TEXT | HDI_FORMAT;
        hdi.pszText = hdrBuf;
        hdi.cchTextMax = static_cast<int>(std::size(hdrBuf));
        hdrBuf[0] = L'\0';
        const bool gotHdr = (Header_GetItem(hdr, col, &hdi) != FALSE);
        const std::wstring headerStr = gotHdr ? std::wstring(hdrBuf) : std::wstring{};

        int headerW = 0;
        if (!headerStr.empty()) {
            // 排序箭头列多留 14px，确保不挤占文字
            const bool hasSortArrow = (hdi.fmt & (HDF_SORTUP | HDF_SORTDOWN)) != 0;
            headerW = MeasureTextPx(hdc, headerStr.c_str()) + headerPad + (hasSortArrow ? static_cast<int>(14.0 * dpi) : 0);
        }

        // 用 Windows 原生表头自适应做双保险（但避免在超大列表上对全量行做 AUTOSIZE）
        ListView_SetColumnWidth(listHwnd, col, LVSCW_AUTOSIZE_USEHEADER);
        const int nativeHdrW = ListView_GetColumnWidth(listHwnd, col);
        if (!headerStr.empty()) {
            // nativeHdrW 在空表或含表头时往往更贴近当前主题字体
            headerW = (std::max)(headerW, nativeHdrW + static_cast<int>(6.0 * dpi));
        } else {
            // 无标题图标/颜色列（如 Track Manager 最左侧颜色块列）保持紧凑
            headerW = (std::max)(origWidths[static_cast<size_t>(col)], static_cast<int>(28.0 * dpi));
        }

        // 2. 独立缓冲采样前 160 行单元格宽度（绝不覆盖 headerStr！）
        SelectObject(hdc, lvFont);
        int cellW = 0;
        for (int row = 0; row < sampleRows; ++row) {
            LVITEMW lvi = {};
            lvi.iSubItem = col;
            lvi.pszText = cellBuf;
            lvi.cchTextMax = static_cast<int>(std::size(cellBuf));
            cellBuf[0] = L'\0';
            const LRESULT len = SendMessageW(listHwnd, LVM_GETITEMTEXTW,
                                             static_cast<WPARAM>(row),
                                             reinterpret_cast<LPARAM>(&lvi));
            if (len > 0 && cellBuf[0] != L'\0') {
                int w = MeasureTextPx(hdc, cellBuf) + cellPad;
                if (col == 0) {
                    if ((ListView_GetExtendedListViewStyle(listHwnd) & LVS_EX_CHECKBOXES) != 0 ||
                        ListView_GetImageList(listHwnd, LVSIL_SMALL) != nullptr) {
                        w += static_cast<int>(22.0 * dpi);
                    }
                }
                if (w > cellW) cellW = w;
            }
        }

        int bestW = (std::max)(headerW, cellW);
        if (!headerStr.empty()) {
            bestW = (std::max)(bestW, absMinW);
        }
        // 主名称/描述列即使当前工程轨道未命名，也保留足够宽的可读输入空间
        if (IsLikelyPrimaryNameHeader(headerStr)) {
            bestW = (std::max)(bestW, static_cast<int>(136.0 * dpi));
        }

        computed[static_cast<size_t>(col)] = std::clamp(bestW, static_cast<int>(26.0 * dpi), maxW);
    }

    if (oldFont) SelectObject(hdc, oldFont);
    ReleaseDC(listHwnd, hdc);

    // 若总列宽略小于 ListView 客户区，把多余空间补给主名称列（或最宽文本列）
    RECT lvRc = {};
    GetClientRect(listHwnd, &lvRc);
    const int availW = (lvRc.right - lvRc.left) - GetSystemMetrics(SM_CXVSCROLL) - 4;
    int totalW = 0;
    size_t primaryCol = 0;
    int primaryMax = -1;
    for (size_t i = 0; i < computed.size(); ++i) {
        totalW += computed[i];
        if (computed[i] > primaryMax) {
            primaryMax = computed[i];
            primaryCol = i;
        }
    }
    if (availW > totalW && (availW - totalW) <= static_cast<int>(300.0 * dpi) && computed[primaryCol] > 0) {
        computed[primaryCol] += (availW - totalW);
        totalW = availW;
    }

    for (int col = 0; col < colCount; ++col) {
        if (origWidths[static_cast<size_t>(col)] == 0) continue;
        ListView_SetColumnWidth(listHwnd, col, computed[static_cast<size_t>(col)]);
    }
    SendMessageW(listHwnd, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(listHwnd, nullptr, FALSE);
    InvalidateRect(hdr, nullptr, FALSE);
    return totalW;
}

struct EnumListCtx {
    HWND dialogHwnd = nullptr;
    bool forceAutoFit = false;
    int listCount = 0;
    int maxNeededWidth = 0;
};

BOOL CALLBACK EnumListViewProc(HWND child, LPARAM lParam) {
    auto* ctx = reinterpret_cast<EnumListCtx*>(lParam);
    if (!IsWindowVisible(child)) return TRUE;
    wchar_t cls[64] = {};
    if (GetClassNameW(child, cls, static_cast<int>(std::size(cls))) > 0 &&
        _wcsicmp(cls, L"SysListView32") == 0) {
        const int needed = AutoFitListView(ctx->dialogHwnd, child, ctx->forceAutoFit);
        if (needed > 0) {
            ++ctx->listCount;
            if (needed > ctx->maxNeededWidth) {
                ctx->maxNeededWidth = needed;
            }
        }
    }
    return TRUE;
}

void MaybeWidenDialog(HWND dialogHwnd, int neededListWidth) {
    if (!g_autoWidenDialog.load(std::memory_order_acquire)) return;
    if (!dialogHwnd || !IsWindow(dialogHwnd) || neededListWidth <= 0) return;

    if (dialogHwnd == ReaperBridge::MainHwnd()) return;
    if ((GetWindowLongPtrW(dialogHwnd, GWL_STYLE) & WS_CHILD) != 0) return;
    if (IsZoomed(dialogHwnd)) return;

    const LONG_PTR style = GetWindowLongPtrW(dialogHwnd, GWL_STYLE);
    if ((style & WS_THICKFRAME) == 0) return;

    RECT wndRc = {};
    GetWindowRect(dialogHwnd, &wndRc);
    const int curW = wndRc.right - wndRc.left;
    const int curH = wndRc.bottom - wndRc.top;

    HMONITOR mon = MonitorFromWindow(dialogHwnd, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi = {};
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(mon, &mi)) return;

    const int workW = mi.rcWork.right - mi.rcWork.left;
    const int maxAllowedW = static_cast<int>(workW * 0.86);
    const int targetW = (std::min)(maxAllowedW, neededListWidth + 64);

    {
        std::lock_guard<std::mutex> lock(g_dtaMutex);
        auto it = g_widenedDialogWidth.find(dialogHwnd);
        if (it != g_widenedDialogWidth.end() && it->second >= targetW) {
            return;
        }
    }

    if (targetW > curW + 24) {
        int newLeft = wndRc.left - (targetW - curW) / 2;
        if (newLeft < mi.rcWork.left + 12) newLeft = mi.rcWork.left + 12;
        if (newLeft + targetW > mi.rcWork.right - 12) newLeft = mi.rcWork.right - 12 - targetW;

        SetWindowPos(dialogHwnd, nullptr, newLeft, wndRc.top, targetW, curH,
                     SWP_NOZORDER | SWP_NOACTIVATE);
        std::lock_guard<std::mutex> lock(g_dtaMutex);
        g_widenedDialogWidth[dialogHwnd] = targetW;
    }
}

void ProcessDialogFit(HWND dialogHwnd, bool forceAutoFit) {
    if (!dialogHwnd || !IsWindow(dialogHwnd) || !IsWindowVisible(dialogHwnd)) return;
    if (dialogHwnd == ReaperBridge::MainHwnd()) return;

    EnumListCtx ctx;
    ctx.dialogHwnd = dialogHwnd;
    ctx.forceAutoFit = forceAutoFit;
    EnumChildWindows(dialogHwnd, EnumListViewProc, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.listCount > 0) {
        MaybeWidenDialog(dialogHwnd, ctx.maxNeededWidth);
        if (forceAutoFit) {
            EnumChildWindows(dialogHwnd, EnumListViewProc, reinterpret_cast<LPARAM>(&ctx));
        }
    }
}

void EnqueueDialogFit(HWND dialogHwnd, bool forceAutoFit) {
    if (!dialogHwnd || !IsWindow(dialogHwnd) || dialogHwnd == ReaperBridge::MainHwnd()) return;
    const ULONGLONG now = GetTickCount64();
    std::lock_guard<std::mutex> lock(g_dtaMutex);
    g_pendingTasks.push_back(PendingFitTask{dialogHwnd, now + 60, 0, forceAutoFit});
    if (!forceAutoFit) {
        g_pendingTasks.push_back(PendingFitTask{dialogHwnd, now + 260, 1, false});
    }
}

HWND FindTargetDialogForUserAction() {
    HWND fg = GetForegroundWindow();
    if (fg && fg != ReaperBridge::MainHwnd()) {
        DWORD pid = 0;
        GetWindowThreadProcessId(fg, &pid);
        if (pid == GetCurrentProcessId()) {
            return fg;
        }
    }
    return ReaperBridge::MainHwnd();
}

void ResetSavedWidthsForActiveDialog() {
    HWND target = FindTargetDialogForUserAction();
    if (!target) return;
    const std::string prefix = "dta_cols." +
                               NormalizeDialogTitle(ReaperBridge::GetWindowTextWStr(target),
                                                    ReaperBridge::GetWindowClassWStr(target)) +
                               ".";
    StateStore::RemovePrefix(prefix, true);
    ProcessDialogFit(target, true);
}

class DialogTableAutoFitMod final : public IMod {
public:
    const char* Id() const noexcept override { return "dialog-table-autofit"; }
    const char* DisplayName() const noexcept override { return "模态框表格列宽优化"; }
    int Priority() const noexcept override { return 10; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        int actions = 0;

        if (ReaperBridge::RegisterAction(
                "RMF_DTA_AUTOFIT_ACTIVE",
                "RMF：适配当前弹窗所有表格列宽",
                []() {
                    HWND target = FindTargetDialogForUserAction();
                    if (target) {
                        ProcessDialogFit(target, true);
                    }
                },
                "📐  适配当前弹窗所有列宽",
                "弹窗表格列宽优化",
                0) > 0) {
            ++actions;
        }

        if (ReaperBridge::RegisterAction(
                "RMF_DTA_RESET_ACTIVE",
                "RMF：重置当前弹窗已保存的列宽记忆",
                []() { ResetSavedWidthsForActiveDialog(); },
                "🔄  重置当前弹窗已保存列宽",
                "弹窗表格列宽优化",
                0) > 0) {
            ++actions;
        }

        if (ReaperBridge::RegisterAction(
                "RMF_DTA_TOGGLE",
                "RMF：开关 弹窗打开时自动适配列宽",
                []() {
                    const bool next = !StateStore::GetBool("mod_dialog_table_autofit_enabled", true);
                    StateStore::SetBool("mod_dialog_table_autofit_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "📊  打开弹窗时自动适配列宽",
                "弹窗表格列宽优化",
                0,
                []() -> int { return g_modEnabled.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        if (ReaperBridge::RegisterAction(
                "RMF_DTA_TOGGLE_WIDEN",
                "RMF：开关 自动拓宽过窄的可缩放弹窗",
                []() {
                    const bool next = !StateStore::GetBool("dta_auto_widen_dialog", true);
                    StateStore::SetBool("dta_auto_widen_dialog", next, true);
                    StateStore::NotifyListeners();
                },
                "↔️  自动拓宽过窄的可缩放弹窗",
                "弹窗表格列宽优化",
                0,
                []() -> int { return g_autoWidenDialog.load(std::memory_order_acquire) ? 1 : 0; }) > 0) {
            ++actions;
        }

        observerToken_ = Win32DialogObserver::Subscribe([](const WindowEvent& evt) {
            if (!g_modEnabled.load(std::memory_order_acquire)) return;
            if (evt.kind == WindowEventKind::Destroyed) {
                std::lock_guard<std::mutex> lock(g_dtaMutex);
                g_fittedDialogs.erase(evt.hwnd);
                g_widenedDialogWidth.erase(evt.hwnd);
                return;
            }
            if (!evt.isDialog) return;

            bool shouldEnqueue = false;
            {
                std::lock_guard<std::mutex> lock(g_dtaMutex);
                if (g_fittedDialogs.insert(evt.hwnd).second) {
                    shouldEnqueue = true;
                }
            }
            if (shouldEnqueue) {
                EnqueueDialogFit(evt.hwnd, false);
            }
        });

        timerToken_ = ReaperBridge::AddTimerCallback([]() {
            if (!g_modEnabled.load(std::memory_order_acquire)) return;
            const ULONGLONG now = GetTickCount64();
            std::vector<PendingFitTask> due;
            {
                std::lock_guard<std::mutex> lock(g_dtaMutex);
                auto it = g_pendingTasks.begin();
                while (it != g_pendingTasks.end()) {
                    if (it->dueTick <= now) {
                        due.push_back(*it);
                        it = g_pendingTasks.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            for (const auto& t : due) {
                ProcessDialogFit(t.dialogHwnd, t.forceAutoFit);
            }
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "模态框表格列宽优化",
            "自动测算并记忆 Actions / 轨道管理器 / Project Bay / FX Browser 等弹窗的列宽，杜绝中文表头截断并适度拓宽过窄对话框。",
            []() {
                Win32DialogObserver::ScanVisibleWindows();
            },
            "立即扫描当前窗口",
        });

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "Win32 Dialog/ListView observer active (zero-truncation header fit)";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        g_modEnabled.store(IsEnabledInState(state), std::memory_order_release);
        g_autoWidenDialog.store(state.GetBool("dta_auto_widen_dialog", true), std::memory_order_release);
        g_minColPx.store(state.GetInt("dta_min_col_px", 28, 160, 36), std::memory_order_release);
        g_maxColPx.store(state.GetInt("dta_max_col_px", 180, 900, 440), std::memory_order_release);
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (observerToken_) {
            Win32DialogObserver::Unsubscribe(observerToken_);
            observerToken_ = 0;
        }
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        std::vector<HWND> lists;
        {
            std::lock_guard<std::mutex> lock(g_dtaMutex);
            g_pendingTasks.clear();
            g_fittedDialogs.clear();
            g_widenedDialogWidth.clear();
            for (const auto& [h, _] : g_subclassedLists) {
                lists.push_back(h);
            }
            g_subclassedLists.clear();
        }
        for (HWND h : lists) {
            if (IsWindow(h)) {
                RemoveWindowSubclass(h, ListViewSubclassProc, kListViewSubclassId);
            }
        }
    }

private:
    Win32DialogObserver::Token observerToken_ = 0;
    uint64_t timerToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::DialogTableAutoFitMod)
