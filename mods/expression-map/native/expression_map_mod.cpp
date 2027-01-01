#include "rmf/phrase_context.h"
#include "rmf/native_midi_lane_registry.h"
#include "rmf/native_theme.h"
#include "rmf/mod_api.h"

#include <algorithm>
#include <array>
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
#include <unordered_map>
#include <utility>
#include <vector>

#pragma comment(lib, "comdlg32.lib")

namespace rmf::mods {
namespace {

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

inline uint32_t ThemeToLice(rmf::theme::ColorRgb c, uint8_t a = 255) noexcept {
    return LiceRgb(c.r, c.g, c.b, a);
}

inline uint32_t ContrastTextOnRgb(uint32_t rgb) noexcept {
    const int luma = rmf::theme::PerceivedLuma(rmf::theme::FromRgb24(rgb));
    return (luma > 136) ? LiceRgb(18, 22, 28) : LiceRgb(248, 250, 252);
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

using namespace NativeMidiLaneRegistry;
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
    int hoverCompactIdx = -1;
    bool hoverCompactEdge = false;
    uint32_t collapsedGroupMask = 0; // bit (group-1) = 1 表示折叠该分组
    RECT mapPillRc{};
    RECT modeToggleRc{};
    RECT zoomOutRc{};
    RECT zoomInRc{};

    // 紧凑色块边界拖拽状态（Cubase 风格直接拖移演奏法切换时间）
    bool draggingEdge = false;
    ActiveArticulationEvent dragOrigEvt{};
    double dragPreviewSec = 0.0;
    MediaItem_Take* dragTake = nullptr;
    MediaTrack* dragTrack = nullptr;
};

struct LaneRowLayout {
    bool isGroupHeader = false;
    bool collapsed = false;
    int group = 1;
    int slotIdx = -1;
    int topY = 0;
    int height = 28;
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

bool g_modEnabled = true;
bool g_compactStripMode = false;
int g_detectedBankProgLaneType = kDefaultBankProgLaneType;

std::vector<ExpressionMapDef> g_maps;
std::map<std::string, std::string> g_trackToMapId;
std::set<LaneKey> g_explicitExprLanes;
std::set<LaneKey> g_optedOutExprLanes;

std::array<ExprEditorRecord, kExprEditorRingSize> g_editors = {};
size_t g_editorNext = 0;

void* g_liceFont = nullptr;
int g_liceFontPx = 0;
uint64_t g_syncTask = 0;
std::set<std::string> g_publishedTracks;
void QueueArticulationSync();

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
    return ProjectContext::ResolveActiveTrack(true);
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
    if (!tr || g_trackToMapId.empty()) return nullptr;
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
    QueueArticulationSync();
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

void SyncBoundTrackArticulationsToContext();

void SaveProjectBindings() {
    if (!SetProjExtState) return;
    ScopedUndoBlock undo("RMF：更新表达映射绑定");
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
    SyncBoundTrackArticulationsToContext();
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
    if (!take || !MIDI_GetProjTimeFromPPQPos || map.slots.empty()) return out;
    const auto data = MidiEditorContext::Controllers(take);
    if (data->bankPrograms.empty()) return out;
    std::array<int, 128> programs;
    programs.fill(-1);
    for (size_t i = 0; i < map.slots.size(); ++i) {
        const int program = map.slots[i].program;
        if (program >= 0 && program < 128 && programs[program] < 0) programs[program] = static_cast<int>(i);
    }
    struct BankState {
        int curMsb = -1, curLsb = -1;
        int lastMsbIdx = -1, lastLsbIdx = -1;
        double lastMsbPpq = -1e9, lastLsbPpq = -1e9;
    };
    std::array<BankState, 16> banks{};
    for (const auto& ev : data->bankPrograms) {
        if (ev.channel < 0 || ev.channel >= 16) continue;
        auto& [curMsb, curLsb, lastMsbIdx, lastLsbIdx, lastMsbPpq, lastLsbPpq] = banks[ev.channel];
        if (ev.status == 0xB0 && ev.data1 == 0) {
            curMsb = ev.data2;
            lastMsbIdx = ev.index;
            lastMsbPpq = ev.ppq;
        } else if (ev.status == 0xB0 && ev.data1 == 32) {
            curLsb = ev.data2;
            lastLsbIdx = ev.index;
            lastLsbPpq = ev.ppq;
        } else if (ev.status == 0xC0) {
            const bool bankMatch = (curMsb < 0 || curMsb == map.bankMsb) && (curLsb < 0 || curLsb == map.bankLsb);
            if (!bankMatch) continue;
            if (ev.data1 < 0 || ev.data1 >= 128) continue;
            const int matchedSlot = programs[ev.data1];
            if (matchedSlot < 0) continue;

            ActiveArticulationEvent ae;
            ae.ccIndexPc = ev.index;
            if (std::abs(ev.ppq - lastMsbPpq) <= 2.0) ae.ccIndexMsb = lastMsbIdx;
            if (std::abs(ev.ppq - lastLsbPpq) <= 2.0) ae.ccIndexLsb = lastLsbIdx;
            ae.ppq = ev.ppq;
            ae.projTime = MIDI_GetProjTimeFromPPQPos(take, ev.ppq);
            ae.channel = ev.channel;
            ae.program = ev.data1;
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

// 一次编辑只使用一份实时索引，合并重复的 Bank 事件后从后向前删除。
template <class Predicate>
bool DeleteMatchingArticulations(MediaItem_Take* take, const std::vector<ActiveArticulationEvent>& events, Predicate matches) {
    if (!take || !MIDI_DeleteCC) return false;
    std::set<int> indices;
    std::set<int> retainedBanks;
    for (const auto& ev : events) {
        const bool remove = matches(ev);
        if (remove && ev.ccIndexPc >= 0) indices.insert(ev.ccIndexPc);
        auto& banks = remove ? indices : retainedBanks;
        if (ev.ccIndexMsb >= 0) banks.insert(ev.ccIndexMsb);
        if (ev.ccIndexLsb >= 0) banks.insert(ev.ccIndexLsb);
    }
    if (indices.empty()) return false;
    for (auto it = indices.rbegin(); it != indices.rend(); ++it) {
        if (!retainedBanks.contains(*it)) MIDI_DeleteCC(take, *it);
    }
    if (MIDI_Sort) MIDI_Sort(take);
    MidiEditorContext::InvalidateControllers(take);
    return true;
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
    MidiEditorContext::InvalidateControllers(take);
    const auto existing = ReadTakeArticulations(take, map);
    DeleteMatchingArticulations(take, existing, [&](const auto& ev) {
        return ev.channel == 0 && ev.group == slot.group && std::abs(ev.ppq - ppq) <= 18.0;
    });

    MIDI_InsertCC(take, false, false, ppq, 0xB0, 0, 0, map.bankMsb);
    MIDI_InsertCC(take, false, false, ppq, 0xB0, 0, 32, map.bankLsb);
    MIDI_InsertCC(take, false, false, ppq, 0xC0, 0, slot.program, 0);
    if (MIDI_Sort) MIDI_Sort(take);
    MidiEditorContext::InvalidateControllers(take);
    if (UpdateArrange) UpdateArrange();
}

void MoveArticulationEventToTime(MediaItem_Take* take, const ExpressionMapDef& map,
                                 const ActiveArticulationEvent& origEvt, double newProjTime) {
    if (!take || !MIDI_InsertCC || !MIDI_GetPPQPosFromProjTime) return;
    if (origEvt.slotIdx < 0 || origEvt.slotIdx >= static_cast<int>(map.slots.size())) return;

    const auto& slot = map.slots[static_cast<size_t>(origEvt.slotIdx)];
    const double rawPpq = MIDI_GetPPQPosFromProjTime(take, (std::max)(0.0, newProjTime));
    const double newPpq = (std::max)(0.0, rawPpq - 3.0);

    ScopedUndoBlock undo("RMF：移动演奏法切换位置");
    // 先按当前实际索引重新定位并删除旧事件以及新位置附近同组冲突事件
    MidiEditorContext::InvalidateControllers(take);
    const auto curEvts = ReadTakeArticulations(take, map);
    const auto original = [&](const auto& ev) {
        return ev.channel == origEvt.channel && ev.slotIdx == origEvt.slotIdx && std::abs(ev.ppq - origEvt.ppq) < 1e-6;
    };
    if (std::none_of(curEvts.begin(), curEvts.end(), original)) return;
    DeleteMatchingArticulations(take, curEvts, [&](const auto& ev) {
        return original(ev) || (ev.channel == origEvt.channel && ev.group == slot.group && std::abs(ev.ppq - newPpq) <= 18.0);
    });
    MIDI_InsertCC(take, false, false, newPpq, 0xB0, origEvt.channel, 0, map.bankMsb);
    MIDI_InsertCC(take, false, false, newPpq, 0xB0, origEvt.channel, 32, map.bankLsb);
    MIDI_InsertCC(take, false, false, newPpq, 0xC0, origEvt.channel, slot.program, 0);
    if (MIDI_Sort) MIDI_Sort(take);
    MidiEditorContext::InvalidateControllers(take);
    if (UpdateArrange) UpdateArrange();
}

bool IsCompactModeEffective(int bodyH, double dpi) noexcept {
    return g_compactStripMode || bodyH < static_cast<int>(std::lround(64.0 * dpi));
}

double VisualArticulationProjTime(MediaItem_Take* take, const ActiveArticulationEvent& ev) noexcept {
    if (take && MIDI_GetProjTimeFromPPQPos) {
        const double snappedPpq = std::round(ev.ppq / 120.0) * 120.0;
        if (snappedPpq > ev.ppq && (snappedPpq - ev.ppq) <= 5.0) {
            return MIDI_GetProjTimeFromPPQPos(take, snappedPpq);
        }
    }
    return ev.projTime;
}

std::vector<ActiveArticulationEvent> FilterPrimaryArticulations(const std::vector<ActiveArticulationEvent>& events) {
    std::vector<ActiveArticulationEvent> primary;
    for (const auto& ev : events) {
        if (ev.group == 1) primary.push_back(ev);
    }
    return primary.empty() ? events : primary;
}

// ============================================================================
// MIDI 编辑器几何与上下文辅助
// ============================================================================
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

bool IsExpressionMapLane(MediaTrack* tr, int laneType, const std::string* knownGuid = nullptr) noexcept {
    if (!tr || laneType == -1) return false;
    if (g_optedOutExprLanes.empty() && g_explicitExprLanes.empty()) return laneType == g_detectedBankProgLaneType;
    const LaneKey lk{knownGuid ? *knownGuid : GetTrackGuidStr(tr), laneType};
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
double GetEditorDpiScale(void* editor) noexcept { return GetEditorDpiScale256(editor) / 256.0; }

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
    const auto& pal = rmf::theme::CurrentPalette();

    // 1. 保留顶部 divH（~9*dpi px）给 REAPER 原生分隔条拖拽调高，绝不覆盖！
    const int bodyTop = laneTopY + divH;
    const int bodyH = laneH - divH;
    if (bodyH < 16) return;

    const bool compact = IsCompactModeEffective(bodyH, dpi);
    const int sumH = compact
                         ? bodyH
                         : std::clamp(static_cast<int>(std::lround(26.0 * dpi)), 24, 42);
    const int fontPx = compact
                           ? std::clamp(static_cast<int>(std::lround(12.5 * dpi)), 12, 20)
                           : std::clamp((rowH * 14) / 28, 13, 24);
    EnsureLiceFont(fontPx);

    g_lice.fillRect(liceBmp, 0, bodyTop, viewW, bodyH, ThemeToLice(pal.midiBg), 1.0f, 0);

    // 垂直小节/拍网格线（跟随 REAPER 主题网格色）
    if (TimeMap2_timeToBeats && TimeMap2_beatsToTime) {
        const double tLeft = (std::max)(0.0, EditorXToProjTime(editor, 0.0));
        const double tRight = EditorXToProjTime(editor, static_cast<double>(viewW));
        int measL = 0, measR = 0;
        TimeMap2_timeToBeats(nullptr, tLeft, &measL, nullptr, nullptr, nullptr);
        TimeMap2_timeToBeats(nullptr, tRight, &measR, nullptr, nullptr, nullptr);
        const int span = std::clamp(measR - measL + 2, 1, 256);
        for (int m = (std::max)(0, measL - 1); m <= measL + span; ++m) {
            const double tm = TimeMap2_beatsToTime(nullptr, 0.0, &m);
            const int mx = static_cast<int>(std::lround(EditorProjTimeToX(editor, tm)));
            if (mx >= 0 && mx < viewW) {
                g_lice.fillRect(liceBmp, mx, bodyTop, 1, bodyH, ThemeToLice(pal.midiGridMajor), 0.9f, 0);
            }
            for (int b = 1; b < 4; ++b) {
                const double tb = TimeMap2_beatsToTime(nullptr, static_cast<double>(b), &m);
                const int bx = static_cast<int>(std::lround(EditorProjTimeToX(editor, tb)));
                if (bx >= 0 && bx < viewW) {
                    g_lice.fillRect(liceBmp, bx, bodyTop, 1, bodyH, ThemeToLice(pal.midiGridMinor), 0.7f, 0);
                }
            }
        }
    }

    const int sumY = bodyTop;
    const ExpressionMapDef* map = GetTrackBoundMap(tr);
    if (!map) {
        g_lice.fillRect(liceBmp, 0, sumY, viewW, sumH, ThemeToLice(pal.midiHeaderBg), 0.92f, 0);
        const int bw = (std::min)(viewW - 24, static_cast<int>(std::lround(156.0 * dpi)));
        const int bh = (std::min)(bodyH - 4, static_cast<int>(std::lround(26.0 * dpi)));
        const int bx = (viewW - bw) / 2;
        const int by = bodyTop + (bodyH - bh) / 2;
        g_lice.fillRect(liceBmp, bx, by, bw, bh, ThemeToLice(pal.btnBg), 0.96f, 0);
        DrawLiceRectOutline(liceBmp, bx, by, bw, bh, ThemeToLice(pal.accent), 0.95f);
        DrawLiceText(liceBmp, "绑定表达映射...", bx + 8, by, bw - 16, bh, ThemeToLice(pal.textPrimary),
                     DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
        if (rec) {
            rec->mapPillRc = RECT{bx, by, bx + bw, by + bh};
            rec->modeToggleRc = RECT{};
            rec->zoomOutRc = RECT{};
            rec->zoomInRc = RECT{};
        }
        return;
    }

    const auto events = ReadTakeArticulations(take, *map);
    double itemEndSec = EditorXToProjTime(editor, static_cast<double>(viewW));
    if (item && GetMediaItemInfo_Value) {
        const double pos = GetMediaItemInfo_Value(item, "D_POSITION");
        const double len = GetMediaItemInfo_Value(item, "D_LENGTH");
        if (len > 0.01) itemEndSec = pos + len;
    }

    // 顶部摘要条 / 紧凑单行底板（紧凑模式下保留半透明网格透出，对齐 Cubase 单行视觉）
    g_lice.fillRect(liceBmp, 0, sumY, viewW, sumH, ThemeToLice(pal.midiHeaderBg), compact ? 0.55f : 0.96f, 0);
    g_lice.fillRect(liceBmp, 0, sumY + sumH - 1, viewW, 1, ThemeToLice(pal.border), 0.9f, 0);

    // 左侧映射名称紧凑胶囊
    const std::string hdrLabel = map->name;
    const int maxPillW = compact ? static_cast<int>(std::lround(148.0 * dpi)) : static_cast<int>(std::lround(240.0 * dpi));
    const int hdrPillW = std::clamp(EstimateUtf8DisplayWidthPx(hdrLabel, fontPx) + 22, 72, maxPillW);
    const int pillPadY = compact ? (std::max)(2, (sumH - static_cast<int>(std::lround(24.0 * dpi))) / 2) : 3;
    const int hdrPillH = (std::max)(16, sumH - pillPadY * 2);
    g_lice.fillRect(liceBmp, 6, sumY + pillPadY, hdrPillW, hdrPillH, ThemeToLice(pal.btnBg), 0.96f, 0);
    DrawLiceRectOutline(liceBmp, 6, sumY + pillPadY, hdrPillW, hdrPillH, ThemeToLice(pal.border), 0.9f);
    DrawLiceText(liceBmp, hdrLabel, 12, sumY + pillPadY, hdrPillW - 12, hdrPillH, ThemeToLice(pal.textPrimary));

    // 右侧工具按钮：展开/紧凑单行切换按钮 (+ 展开模式下的 − / + 行高缩放按钮)
    const int btnSize = std::clamp(sumH - 6, 16, static_cast<int>(std::lround(24.0 * dpi)));
    const int btnY = sumY + (sumH - btnSize) / 2;
    int rightBound = viewW - 8;

    RECT zoomInRc{}, zoomOutRc{}, modeRc{};
    if (!compact) {
        const int zoomInX = rightBound - btnSize;
        const int zoomOutX = zoomInX - btnSize - 4;
        const int modeX = zoomOutX - btnSize - 4;
        zoomInRc = RECT{zoomInX, btnY, zoomInX + btnSize, btnY + btnSize};
        zoomOutRc = RECT{zoomOutX, btnY, zoomOutX + btnSize, btnY + btnSize};
        modeRc = RECT{modeX, btnY, modeX + btnSize, btnY + btnSize};
        rightBound = modeX - 8;
    } else {
        const int modeX = rightBound - btnSize;
        modeRc = RECT{modeX, btnY, modeX + btnSize, btnY + btnSize};
        rightBound = modeX - 8;
    }
    if (rec) {
        rec->mapPillRc = RECT{6, sumY + pillPadY, 6 + hdrPillW, sumY + pillPadY + hdrPillH};
        rec->modeToggleRc = modeRc;
        rec->zoomOutRc = zoomOutRc;
        rec->zoomInRc = zoomInRc;
    }

    auto primaryEvts = FilterPrimaryArticulations(events);
    const int blockMinX = 6 + hdrPillW + 8;
    const int blockTopY = sumY + (compact ? 2 : 3);
    const int blockH = (std::max)(14, sumH - (compact ? 4 : 6));

    // 绘制连续延伸至下一次切换的 Cubase 风格彩色奏法区段块
    for (size_t i = 0; i < primaryEvts.size(); ++i) {
        const auto& ev = primaryEvts[i];
        const bool draggingThis = (rec && rec->draggingEdge &&
                                   rec->dragOrigEvt.slotIdx == ev.slotIdx &&
                                   std::abs(rec->dragOrigEvt.ppq - ev.ppq) <= 4.0);
        const double startT = draggingThis ? rec->dragPreviewSec : VisualArticulationProjTime(take, ev);
        double endT = itemEndSec;
        if (i + 1 < primaryEvts.size()) {
            const auto& nextEv = primaryEvts[i + 1];
            const bool draggingNext = (rec && rec->draggingEdge &&
                                       rec->dragOrigEvt.slotIdx == nextEv.slotIdx &&
                                       std::abs(rec->dragOrigEvt.ppq - nextEv.ppq) <= 4.0);
            endT = draggingNext ? rec->dragPreviewSec : VisualArticulationProjTime(take, nextEv);
        }

        int x1 = static_cast<int>(std::lround(EditorProjTimeToX(editor, startT)));
        int x2 = static_cast<int>(std::lround(EditorProjTimeToX(editor, endT)));
        if (rightBound <= blockMinX || x2 <= blockMinX || x1 >= rightBound) continue;
        const bool edgeVisible = x1 >= blockMinX;
        x1 = (std::max)(x1, blockMinX);
        x2 = (std::min)(rightBound, (std::max)(x1 + 6, x2));

        const auto& slot = map->slots[static_cast<size_t>(ev.slotIdx)];
        const bool hovered = (rec && rec->hoverCompactIdx == static_cast<int>(i));
        const float fillAlpha = compact ? (hovered || draggingThis ? 0.96f : 0.86f) : 0.92f;

        g_lice.fillRect(liceBmp, x1, blockTopY, x2 - x1 - 1, blockH, RgbToLice(slot.colorRgb), fillAlpha, 0);
        // 左侧边界拖拽手柄强化条
        if (edgeVisible) {
            const bool hotEdge = draggingThis || (hovered && rec && rec->hoverCompactEdge);
            g_lice.fillRect(liceBmp, x1, blockTopY, hotEdge ? 4 : 3, blockH,
                            hotEdge ? ThemeToLice(pal.textPrimary) : RgbToLice(slot.colorRgb), 1.0f, 0);
        }
        DrawLiceRectOutline(liceBmp, x1, blockTopY, x2 - x1 - 1, blockH,
                            draggingThis ? ThemeToLice(pal.accent) : ThemeToLice(pal.border), 0.95f);
        if (x2 - x1 > 22) {
            DrawLiceText(liceBmp, slot.name, x1 + 7, blockTopY, x2 - x1 - 11, blockH,
                         ContrastTextOnRgb(slot.colorRgb));
        }
    }

    auto drawHeaderBtn = [&](const RECT& r, const char* sym, bool active = false) {
        if (r.right <= r.left) return;
        g_lice.fillRect(liceBmp, r.left, r.top, r.right - r.left, r.bottom - r.top,
                        ThemeToLice(active ? pal.btnActiveBg : pal.btnBg), 0.96f, 0);
        DrawLiceRectOutline(liceBmp, r.left, r.top, r.right - r.left, r.bottom - r.top,
                            ThemeToLice(active ? pal.accent : pal.border), 0.9f);
        DrawLiceText(liceBmp, sym, r.left, r.top - 1, r.right - r.left, r.bottom - r.top,
                     ThemeToLice(pal.textPrimary), DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    };

    drawHeaderBtn(modeRc, compact ? "▼" : "▬", g_compactStripMode);
    if (!compact) {
        drawHeaderBtn(zoomOutRc, "-");
        drawHeaderBtn(zoomInRc, "+");
    }

    // 紧凑单行模式到此完成绘制，不展开下方多行泳道矩阵
    if (compact) return;

    // 3. 分组泳道（支持行高缩放与分组折叠，全部配色跟随宿主主题）
    const int scrollRow = rec ? rec->scrollRow : 0;
    const int hoverSlot = rec ? rec->hoverSlotIdx : -1;
    const uint32_t collapsedMask = rec ? rec->collapsedGroupMask : 0;
    int totalLogicalRows = 0;
    const auto rows = BuildLaneRowLayouts(*map, laneTopY, laneH, divH, sumH, scrollRow, rowH, collapsedMask, &totalLogicalRows);

    if (!primaryEvts.empty()) {
        const int actX1 = std::clamp(static_cast<int>(std::lround(EditorProjTimeToX(editor, VisualArticulationProjTime(take, primaryEvts.front())))), 0, viewW - 8);
        const int actX2 = std::clamp(static_cast<int>(std::lround(EditorProjTimeToX(editor, itemEndSec))), actX1, viewW - 8);
        if (actX2 > actX1) {
            g_lice.fillRect(liceBmp, actX1, sumY + sumH, actX2 - actX1, laneTopY + laneH - (sumY + sumH),
                            ThemeToLice(pal.accent), 0.06f, 0);
        }
    }

    // 一次计算各互斥组的下一事件，按插槽索引绘制，避免每一行遍历和复制全部事件。
    std::vector<std::vector<std::pair<int, int>>> blocks(map->slots.size());
    std::unordered_map<int, int> nextX;
    const int itemEndX = static_cast<int>(std::lround(EditorProjTimeToX(editor, itemEndSec)));
    for (auto it = events.rbegin(); it != events.rend(); ++it) {
        const int x1 = static_cast<int>(std::lround(EditorProjTimeToX(editor, VisualArticulationProjTime(take, *it))));
        const auto next = nextX.find(it->group);
        const int x2 = next == nextX.end() ? itemEndX : next->second;
        nextX[it->group] = x1;
        if (x2 > 0 && x1 < viewW - 8) blocks[it->slotIdx].emplace_back(x1, x2);
    }

    for (const auto& row : rows) {
        if (row.topY >= laneTopY + laneH) break;
        const int rh = (std::min)(row.height, laneTopY + laneH - row.topY);
        if (rh <= 4) continue;

        if (row.isGroupHeader) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW - 8, rh, ThemeToLice(pal.toolbarBg), 1.0f, 0);
            g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW - 8, 1, ThemeToLice(pal.border), 1.0f, 0);
            char gbuf[48] = {};
            snprintf(gbuf, sizeof(gbuf), "%s 分组 %d", row.collapsed ? "▶" : "▼", row.group);
            const int gw = (std::max)(140, EstimateUtf8DisplayWidthPx(gbuf, fontPx) + 24);
            DrawLiceText(liceBmp, gbuf, 10, row.topY, gw, rh, ThemeToLice(pal.textSecondary));
            continue;
        }

        const auto& slot = map->slots[static_cast<size_t>(row.slotIdx)];
        if (row.slotIdx == hoverSlot) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW - 8, rh, ThemeToLice(pal.accent), 0.14f, 0);
        }
        g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW - 8, 1, ThemeToLice(pal.borderSubtle), 0.85f, 0);

        // 绘制持续演奏法块
        const auto& slotBlocks = blocks[row.slotIdx];
        for (auto it = slotBlocks.rbegin(); it != slotBlocks.rend(); ++it) {
            const int x1 = (std::max)(0, it->first);
            const int x2 = (std::min)(viewW - 8, (std::max)(x1 + 10, it->second));

            g_lice.fillRect(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, RgbToLice(slot.colorRgb), 0.82f, 0);
            g_lice.fillRect(liceBmp, x1, row.topY + 2, 4, rh - 4, RgbToLice(slot.colorRgb), 1.0f, 0);
            DrawLiceRectOutline(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, ThemeToLice(pal.border), 0.9f);
            if (x2 - x1 > 26) {
                DrawLiceText(liceBmp, slot.name, x1 + 8, row.topY + 2, x2 - x1 - 12, rh - 4, ContrastTextOnRgb(slot.colorRgb));
            }
        }

        // 左侧高可读性水平徽章（含完整名称 + 键位提示，零截断！）
        const std::string hint = FormatSlotShortHint(slot);
        const std::string pillText = hint.empty() ? slot.name : (slot.name + "  " + hint);
        const int pillW = std::clamp(EstimateUtf8DisplayWidthPx(pillText, fontPx) + 26, 84, 300);
        const int pillH = (std::max)(18, rh - 6);
        const int pillY = row.topY + (rh - pillH) / 2;
        g_lice.fillRect(liceBmp, 6, pillY, pillW, pillH, ThemeToLice(pal.surfaceBg), 0.95f, 0);
        g_lice.fillRect(liceBmp, 6, pillY, 4, pillH, RgbToLice(slot.colorRgb), 1.0f, 0);
        DrawLiceRectOutline(liceBmp, 6, pillY, pillW, pillH, ThemeToLice(pal.border), 0.85f);
        DrawLiceText(liceBmp, pillText, 14, pillY, pillW - 12, pillH, ThemeToLice(pal.textPrimary));
    }

    // 右侧细滚动条指示器
    const int contentTop = sumY + sumH;
    const int contentH = (std::max)(1, laneTopY + laneH - contentTop);
    if (totalLogicalRows > static_cast<int>(rows.size()) && totalLogicalRows > 0) {
        g_lice.fillRect(liceBmp, viewW - 7, contentTop, 7, contentH, ThemeToLice(pal.wellBg), 0.9f, 0);
        const int thumbH = (std::max)(18, (contentH * static_cast<int>(rows.size())) / totalLogicalRows);
        const int maxScroll = (std::max)(1, totalLogicalRows - static_cast<int>(rows.size()));
        const int thumbY = contentTop + ((contentH - thumbH) * std::clamp(scrollRow, 0, maxScroll)) / maxScroll;
        g_lice.fillRect(liceBmp, viewW - 6, thumbY, 5, thumbH, ThemeToLice(pal.border), 0.95f, 0);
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
        const double dpi = NativeUi::GetDpiScale(hwnd);
        const int keyFontPx = (std::max)(11, static_cast<int>(std::lround(11.0 * dpi)));
        const int keyLabelH = static_cast<int>(std::lround(17.0 * dpi));
        const double whiteW = static_cast<double>(W) / 14.0;
        SetBkMode(dc, TRANSPARENT);
        HFONT fSmall = CreateFontW(-keyFontPx, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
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
                RECT lb{kr.left, H - keyLabelH, kr.right, H - 2};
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

// 紧凑单行模式：点击色块条弹出原生演奏法菜单一键插入/切换
void ShowCompactArticulationPicker(HWND hwnd, POINT scrPt, MediaItem_Take* take,
                                   const ExpressionMapDef& map, double projTime, int activeSlotIdx) {
    HMENU m = CreatePopupMenu();
    if (!m) return;

    int prevGroup = -1;
    for (size_t i = 0; i < map.slots.size(); ++i) {
        const auto& sl = map.slots[i];
        if (prevGroup != -1 && sl.group != prevGroup) {
            AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
        }
        prevGroup = sl.group;
        const std::string hint = FormatSlotShortHint(sl);
        const std::string lbl = hint.empty() ? sl.name : (sl.name + "\t" + hint);
        const UINT flags = MF_STRING | (static_cast<int>(i) == activeSlotIdx ? MF_CHECKED : 0);
        AppendMenuW(m, flags, 2000u + static_cast<UINT>(i), Utf8ToWide(lbl).c_str());
    }

    NativeUi::PreparePopup(hwnd, m);
    const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_LEFTALIGN | TPM_TOPALIGN,
                                                        scrPt.x, scrPt.y, hwnd, nullptr));
    DestroyMenu(m);

    if (cmd >= 2000u && cmd < 2000u + map.slots.size()) {
        const int slotIdx = static_cast<int>(cmd - 2000u);
        InsertArticulationAtTime(take, map, slotIdx, projTime);
        AuditionArticulationSlot(map.slots[static_cast<size_t>(slotIdx)]);
        InvalidateAllEditors();
    }
}

// ============================================================================
// midiview 鼠标交互（紧凑单行直接切段/拖移边界 + 泳道插入/折叠/缩放 + 右键菜单）
// ============================================================================
std::optional<LRESULT> OnLaneInput(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, void* editor) {
    if (msg == WM_NCDESTROY) {
        for (auto& rec : g_editors) {
            if (rec.midiViewHwnd == hwnd) {
                rec.subclassed = false;
                rec.midiViewHwnd = nullptr;
                rec.draggingEdge = false;
            }
        }
        return std::nullopt;
    }

    if (!g_modEnabled || !g_abi.valid || !editor || !g_abi.hitTestVelLane) {
        return std::nullopt;
    }

    auto hitExprLane = [&](int y, int& outLaneIdx, int& outLaneType, int& outTopY, int& outH,
                           MediaItem_Take*& outTake, MediaItem*& outItem, MediaTrack*& outTr) -> bool {
        outLaneIdx = HitTest(editor, y, &outTopY, &outH);
        if (outLaneIdx < 0 || outH <= 0) return false;
        // 关键：顶部 divH（~9*dpi px）原生通道分隔条完全放行给 REAPER，确保可像原生 CC 通道一样自由拖拽调高！
        if (y < outTopY + GetLaneDividerHeight(editor)) return false;
        outLaneType = GetCCLaneType(editor, outLaneIdx);
        if (!GetEditorContext(editor, outTake, outItem, outTr) || !outTr) return false;
        return IsExpressionMapLane(outTr, outLaneType);
    };

    auto hitCompactBlock = [&](ExprEditorRecord* rec, MediaItem_Take* tk, MediaItem* it,
                               const ExpressionMapDef& map, int x, double dpi,
                               int& outIdx, bool& outOnEdge, ActiveArticulationEvent& outEvt) -> bool {
        outIdx = -1;
        outOnEdge = false;
        const auto primary = FilterPrimaryArticulations(ReadTakeArticulations(tk, map));
        if (primary.empty()) return false;
        double itemEndSec = EditorXToProjTime(editor, 20000.0);
        if (it && GetMediaItemInfo_Value) {
            const double pos = GetMediaItemInfo_Value(it, "D_POSITION");
            const double len = GetMediaItemInfo_Value(it, "D_LENGTH");
            if (len > 0.01) itemEndSec = pos + len;
        }
        const int minX = rec ? (rec->mapPillRc.right + 8) : 96;
        const int maxX = (rec && rec->modeToggleRc.left > minX) ? (rec->modeToggleRc.left - 8) : 10000;
        const int edgeTol = (std::max)(5, static_cast<int>(std::lround(6.0 * dpi)));

        // 优先命中左边界拖动手柄
        for (size_t i = 0; i < primary.size(); ++i) {
            const int x1 = static_cast<int>(std::lround(EditorProjTimeToX(editor, VisualArticulationProjTime(tk, primary[i]))));
            if (x1 >= minX && x1 < maxX && std::abs(x - x1) <= edgeTol) {
                outIdx = static_cast<int>(i);
                outOnEdge = true;
                outEvt = primary[i];
                return true;
            }
        }
        // 再命中色块主体
        for (size_t i = 0; i < primary.size(); ++i) {
            const double st = VisualArticulationProjTime(tk, primary[i]);
            const double et = (i + 1 < primary.size()) ? VisualArticulationProjTime(tk, primary[i + 1]) : itemEndSec;
            const int start = static_cast<int>(std::lround(EditorProjTimeToX(editor, st)));
            const int end = static_cast<int>(std::lround(EditorProjTimeToX(editor, et)));
            if (end <= minX || start >= maxX) continue;
            const int x1 = (std::max)(start, minX);
            const int x2 = (std::min)(maxX, (std::max)(x1 + 6, end));
            if (x >= x1 && x <= x2) {
                outIdx = static_cast<int>(i);
                outOnEdge = false;
                outEvt = primary[i];
                return true;
            }
        }
        return false;
    };

    switch (msg) {
        case WM_SETCURSOR: {
            if (LOWORD(lParam) == HTCLIENT) {
                ExprEditorRecord* rec = FindEditorRec(editor);
                if (rec && (rec->draggingEdge || rec->hoverCompactEdge)) {
                    SetCursor(LoadCursorW(nullptr, IDC_SIZEWE));
                    return TRUE;
                }
            }
            return std::nullopt;
        }

        case WM_MOUSEMOVE: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            ExprEditorRecord* rec = FindEditorRec(editor);
            if (rec && rec->draggingEdge) {
                const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
                rec->dragPreviewSec = SnapTimeToGrid(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            int newHoverSlot = -1;
            int newHoverCompact = -1;
            bool newHoverEdge = false;
            if (hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                if (const ExpressionMapDef* map = GetTrackBoundMap(tr)) {
                    const double dpi = GetEditorDpiScale(editor);
                    const int divH = GetLaneDividerHeight(editor);
                    const int bodyH = lh - divH;
                    const bool compact = IsCompactModeEffective(bodyH, dpi);
                    const int sumH = compact ? bodyH : std::clamp(static_cast<int>(std::lround(26.0 * dpi)), 24, 42);
                    if (pt.y >= topY + divH && pt.y <= topY + divH + sumH) {
                        ActiveArticulationEvent tmp{};
                        hitCompactBlock(rec, tk, it, *map, pt.x, dpi, newHoverCompact, newHoverEdge, tmp);
                    } else if (!compact) {
                        const int rowH = ResolveEditorRowHeight(editor, rec);
                        const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                              rec ? rec->scrollRow : 0, rowH,
                                                              rec ? rec->collapsedGroupMask : 0);
                        for (const auto& r : rows) {
                            if (!r.isGroupHeader && pt.y >= r.topY && pt.y < r.topY + r.height) {
                                newHoverSlot = r.slotIdx;
                                break;
                            }
                        }
                    }
                }
            }
            if (rec && (rec->hoverSlotIdx != newHoverSlot ||
                        rec->hoverCompactIdx != newHoverCompact ||
                        rec->hoverCompactEdge != newHoverEdge)) {
                rec->hoverSlotIdx = newHoverSlot;
                rec->hoverCompactIdx = newHoverCompact;
                rec->hoverCompactEdge = newHoverEdge;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return std::nullopt;
        }

        case WM_MOUSEWHEEL: {
            POINT scrPt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            POINT clPt = scrPt;
            ScreenToClient(hwnd, &clPt);
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (hitExprLane(clPt.y, li, lt, topY, lh, tk, it, tr)) {
                const double dpi = GetEditorDpiScale(editor);
                const int divH = GetLaneDividerHeight(editor);
                if (IsCompactModeEffective(lh - divH, dpi)) return std::nullopt;
                if (ExprEditorRecord* rec = FindEditorRec(editor)) {
                    const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                    if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                        const int curH = ResolveEditorRowHeight(editor, rec);
                        rec->rowHeight = std::clamp(curH + (delta > 0 ? 6 : -6), 22, 72);
                    } else {
                        rec->scrollRow = (std::max)(0, rec->scrollRow + (delta > 0 ? -1 : 1));
                    }
                    InvalidateRect(hwnd, nullptr, FALSE);
                    return 0;
                }
            }
            return std::nullopt;
        }

        case WM_LBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (!hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                return std::nullopt;
            }

            ExprEditorRecord* rec = FindEditorRec(editor);
            const ExpressionMapDef* map = GetTrackBoundMap(tr);
            if (!map) {
                OpenSetupWindow();
                return 0;
            }

            // 切换紧凑单行 / 展开泳道矩阵按钮
            if (rec && PtInRect(&rec->modeToggleRc, pt)) {
                g_compactStripMode = !g_compactStripMode;
                StateStore::SetBool("expr_map_compact_mode", g_compactStripMode, true);
                InvalidateAllEditors();
                return 0;
            }
            if (rec && PtInRect(&rec->mapPillRc, pt)) {
                OpenSetupWindow();
                return 0;
            }
            if (rec && rec->zoomOutRc.right > rec->zoomOutRc.left && PtInRect(&rec->zoomOutRc, pt)) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) - 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (rec && rec->zoomInRc.right > rec->zoomInRc.left && PtInRect(&rec->zoomInRc, pt)) {
                rec->rowHeight = std::clamp(ResolveEditorRowHeight(editor, rec) + 6, 22, 72);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }

            const double dpi = GetEditorDpiScale(editor);
            const int divH = GetLaneDividerHeight(editor);
            const int bodyH = lh - divH;
            const bool compact = IsCompactModeEffective(bodyH, dpi);
            const int sumH = compact ? bodyH : std::clamp(static_cast<int>(std::lround(26.0 * dpi)), 24, 42);
            const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const double projT = SnapTimeToGrid(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);

            // 紧凑单行模式或顶部摘要条：拖移边界 或 单击直接弹出演奏法选择器切段
            if (pt.y >= topY + divH && pt.y <= topY + divH + sumH) {
                int hitIdx = -1;
                bool onEdge = false;
                ActiveArticulationEvent hitEvt{};
                const bool hit = hitCompactBlock(rec, tk, it, *map, pt.x, dpi, hitIdx, onEdge, hitEvt);
                if (hit && onEdge && rec) {
                    rec->draggingEdge = true;
                    rec->dragOrigEvt = hitEvt;
                    rec->dragPreviewSec = VisualArticulationProjTime(tk, hitEvt);
                    rec->dragTake = tk;
                    rec->dragTrack = tr;
                    SetCapture(hwnd);
                    return 0;
                }
                POINT scr = pt;
                ClientToScreen(hwnd, &scr);
                ShowCompactArticulationPicker(hwnd, scr, tk, *map, projT, hit ? hitEvt.slotIdx : -1);
                return 0;
            }

            if (!compact) {
                const int rowH = ResolveEditorRowHeight(editor, rec);
                const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                      rec ? rec->scrollRow : 0, rowH,
                                                      rec ? rec->collapsedGroupMask : 0);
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
            }
            return 0;
        }

        case WM_LBUTTONUP:
        case WM_CAPTURECHANGED: {
            ExprEditorRecord* rec = FindEditorRec(editor);
            if (rec && rec->draggingEdge) {
                const ActiveArticulationEvent origEvt = rec->dragOrigEvt;
                const double nextSec = rec->dragPreviewSec;
                MediaItem_Take* tk = rec->dragTake;
                MediaTrack* tr = rec->dragTrack;
                rec->draggingEdge = false;
                rec->dragTake = nullptr;
                rec->dragTrack = nullptr;
                if (GetCapture() == hwnd) ReleaseCapture();
                if (msg == WM_LBUTTONUP && tk && tr) {
                    if (const ExpressionMapDef* map = GetTrackBoundMap(tr)) {
                        MoveArticulationEventToTime(tk, *map, origEvt, nextSec);
                    }
                }
                InvalidateAllEditors();
                return 0;
            }
            return std::nullopt;
        }

        case WM_RBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int li = -1, lt = -1, topY = 0, lh = 0;
            MediaItem_Take* tk = nullptr; MediaItem* it = nullptr; MediaTrack* tr = nullptr;
            if (!hitExprLane(pt.y, li, lt, topY, lh, tk, it, tr)) {
                return std::nullopt;
            }

            HMENU menu = CreatePopupMenu();
            if (!menu) return 0;

            const double dpi = GetEditorDpiScale(editor);
            const int divH = GetLaneDividerHeight(editor);
            const int bodyH = lh - divH;
            const bool compact = IsCompactModeEffective(bodyH, dpi);
            const int sumH = compact ? bodyH : std::clamp(static_cast<int>(std::lround(26.0 * dpi)), 24, 42);
            const ExpressionMapDef* map = GetTrackBoundMap(tr);
            const double clickT = EditorXToProjTime(editor, static_cast<double>(pt.x));
            const double snapT = SnapTimeToGrid(clickT, (GetKeyState(VK_SHIFT) & 0x8000) != 0);
            std::vector<ActiveArticulationEvent> evts;
            int hitEvtIdx = -1;
            ExprEditorRecord* rec = FindEditorRec(editor);
            if (map) {
                MidiEditorContext::InvalidateControllers(tk);
                evts = ReadTakeArticulations(tk, *map);
                int rowSlot = -1;
                if (!compact && pt.y > topY + divH + sumH) {
                    const int rowH = ResolveEditorRowHeight(editor, rec);
                    const auto rows = BuildLaneRowLayouts(*map, topY, lh, divH, sumH,
                                                          rec ? rec->scrollRow : 0, rowH,
                                                          rec ? rec->collapsedGroupMask : 0);
                    for (const auto& r : rows) {
                        if (!r.isGroupHeader && pt.y >= r.topY && pt.y < r.topY + r.height) {
                            rowSlot = r.slotIdx;
                            break;
                        }
                    }
                }
                for (int i = static_cast<int>(evts.size()) - 1; i >= 0; --i) {
                    if (evts[static_cast<size_t>(i)].projTime <= clickT + 0.05 &&
                        (rowSlot < 0 || evts[static_cast<size_t>(i)].slotIdx == rowSlot)) {
                        hitEvtIdx = i;
                        break;
                    }
                }

                // 快捷插入/切换演奏法子菜单
                HMENU subInsert = CreatePopupMenu();
                for (size_t i = 0; i < map->slots.size(); ++i) {
                    AppendMenuW(subInsert, MF_STRING, 2000u + static_cast<UINT>(i),
                                Utf8ToWide(map->slots[i].name).c_str());
                }
                AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(subInsert), Utf8ToWide("🎵  切换演奏法").c_str());
            }

            if (hitEvtIdx >= 0 && map) {
                const auto& slotName = map->slots[static_cast<size_t>(evts[static_cast<size_t>(hitEvtIdx)].slotIdx)].name;
                AppendMenuW(menu, MF_STRING, 1001, Utf8ToWide("♻️  删除「" + slotName + "」").c_str());
            }

            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING | (g_compactStripMode ? MF_CHECKED : 0), 1008, Utf8ToWide("▬  紧凑单行色块模式").c_str());
            AppendMenuW(menu, MF_STRING, 1002, Utf8ToWide("⚙️  表达映射管理器...").c_str());
            if (!compact) {
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                AppendMenuW(menu, MF_STRING, 1005, Utf8ToWide("🔍  放大行高").c_str());
                AppendMenuW(menu, MF_STRING, 1006, Utf8ToWide("🔎  缩小行高").c_str());
            }
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 1003, Utf8ToWide("📂  导入 Cubase...").c_str());
            AppendMenuW(menu, MF_STRING, 1004, Utf8ToWide("📂  导入 Reabank...").c_str());
            AppendMenuW(menu, MF_STRING, 1007, Utf8ToWide("📁  导入文件夹...").c_str());

            POINT scr = pt;
            ClientToScreen(hwnd, &scr);
            NativeUi::PreparePopup(hwnd, menu);
            const UINT cmd = static_cast<UINT>(TrackPopupMenuEx(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, scr.x, scr.y, hwnd, nullptr));
            DestroyMenu(menu);

            // 弹出菜单会嵌套宿主消息循环，返回时目标 Take、映射和 CC 索引都可能改变。
            if (cmd == 1001 || cmd >= 2000u) {
                if (!ValidatePtr2(nullptr, tk, "MediaItem_Take*") || !GetMediaItemTake_Track ||
                    GetMediaItemTake_Track(tk) != tr || !map || GetTrackBoundMap(tr) != map) return 0;
            }
            if (cmd >= 2000u && map && cmd < 2000u + map->slots.size()) {
                const int slotIdx = static_cast<int>(cmd - 2000u);
                InsertArticulationAtTime(tk, *map, slotIdx, snapT);
                AuditionArticulationSlot(map->slots[static_cast<size_t>(slotIdx)]);
                InvalidateAllEditors();
            } else if (cmd == 1001 && hitEvtIdx >= 0) {
                const auto& target = evts[static_cast<size_t>(hitEvtIdx)];
                MidiEditorContext::InvalidateControllers(tk);
                const auto current = ReadTakeArticulations(tk, *map);
                auto found = std::find_if(current.begin(), current.end(), [&](const auto& ev) {
                    return ev.channel == target.channel && ev.program == target.program && std::abs(ev.ppq - target.ppq) < 1e-6;
                });
                if (found == current.end()) return 0;
                ScopedUndoBlock undo("RMF: 删除表达映射演奏法");
                DeleteMatchingArticulations(tk, current, [&](const auto& ev) { return ev.ccIndexPc == found->ccIndexPc; });
                if (UpdateArrange) UpdateArrange();
                InvalidateAllEditors();
            } else if (cmd == 1008) {
                g_compactStripMode = !g_compactStripMode;
                StateStore::SetBool("expr_map_compact_mode", g_compactStripMode, true);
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

    return std::nullopt;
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
            DetachInput(slot->midiViewHwnd, OnLaneInput);
        }
        *slot = ExprEditorRecord{};
    }
    slot->editor = editor;
    slot->editorHwnd = edHwnd;
    slot->midiViewHwnd = mv;
    slot->pianoViewHwnd = pv;
    if (!slot->subclassed) {
        if (AttachInput(mv, OnLaneInput, editor)) {
            slot->subclassed = true;
        }
    }
}

void DrawLanes(void* editor, void* liceBmp, int w, const std::vector<Lane>& lanes) {
    EnsureExprEditorSubclassed(editor);

    MediaItem_Take* take = nullptr; MediaItem* item = nullptr; MediaTrack* track = nullptr;
    if (!GetEditorContext(editor, take, item, track) || !track) return;

    const auto guid = g_optedOutExprLanes.empty() && g_explicitExprLanes.empty()
                          ? std::string{} : ProjectContext::TrackGuid(track);
    for (const auto& lane : lanes) {
        if (IsExpressionMapLane(track, lane.type, &guid))
            RenderExpressionMapLane(editor, liceBmp, w, lane.top, lane.height, take, item, track);
    }
}

const char* LaneName(void* editor, int laneType, char* outBuf, int outBufSize, const char* origRes) {
    if (laneType >= 128 && laneType < 256 && origRes && *origRes) {
        if (std::strstr(origRes, "Bank/Program") != nullptr ||
            std::strstr(origRes, "库/音色") != nullptr ||
            std::strstr(origRes, "音色库") != nullptr) {
            g_detectedBankProgLaneType = laneType;
        }
    }

    if (g_modEnabled && editor && outBuf && outBufSize > 12 && g_abi.valid) {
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

MenuHandler BuildLaneMenu(HMENU hMenu, MenuContext* ctx) {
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
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("🔄  切回 Bank/Program").c_str());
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
                AppendMenuW(sub, fl, regCmd(a), Utf8ToWide("🎭  " + list[i]->name).c_str());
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

    return [=](UINT cmd) {
        if (cmd >= kMenuCmdBase && cmd < kMenuCmdLimit && g_menuActions.find(cmd) != g_menuActions.end()) {
            if (tr) {
                const auto& act = g_menuActions[cmd];
                const std::string guid = GetTrackGuidStr(tr);
                switch (act.kind) {
                    case MenuCmdAction::Kind::BindLaneAsExpr:
                        if (ctx->ccLanePtr && g_abi.valid) {
                            ctx->SetType(g_detectedBankProgLaneType);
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
                                ctx->SetType(g_detectedBankProgLaneType);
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
            return true;
        }

        g_menuActions.clear();
        return false;
    };
}

void SyncBoundTrackArticulationsToContext() {
    ReaperBridge::RemoveTimerCallback(g_syncTask);
    g_syncTask = 0;
    if (!g_modEnabled || g_trackToMapId.empty()) {
        for (const auto& guid : g_publishedTracks) ArticulationContext::SetTrackArticulations(guid, {}, "expression-map");
        g_publishedTracks.clear();
        return;
    }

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

    std::set<std::string> published;
    const int tc = CountTracks(nullptr);
    for (int i = 0; i < tc && published.size() < g_trackToMapId.size(); ++i) {
        MediaTrack* tr = GetTrack(nullptr, i);
        if (!tr) continue;
        const std::string guid = ProjectContext::TrackGuid(tr);
        const auto binding = g_trackToMapId.find(guid);
        if (binding == g_trackToMapId.end()) continue;
        const auto* map = FindMapById(binding->second);
        if (!map) continue;
        published.insert(guid);
        std::vector<TimedArticulation> spans;
        const int ic = CountTrackMediaItems(tr);
        for (int k = 0; k < ic; ++k) {
            MediaItem* item = GetTrackMediaItem(tr, k);
            if (!item) continue;
            MediaItem_Take* take = GetActiveTake(item);
            if (!take || (TakeIsMIDI && !TakeIsMIDI(take))) continue;
            const double itemPos = GetMediaItemInfo_Value(item, "D_POSITION");
            const double itemLen = GetMediaItemInfo_Value(item, "D_LENGTH");
            const double itemEnd = itemPos + (std::max)(0.05, itemLen);
            const auto primary = FilterPrimaryArticulations(ReadTakeArticulations(take, *map));
            for (size_t e = 0; e < primary.size(); ++e) {
                const auto& ev = primary[e];
                if (ev.slotIdx < 0 || ev.slotIdx >= static_cast<int>(map->slots.size())) continue;
                const auto& slot = map->slots[static_cast<size_t>(ev.slotIdx)];
                const double st = VisualArticulationProjTime(take, ev);
                const double et = (e + 1 < primary.size()) ? primary[e + 1].projTime : itemEnd;
                spans.push_back(TimedArticulation{
                    st, (std::max)(st + 0.02, et), slot.name, makeShortLabel(slot.name), slot.colorRgb
                });
            }
        }
        ArticulationContext::SetTrackArticulations(guid, std::move(spans), "expression-map");
    }
    for (const auto& guid : g_publishedTracks) {
        if (!published.contains(guid)) ArticulationContext::SetTrackArticulations(guid, {}, "expression-map");
    }
    g_publishedTracks = std::move(published);
}

void QueueArticulationSync() {
    if (!g_modEnabled || g_syncTask || (g_trackToMapId.empty() && g_publishedTracks.empty())) return;
    g_syncTask = ReaperBridge::ScheduleUiTask(80, [] {
        g_syncTask = 0;
        SyncBoundTrackArticulationsToContext();
    });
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
        g_compactStripMode = StateStore::GetBool("expr_map_compact_mode", false);
        PhraseContext::keyswitches = [](MediaTrack* track) {
            PhraseContext::Switches result;
            if (auto map = GetTrackBoundMap(track))
                for (auto& slot : map->slots)
                    for (auto& event : slot.outputs)
                        if (event.type == ExprOutType::KeyswitchNote && event.data1 >= 0 && event.data1 < 128)
                            result.set(event.data1);
            return result;
        };
        Register({&g_modEnabled, DrawLanes, LaneName, BuildLaneMenu});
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
                "RMF_EXPR_COMPACT_MODE",
                "RMF：表达映射 - 紧凑单行色块模式",
                []() {
                    g_compactStripMode = !g_compactStripMode;
                    StateStore::SetBool("expr_map_compact_mode", g_compactStripMode, true);
                    InvalidateAllEditors();
                },
                "▬  紧凑单行色块模式",
                "🎭  表达映射",
                0,
                []() -> int { return g_compactStripMode ? 1 : 0; }) > 0) {
            ++actions;
        }
        if (CommandRegistry::Register(
                ModDomain::Orchestration,
                "RMF_EXPR_COMPACT_MODE_MIDI",
                "RMF：表达映射 - 紧凑单行色块模式",
                []() {
                    g_compactStripMode = !g_compactStripMode;
                    StateStore::SetBool("expr_map_compact_mode", g_compactStripMode, true);
                    InvalidateAllEditors();
                },
                "", "", 32060,
                []() -> int { return g_compactStripMode ? 1 : 0; }) > 0) {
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
        actionToken_ = EventBus::Subscribe("midi_editor.action_completed", [](const EventPayload&) {
            if (!g_modEnabled) return;
            QueueArticulationSync();
            InvalidateAllEditors();
        });
        projectStateToken_ = EventBus::Subscribe("project.state_changed", [](const EventPayload& ev) {
            if (!ev.GetBool("project_switched")) {
                QueueArticulationSync();
                return;
            }
            g_publishedTracks.clear(); // 框架已清空上一工程的 ArticulationContext
            LoadProjectBindings();
            SyncBoundTrackArticulationsToContext();
            if (g_ui.hwnd && IsWindowVisible(g_ui.hwnd)) RefreshManagerAll();
            InvalidateAllEditors();
        });
        SyncBoundTrackArticulationsToContext();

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

    void OnStateChanged(const StateSnapshot& state) override {
        const bool enabled = IsEnabledInState(state);
        if (enabled == g_modEnabled) return;
        g_modEnabled = enabled;
        SyncBoundTrackArticulationsToContext();
        InvalidateAllEditors();
    }

    void Shutdown(bool isProcessTerminating) override {
        PhraseContext::keyswitches = nullptr;
        ReaperBridge::RemoveTimerCallback(g_syncTask);
        g_syncTask = 0;
        g_publishedTracks.clear();
        EventBus::Unsubscribe(actionToken_);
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
                DetachInput(rec.midiViewHwnd, OnLaneInput);
            }
            rec = {};
        }
        if (g_ui.hwnd && IsWindow(g_ui.hwnd) && !isProcessTerminating) {
            DestroyWindow(g_ui.hwnd);
            g_ui.hwnd = nullptr;
        }
        if (!isProcessTerminating) {
            ReleaseLiceFont();
        }
    }

private:
    EventBus::Token actionToken_ = 0;
    EventBus::Token midiChangedToken_ = 0;
    EventBus::Token projectStateToken_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ExpressionMapMod)
