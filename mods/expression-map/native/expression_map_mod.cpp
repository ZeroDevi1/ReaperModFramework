#include "rmf/mod_api.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cmath>
#include <commctrl.h>
#include <commdlg.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dwmapi.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <shlobj.h>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

namespace rmf::mods {
namespace {

constexpr UINT_PTR kExprMidiViewSubclassId = 0x524D4658u; // 'RMFX'
constexpr size_t kExprEditorRingSize = 12;
constexpr int kDefaultBankProgLaneType = 131; // REAPER Bank/Program Select 通道默认编号
constexpr UINT kMenuCmdBase = 56000;
constexpr UINT kMenuCmdLimit = 62000;

constexpr uint32_t LiceRgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}

// 动态加载 uxtheme!SetWindowTheme 实现 Windows 11 原生深色控件（列表/表头/下拉框/按钮/滚动条）
using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
void ApplyNativeDarkTheme(HWND h, const wchar_t* themeName = L"DarkMode_Explorer") noexcept {
    if (!h) return;
    static SetWindowThemeFn fn = []() -> SetWindowThemeFn {
        HMODULE m = LoadLibraryW(L"uxtheme.dll");
        return m ? reinterpret_cast<SetWindowThemeFn>(GetProcAddress(m, "SetWindowTheme")) : nullptr;
    }();
    if (fn) {
        fn(h, themeName, nullptr);
    }
}

double GetWindowDpiScale(HWND hwnd) noexcept {
    using GetDpiForWindowFn = UINT(WINAPI*)(HWND);
    static GetDpiForWindowFn fn = []() -> GetDpiForWindowFn {
        HMODULE m = GetModuleHandleW(L"user32.dll");
        return m ? reinterpret_cast<GetDpiForWindowFn>(GetProcAddress(m, "GetDpiForWindow")) : nullptr;
    }();
    if (fn && hwnd) {
        const UINT dpi = fn(hwnd);
        if (dpi >= 96 && dpi <= 384) return static_cast<double>(dpi) / 96.0;
    }
    return 1.0;
}

// ============================================================================
// 表达映射数据模型（明确区分 Cubase .expressionmap 与 Reaticulate .reabank）
// ============================================================================
enum class MapSourceFormat : int {
    BuiltIn = 0,
    CubaseExpressionMap = 1,
    ReaticulateReabank = 2,
    Custom = 3,
};

enum class ExprOutType : int {
    KeyswitchNote = 0,  // 音符开键位开关 (Note On + 短脉冲 Note Off)
    MidiCC = 1,         // CC 控制器值
    ChannelReroute = 2, // 后续音符通道路由 (1..16)
    ProgramChange = 3,  // 透传 Program Change
};

struct ExprOutputEvent {
    ExprOutType type = ExprOutType::KeyswitchNote;
    int data1 = 24;  // Note (0..127) / CC (0..127) / Target Channel (1..16) / PC (0..127)
    int data2 = 120; // Velocity (1..127) / CC Value (0..127)
    int channel = 0; // 0 = 跟随输入通道, 1..16 = 指定输出通道
};

struct ArticulationSlot {
    std::string name;
    int group = 1;            // 互斥分组 1..4
    bool isAttribute = false; // false = 方向 Direction, true = 属性 Attribute
    uint32_t colorRgb = 0x5AA8DCu; // 0xRRGGBB
    int program = 0;          // 0..127（在 Bank/Program 中唯一标识该插槽）
    std::vector<ExprOutputEvent> outputs;
};

struct ExpressionMapDef {
    std::string id;
    std::string name;
    std::string category = "内置精选"; // 厂商/分类（Reabank //! g="..." 或 Cubase 文件夹名）
    MapSourceFormat format = MapSourceFormat::BuiltIn;
    bool builtIn = false;
    int bankMsb = 64;
    int bankLsb = 0;
    std::vector<ArticulationSlot> slots;
};

struct ActiveArticulationEvent {
    int ccIndexMsb = -1;
    int ccIndexLsb = -1;
    int ccIndexPc = -1;
    double ppq = 0.0;
    double projTime = 0.0;
    int channel = 0;
    int program = 0;
    int slotIdx = -1;
    int group = 1;
};

// ============================================================================
// REAPER LICE 与 reaper_midi.dll 原生 ABI（与 piano-roll-envelope 同级串联）
// ============================================================================
using LiceFillRectFn = void (*)(void* dest, int x, int y, int w, int h, uint32_t color, float alpha, int mode);
using LiceLineIntFn = void (*)(void* dest, int x1, int y1, int x2, int y2, uint32_t color, float alpha, int mode, bool aa);
using LiceCreateFontFn = void* (*)();
using LiceDestroyFontFn = void (*)(void* font);
using LiceSetFromHFontFn = void (*)(void* font, HFONT hfont, int flags);
using LiceSetTextColorFn = uint32_t (*)(void* font, uint32_t color);
using LiceDrawTextFn = int (*)(void* font, void* bm, const char* str, int strcnt, RECT* rect, UINT dtFlags);

using DrawAllEventsFn = void*(__fastcall*)(
    void* editor, void* liceBmp, int x, int y, int w, int h, unsigned char isInline, void* extra);
using GetCCLaneNameFn = const char*(__fastcall*)(
    void* editor, int laneType, int channel, char* outBuf, int outBufSize, char includeNum);
using ShowCCLaneMenuFn = int64_t(__fastcall*)(
    void* editor, HWND pianoViewHwnd, HWND midiViewHwnd, void* ccLanePtr,
    uint32_t laneIdx, uint32_t inlineH, int64_t packedXY, char isSimpleMenu);
using TrackPopupMenuFn = BOOL(WINAPI*)(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect);

using GetNumVelLanesFn = int(__fastcall*)(void* editor, int inlineH);
using GetVelLaneTopAndHFn = int(__fastcall*)(void* editor, int laneIdx, int* outTopY, int inlineH);
using HitTestVelLaneFn = int(__fastcall*)(void* editor, int mouseY, int* outTopY, int* outHeight, int inlineH);
using ProjTimeToPixelXFn = double(__fastcall*)(void* editor, double projSec);
using ProjTimeToPpqFn = double(__fastcall*)(void* editor, double projSec);
using PpqToProjTimeFn = double(__fastcall*)(void* editor, double ppq);

struct LiceApi {
    LiceFillRectFn fillRect = nullptr;
    LiceLineIntFn lineInt = nullptr;
    LiceCreateFontFn createFont = nullptr;
    LiceDestroyFontFn destroyFont = nullptr;
    LiceSetFromHFontFn setFromHFont = nullptr;
    LiceSetTextColorFn setTextColor = nullptr;
    LiceDrawTextFn drawText = nullptr;

    bool Ready() const noexcept { return fillRect != nullptr && lineInt != nullptr; }
    bool TextReady() const noexcept { return setTextColor && drawText && createFont && destroyFont && setFromHFont; }
};

struct MidiLaneAbi {
    bool valid = false;
    void* drawAllEventsAddr = nullptr;
    void* getCCLaneNameAddr = nullptr;
    void* showCCLaneMenuAddr = nullptr;

    GetNumVelLanesFn getNumVelLanes = nullptr;
    GetVelLaneTopAndHFn getVelLaneTopAndH = nullptr;
    HitTestVelLaneFn hitTestVelLane = nullptr;
    ProjTimeToPixelXFn projTimeToPixelX = nullptr;
    ProjTimeToPpqFn projTimeToPpq = nullptr;
    PpqToProjTimeFn ppqToProjTime = nullptr;

    int32_t editorHwndOff = 0;
    int32_t dpiScaleOff = 0;
    int32_t timebaseOff = 0;
    int32_t leftEdgeOff = 0;
    int32_t pxPerUnitOff = 0;
    int32_t laneListBufOff = 0;
    int32_t laneListSizeOff = 0;
    int32_t laneTypeOff = 0x38;

    std::string statusDetail;
};

struct LaneKey {
    std::string trackGuid;
    int laneType = -1;
    bool operator<(const LaneKey& o) const noexcept {
        if (trackGuid != o.trackGuid) return trackGuid < o.trackGuid;
        return laneType < o.laneType;
    }
};

struct ExprEditorRecord {
    void* editor = nullptr;
    HWND editorHwnd = nullptr;
    HWND midiViewHwnd = nullptr;
    HWND pianoViewHwnd = nullptr;
    bool subclassed = false;
    int scrollRow = 0;
    int rowHeight = 0; // 0 = 首次按 REAPER DPI 自动初始化（100%=28px, 150%=42px），支持 22..72px 自由缩放
    int hoverSlotIdx = -1;
    uint32_t collapsedGroupMask = 0; // bit (group-1) = 1 表示折叠该分组
    RECT zoomOutRc{};
    RECT zoomInRc{};
};

struct LaneRowLayout {
    bool isGroupHeader = false;
    bool collapsed = false;
    int group = 1;
    int slotIdx = -1;
    int topY = 0;
    int height = 28;
};

struct NativeMenuCtx {
    void* editor = nullptr;
    void* ccLanePtr = nullptr;
    uint32_t laneIdx = 0;
    int origLaneType = -1;
    bool handledByMod = false;
};

struct MenuCmdAction {
    enum class Kind : int {
        None = 0,
        OpenSetup,
        BindTrackMap,
        UnbindTrackMap,
        BindLaneAsExpr,
        UnbindLaneAsExpr,
        ImportCubase,
        ImportReabank,
        ImportFolder,
    };
    Kind kind = Kind::None;
    std::string strArg;
};

// ============================================================================
// 全局状态
// ============================================================================
LiceApi g_lice;
MidiLaneAbi g_abi;
HookHandle g_drawHook;
HookHandle g_nameHook;
HookHandle g_showMenuHook;
HookHandle g_tpmHook;

std::atomic<bool> g_hooksInstalled{false};
std::atomic<bool> g_hooksUnavailable{false};
std::atomic<bool> g_probeStarted{false};
std::atomic<bool> g_probeDone{false};
std::atomic<bool> g_probeSucceeded{false};
MidiLaneAbi g_probedAbi;
std::thread g_probeThread;

bool g_modEnabled = true;
int g_detectedBankProgLaneType = kDefaultBankProgLaneType;

std::vector<ExpressionMapDef> g_maps;
std::map<std::string, std::string> g_trackToMapId;
std::set<LaneKey> g_explicitExprLanes;
std::set<LaneKey> g_optedOutExprLanes;

std::array<ExprEditorRecord, kExprEditorRingSize> g_editors = {};
size_t g_editorNext = 0;

void* g_liceFont = nullptr;
int g_liceFontPx = 0;
ReaProject* g_lastProject = nullptr;
ULONGLONG g_lastTickMs = 0;

thread_local NativeMenuCtx* g_tlsMenuCtx = nullptr;
std::unordered_map<UINT, MenuCmdAction> g_menuActions;

constexpr std::array<uint32_t, 12> kPalette = {
    0x5AA8DCu, 0x59BA9Du, 0x78C957u, 0xB662D6u,
    0x4EC2C7u, 0xE0567Eu, 0xE69A45u, 0xD9C44Cu,
    0x708CE8u, 0xD96D55u, 0x8EA3B5u, 0xC474B5u,
};

// ============================================================================
// 原生 Win32 表达映射管理器控件句柄与状态
// ============================================================================
enum CtrlId : int {
    IDC_LBL_TRACK = 1001,
    IDC_BTN_BIND = 1002,
    IDC_BTN_IMP_CUBASE = 1003,
    IDC_BTN_IMP_REABANK = 1004,
    IDC_BTN_IMP_FOLDER = 1005,
    IDC_BTN_AUDITION = 1006,

    IDC_EDIT_SEARCH = 1101,
    IDC_CMB_FORMAT = 1102,
    IDC_CMB_CATEGORY = 1103,
    IDC_LV_MAPS = 1104,
    IDC_BTN_MAP_NEW = 1105,
    IDC_BTN_MAP_DUP = 1106,
    IDC_BTN_MAP_DEL = 1107,

    IDC_LV_SLOTS = 1201,
    IDC_BTN_SLOT_ADD = 1202,
    IDC_BTN_SLOT_UP = 1203,
    IDC_BTN_SLOT_DOWN = 1204,
    IDC_BTN_SLOT_DEL = 1205,
    IDC_BTN_SLOT_COLOR = 1206,
    IDC_BTN_OCT_DOWN = 1207,
    IDC_BTN_OCT_UP = 1208,
    IDC_PIANO_CTRL = 1209,

    IDC_EDIT_SLOT_NAME = 1301,
    IDC_CMB_SLOT_GROUP = 1302,
    IDC_CMB_SLOT_MODE = 1303,
    IDC_CMB_OUT_TYPE = 1304,
    IDC_CMB_DATA1 = 1305,
    IDC_EDIT_DATA2 = 1306,
    IDC_BTN_D2_64 = 1307,
    IDC_BTN_D2_100 = 1308,
    IDC_BTN_D2_120 = 1309,
    IDC_BTN_D2_127 = 1310,
    IDC_CMB_OUT_CH = 1311,
    IDC_BTN_APPLY_SYNC = 1312,
};

struct NativeManagerUi {
    HWND hwnd = nullptr;
    bool classRegistered = false;
    bool pianoClassRegistered = false;
    bool updatingControls = false;

    HFONT fontNorm = nullptr;
    HFONT fontBold = nullptr;
    HBRUSH brDialog = nullptr;
    HBRUSH brEdit = nullptr;

    // 控件句柄
    HWND lblTrack = nullptr;
    HWND btnBind = nullptr;
    HWND btnImpCubase = nullptr;
    HWND btnImpReabank = nullptr;
    HWND btnImpFolder = nullptr;
    HWND btnAudition = nullptr;

    HWND grpLeft = nullptr;
    HWND editSearch = nullptr;
    HWND cmbFormat = nullptr;
    HWND cmbCategory = nullptr;
    HWND lvMaps = nullptr;
    HWND btnMapNew = nullptr;
    HWND btnMapDup = nullptr;
    HWND btnMapDel = nullptr;

    HWND grpMid = nullptr;
    HWND lvSlots = nullptr;
    HWND btnSlotAdd = nullptr;
    HWND btnSlotUp = nullptr;
    HWND btnSlotDown = nullptr;
    HWND btnSlotDel = nullptr;
    HWND btnSlotColor = nullptr;
    HWND btnOctDown = nullptr;
    HWND btnOctUp = nullptr;
    HWND pianoCtrl = nullptr;

    HWND grpRight = nullptr;
    HWND lblSlotName = nullptr;
    HWND editSlotName = nullptr;
    HWND lblSlotGroup = nullptr;
    HWND cmbSlotGroup = nullptr;
    HWND lblSlotMode = nullptr;
    HWND cmbSlotMode = nullptr;
    HWND lblOutType = nullptr;
    HWND cmbOutType = nullptr;
    HWND lblData1 = nullptr;
    HWND cmbData1 = nullptr;
    HWND lblData2 = nullptr;
    HWND editData2 = nullptr;
    HWND btnD2_64 = nullptr;
    HWND btnD2_100 = nullptr;
    HWND btnD2_120 = nullptr;
    HWND btnD2_127 = nullptr;
    HWND lblOutCh = nullptr;
    HWND cmbOutCh = nullptr;
    HWND btnApplySync = nullptr;

    RECT leftPanelRc{};
    RECT midPanelRc{};
    RECT rightPanelRc{};

    std::vector<int> filteredMapIndices;
    int selectedMapIdx = 0;
    int selectedSlotIdx = 0;
    int pianoBaseOctave = 2; // C0..B1
} g_ui;

// ============================================================================
// 基础辅助工具
// ============================================================================
std::wstring Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, utf8.c_str(), static_cast<int>(utf8.size()), w.data(), n);
    return w;
}

std::string WideToUtf8(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string s(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()), s.data(), n, nullptr, nullptr);
    return s;
}

std::string Trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    return s;
}

std::string ToLowerAscii(std::string s) {
    for (char& c : s) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return s;
}

std::string SanitizeId(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '_' || c == '-') out.push_back(static_cast<char>(c));
        else if (c == ' ' || c == '/' || c == '\\') out.push_back('_');
    }
    if (out.empty()) out = "custom_map";
    if (out.size() > 40) out.resize(40);
    return out;
}

const char* FormatShortName(MapSourceFormat fmt) noexcept {
    switch (fmt) {
        case MapSourceFormat::CubaseExpressionMap: return "Cubase";
        case MapSourceFormat::ReaticulateReabank: return "Reabank";
        case MapSourceFormat::Custom: return "自定义";
        case MapSourceFormat::BuiltIn:
        default: return "内置";
    }
}

std::string MidiNoteToCubaseName(int note) {
    static constexpr const char* kNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    note = std::clamp(note, 0, 127);
    const int pc = note % 12;
    const int oct = (note / 12) - 2; // Cubase 惯例：C3 = 60, C0 = 24, C-2 = 0
    char buf[16] = {};
    snprintf(buf, sizeof(buf), "%s%d", kNames[pc], oct);
    return buf;
}

int EstimateUtf8DisplayWidthPx(const std::string& s, int fontPx) noexcept {
    int px = 0;
    for (size_t i = 0; i < s.size();) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80) {
            px += (fontPx * 6) / 10 + 1;
            ++i;
        } else if ((c & 0xE0) == 0xC0) {
            px += fontPx;
            i += 2;
        } else if ((c & 0xF0) == 0xE0) {
            px += fontPx + 1; // 汉字等宽
            i += 3;
        } else {
            px += fontPx + 2;
            i += 4;
        }
    }
    return px;
}

COLORREF RgbToColorRef(uint32_t rgb) noexcept {
    return RGB((rgb >> 16) & 0xFF, (rgb >> 8) & 0xFF, rgb & 0xFF);
}

uint32_t RgbToLice(uint32_t rgb, uint8_t a = 255) noexcept {
    return LiceRgb(static_cast<uint8_t>((rgb >> 16) & 0xFF),
                   static_cast<uint8_t>((rgb >> 8) & 0xFF),
                   static_cast<uint8_t>(rgb & 0xFF), a);
}

std::string GetTrackGuidStr(MediaTrack* tr) {
    return ProjectContext::TrackGuid(tr);
}

std::string GetTrackDisplayName(MediaTrack* tr) {
    if (!tr) return "未选中轨道";
    if (GetSetMediaTrackInfo_String) {
        char buf[256] = {};
        if (GetSetMediaTrackInfo_String(tr, "P_NAME", buf, false) && buf[0] != '\0') {
            return std::string(buf);
        }
    }
    return "未命名轨道";
}

MediaTrack* GetActiveTargetTrack() noexcept {
    const MidiEditorSnapshot ms = MidiEditorContext::Snapshot();
    if (ms.activeTrack) return ms.activeTrack;
    if (MIDIEditor_GetActive && MIDIEditor_GetTake && GetMediaItemTake_Track) {
        if (HWND ed = MIDIEditor_GetActive()) {
            if (MediaItem_Take* tk = MIDIEditor_GetTake(ed)) {
                if (MediaTrack* tr = GetMediaItemTake_Track(tk)) return tr;
            }
        }
    }
    if (GetSelectedTrack) {
        if (MediaTrack* tr = GetSelectedTrack(nullptr, 0)) return tr;
    }
    if (GetLastTouchedTrack) return GetLastTouchedTrack();
    return nullptr;
}

HICON ResolveReaperAppIcon(bool smallIcon) noexcept {
    HWND mainHwnd = ReaperBridge::MainHwnd();
    if (mainHwnd && IsWindow(mainHwnd)) {
        if (auto ic = reinterpret_cast<HICON>(SendMessageW(mainHwnd, WM_GETICON, smallIcon ? ICON_SMALL : ICON_BIG, 0))) {
            return ic;
        }
        if (auto ic = reinterpret_cast<HICON>(GetClassLongPtrW(mainHwnd, smallIcon ? GCLP_HICONSM : GCLP_HICON))) {
            return ic;
        }
    }
    if (HMODULE exeMod = GetModuleHandleW(nullptr)) {
        const int cx = GetSystemMetrics(smallIcon ? SM_CXSMICON : SM_CXICON);
        const int cy = GetSystemMetrics(smallIcon ? SM_CYSMICON : SM_CYICON);
        for (WORD id : {static_cast<WORD>(101), static_cast<WORD>(100), static_cast<WORD>(1)}) {
            if (auto ic = static_cast<HICON>(LoadImageW(exeMod, MAKEINTRESOURCEW(id), IMAGE_ICON, cx, cy, LR_DEFAULTCOLOR))) {
                return ic;
            }
        }
    }
    return LoadIconW(nullptr, IDI_APPLICATION);
}

ExpressionMapDef* FindMapById(const std::string& id) noexcept {
    for (auto& m : g_maps) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

ExpressionMapDef* GetTrackBoundMap(MediaTrack* tr) noexcept {
    if (!tr) return nullptr;
    const std::string guid = GetTrackGuidStr(tr);
    if (guid.empty()) return nullptr;
    auto it = g_trackToMapId.find(guid);
    if (it == g_trackToMapId.end()) return nullptr;
    return FindMapById(it->second);
}

void EnsureLiceFont(int px) noexcept {
    if (!g_lice.TextReady()) return;
    px = std::clamp(px, 12, 26);
    if (g_liceFont && g_liceFontPx == px) return;
    if (g_liceFont) {
        g_lice.destroyFont(g_liceFont);
        g_liceFont = nullptr;
    }
    HFONT hf = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                           DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                           CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    if (!hf) return;
    g_liceFont = g_lice.createFont();
    if (g_liceFont) {
        // 关键：LICE_FONT_FLAG_OWNS_HFONT = 512（1 为 LICE_FONT_FLAG_VERTICAL，切勿传 1！）
        g_lice.setFromHFont(g_liceFont, hf, 512);
        g_liceFontPx = px;
    } else {
        DeleteObject(hf);
    }
}

void ReleaseLiceFont() noexcept {
    if (g_liceFont && g_lice.destroyFont) {
        g_lice.destroyFont(g_liceFont);
    }
    g_liceFont = nullptr;
    g_liceFontPx = 0;
}

std::string FormatSlotTriggerSummary(const ArticulationSlot& slot) {
    if (slot.outputs.empty()) return "---";
    const auto& o = slot.outputs.front();
    std::string s;
    if (o.type == ExprOutType::KeyswitchNote) {
        s = MidiNoteToCubaseName(o.data1) + " · 力度 " + std::to_string(o.data2);
    } else if (o.type == ExprOutType::MidiCC) {
        s = "CC" + std::to_string(o.data1) + " = " + std::to_string(o.data2);
    } else if (o.type == ExprOutType::ChannelReroute) {
        s = "CH " + std::to_string(std::clamp(o.data1, 1, 16));
    } else {
        s = "PC " + std::to_string(o.data1);
    }
    if (o.channel >= 1 && o.channel <= 16) {
        s += " [CH " + std::to_string(o.channel) + "]";
    }
    return s;
}

std::string FormatSlotShortHint(const ArticulationSlot& slot) {
    if (slot.outputs.empty()) return {};
    const auto& o = slot.outputs.front();
    if (o.type == ExprOutType::KeyswitchNote) return MidiNoteToCubaseName(o.data1);
    if (o.type == ExprOutType::MidiCC) return "CC" + std::to_string(o.data1);
    if (o.type == ExprOutType::ChannelReroute) return "CH" + std::to_string(std::clamp(o.data1, 1, 16));
    return "PC" + std::to_string(o.data1);
}

// ============================================================================
// 内置高实用度预设库
// ============================================================================
ArticulationSlot MakeKsSlot(const char* name, int group, uint32_t color, int program, int note, int vel = 120) {
    ArticulationSlot s;
    s.name = name;
    s.group = group;
    s.colorRgb = color;
    s.program = program;
    s.outputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, note, vel, 0});
    return s;
}

void InitBuiltInPresets() {
    g_maps.clear();

    {
        ExpressionMapDef m;
        m.id = "builtin_ample_guitar";
        m.name = "Ample Guitar SC/LP/PF";
        m.category = "吉他 / Ample Sound";
        m.format = MapSourceFormat::BuiltIn;
        m.builtIn = true;
        m.bankMsb = 64;
        m.bankLsb = 1;
        m.slots = {
            MakeKsSlot("长音", 1, 0x5AA8DCu, 0, 24, 120),
            MakeKsSlot("泛音", 1, 0x5AA8DCu, 1, 25, 120),
            MakeKsSlot("闷音", 1, 0x59BA9Du, 2, 26, 120),
            MakeKsSlot("无头/尾滑音", 1, 0x4EC2C7u, 3, 27, 120),
            MakeKsSlot("滑音", 1, 0x5AA8DCu, 4, 28, 120),
            MakeKsSlot("击勾", 1, 0x5AA8DCu, 5, 29, 120),
            MakeKsSlot("上滑音", 1, 0x5AA8DCu, 6, 30, 120),
            MakeKsSlot("滑弦噪音", 2, 0x78C957u, 7, 31, 110),
            MakeKsSlot("拍弦声", 2, 0x78C957u, 8, 32, 110),
            MakeKsSlot("手掌制音", 2, 0x78C957u, 9, 33, 120),
            MakeKsSlot("扫弦噪音-切音扫", 2, 0xB662D6u, 10, 34, 115),
            MakeKsSlot("扫弦噪音-低品下扫", 2, 0x78C957u, 11, 35, 115),
            MakeKsSlot("扫弦噪音-高品上扫", 2, 0x4EC2C7u, 12, 36, 115),
            MakeKsSlot("指弹模式", 3, 0xE0567Eu, 13, 38, 120),
            MakeKsSlot("扫弦模式", 3, 0xE69A45u, 14, 40, 120),
        };
        g_maps.push_back(std::move(m));
    }
    {
        ExpressionMapDef m;
        m.id = "builtin_orch_strings";
        m.name = "通用管弦乐弦乐 (Strings)";
        m.category = "管弦乐 / 弦乐";
        m.format = MapSourceFormat::BuiltIn;
        m.builtIn = true;
        m.bankMsb = 64;
        m.bankLsb = 2;
        m.slots = {
            MakeKsSlot("连奏 Legato", 1, 0x5AA8DCu, 0, 24, 120),
            MakeKsSlot("长音 Sustain", 1, 0x59BA9Du, 1, 25, 120),
            MakeKsSlot("跳音 Spiccato", 1, 0xE69A45u, 2, 26, 120),
            MakeKsSlot("断音 Staccato", 1, 0xD9C44Cu, 3, 27, 120),
            MakeKsSlot("拨弦 Pizzicato", 1, 0x78C957u, 4, 28, 120),
            MakeKsSlot("震音 Tremolo", 1, 0xB662D6u, 5, 29, 120),
            MakeKsSlot("颤音 Trill", 1, 0x4EC2C7u, 6, 30, 120),
            MakeKsSlot("弓背敲弦 Col Legno", 1, 0xE0567Eu, 7, 31, 120),
            MakeKsSlot("弱音器 Con Sordino", 2, 0x8EA3B5u, 8, 32, 120),
            MakeKsSlot("强突音 Sforzando", 2, 0xD96D55u, 9, 33, 120),
        };
        g_maps.push_back(std::move(m));
    }
    {
        ExpressionMapDef m;
        m.id = "builtin_solo_strings";
        m.name = "独奏弦乐 (Solo Violin / Cello)";
        m.category = "管弦乐 / 弦乐";
        m.format = MapSourceFormat::BuiltIn;
        m.builtIn = true;
        m.bankMsb = 64;
        m.bankLsb = 3;
        m.slots = {
            MakeKsSlot("抒情连奏 Legato", 1, 0x5AA8DCu, 0, 24, 120),
            MakeKsSlot("揉弦长音 Vib Sus", 1, 0x59BA9Du, 1, 25, 120),
            MakeKsSlot("无揉弦 Non-Vib", 1, 0x4EC2C7u, 2, 26, 120),
            MakeKsSlot("分弓 Detache", 1, 0x78C957u, 3, 27, 120),
            MakeKsSlot("短跳音 Spiccato", 1, 0xE69A45u, 4, 28, 120),
            MakeKsSlot("拨弦 Pizzicato", 1, 0xD9C44Cu, 5, 29, 120),
            MakeKsSlot("人工泛音 Harmonics", 1, 0xB662D6u, 6, 30, 120),
        };
        g_maps.push_back(std::move(m));
    }
    {
        ExpressionMapDef m;
        m.id = "builtin_brass_winds";
        m.name = "管弦铜管/木管 (Brass & Winds)";
        m.category = "管弦乐 / 铜管木管";
        m.format = MapSourceFormat::BuiltIn;
        m.builtIn = true;
        m.bankMsb = 64;
        m.bankLsb = 4;
        m.slots = {
            MakeKsSlot("连奏 Legato", 1, 0x5AA8DCu, 0, 24, 120),
            MakeKsSlot("长音 Sustain", 1, 0x59BA9Du, 1, 25, 120),
            MakeKsSlot("强音 Marcato", 1, 0xE69A45u, 2, 26, 120),
            MakeKsSlot("断音 Staccato", 1, 0xD9C44Cu, 3, 27, 120),
            MakeKsSlot("双吐 Double Tongue", 1, 0x78C957u, 4, 28, 120),
            MakeKsSlot("花舌 Flutter", 1, 0xB662D6u, 5, 29, 120),
            MakeKsSlot("上滑/下滑 Rip/Fall", 2, 0xE0567Eu, 6, 30, 120),
        };
        g_maps.push_back(std::move(m));
    }
}

// ============================================================================
// 持久化（保留 format 与 category，兼容 v1/v2 格式）
// ============================================================================
std::filesystem::path GetCustomMapsPath() {
    const char* resPath = GetResourcePath ? GetResourcePath() : nullptr;
    if (!resPath || !*resPath) return {};
    return std::filesystem::path(Utf8ToWide(resPath)) / L"RMF_ExpressionMaps.txt";
}

std::vector<std::string> SplitChar(const std::string& s, char sep) {
    std::vector<std::string> res;
    size_t pos = 0;
    while (pos <= s.size()) {
        const size_t next = s.find(sep, pos);
        if (next == std::string::npos) {
            res.push_back(s.substr(pos));
            break;
        }
        res.push_back(s.substr(pos, next - pos));
        pos = next + 1;
    }
    return res;
}

void SaveCustomMaps() {
    const auto path = GetCustomMapsPath();
    if (path.empty()) return;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return;
    ofs << "# RMF Expression Maps v2\n";
    for (const auto& m : g_maps) {
        if (m.builtIn) continue;
        ofs << "MAP2|" << m.id << "|" << m.name << "|" << m.bankMsb << "|" << m.bankLsb
            << "|" << static_cast<int>(m.format) << "|" << m.category << "\n";
        for (const auto& s : m.slots) {
            ofs << "SLOT|" << s.name << "|" << s.group << "|" << (s.isAttribute ? 1 : 0)
                << "|" << std::hex << s.colorRgb << std::dec << "|" << s.program;
            for (const auto& o : s.outputs) {
                ofs << "|OUT:" << static_cast<int>(o.type) << "," << o.data1 << "," << o.data2 << "," << o.channel;
            }
            ofs << "\n";
        }
        ofs << "ENDMAP\n";
    }
}

void LoadCustomMaps() {
    const auto path = GetCustomMapsPath();
    if (path.empty() || !std::filesystem::exists(path)) return;
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;
    std::string line;
    ExpressionMapDef cur;
    bool inMap = false;
    while (std::getline(ifs, line)) {
        while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
        if (line.empty() || line[0] == '#') continue;
        if (line.rfind("MAP2|", 0) == 0 || line.rfind("MAP|", 0) == 0) {
            auto parts = SplitChar(line, '|');
            if (parts.size() >= 5) {
                cur = {};
                cur.id = parts[1];
                cur.name = parts[2];
                cur.builtIn = false;
                cur.bankMsb = std::clamp(std::atoi(parts[3].c_str()), 0, 127);
                cur.bankLsb = std::clamp(std::atoi(parts[4].c_str()), 0, 127);
                if (parts.size() >= 7) {
                    cur.format = static_cast<MapSourceFormat>(std::clamp(std::atoi(parts[5].c_str()), 0, 3));
                    cur.category = parts[6].empty() ? "未分类" : parts[6];
                } else {
                    if (cur.id.rfind("cubase_", 0) == 0) cur.format = MapSourceFormat::CubaseExpressionMap;
                    else if (cur.id.rfind("reabank_", 0) == 0) cur.format = MapSourceFormat::ReaticulateReabank;
                    else cur.format = MapSourceFormat::Custom;
                    cur.category = (cur.format == MapSourceFormat::CubaseExpressionMap) ? "Cubase 导入" :
                                   (cur.format == MapSourceFormat::ReaticulateReabank ? "Reabank 导入" : "自定义");
                }
                inMap = true;
            }
        } else if (inMap && line.rfind("SLOT|", 0) == 0) {
            auto parts = SplitChar(line, '|');
            if (parts.size() >= 6) {
                ArticulationSlot s;
                s.name = parts[1];
                s.group = std::clamp(std::atoi(parts[2].c_str()), 1, 4);
                s.isAttribute = (std::atoi(parts[3].c_str()) != 0);
                s.colorRgb = static_cast<uint32_t>(std::strtoul(parts[4].c_str(), nullptr, 16));
                s.program = std::clamp(std::atoi(parts[5].c_str()), 0, 127);
                for (size_t i = 6; i < parts.size(); ++i) {
                    if (parts[i].rfind("OUT:", 0) == 0) {
                        auto nums = SplitChar(parts[i].substr(4), ',');
                        if (nums.size() >= 4) {
                            ExprOutputEvent ev;
                            ev.type = static_cast<ExprOutType>(std::clamp(std::atoi(nums[0].c_str()), 0, 3));
                            ev.data1 = std::clamp(std::atoi(nums[1].c_str()), 0, 127);
                            ev.data2 = std::clamp(std::atoi(nums[2].c_str()), 0, 127);
                            ev.channel = std::clamp(std::atoi(nums[3].c_str()), 0, 16);
                            s.outputs.push_back(ev);
                        }
                    }
                }
                if (s.outputs.empty()) {
                    s.outputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, 24 + (s.program % 24), 120, 0});
                }
                cur.slots.push_back(std::move(s));
            }
        } else if (inMap && line == "ENDMAP") {
            if (!cur.id.empty() && !FindMapById(cur.id)) {
                g_maps.push_back(std::move(cur));
            }
            inMap = false;
        }
    }
}

void SyncBoundTrackArticulationsToContext(bool force = false);

void SaveProjectBindings() {
    if (!SetProjExtState) return;
    std::ostringstream oss;
    for (const auto& kv : g_trackToMapId) {
        oss << kv.first << "=" << kv.second << "\n";
    }
    SetProjExtState(nullptr, "RMF_EXPR_MAP", "track_bindings", oss.str().c_str());

    std::ostringstream loss;
    for (const auto& lk : g_explicitExprLanes) {
        loss << lk.trackGuid << "|" << lk.laneType << "\n";
    }
    SetProjExtState(nullptr, "RMF_EXPR_MAP", "explicit_lanes", loss.str().c_str());
    SyncBoundTrackArticulationsToContext(true);
}

void LoadProjectBindings() {
    g_trackToMapId.clear();
    g_explicitExprLanes.clear();
    g_optedOutExprLanes.clear();
    if (!GetProjExtState) return;

    char buf[16384] = {};
    if (GetProjExtState(nullptr, "RMF_EXPR_MAP", "track_bindings", buf, static_cast<int>(sizeof(buf))) > 0) {
        std::istringstream iss(buf);
        std::string line;
        while (std::getline(iss, line)) {
            const size_t eq = line.find('=');
            if (eq != std::string::npos && eq > 0) {
                g_trackToMapId[line.substr(0, eq)] = Trim(line.substr(eq + 1));
            }
        }
    }
    buf[0] = '\0';
    if (GetProjExtState(nullptr, "RMF_EXPR_MAP", "explicit_lanes", buf, static_cast<int>(sizeof(buf))) > 0) {
        std::istringstream iss(buf);
        std::string line;
        while (std::getline(iss, line)) {
            const size_t sep = line.find('|');
            if (sep != std::string::npos && sep > 0) {
                LaneKey lk;
                lk.trackGuid = line.substr(0, sep);
                lk.laneType = std::atoi(line.substr(sep + 1).c_str());
                g_explicitExprLanes.insert(lk);
            }
        }
    }
}

// ============================================================================
// 导入器 1：Cubase .expressionmap (XML)
// ============================================================================
std::string ExtractXmlAttr(const std::string& tag, const std::string& attrName) {
    const std::string key = attrName + "=\"";
    const size_t p = tag.find(key);
    if (p == std::string::npos) return {};
    const size_t s = p + key.size();
    const size_t e = tag.find('"', s);
    if (e == std::string::npos) return {};
    return tag.substr(s, e - s);
}

bool ImportCubaseExpressionMapFile(const std::wstring& filePath, ExpressionMapDef& outMap) {
    std::ifstream ifs(filePath, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::string xml((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (xml.empty()) return false;

    const std::filesystem::path fp(filePath);
    outMap = {};
    outMap.builtIn = false;
    outMap.format = MapSourceFormat::CubaseExpressionMap;
    outMap.category = fp.has_parent_path() ? WideToUtf8(fp.parent_path().filename().wstring()) : "Cubase 表达映射";
    if (outMap.category.empty()) outMap.category = "Cubase 表达映射";
    outMap.bankMsb = 64;
    outMap.bankLsb = static_cast<int>(10 + (g_maps.size() % 110));

    const size_t slotsPos = xml.find("name=\"slots\"");
    const std::string head = (slotsPos != std::string::npos) ? xml.substr(0, slotsPos) : xml.substr(0, (std::min)(xml.size(), size_t(2048)));
    size_t nameTag = head.find("<string name=\"name\"");
    if (nameTag != std::string::npos) {
        const size_t endTag = head.find("/>", nameTag);
        if (endTag != std::string::npos) {
            outMap.name = ExtractXmlAttr(head.substr(nameTag, endTag - nameTag), "value");
        }
    }
    if (outMap.name.empty()) {
        outMap.name = WideToUtf8(fp.stem().wstring());
    }
    outMap.id = "cubase_" + SanitizeId(outMap.name) + "_" + std::to_string((GetTickCount64() + g_maps.size()) % 100000);

    size_t searchPos = 0;
    int prog = 0;
    while (prog < 128) {
        const size_t slotStart = xml.find("class=\"PSoundSlot\"", searchPos);
        if (slotStart == std::string::npos) break;
        const size_t nextSlot = xml.find("class=\"PSoundSlot\"", slotStart + 18);
        const std::string block = (nextSlot != std::string::npos)
                                      ? xml.substr(slotStart, nextSlot - slotStart)
                                      : xml.substr(slotStart);
        searchPos = (nextSlot != std::string::npos) ? nextSlot : xml.size();

        ArticulationSlot slot;
        slot.program = prog;
        slot.colorRgb = kPalette[static_cast<size_t>(prog) % kPalette.size()];

        auto findXmlStringVal = [&](const std::string& field) -> std::string {
            const std::string needle = "<string name=\"" + field + "\"";
            const size_t p = block.find(needle);
            if (p == std::string::npos) return {};
            const size_t e = block.find("/>", p);
            if (e == std::string::npos) return {};
            return ExtractXmlAttr(block.substr(p, e - p), "value");
        };
        auto findXmlIntVal = [&](const std::string& sub, const std::string& field, int defVal) -> int {
            const std::string needle = "<int name=\"" + field + "\"";
            const size_t p = sub.find(needle);
            if (p == std::string::npos) return defVal;
            const size_t e = sub.find("/>", p);
            if (e == std::string::npos) return defVal;
            const std::string v = ExtractXmlAttr(sub.substr(p, e - p), "value");
            return v.empty() ? defVal : std::atoi(v.c_str());
        };

        slot.name = findXmlStringVal("description");
        if (slot.name.empty()) slot.name = findXmlStringVal("text");
        if (slot.name.empty()) slot.name = findXmlStringVal("name");
        if (slot.name.empty()) slot.name = "演奏法 " + std::to_string(prog + 1);

        const int grp = findXmlIntVal(block, "group", 0);
        slot.group = std::clamp(grp + 1, 1, 4);
        const int colorIdx = findXmlIntVal(block, "color", prog);
        slot.colorRgb = kPalette[static_cast<size_t>(std::abs(colorIdx)) % kPalette.size()];

        size_t evPos = 0;
        while (true) {
            const size_t pEv = block.find("class=\"POutputEvent\"", evPos);
            if (pEv == std::string::npos) break;
            const size_t pEvEnd = block.find("</obj>", pEv);
            const std::string evBlock = (pEvEnd != std::string::npos) ? block.substr(pEv, pEvEnd - pEv) : block.substr(pEv, 300);
            evPos = (pEvEnd != std::string::npos) ? (pEvEnd + 6) : block.size();

            const int status = findXmlIntVal(evBlock, "status", 144);
            const int d1 = findXmlIntVal(evBlock, "data1", 24 + (prog % 24));
            const int d2 = findXmlIntVal(evBlock, "data2", 120);
            ExprOutputEvent oe;
            if ((status & 0xF0) == 0x90 || status == 144) {
                oe.type = ExprOutType::KeyswitchNote;
                oe.data1 = std::clamp(d1, 0, 127);
                oe.data2 = std::clamp(d2 > 0 ? d2 : 120, 1, 127);
            } else if ((status & 0xF0) == 0xB0 || status == 176) {
                oe.type = ExprOutType::MidiCC;
                oe.data1 = std::clamp(d1, 0, 127);
                oe.data2 = std::clamp(d2, 0, 127);
            } else if ((status & 0xF0) == 0xC0 || status == 192) {
                oe.type = ExprOutType::ProgramChange;
                oe.data1 = std::clamp(d1, 0, 127);
                oe.data2 = 0;
            } else {
                continue;
            }
            slot.outputs.push_back(oe);
        }

        const int chMod = findXmlIntVal(block, "channel", -1);
        if (chMod >= 0 && chMod <= 15 && slot.outputs.empty()) {
            slot.outputs.push_back(ExprOutputEvent{ExprOutType::ChannelReroute, chMod + 1, 0, 0});
        }
        if (slot.outputs.empty()) {
            slot.outputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, std::clamp(24 + prog, 0, 127), 120, 0});
        }

        outMap.slots.push_back(std::move(slot));
        ++prog;
    }

    return !outMap.slots.empty();
}

// ============================================================================
// 导入器 2：Reaticulate .reabank（提取 //! g="Vendor/Library" 分类与全部 Bank）
// ============================================================================
std::string ExtractQuotedMeta(const std::string& meta, const std::string& key) {
    const std::string needle = key + "=\"";
    const size_t p = meta.find(needle);
    if (p == std::string::npos) return {};
    const size_t s = p + needle.size();
    const size_t e = meta.find('"', s);
    if (e == std::string::npos) return {};
    return meta.substr(s, e - s);
}

bool ImportReaticulateReabankFile(const std::wstring& filePath, std::vector<ExpressionMapDef>& outMaps) {
    std::ifstream ifs(filePath);
    if (!ifs.is_open()) return false;

    const std::string fileStem = WideToUtf8(std::filesystem::path(filePath).stem().wstring());
    ExpressionMapDef cur;
    bool hasBank = false;
    std::string pendingBankCategory = fileStem.empty() ? "Reaticulate 库" : fileStem;
    std::string pendingBankName;
    int pendingGroup = 1;
    uint32_t pendingColor = kPalette[0];
    std::vector<ExprOutputEvent> pendingOutputs;

    auto flushBank = [&]() {
        if (hasBank && !cur.slots.empty()) {
            outMaps.push_back(std::move(cur));
        }
        cur = {};
        hasBank = false;
    };

    std::string line;
    while (std::getline(ifs, line)) {
        line = Trim(line);
        if (line.empty()) continue;

        if (line.rfind("//!", 0) == 0) {
            const std::string meta = Trim(line.substr(3));
            // 库级元数据：//! g="Vendor/Library" n="Bank Name"
            const std::string gQuoted = ExtractQuotedMeta(meta, "g");
            if (!gQuoted.empty()) {
                pendingBankCategory = gQuoted;
            }
            const std::string nQuoted = ExtractQuotedMeta(meta, "n");
            if (!nQuoted.empty()) {
                pendingBankName = nQuoted;
            }
            // 插槽级元数据：g=1..4
            const size_t gp = meta.find("g=");
            if (gp != std::string::npos && gp + 2 < meta.size() && std::isdigit(static_cast<unsigned char>(meta[gp + 2]))) {
                pendingGroup = std::clamp(meta[gp + 2] - '0', 1, 4);
            }
            const size_t cp = meta.find("c=#");
            if (cp != std::string::npos && cp + 9 <= meta.size()) {
                pendingColor = static_cast<uint32_t>(std::strtoul(meta.substr(cp + 3, 6).c_str(), nullptr, 16));
            }
            const size_t op = meta.find("o=");
            if (op != std::string::npos) {
                pendingOutputs.clear();
                size_t endOp = meta.find(' ', op + 2);
                const std::string spec = (endOp == std::string::npos) ? meta.substr(op + 2) : meta.substr(op + 2, endOp - (op + 2));
                for (const auto& tok : SplitChar(spec, '/')) {
                    if (tok.rfind("note:", 0) == 0 || tok.rfind("note-hold:", 0) == 0) {
                        const size_t colon = tok.find(':');
                        auto nums = SplitChar(tok.substr(colon + 1), ',');
                        if (!nums.empty()) {
                            const int n = std::clamp(std::atoi(nums[0].c_str()), 0, 127);
                            const int v = (nums.size() >= 2) ? std::clamp(std::atoi(nums[1].c_str()), 1, 127) : 120;
                            pendingOutputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, n, v, 0});
                        }
                    } else if (tok.rfind("cc:", 0) == 0) {
                        auto nums = SplitChar(tok.substr(3), ',');
                        if (nums.size() >= 2) {
                            const int cc = std::clamp(std::atoi(nums[0].c_str()), 0, 127);
                            const int val = std::clamp(std::atoi(nums[1].c_str()), 0, 127);
                            pendingOutputs.push_back(ExprOutputEvent{ExprOutType::MidiCC, cc, val, 0});
                        }
                    } else if (!tok.empty() && tok[0] == '@') {
                        const int ch = std::clamp(std::atoi(tok.c_str() + 1), 1, 16);
                        pendingOutputs.push_back(ExprOutputEvent{ExprOutType::ChannelReroute, ch, 0, 0});
                    } else if (tok.rfind("program:", 0) == 0) {
                        const int pc = std::clamp(std::atoi(tok.c_str() + 8), 0, 127);
                        pendingOutputs.push_back(ExprOutputEvent{ExprOutType::ProgramChange, pc, 0, 0});
                    }
                }
            }
            continue;
        }
        if (line.rfind("//", 0) == 0) continue;

        if (line.rfind("Bank ", 0) == 0 || line.rfind("bank ", 0) == 0) {
            flushBank();
            std::istringstream iss(line);
            std::string kw;
            int msb = 64, lsb = 0;
            iss >> kw >> msb >> lsb;
            std::string bankName;
            std::getline(iss, bankName);
            bankName = Trim(bankName);
            if (!pendingBankName.empty()) bankName = pendingBankName;
            if (bankName.empty()) bankName = "Reabank " + std::to_string(msb) + "/" + std::to_string(lsb);
            cur.name = bankName;
            cur.category = pendingBankCategory.empty() ? "Reaticulate 库" : pendingBankCategory;
            cur.format = MapSourceFormat::ReaticulateReabank;
            cur.id = "reabank_" + SanitizeId(cur.category + "_" + bankName) + "_" + std::to_string(msb) + "_" + std::to_string(lsb);
            cur.builtIn = false;
            cur.bankMsb = std::clamp(msb, 0, 127);
            cur.bankLsb = std::clamp(lsb, 0, 127);
            hasBank = true;
            pendingBankName.clear();
            pendingGroup = 1;
            pendingOutputs.clear();
            continue;
        }

        if (hasBank && std::isdigit(static_cast<unsigned char>(line[0]))) {
            std::istringstream iss(line);
            int prog = 0;
            iss >> prog;
            std::string artName;
            std::getline(iss, artName);
            artName = Trim(artName);
            if (!artName.empty() && prog >= 0 && prog <= 127) {
                ArticulationSlot s;
                s.name = artName;
                s.program = prog;
                s.group = pendingGroup;
                s.colorRgb = pendingColor ? pendingColor : kPalette[cur.slots.size() % kPalette.size()];
                if (!pendingOutputs.empty()) {
                    s.outputs = pendingOutputs;
                } else {
                    s.outputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, std::clamp(24 + prog, 0, 127), 120, 0});
                }
                cur.slots.push_back(std::move(s));
                pendingOutputs.clear();
                pendingColor = kPalette[cur.slots.size() % kPalette.size()];
            }
        }
    }
    flushBank();
    return !outMaps.empty();
}

// ============================================================================
// 零延迟样本级实时转译 JSFX 自动生成与轨道前置部署
// ============================================================================
std::string JsfxFileNameForMap(const ExpressionMapDef& map) {
    return "RMF_ExprMap_" + SanitizeId(map.id) + ".jsfx";
}

bool GenerateMapTranslatorJsfx(const ExpressionMapDef& map) {
    if (!GetResourcePath) return false;
    const char* resPath = GetResourcePath();
    if (!resPath || !*resPath) return false;

    std::error_code ec;
    const auto dir = std::filesystem::path(Utf8ToWide(resPath)) / L"Effects" / L"RMF";
    std::filesystem::create_directories(dir, ec);
    const auto file = dir / Utf8ToWide(JsfxFileNameForMap(map));

    std::ofstream ofs(file, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;

    ofs << "desc:RMF Expression Map - " << map.name << "\n";
    ofs << "slider1:0<0," << (std::max)(1, static_cast<int>(map.slots.size()) - 1) << ",1>Active Slot\n\n";
    ofs << "@init\n";
    ofs << "bank_msb = -1; bank_lsb = -1; route_ch = -1;\n";
    ofs << "note_ch_map = 0;  // 0..127: outgoing channel per MIDI pitch\n";
    ofs << "ks_off_q = 256;   // pending keyswitch note-offs: (note, ch, countdown)\n";
    ofs << "ks_q_cnt = 0;\n";
    ofs << "ev_buf = 1024;    // per-block sorted MIDI queue: 5 slots (offset, prio, msg1, msg2, msg3)\n";
    ofs << "i = 0; loop(128, note_ch_map[i] = -1; i += 1;);\n\n";
    ofs << "function queue_ks(off, ch, note, vel) (\n";
    ofs << "  midisend(off, $x90 | ch, note, vel);\n";
    ofs << "  ks_q_cnt < 32 ? (\n";
    ofs << "    ks_off_q[ks_q_cnt * 3 + 0] = note;\n";
    ofs << "    ks_off_q[ks_q_cnt * 3 + 1] = ch;\n";
    ofs << "    ks_off_q[ks_q_cnt * 3 + 2] = 2;\n";
    ofs << "    ks_q_cnt += 1;\n";
    ofs << "  );\n";
    ofs << ");\n\n";
    ofs << "@block\n";
    ofs << "// 1. 释放之前触发的键位开关 Note-Off（零粘键）\n";
    ofs << "qi = 0;\n";
    ofs << "while (qi < ks_q_cnt) (\n";
    ofs << "  ks_off_q[qi * 3 + 2] -= 1;\n";
    ofs << "  ks_off_q[qi * 3 + 2] <= 0 ? (\n";
    ofs << "    midisend(0, $x80 | ks_off_q[qi * 3 + 1], ks_off_q[qi * 3 + 0], 0);\n";
    ofs << "    ks_q_cnt -= 1;\n";
    ofs << "    ks_off_q[qi * 3 + 0] = ks_off_q[ks_q_cnt * 3 + 0];\n";
    ofs << "    ks_off_q[qi * 3 + 1] = ks_off_q[ks_q_cnt * 3 + 1];\n";
    ofs << "    ks_off_q[qi * 3 + 2] = ks_off_q[ks_q_cnt * 3 + 2];\n";
    ofs << "  ) : (qi += 1;);\n";
    ofs << ");\n\n";
    ofs << "// 2. 收集本音频块全部 MIDI 事件并按 (offset, priority) 稳定排序：\n";
    ofs << "//    prio 0 = Bank/Program(CC0/CC32/PC)，prio 1 = 其他 CC，prio 2 = NoteOff，prio 3 = NoteOn\n";
    ofs << "//    确保同拍演奏法 100% 严格早于同拍音符到达音源！\n";
    ofs << "ev_cnt = 0;\n";
    ofs << "while (midirecv(offset, msg1, msg2, msg3)) (\n";
    ofs << "  ev_cnt < 512 ? (\n";
    ofs << "    st0 = msg1 & $xF0;\n";
    ofs << "    prio = (st0 == $xC0 || (st0 == $xB0 && (msg2 == 0 || msg2 == 32))) ? 0 :\n";
    ofs << "           (st0 == $x80 || (st0 == $x90 && msg3 == 0)) ? 2 :\n";
    ofs << "           (st0 == $x90) ? 3 : 1;\n";
    ofs << "    ev_buf[ev_cnt * 5 + 0] = offset;\n";
    ofs << "    ev_buf[ev_cnt * 5 + 1] = prio;\n";
    ofs << "    ev_buf[ev_cnt * 5 + 2] = msg1;\n";
    ofs << "    ev_buf[ev_cnt * 5 + 3] = msg2;\n";
    ofs << "    ev_buf[ev_cnt * 5 + 4] = msg3;\n";
    ofs << "    ev_cnt += 1;\n";
    ofs << "  ) : midisend(offset, msg1, msg2, msg3);\n";
    ofs << ");\n\n";
    ofs << "// 插入排序（保持同优先级原始顺序，典型块 1..16 事件耗时 <1us）\n";
    ofs << "si = 1;\n";
    ofs << "while (si < ev_cnt) (\n";
    ofs << "  k0 = ev_buf[si * 5 + 0]; k1 = ev_buf[si * 5 + 1]; k2 = ev_buf[si * 5 + 2]; k3 = ev_buf[si * 5 + 3]; k4 = ev_buf[si * 5 + 4];\n";
    ofs << "  sj = si - 1;\n";
    ofs << "  while (sj >= 0 && (ev_buf[sj * 5 + 0] > k0 || (ev_buf[sj * 5 + 0] == k0 && ev_buf[sj * 5 + 1] > k1))) (\n";
    ofs << "    ev_buf[(sj + 1) * 5 + 0] = ev_buf[sj * 5 + 0];\n";
    ofs << "    ev_buf[(sj + 1) * 5 + 1] = ev_buf[sj * 5 + 1];\n";
    ofs << "    ev_buf[(sj + 1) * 5 + 2] = ev_buf[sj * 5 + 2];\n";
    ofs << "    ev_buf[(sj + 1) * 5 + 3] = ev_buf[sj * 5 + 3];\n";
    ofs << "    ev_buf[(sj + 1) * 5 + 4] = ev_buf[sj * 5 + 4];\n";
    ofs << "    sj -= 1;\n";
    ofs << "  );\n";
    ofs << "  ev_buf[(sj + 1) * 5 + 0] = k0; ev_buf[(sj + 1) * 5 + 1] = k1; ev_buf[(sj + 1) * 5 + 2] = k2; ev_buf[(sj + 1) * 5 + 3] = k3; ev_buf[(sj + 1) * 5 + 4] = k4;\n";
    ofs << "  si += 1;\n";
    ofs << ");\n\n";
    ofs << "// 3. 按排序后顺序转译并发送（Keyswitch 取 max(0, offset-1)，若在 offset=0 触发则同点音符顺延 1 采样）\n";
    ofs << "last_ks_off = -1;\n";
    ofs << "ei = 0;\n";
    ofs << "while (ei < ev_cnt) (\n";
    ofs << "  offset = ev_buf[ei * 5 + 0];\n";
    ofs << "  msg1 = ev_buf[ei * 5 + 2]; msg2 = ev_buf[ei * 5 + 3]; msg3 = ev_buf[ei * 5 + 4];\n";
    ofs << "  status = msg1 & $xF0; ch = msg1 & $x0F; consumed = 0;\n";
    ofs << "  status == $xB0 && msg2 == 0 ? (\n";
    ofs << "    bank_msb = msg3; bank_msb == " << map.bankMsb << " ? consumed = 1;\n";
    ofs << "  ) : status == $xB0 && msg2 == 32 ? (\n";
    ofs << "    bank_lsb = msg3; bank_msb == " << map.bankMsb << " && bank_lsb == " << map.bankLsb << " ? consumed = 1;\n";
    ofs << "  ) : status == $xC0 ? (\n";
    ofs << "    (bank_msb == " << map.bankMsb << " && bank_lsb == " << map.bankLsb << ") || bank_msb < 0 ? (\n";
    ofs << "      prog = msg2; consumed = 1;\n";
    ofs << "      ks_off = max(0, offset - 1);\n";
    ofs << "      last_ks_off = ks_off;\n";
    for (size_t si = 0; si < map.slots.size(); ++si) {
        const auto& s = map.slots[si];
        ofs << "      prog == " << s.program << " ? (\n";
        ofs << "        slider1 = " << si << ";\n";
        for (const auto& o : s.outputs) {
            const std::string outChExpr = (o.channel >= 1 && o.channel <= 16)
                                              ? std::to_string(o.channel - 1)
                                              : std::string("ch");
            if (o.type == ExprOutType::KeyswitchNote) {
                ofs << "        queue_ks(ks_off, " << outChExpr << ", " << o.data1 << ", " << (std::max)(1, o.data2) << ");\n";
            } else if (o.type == ExprOutType::MidiCC) {
                ofs << "        midisend(ks_off, $xB0 | " << outChExpr << ", " << o.data1 << ", " << o.data2 << ");\n";
            } else if (o.type == ExprOutType::ChannelReroute) {
                ofs << "        route_ch = " << std::clamp(o.data1 - 1, 0, 15) << ";\n";
            } else if (o.type == ExprOutType::ProgramChange) {
                ofs << "        midisend(ks_off, $xC0 | " << outChExpr << ", " << o.data1 << ", 0);\n";
            }
        }
        ofs << "      );\n";
    }
    ofs << "    );\n";
    ofs << "  ) : (status == $x90 && msg3 > 0) ? (\n";
    ofs << "    out_ch = route_ch >= 0 ? route_ch : ch;\n";
    ofs << "    note_ch_map[msg2] = out_ch;\n";
    ofs << "    n_off = (last_ks_off >= 0 && offset <= last_ks_off) ? min(samplesblock - 1, last_ks_off + 1) : offset;\n";
    ofs << "    midisend(n_off, $x90 | out_ch, msg2, msg3); consumed = 1;\n";
    ofs << "  ) : (status == $x80 || (status == $x90 && msg3 == 0)) ? (\n";
    ofs << "    out_ch = note_ch_map[msg2] >= 0 ? note_ch_map[msg2] : (route_ch >= 0 ? route_ch : ch);\n";
    ofs << "    note_ch_map[msg2] = -1;\n";
    ofs << "    midisend(offset, status | out_ch, msg2, msg3); consumed = 1;\n";
    ofs << "  );\n";
    ofs << "  !consumed ? midisend(offset, msg1, msg2, msg3);\n";
    ofs << "  ei += 1;\n";
    ofs << ");\n";
    ofs.flush();
    return ofs.good();
}

void SyncTrackTranslatorJsfx(MediaTrack* tr, const ExpressionMapDef* map) {
    if (!tr || !TrackFX_GetCount || !TrackFX_GetFXName) return;

    if (TrackFX_Delete) {
        const int cnt = TrackFX_GetCount(tr);
        for (int i = cnt - 1; i >= 0; --i) {
            char nm[256] = {};
            if (TrackFX_GetFXName(tr, i, nm, static_cast<int>(sizeof(nm)))) {
                if (std::strstr(nm, "RMF Expression Map") != nullptr ||
                    std::strstr(nm, "RMF_ExprMap_") != nullptr) {
                    TrackFX_Delete(tr, i);
                }
            }
        }
    }

    if (!map || !TrackFX_AddByName) return;
    if (!GenerateMapTranslatorJsfx(*map)) return;

    const std::string fxQuery = "JS:RMF/" + JsfxFileNameForMap(*map);
    const int addedIdx = TrackFX_AddByName(tr, fxQuery.c_str(), false, -1);
    if (addedIdx > 0 && TrackFX_CopyToTrack) {
        TrackFX_CopyToTrack(tr, addedIdx, tr, 0, true);
    }
}

void AuditionArticulationSlot(const ArticulationSlot& slot) {
    if (!StuffMIDIMessage) return;
    for (const auto& o : slot.outputs) {
        const int ch = (o.channel >= 1 && o.channel <= 16) ? (o.channel - 1) : 0;
        if (o.type == ExprOutType::KeyswitchNote) {
            StuffMIDIMessage(0, 0x90 | ch, o.data1, (std::max)(1, o.data2));
            StuffMIDIMessage(0, 0x80 | ch, o.data1, 0);
        } else if (o.type == ExprOutType::MidiCC) {
            StuffMIDIMessage(0, 0xB0 | ch, o.data1, o.data2);
        } else if (o.type == ExprOutType::ProgramChange) {
            StuffMIDIMessage(0, 0xC0 | ch, o.data1, 0);
        }
    }
}

// ============================================================================
// MIDI Take 演奏法事件读写
// ============================================================================
std::vector<ActiveArticulationEvent> ReadTakeArticulations(MediaItem_Take* take, const ExpressionMapDef& map) {
    std::vector<ActiveArticulationEvent> out;
    if (!take || !MIDI_CountEvts || !MIDI_GetCC || !MIDI_GetProjTimeFromPPQPos) return out;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (ccCnt <= 0) return out;

    struct RawEvt {
        int idx;
        double ppq;
        int chanmsg;
        int chan;
        int msg2;
        int msg3;
    };
    std::vector<RawEvt> relevant;
    for (int i = 0; i < ccCnt; ++i) {
        bool sel = false, muted = false;
        double ppq = 0.0;
        int chanmsg = 0, chan = 0, msg2 = 0, msg3 = 0;
        if (!MIDI_GetCC(take, i, &sel, &muted, &ppq, &chanmsg, &chan, &msg2, &msg3)) continue;
        if (muted) continue;
        if ((chanmsg == 0xB0 && (msg2 == 0 || msg2 == 32)) || chanmsg == 0xC0) {
            relevant.push_back(RawEvt{i, ppq, chanmsg, chan, msg2, msg3});
        }
    }

    int curMsb = -1, curLsb = -1;
    int lastMsbIdx = -1, lastLsbIdx = -1;
    double lastMsbPpq = -1e9, lastLsbPpq = -1e9;

    for (const auto& ev : relevant) {
        if (ev.chanmsg == 0xB0 && ev.msg2 == 0) {
            curMsb = ev.msg3;
            lastMsbIdx = ev.idx;
            lastMsbPpq = ev.ppq;
        } else if (ev.chanmsg == 0xB0 && ev.msg2 == 32) {
            curLsb = ev.msg3;
            lastLsbIdx = ev.idx;
            lastLsbPpq = ev.ppq;
        } else if (ev.chanmsg == 0xC0) {
            const bool bankMatch = (curMsb < 0) || (curMsb == map.bankMsb && (curLsb < 0 || curLsb == map.bankLsb));
            if (!bankMatch) continue;
            int matchedSlot = -1;
            for (size_t si = 0; si < map.slots.size(); ++si) {
                if (map.slots[si].program == ev.msg2) {
                    matchedSlot = static_cast<int>(si);
                    break;
                }
            }
            if (matchedSlot < 0) continue;

            ActiveArticulationEvent ae;
            ae.ccIndexPc = ev.idx;
            if (std::abs(ev.ppq - lastMsbPpq) <= 2.0) ae.ccIndexMsb = lastMsbIdx;
            if (std::abs(ev.ppq - lastLsbPpq) <= 2.0) ae.ccIndexLsb = lastLsbIdx;
            ae.ppq = ev.ppq;
            ae.projTime = MIDI_GetProjTimeFromPPQPos(take, ev.ppq);
            ae.channel = ev.chan;
            ae.program = ev.msg2;
            ae.slotIdx = matchedSlot;
            ae.group = map.slots[static_cast<size_t>(matchedSlot)].group;
            out.push_back(ae);
        }
    }

    std::sort(out.begin(), out.end(), [](const ActiveArticulationEvent& a, const ActiveArticulationEvent& b) {
        return a.ppq < b.ppq;
    });
    return out;
}

void DeleteArticulationEvent(MediaItem_Take* take, const ActiveArticulationEvent& ae) {
    if (!take || !MIDI_DeleteCC) return;
    std::vector<int> indices;
    if (ae.ccIndexPc >= 0) indices.push_back(ae.ccIndexPc);
    if (ae.ccIndexLsb >= 0) indices.push_back(ae.ccIndexLsb);
    if (ae.ccIndexMsb >= 0) indices.push_back(ae.ccIndexMsb);
    std::sort(indices.rbegin(), indices.rend());
    indices.erase(std::unique(indices.begin(), indices.end()), indices.end());
    for (int idx : indices) MIDI_DeleteCC(take, idx);
    if (MIDI_Sort) MIDI_Sort(take);
}

void InsertArticulationAtTime(MediaItem_Take* take, const ExpressionMapDef& map, int slotIdx, double projTime) {
    if (!take || !MIDI_InsertCC || !MIDI_GetPPQPosFromProjTime) return;
    if (slotIdx < 0 || slotIdx >= static_cast<int>(map.slots.size())) return;

    const auto& slot = map.slots[static_cast<size_t>(slotIdx)];
    const double rawPpq = MIDI_GetPPQPosFromProjTime(take, projTime);
    // 亚 tick 微提前（-3 ticks ≈ 1.5ms）：叠加 JSFX 同块优先级排序，
    // 确保即便 Ample Guitar / Kontakt 等音源需要 1ms 键位切换前导，同拍首音也 100% 立即生效！
    const double ppq = (std::max)(0.0, rawPpq - 3.0);

    ScopedUndoBlock undo("RMF: 插入表达映射演奏法");
    const auto existing = ReadTakeArticulations(take, map);
    for (auto it = existing.rbegin(); it != existing.rend(); ++it) {
        if (it->group == slot.group && std::abs(it->ppq - ppq) <= 18.0) {
            DeleteArticulationEvent(take, *it);
        }
    }

    MIDI_InsertCC(take, false, false, ppq, 0xB0, 0, 0, map.bankMsb);
    MIDI_InsertCC(take, false, false, ppq, 0xB0, 0, 32, map.bankLsb);
    MIDI_InsertCC(take, false, false, ppq, 0xC0, 0, slot.program, 0);
    if (MIDI_Sort) MIDI_Sort(take);
    if (UpdateArrange) UpdateArrange();
}

// ============================================================================
// MIDI 编辑器几何与上下文辅助
// ============================================================================
HWND GetEditorHwnd(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.editorHwndOff <= 0) return nullptr;
    return *reinterpret_cast<HWND*>(reinterpret_cast<uint8_t*>(editor) + g_abi.editorHwndOff);
}

bool GetEditorContext(void* editor, MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTrack) noexcept {
    outTake = nullptr;
    outItem = nullptr;
    outTrack = nullptr;
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !MIDIEditor_GetTake) return false;
    outTake = MIDIEditor_GetTake(edHwnd);
    if (!outTake) return false;
    if (GetMediaItemTake_Item) outItem = GetMediaItemTake_Item(outTake);
    if (GetMediaItemTake_Track) outTrack = GetMediaItemTake_Track(outTake);
    return outTrack != nullptr;
}

void* GetCCLanePtr(void* editor, int laneIdx) noexcept {
    if (!editor || !g_abi.valid || laneIdx < 0) return nullptr;
    auto* base = reinterpret_cast<uint8_t*>(editor);
    const int listBytes = *reinterpret_cast<const int*>(base + g_abi.laneListSizeOff);
    const int count = listBytes / 8;
    if (laneIdx >= count) return nullptr;
    auto** arr = *reinterpret_cast<void***>(base + g_abi.laneListBufOff);
    return arr ? arr[laneIdx] : nullptr;
}

int GetCCLaneType(void* editor, int laneIdx) noexcept {
    void* p = GetCCLanePtr(editor, laneIdx);
    if (!p) return -999;
    return *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(p) + g_abi.laneTypeOff);
}

double ProjTimeToEditorX(void* editor, double projSec) noexcept {
    if (!editor || !g_abi.valid || !g_abi.projTimeToPixelX) return 0.0;
    return g_abi.projTimeToPixelX(editor, projSec);
}

double EditorXToProjTime(void* editor, double pxX) noexcept {
    if (!editor || !g_abi.valid) return 0.0;
    auto* base = reinterpret_cast<const uint8_t*>(editor);
    const int timebase = *reinterpret_cast<const int*>(base + g_abi.timebaseOff);
    const double leftEdge = *reinterpret_cast<const double*>(base + g_abi.leftEdgeOff);
    const double pxPerUnit = *reinterpret_cast<const double*>(base + g_abi.pxPerUnitOff);
    if (pxPerUnit <= 1e-9) return 0.0;
    const double unit = leftEdge + pxX / pxPerUnit;
    if ((timebase == 0 || timebase == 4) && g_abi.ppqToProjTime) {
        return g_abi.ppqToProjTime(editor, unit);
    }
    return unit;
}

double SnapTimeToGrid(double projTime, bool bypassSnap) noexcept {
    if (bypassSnap || !TimeMap2_timeToQN || !TimeMap2_QNToTime) return (std::max)(0.0, projTime);
    double gridDiv = 0.25;
    if (GetSetProjectGrid) {
        double d = 0.0;
        GetSetProjectGrid(nullptr, false, &d, nullptr, nullptr);
        if (d > 1e-4 && d <= 4.0) gridDiv = d * 4.0;
    }
    const double qn = TimeMap2_timeToQN(nullptr, projTime);
    const double snapped = std::round(qn / gridDiv) * gridDiv;
    return (std::max)(0.0, TimeMap2_QNToTime(nullptr, snapped));
}

bool IsExpressionMapLane(MediaTrack* tr, int laneType) noexcept {
    if (!tr || laneType == -1) return false;
    const LaneKey lk{GetTrackGuidStr(tr), laneType};
    if (g_optedOutExprLanes.count(lk) > 0) return false;
    if (g_explicitExprLanes.count(lk) > 0) return true;
    return laneType == g_detectedBankProgLaneType;
}

void InvalidateAllEditors() noexcept {
    for (auto& rec : g_editors) {
        if (rec.midiViewHwnd && IsWindow(rec.midiViewHwnd)) InvalidateRect(rec.midiViewHwnd, nullptr, FALSE);
        if (rec.pianoViewHwnd && IsWindow(rec.pianoViewHwnd)) InvalidateRect(rec.pianoViewHwnd, nullptr, FALSE);
    }
}

ExprEditorRecord* FindEditorRec(void* editor) noexcept {
    for (auto& rec : g_editors) {
        if (rec.editor == editor) return &rec;
    }
    return nullptr;
}

// ============================================================================
// 泳道行布局（支持 Ctrl+滚轮 缩放行高 20..48px、分组折叠与滚动条测算）
// ============================================================================
double GetEditorDpiScale(void* editor) noexcept {
    if (!editor || !g_abi.valid || g_abi.dpiScaleOff <= 0) return 1.0;
    const int raw = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(editor) + g_abi.dpiScaleOff);
    if (raw >= 128 && raw <= 1024) return static_cast<double>(raw) / 256.0;
    return 1.0;
}

int GetLaneDividerHeight(void* editor) noexcept {
    const double dpi = GetEditorDpiScale(editor);
    return (std::max)(9, static_cast<int>(std::lround(9.0 * dpi)));
}

int ResolveEditorRowHeight(void* editor, ExprEditorRecord* rec) noexcept {
    const double dpi = GetEditorDpiScale(editor);
    const int defH = std::clamp(static_cast<int>(std::lround(28.0 * dpi)), 24, 52);
    if (rec) {
        if (rec->rowHeight <= 0) rec->rowHeight = defH;
        return std::clamp(rec->rowHeight, 22, 72);
    }
    return defH;
}

std::vector<LaneRowLayout> BuildLaneRowLayouts(
    const ExpressionMapDef& map, int laneTopY, int laneH, int divH, int summaryH,
    int scrollRow, int rowHeight, uint32_t collapsedMask, int* outTotalLogicalRows = nullptr) {
    std::vector<LaneRowLayout> rows;
    const int contentTop = laneTopY + divH + summaryH;
    const int contentBot = laneTopY + laneH;
    const int clampedRowH = std::clamp(rowHeight, 22, 72);
    const int hdrH = std::clamp(clampedRowH - 6, 20, 36);

    std::vector<LaneRowLayout> logical;
    for (int grp = 1; grp <= 4; ++grp) {
        std::vector<int> grpSlots;
        for (size_t i = 0; i < map.slots.size(); ++i) {
            if (map.slots[i].group == grp) grpSlots.push_back(static_cast<int>(i));
        }
        if (grpSlots.empty()) continue;
        const bool isCollapsed = ((collapsedMask >> (grp - 1)) & 1u) != 0;
        LaneRowLayout hdr;
        hdr.isGroupHeader = true;
        hdr.collapsed = isCollapsed;
        hdr.group = grp;
        hdr.height = hdrH;
        logical.push_back(hdr);
        if (!isCollapsed) {
            for (int si : grpSlots) {
                LaneRowLayout r;
                r.isGroupHeader = false;
                r.group = grp;
                r.slotIdx = si;
                r.height = clampedRowH;
                logical.push_back(r);
            }
        }
    }

    if (outTotalLogicalRows) *outTotalLogicalRows = static_cast<int>(logical.size());
    if (contentBot <= contentTop + 12) return rows;

    const int maxStart = (std::max)(0, static_cast<int>(logical.size()) - 1);
    const int startIdx = std::clamp(scrollRow, 0, maxStart);
    int curY = contentTop;
    for (int i = startIdx; i < static_cast<int>(logical.size()); ++i) {
        if (curY >= contentBot) break;
        LaneRowLayout item = logical[static_cast<size_t>(i)];
        item.topY = curY;
        rows.push_back(item);
        curY += item.height;
    }
    return rows;
}

// ============================================================================
// 原生 LICE 渲染：高可读性、支持垂直缩放的 Cubase 风格同级表达映射通道
// ============================================================================
void DrawLiceText(void* bm, const std::string& text, int x, int y, int w, int h, uint32_t color,
                  UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS) noexcept {
    if (!g_lice.TextReady() || !g_liceFont || text.empty() || w <= 2 || h <= 2) return;
    g_lice.setTextColor(g_liceFont, color);
    RECT rc{x, y, x + w, y + h};
    g_lice.drawText(g_liceFont, bm, text.c_str(), static_cast<int>(text.size()), &rc, flags);
}

void DrawLiceRectOutline(void* bm, int x, int y, int w, int h, uint32_t color, float alpha = 1.0f) noexcept {
    if (w <= 1 || h <= 1) return;
    g_lice.fillRect(bm, x, y, w, 1, color, alpha, 0);
    g_lice.fillRect(bm, x, y + h - 1, w, 1, color, alpha, 0);
    g_lice.fillRect(bm, x, y, 1, h, color, alpha, 0);
    g_lice.fillRect(bm, x + w - 1, y, 1, h, color, alpha, 0);
}

void RenderExpressionMapLane(
    void* editor, void* liceBmp, int viewW, int laneTopY, int laneH,
    MediaItem_Take* take, MediaItem* item, MediaTrack* tr) {
    if (!g_lice.Ready() || laneH < 24 || viewW < 40) return;

    ExprEditorRecord* rec = FindEditorRec(editor);
    const double dpi = GetEditorDpiScale(editor);
    const int divH = GetLaneDividerHeight(editor);
    const int rowH = ResolveEditorRowHeight(editor, rec);
    const int sumH = std::clamp(static_cast<int>(std::lround(26.0 * dpi)), 24, 42);
    const int fontPx = std::clamp((rowH * 14) / 28, 13, 24);
    EnsureLiceFont(fontPx);

    // 1. 保留顶部 divH（~9*dpi px）给 REAPER 原生分隔条拖拽调高，绝不覆盖！
    const int bodyTop = laneTopY + divH;
    const int bodyH = laneH - divH;
    if (bodyH < 20) return;

    g_lice.fillRect(liceBmp, 0, bodyTop, viewW, bodyH, LiceRgb(228, 229, 232), 1.0f, 0);

    // 垂直小节/拍网格线
    if (TimeMap2_timeToBeats && TimeMap2_beatsToTime) {
        const double tLeft = (std::max)(0.0, EditorXToProjTime(editor, 0.0));
        const double tRight = EditorXToProjTime(editor, static_cast<double>(viewW));
        int measL = 0, measR = 0;
        TimeMap2_timeToBeats(nullptr, tLeft, &measL, nullptr, nullptr, nullptr);
        TimeMap2_timeToBeats(nullptr, tRight, &measR, nullptr, nullptr, nullptr);
        const int span = std::clamp(measR - measL + 2, 1, 256);
        for (int m = (std::max)(0, measL - 1); m <= measL + span; ++m) {
            const double tm = TimeMap2_beatsToTime(nullptr, 0.0, &m);
            const int mx = static_cast<int>(std::lround(ProjTimeToEditorX(editor, tm)));
            if (mx >= 0 && mx < viewW) {
                g_lice.fillRect(liceBmp, mx, bodyTop, 1, bodyH, LiceRgb(182, 185, 190), 1.0f, 0);
            }
            for (int b = 1; b < 4; ++b) {
                const double tb = TimeMap2_beatsToTime(nullptr, static_cast<double>(b), &m);
                const int bx = static_cast<int>(std::lround(ProjTimeToEditorX(editor, tb)));
                if (bx >= 0 && bx < viewW) {
                    g_lice.fillRect(liceBmp, bx, bodyTop, 1, bodyH, LiceRgb(208, 211, 216), 1.0f, 0);
                }
            }
        }
    }

    const int sumY = bodyTop;

    const ExpressionMapDef* map = GetTrackBoundMap(tr);
    if (!map) {
        g_lice.fillRect(liceBmp, 0, sumY, viewW, sumH, LiceRgb(142, 146, 152), 1.0f, 0);
        DrawLiceText(liceBmp, "声音插槽", 10, sumY, static_cast<int>(std::lround(120.0 * dpi)), sumH, LiceRgb(248, 249, 252));

        const int bw = (std::min)(viewW - 32, static_cast<int>(std::lround(168.0 * dpi)));
        const int bh = static_cast<int>(std::lround(30.0 * dpi));
        const int bx = (viewW - bw) / 2;
        const int by = laneTopY + (std::max)(sumH + 12, (laneH - bh) / 2);
        g_lice.fillRect(liceBmp, bx, by, bw, bh, LiceRgb(50, 54, 60), 0.94f, 0);
        DrawLiceRectOutline(liceBmp, bx, by, bw, bh, LiceRgb(92, 158, 232), 0.95f);
        DrawLiceText(liceBmp,
                     "绑定表达映射...",
                     bx + 10, by, bw - 20, bh, LiceRgb(242, 246, 252),
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        return;
    }

    const auto events = ReadTakeArticulations(take, *map);
    double itemEndSec = EditorXToProjTime(editor, static_cast<double>(viewW));
    if (item && GetMediaItemInfo_Value) {
        const double pos = GetMediaItemInfo_Value(item, "D_POSITION");
        const double len = GetMediaItemInfo_Value(item, "D_LENGTH");
        if (len > 0.01) itemEndSec = pos + len;
    }

    g_lice.fillRect(liceBmp, 0, sumY, viewW, sumH, LiceRgb(136, 140, 148), 1.0f, 0);
    const std::string hdrLabel = map->name;
    const int hdrPillW = std::clamp(EstimateUtf8DisplayWidthPx(hdrLabel, fontPx) + 28, 96, 280);
    g_lice.fillRect(liceBmp, 6, sumY + 3, hdrPillW, sumH - 6, LiceRgb(66, 70, 78), 1.0f, 0);
    DrawLiceText(liceBmp, hdrLabel, 14, sumY + 2, hdrPillW - 14, sumH - 4, LiceRgb(248, 250, 254));

    // 右上角直接可点的缩放按钮（− / +）
    const int btnSize = (std::max)(18, sumH - 6);
    const int btnY = sumY + (sumH - btnSize) / 2;
    const int zoomInX = viewW - btnSize - 10;
    const int zoomOutX = zoomInX - btnSize - 6;
    if (rec) {
        rec->zoomOutRc = RECT{zoomOutX, btnY, zoomOutX + btnSize, btnY + btnSize};
        rec->zoomInRc = RECT{zoomInX, btnY, zoomInX + btnSize, btnY + btnSize};
    }

    std::vector<ActiveArticulationEvent> primaryEvts;
    for (const auto& ev : events) {
        if (ev.group == 1) primaryEvts.push_back(ev);
    }
    if (primaryEvts.empty()) primaryEvts = events;

    // 视觉上将 -3 ticks 微提前对齐回节拍线，保证与同拍音符齐平美观
    auto visualProjTime = [&](const ActiveArticulationEvent& ev) -> double {
        if (take && MIDI_GetProjTimeFromPPQPos) {
            const double snappedPpq = std::round(ev.ppq / 120.0) * 120.0;
            if (snappedPpq > ev.ppq && (snappedPpq - ev.ppq) <= 5.0) {
                return MIDI_GetProjTimeFromPPQPos(take, snappedPpq);
            }
        }
        return ev.projTime;
    };

    const int sumClipRight = zoomOutX - 8;
    for (size_t i = 0; i < primaryEvts.size(); ++i) {
        const auto& ev = primaryEvts[i];
        const double startT = visualProjTime(ev);
        const double endT = (i + 1 < primaryEvts.size()) ? visualProjTime(primaryEvts[i + 1]) : itemEndSec;
        int x1 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, startT)));
        int x2 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, endT)));
        x1 = std::clamp(x1, hdrPillW + 12, sumClipRight);
        x2 = std::clamp(x2, x1 + 8, sumClipRight);
        if (x2 <= hdrPillW + 12 || x1 >= sumClipRight) continue;

        const auto& slot = map->slots[static_cast<size_t>(ev.slotIdx)];
        g_lice.fillRect(liceBmp, x1, sumY + 3, x2 - x1 - 1, sumH - 6, RgbToLice(slot.colorRgb), 0.96f, 0);
        DrawLiceRectOutline(liceBmp, x1, sumY + 3, x2 - x1 - 1, sumH - 6, LiceRgb(32, 42, 52), 0.90f);
        if (x2 - x1 > 24) {
            DrawLiceText(liceBmp, slot.name, x1 + 6, sumY + 2, x2 - x1 - 12, sumH - 4, LiceRgb(20, 26, 32));
        }
    }

    // 绘制右上角 − / + 行高缩放按钮
    g_lice.fillRect(liceBmp, zoomOutX, btnY, btnSize, btnSize, LiceRgb(66, 70, 78), 0.95f, 0);
    DrawLiceRectOutline(liceBmp, zoomOutX, btnY, btnSize, btnSize, LiceRgb(186, 192, 200), 0.7f);
    DrawLiceText(liceBmp, "-", zoomOutX, btnY - 1, btnSize, btnSize, LiceRgb(248, 250, 252), DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    g_lice.fillRect(liceBmp, zoomInX, btnY, btnSize, btnSize, LiceRgb(66, 70, 78), 0.95f, 0);
    DrawLiceRectOutline(liceBmp, zoomInX, btnY, btnSize, btnSize, LiceRgb(186, 192, 200), 0.7f);
    DrawLiceText(liceBmp, "+", zoomInX, btnY - 1, btnSize, btnSize, LiceRgb(248, 250, 252), DT_CENTER | DT_VCENTER | DT_SINGLELINE);

    // 3. 分组泳道（支持行高缩放与分组折叠）
    const int scrollRow = rec ? rec->scrollRow : 0;
    const int hoverSlot = rec ? rec->hoverSlotIdx : -1;
    const uint32_t collapsedMask = rec ? rec->collapsedGroupMask : 0;
    int totalLogicalRows = 0;
    const auto rows = BuildLaneRowLayouts(*map, laneTopY, laneH, divH, sumH, scrollRow, rowH, collapsedMask, &totalLogicalRows);

    // 淡粉红活跃区间底衬
    if (!primaryEvts.empty()) {
        const int actX1 = std::clamp(static_cast<int>(std::lround(ProjTimeToEditorX(editor, visualProjTime(primaryEvts.front())))), 0, viewW - 8);
        const int actX2 = std::clamp(static_cast<int>(std::lround(ProjTimeToEditorX(editor, itemEndSec))), actX1, viewW - 8);
        if (actX2 > actX1) {
            g_lice.fillRect(liceBmp, actX1, sumY + sumH, actX2 - actX1, laneTopY + laneH - (sumY + sumH),
                            LiceRgb(210, 145, 152), 0.13f, 0);
        }
    }

    for (const auto& row : rows) {
        if (row.topY >= laneTopY + laneH) break;
        const int rh = (std::min)(row.height, laneTopY + laneH - row.topY);
        if (rh <= 4) continue;

        if (row.isGroupHeader) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW - 8, rh, LiceRgb(168, 172, 178), 1.0f, 0);
            g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW - 8, 1, LiceRgb(132, 136, 142), 1.0f, 0);
            char gbuf[48] = {};
            snprintf(gbuf, sizeof(gbuf), "%s 分组 %d", row.collapsed ? "▶" : "▼", row.group);
            const int gw = (std::max)(140, EstimateUtf8DisplayWidthPx(gbuf, fontPx) + 24);
            DrawLiceText(liceBmp, gbuf, 10, row.topY, gw, rh, LiceRgb(32, 36, 42));
            continue;
        }

        const auto& slot = map->slots[static_cast<size_t>(row.slotIdx)];
        if (row.slotIdx == hoverSlot) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW - 8, rh, LiceRgb(82, 148, 224), 0.14f, 0);
        }
        g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW - 8, 1, LiceRgb(202, 205, 210), 1.0f, 0);

        // 绘制持续演奏法块
        std::vector<ActiveArticulationEvent> grpEvts;
        for (const auto& ev : events) {
            if (ev.group == row.group) grpEvts.push_back(ev);
        }
        for (size_t i = 0; i < grpEvts.size(); ++i) {
            if (grpEvts[i].slotIdx != row.slotIdx) continue;
            const double startT = visualProjTime(grpEvts[i]);
            const double endT = (i + 1 < grpEvts.size()) ? visualProjTime(grpEvts[i + 1]) : itemEndSec;
            int x1 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, startT)));
            int x2 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, endT)));
            x1 = std::clamp(x1, 0, viewW - 8);
            x2 = std::clamp(x2, x1 + 10, viewW - 8);
            if (x2 <= 0 || x1 >= viewW - 8) continue;

            g_lice.fillRect(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, RgbToLice(slot.colorRgb), 0.76f, 0);
            g_lice.fillRect(liceBmp, x1, row.topY + 2, 4, rh - 4, RgbToLice(slot.colorRgb), 1.0f, 0);
            DrawLiceRectOutline(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, LiceRgb(42, 52, 60), 0.92f);
            if (x2 - x1 > 26) {
                DrawLiceText(liceBmp, slot.name, x1 + 8, row.topY + 2, x2 - x1 - 12, rh - 4, LiceRgb(20, 26, 32));
            }
        }

        // 左侧高可读性水平徽章（含完整名称 + 键位提示，零截断！）
        const std::string hint = FormatSlotShortHint(slot);
        const std::string pillText = hint.empty() ? slot.name : (slot.name + "  " + hint);
        const int pillW = std::clamp(EstimateUtf8DisplayWidthPx(pillText, fontPx) + 26, 84, 300);
        const int pillH = (std::max)(18, rh - 6);
        const int pillY = row.topY + (rh - pillH) / 2;
        g_lice.fillRect(liceBmp, 6, pillY, pillW, pillH, LiceRgb(60, 64, 72), 0.94f, 0);
        g_lice.fillRect(liceBmp, 6, pillY, 4, pillH, RgbToLice(slot.colorRgb), 1.0f, 0);
        DrawLiceRectOutline(liceBmp, 6, pillY, pillW, pillH, LiceRgb(40, 44, 50), 0.78f);
        DrawLiceText(liceBmp, pillText, 14, pillY, pillW - 12, pillH, LiceRgb(248, 250, 254));
    }

    // 右侧细滚动条指示器（直观提示滚轮可翻页 + Ctrl+滚轮缩放）
    const int contentTop = sumY + sumH;
    const int contentH = (std::max)(1, laneTopY + laneH - contentTop);
    if (totalLogicalRows > static_cast<int>(rows.size()) && totalLogicalRows > 0) {
        g_lice.fillRect(liceBmp, viewW - 7, contentTop, 7, contentH, LiceRgb(198, 200, 205), 0.9f, 0);
        const int thumbH = (std::max)(18, (contentH * static_cast<int>(rows.size())) / totalLogicalRows);
        const int maxScroll = (std::max)(1, totalLogicalRows - static_cast<int>(rows.size()));
        const int thumbY = contentTop + ((contentH - thumbH) * std::clamp(scrollRow, 0, maxScroll)) / maxScroll;
        g_lice.fillRect(liceBmp, viewW - 6, thumbY, 5, thumbH, LiceRgb(96, 102, 112), 0.95f, 0);
    }

    // 4. 播放线完全交由 REAPER 原生在 DrawAllEvents 之后于离屏 LICE 统一绘制，避免错相双线
}

// ============================================================================
// 原生 Win32 表达映射管理器（100% Native REAPER 控件 + 双格式分离 + 海量检索）
// ============================================================================
void OpenSetupWindow();
void TriggerImportDialog(bool isCubase);
void TriggerBatchFolderImport();
void RefreshManagerAll();
void RefreshSlotsList();
void RefreshInspectorControls();

ExpressionMapDef* CurrentSelectedMap() noexcept {
    if (g_maps.empty()) return nullptr;
    g_ui.selectedMapIdx = std::clamp(g_ui.selectedMapIdx, 0, static_cast<int>(g_maps.size()) - 1);
    return &g_maps[static_cast<size_t>(g_ui.selectedMapIdx)];
}

ArticulationSlot* CurrentSelectedSlot() noexcept {
    ExpressionMapDef* m = CurrentSelectedMap();
    if (!m || m->slots.empty()) return nullptr;
    g_ui.selectedSlotIdx = std::clamp(g_ui.selectedSlotIdx, 0, static_cast<int>(m->slots.size()) - 1);
    return &m->slots[static_cast<size_t>(g_ui.selectedSlotIdx)];
}

void PopulateCategoryFilter() {
    if (!g_ui.cmbCategory) return;
    const int curSel = static_cast<int>(SendMessageW(g_ui.cmbCategory, CB_GETCURSEL, 0, 0));
    std::wstring prevText;
    if (curSel > 0) {
        wchar_t buf[256] = {};
        SendMessageW(g_ui.cmbCategory, CB_GETLBTEXT, static_cast<WPARAM>(curSel), reinterpret_cast<LPARAM>(buf));
        prevText = buf;
    }

    std::set<std::string> cats;
    for (const auto& m : g_maps) {
        if (!m.category.empty()) cats.insert(m.category);
    }

    SendMessageW(g_ui.cmbCategory, CB_RESETCONTENT, 0, 0);
    SendMessageW(g_ui.cmbCategory, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"全部分类"));
    int restoreIdx = 0;
    int idx = 1;
    for (const auto& c : cats) {
        const std::wstring wc = Utf8ToWide(c);
        SendMessageW(g_ui.cmbCategory, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(wc.c_str()));
        if (!prevText.empty() && wc == prevText) restoreIdx = idx;
        ++idx;
    }
    SendMessageW(g_ui.cmbCategory, CB_SETCURSEL, static_cast<WPARAM>(restoreIdx), 0);
}

void RefreshMapsList() {
    if (!g_ui.lvMaps) return;
    g_ui.updatingControls = true;

    wchar_t qBuf[256] = {};
    if (g_ui.editSearch) GetWindowTextW(g_ui.editSearch, qBuf, 256);
    const std::string query = ToLowerAscii(Trim(WideToUtf8(qBuf)));

    const int fmtSel = g_ui.cmbFormat ? static_cast<int>(SendMessageW(g_ui.cmbFormat, CB_GETCURSEL, 0, 0)) : 0;
    std::string catFilter;
    if (g_ui.cmbCategory) {
        const int cs = static_cast<int>(SendMessageW(g_ui.cmbCategory, CB_GETCURSEL, 0, 0));
        if (cs > 0) {
            wchar_t cb[256] = {};
            SendMessageW(g_ui.cmbCategory, CB_GETLBTEXT, static_cast<WPARAM>(cs), reinterpret_cast<LPARAM>(cb));
            catFilter = WideToUtf8(cb);
        }
    }

    MediaTrack* curTr = GetActiveTargetTrack();
    const ExpressionMapDef* boundMap = GetTrackBoundMap(curTr);

    g_ui.filteredMapIndices.clear();
    ListView_DeleteAllItems(g_ui.lvMaps);

    int rowToSelect = -1;
    for (int i = 0; i < static_cast<int>(g_maps.size()); ++i) {
        const auto& m = g_maps[static_cast<size_t>(i)];
        // 格式筛选：0=全部, 1=Cubase, 2=Reabank, 3=内置, 4=自定义
        if (fmtSel == 1 && m.format != MapSourceFormat::CubaseExpressionMap) continue;
        if (fmtSel == 2 && m.format != MapSourceFormat::ReaticulateReabank) continue;
        if (fmtSel == 3 && m.format != MapSourceFormat::BuiltIn) continue;
        if (fmtSel == 4 && m.format != MapSourceFormat::Custom) continue;
        if (!catFilter.empty() && m.category != catFilter) continue;
        if (!query.empty()) {
            const std::string hay = ToLowerAscii(m.name + " " + m.category + " " + FormatShortName(m.format));
            if (hay.find(query) == std::string::npos) continue;
        }

        const int row = static_cast<int>(g_ui.filteredMapIndices.size());
        g_ui.filteredMapIndices.push_back(i);
        if (i == g_ui.selectedMapIdx) rowToSelect = row;

        const bool isBound = (boundMap && boundMap->id == m.id);
        std::wstring wName = (isBound ? L"★ " : L"") + Utf8ToWide(m.name);
        std::wstring wFmt = Utf8ToWide(FormatShortName(m.format));
        std::wstring wCat = Utf8ToWide(m.category);
        std::wstring wCnt = std::to_wstring(m.slots.size());

        LVITEMW lvi{};
        lvi.mask = LVIF_TEXT;
        lvi.iItem = row;
        lvi.pszText = wName.data();
        ListView_InsertItem(g_ui.lvMaps, &lvi);
        ListView_SetItemText(g_ui.lvMaps, row, 1, wFmt.data());
        ListView_SetItemText(g_ui.lvMaps, row, 2, wCat.data());
        ListView_SetItemText(g_ui.lvMaps, row, 3, wCnt.data());
    }

    if (rowToSelect < 0 && !g_ui.filteredMapIndices.empty()) {
        rowToSelect = 0;
        g_ui.selectedMapIdx = g_ui.filteredMapIndices[0];
    }
    if (rowToSelect >= 0) {
        ListView_SetItemState(g_ui.lvMaps, rowToSelect, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        ListView_EnsureVisible(g_ui.lvMaps, rowToSelect, FALSE);
    }

    if (g_ui.lblTrack) {
        std::string hdr = GetTrackDisplayName(curTr) + "  ·  " + (boundMap ? boundMap->name : "未绑定");
        SetWindowTextW(g_ui.lblTrack, Utf8ToWide(hdr).c_str());
    }

    const ExpressionMapDef* selMap = CurrentSelectedMap();
    if (g_ui.btnMapDel) {
        EnableWindow(g_ui.btnMapDel, selMap && !selMap->builtIn && g_maps.size() > 1);
    }

    g_ui.updatingControls = false;
}

void RefreshSlotsList() {
    if (!g_ui.lvSlots) return;
    g_ui.updatingControls = true;
    ListView_DeleteAllItems(g_ui.lvSlots);

    ExpressionMapDef* m = CurrentSelectedMap();
    if (m) {
        for (int i = 0; i < static_cast<int>(m->slots.size()); ++i) {
            const auto& s = m->slots[static_cast<size_t>(i)];
            std::wstring wName = L"   " + Utf8ToWide(s.name); // 左侧留 12px 给 NM_CUSTOMDRAW 颜色条
            std::wstring wGrp = L"组 " + std::to_wstring(s.group);
            std::wstring wMode = s.isAttribute ? L"属性" : L"方向";
            std::wstring wTrig = Utf8ToWide(FormatSlotTriggerSummary(s));

            LVITEMW lvi{};
            lvi.mask = LVIF_TEXT;
            lvi.iItem = i;
            lvi.pszText = wName.data();
            ListView_InsertItem(g_ui.lvSlots, &lvi);
            ListView_SetItemText(g_ui.lvSlots, i, 1, wGrp.data());
            ListView_SetItemText(g_ui.lvSlots, i, 2, wMode.data());
            ListView_SetItemText(g_ui.lvSlots, i, 3, wTrig.data());
        }
        if (!m->slots.empty()) {
            g_ui.selectedSlotIdx = std::clamp(g_ui.selectedSlotIdx, 0, static_cast<int>(m->slots.size()) - 1);
            ListView_SetItemState(g_ui.lvSlots, g_ui.selectedSlotIdx, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
            ListView_EnsureVisible(g_ui.lvSlots, g_ui.selectedSlotIdx, FALSE);
        }
    }
    g_ui.updatingControls = false;
    if (g_ui.pianoCtrl) InvalidateRect(g_ui.pianoCtrl, nullptr, FALSE);
}

void RepopulateData1Combo(ExprOutType type, int currentVal) {
    if (!g_ui.cmbData1) return;
    SendMessageW(g_ui.cmbData1, CB_RESETCONTENT, 0, 0);
    if (type == ExprOutType::KeyswitchNote) {
        for (int n = 0; n < 128; ++n) {
            const std::wstring item = Utf8ToWide(MidiNoteToCubaseName(n) + "  (" + std::to_string(n) + ")");
            SendMessageW(g_ui.cmbData1, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
        }
        SendMessageW(g_ui.cmbData1, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(currentVal, 0, 127)), 0);
        SetWindowTextW(g_ui.lblData1, L"键位音符");
        SetWindowTextW(g_ui.lblData2, L"力度");
    } else if (type == ExprOutType::MidiCC) {
        for (int c = 0; c < 128; ++c) {
            const std::wstring item = L"CC " + std::to_wstring(c);
            SendMessageW(g_ui.cmbData1, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
        }
        SendMessageW(g_ui.cmbData1, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(currentVal, 0, 127)), 0);
        SetWindowTextW(g_ui.lblData1, L"CC 编号");
        SetWindowTextW(g_ui.lblData2, L"数值");
    } else if (type == ExprOutType::ChannelReroute) {
        for (int ch = 1; ch <= 16; ++ch) {
            const std::wstring item = L"CH " + std::to_wstring(ch);
            SendMessageW(g_ui.cmbData1, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
        }
        SendMessageW(g_ui.cmbData1, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(currentVal - 1, 0, 15)), 0);
        SetWindowTextW(g_ui.lblData1, L"目标通道");
        SetWindowTextW(g_ui.lblData2, L"数值");
    } else {
        for (int pc = 0; pc < 128; ++pc) {
            const std::wstring item = L"PC " + std::to_wstring(pc);
            SendMessageW(g_ui.cmbData1, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
        }
        SendMessageW(g_ui.cmbData1, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(currentVal, 0, 127)), 0);
        SetWindowTextW(g_ui.lblData1, L"Program");
        SetWindowTextW(g_ui.lblData2, L"数值");
    }
}

void RefreshInspectorControls() {
    g_ui.updatingControls = true;
    ArticulationSlot* s = CurrentSelectedSlot();
    const bool hasSlot = (s != nullptr);

    EnableWindow(g_ui.editSlotName, hasSlot);
    EnableWindow(g_ui.cmbSlotGroup, hasSlot);
    EnableWindow(g_ui.cmbSlotMode, hasSlot);
    EnableWindow(g_ui.cmbOutType, hasSlot);
    EnableWindow(g_ui.cmbData1, hasSlot);
    EnableWindow(g_ui.editData2, hasSlot);
    EnableWindow(g_ui.cmbOutCh, hasSlot);

    if (s) {
        if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
        const auto& ev = s->outputs.front();
        SetWindowTextW(g_ui.editSlotName, Utf8ToWide(s->name).c_str());
        SendMessageW(g_ui.cmbSlotGroup, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(s->group - 1, 0, 3)), 0);
        SendMessageW(g_ui.cmbSlotMode, CB_SETCURSEL, static_cast<WPARAM>(s->isAttribute ? 1 : 0), 0);
        SendMessageW(g_ui.cmbOutType, CB_SETCURSEL, static_cast<WPARAM>(static_cast<int>(ev.type)), 0);
        RepopulateData1Combo(ev.type, ev.data1);
        SetWindowTextW(g_ui.editData2, std::to_wstring(ev.data2).c_str());
        const bool needData2 = (ev.type == ExprOutType::KeyswitchNote || ev.type == ExprOutType::MidiCC);
        EnableWindow(g_ui.editData2, needData2);
        EnableWindow(g_ui.btnD2_64, needData2);
        EnableWindow(g_ui.btnD2_100, needData2);
        EnableWindow(g_ui.btnD2_120, needData2);
        EnableWindow(g_ui.btnD2_127, needData2);
        SendMessageW(g_ui.cmbOutCh, CB_SETCURSEL, static_cast<WPARAM>(std::clamp(ev.channel, 0, 16)), 0);
    }
    if (g_ui.btnSlotUp) EnableWindow(g_ui.btnSlotUp, hasSlot && g_ui.selectedSlotIdx > 0);
    if (g_ui.btnSlotDown) {
        const ExpressionMapDef* m = CurrentSelectedMap();
        EnableWindow(g_ui.btnSlotDown, hasSlot && m && g_ui.selectedSlotIdx + 1 < static_cast<int>(m->slots.size()));
    }
    if (g_ui.btnSlotDel) {
        const ExpressionMapDef* m = CurrentSelectedMap();
        EnableWindow(g_ui.btnSlotDel, m && m->slots.size() > 1);
    }

    g_ui.updatingControls = false;
    if (g_ui.pianoCtrl) InvalidateRect(g_ui.pianoCtrl, nullptr, FALSE);
}

void RefreshManagerAll() {
    PopulateCategoryFilter();
    RefreshMapsList();
    RefreshSlotsList();
    RefreshInspectorControls();
}

void BindSelectedMapToCurrentTrack() {
    ExpressionMapDef* m = CurrentSelectedMap();
    MediaTrack* tr = GetActiveTargetTrack();
    if (!m || !tr) {
        if (ShowMessageBox) ShowMessageBox("请先选中一条轨道。", "表达映射", 0);
        return;
    }
    const std::string guid = GetTrackGuidStr(tr);
    if (guid.empty()) return;
    g_trackToMapId[guid] = m->id;
    SaveProjectBindings();
    SyncTrackTranslatorJsfx(tr, m);
    InvalidateAllEditors();
    RefreshMapsList();
}

// ============================================================================
// 底部 2 八度交互键位迷你钢琴控件
// ============================================================================
LRESULT CALLBACK PianoCtrlProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    static constexpr int kWhiteOff[7] = {0, 2, 4, 5, 7, 9, 11};
    static constexpr int kBlackAfter[7] = {1, 3, -1, 6, 8, 10, -1};

    auto hitTestNote = [&](POINT pt) -> int {
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int W = rc.right;
        const int H = rc.bottom;
        if (W < 40 || H < 20) return -1;
        const int baseNote = std::clamp(g_ui.pianoBaseOctave * 12, 0, 104);
        const double whiteW = static_cast<double>(W) / 14.0;
        // 先测黑键
        for (int wi = 0; wi < 14; ++wi) {
            const int blk = kBlackAfter[wi % 7];
            if (blk < 0) continue;
            const int note = baseNote + (wi / 7) * 12 + blk;
            if (note > 127) continue;
            const int cx = static_cast<int>(std::lround((wi + 1) * whiteW));
            const int bw = (std::max)(8, static_cast<int>(std::lround(whiteW * 0.62)));
            RECT kr{cx - bw / 2, 0, cx + bw / 2, static_cast<int>(H * 0.60)};
            if (PtInRect(&kr, pt)) return note;
        }
        // 再测白键
        const int wi = std::clamp(static_cast<int>(pt.x / whiteW), 0, 13);
        const int note = baseNote + (wi / 7) * 12 + kWhiteOff[wi % 7];
        return (note <= 127) ? note : -1;
    };

    if (msg == WM_ERASEBKGND) return 1;
    if (msg == WM_LBUTTONDOWN) {
        POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
        const int note = hitTestNote(pt);
        if (note >= 0) {
            if (ArticulationSlot* s = CurrentSelectedSlot()) {
                if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                s->outputs.front().type = ExprOutType::KeyswitchNote;
                s->outputs.front().data1 = note;
                if (s->outputs.front().data2 <= 0) s->outputs.front().data2 = 120;
                AuditionArticulationSlot(*s);
                if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                RefreshSlotsList();
                RefreshInspectorControls();
                InvalidateAllEditors();
            }
        }
        return 0;
    }
    if (msg == WM_PAINT) {
        PAINTSTRUCT ps{};
        HDC raw = BeginPaint(hwnd, &ps);
        RECT rc{};
        GetClientRect(hwnd, &rc);
        const int W = rc.right, H = rc.bottom;
        HDC dc = CreateCompatibleDC(raw);
        HBITMAP bmp = CreateCompatibleBitmap(raw, W, H);
        HGDIOBJ ob = SelectObject(dc, bmp);

        HBRUSH bg = CreateSolidBrush(RGB(34, 34, 36));
        FillRect(dc, &rc, bg);
        DeleteObject(bg);

        int activeKs = -1;
        if (const ArticulationSlot* s = CurrentSelectedSlot()) {
            if (!s->outputs.empty() && s->outputs.front().type == ExprOutType::KeyswitchNote) {
                activeKs = s->outputs.front().data1;
            }
        }

        const int baseNote = std::clamp(g_ui.pianoBaseOctave * 12, 0, 104);
        const double whiteW = static_cast<double>(W) / 14.0;
        SetBkMode(dc, TRANSPARENT);
        HFONT fSmall = CreateFontW(-11, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                   DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                   CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        HGDIOBJ of = SelectObject(dc, fSmall);

        for (int wi = 0; wi < 14; ++wi) {
            const int note = baseNote + (wi / 7) * 12 + kWhiteOff[wi % 7];
            const int x1 = static_cast<int>(std::lround(wi * whiteW));
            const int x2 = static_cast<int>(std::lround((wi + 1) * whiteW));
            RECT kr{x1, 0, x2 - 1, H};
            const bool act = (note == activeKs);
            HBRUSH br = CreateSolidBrush(act ? RGB(66, 148, 238) : RGB(226, 228, 232));
            FillRect(dc, &kr, br);
            DeleteObject(br);
            if (wi % 7 == 0 && note <= 127) {
                SetTextColor(dc, act ? RGB(255, 255, 255) : RGB(52, 56, 62));
                RECT lb{kr.left, H - 17, kr.right, H - 2};
                const std::wstring wC = Utf8ToWide(MidiNoteToCubaseName(note));
                DrawTextW(dc, wC.c_str(), -1, &lb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }
        for (int wi = 0; wi < 14; ++wi) {
            const int blk = kBlackAfter[wi % 7];
            if (blk < 0) continue;
            const int note = baseNote + (wi / 7) * 12 + blk;
            const int cx = static_cast<int>(std::lround((wi + 1) * whiteW));
            const int bw = (std::max)(8, static_cast<int>(std::lround(whiteW * 0.62)));
            RECT kr{cx - bw / 2, 0, cx + bw / 2, static_cast<int>(H * 0.60)};
            const bool act = (note == activeKs);
            HBRUSH br = CreateSolidBrush(act ? RGB(66, 148, 238) : RGB(28, 30, 34));
            FillRect(dc, &kr, br);
            DeleteObject(br);
        }

        SelectObject(dc, of);
        DeleteObject(fSmall);
        BitBlt(raw, 0, 0, W, H, dc, 0, 0, SRCCOPY);
        SelectObject(dc, ob);
        DeleteObject(bmp);
        DeleteDC(dc);
        EndPaint(hwnd, &ps);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

// ============================================================================
// 响应式布局（支持自由缩放至任意窗口尺寸与高 DPI）
// ============================================================================
void LayoutSetupControls(int W, int H) {
    if (!g_ui.hwnd || W < 400 || H < 300) return;

    const double dpi = GetWindowDpiScale(g_ui.hwnd);
    auto sc = [&](int v) noexcept -> int { return static_cast<int>(std::lround(v * dpi)); };

    const int pad = sc(10);
    const int topH = sc(38);

    const int btnH = sc(28);
    const int btnY = sc(6);
    const int wAud = sc(56);
    const int wFld = sc(96);
    const int wRea = sc(108);
    const int wCub = sc(108);
    const int wBind = sc(84);
    const int gap = sc(6);
    int rx = W - pad;
    MoveWindow(g_ui.btnAudition, rx - wAud, btnY, wAud, btnH, TRUE); rx -= (wAud + gap);
    MoveWindow(g_ui.btnImpFolder, rx - wFld, btnY, wFld, btnH, TRUE); rx -= (wFld + gap);
    MoveWindow(g_ui.btnImpReabank, rx - wRea, btnY, wRea, btnH, TRUE); rx -= (wRea + gap);
    MoveWindow(g_ui.btnImpCubase, rx - wCub, btnY, wCub, btnH, TRUE); rx -= (wCub + gap);
    MoveWindow(g_ui.btnBind, rx - wBind, btnY, wBind, btnH, TRUE); rx -= (wBind + sc(10));
    MoveWindow(g_ui.lblTrack, pad, btnY + sc(4), (std::max)(sc(120), rx - pad), sc(20), TRUE);

    const int bodyTop = topH + sc(6);
    const int bodyBot = H - pad;
    const int rightW = std::clamp(W / 4, sc(270), sc(360));
    const int leftW = std::clamp((W * 33) / 100, sc(290), sc(480));
    const int midX = pad + leftW + pad;
    const int rightX = W - pad - rightW;
    const int midW = (std::max)(sc(260), rightX - pad - midX);

    g_ui.leftPanelRc = RECT{pad, bodyTop, pad + leftW, bodyBot};
    g_ui.midPanelRc = RECT{midX, bodyTop, midX + midW, bodyBot};
    g_ui.rightPanelRc = RECT{rightX, bodyTop, rightX + rightW, bodyBot};

    const int hdrH = sc(24);
    const int ctrlH = sc(26);
    const int innerPad = sc(8);

    // 左栏：映射库
    MoveWindow(g_ui.grpLeft, pad + innerPad, bodyTop + sc(4), leftW - innerPad * 2, hdrH, TRUE);
    const int lx = pad + innerPad;
    const int lw = leftW - innerPad * 2;
    MoveWindow(g_ui.editSearch, lx, bodyTop + hdrH + sc(6), lw, ctrlH, TRUE);
    const int halfW = (lw - gap) / 2;
    MoveWindow(g_ui.cmbFormat, lx, bodyTop + hdrH + ctrlH + sc(12), halfW, sc(240), TRUE);
    MoveWindow(g_ui.cmbCategory, lx + halfW + gap, bodyTop + hdrH + ctrlH + sc(12), lw - halfW - gap, sc(280), TRUE);

    const int lvMapTop = bodyTop + hdrH + ctrlH * 2 + sc(20);
    const int lBtnH = sc(26);
    const int lBtnY = bodyBot - lBtnH - sc(8);
    MoveWindow(g_ui.lvMaps, lx, lvMapTop, lw, (std::max)(sc(80), lBtnY - lvMapTop - sc(6)), TRUE);
    const int lvMapAvail = (std::max)(sc(200), lw - sc(18));
    const int cFmtW = (lvMapAvail * 22) / 100;
    const int cCatW = (lvMapAvail * 27) / 100;
    const int cCntW = (lvMapAvail * 11) / 100;
    const int cNameW = (std::max)(sc(70), lvMapAvail - cFmtW - cCatW - cCntW);
    ListView_SetColumnWidth(g_ui.lvMaps, 0, cNameW);
    ListView_SetColumnWidth(g_ui.lvMaps, 1, cFmtW);
    ListView_SetColumnWidth(g_ui.lvMaps, 2, cCatW);
    ListView_SetColumnWidth(g_ui.lvMaps, 3, cCntW);

    const int lBtnW = (lw - gap * 2) / 3;
    MoveWindow(g_ui.btnMapNew, lx, lBtnY, lBtnW, lBtnH, TRUE);
    MoveWindow(g_ui.btnMapDup, lx + lBtnW + gap, lBtnY, lBtnW, lBtnH, TRUE);
    MoveWindow(g_ui.btnMapDel, lx + (lBtnW + gap) * 2, lBtnY, lw - (lBtnW + gap) * 2, lBtnH, TRUE);

    // 中栏：声音插槽 ListView + 操作栏 + 2 八度键位钢琴
    MoveWindow(g_ui.grpMid, midX + innerPad, bodyTop + sc(4), midW - innerPad * 2, hdrH, TRUE);
    const int mx = midX + innerPad;
    const int mw = midW - innerPad * 2;
    const int pianoH = sc(72);
    const int slotBtnY = bodyBot - pianoH - lBtnH - sc(14);
    const int lvSlotTop = bodyTop + hdrH + sc(6);
    MoveWindow(g_ui.lvSlots, mx, lvSlotTop, mw, (std::max)(sc(90), slotBtnY - lvSlotTop - sc(6)), TRUE);
    const int lvSlotAvail = (std::max)(sc(200), mw - sc(22));
    const int sNameW = (lvSlotAvail * 36) / 100;
    const int sGrpW = sc(56);
    const int sModeW = sc(52);
    ListView_SetColumnWidth(g_ui.lvSlots, 0, sNameW);
    ListView_SetColumnWidth(g_ui.lvSlots, 1, sGrpW);
    ListView_SetColumnWidth(g_ui.lvSlots, 2, sModeW);
    ListView_SetColumnWidth(g_ui.lvSlots, 3, (std::max)(sc(100), lvSlotAvail - sNameW - sGrpW - sModeW));

    int bx = mx;
    MoveWindow(g_ui.btnSlotAdd, bx, slotBtnY, sc(68), lBtnH, TRUE); bx += sc(72);
    MoveWindow(g_ui.btnSlotUp, bx, slotBtnY, sc(46), lBtnH, TRUE); bx += sc(50);
    MoveWindow(g_ui.btnSlotDown, bx, slotBtnY, sc(46), lBtnH, TRUE); bx += sc(50);
    MoveWindow(g_ui.btnSlotDel, bx, slotBtnY, sc(46), lBtnH, TRUE); bx += sc(50);
    MoveWindow(g_ui.btnSlotColor, bx, slotBtnY, sc(48), lBtnH, TRUE);
    MoveWindow(g_ui.btnOctDown, mx + mw - sc(60), slotBtnY, sc(28), lBtnH, TRUE);
    MoveWindow(g_ui.btnOctUp, mx + mw - sc(28), slotBtnY, sc(28), lBtnH, TRUE);
    MoveWindow(g_ui.pianoCtrl, mx, bodyBot - pianoH - sc(8), mw, pianoH, TRUE);

    // 右栏：原生输出映射详情
    MoveWindow(g_ui.grpRight, rightX + innerPad, bodyTop + sc(4), rightW - innerPad * 2, hdrH, TRUE);
    const int ix = rightX + sc(10);
    const int iw = rightW - sc(20);
    const int lblH = sc(18);
    const int rowGap = sc(8);
    int iy = bodyTop + hdrH + sc(8);

    MoveWindow(g_ui.lblSlotName, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.editSlotName, ix, iy, iw, ctrlH, TRUE); iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblSlotGroup, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.cmbSlotGroup, ix, iy, iw, sc(180), TRUE); iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblSlotMode, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.cmbSlotMode, ix, iy, iw, sc(160), TRUE); iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblOutType, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.cmbOutType, ix, iy, iw, sc(180), TRUE); iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblData1, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.cmbData1, ix, iy, iw, sc(320), TRUE); iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblData2, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    const int qW = sc(38);
    const int qGap = sc(4);
    const int d2EditW = (std::max)(sc(48), iw - qW * 4 - qGap * 4);
    MoveWindow(g_ui.editData2, ix, iy, d2EditW, ctrlH, TRUE);
    int qx = ix + d2EditW + qGap;
    MoveWindow(g_ui.btnD2_64, qx, iy, qW, ctrlH, TRUE); qx += qW + qGap;
    MoveWindow(g_ui.btnD2_100, qx, iy, qW, ctrlH, TRUE); qx += qW + qGap;
    MoveWindow(g_ui.btnD2_120, qx, iy, qW, ctrlH, TRUE); qx += qW + qGap;
    MoveWindow(g_ui.btnD2_127, qx, iy, qW, ctrlH, TRUE);
    iy += ctrlH + rowGap;

    MoveWindow(g_ui.lblOutCh, ix, iy, iw, lblH, TRUE); iy += lblH + sc(2);
    MoveWindow(g_ui.cmbOutCh, ix, iy, iw, sc(280), TRUE);

    MoveWindow(g_ui.btnApplySync, ix, bodyBot - sc(38), iw, sc(30), TRUE);
    InvalidateRect(g_ui.hwnd, nullptr, TRUE);
}

// 让暗色 ListView 的列标题文字保持高对比浅银白（修复 Windows 11 DarkMode_ItemsView 表头字偏暗）
LRESULT CALLBACK DarkLvHeaderSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR /*refData*/) {
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, DarkLvHeaderSubclassProc, subclassId);
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }
    if (msg == WM_NOTIFY && lParam != 0) {
        auto* hdr = reinterpret_cast<NMHDR*>(lParam);
        if (hdr->code == NM_CUSTOMDRAW && hdr->hwndFrom == ListView_GetHeader(hwnd)) {
            auto* cd = reinterpret_cast<NMCUSTOMDRAW*>(lParam);
            if (cd->dwDrawStage == CDDS_PREPAINT) return CDRF_NOTIFYITEMDRAW;
            if (cd->dwDrawStage == CDDS_ITEMPREPAINT) {
                SetTextColor(cd->hdc, RGB(214, 218, 226));
                return CDRF_DODEFAULT;
            }
        }
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void CreateSetupChildControls(HWND hwnd) {
    g_ui.updatingControls = true;
    HINSTANCE hi = GetModuleHandleW(nullptr);
    const double dpi = GetWindowDpiScale(hwnd);
    const int fontPx = static_cast<int>(std::lround(13.0 * dpi));
    g_ui.fontNorm = CreateFontW(-fontPx, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_ui.fontBold = CreateFontW(-fontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    g_ui.brDialog = CreateSolidBrush(RGB(40, 41, 44));
    g_ui.brEdit = CreateSolidBrush(RGB(30, 31, 34));

    auto mk = [&](const wchar_t* cls, const wchar_t* txt, DWORD style, int id, DWORD ex = 0, bool bold = false) -> HWND {
        HWND h = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style,
                                 0, 0, 100, 24, hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), hi, nullptr);
        if (h) {
            SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(bold ? g_ui.fontBold : g_ui.fontNorm), TRUE);
            if (_wcsicmp(cls, L"COMBOBOX") == 0) {
                ApplyNativeDarkTheme(h, L"DarkMode_CFD");
            } else {
                ApplyNativeDarkTheme(h, L"DarkMode_Explorer");
            }
        }
        return h;
    };

    // 顶部栏
    g_ui.lblTrack = mk(L"STATIC", L"", SS_LEFT | SS_ENDELLIPSIS, IDC_LBL_TRACK, 0, true);
    g_ui.btnBind = mk(L"BUTTON", L"绑定轨道", BS_PUSHBUTTON, IDC_BTN_BIND);
    g_ui.btnImpCubase = mk(L"BUTTON", L"导入 Cubase", BS_PUSHBUTTON, IDC_BTN_IMP_CUBASE);
    g_ui.btnImpReabank = mk(L"BUTTON", L"导入 Reabank", BS_PUSHBUTTON, IDC_BTN_IMP_REABANK);
    g_ui.btnImpFolder = mk(L"BUTTON", L"导入文件夹", BS_PUSHBUTTON, IDC_BTN_IMP_FOLDER);
    g_ui.btnAudition = mk(L"BUTTON", L"试听", BS_PUSHBUTTON, IDC_BTN_AUDITION);

    // 左栏
    g_ui.grpLeft = mk(L"STATIC", L"映射库", SS_LEFT | SS_CENTERIMAGE, 0, 0, true);
    g_ui.editSearch = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDIT_SEARCH, WS_EX_CLIENTEDGE);
    SendMessageW(g_ui.editSearch, EM_SETCUEBANNER, TRUE, reinterpret_cast<LPARAM>(L"搜索..."));

    g_ui.cmbFormat = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_FORMAT);
    SendMessageW(g_ui.cmbFormat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"全部"));
    SendMessageW(g_ui.cmbFormat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Cubase"));
    SendMessageW(g_ui.cmbFormat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Reabank"));
    SendMessageW(g_ui.cmbFormat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"内置"));
    SendMessageW(g_ui.cmbFormat, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"自定义"));
    SendMessageW(g_ui.cmbFormat, CB_SETCURSEL, 0, 0);

    g_ui.cmbCategory = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_CATEGORY);

    g_ui.lvMaps = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, IDC_LV_MAPS, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(g_ui.lvMaps, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(g_ui.lvMaps, RGB(30, 31, 34));
    ListView_SetTextBkColor(g_ui.lvMaps, RGB(30, 31, 34));
    ListView_SetTextColor(g_ui.lvMaps, RGB(224, 226, 232));
    if (HWND hdr = ListView_GetHeader(g_ui.lvMaps)) {
        ApplyNativeDarkTheme(hdr, L"DarkMode_ItemsView");
    }
    SetWindowSubclass(g_ui.lvMaps, DarkLvHeaderSubclassProc, 0x524D4831u, 0);
    auto addCol = [](HWND lv, int idx, const wchar_t* title, int w) {
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = const_cast<wchar_t*>(title);
        col.cx = w;
        ListView_InsertColumn(lv, idx, &col);
    };
    addCol(g_ui.lvMaps, 0, L"名称", 150);
    addCol(g_ui.lvMaps, 1, L"格式", 74);
    addCol(g_ui.lvMaps, 2, L"分类", 74);
    addCol(g_ui.lvMaps, 3, L"插槽", 36);

    g_ui.btnMapNew = mk(L"BUTTON", L"+ 新建", BS_PUSHBUTTON, IDC_BTN_MAP_NEW);
    g_ui.btnMapDup = mk(L"BUTTON", L"复制", BS_PUSHBUTTON, IDC_BTN_MAP_DUP);
    g_ui.btnMapDel = mk(L"BUTTON", L"删除", BS_PUSHBUTTON, IDC_BTN_MAP_DEL);

    // 中栏
    g_ui.grpMid = mk(L"STATIC", L"声音插槽", SS_LEFT | SS_CENTERIMAGE, 0, 0, true);
    g_ui.lvSlots = mk(WC_LISTVIEWW, L"", LVS_REPORT | LVS_SINGLESEL | LVS_SHOWSELALWAYS | WS_TABSTOP, IDC_LV_SLOTS, WS_EX_CLIENTEDGE);
    ListView_SetExtendedListViewStyle(g_ui.lvSlots, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    ListView_SetBkColor(g_ui.lvSlots, RGB(30, 31, 34));
    ListView_SetTextBkColor(g_ui.lvSlots, RGB(30, 31, 34));
    ListView_SetTextColor(g_ui.lvSlots, RGB(224, 226, 232));
    if (HWND hdr = ListView_GetHeader(g_ui.lvSlots)) {
        ApplyNativeDarkTheme(hdr, L"DarkMode_ItemsView");
    }
    SetWindowSubclass(g_ui.lvSlots, DarkLvHeaderSubclassProc, 0x524D4832u, 0);
    addCol(g_ui.lvSlots, 0, L"名称", 150);
    addCol(g_ui.lvSlots, 1, L"组", 56);
    addCol(g_ui.lvSlots, 2, L"模式", 52);
    addCol(g_ui.lvSlots, 3, L"触发", 170);

    g_ui.btnSlotAdd = mk(L"BUTTON", L"+ 添加", BS_PUSHBUTTON, IDC_BTN_SLOT_ADD);
    g_ui.btnSlotUp = mk(L"BUTTON", L"上移", BS_PUSHBUTTON, IDC_BTN_SLOT_UP);
    g_ui.btnSlotDown = mk(L"BUTTON", L"下移", BS_PUSHBUTTON, IDC_BTN_SLOT_DOWN);
    g_ui.btnSlotDel = mk(L"BUTTON", L"删除", BS_PUSHBUTTON, IDC_BTN_SLOT_DEL);
    g_ui.btnSlotColor = mk(L"BUTTON", L"颜色", BS_PUSHBUTTON, IDC_BTN_SLOT_COLOR);
    g_ui.btnOctDown = mk(L"BUTTON", L"<", BS_PUSHBUTTON, IDC_BTN_OCT_DOWN);
    g_ui.btnOctUp = mk(L"BUTTON", L">", BS_PUSHBUTTON, IDC_BTN_OCT_UP);

    if (!g_ui.pianoClassRegistered) {
        WNDCLASSEXW pwc{};
        pwc.cbSize = sizeof(pwc);
        pwc.lpfnWndProc = PianoCtrlProc;
        pwc.hInstance = hi;
        pwc.hCursor = LoadCursorW(nullptr, IDC_HAND);
        pwc.lpszClassName = L"RMF_ExprPianoCtrl";
        if (RegisterClassExW(&pwc)) g_ui.pianoClassRegistered = true;
    }
    g_ui.pianoCtrl = CreateWindowExW(WS_EX_CLIENTEDGE, L"RMF_ExprPianoCtrl", L"",
                                     WS_CHILD | WS_VISIBLE, 0, 0, 200, 68, hwnd,
                                     reinterpret_cast<HMENU>(static_cast<INT_PTR>(IDC_PIANO_CTRL)), hi, nullptr);

    // 右栏
    g_ui.grpRight = mk(L"STATIC", L"映射详情", SS_LEFT | SS_CENTERIMAGE, 0, 0, true);
    g_ui.lblSlotName = mk(L"STATIC", L"名称", SS_LEFT, 0);
    g_ui.editSlotName = mk(L"EDIT", L"", ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDIT_SLOT_NAME, WS_EX_CLIENTEDGE);

    g_ui.lblSlotGroup = mk(L"STATIC", L"互斥组", SS_LEFT, 0);
    g_ui.cmbSlotGroup = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_SLOT_GROUP);
    for (int g = 1; g <= 4; ++g) {
        const std::wstring s = L"分组 " + std::to_wstring(g);
        SendMessageW(g_ui.cmbSlotGroup, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.c_str()));
    }

    g_ui.lblSlotMode = mk(L"STATIC", L"模式", SS_LEFT, 0);
    g_ui.cmbSlotMode = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_SLOT_MODE);
    SendMessageW(g_ui.cmbSlotMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"方向"));
    SendMessageW(g_ui.cmbSlotMode, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"属性"));

    g_ui.lblOutType = mk(L"STATIC", L"类型", SS_LEFT, 0);
    g_ui.cmbOutType = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_OUT_TYPE);
    SendMessageW(g_ui.cmbOutType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"键位开关"));
    SendMessageW(g_ui.cmbOutType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"MIDI CC"));
    SendMessageW(g_ui.cmbOutType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"MIDI 通道"));
    SendMessageW(g_ui.cmbOutType, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Program Change"));

    g_ui.lblData1 = mk(L"STATIC", L"键位音符", SS_LEFT, 0);
    g_ui.cmbData1 = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_DATA1);

    g_ui.lblData2 = mk(L"STATIC", L"力度", SS_LEFT, 0);
    g_ui.editData2 = mk(L"EDIT", L"120", ES_NUMBER | ES_AUTOHSCROLL | WS_TABSTOP, IDC_EDIT_DATA2, WS_EX_CLIENTEDGE);
    g_ui.btnD2_64 = mk(L"BUTTON", L"64", BS_PUSHBUTTON, IDC_BTN_D2_64);
    g_ui.btnD2_100 = mk(L"BUTTON", L"100", BS_PUSHBUTTON, IDC_BTN_D2_100);
    g_ui.btnD2_120 = mk(L"BUTTON", L"120", BS_PUSHBUTTON, IDC_BTN_D2_120);
    g_ui.btnD2_127 = mk(L"BUTTON", L"127", BS_PUSHBUTTON, IDC_BTN_D2_127);

    g_ui.lblOutCh = mk(L"STATIC", L"输出通道", SS_LEFT, 0);
    g_ui.cmbOutCh = mk(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP, IDC_CMB_OUT_CH);
    SendMessageW(g_ui.cmbOutCh, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"跟随输入"));
    for (int ch = 1; ch <= 16; ++ch) {
        const std::wstring s = L"CH " + std::to_wstring(ch);
        SendMessageW(g_ui.cmbOutCh, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(s.c_str()));
    }

    g_ui.btnApplySync = mk(L"BUTTON", L"应用到轨道", BS_DEFPUSHBUTTON, IDC_BTN_APPLY_SYNC, 0, true);
    g_ui.updatingControls = false;
}

LRESULT CALLBACK SetupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            CreateSetupChildControls(hwnd);
            return 0;

        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(224, 226, 232));
            SetBkColor(dc, RGB(40, 41, 44));
            return reinterpret_cast<LRESULT>(g_ui.brDialog);
        }

        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            SetTextColor(dc, RGB(232, 234, 240));
            SetBkColor(dc, RGB(30, 31, 34));
            return reinterpret_cast<LRESULT>(g_ui.brEdit);
        }

        case WM_ERASEBKGND: {
            HDC dc = reinterpret_cast<HDC>(wParam);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_ui.brDialog);
            return 1;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            HDC dc = BeginPaint(hwnd, &ps);
            RECT rc{};
            GetClientRect(hwnd, &rc);
            FillRect(dc, &rc, g_ui.brDialog);

            // 绘制三栏细腻暗灰边框（取代刺眼白底 BS_GROUPBOX，100% 融入 REAPER 暗色主题）
            HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 62, 68));
            HGDIOBJ oldPen = SelectObject(dc, pen);
            HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
            for (const RECT& pr : {g_ui.leftPanelRc, g_ui.midPanelRc, g_ui.rightPanelRc}) {
                if (pr.right > pr.left && pr.bottom > pr.top) {
                    Rectangle(dc, pr.left, pr.top, pr.right, pr.bottom);
                }
            }
            SelectObject(dc, oldBr);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_SIZE:
            LayoutSetupControls(LOWORD(lParam), HIWORD(lParam));
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 860;
            mmi->ptMinTrackSize.y = 540;
            return 0;
        }

        case WM_NOTIFY: {
            auto* hdr = reinterpret_cast<NMHDR*>(lParam);
            if (!hdr) break;

            if (hdr->idFrom == IDC_LV_MAPS && hdr->code == LVN_ITEMCHANGED && !g_ui.updatingControls) {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if ((nmlv->uNewState & LVIS_SELECTED) != 0 && nmlv->iItem >= 0 &&
                    nmlv->iItem < static_cast<int>(g_ui.filteredMapIndices.size())) {
                    g_ui.selectedMapIdx = g_ui.filteredMapIndices[static_cast<size_t>(nmlv->iItem)];
                    g_ui.selectedSlotIdx = 0;
                    const ExpressionMapDef* selMap = CurrentSelectedMap();
                    if (g_ui.btnMapDel) EnableWindow(g_ui.btnMapDel, selMap && !selMap->builtIn && g_maps.size() > 1);
                    RefreshSlotsList();
                    RefreshInspectorControls();
                }
            } else if (hdr->idFrom == IDC_LV_MAPS && hdr->code == NM_DBLCLK) {
                BindSelectedMapToCurrentTrack();
            } else if (hdr->idFrom == IDC_LV_SLOTS && hdr->code == LVN_ITEMCHANGED && !g_ui.updatingControls) {
                auto* nmlv = reinterpret_cast<NMLISTVIEW*>(lParam);
                if ((nmlv->uNewState & LVIS_SELECTED) != 0 && nmlv->iItem >= 0) {
                    g_ui.selectedSlotIdx = nmlv->iItem;
                    RefreshInspectorControls();
                }
            } else if (hdr->idFrom == IDC_LV_SLOTS && hdr->code == NM_CUSTOMDRAW) {
                auto* cd = reinterpret_cast<NMLVCUSTOMDRAW*>(lParam);
                if (cd->nmcd.dwDrawStage == CDDS_PREPAINT) {
                    return CDRF_NOTIFYITEMDRAW;
                }
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPREPAINT) {
                    return CDRF_NOTIFYSUBITEMDRAW | CDRF_NOTIFYPOSTPAINT;
                }
                if (cd->nmcd.dwDrawStage == (CDDS_ITEMPREPAINT | CDDS_SUBITEM)) {
                    cd->clrTextBk = (cd->nmcd.dwItemSpec % 2 == 0) ? RGB(34, 35, 38) : RGB(30, 31, 34);
                    cd->clrText = RGB(226, 228, 234);
                    return CDRF_NEWFONT;
                }
                if (cd->nmcd.dwDrawStage == CDDS_ITEMPOSTPAINT) {
                    const int idx = static_cast<int>(cd->nmcd.dwItemSpec);
                    if (const ExpressionMapDef* m = CurrentSelectedMap();
                        m && idx >= 0 && idx < static_cast<int>(m->slots.size())) {
                        RECT rc{};
                        ListView_GetSubItemRect(g_ui.lvSlots, idx, 0, LVIR_BOUNDS, &rc);
                        RECT sw{rc.left + 4, rc.top + 3, rc.left + 11, rc.bottom - 3};
                        HBRUSH br = CreateSolidBrush(RgbToColorRef(m->slots[static_cast<size_t>(idx)].colorRgb));
                        FillRect(cd->nmcd.hdc, &sw, br);
                        DeleteObject(br);
                    }
                    return CDRF_DODEFAULT;
                }
            }
            break;
        }

        case WM_COMMAND: {
            if (g_ui.updatingControls) return 0;
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);

            if (id == IDC_EDIT_SEARCH && code == EN_CHANGE) {
                RefreshMapsList();
                RefreshSlotsList();
                RefreshInspectorControls();
                return 0;
            }
            if ((id == IDC_CMB_FORMAT || id == IDC_CMB_CATEGORY) && code == CBN_SELCHANGE) {
                RefreshMapsList();
                RefreshSlotsList();
                RefreshInspectorControls();
                return 0;
            }

            if (id == IDC_BTN_BIND) {
                BindSelectedMapToCurrentTrack();
                return 0;
            }
            if (id == IDC_BTN_IMP_CUBASE) {
                TriggerImportDialog(true);
                return 0;
            }
            if (id == IDC_BTN_IMP_REABANK) {
                TriggerImportDialog(false);
                return 0;
            }
            if (id == IDC_BTN_IMP_FOLDER) {
                TriggerBatchFolderImport();
                return 0;
            }
            if (id == IDC_BTN_AUDITION) {
                if (const ArticulationSlot* s = CurrentSelectedSlot()) {
                    AuditionArticulationSlot(*s);
                }
                return 0;
            }
            if (id == IDC_BTN_MAP_NEW) {
                ExpressionMapDef nm;
                nm.id = "custom_" + std::to_string(GetTickCount64() % 100000);
                nm.name = "自定义映射 " + std::to_string(g_maps.size() + 1);
                nm.category = "自定义";
                nm.format = MapSourceFormat::Custom;
                nm.builtIn = false;
                nm.bankMsb = 64;
                nm.bankLsb = static_cast<int>(10 + (g_maps.size() % 110));
                nm.slots.push_back(MakeKsSlot("长音 Sustain", 1, kPalette[0], 0, 24, 120));
                nm.slots.push_back(MakeKsSlot("断音 Staccato", 1, kPalette[1], 1, 25, 120));
                g_maps.push_back(std::move(nm));
                g_ui.selectedMapIdx = static_cast<int>(g_maps.size()) - 1;
                g_ui.selectedSlotIdx = 0;
                SaveCustomMaps();
                RefreshManagerAll();
                return 0;
            }
            if (id == IDC_BTN_MAP_DUP) {
                if (const ExpressionMapDef* m = CurrentSelectedMap()) {
                    ExpressionMapDef cp = *m;
                    cp.builtIn = false;
                    cp.format = MapSourceFormat::Custom;
                    cp.category = "自定义";
                    cp.id = "copy_" + SanitizeId(m->name) + "_" + std::to_string(GetTickCount64() % 10000);
                    cp.name = m->name + " (副本)";
                    cp.bankLsb = static_cast<int>((m->bankLsb + 17) % 120);
                    g_maps.push_back(std::move(cp));
                    g_ui.selectedMapIdx = static_cast<int>(g_maps.size()) - 1;
                    SaveCustomMaps();
                    RefreshManagerAll();
                }
                return 0;
            }
            if (id == IDC_BTN_MAP_DEL) {
                if (const ExpressionMapDef* m = CurrentSelectedMap()) {
                    if (!m->builtIn && g_maps.size() > 1) {
                        g_maps.erase(g_maps.begin() + g_ui.selectedMapIdx);
                        g_ui.selectedMapIdx = std::clamp(g_ui.selectedMapIdx, 0, static_cast<int>(g_maps.size()) - 1);
                        g_ui.selectedSlotIdx = 0;
                        SaveCustomMaps();
                        RefreshManagerAll();
                    }
                }
                return 0;
            }
            if (id == IDC_BTN_SLOT_ADD) {
                if (ExpressionMapDef* m = CurrentSelectedMap(); m && m->slots.size() < 128) {
                    const int idx = static_cast<int>(m->slots.size());
                    m->slots.push_back(MakeKsSlot(("演奏法 " + std::to_string(idx + 1)).c_str(),
                                                  1, kPalette[static_cast<size_t>(idx) % kPalette.size()],
                                                  idx, std::clamp(24 + idx, 0, 127), 120));
                    g_ui.selectedSlotIdx = idx;
                    if (!m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    RefreshInspectorControls();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_BTN_SLOT_UP) {
                if (ExpressionMapDef* m = CurrentSelectedMap(); m && g_ui.selectedSlotIdx > 0) {
                    std::swap(m->slots[static_cast<size_t>(g_ui.selectedSlotIdx)],
                              m->slots[static_cast<size_t>(g_ui.selectedSlotIdx - 1)]);
                    --g_ui.selectedSlotIdx;
                    if (!m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_BTN_SLOT_DOWN) {
                if (ExpressionMapDef* m = CurrentSelectedMap();
                    m && g_ui.selectedSlotIdx >= 0 && g_ui.selectedSlotIdx + 1 < static_cast<int>(m->slots.size())) {
                    std::swap(m->slots[static_cast<size_t>(g_ui.selectedSlotIdx)],
                              m->slots[static_cast<size_t>(g_ui.selectedSlotIdx + 1)]);
                    ++g_ui.selectedSlotIdx;
                    if (!m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_BTN_SLOT_DEL) {
                if (ExpressionMapDef* m = CurrentSelectedMap(); m && m->slots.size() > 1) {
                    m->slots.erase(m->slots.begin() + g_ui.selectedSlotIdx);
                    g_ui.selectedSlotIdx = std::clamp(g_ui.selectedSlotIdx, 0, static_cast<int>(m->slots.size()) - 1);
                    if (!m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    RefreshInspectorControls();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_BTN_SLOT_COLOR) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    size_t nextCi = 0;
                    for (size_t k = 0; k < kPalette.size(); ++k) {
                        if (kPalette[k] == s->colorRgb) { nextCi = (k + 1) % kPalette.size(); break; }
                    }
                    s->colorRgb = kPalette[nextCi];
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    InvalidateRect(g_ui.lvSlots, nullptr, FALSE);
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_BTN_OCT_DOWN) {
                g_ui.pianoBaseOctave = std::clamp(g_ui.pianoBaseOctave - 1, 0, 8);
                if (g_ui.pianoCtrl) InvalidateRect(g_ui.pianoCtrl, nullptr, FALSE);
                return 0;
            }
            if (id == IDC_BTN_OCT_UP) {
                g_ui.pianoBaseOctave = std::clamp(g_ui.pianoBaseOctave + 1, 0, 8);
                if (g_ui.pianoCtrl) InvalidateRect(g_ui.pianoCtrl, nullptr, FALSE);
                return 0;
            }

            // 右栏编辑即时同步到当前插槽
            if (id == IDC_EDIT_SLOT_NAME && code == EN_CHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    wchar_t nb[128] = {};
                    GetWindowTextW(g_ui.editSlotName, nb, 128);
                    std::string v = Trim(WideToUtf8(nb));
                    if (!v.empty()) {
                        s->name = v;
                        std::wstring wShow = L"   " + Utf8ToWide(s->name);
                        ListView_SetItemText(g_ui.lvSlots, g_ui.selectedSlotIdx, 0, wShow.data());
                        if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                        InvalidateAllEditors();
                    }
                }
                return 0;
            }
            if (id == IDC_CMB_SLOT_GROUP && code == CBN_SELCHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    s->group = std::clamp(static_cast<int>(SendMessageW(g_ui.cmbSlotGroup, CB_GETCURSEL, 0, 0)) + 1, 1, 4);
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_CMB_SLOT_MODE && code == CBN_SELCHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    s->isAttribute = (SendMessageW(g_ui.cmbSlotMode, CB_GETCURSEL, 0, 0) != 0);
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                }
                return 0;
            }
            if (id == IDC_CMB_OUT_TYPE && code == CBN_SELCHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                    s->outputs.front().type = static_cast<ExprOutType>(std::clamp(static_cast<int>(SendMessageW(g_ui.cmbOutType, CB_GETCURSEL, 0, 0)), 0, 3));
                    if (s->outputs.front().type == ExprOutType::ChannelReroute) {
                        s->outputs.front().data1 = std::clamp(s->outputs.front().data1, 1, 16);
                    }
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                    RefreshInspectorControls();
                    InvalidateAllEditors();
                }
                return 0;
            }
            if (id == IDC_CMB_DATA1 && code == CBN_SELCHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                    const int sel = static_cast<int>(SendMessageW(g_ui.cmbData1, CB_GETCURSEL, 0, 0));
                    if (sel >= 0) {
                        s->outputs.front().data1 = (s->outputs.front().type == ExprOutType::ChannelReroute) ? (sel + 1) : sel;
                        if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                        RefreshSlotsList();
                        if (g_ui.pianoCtrl) InvalidateRect(g_ui.pianoCtrl, nullptr, FALSE);
                        InvalidateAllEditors();
                    }
                }
                return 0;
            }
            if (id == IDC_EDIT_DATA2 && code == EN_CHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                    wchar_t db[32] = {};
                    GetWindowTextW(g_ui.editData2, db, 32);
                    s->outputs.front().data2 = std::clamp(_wtoi(db), 0, 127);
                    std::wstring wTrig = Utf8ToWide(FormatSlotTriggerSummary(*s));
                    ListView_SetItemText(g_ui.lvSlots, g_ui.selectedSlotIdx, 3, wTrig.data());
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                }
                return 0;
            }
            if (id == IDC_BTN_D2_64 || id == IDC_BTN_D2_100 || id == IDC_BTN_D2_120 || id == IDC_BTN_D2_127) {
                const int val = (id == IDC_BTN_D2_64) ? 64 : (id == IDC_BTN_D2_100 ? 100 : (id == IDC_BTN_D2_120 ? 120 : 127));
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                    s->outputs.front().data2 = val;
                    SetWindowTextW(g_ui.editData2, std::to_wstring(val).c_str());
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                }
                return 0;
            }
            if (id == IDC_CMB_OUT_CH && code == CBN_SELCHANGE) {
                if (ArticulationSlot* s = CurrentSelectedSlot()) {
                    if (s->outputs.empty()) s->outputs.push_back(ExprOutputEvent{});
                    s->outputs.front().channel = std::clamp(static_cast<int>(SendMessageW(g_ui.cmbOutCh, CB_GETCURSEL, 0, 0)), 0, 16);
                    if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                    RefreshSlotsList();
                }
                return 0;
            }
            if (id == IDC_BTN_APPLY_SYNC) {
                if (ExpressionMapDef* m = CurrentSelectedMap(); m && !m->builtIn) SaveCustomMaps();
                BindSelectedMapToCurrentTrack();
                return 0;
            }
            break;
        }

        case WM_CLOSE:
            ShowWindow(hwnd, SW_HIDE);
            return 0;

        case WM_DESTROY:
            if (g_ui.fontNorm) { DeleteObject(g_ui.fontNorm); g_ui.fontNorm = nullptr; }
            if (g_ui.fontBold) { DeleteObject(g_ui.fontBold); g_ui.fontBold = nullptr; }
            if (g_ui.brDialog) { DeleteObject(g_ui.brDialog); g_ui.brDialog = nullptr; }
            if (g_ui.brEdit) { DeleteObject(g_ui.brEdit); g_ui.brEdit = nullptr; }
            g_ui.hwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OpenSetupWindow() {
    if (g_maps.empty()) InitBuiltInPresets();

    if (MediaTrack* tr = GetActiveTargetTrack()) {
        if (const ExpressionMapDef* bm = GetTrackBoundMap(tr)) {
            for (size_t i = 0; i < g_maps.size(); ++i) {
                if (g_maps[i].id == bm->id) {
                    g_ui.selectedMapIdx = static_cast<int>(i);
                    break;
                }
            }
        }
    }

    if (g_ui.hwnd && IsWindow(g_ui.hwnd)) {
        RefreshManagerAll();
        if (IsIconic(g_ui.hwnd)) ShowWindow(g_ui.hwnd, SW_RESTORE);
        else ShowWindow(g_ui.hwnd, SW_SHOW);
        SetForegroundWindow(g_ui.hwnd);
        return;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    HICON iconBig = ResolveReaperAppIcon(false);
    HICON iconSmall = ResolveReaperAppIcon(true);

    if (!g_ui.classRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = SetupWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hIcon = iconBig;
        wc.hIconSm = iconSmall;
        wc.lpszClassName = L"RMF_NativeExpressionMapManager";
        if (RegisterClassExW(&wc)) g_ui.classRegistered = true;
    }

    HWND owner = GetMainHwnd ? GetMainHwnd() : nullptr;
    const double initDpi = GetWindowDpiScale(owner);
    const int initW = static_cast<int>(std::lround(1180.0 * initDpi));
    const int initH = static_cast<int>(std::lround(680.0 * initDpi));
    g_ui.hwnd = CreateWindowExW(
        0, L"RMF_NativeExpressionMapManager", L"表达映射",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, initW, initH,
        owner, nullptr, hInst, nullptr);

    if (g_ui.hwnd) {
        if (iconBig) SendMessageW(g_ui.hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(iconBig));
        if (iconSmall) SendMessageW(g_ui.hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(iconSmall));
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(g_ui.hwnd, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
        COLORREF captionCol = RGB(34, 34, 36);
        COLORREF textCol = RGB(230, 232, 236);
        DwmSetWindowAttribute(g_ui.hwnd, 35 /*DWMWA_CAPTION_COLOR*/, &captionCol, sizeof(captionCol));
        DwmSetWindowAttribute(g_ui.hwnd, 36 /*DWMWA_TEXT_COLOR*/, &textCol, sizeof(textCol));

        RECT rc{};
        GetClientRect(g_ui.hwnd, &rc);
        LayoutSetupControls(rc.right, rc.bottom);
        RefreshManagerAll();
        ShowWindow(g_ui.hwnd, SW_SHOW);
        UpdateWindow(g_ui.hwnd);
    }
}

void TriggerImportDialog(bool isCubase) {
    wchar_t pathBuf[MAX_PATH * 4] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (g_ui.hwnd && IsWindowVisible(g_ui.hwnd)) ? g_ui.hwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
    ofn.lpstrFile = pathBuf;
    ofn.nMaxFile = static_cast<DWORD>(std::size(pathBuf));
    ofn.lpstrFilter = isCubase
                          ? L"Cubase 表达映射 (*.expressionmap)\0*.expressionmap\0所有文件 (*.*)\0*.*\0"
                          : L"Reaticulate 音色库 (*.reabank)\0*.reabank\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrTitle = isCubase ? L"导入 Cubase .expressionmap" : L"导入 Reaticulate .reabank";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_FILEMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;

    if (isCubase) {
        ExpressionMapDef imported;
        if (ImportCubaseExpressionMapFile(pathBuf, imported)) {
            g_maps.push_back(std::move(imported));
            g_ui.selectedMapIdx = static_cast<int>(g_maps.size()) - 1;
            g_ui.selectedSlotIdx = 0;
            SaveCustomMaps();
            if (g_ui.hwnd) RefreshManagerAll();
            InvalidateAllEditors();
        } else if (ShowMessageBox) {
            ShowMessageBox("无法解析该 .expressionmap 文件。", "导入失败", 0);
        }
    } else {
        std::vector<ExpressionMapDef> importedList;
        if (ImportReaticulateReabankFile(pathBuf, importedList)) {
            for (auto& m : importedList) g_maps.push_back(std::move(m));
            g_ui.selectedMapIdx = static_cast<int>(g_maps.size()) - 1;
            g_ui.selectedSlotIdx = 0;
            SaveCustomMaps();
            if (g_ui.hwnd) RefreshManagerAll();
            InvalidateAllEditors();
        } else if (ShowMessageBox) {
            ShowMessageBox("无法解析该 .reabank 文件。", "导入失败", 0);
        }
    }
}

void TriggerBatchFolderImport() {
    BROWSEINFOW bi{};
    bi.hwndOwner = (g_ui.hwnd && IsWindowVisible(g_ui.hwnd)) ? g_ui.hwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
    bi.lpszTitle = L"导入表达映射文件夹";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    PIDLIST_ABSOLUTE pidl = SHBrowseForFolderW(&bi);
    if (!pidl) return;

    wchar_t folderBuf[MAX_PATH * 2] = {};
    const bool okPath = SHGetPathFromIDListW(pidl, folderBuf) != FALSE;
    CoTaskMemFree(pidl);
    if (!okPath || folderBuf[0] == L'\0') return;

    int cubaseCount = 0;
    int reabankCount = 0;
    std::error_code ec;
    for (auto it = std::filesystem::recursive_directory_iterator(folderBuf, std::filesystem::directory_options::skip_permission_denied, ec);
         !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::wstring ext = it->path().extension().wstring();
        std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) { return static_cast<wchar_t>(towlower(c)); });
        if (ext == L".expressionmap") {
            ExpressionMapDef m;
            if (ImportCubaseExpressionMapFile(it->path().wstring(), m)) {
                g_maps.push_back(std::move(m));
                ++cubaseCount;
            }
        } else if (ext == L".reabank") {
            std::vector<ExpressionMapDef> list;
            if (ImportReaticulateReabankFile(it->path().wstring(), list)) {
                for (auto& m : list) {
                    g_maps.push_back(std::move(m));
                    ++reabankCount;
                }
            }
        }
    }

    if (cubaseCount + reabankCount > 0) {
        SaveCustomMaps();
        if (g_ui.hwnd) RefreshManagerAll();
        InvalidateAllEditors();
    } else if (ShowMessageBox) {
        ShowMessageBox("未发现 .expressionmap 或 .reabank 文件。", "导入文件夹", 0);
    }
}

// ============================================================================
// midiview 鼠标交互（左键插入/折叠/缩放 + Ctrl+滚轮放大行高 + 滚轮翻页 + 右键菜单）
// ============================================================================
LRESULT CALLBACK ExprMidiViewSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR subclassId, DWORD_PTR refData) {
    void* editor = reinterpret_cast<void*>(refData);
    if (msg == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, ExprMidiViewSubclassProc, subclassId);
        for (auto& rec : g_editors) {
            if (rec.midiViewHwnd == hwnd) {
                rec.subclassed = false;
                rec.midiViewHwnd = nullptr;
            }
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    if (!g_modEnabled || !g_abi.valid || !editor || !g_abi.hitTestVelLane) {
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    auto hitExprLane = [&](int y, int& outLaneIdx, int& outLaneType, int& outTopY, int& outH,
                           MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTr) -> bool {
        outLaneIdx = g_abi.hitTestVelLane(editor, y, &outTopY, &outH, 0);
        if (outLaneIdx < 0 || outH <= 0) return false;
        // 关键：顶部 divH（~9*dpi px）原生通道分隔条完全放行给 REAPER，确保可像原生 CC 通道一样自由拖拽调高！
        if (y < outTopY + GetLaneDividerHeight(editor)) return false;
        outLaneType = GetCCLaneType(editor, outLaneIdx);
        if (!GetEditorContext(editor, outTake, outItem, outTr) || !outTr) return false;
        return IsExpressionMapLane(outTr, outLaneType);
    };

    switch (msg) {
        case WM_MOUSEMOVE: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            ExprEditorRecord* rec = FindEditorRec(editor);
            int newHover = -1;
            if (hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                if (const ExpressionMapDef* map = GetTrackBoundMap(tr)) {
                    const int divH = GetLaneDividerHeight(editor);
                    const int sumH = std::clamp(static_cast<int>(std::lround(26.0 * GetEditorDpiScale(editor))), 24, 42);
                    const int rowH = ResolveEditorRowHeight(editor, rec);
                    const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                          rec ? rec->scrollRow : 0, rowH,
                                                          rec ? rec->collapsedGroupMask : 0);
                    for (const auto& r : rows) {
                        if (!r.isGroupHeader && pt.y >= r.topY && pt.y < r.topY + r.height) {
                            newHover = r.slotIdx;
                            break;
                        }
                    }
                }
            }
            if (rec && rec->hoverSlotIdx != newHover) {
                rec->hoverSlotIdx = newHover;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_MOUSEWHEEL: {
            POINT scrPt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            POINT clPt = scrPt;
            ScreenToClient(hwnd, &clPt);
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (hitExprLane(clPt.y, li, lt, topY, lh, tk, it, tr)) {
                if (ExprEditorRecord* rec = FindEditorRec(editor)) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                        // Ctrl + 滚轮：平滑放大/缩小泳道行高与字号（22..72px）
                        const int curH = ResolveEditorRowHeight(editor, rec);
                        rec->rowHeight = std::clamp(curH + (delta > 0 ? 6 : -6), 22, 72);
                    } else {
                        rec->scrollRow = (std::max)(0, rec->scrollRow + (delta > 0 ? -1 : 1));
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }

        case WM_LBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (!hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }

            ExprEditorRecord* rec = FindEditorRec(editor);
            const ExpressionMapDef* map = GetTrackBoundMap(tr);
            if (!map) {
                OpenSetupWindow();
                return 0;
            }

            // 点击右上角 − / + 行高缩放按钮
            if (rec && PtInRect(&rec->zoomOutRc, pt)) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) - 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (rec && PtInRect(&rec->zoomInRc, pt)) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) + 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            const int divH = GetLaneDividerHeight(editor);
            const int sumH = std::clamp(static_cast<int>(std::lround(26.0 * GetEditorDpiScale(editor))), 24, 42);
            const int rowH = ResolveEditorRowHeight(editor, rec);
            const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                  rec ? rec->scrollRow : 0, rowH,
                                                  rec ? rec->collapsedGroupMask : 0);
            const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const double projT = SnapTimeToGrid(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);

            for (const auto& r : rows) {
                if (pt.y >= r.topY && pt.y < r.topY + r.height) {
                    if (r.isGroupHeader) {
                        if (rec) {
                            rec->collapsedGroupMask ^= (1u << (r.group - 1));
                            InvalidateRect(hwnd, nullptr, FALSE);
                        }
                        return 0;
                    }
                    InsertArticulationAtTime(tk, *map, r.slotIdx, projT);
                    AuditionArticulationSlot(map->slots[static_cast<size_t>(r.slotIdx)]);
                    InvalidateAllEditors();
                    return 0;
                }
            }
            if (pt.y >= topY + divH && pt.y <= topY + divH + sumH) {
                OpenSetupWindow();
                return 0;
            }
            return 0;
        }

        case WM_RBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (!hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                return DefSubclassProc(hwnd, msg, wParam, lParam);
            }

            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;

            const ExpressionMapDef* map = GetTrackBoundMap(tr);
            const double clickT = EditorXToProjTime(editor, static_cast<double>(pt.x));
            std::vector<ActiveArticulationEvent> evts;
            int hitEvtIdx = -1;
            ExprEditorRecord* rec = FindEditorRec(editor);
            if (map) {
                evts = ReadTakeArticulations(tk, *map);
                const int divH = GetLaneDividerHeight(editor);
                const int sumH = std::clamp(static_cast<int>(std::lround(26.0 * GetEditorDpiScale(editor))), 24, 42);
                const int rowH = ResolveEditorRowHeight(editor, rec);
                const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                      rec ? rec->scrollRow : 0, rowH,
                                                      rec ? rec->collapsedGroupMask : 0);
                int rowSlot = -1;
                for (const auto& r : rows) {
                    if (!r.isGroupHeader && pt.y >= r.topY && pt.y < r.topY + r.height) {
                        rowSlot = r.slotIdx;
                        break;
                    }
                }
                for (int i = static_cast<int>(evts.size()) - 1; i >= 0; --i) {
                    if (evts[static_cast<size_t>(i)].projTime <= clickT + 0.05 &&
                        (rowSlot < 0 || evts[static_cast<size_t>(i)].slotIdx == rowSlot)) {
                        hitEvtIdx = i;
                        break;
                    }
                }
            }

            if (hitEvtIdx >= 0 && map) {
                const auto& slotName = map->slots[static_cast<size_t>(evts[static_cast<size_t>(hitEvtIdx)].slotIdx)].name;
                AppendMenuW(menu, MF_STRING, 1001, Utf8ToWide("♻️  删除「" + slotName + "」").c_str());
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            }

            AppendMenuW(menu, MF_STRING, 1002, Utf8ToWide("⚙️  表达映射管理器...").c_str());
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 1005, Utf8ToWide("🔍  放大行高").c_str());
            AppendMenuW(menu, MF_STRING, 1006, Utf8ToWide("🔎  缩小行高").c_str());
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 1003, Utf8ToWide("📂  导入 Cubase...").c_str());
            AppendMenuW(menu, MF_STRING, 1004, Utf8ToWide("📂  导入 Reabank...").c_str());
            AppendMenuW(menu, MF_STRING, 1007, Utf8ToWide("📁  导入文件夹...").c_str());

            POINT scr = pt;
            ClientToScreen(hwnd, &scr);
            const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, scr.x, scr.y, hwnd, nullptr));
            DestroyMenu(menu);

            if (cmd == 1001 && hitEvtIdx >= 0) {
                ScopedUndoBlock undo("RMF: 删除表达映射演奏法");
                DeleteArticulationEvent(tk, evts[static_cast<size_t>(hitEvtIdx)]);
                if (UpdateArrange) UpdateArrange();
                InvalidateAllEditors();
            } else if (cmd == 1002) {
                OpenSetupWindow();
            } else if (cmd == 1003) {
                TriggerImportDialog(true);
            } else if (cmd == 1004) {
                TriggerImportDialog(false);
            } else if (cmd == 1007) {
                TriggerBatchFolderImport();
            } else if (cmd == 1005 && rec) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) + 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (cmd == 1006 && rec) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) - 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
    }

    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

void EnsureExprEditorSubclassed(void* editor) noexcept {
    if (!editor || !g_abi.valid) return;
    HWND edHwnd = GetEditorHwnd(editor);
    if (!edHwnd || !IsWindow(edHwnd)) return;
    HWND mv = GetDlgItem(edHwnd, 1001);
    HWND pv = GetDlgItem(edHwnd, 1003);
    if (!mv || !IsWindow(mv)) return;

    for (auto& rec : g_editors) {
        if (rec.editor == editor && rec.midiViewHwnd == mv && rec.subclassed) return;
    }
    ExprEditorRecord* slot = nullptr;
    for (auto& rec : g_editors) {
        if (rec.editor == editor || rec.midiViewHwnd == mv) { slot = &rec; break; }
    }
    if (!slot) {
        slot = &g_editors[g_editorNext % kExprEditorRingSize];
        ++g_editorNext;
        if (slot->subclassed && slot->midiViewHwnd && IsWindow(slot->midiViewHwnd)) {
            RemoveWindowSubclass(slot->midiViewHwnd, ExprMidiViewSubclassProc, kExprMidiViewSubclassId);
        }
        *slot = ExprEditorRecord{};
    }
    slot->editor = editor;
    slot->editorHwnd = edHwnd;
    slot->midiViewHwnd = mv;
    slot->pianoViewHwnd = pv;
    if (!slot->subclassed) {
        if (SetWindowSubclass(mv, ExprMidiViewSubclassProc, kExprMidiViewSubclassId, reinterpret_cast<DWORD_PTR>(editor))) {
            slot->subclassed = true;
        }
    }
}

// ============================================================================
// 链式原生 Hook
// ============================================================================
void* __fastcall Hook_DrawAllEvents(
    void* editor, void* liceBmp, int x, int y, int w, int h, unsigned char isInline, void* extra) {
    ScopedHookCall guard(g_drawHook);
    auto orig = g_drawHook.Next<DrawAllEventsFn>();
    void* ret = orig ? orig(editor, liceBmp, x, y, w, h, isInline, extra) : nullptr;

    if (!guard.ShouldRun() || !g_modEnabled || isInline != 0 || !editor || !liceBmp || !g_abi.valid || !g_lice.Ready()) {
        return ret;
    }

    EnsureExprEditorSubclassed(editor);

    MediaItem_Take* take = nullptr; MediaItem* item = nullptr; MediaTrack* track = nullptr;
    if (!GetEditorContext(editor, take, item, track) || !track) return ret;

    const int laneCount = g_abi.getNumVelLanes ? g_abi.getNumVelLanes(editor, 0) : 0;
    for (int i = 0; i < laneCount; ++i) {
        const int laneType = GetCCLaneType(editor, i);
        if (!IsExpressionMapLane(track, laneType)) continue;
        int topY = 0;
        const int laneH = g_abi.getVelLaneTopAndH ? g_abi.getVelLaneTopAndH(editor, i, &topY, 0) : 0;
        if (laneH <= 0) continue;
        RenderExpressionMapLane(editor, liceBmp, w, topY, laneH, take, item, track);
    }
    return ret;
}

const char* __fastcall Hook_GetCCLaneDisplayName(
    void* editor, int laneType, int channel, char* outBuf, int outBufSize, char includeNum) {
    ScopedHookCall guard(g_nameHook);
    auto orig = g_nameHook.Next<GetCCLaneNameFn>();
    const char* origRes = orig ? orig(editor, laneType, channel, outBuf, outBufSize, includeNum) : "";

    if (laneType >= 128 && laneType < 256 && origRes && *origRes) {
        if (std::strstr(origRes, "Bank/Program") != nullptr ||
            std::strstr(origRes, "库/音色") != nullptr ||
            std::strstr(origRes, "音色库") != nullptr) {
            g_detectedBankProgLaneType = laneType;
        }
    }

    if (guard.ShouldRun() && g_modEnabled && editor && outBuf && outBufSize > 12 && g_abi.valid) {
        MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
        if (GetEditorContext(editor, tk, it, tr) && tr && IsExpressionMapLane(tr, laneType)) {
            if (const ExpressionMapDef* m = GetTrackBoundMap(tr)) {
                snprintf(outBuf, static_cast<size_t>(outBufSize), "表达映射 · %s", m->name.c_str());
            } else {
                snprintf(outBuf, static_cast<size_t>(outBufSize), "表达映射");
            }
            return outBuf;
        }
    }
    return origRes;
}

BOOL WINAPI Hook_TrackPopupMenu(
    HMENU hMenu, UINT uFlags, int x, int y, int nReserved, HWND hWnd, const RECT* prcRect) {
    ScopedHookCall guard(g_tpmHook);
    auto orig = g_tpmHook.Next<TrackPopupMenuFn>();
    if (!orig) return FALSE;

    NativeMenuCtx* ctx = g_tlsMenuCtx;
    if (!guard.ShouldRun() || !ctx || !g_modEnabled || !hMenu) {
        return orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    }

    MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
    GetEditorContext(ctx->editor, tk, it, tr);
    const ExpressionMapDef* curMap = GetTrackBoundMap(tr);
    const bool isExpr = IsExpressionMapLane(tr, ctx->origLaneType);

    g_menuActions.clear();
    UINT nextId = kMenuCmdBase;
    auto regCmd = [&](MenuCmdAction act) -> UINT {
        const UINT id = nextId++;
        g_menuActions[id] = std::move(act);
        return id;
    };

    HMENU exprSub = CreatePopupMenu();
    if (exprSub) {
        if (!isExpr) {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::BindLaneAsExpr;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("🎭  切换为表达映射").c_str());
        } else {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::UnbindLaneAsExpr;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("↩️  切回 Bank/Program").c_str());
        }
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::OpenSetup;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("⚙️  表达映射管理器...").c_str());
        }
        AppendMenuW(exprSub, MF_SEPARATOR, 0, nullptr);

        auto addFormatSub = [&](const char* title, MapSourceFormat fmt) {
            std::vector<const ExpressionMapDef*> list;
            for (const auto& m : g_maps) {
                if (m.format == fmt) list.push_back(&m);
            }
            if (list.empty()) return;
            HMENU sub = CreatePopupMenu();
            const size_t cap = (std::min)(list.size(), size_t(24));
            for (size_t i = 0; i < cap; ++i) {
                MenuCmdAction a; a.kind = MenuCmdAction::Kind::BindTrackMap; a.strArg = list[i]->id;
                const UINT fl = MF_STRING | ((curMap && curMap->id == list[i]->id) ? MF_CHECKED : 0);
                AppendMenuW(sub, fl, regCmd(a), Utf8ToWide(list[i]->name).c_str());
            }
            if (list.size() > cap) {
                AppendMenuW(sub, MF_SEPARATOR, 0, nullptr);
                MenuCmdAction a; a.kind = MenuCmdAction::Kind::OpenSetup;
                AppendMenuW(sub, MF_STRING, regCmd(a),
                            Utf8ToWide("🔎  全部 " + std::to_string(list.size()) + " 项...").c_str());
            }
            AppendMenuW(exprSub, MF_POPUP, reinterpret_cast<UINT_PTR>(sub), Utf8ToWide(title).c_str());
        };
        addFormatSub("🎹  内置", MapSourceFormat::BuiltIn);
        addFormatSub("🎼  Cubase", MapSourceFormat::CubaseExpressionMap);
        addFormatSub("📚  Reabank", MapSourceFormat::ReaticulateReabank);
        addFormatSub("✏️  自定义", MapSourceFormat::Custom);

        if (curMap) {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::UnbindTrackMap;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("🚫  解除绑定").c_str());
        }
        AppendMenuW(exprSub, MF_SEPARATOR, 0, nullptr);
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::ImportCubase;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("📂  导入 Cubase...").c_str());
        }
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::ImportReabank;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("📂  导入 Reabank...").c_str());
        }
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::ImportFolder;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("📁  导入文件夹...").c_str());
        }

        InsertMenuW(hMenu, 0, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(exprSub),
                    Utf8ToWide("🎭  表达映射").c_str());
    }

    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    const UINT cmd = static_cast<UINT>(ret);
    if (cmd >= kMenuCmdBase && cmd < kMenuCmdLimit && g_menuActions.find(cmd) != g_menuActions.end()) {
        if (tr) {
            const auto& act = g_menuActions[cmd];
            const std::string guid = GetTrackGuidStr(tr);
            switch (act.kind) {
                case MenuCmdAction::Kind::BindLaneAsExpr:
                    if (ctx->ccLanePtr && g_abi.valid) {
                        *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(ctx->ccLanePtr) + g_abi.laneTypeOff) = g_detectedBankProgLaneType;
                    }
                    g_optedOutExprLanes.erase(LaneKey{guid, g_detectedBankProgLaneType});
                    if (!GetTrackBoundMap(tr) && !g_maps.empty()) {
                        g_trackToMapId[guid] = g_maps.front().id;
                        SyncTrackTranslatorJsfx(tr, &g_maps.front());
                    }
                    SaveProjectBindings();
                    InvalidateAllEditors();
                    break;
                case MenuCmdAction::Kind::UnbindLaneAsExpr:
                    g_explicitExprLanes.erase(LaneKey{guid, ctx->origLaneType});
                    g_optedOutExprLanes.insert(LaneKey{guid, ctx->origLaneType});
                    SaveProjectBindings();
                    InvalidateAllEditors();
                    break;
                case MenuCmdAction::Kind::BindTrackMap:
                    if (const ExpressionMapDef* m = FindMapById(act.strArg)) {
                        g_trackToMapId[guid] = m->id;
                        g_optedOutExprLanes.erase(LaneKey{guid, g_detectedBankProgLaneType});
                        if (ctx->ccLanePtr && g_abi.valid && !IsExpressionMapLane(tr, ctx->origLaneType)) {
                            *reinterpret_cast<int*>(reinterpret_cast<uint8_t*>(ctx->ccLanePtr) + g_abi.laneTypeOff) = g_detectedBankProgLaneType;
                        }
                        SaveProjectBindings();
                        SyncTrackTranslatorJsfx(tr, m);
                        InvalidateAllEditors();
                    }
                    break;
                case MenuCmdAction::Kind::UnbindTrackMap:
                    g_trackToMapId.erase(guid);
                    SaveProjectBindings();
                    SyncTrackTranslatorJsfx(tr, nullptr);
                    InvalidateAllEditors();
                    break;
                case MenuCmdAction::Kind::OpenSetup:
                    OpenSetupWindow();
                    break;
                case MenuCmdAction::Kind::ImportCubase:
                    TriggerImportDialog(true);
                    break;
                case MenuCmdAction::Kind::ImportReabank:
                    TriggerImportDialog(false);
                    break;
                case MenuCmdAction::Kind::ImportFolder:
                    TriggerBatchFolderImport();
                    break;
                default:
                    break;
            }
            ctx->handledByMod = true;
        }
        g_menuActions.clear();
        return 0;
    }

    g_menuActions.clear();
    return ret;
}

int64_t __fastcall Hook_ShowCCLaneMenu(
    void* editor, HWND pianoViewHwnd, HWND midiViewHwnd, void* ccLanePtr,
    uint32_t laneIdx, uint32_t inlineH, int64_t packedXY, char isSimpleMenu) {
    ScopedHookCall guard(g_showMenuHook);
    auto orig = g_showMenuHook.Next<ShowCCLaneMenuFn>();
    if (!orig) return 0;

    if (!guard.ShouldRun() || !g_modEnabled || inlineH != 0 || !editor || !ccLanePtr || !g_abi.valid) {
        return orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    }

    NativeMenuCtx ctx;
    ctx.editor = editor;
    ctx.ccLanePtr = ccLanePtr;
    ctx.laneIdx = laneIdx;
    ctx.origLaneType = *reinterpret_cast<const int*>(reinterpret_cast<const uint8_t*>(ccLanePtr) + g_abi.laneTypeOff);

    NativeMenuCtx* prev = g_tlsMenuCtx;
    g_tlsMenuCtx = &ctx;
    const int64_t ret = orig(editor, pianoViewHwnd, midiViewHwnd, ccLanePtr, laneIdx, inlineH, packedXY, isSimpleMenu);
    g_tlsMenuCtx = prev;
    return ret;
}

// ============================================================================
// 后台 AOB 扫描 + 批量原子挂载（0ms 阻塞启动）
// ============================================================================
void LoadLiceApi() noexcept {
    g_lice.fillRect = reinterpret_cast<LiceFillRectFn>(ReaperBridge::GetReaperFunc("LICE_FillRect"));
    g_lice.lineInt = reinterpret_cast<LiceLineIntFn>(ReaperBridge::GetReaperFunc("LICE_LineInt"));
    g_lice.createFont = reinterpret_cast<LiceCreateFontFn>(ReaperBridge::GetReaperFunc("LICE_CreateFont"));
    g_lice.destroyFont = reinterpret_cast<LiceDestroyFontFn>(ReaperBridge::GetReaperFunc("LICE__DestroyFont"));
    g_lice.setFromHFont = reinterpret_cast<LiceSetFromHFontFn>(ReaperBridge::GetReaperFunc("LICE__SetFromHFont"));
    g_lice.setTextColor = reinterpret_cast<LiceSetTextColorFn>(ReaperBridge::GetReaperFunc("LICE__SetTextColor"));
    g_lice.drawText = reinterpret_cast<LiceDrawTextFn>(ReaperBridge::GetReaperFunc("LICE__DrawText"));
}

bool ProbeMidiLaneAbi(HMODULE mod, MidiLaneAbi& out) {
    out = {};
    if (!mod) return false;
    auto resolveCallTarget = [](const uint8_t* callInsn) noexcept -> const uint8_t* {
        if (!callInsn || callInsn[0] != 0xE8) return nullptr;
        return SignatureResolver::ResolveRel32(callInsn + 5, SignatureResolver::ReadI32(callInsn + 1));
    };

    const uint8_t* drawCallSite = SignatureResolver::FindUniqueInText(
        mod,
        "8B 86 ?? ?? 00 00 8B 73 08 44 8B 57 0C C6 44 24 30 00 89 74 24 20 "
        "C1 E0 06 4C 89 5C 24 38 41 89 C1 41 C1 F9 07 41 C1 E9 18 44 03 C8 "
        "41 C1 F9 08 45 2B D1 44 89 54 24 28 4C 89 F1 4C 89 E2 45 33 C0 E8");
    if (!drawCallSite) return false;
    out.dpiScaleOff = SignatureResolver::ReadI32(drawCallSite + 2);
    out.drawAllEventsAddr = const_cast<uint8_t*>(resolveCallTarget(drawCallSite + 65));

    const uint8_t* getNameAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 55 48 83 EC 50 4D 89 CF 45 89 C5 41 89 D4 "
        "49 89 CE 44 89 E1 E8 ?? ?? ?? ?? 89 C5 85 ED 0F 8C ?? ?? ?? ?? 83 FD 09 "
        "0F 8F ?? ?? ?? ?? 41 81 FC A8 00 00 00");
    if (!getNameAddr) return false;
    out.getCCLaneNameAddr = const_cast<uint8_t*>(getNameAddr);

    const uint8_t* showMenuAddr = SignatureResolver::FindUniqueInText(
        mod,
        "55 48 81 EC 70 03 00 00 48 8D 6C 24 40 48 C7 85 00 01 00 00 FE FF FF FF "
        "4C 89 BD ?? ?? ?? ?? 4C 89 B5 ?? ?? ?? ?? 4C 89 AD");
    if (!showMenuAddr) return false;
    out.showCCLaneMenuAddr = const_cast<uint8_t*>(showMenuAddr);

    const uint8_t* p2xAddr = SignatureResolver::FindUniqueInText(
        mod,
        "57 48 83 EC 30 44 0F 29 7C 24 20 44 0F 28 F9 48 89 CF 8B 87 ?? ?? 00 00 "
        "83 F8 04 74 04 85 C0 75 1B 41 0F 28 CF 48 89 F9 E8 ?? ?? ?? ?? 44 0F 28 F8 "
        "F2 44 0F 5C BF ?? ?? 00 00");
    if (!p2xAddr || p2xAddr[71] != 0xE8) return false;
    out.projTimeToPixelX = reinterpret_cast<ProjTimeToPixelXFn>(const_cast<uint8_t*>(p2xAddr));
    out.timebaseOff = SignatureResolver::ReadI32(p2xAddr + 20);
    out.projTimeToPpq = reinterpret_cast<ProjTimeToPpqFn>(const_cast<uint8_t*>(resolveCallTarget(p2xAddr + 40)));
    out.leftEdgeOff = SignatureResolver::ReadI32(p2xAddr + 54);
    out.ppqToProjTime = reinterpret_cast<PpqToProjTimeFn>(const_cast<uint8_t*>(resolveCallTarget(p2xAddr + 71)));
    out.pxPerUnitOff = SignatureResolver::ReadI32(p2xAddr + 85);

    const uint8_t* topHAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 57 56 55 53 48 83 EC 78 44 0F 29 7C 24 50 "
        "44 0F 29 74 24 60 45 89 CF 4C 89 C7 41 89 D4 49 89 CD 45 85 FF 75 0E 49 8B 85");
    if (!topHAddr) return false;
    out.getVelLaneTopAndH = reinterpret_cast<GetVelLaneTopAndHFn>(const_cast<uint8_t*>(topHAddr));
    out.editorHwndOff = SignatureResolver::ReadI32(topHAddr + 48);

    const uint8_t* hitAddr = SignatureResolver::FindUniqueInText(
        mod,
        "41 57 41 56 41 55 41 54 57 56 55 53 48 83 EC 48 44 0F 29 7C 24 30 "
        "4C 89 CD 4C 89 C6 89 D7 49 89 CF 44 8B A4 24 B0 00 00 00 45 85 E4 74 48");
    if (!hitAddr) return false;
    out.hitTestVelLane = reinterpret_cast<HitTestVelLaneFn>(const_cast<uint8_t*>(hitAddr));

    const uint8_t* numLanesCall = SignatureResolver::FindUniqueInText(
        mod,
        "E8 ?? ?? ?? ?? 89 84 24 ?? ?? 00 00 33 D2 41 83 FC 00 0F 45 D7 4C 89 E9 E8");
    if (!numLanesCall) return false;
    const uint8_t* numLanesFn = resolveCallTarget(numLanesCall + 24);
    if (!numLanesFn) return false;
    out.getNumVelLanes = reinterpret_cast<GetNumVelLanesFn>(const_cast<uint8_t*>(numLanesFn));

    const uint8_t* sizeLoad = SignatureResolver::FindFirstInRange(numLanesFn, 48, "8B 81 ?? ?? 00 00 C1 E8 03");
    if (!sizeLoad) return false;
    out.laneListSizeOff = SignatureResolver::ReadI32(sizeLoad + 2);
    out.laneListBufOff = out.laneListSizeOff - 12;
    out.laneTypeOff = 0x38;

    if (!out.drawAllEventsAddr || !out.getCCLaneNameAddr || !out.showCCLaneMenuAddr ||
        out.editorHwndOff < 0x100 || out.editorHwndOff > 0x2000) {
        return false;
    }
    out.valid = true;
    out.statusDetail = "原生表达映射通道 ABI 就绪";
    return true;
}

bool TryInstallHooks() {
    if (g_hooksInstalled.load(std::memory_order_acquire)) return true;
    if (g_hooksUnavailable.load(std::memory_order_acquire)) return false;

    HMODULE midiMod = GetModuleHandleW(L"reaper_midi.dll");
    if (!midiMod) return false;

    if (!g_probeStarted.exchange(true, std::memory_order_acq_rel)) {
        g_probeThread = std::thread([midiMod]() {
            MidiLaneAbi abi;
            const bool ok = ProbeMidiLaneAbi(midiMod, abi);
            g_probedAbi = std::move(abi);
            g_probeSucceeded.store(ok, std::memory_order_release);
            g_probeDone.store(true, std::memory_order_release);
        });
        return false;
    }
    if (!g_probeDone.load(std::memory_order_acquire)) return false;
    if (g_probeThread.joinable()) g_probeThread.join();

    LoadLiceApi();
    if (!g_lice.Ready() || !g_probeSucceeded.load(std::memory_order_acquire)) {
        g_hooksUnavailable.store(true, std::memory_order_release);
        return false;
    }
    g_abi = g_probedAbi;

    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    void* tpmAddr = user32 ? reinterpret_cast<void*>(GetProcAddress(user32, "TrackPopupMenu")) : nullptr;

    const bool ok1 = HookRegistry::RegisterHook(
        "expression-map", "DrawAllEvents", g_abi.drawAllEventsAddr,
        reinterpret_cast<void*>(&Hook_DrawAllEvents), g_drawHook, HookPolicy::Chainable, false);
    const bool ok2 = HookRegistry::RegisterHook(
        "expression-map", "GetCCLaneDisplayName", g_abi.getCCLaneNameAddr,
        reinterpret_cast<void*>(&Hook_GetCCLaneDisplayName), g_nameHook, HookPolicy::Chainable, false);
    const bool ok3 = HookRegistry::RegisterHook(
        "expression-map", "ShowCCLaneMenu", g_abi.showCCLaneMenuAddr,
        reinterpret_cast<void*>(&Hook_ShowCCLaneMenu), g_showMenuHook, HookPolicy::Chainable, false);
    const bool ok4 = tpmAddr && HookRegistry::RegisterHook(
        "expression-map", "TrackPopupMenu", tpmAddr,
        reinterpret_cast<void*>(&Hook_TrackPopupMenu), g_tpmHook, HookPolicy::Chainable, false);

    if (!ok1 || !ok2 || !ok3 || !ok4 || !HookRegistry::EnableModHooksBatched("expression-map")) {
        HookRegistry::DisableModHooks("expression-map", true, 300);
        g_hooksUnavailable.store(true, std::memory_order_release);
        return false;
    }

    g_hooksInstalled.store(true, std::memory_order_release);
    Diagnostics::Log("expression-map: 原生同级表达映射通道已挂载");
    InvalidateAllEditors();
    return true;
}

void SyncBoundTrackArticulationsToContext(bool force) {
    static int s_lastStateCount = -1;
    static ReaProject* s_lastProj = nullptr;
    const ProjectSnapshot ps = ProjectContext::Snapshot();
    if (!force && ps.project == s_lastProj && ps.stateChangeCount == s_lastStateCount) {
        return;
    }
    s_lastProj = ps.project;
    s_lastStateCount = ps.stateChangeCount;

    if (!CountTracks || !GetTrack || !CountTrackMediaItems || !GetTrackMediaItem ||
        !GetActiveTake || !GetMediaItemInfo_Value) {
        return;
    }

    auto makeShortLabel = [](const std::string& name) -> std::string {
        std::string low = name;
        for (char& ch : low) {
            if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
        }
        if (low.find("staccatissimo") != std::string::npos) return "stacc.mo";
        if (low.find("staccato") != std::string::npos) return "stacc.";
        if (low.find("spiccato") != std::string::npos) return "spicc.";
        if (low.find("pizzicato") != std::string::npos) return "pizz.";
        if (low.find("pizz") != std::string::npos) return "pizz.";
        if (low.find("tremolo") != std::string::npos) return "trem.";
        if (low.find("trill") != std::string::npos) return "tr";
        if (low.find("marcato") != std::string::npos) return "marc.";
        if (low.find("legato") != std::string::npos) return "legato";
        if (low.find("sustain") != std::string::npos) return "sust.";
        if (low.find("col legno") != std::string::npos) return "col legno";
        if (low.find("con sord") != std::string::npos) return "con sord.";
        if (low.find("arco") != std::string::npos) return "arco";
        if (low.find("harm") != std::string::npos) return "harm.";
        if (low.find("tenuto") != std::string::npos) return "ten.";
        if (low.find("portato") != std::string::npos) return "port.";
        return name;
    };

    const int tc = CountTracks(nullptr);
    for (int i = 0; i < tc; ++i) {
        MediaTrack* tr = GetTrack(nullptr, i);
        if (!tr) continue;
        const ExpressionMapDef* map = GetTrackBoundMap(tr);
        const std::string guid = GetTrackGuidStr(tr);
        if (guid.empty()) continue;
        if (!map) {
            ArticulationContext::SetTrackArticulations(guid, {}, "expression-map");
            continue;
        }
        std::vector<TimedArticulation> spans;
        const int ic = CountTrackMediaItems(tr);
        for (int k = 0; k < ic; ++k) {
            MediaItem* item = GetTrackMediaItem(tr, k);
            if (!item) continue;
            MediaItem_Take* take = GetActiveTake(item);
            if (!take) continue;
            const double itemPos = GetMediaItemInfo_Value(item, "D_POSITION");
            const double itemLen = GetMediaItemInfo_Value(item, "D_LENGTH");
            const double itemEnd = itemPos + (std::max)(0.05, itemLen);
            const auto evs = ReadTakeArticulations(take, *map);
            std::vector<ActiveArticulationEvent> primary;
            for (const auto& ev : evs) {
                if (ev.group == 1) primary.push_back(ev);
            }
            if (primary.empty()) primary = evs;
            for (size_t e = 0; e < primary.size(); ++e) {
                const auto& ev = primary[e];
                if (ev.slotIdx < 0 || ev.slotIdx >= static_cast<int>(map->slots.size())) continue;
                const auto& slot = map->slots[static_cast<size_t>(ev.slotIdx)];
                double st = ev.projTime;
                if (MIDI_GetProjTimeFromPPQPos) {
                    const double snappedPpq = std::round(ev.ppq / 120.0) * 120.0;
                    if (snappedPpq > ev.ppq && (snappedPpq - ev.ppq) <= 5.0) {
                        st = MIDI_GetProjTimeFromPPQPos(take, snappedPpq);
                    }
                }
                const double et = (e + 1 < primary.size()) ? primary[e + 1].projTime : itemEnd;
                spans.push_back(TimedArticulation{
                    st, (std::max)(st + 0.02, et), slot.name, makeShortLabel(slot.name), slot.colorRgb
                });
            }
        }
        ArticulationContext::SetTrackArticulations(guid, std::move(spans), "expression-map");
    }
}

void OnTimerTick() {
    const ULONGLONG now = GetTickCount64();
    if (g_lastTickMs != 0 && now - g_lastTickMs < 250) return;
    g_lastTickMs = now;

    if (!g_hooksInstalled.load(std::memory_order_acquire) &&
        !g_hooksUnavailable.load(std::memory_order_acquire)) {
        TryInstallHooks();
    }

    const ProjectSnapshot ps = ProjectContext::Snapshot();
    if (ps.project != g_lastProject) {
        g_lastProject = ps.project;
        LoadProjectBindings();
        SyncBoundTrackArticulationsToContext(true);
        InvalidateAllEditors();
    } else if (g_modEnabled) {
        SyncBoundTrackArticulationsToContext(false);
    }
}

// ============================================================================
// Mod 类与自注册
// ============================================================================
class ExpressionMapMod final : public IMod {
public:
    const char* Id() const noexcept override { return "expression-map"; }
    const char* DisplayName() const noexcept override { return "表达映射"; }
    ModDomain Domain() const noexcept override { return ModDomain::Orchestration; }
    int Priority() const noexcept override { return 26; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        g_modEnabled = StateStore::GetBool("mod_expression_map_enabled", true);
        InitBuiltInPresets();
        LoadCustomMaps();
        LoadProjectBindings();

        int actions = 0;
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_OPEN_SETUP",
                "RMF：表达映射管理器",
                []() { OpenSetupWindow(); },
                "🎭  表达映射管理器...",
                "🎭  表达映射",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_OPEN_SETUP_MIDI",
                "RMF：表达映射管理器",
                []() { OpenSetupWindow(); },
                "", "", 32060) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_IMPORT_CUBASE",
                "RMF：导入 Cubase .expressionmap",
                []() { TriggerImportDialog(true); },
                "📂  导入 Cubase...",
                "🎭  表达映射",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_IMPORT_REABANK",
                "RMF：导入 Reabank",
                []() { TriggerImportDialog(false); },
                "📂  导入 Reabank...",
                "🎭  表达映射",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_IMPORT_FOLDER",
                "RMF：导入表达映射文件夹",
                []() { TriggerBatchFolderImport(); },
                "📁  导入文件夹...",
                "🎭  表达映射",
                0) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_TOGGLE_MOD",
                "RMF：启用表达映射通道",
                []() {
                    const bool next = !StateStore::GetBool("mod_expression_map_enabled", true);
                    StateStore::SetBool("mod_expression_map_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🎭  启用表达映射通道",
                "🎭  表达映射",
                0,
                []() -> int { return g_modEnabled ? 1 : 0; }) > 0) {
            ++actions;
        }

        midiChangedToken_ = EventBus::Subscribe("midi_editor.changed", [](const EventPayload&) {
            ReaperBridge::PostUiTask([]() {
                if (g_ui.hwnd && IsWindow(g_ui.hwnd) && IsWindowVisible(g_ui.hwnd)) {
                    RefreshManagerAll();
                }
                InvalidateAllEditors();
            });
        });
        projectStateToken_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            const bool switched = ev.GetBool("project_switched", false);
            ReaperBridge::PostUiTask([switched]() {
                if (switched) {
                    g_lastProject = ProjectContext::Snapshot().project;
                    LoadProjectBindings();
                }
                SyncBoundTrackArticulationsToContext(switched);
                if (switched) {
                    InvalidateAllEditors();
                }
            });
        });

        g_lastProject = ProjectContext::Snapshot().project;
        SyncBoundTrackArticulationsToContext(true);
        timerToken_ = ReaperBridge::AddTimerCallback([]() { OnTimerTick(); });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "表达映射",
            "",
            []() { OpenSetupWindow(); },
            "打开管理器",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native Win32 Expression Map Manager + Zoomable LICE Lane ready";
        return res;
    }

    void OnStateChanged(const StateSnapshot& /*state*/) override {
        g_modEnabled = StateStore::GetBool("mod_expression_map_enabled", true);
        InvalidateAllEditors();
    }

    void Shutdown(bool isProcessTerminating) override {
        if (timerToken_) {
            ReaperBridge::RemoveTimerCallback(timerToken_);
            timerToken_ = 0;
        }
        if (midiChangedToken_) {
            EventBus::Unsubscribe(midiChangedToken_);
            midiChangedToken_ = 0;
        }
        if (projectStateToken_) {
            EventBus::Unsubscribe(projectStateToken_);
            projectStateToken_ = 0;
        }
        for (auto& rec : g_editors) {
            if (rec.subclassed && rec.midiViewHwnd && IsWindow(rec.midiViewHwnd)) {
                RemoveWindowSubclass(rec.midiViewHwnd, ExprMidiViewSubclassProc, kExprMidiViewSubclassId);
            }
            rec = {};
        }
        if (g_ui.hwnd && IsWindow(g_ui.hwnd) && !isProcessTerminating) {
            DestroyWindow(g_ui.hwnd);
            g_ui.hwnd = nullptr;
        }
        if (g_probeThread.joinable()) {
            g_probeThread.join();
        }
        HookRegistry::DisableModHooks(Id(), !isProcessTerminating, 400);
        g_hooksInstalled.store(false, std::memory_order_release);
        if (!isProcessTerminating) {
            ReleaseLiceFont();
        }
    }

private:
    uint64_t timerToken_ = 0;
    EventBus::Token midiChangedToken_ = 0;
    EventBus::Token projectStateToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ExpressionMapMod)
