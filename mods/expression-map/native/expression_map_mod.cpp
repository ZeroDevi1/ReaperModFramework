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

// ============================================================================
// 表达映射数据模型（兼容 Cubase .expressionmap 与 Reaticulate .reabank）
// ============================================================================
enum class ExprOutType : int {
    KeyswitchNote = 0,  // 音符开键位开关 (Note On + 短脉冲 Note Off)
    MidiCC = 1,         // CC 控制器值
    ChannelReroute = 2, // 后续音符通道路由 (1..16)
    ProgramChange = 3,  // 透传 Program Change
};

struct ExprOutputEvent {
    ExprOutType type = ExprOutType::KeyswitchNote;
    int data1 = 36;  // Note (0..127) / CC (0..127) / Target Channel (1..16) / PC (0..127)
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
    bool builtIn = false;
    int bankMsb = 64; // Reaticulate / MIDI 标准自定义库 MSB (0..127)
    int bankLsb = 0;  // 自定义库 LSB (0..127)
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
    int hoverSlotIdx = -1;
};

struct LaneRowLayout {
    bool isGroupHeader = false;
    int group = 1;
    int slotIdx = -1;
    int topY = 0;
    int height = 20;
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
        InsertSlotAtCursor,
        DeleteEventAtCursor,
    };
    Kind kind = Kind::None;
    std::string strArg;
    int intArg = -1;
    double dblArg = 0.0;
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
std::map<std::string, std::string> g_trackToMapId; // trackGuid -> mapId
std::set<LaneKey> g_explicitExprLanes;             // 手动指定为表达映射的非 Bank/Program 通道
std::set<LaneKey> g_optedOutExprLanes;             // 显式切回原生 Bank/Program 显示的通道

std::array<ExprEditorRecord, kExprEditorRingSize> g_editors = {};
size_t g_editorNext = 0;

void* g_liceFont = nullptr;
int g_liceFontPx = 0;
ReaProject* g_lastProject = nullptr;
ULONGLONG g_lastTickMs = 0;

thread_local NativeMenuCtx* g_tlsMenuCtx = nullptr;
std::unordered_map<UINT, MenuCmdAction> g_menuActions;

// Setup 窗口状态
HWND g_setupHwnd = nullptr;
HWND g_renameEditHwnd = nullptr;
bool g_setupClassRegistered = false;
int g_selMapIdx = 0;
int g_selSlotIdx = 0;
int g_slotScrollY = 0;
int g_mapScrollY = 0;
int g_pianoBaseOctave = 2; // 2 -> MIDI 24..47 (C0..B1 in Cubase C3=60 notation)
std::string g_setupStatusMsg;

struct UiHitBtn {
    RECT rc{};
    int id = 0;
    int arg = 0;
};
std::vector<UiHitBtn> g_uiHits;
int g_hoverHitId = 0;
int g_hoverHitArg = -1;

// Cubase 调色板（柔和饱和、高辨识度）
constexpr std::array<uint32_t, 12> kPalette = {
    0x5AA8DCu, // 天蓝
    0x59BA9Du, // 翡翠青
    0x78C957u, // 嫩叶绿
    0xB662D6u, // 兰花紫
    0x4EC2C7u, // 湖水青
    0xE0567Eu, // 莓果红
    0xE69A45u, // 琥珀橙
    0xD9C44Cu, // 暖麦黄
    0x708CE8u, // 钴蓝
    0xD96D55u, // 珊瑚红
    0x8EA3B5u, // 钢蓝灰
    0xC474B5u, // 玫瑰紫
};

// ============================================================================
// 基础工具函数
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

std::string MidiNoteToCubaseName(int note) {
    static constexpr const char* kNames[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    note = std::clamp(note, 0, 127);
    const int pc = note % 12;
    const int oct = (note / 12) - 2; // Cubase 惯例：C3 = 60, C0 = 24, C-2 = 0
    char buf[16] = {};
    snprintf(buf, sizeof(buf), "%s%d", kNames[pc], oct);
    return buf;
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
    if (!tr || !GetTrackGUID || !guidToString) return {};
    GUID* g = GetTrackGUID(tr);
    if (!g) return {};
    char buf[64] = {};
    guidToString(g, buf);
    return std::string(buf);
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
    if (GetLastTouchedTrack) {
        return GetLastTouchedTrack();
    }
    return nullptr;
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
    px = std::clamp(px, 10, 22);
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
        g_lice.setFromHFont(g_liceFont, hf, 1); // LICE_FONT_FLAG_OWNS_HFONT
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

// ============================================================================
// 内置高实用度预设库（含 Ample Guitar / 管弦乐弦乐 / 独奏弦乐 / 铜管木管）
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

    // 1. Ample Guitar SC/LP/PF（直接对应 Cubase 示例图）
    {
        ExpressionMapDef m;
        m.id = "builtin_ample_guitar";
        m.name = "Ample Guitar SC/LP/PF";
        m.builtIn = true;
        m.bankMsb = 64;
        m.bankLsb = 1;
        m.slots = {
            MakeKsSlot("长音", 1, 0x5AA8DCu, 0, 24, 120),             // C0
            MakeKsSlot("泛音", 1, 0x5AA8DCu, 1, 25, 120),             // C#0
            MakeKsSlot("闷音", 1, 0x59BA9Du, 2, 26, 120),             // D0
            MakeKsSlot("无头/尾滑音", 1, 0x4EC2C7u, 3, 27, 120),      // D#0
            MakeKsSlot("滑音", 1, 0x5AA8DCu, 4, 28, 120),             // E0
            MakeKsSlot("击勾", 1, 0x5AA8DCu, 5, 29, 120),             // F0
            MakeKsSlot("上滑音", 1, 0x5AA8DCu, 6, 30, 120),           // F#0
            MakeKsSlot("滑弦噪音", 2, 0x78C957u, 7, 31, 110),         // G0
            MakeKsSlot("拍弦声", 2, 0x78C957u, 8, 32, 110),           // G#0
            MakeKsSlot("手掌制音", 2, 0x78C957u, 9, 33, 120),         // A0
            MakeKsSlot("扫弦噪音-切音扫", 2, 0xB662D6u, 10, 34, 115), // A#0
            MakeKsSlot("扫弦噪音-低品下扫", 2, 0x78C957u, 11, 35, 115),// B0
            MakeKsSlot("扫弦噪音-高品上扫", 2, 0x4EC2C7u, 12, 36, 115),// C1
            MakeKsSlot("指弹模式", 3, 0xE0567Eu, 13, 38, 120),        // D1
            MakeKsSlot("扫弦模式", 3, 0xE69A45u, 14, 40, 120),        // E1
        };
        g_maps.push_back(std::move(m));
    }

    // 2. 通用管弦乐弦乐
    {
        ExpressionMapDef m;
        m.id = "builtin_orch_strings";
        m.name = "通用管弦乐弦乐 (Strings)";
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

    // 3. 独奏小提琴 / 大提琴
    {
        ExpressionMapDef m;
        m.id = "builtin_solo_strings";
        m.name = "独奏弦乐 (Solo Violin / Cello)";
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

    // 4. 管弦铜管 / 木管
    {
        ExpressionMapDef m;
        m.id = "builtin_brass_winds";
        m.name = "管弦铜管/木管 (Brass & Winds)";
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
// 持久化：自定义/导入映射保存到 %APPDATA%\REAPER\RMF_ExpressionMaps.txt
// 轨道绑定保存到工程 ExtState (RMF_EXPR_MAP)
// ============================================================================
std::filesystem::path GetCustomMapsPath() {
    const char* resPath = GetResourcePath ? GetResourcePath() : nullptr;
    if (!resPath || !*resPath) return {};
    return std::filesystem::path(Utf8ToWide(resPath)) / L"RMF_ExpressionMaps.txt";
}

void SaveCustomMaps() {
    const auto path = GetCustomMapsPath();
    if (path.empty()) return;
    std::ofstream ofs(path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return;
    ofs << "# RMF Expression Maps v1\n";
    for (const auto& m : g_maps) {
        if (m.builtIn) continue;
        ofs << "MAP|" << m.id << "|" << m.name << "|" << m.bankMsb << "|" << m.bankLsb << "\n";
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
        if (line.rfind("MAP|", 0) == 0) {
            auto parts = SplitChar(line, '|');
            if (parts.size() >= 5) {
                cur = {};
                cur.id = parts[1];
                cur.name = parts[2];
                cur.builtIn = false;
                cur.bankMsb = std::clamp(std::atoi(parts[3].c_str()), 0, 127);
                cur.bankLsb = std::clamp(std::atoi(parts[4].c_str()), 0, 127);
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

    outMap = {};
    outMap.builtIn = false;
    outMap.bankMsb = 64;
    outMap.bankLsb = static_cast<int>(10 + (g_maps.size() % 110));

    // 提取顶层映射名称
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
        outMap.name = WideToUtf8(std::filesystem::path(filePath).stem().wstring());
    }
    outMap.id = "cubase_" + SanitizeId(outMap.name) + "_" + std::to_string(GetTickCount64() % 10000);

    // 逐个解析 <obj class="PSoundSlot" ...> ... </obj>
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

        // 优先取 USlotVisuals 里的 name 或 description，否则取 slot 自己的 name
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

        // 解析输出事件 POutputEvent (status=144 NoteOn, 176 CC, 192 PC)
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

        // 检查是否有通道修改器 (POutputMapping channel)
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
// 导入器 2：Reaticulate .reabank (Bank MSB LSB + //! o=note:.../cc:.../@ch)
// ============================================================================
bool ImportReaticulateReabankFile(const std::wstring& filePath, std::vector<ExpressionMapDef>& outMaps) {
    std::ifstream ifs(filePath);
    if (!ifs.is_open()) return false;

    ExpressionMapDef cur;
    bool hasBank = false;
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
            // 提取 g=1..4
            const size_t gp = meta.find("g=");
            if (gp != std::string::npos && gp + 2 < meta.size() && std::isdigit(static_cast<unsigned char>(meta[gp + 2]))) {
                pendingGroup = std::clamp(meta[gp + 2] - '0', 1, 4);
            }
            // 提取 c=#rrggbb 或名称色
            const size_t cp = meta.find("c=#");
            if (cp != std::string::npos && cp + 9 <= meta.size()) {
                pendingColor = static_cast<uint32_t>(std::strtoul(meta.substr(cp + 3, 6).c_str(), nullptr, 16));
            }
            // 提取 o=... 输出事件列表 (如 o=note:24,120/cc:32,5/@2)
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
            if (bankName.empty()) bankName = "Reaticulate Bank " + std::to_string(msb) + "/" + std::to_string(lsb);
            cur.name = bankName;
            cur.id = "reabank_" + SanitizeId(bankName) + "_" + std::to_string(msb) + "_" + std::to_string(lsb);
            cur.builtIn = false;
            cur.bankMsb = std::clamp(msb, 0, 127);
            cur.bankLsb = std::clamp(lsb, 0, 127);
            hasBank = true;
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
// 零延迟样本级实时转译 JSFX 自动生成与轨道前置部署（位于音源之前）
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
    ofs << "bank_msb = -1;\n";
    ofs << "bank_lsb = -1;\n";
    ofs << "route_ch = -1;\n";
    ofs << "note_ch_map = 0; // 128 entries: active outgoing channel per MIDI pitch\n";
    ofs << "ks_off_q = 256;  // ring of pending keyswitch note-offs: (note, ch, countdown)\n";
    ofs << "ks_q_cnt = 0;\n";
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
    ofs << "// 释放上一缓冲周期的键位开关 Note-Off，确保 Kontakt/Ample/Spitfire 稳定触发且永不粘键\n";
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

    ofs << "while (midirecv(offset, msg1, msg2, msg3)) (\n";
    ofs << "  status = msg1 & $xF0;\n";
    ofs << "  ch = msg1 & $x0F;\n";
    ofs << "  consumed = 0;\n\n";
    ofs << "  status == $xB0 && msg2 == 0 ? (\n";
    ofs << "    bank_msb = msg3;\n";
    ofs << "    bank_msb == " << map.bankMsb << " ? consumed = 1;\n";
    ofs << "  ) : status == $xB0 && msg2 == 32 ? (\n";
    ofs << "    bank_lsb = msg3;\n";
    ofs << "    bank_msb == " << map.bankMsb << " && bank_lsb == " << map.bankLsb << " ? consumed = 1;\n";
    ofs << "  ) : status == $xC0 ? (\n";
    ofs << "    (bank_msb == " << map.bankMsb << " && bank_lsb == " << map.bankLsb << ") || bank_msb < 0 ? (\n";
    ofs << "      prog = msg2;\n";
    ofs << "      consumed = 1;\n";
    for (size_t si = 0; si < map.slots.size(); ++si) {
        const auto& s = map.slots[si];
        ofs << "      prog == " << s.program << " ? (\n";
        ofs << "        slider1 = " << si << ";\n";
        for (const auto& o : s.outputs) {
            const std::string outChExpr = (o.channel >= 1 && o.channel <= 16)
                                              ? std::to_string(o.channel - 1)
                                              : std::string("ch");
            if (o.type == ExprOutType::KeyswitchNote) {
                ofs << "        queue_ks(offset, " << outChExpr << ", " << o.data1 << ", " << (std::max)(1, o.data2) << ");\n";
            } else if (o.type == ExprOutType::MidiCC) {
                ofs << "        midisend(offset, $xB0 | " << outChExpr << ", " << o.data1 << ", " << o.data2 << ");\n";
            } else if (o.type == ExprOutType::ChannelReroute) {
                ofs << "        route_ch = " << std::clamp(o.data1 - 1, 0, 15) << ";\n";
            } else if (o.type == ExprOutType::ProgramChange) {
                ofs << "        midisend(offset, $xC0 | " << outChExpr << ", " << o.data1 << ", 0);\n";
            }
        }
        ofs << "      );\n";
    }
    ofs << "    );\n";
    ofs << "  ) : (status == $x90 && msg3 > 0) ? (\n";
    ofs << "    out_ch = route_ch >= 0 ? route_ch : ch;\n";
    ofs << "    note_ch_map[msg2] = out_ch;\n";
    ofs << "    midisend(offset, $x90 | out_ch, msg2, msg3);\n";
    ofs << "    consumed = 1;\n";
    ofs << "  ) : (status == $x80 || (status == $x90 && msg3 == 0)) ? (\n";
    ofs << "    out_ch = note_ch_map[msg2] >= 0 ? note_ch_map[msg2] : (route_ch >= 0 ? route_ch : ch);\n";
    ofs << "    note_ch_map[msg2] = -1;\n";
    ofs << "    midisend(offset, status | out_ch, msg2, msg3);\n";
    ofs << "    consumed = 1;\n";
    ofs << "  );\n\n";
    ofs << "  !consumed ? midisend(offset, msg1, msg2, msg3);\n";
    ofs << ");\n";
    ofs.flush();
    return ofs.good();
}

void SyncTrackTranslatorJsfx(MediaTrack* tr, const ExpressionMapDef* map) {
    if (!tr || !TrackFX_GetCount || !TrackFX_GetFXName) return;

    // 清理旧的 RMF Expression Map JSFX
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
        // 移动到 FX 链最顶端（slot 0），确保永远在 VSTi 音源之前截获并转译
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
// MIDI Take 演奏法事件读写（标准 Bank/Program Select：CC0 + CC32 + PC）
// ============================================================================
std::vector<ActiveArticulationEvent> ReadTakeArticulations(MediaItem_Take* take, const ExpressionMapDef& map) {
    std::vector<ActiveArticulationEvent> out;
    if (!take || !MIDI_CountEvts || !MIDI_GetCC || !MIDI_GetProjTimeFromPPQPos) return out;

    int noteCnt = 0, ccCnt = 0, textCnt = 0;
    MIDI_CountEvts(take, &noteCnt, &ccCnt, &textCnt);
    if (ccCnt <= 0) return out;

    // 扫描 CC0 / CC32 / PC (0xC0)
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
    for (int idx : indices) {
        MIDI_DeleteCC(take, idx);
    }
    if (MIDI_Sort) MIDI_Sort(take);
}

void InsertArticulationAtTime(MediaItem_Take* take, const ExpressionMapDef& map, int slotIdx, double projTime) {
    if (!take || !MIDI_InsertCC || !MIDI_GetPPQPosFromProjTime) return;
    if (slotIdx < 0 || slotIdx >= static_cast<int>(map.slots.size())) return;

    const auto& slot = map.slots[static_cast<size_t>(slotIdx)];
    const double ppq = MIDI_GetPPQPosFromProjTime(take, projTime);

    ScopedUndoBlock undo("RMF: 插入表达映射演奏法");

    // 同一时间点、同一互斥组的旧演奏法先移除，避免重叠打架
    const auto existing = ReadTakeArticulations(take, map);
    for (auto it = existing.rbegin(); it != existing.rend(); ++it) {
        if (it->group == slot.group && std::abs(it->ppq - ppq) <= 15.0) {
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
    double gridDiv = 0.25; // 默认 1/16 音符
    if (GetSetProjectGrid) {
        double d = 0.0;
        GetSetProjectGrid(nullptr, false, &d, nullptr, nullptr);
        if (d > 1e-4 && d <= 4.0) gridDiv = d * 4.0; // GetSetProjectGrid 返回全音符比例 -> 转拍数 QN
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
// 泳道行布局（按互斥分组 1..4 展开，对应 Cubase 图4）
// ============================================================================
std::vector<LaneRowLayout> BuildLaneRowLayouts(
    const ExpressionMapDef& map, int laneTopY, int laneH, int scrollRow) {
    std::vector<LaneRowLayout> rows;
    const int summaryH = 22;
    const int contentTop = laneTopY + summaryH + 2;
    const int contentBot = laneTopY + laneH;
    if (contentBot <= contentTop + 12) return rows;

    // 构建扁平行列表（分组头 + 插槽行）
    std::vector<LaneRowLayout> logical;
    for (int grp = 1; grp <= 4; ++grp) {
        std::vector<int> grpSlots;
        for (size_t i = 0; i < map.slots.size(); ++i) {
            if (map.slots[i].group == grp) grpSlots.push_back(static_cast<int>(i));
        }
        if (grpSlots.empty()) continue;
        LaneRowLayout hdr;
        hdr.isGroupHeader = true;
        hdr.group = grp;
        hdr.height = 18;
        logical.push_back(hdr);
        for (int si : grpSlots) {
            LaneRowLayout r;
            r.isGroupHeader = false;
            r.group = grp;
            r.slotIdx = si;
            r.height = 22;
            logical.push_back(r);
        }
    }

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
// 原生 LICE 渲染：Cubase 风格同级表达映射通道（直接绘于 midiview 位图）
// ============================================================================
void DrawLiceText(void* bm, const std::string& text, int x, int y, int w, int h, uint32_t color, UINT flags = DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS) noexcept {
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

    EnsureLiceFont(12);

    // 1. 浅灰网格背景（与浅色 Cubase / Studio One 钢琴卷帘浑然一体）
    g_lice.fillRect(liceBmp, 0, laneTopY, viewW, laneH, LiceRgb(226, 226, 228), 1.0f, 0);
    g_lice.fillRect(liceBmp, 0, laneTopY, viewW, 2, LiceRgb(82, 84, 88), 1.0f, 0);

    // 垂直节拍/小节网格线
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
                g_lice.fillRect(liceBmp, mx, laneTopY + 2, 1, laneH - 2, LiceRgb(184, 186, 190), 1.0f, 0);
            }
            for (int b = 1; b < 4; ++b) {
                const double tb = TimeMap2_beatsToTime(nullptr, static_cast<double>(b), &m);
                const int bx = static_cast<int>(std::lround(ProjTimeToEditorX(editor, tb)));
                if (bx >= 0 && bx < viewW) {
                    g_lice.fillRect(liceBmp, bx, laneTopY + 2, 1, laneH - 2, LiceRgb(208, 210, 214), 1.0f, 0);
                }
            }
        }
    }

    const ExpressionMapDef* map = GetTrackBoundMap(tr);
    if (!map) {
        // 未绑定映射时显示清爽原生引导条，点击即可直接绑定或导入
        g_lice.fillRect(liceBmp, 0, laneTopY + 2, viewW, 22, LiceRgb(152, 154, 158), 1.0f, 0);
        DrawLiceText(liceBmp, "声音插槽（未绑定表达映射）", 8, laneTopY + 2, 220, 22, LiceRgb(245, 245, 248));

        const int bw = (std::min)(viewW - 24, 520);
        const int bx = (viewW - bw) / 2;
        const int by = laneTopY + (std::max)(30, (laneH - 28) / 2);
        g_lice.fillRect(liceBmp, bx, by, bw, 28, LiceRgb(58, 60, 66), 0.92f, 0);
        DrawLiceRectOutline(liceBmp, bx, by, bw, 28, LiceRgb(112, 168, 232), 0.9f);
        DrawLiceText(liceBmp,
                     "点击此处为当前轨道绑定表达映射（Ample Guitar / 管弦乐）或导入 .expressionmap / .reabank",
                     bx + 10, by, bw - 20, 28, LiceRgb(240, 244, 250),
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

    // 2. 顶部「声音插槽」总览条（对应 Cubase 图4 顶部的蓝色『滑音』条带）
    const int sumY = laneTopY + 2;
    const int sumH = 20;
    g_lice.fillRect(liceBmp, 0, sumY, viewW, sumH, LiceRgb(146, 148, 152), 1.0f, 0);
    g_lice.fillRect(liceBmp, 6, sumY + 2, 64, sumH - 4, LiceRgb(112, 114, 118), 1.0f, 0);
    DrawLiceText(liceBmp, "声音插槽", 10, sumY + 2, 58, sumH - 4, LiceRgb(245, 246, 248));

    // 计算总览条区间（以分组 1 为主，否则全部事件）
    std::vector<ActiveArticulationEvent> primaryEvts;
    for (const auto& ev : events) {
        if (ev.group == 1) primaryEvts.push_back(ev);
    }
    if (primaryEvts.empty()) primaryEvts = events;

    for (size_t i = 0; i < primaryEvts.size(); ++i) {
        const auto& ev = primaryEvts[i];
        const double endT = (i + 1 < primaryEvts.size()) ? primaryEvts[i + 1].projTime : itemEndSec;
        int x1 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, ev.projTime)));
        int x2 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, endT)));
        x1 = std::clamp(x1, 74, viewW);
        x2 = std::clamp(x2, x1 + 6, viewW);
        if (x2 <= 74 || x1 >= viewW) continue;

        const auto& slot = map->slots[static_cast<size_t>(ev.slotIdx)];
        g_lice.fillRect(liceBmp, x1, sumY + 2, x2 - x1 - 1, sumH - 4, RgbToLice(slot.colorRgb), 0.94f, 0);
        DrawLiceRectOutline(liceBmp, x1, sumY + 2, x2 - x1 - 1, sumH - 4, LiceRgb(36, 46, 56), 0.85f);
        if (x2 - x1 > 22) {
            DrawLiceText(liceBmp, slot.name, x1 + 5, sumY + 2, x2 - x1 - 10, sumH - 4, LiceRgb(24, 30, 38));
        }
    }

    // 3. 分组泳道（分组 1 / 分组 2 / 分组 3 ...）
    ExprEditorRecord* rec = FindEditorRec(editor);
    const int scrollRow = rec ? rec->scrollRow : 0;
    const int hoverSlot = rec ? rec->hoverSlotIdx : -1;
    const auto rows = BuildLaneRowLayouts(*map, laneTopY, laneH, scrollRow);

    // 淡粉红活跃区间竖直底衬（对应 Cubase 图4 中激活演奏法覆盖区域的柔和底色）
    if (!primaryEvts.empty()) {
        const int actX1 = std::clamp(static_cast<int>(std::lround(ProjTimeToEditorX(editor, primaryEvts.front().projTime))), 0, viewW);
        const int actX2 = std::clamp(static_cast<int>(std::lround(ProjTimeToEditorX(editor, itemEndSec))), actX1, viewW);
        if (actX2 > actX1) {
            g_lice.fillRect(liceBmp, actX1, sumY + sumH, actX2 - actX1, laneTopY + laneH - (sumY + sumH),
                            LiceRgb(210, 145, 152), 0.14f, 0);
        }
    }

    for (const auto& row : rows) {
        if (row.topY >= laneTopY + laneH) break;
        const int rh = (std::min)(row.height, laneTopY + laneH - row.topY);
        if (rh <= 2) continue;

        if (row.isGroupHeader) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW, rh, LiceRgb(170, 172, 176), 1.0f, 0);
            g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW, 1, LiceRgb(136, 138, 142), 1.0f, 0);
            char gbuf[32] = {};
            snprintf(gbuf, sizeof(gbuf), "▼  分组 %d", row.group);
            DrawLiceText(liceBmp, gbuf, 8, row.topY, 120, rh, LiceRgb(248, 248, 250));
            continue;
        }

        const auto& slot = map->slots[static_cast<size_t>(row.slotIdx)];
        if (row.slotIdx == hoverSlot) {
            g_lice.fillRect(liceBmp, 0, row.topY, viewW, rh, LiceRgb(105, 165, 225), 0.14f, 0);
        }
        g_lice.fillRect(liceBmp, 0, row.topY + rh - 1, viewW, 1, LiceRgb(204, 206, 210), 1.0f, 0);

        // 筛选同互斥组事件以确定每个持续块的起止范围
        std::vector<ActiveArticulationEvent> grpEvts;
        for (const auto& ev : events) {
            if (ev.group == row.group) grpEvts.push_back(ev);
        }
        for (size_t i = 0; i < grpEvts.size(); ++i) {
            if (grpEvts[i].slotIdx != row.slotIdx) continue;
            const double endT = (i + 1 < grpEvts.size()) ? grpEvts[i + 1].projTime : itemEndSec;
            int x1 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, grpEvts[i].projTime)));
            int x2 = static_cast<int>(std::lround(ProjTimeToEditorX(editor, endT)));
            x1 = std::clamp(x1, 0, viewW);
            x2 = std::clamp(x2, x1 + 8, viewW);
            if (x2 <= 0 || x1 >= viewW) continue;

            // 绘制 Cubase 柔和青绿/插槽色持续块（带深色 1px 轮廓与清晰名称）
            g_lice.fillRect(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, RgbToLice(slot.colorRgb), 0.72f, 0);
            g_lice.fillRect(liceBmp, x1, row.topY + 2, 3, rh - 4, RgbToLice(slot.colorRgb), 1.0f, 0);
            DrawLiceRectOutline(liceBmp, x1, row.topY + 2, x2 - x1 - 1, rh - 4, LiceRgb(48, 56, 62), 0.92f);
            if (x2 - x1 > 24) {
                DrawLiceText(liceBmp, slot.name, x1 + 6, row.topY + 2, x2 - x1 - 10, rh - 4, LiceRgb(24, 30, 34));
            }
        }

        // 左侧浮动 Cubase 风格深灰演奏法徽章（如『长音 ▸』『闷音 ▸』『滑音 ▸』）
        const int pillW = std::clamp(static_cast<int>(slot.name.size()) * 6 + 22, 52, 118);
        g_lice.fillRect(liceBmp, 6, row.topY + 3, pillW, rh - 6, LiceRgb(120, 122, 128), 0.92f, 0);
        g_lice.fillRect(liceBmp, 6, row.topY + 3, 3, rh - 6, RgbToLice(slot.colorRgb), 1.0f, 0);
        DrawLiceText(liceBmp, slot.name, 12, row.topY + 3, pillW - 16, rh - 6, LiceRgb(248, 249, 252));
    }

    // 右上角轻量操作提示
    DrawLiceText(liceBmp, "左键点击插入 · 右键删除/切换 · 滚轮翻页", viewW - 250, sumY + 2, 244, sumH - 4,
                 LiceRgb(236, 238, 242), DT_RIGHT | DT_VCENTER | DT_SINGLELINE);

    // 4. 统一单条 3px 播放线（GetPlayPosition2Ex，与钢琴卷帘完全同步零双线）
    if (GetPlayStateEx && GetPlayPosition2Ex && (GetPlayStateEx(nullptr) & 1) != 0) {
        const int px = static_cast<int>(std::lround(ProjTimeToEditorX(editor, GetPlayPosition2Ex(nullptr))));
        if (px >= 0 && px < viewW) {
            g_lice.fillRect(liceBmp, px - 1, laneTopY, 3, laneH, LiceRgb(255, 198, 72), 0.95f, 0);
        }
    }
}

// ============================================================================
// 原生 REAPER 炭灰 3 栏「表达映射设置」工作台（对应 Cubase 图3）
// ============================================================================
enum SetupHitId : int {
    HIT_NONE = 0,
    HIT_BIND_TRACK = 1,
    HIT_IMPORT_CUBASE = 2,
    HIT_IMPORT_REABANK = 3,
    HIT_AUDITION_SLOT = 4,
    HIT_MAP_ROW = 10,
    HIT_MAP_NEW = 11,
    HIT_MAP_DUP = 12,
    HIT_MAP_DEL = 13,
    HIT_SLOT_ROW = 20,
    HIT_SLOT_COLOR = 21,
    HIT_SLOT_ADD = 22,
    HIT_SLOT_UP = 23,
    HIT_SLOT_DOWN = 24,
    HIT_SLOT_DEL = 25,
    HIT_PIANO_KEY = 30,
    HIT_PIANO_OCT_DOWN = 31,
    HIT_PIANO_OCT_UP = 32,
    HIT_SLOT_RENAME = 40,
    HIT_SLOT_GROUP = 41,
    HIT_SLOT_MODE = 42,
    HIT_OUT_TYPE = 43,
    HIT_D1_DELTA = 44,
    HIT_D2_DELTA = 45,
    HIT_D2_PRESET = 46,
    HIT_CH_DELTA = 47,
    HIT_APPLY_SYNC = 48,
};

void OpenSetupWindow();
void TriggerImportDialog(bool isCubase);

void CommitInlineRename() {
    if (!g_renameEditHwnd || !IsWindow(g_renameEditHwnd)) return;
    wchar_t wbuf[128] = {};
    GetWindowTextW(g_renameEditHwnd, wbuf, 128);
    std::string newName = Trim(WideToUtf8(wbuf));
    DestroyWindow(g_renameEditHwnd);
    g_renameEditHwnd = nullptr;
    if (!newName.empty() && g_selMapIdx >= 0 && g_selMapIdx < static_cast<int>(g_maps.size())) {
        auto& m = g_maps[static_cast<size_t>(g_selMapIdx)];
        if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(m.slots.size())) {
            m.slots[static_cast<size_t>(g_selSlotIdx)].name = newName;
            if (!m.builtIn) SaveCustomMaps();
            InvalidateAllEditors();
            if (g_setupHwnd) InvalidateRect(g_setupHwnd, nullptr, FALSE);
        }
    }
}

void BeginInlineRename(RECT rc, const std::string& curName) {
    CommitInlineRename();
    if (!g_setupHwnd) return;
    const std::wstring w = Utf8ToWide(curName);
    g_renameEditHwnd = CreateWindowExW(
        0, L"EDIT", w.c_str(),
        WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL | WS_BORDER,
        rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top,
        g_setupHwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(9001)), GetModuleHandleW(nullptr), nullptr);
    if (g_renameEditHwnd) {
        HFONT hf = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
        SendMessageW(g_renameEditHwnd, WM_SETFONT, reinterpret_cast<WPARAM>(hf), TRUE);
        SetFocus(g_renameEditHwnd);
        SendMessageW(g_renameEditHwnd, EM_SETSEL, 0, -1);
    }
}

void DrawCharcoalBtn(HDC dc, RECT rc, const std::wstring& label, int hitId, int arg, bool active = false, bool primary = false) {
    g_uiHits.push_back(UiHitBtn{rc, hitId, arg});
    const bool hover = (g_hoverHitId == hitId && g_hoverHitArg == arg);
    COLORREF bg = RGB(52, 52, 54);
    COLORREF bd = RGB(74, 74, 78);
    COLORREF fg = RGB(224, 224, 228);
    if (primary) {
        bg = hover ? RGB(66, 146, 232) : RGB(52, 130, 214);
        bd = RGB(96, 174, 250);
        fg = RGB(250, 252, 255);
    } else if (active) {
        bg = RGB(54, 108, 166);
        bd = RGB(92, 164, 240);
        fg = RGB(250, 252, 255);
    } else if (hover) {
        bg = RGB(66, 66, 70);
        bd = RGB(104, 104, 110);
    }
    HBRUSH br = CreateSolidBrush(bg);
    FillRect(dc, &rc, br);
    DeleteObject(br);
    HPEN pen = CreatePen(PS_SOLID, 1, bd);
    HGDIOBJ oldPen = SelectObject(dc, pen);
    HGDIOBJ oldBr = SelectObject(dc, GetStockObject(NULL_BRUSH));
    Rectangle(dc, rc.left, rc.top, rc.right, rc.bottom);
    SelectObject(dc, oldBr);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
    SetTextColor(dc, fg);
    DrawTextW(dc, label.c_str(), -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

void PaintSetupWindow(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC rawDc = BeginPaint(hwnd, &ps);
    RECT client{};
    GetClientRect(hwnd, &client);
    const int W = client.right;
    const int H = client.bottom;
    if (W <= 40 || H <= 40) {
        EndPaint(hwnd, &ps);
        return;
    }

    HDC dc = CreateCompatibleDC(rawDc);
    HBITMAP bmp = CreateCompatibleBitmap(rawDc, W, H);
    HGDIOBJ oldBmp = SelectObject(dc, bmp);

    g_uiHits.clear();
    SetBkMode(dc, TRANSPARENT);

    HFONT fNorm = CreateFontW(-13, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HFONT fBold = CreateFontW(-13, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                              DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                              CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HFONT fSmall = CreateFontW(-11, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Microsoft YaHei UI");
    HGDIOBJ oldFont = SelectObject(dc, fNorm);

    // 中性 REAPER 原生炭灰底色
    HBRUSH bgCanvas = CreateSolidBrush(RGB(40, 40, 42));
    FillRect(dc, &client, bgCanvas);
    DeleteObject(bgCanvas);

    if (g_maps.empty()) InitBuiltInPresets();
    g_selMapIdx = std::clamp(g_selMapIdx, 0, static_cast<int>(g_maps.size()) - 1);
    auto& selMap = g_maps[static_cast<size_t>(g_selMapIdx)];
    if (!selMap.slots.empty()) {
        g_selSlotIdx = std::clamp(g_selSlotIdx, 0, static_cast<int>(selMap.slots.size()) - 1);
    } else {
        g_selSlotIdx = -1;
    }

    MediaTrack* curTr = GetActiveTargetTrack();
    const ExpressionMapDef* boundMap = GetTrackBoundMap(curTr);
    const bool isBoundToSel = (boundMap && boundMap->id == selMap.id);

    // ------------------------------------------------------------------------
    // 顶部控制栏 (44px)
    // ------------------------------------------------------------------------
    RECT topBar{0, 0, W, 44};
    HBRUSH brTop = CreateSolidBrush(RGB(34, 34, 36));
    FillRect(dc, &topBar, brTop);
    DeleteObject(brTop);
    HBRUSH brDiv = CreateSolidBrush(RGB(62, 62, 66));
    RECT topLine{0, 43, W, 44};
    FillRect(dc, &topLine, brDiv);

    SelectObject(dc, fBold);
    SetTextColor(dc, RGB(230, 232, 236));
    const std::wstring trTitle = L"当前轨道：" + Utf8ToWide(GetTrackDisplayName(curTr)) +
                                 (boundMap ? (L"  [已绑定：" + Utf8ToWide(boundMap->name) + L"]") : L"  [未绑定表达映射]");
    RECT trRc{14, 8, (std::max)(260, W - 490), 36};
    DrawTextW(dc, trTitle.c_str(), -1, &trRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    SelectObject(dc, fNorm);
    DrawCharcoalBtn(dc, RECT{W - 480, 9, W - 360, 35}, isBoundToSel ? L"✓ 已绑定当前轨" : L"绑定到当前轨",
                    HIT_BIND_TRACK, 0, isBoundToSel, !isBoundToSel);
    DrawCharcoalBtn(dc, RECT{W - 352, 9, W - 216, 35}, L"导入 .expressionmap", HIT_IMPORT_CUBASE, 0);
    DrawCharcoalBtn(dc, RECT{W - 208, 9, W - 88, 35}, L"导入 .reabank", HIT_IMPORT_REABANK, 0);
    DrawCharcoalBtn(dc, RECT{W - 80, 9, W - 12, 35}, L"试听", HIT_AUDITION_SLOT, 0);

    // 三栏布局参数
    const int pad = 10;
    const int colTop = 54;
    const int colBot = H - 28;
    const int leftW = 220;
    const int rightW = 280;
    const int midX = pad + leftW + pad;
    const int rightX = W - pad - rightW;
    const int midW = (std::max)(240, rightX - pad - midX);

    auto drawPanelBox = [&](RECT rc, const std::wstring& title) {
        HBRUSH pBr = CreateSolidBrush(RGB(32, 32, 34));
        FillRect(dc, &rc, pBr);
        DeleteObject(pBr);
        HPEN pen = CreatePen(PS_SOLID, 1, RGB(60, 60, 64));
        HGDIOBJ op = SelectObject(dc, pen);
        HGDIOBJ ob = SelectObject(dc, GetStockObject(NULL_BRUSH));
        Rectangle(dc, rc.left, rc.top, rc.right, rc.bottom);
        SelectObject(dc, ob);
        SelectObject(dc, op);
        DeleteObject(pen);

        RECT hdr{rc.left + 1, rc.top + 1, rc.right - 1, rc.top + 28};
        HBRUSH hBr = CreateSolidBrush(RGB(44, 44, 48));
        FillRect(dc, &hdr, hBr);
        DeleteObject(hBr);
        SelectObject(dc, fBold);
        SetTextColor(dc, RGB(214, 216, 220));
        RECT tr{hdr.left + 10, hdr.top, hdr.right - 8, hdr.bottom};
        DrawTextW(dc, title.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, fNorm);
    };

    // ------------------------------------------------------------------------
    // 左栏：表达映射库
    // ------------------------------------------------------------------------
    RECT leftRc{pad, colTop, pad + leftW, colBot};
    drawPanelBox(leftRc, L"表达映射库");
    {
        int y = leftRc.top + 34;
        const int listBot = leftRc.bottom - 38;
        for (size_t i = 0; i < g_maps.size(); ++i) {
            if (y + 26 > listBot) break;
            RECT rowRc{leftRc.left + 6, y, leftRc.right - 6, y + 25};
            g_uiHits.push_back(UiHitBtn{rowRc, HIT_MAP_ROW, static_cast<int>(i)});
            const bool sel = (static_cast<int>(i) == g_selMapIdx);
            const bool bound = (boundMap && boundMap->id == g_maps[i].id);
            const bool hov = (g_hoverHitId == HIT_MAP_ROW && g_hoverHitArg == static_cast<int>(i));
            if (sel || hov) {
                HBRUSH rb = CreateSolidBrush(sel ? RGB(54, 108, 166) : RGB(48, 48, 52));
                FillRect(dc, &rowRc, rb);
                DeleteObject(rb);
            }
            SetTextColor(dc, sel ? RGB(252, 253, 255) : RGB(216, 218, 222));
            std::wstring nm = (bound ? L"★ " : L"   ") + Utf8ToWide(g_maps[i].name);
            RECT txtRc{rowRc.left + 6, rowRc.top, rowRc.right - 6, rowRc.bottom};
            DrawTextW(dc, nm.c_str(), -1, &txtRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            y += 27;
        }
        const int by = leftRc.bottom - 32;
        DrawCharcoalBtn(dc, RECT{leftRc.left + 6, by, leftRc.left + 72, by + 26}, L"+ 新建", HIT_MAP_NEW, 0);
        DrawCharcoalBtn(dc, RECT{leftRc.left + 76, by, leftRc.left + 142, by + 26}, L"复制", HIT_MAP_DUP, 0);
        DrawCharcoalBtn(dc, RECT{leftRc.left + 146, by, leftRc.right - 6, by + 26}, L"删除", HIT_MAP_DEL, 0);
    }

    // ------------------------------------------------------------------------
    // 中栏：声音插槽列表 + 底部 2 八度交互迷你键位钢琴（对应 Cubase 图3）
    // ------------------------------------------------------------------------
    RECT midRc{midX, colTop, midX + midW, colBot};
    drawPanelBox(midRc, L"声音插槽（Sound Slots）");
    {
        const int pianoH = 74;
        const int actionBarH = 34;
        const int listTop = midRc.top + 52;
        const int listBot = midRc.bottom - pianoH - actionBarH - 8;

        // 列标题
        RECT thRc{midRc.left + 1, midRc.top + 28, midRc.right - 1, midRc.top + 50};
        HBRUSH thBr = CreateSolidBrush(RGB(38, 38, 41));
        FillRect(dc, &thRc, thBr);
        DeleteObject(thBr);
        SelectObject(dc, fSmall);
        SetTextColor(dc, RGB(156, 160, 168));
        RECT c1{thRc.left + 26, thRc.top, thRc.left + 170, thRc.bottom};
        RECT c2{thRc.left + 174, thRc.top, thRc.left + 236, thRc.bottom};
        RECT c3{thRc.left + 240, thRc.top, thRc.right - 8, thRc.bottom};
        DrawTextW(dc, L"名称", -1, &c1, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        DrawTextW(dc, L"互斥组", -1, &c2, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        DrawTextW(dc, L"输出触发", -1, &c3, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        SelectObject(dc, fNorm);

        const int rowH = 25;
        const int visibleRows = (std::max)(1, (listBot - listTop) / rowH);
        const int maxScroll = (std::max)(0, static_cast<int>(selMap.slots.size()) - visibleRows);
        g_slotScrollY = std::clamp(g_slotScrollY, 0, maxScroll);

        int y = listTop;
        for (int i = g_slotScrollY; i < static_cast<int>(selMap.slots.size()) && y + rowH <= listBot; ++i) {
            const auto& slot = selMap.slots[static_cast<size_t>(i)];
            RECT rowRc{midRc.left + 4, y, midRc.right - 4, y + rowH - 1};
            g_uiHits.push_back(UiHitBtn{rowRc, HIT_SLOT_ROW, i});
            const bool sel = (i == g_selSlotIdx);
            const bool hov = (g_hoverHitId == HIT_SLOT_ROW && g_hoverHitArg == i);
            HBRUSH rb = CreateSolidBrush(sel ? RGB(52, 86, 126) : (hov ? RGB(46, 46, 50) : ((i % 2 == 0) ? RGB(35, 35, 37) : RGB(31, 31, 33))));
            FillRect(dc, &rowRc, rb);
            DeleteObject(rb);

            // 颜色条（点击可切换颜色）
            RECT swRc{rowRc.left + 4, rowRc.top + 3, rowRc.left + 14, rowRc.bottom - 3};
            g_uiHits.push_back(UiHitBtn{swRc, HIT_SLOT_COLOR, i});
            HBRUSH swBr = CreateSolidBrush(RgbToColorRef(slot.colorRgb));
            FillRect(dc, &swRc, swBr);
            DeleteObject(swBr);

            SetTextColor(dc, sel ? RGB(252, 253, 255) : RGB(220, 222, 226));
            RECT nRc{rowRc.left + 22, rowRc.top, rowRc.left + 166, rowRc.bottom};
            const std::wstring wName = Utf8ToWide(slot.name);
            DrawTextW(dc, wName.c_str(), -1, &nRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

            RECT gRc{rowRc.left + 170, rowRc.top, rowRc.left + 230, rowRc.bottom};
            wchar_t gbuf[16] = {};
            swprintf_s(gbuf, L"组 %d", slot.group);
            SetTextColor(dc, RGB(172, 180, 192));
            DrawTextW(dc, gbuf, -1, &gRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

            // 输出触发摘要
            std::string trigStr = "---";
            if (!slot.outputs.empty()) {
                const auto& o = slot.outputs.front();
                if (o.type == ExprOutType::KeyswitchNote) {
                    trigStr = "音符开 " + MidiNoteToCubaseName(o.data1) + " · 力度 " + std::to_string(o.data2);
                } else if (o.type == ExprOutType::MidiCC) {
                    trigStr = "CC" + std::to_string(o.data1) + " = " + std::to_string(o.data2);
                } else if (o.type == ExprOutType::ChannelReroute) {
                    trigStr = "通道路由 CH " + std::to_string(o.data1);
                } else {
                    trigStr = "PC " + std::to_string(o.data1);
                }
            }
            RECT tRc{rowRc.left + 236, rowRc.top, rowRc.right - 6, rowRc.bottom};
            SetTextColor(dc, sel ? RGB(214, 232, 252) : RGB(180, 184, 192));
            const std::wstring wTrig = Utf8ToWide(trigStr);
            DrawTextW(dc, wTrig.c_str(), -1, &tRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
            y += rowH;
        }

        // 操作按钮条
        const int abY = listBot + 6;
        DrawCharcoalBtn(dc, RECT{midRc.left + 8, abY, midRc.left + 84, abY + 26}, L"+ 添加插槽", HIT_SLOT_ADD, 0);
        DrawCharcoalBtn(dc, RECT{midRc.left + 90, abY, midRc.left + 144, abY + 26}, L"上移", HIT_SLOT_UP, 0);
        DrawCharcoalBtn(dc, RECT{midRc.left + 150, abY, midRc.left + 204, abY + 26}, L"下移", HIT_SLOT_DOWN, 0);
        DrawCharcoalBtn(dc, RECT{midRc.left + 210, abY, midRc.left + 264, abY + 26}, L"删除", HIT_SLOT_DEL, 0);
        DrawCharcoalBtn(dc, RECT{midRc.right - 66, abY, midRc.right - 38, abY + 26}, L"<", HIT_PIANO_OCT_DOWN, 0);
        DrawCharcoalBtn(dc, RECT{midRc.right - 34, abY, midRc.right - 6, abY + 26}, L">", HIT_PIANO_OCT_UP, 0);

        // 底部 2 八度交互式迷你键位钢琴（点击白/黑键直接为当前插槽指定 Keyswitch！）
        int activeKsNote = -1;
        if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
            const auto& s = selMap.slots[static_cast<size_t>(g_selSlotIdx)];
            if (!s.outputs.empty() && s.outputs.front().type == ExprOutType::KeyswitchNote) {
                activeKsNote = s.outputs.front().data1;
            }
        }
        const int baseNote = std::clamp(g_pianoBaseOctave * 12, 0, 104);
        const int kbLeft = midRc.left + 8;
        const int kbTop = abY + 32;
        const int kbW = midW - 16;
        const int kbH = pianoH - 6;
        const int whiteCount = 14;
        const double whiteW = static_cast<double>(kbW) / whiteCount;

        static constexpr int kWhiteOffsets[7] = {0, 2, 4, 5, 7, 9, 11};
        static constexpr int kBlackAfterWhite[7] = {1, 3, -1, 6, 8, 10, -1};

        // 先绘制白键
        for (int wi = 0; wi < whiteCount; ++wi) {
            const int octOff = (wi / 7) * 12;
            const int note = baseNote + octOff + kWhiteOffsets[wi % 7];
            if (note > 127) continue;
            const int x1 = kbLeft + static_cast<int>(std::lround(wi * whiteW));
            const int x2 = kbLeft + static_cast<int>(std::lround((wi + 1) * whiteW));
            RECT kr{x1, kbTop, x2 - 1, kbTop + kbH};
            const bool isAct = (note == activeKsNote);
            HBRUSH kb = CreateSolidBrush(isAct ? RGB(74, 158, 255) : RGB(224, 224, 228));
            FillRect(dc, &kr, kb);
            DeleteObject(kb);
            g_uiHits.push_back(UiHitBtn{kr, HIT_PIANO_KEY, note});

            if (wi % 7 == 0) {
                SelectObject(dc, fSmall);
                SetTextColor(dc, isAct ? RGB(255, 255, 255) : RGB(56, 58, 64));
                const std::wstring wC = Utf8ToWide(MidiNoteToCubaseName(note));
                RECT lb{kr.left + 2, kr.bottom - 16, kr.right - 1, kr.bottom - 2};
                DrawTextW(dc, wC.c_str(), -1, &lb, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            }
        }
        // 后绘制黑键（命中检测时倒序遍历，黑键自然优先！）
        for (int wi = 0; wi < whiteCount; ++wi) {
            const int blk = kBlackAfterWhite[wi % 7];
            if (blk < 0) continue;
            const int note = baseNote + (wi / 7) * 12 + blk;
            if (note > 127) continue;
            const int cx = kbLeft + static_cast<int>(std::lround((wi + 1) * whiteW));
            const int bw = (std::max)(8, static_cast<int>(std::lround(whiteW * 0.62)));
            RECT kr{cx - bw / 2, kbTop, cx + bw / 2, kbTop + static_cast<int>(kbH * 0.60)};
            const bool isAct = (note == activeKsNote);
            HBRUSH kb = CreateSolidBrush(isAct ? RGB(74, 158, 255) : RGB(28, 28, 32));
            FillRect(dc, &kr, kb);
            DeleteObject(kb);
            g_uiHits.push_back(UiHitBtn{kr, HIT_PIANO_KEY, note});
        }
        SelectObject(dc, fNorm);
    }

    // ------------------------------------------------------------------------
    // 右栏：输出映射详情（对应 Cubase 图3 右栏）
    // ------------------------------------------------------------------------
    RECT rightRc{rightX, colTop, rightX + rightW, colBot};
    drawPanelBox(rightRc, L"输出映射（Output Mapping）");
    if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
        auto& slot = selMap.slots[static_cast<size_t>(g_selSlotIdx)];
        if (slot.outputs.empty()) {
            slot.outputs.push_back(ExprOutputEvent{ExprOutType::KeyswitchNote, 24, 120, 0});
        }
        auto& ev = slot.outputs.front();

        int y = rightRc.top + 38;
        const int lx = rightRc.left + 12;
        const int rw = rightW - 24;

        auto drawSectionLbl = [&](const std::wstring& s) {
            SelectObject(dc, fSmall);
            SetTextColor(dc, RGB(154, 158, 168));
            RECT lr{lx, y, lx + rw, y + 16};
            DrawTextW(dc, s.c_str(), -1, &lr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
            y += 18;
            SelectObject(dc, fNorm);
        };

        // 1. 插槽名称（点击可内联编辑）
        drawSectionLbl(L"插槽名称（点击重命名）");
        DrawCharcoalBtn(dc, RECT{lx, y, lx + rw, y + 26}, Utf8ToWide(slot.name), HIT_SLOT_RENAME, g_selSlotIdx);
        y += 36;

        // 2. 互斥分组 1..4
        drawSectionLbl(L"互斥分组（同组演奏法自动互斥）");
        const int gw = (rw - 12) / 4;
        for (int g = 1; g <= 4; ++g) {
            wchar_t gb[12] = {};
            swprintf_s(gb, L"组 %d", g);
            DrawCharcoalBtn(dc, RECT{lx + (g - 1) * (gw + 4), y, lx + (g - 1) * (gw + 4) + gw, y + 25},
                            gb, HIT_SLOT_GROUP, g, slot.group == g);
        }
        y += 35;

        // 3. 方向 vs 属性
        drawSectionLbl(L"触发类型");
        const int mw = (rw - 6) / 2;
        DrawCharcoalBtn(dc, RECT{lx, y, lx + mw, y + 25}, L"方向 (持续生效)", HIT_SLOT_MODE, 0, !slot.isAttribute);
        DrawCharcoalBtn(dc, RECT{lx + mw + 6, y, lx + rw, y + 25}, L"属性 (单音附着)", HIT_SLOT_MODE, 1, slot.isAttribute);
        y += 35;

        // 4. 输出事件类型
        drawSectionLbl(L"输出消息状态（Status）");
        DrawCharcoalBtn(dc, RECT{lx, y, lx + mw, y + 25}, L"音符开 Keyswitch", HIT_OUT_TYPE, 0, ev.type == ExprOutType::KeyswitchNote);
        DrawCharcoalBtn(dc, RECT{lx + mw + 6, y, lx + rw, y + 25}, L"CC 控制器", HIT_OUT_TYPE, 1, ev.type == ExprOutType::MidiCC);
        y += 29;
        DrawCharcoalBtn(dc, RECT{lx, y, lx + mw, y + 25}, L"通道路由 (CH)", HIT_OUT_TYPE, 2, ev.type == ExprOutType::ChannelReroute);
        DrawCharcoalBtn(dc, RECT{lx + mw + 6, y, lx + rw, y + 25}, L"Program Change", HIT_OUT_TYPE, 3, ev.type == ExprOutType::ProgramChange);
        y += 36;

        // 5. 数据 1（音符 / CC 号 / 通道 / PC）
        if (ev.type == ExprOutType::KeyswitchNote) {
            drawSectionLbl(L"数据 1 · 键位音符（亦可在下方钢琴直点）");
            DrawCharcoalBtn(dc, RECT{lx, y, lx + 38, y + 26}, L"-12", HIT_D1_DELTA, -12);
            DrawCharcoalBtn(dc, RECT{lx + 42, y, lx + 74, y + 26}, L"-1", HIT_D1_DELTA, -1);
            RECT vr{lx + 78, y, lx + rw - 78, y + 26};
            HBRUSH vBr = CreateSolidBrush(RGB(26, 26, 28));
            FillRect(dc, &vr, vBr);
            DeleteObject(vBr);
            SetTextColor(dc, RGB(126, 196, 255));
            const std::wstring vTxt = Utf8ToWide(MidiNoteToCubaseName(ev.data1) + " (" + std::to_string(ev.data1) + ")");
            DrawTextW(dc, vTxt.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawCharcoalBtn(dc, RECT{lx + rw - 74, y, lx + rw - 42, y + 26}, L"+1", HIT_D1_DELTA, +1);
            DrawCharcoalBtn(dc, RECT{lx + rw - 38, y, lx + rw, y + 26}, L"+12", HIT_D1_DELTA, +12);
        } else if (ev.type == ExprOutType::MidiCC) {
            drawSectionLbl(L"数据 1 · CC 控制器编号 (0..127)");
            DrawCharcoalBtn(dc, RECT{lx, y, lx + 38, y + 26}, L"-10", HIT_D1_DELTA, -10);
            DrawCharcoalBtn(dc, RECT{lx + 42, y, lx + 74, y + 26}, L"-1", HIT_D1_DELTA, -1);
            RECT vr{lx + 78, y, lx + rw - 78, y + 26};
            HBRUSH vBr = CreateSolidBrush(RGB(26, 26, 28));
            FillRect(dc, &vr, vBr);
            DeleteObject(vBr);
            SetTextColor(dc, RGB(126, 196, 255));
            const std::wstring vTxt = L"CC " + std::to_wstring(ev.data1);
            DrawTextW(dc, vTxt.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawCharcoalBtn(dc, RECT{lx + rw - 74, y, lx + rw - 42, y + 26}, L"+1", HIT_D1_DELTA, +1);
            DrawCharcoalBtn(dc, RECT{lx + rw - 38, y, lx + rw, y + 26}, L"+10", HIT_D1_DELTA, +10);
        } else if (ev.type == ExprOutType::ChannelReroute) {
            drawSectionLbl(L"目标 MIDI 通道 (1..16)");
            DrawCharcoalBtn(dc, RECT{lx, y, lx + 56, y + 26}, L"-1", HIT_D1_DELTA, -1);
            RECT vr{lx + 62, y, lx + rw - 62, y + 26};
            HBRUSH vBr = CreateSolidBrush(RGB(26, 26, 28));
            FillRect(dc, &vr, vBr);
            DeleteObject(vBr);
            SetTextColor(dc, RGB(126, 196, 255));
            const std::wstring vTxt = L"CH " + std::to_wstring(std::clamp(ev.data1, 1, 16));
            DrawTextW(dc, vTxt.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawCharcoalBtn(dc, RECT{lx + rw - 56, y, lx + rw, y + 26}, L"+1", HIT_D1_DELTA, +1);
        } else {
            drawSectionLbl(L"Program Change 编号 (0..127)");
            DrawCharcoalBtn(dc, RECT{lx, y, lx + 56, y + 26}, L"-1", HIT_D1_DELTA, -1);
            RECT vr{lx + 62, y, lx + rw - 62, y + 26};
            HBRUSH vBr = CreateSolidBrush(RGB(26, 26, 28));
            FillRect(dc, &vr, vBr);
            DeleteObject(vBr);
            SetTextColor(dc, RGB(126, 196, 255));
            const std::wstring vTxt = L"PC " + std::to_wstring(ev.data1);
            DrawTextW(dc, vTxt.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawCharcoalBtn(dc, RECT{lx + rw - 56, y, lx + rw, y + 26}, L"+1", HIT_D1_DELTA, +1);
        }
        y += 36;

        // 6. 数据 2（力度 / CC 值）
        if (ev.type == ExprOutType::KeyswitchNote || ev.type == ExprOutType::MidiCC) {
            drawSectionLbl(ev.type == ExprOutType::KeyswitchNote ? L"数据 2 · 键位触发力度 (Velocity)" : L"数据 2 · CC 控制器值 (0..127)");
            DrawCharcoalBtn(dc, RECT{lx, y, lx + 38, y + 26}, L"-10", HIT_D2_DELTA, -10);
            DrawCharcoalBtn(dc, RECT{lx + 42, y, lx + 74, y + 26}, L"-1", HIT_D2_DELTA, -1);
            RECT vr{lx + 78, y, lx + rw - 78, y + 26};
            HBRUSH vBr = CreateSolidBrush(RGB(26, 26, 28));
            FillRect(dc, &vr, vBr);
            DeleteObject(vBr);
            SetTextColor(dc, RGB(230, 232, 236));
            const std::wstring vTxt = std::to_wstring(ev.data2);
            DrawTextW(dc, vTxt.c_str(), -1, &vr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
            DrawCharcoalBtn(dc, RECT{lx + rw - 74, y, lx + rw - 42, y + 26}, L"+1", HIT_D2_DELTA, +1);
            DrawCharcoalBtn(dc, RECT{lx + rw - 38, y, lx + rw, y + 26}, L"+10", HIT_D2_DELTA, +10);
            y += 30;
            const int pw = (rw - 12) / 4;
            static constexpr int kPresets[4] = {64, 100, 120, 127};
            for (int p = 0; p < 4; ++p) {
                DrawCharcoalBtn(dc, RECT{lx + p * (pw + 4), y, lx + p * (pw + 4) + pw, y + 22},
                                std::to_wstring(kPresets[p]), HIT_D2_PRESET, kPresets[p], ev.data2 == kPresets[p]);
            }
            y += 32;
        }

        // 7. 输出通道
        drawSectionLbl(L"输出通道（0 = 跟随输入通道）");
        DrawCharcoalBtn(dc, RECT{lx, y, lx + 56, y + 25}, L"-1", HIT_CH_DELTA, -1);
        RECT chVr{lx + 62, y, lx + rw - 62, y + 25};
        HBRUSH cBr = CreateSolidBrush(RGB(26, 26, 28));
        FillRect(dc, &chVr, cBr);
        DeleteObject(cBr);
        SetTextColor(dc, RGB(220, 224, 230));
        const std::wstring chTxt = (ev.channel == 0) ? L"跟随轨道通道" : (L"CH " + std::to_wstring(ev.channel));
        DrawTextW(dc, chTxt.c_str(), -1, &chVr, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        DrawCharcoalBtn(dc, RECT{lx + rw - 56, y, lx + rw, y + 25}, L"+1", HIT_CH_DELTA, +1);

        // 底部主同步按钮
        DrawCharcoalBtn(dc, RECT{lx, rightRc.bottom - 38, lx + rw, rightRc.bottom - 10},
                        L"✓ 应用并同步当前轨 JSFX 转译器", HIT_APPLY_SYNC, 0, false, true);
    }

    // 底部状态栏
    SelectObject(dc, fSmall);
    SetTextColor(dc, RGB(154, 158, 166));
    const std::wstring status = g_setupStatusMsg.empty()
                                    ? L"提示：在钢琴卷帘点击左下角 + 添加通道 → 选择「库/音色选择」或「表达映射」，即可原生绘制演奏法。"
                                    : Utf8ToWide(g_setupStatusMsg);
    RECT stRc{12, H - 22, W - 12, H - 4};
    DrawTextW(dc, status.c_str(), -1, &stRc, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);

    DeleteObject(brDiv);
    SelectObject(dc, oldFont);
    DeleteObject(fNorm);
    DeleteObject(fBold);
    DeleteObject(fSmall);

    BitBlt(rawDc, 0, 0, W, H, dc, 0, 0, SRCCOPY);
    SelectObject(dc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(dc);
    EndPaint(hwnd, &ps);
}

void HandleSetupClick(HWND hwnd, POINT pt) {
    CommitInlineRename();
    // 倒序命中检测，确保黑键与色块优先于底层行
    const UiHitBtn* hit = nullptr;
    for (auto it = g_uiHits.rbegin(); it != g_uiHits.rend(); ++it) {
        if (PtInRect(&it->rc, pt)) {
            hit = &(*it);
            break;
        }
    }
    if (!hit) return;

    if (g_maps.empty()) InitBuiltInPresets();
    g_selMapIdx = std::clamp(g_selMapIdx, 0, static_cast<int>(g_maps.size()) - 1);
    auto& selMap = g_maps[static_cast<size_t>(g_selMapIdx)];

    auto ensureEditableCopy = [&]() -> ExpressionMapDef& {
        if (!selMap.builtIn) return selMap;
        // 编辑内置预设时自动另存一份自定义副本，或直接允许内存中生效并持久化
        return g_maps[static_cast<size_t>(g_selMapIdx)];
    };

    switch (hit->id) {
        case HIT_BIND_TRACK: {
            if (MediaTrack* tr = GetActiveTargetTrack()) {
                const std::string guid = GetTrackGuidStr(tr);
                if (!guid.empty()) {
                    g_trackToMapId[guid] = selMap.id;
                    SaveProjectBindings();
                    SyncTrackTranslatorJsfx(tr, &selMap);
                    InvalidateAllEditors();
                    g_setupStatusMsg = "已将「" + selMap.name + "」绑定到轨道「" + GetTrackDisplayName(tr) + "」并前置部署零延迟 JSFX 转译器";
                }
            } else {
                g_setupStatusMsg = "请先在 REAPER 中选中一条乐器轨道";
            }
            break;
        }
        case HIT_IMPORT_CUBASE:
            TriggerImportDialog(true);
            break;
        case HIT_IMPORT_REABANK:
            TriggerImportDialog(false);
            break;
        case HIT_AUDITION_SLOT:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                AuditionArticulationSlot(selMap.slots[static_cast<size_t>(g_selSlotIdx)]);
                g_setupStatusMsg = "已试听发送演奏法：" + selMap.slots[static_cast<size_t>(g_selSlotIdx)].name;
            }
            break;
        case HIT_MAP_ROW:
            g_selMapIdx = std::clamp(hit->arg, 0, static_cast<int>(g_maps.size()) - 1);
            g_selSlotIdx = 0;
            g_slotScrollY = 0;
            break;
        case HIT_MAP_NEW: {
            ExpressionMapDef nm;
            nm.id = "custom_" + std::to_string(GetTickCount64() % 100000);
            nm.name = "自定义表达映射 " + std::to_string(g_maps.size() + 1);
            nm.builtIn = false;
            nm.bankMsb = 64;
            nm.bankLsb = static_cast<int>(10 + (g_maps.size() % 110));
            nm.slots.push_back(MakeKsSlot("长音 Sustain", 1, kPalette[0], 0, 24, 120));
            nm.slots.push_back(MakeKsSlot("断音 Staccato", 1, kPalette[1], 1, 25, 120));
            g_maps.push_back(std::move(nm));
            g_selMapIdx = static_cast<int>(g_maps.size()) - 1;
            g_selSlotIdx = 0;
            SaveCustomMaps();
            g_setupStatusMsg = "已新建自定义表达映射";
            break;
        }
        case HIT_MAP_DUP: {
            ExpressionMapDef cp = selMap;
            cp.builtIn = false;
            cp.id = "copy_" + SanitizeId(selMap.name) + "_" + std::to_string(GetTickCount64() % 10000);
            cp.name = selMap.name + " (副本)";
            cp.bankLsb = static_cast<int>((selMap.bankLsb + 17) % 120);
            g_maps.push_back(std::move(cp));
            g_selMapIdx = static_cast<int>(g_maps.size()) - 1;
            SaveCustomMaps();
            g_setupStatusMsg = "已复制表达映射";
            break;
        }
        case HIT_MAP_DEL: {
            if (!selMap.builtIn && g_maps.size() > 1) {
                g_maps.erase(g_maps.begin() + g_selMapIdx);
                g_selMapIdx = std::clamp(g_selMapIdx, 0, static_cast<int>(g_maps.size()) - 1);
                g_selSlotIdx = 0;
                SaveCustomMaps();
                g_setupStatusMsg = "已删除自定义映射";
            } else {
                g_setupStatusMsg = "内置预设不可删除，可点击「复制」生成可删改副本";
            }
            break;
        }
        case HIT_SLOT_ROW:
            g_selSlotIdx = std::clamp(hit->arg, 0, (std::max)(0, static_cast<int>(selMap.slots.size()) - 1));
            break;
        case HIT_SLOT_COLOR: {
            auto& m = ensureEditableCopy();
            if (hit->arg >= 0 && hit->arg < static_cast<int>(m.slots.size())) {
                auto& s = m.slots[static_cast<size_t>(hit->arg)];
                size_t ci = 0;
                for (size_t k = 0; k < kPalette.size(); ++k) {
                    if (kPalette[k] == s.colorRgb) { ci = (k + 1) % kPalette.size(); break; }
                }
                s.colorRgb = kPalette[ci];
                if (!m.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        }
        case HIT_SLOT_ADD: {
            auto& m = ensureEditableCopy();
            const int idx = static_cast<int>(m.slots.size());
            if (idx < 128) {
                m.slots.push_back(MakeKsSlot(("演奏法 " + std::to_string(idx + 1)).c_str(),
                                             1, kPalette[static_cast<size_t>(idx) % kPalette.size()],
                                             idx, std::clamp(24 + idx, 0, 127), 120));
                g_selSlotIdx = idx;
                if (!m.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        }
        case HIT_SLOT_UP: {
            auto& m = ensureEditableCopy();
            if (g_selSlotIdx > 0 && g_selSlotIdx < static_cast<int>(m.slots.size())) {
                std::swap(m.slots[static_cast<size_t>(g_selSlotIdx)], m.slots[static_cast<size_t>(g_selSlotIdx - 1)]);
                --g_selSlotIdx;
                if (!m.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        }
        case HIT_SLOT_DOWN: {
            auto& m = ensureEditableCopy();
            if (g_selSlotIdx >= 0 && g_selSlotIdx + 1 < static_cast<int>(m.slots.size())) {
                std::swap(m.slots[static_cast<size_t>(g_selSlotIdx)], m.slots[static_cast<size_t>(g_selSlotIdx + 1)]);
                ++g_selSlotIdx;
                if (!m.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        }
        case HIT_SLOT_DEL: {
            auto& m = ensureEditableCopy();
            if (m.slots.size() > 1 && g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(m.slots.size())) {
                m.slots.erase(m.slots.begin() + g_selSlotIdx);
                g_selSlotIdx = std::clamp(g_selSlotIdx, 0, static_cast<int>(m.slots.size()) - 1);
                if (!m.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        }
        case HIT_PIANO_OCT_DOWN:
            g_pianoBaseOctave = std::clamp(g_pianoBaseOctave - 1, 0, 8);
            break;
        case HIT_PIANO_OCT_UP:
            g_pianoBaseOctave = std::clamp(g_pianoBaseOctave + 1, 0, 8);
            break;
        case HIT_PIANO_KEY: {
            auto& m = ensureEditableCopy();
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(m.slots.size())) {
                auto& s = m.slots[static_cast<size_t>(g_selSlotIdx)];
                if (s.outputs.empty()) s.outputs.push_back(ExprOutputEvent{});
                s.outputs.front().type = ExprOutType::KeyswitchNote;
                s.outputs.front().data1 = std::clamp(hit->arg, 0, 127);
                if (s.outputs.front().data2 <= 0) s.outputs.front().data2 = 120;
                AuditionArticulationSlot(s);
                if (!m.builtIn) SaveCustomMaps();
                g_setupStatusMsg = "已设置「" + s.name + "」键位为 " + MidiNoteToCubaseName(hit->arg);
            }
            break;
        }
        case HIT_SLOT_RENAME:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                BeginInlineRename(hit->rc, selMap.slots[static_cast<size_t>(g_selSlotIdx)].name);
            }
            break;
        case HIT_SLOT_GROUP:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                selMap.slots[static_cast<size_t>(g_selSlotIdx)].group = std::clamp(hit->arg, 1, 4);
                if (!selMap.builtIn) SaveCustomMaps();
                InvalidateAllEditors();
            }
            break;
        case HIT_SLOT_MODE:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                selMap.slots[static_cast<size_t>(g_selSlotIdx)].isAttribute = (hit->arg != 0);
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_OUT_TYPE:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                auto& s = selMap.slots[static_cast<size_t>(g_selSlotIdx)];
                if (s.outputs.empty()) s.outputs.push_back(ExprOutputEvent{});
                s.outputs.front().type = static_cast<ExprOutType>(std::clamp(hit->arg, 0, 3));
                if (s.outputs.front().type == ExprOutType::ChannelReroute) {
                    s.outputs.front().data1 = std::clamp(s.outputs.front().data1, 1, 16);
                }
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_D1_DELTA:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                auto& ev = selMap.slots[static_cast<size_t>(g_selSlotIdx)].outputs.front();
                const int lo = (ev.type == ExprOutType::ChannelReroute) ? 1 : 0;
                const int hi = (ev.type == ExprOutType::ChannelReroute) ? 16 : 127;
                ev.data1 = std::clamp(ev.data1 + hit->arg, lo, hi);
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_D2_DELTA:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                auto& ev = selMap.slots[static_cast<size_t>(g_selSlotIdx)].outputs.front();
                ev.data2 = std::clamp(ev.data2 + hit->arg, 0, 127);
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_D2_PRESET:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                auto& ev = selMap.slots[static_cast<size_t>(g_selSlotIdx)].outputs.front();
                ev.data2 = std::clamp(hit->arg, 0, 127);
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_CH_DELTA:
            if (g_selSlotIdx >= 0 && g_selSlotIdx < static_cast<int>(selMap.slots.size())) {
                auto& ev = selMap.slots[static_cast<size_t>(g_selSlotIdx)].outputs.front();
                ev.channel = std::clamp(ev.channel + hit->arg, 0, 16);
                if (!selMap.builtIn) SaveCustomMaps();
            }
            break;
        case HIT_APPLY_SYNC: {
            if (!selMap.builtIn) SaveCustomMaps();
            if (MediaTrack* tr = GetActiveTargetTrack()) {
                const std::string guid = GetTrackGuidStr(tr);
                if (!guid.empty()) {
                    g_trackToMapId[guid] = selMap.id;
                    SaveProjectBindings();
                    SyncTrackTranslatorJsfx(tr, &selMap);
                    InvalidateAllEditors();
                    g_setupStatusMsg = "已重新生成并同步「" + selMap.name + "」的样本级 JSFX 转译器到当前轨道";
                }
            }
            break;
        }
        default:
            break;
    }

    InvalidateRect(hwnd, nullptr, FALSE);
}

LRESULT CALLBACK SetupWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintSetupWindow(hwnd);
            return 0;
        case WM_MOUSEMOVE: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            int nhId = 0, nhArg = -1;
            for (auto it = g_uiHits.rbegin(); it != g_uiHits.rend(); ++it) {
                if (PtInRect(&it->rc, pt)) {
                    nhId = it->id;
                    nhArg = it->arg;
                    break;
                }
            }
            if (nhId != g_hoverHitId || nhArg != g_hoverHitArg) {
                g_hoverHitId = nhId;
                g_hoverHitArg = nhArg;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            POINT pt{static_cast<short>(LOWORD(lParam)), static_cast<short>(HIWORD(lParam))};
            HandleSetupClick(hwnd, pt);
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            g_slotScrollY = (std::max)(0, g_slotScrollY + (delta > 0 ? -2 : 2));
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_COMMAND:
            if (LOWORD(wParam) == 9001 && HIWORD(wParam) == EN_KILLFOCUS) {
                CommitInlineRename();
            }
            return 0;
        case WM_KEYDOWN:
            if (wParam == VK_RETURN && g_renameEditHwnd) {
                CommitInlineRename();
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                if (g_renameEditHwnd) {
                    DestroyWindow(g_renameEditHwnd);
                    g_renameEditHwnd = nullptr;
                } else {
                    ShowWindow(hwnd, SW_HIDE);
                }
                return 0;
            }
            break;
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lParam);
            mmi->ptMinTrackSize.x = 760;
            mmi->ptMinTrackSize.y = 480;
            return 0;
        }
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_CLOSE:
            CommitInlineRename();
            ShowWindow(hwnd, SW_HIDE); // 隐藏而非销毁，二次打开 <1ms 秒开
            return 0;
        case WM_DESTROY:
            g_renameEditHwnd = nullptr;
            g_setupHwnd = nullptr;
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void OpenSetupWindow() {
    if (g_maps.empty()) InitBuiltInPresets();
    if (g_setupHwnd && IsWindow(g_setupHwnd)) {
        // 自动定位到当前轨道已绑定的表达映射
        if (MediaTrack* tr = GetActiveTargetTrack()) {
            if (const ExpressionMapDef* bm = GetTrackBoundMap(tr)) {
                for (size_t i = 0; i < g_maps.size(); ++i) {
                    if (g_maps[i].id == bm->id) {
                        g_selMapIdx = static_cast<int>(i);
                        break;
                    }
                }
            }
        }
        ShowWindow(g_setupHwnd, SW_SHOW);
        SetForegroundWindow(g_setupHwnd);
        InvalidateRect(g_setupHwnd, nullptr, FALSE);
        return;
    }

    HINSTANCE hInst = GetModuleHandleW(nullptr);
    if (!g_setupClassRegistered) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = SetupWndProc;
        wc.hInstance = hInst;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = L"RMF_ExpressionMapSetupWnd";
        if (HWND mainW = GetMainHwnd ? GetMainHwnd() : nullptr) {
            wc.hIcon = reinterpret_cast<HICON>(SendMessageW(mainW, WM_GETICON, ICON_BIG, 0));
            wc.hIconSm = reinterpret_cast<HICON>(SendMessageW(mainW, WM_GETICON, ICON_SMALL, 0));
        }
        if (RegisterClassExW(&wc)) g_setupClassRegistered = true;
    }

    HWND owner = GetMainHwnd ? GetMainHwnd() : nullptr;
    g_setupHwnd = CreateWindowExW(
        0, L"RMF_ExpressionMapSetupWnd", L"表达映射设置 (Expression Map Setup)",
        WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
        CW_USEDEFAULT, CW_USEDEFAULT, 980, 620,
        owner, nullptr, hInst, nullptr);

    if (g_setupHwnd) {
        const BOOL dark = TRUE;
        DwmSetWindowAttribute(g_setupHwnd, 20, &dark, sizeof(dark)); // DWMWA_USE_IMMERSIVE_DARK_MODE
        ShowWindow(g_setupHwnd, SW_SHOW);
        UpdateWindow(g_setupHwnd);
    }
}

void TriggerImportDialog(bool isCubase) {
    wchar_t pathBuf[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = (g_setupHwnd && IsWindowVisible(g_setupHwnd)) ? g_setupHwnd : (GetMainHwnd ? GetMainHwnd() : nullptr);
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
            g_selMapIdx = static_cast<int>(g_maps.size()) - 1;
            g_selSlotIdx = 0;
            SaveCustomMaps();
            g_setupStatusMsg = "已成功导入 Cubase 表达映射：" + g_maps.back().name +
                               "（共 " + std::to_string(g_maps.back().slots.size()) + " 个演奏法插槽）";
            if (MediaTrack* tr = GetActiveTargetTrack()) {
                g_trackToMapId[GetTrackGuidStr(tr)] = g_maps.back().id;
                SaveProjectBindings();
                SyncTrackTranslatorJsfx(tr, &g_maps.back());
            }
            InvalidateAllEditors();
            if (g_setupHwnd) InvalidateRect(g_setupHwnd, nullptr, FALSE);
        } else {
            g_setupStatusMsg = "解析 .expressionmap 失败：未找到有效的 PSoundSlot 定义";
        }
    } else {
        std::vector<ExpressionMapDef> importedList;
        if (ImportReaticulateReabankFile(pathBuf, importedList)) {
            for (auto& m : importedList) {
                g_maps.push_back(std::move(m));
            }
            g_selMapIdx = static_cast<int>(g_maps.size()) - 1;
            g_selSlotIdx = 0;
            SaveCustomMaps();
            g_setupStatusMsg = "已成功导入 " + std::to_string(importedList.size()) + " 套 Reaticulate 表达映射";
            if (MediaTrack* tr = GetActiveTargetTrack()) {
                g_trackToMapId[GetTrackGuidStr(tr)] = g_maps.back().id;
                SaveProjectBindings();
                SyncTrackTranslatorJsfx(tr, &g_maps.back());
            }
            InvalidateAllEditors();
            if (g_setupHwnd) InvalidateRect(g_setupHwnd, nullptr, FALSE);
        } else {
            g_setupStatusMsg = "解析 .reabank 失败：未找到有效的 Bank / Program 条目";
        }
    }
}

// ============================================================================
// midiview 鼠标交互（左键直点插入演奏法 / 右键删除或切换 / 滚轮翻页）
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
                    const auto rows = BuildLaneRowLayouts(*map, topY, lh, rec ? rec->scrollRow : 0);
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
                    rec->scrollRow = (std::max)(0, rec->scrollRow + (delta > 0 ? -1 : 1));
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

            const ExpressionMapDef* map = GetTrackBoundMap(tr);
            if (!map) {
                OpenSetupWindow();
                return 0;
            }

            ExprEditorRecord* rec = FindEditorRec(editor);
            const auto rows = BuildLaneRowLayouts(*map, topY, lh, rec ? rec->scrollRow : 0);
            const bool bypassSnap = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            const double projT = SnapTimeToGrid(EditorXToProjTime(editor, static_cast<double>(pt.x)), bypassSnap);

            for (const auto& r : rows) {
                if (!r.isGroupHeader && pt.y >= r.topY && pt.y < r.topY + r.height) {
                    InsertArticulationAtTime(tk, *map, r.slotIdx, projT);
                    AuditionArticulationSlot(map->slots[static_cast<size_t>(r.slotIdx)]);
                    InvalidateAllEditors();
                    return 0;
                }
            }
            // 点击「声音插槽」标题栏则打开设置窗口
            if (pt.y >= topY && pt.y <= topY + 24) {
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
            if (map) {
                evts = ReadTakeArticulations(tk, *map);
                // 查找点击位置所属的演奏法事件
                ExprEditorRecord* rec = FindEditorRec(editor);
                const auto rows = BuildLaneRowLayouts(*map, topY, lh, rec ? rec->scrollRow : 0);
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
                AppendMenuW(menu, MF_STRING, 1001, Utf8ToWide("♻️  删除此处演奏法「" + slotName + "」").c_str());
                AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            }

            HMENU switchSub = CreatePopupMenu();
            for (size_t i = 0; i < g_maps.size(); ++i) {
                const UINT fl = MF_STRING | ((map && map->id == g_maps[i].id) ? MF_CHECKED : 0);
                AppendMenuW(switchSub, fl, 2000 + static_cast<UINT>(i), Utf8ToWide(g_maps[i].name).c_str());
            }
            AppendMenuW(menu, MF_POPUP, reinterpret_cast<UINT_PTR>(switchSub), Utf8ToWide("🎹  切换当前轨表达映射").c_str());
            AppendMenuW(menu, MF_STRING, 1002, Utf8ToWide("⚙️  打开表达映射设置工作台...").c_str());
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, 1003, Utf8ToWide("📂  导入 Cubase .expressionmap...").c_str());
            AppendMenuW(menu, MF_STRING, 1004, Utf8ToWide("📂  导入 Reaticulate .reabank...").c_str());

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
            } else if (cmd >= 2000 && cmd < 2000 + static_cast<UINT>(g_maps.size())) {
                const auto& chosen = g_maps[cmd - 2000];
                g_trackToMapId[GetTrackGuidStr(tr)] = chosen.id;
                SaveProjectBindings();
                SyncTrackTranslatorJsfx(tr, &chosen);
                InvalidateAllEditors();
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
// 链式原生 Hook：DrawAllEvents / GetCCLaneDisplayName / ShowCCLaneMenu / TrackPopupMenu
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

    MediaItem_Take* take = nullptr;
    MediaItem* item = nullptr;
    MediaTrack* track = nullptr;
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

    // 动态识别 REAPER 本地化/英文的 Bank/Program Select 通道编号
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
                snprintf(outBuf, static_cast<size_t>(outBufSize), "发音法 · %s", m->name.c_str());
            } else {
                snprintf(outBuf, static_cast<size_t>(outBufSize), "发音法 (表达映射)");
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
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("🎭  将本通道切换为表达映射通道").c_str());
        } else {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::UnbindLaneAsExpr;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("↩️  切回原生 Bank/Program 显示").c_str());
        }
        AppendMenuW(exprSub, MF_SEPARATOR, 0, nullptr);

        for (const auto& m : g_maps) {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::BindTrackMap; a.strArg = m.id;
            const UINT fl = MF_STRING | ((curMap && curMap->id == m.id) ? MF_CHECKED : 0);
            AppendMenuW(exprSub, fl, regCmd(a), Utf8ToWide("🎹  " + m.name).c_str());
        }
        if (curMap) {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::UnbindTrackMap;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("🚫  解除当前轨道表达映射绑定").c_str());
        }
        AppendMenuW(exprSub, MF_SEPARATOR, 0, nullptr);
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::OpenSetup;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("⚙️  打开表达映射设置工作台...").c_str());
        }
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::ImportCubase;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("📂  导入 Cubase .expressionmap...").c_str());
        }
        {
            MenuCmdAction a; a.kind = MenuCmdAction::Kind::ImportReabank;
            AppendMenuW(exprSub, MF_STRING, regCmd(a), Utf8ToWide("📂  导入 Reaticulate .reabank...").c_str());
        }

        // 注入到原生 CC 通道下拉菜单顶部，与包络菜单平级共存
        InsertMenuW(hMenu, 0, MF_BYPOSITION | MF_POPUP, reinterpret_cast<UINT_PTR>(exprSub),
                    Utf8ToWide("🎭  表达映射 / 演奏法 (Expression Map)").c_str());
    }

    const BOOL ret = orig(hMenu, uFlags, x, y, nReserved, hWnd, prcRect);
    const UINT cmd = static_cast<UINT>(ret);
    if (cmd >= kMenuCmdBase && cmd < kMenuCmdLimit) {
        auto itAct = g_menuActions.find(cmd);
        if (itAct != g_menuActions.end() && tr) {
            const auto& act = itAct->second;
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
    Diagnostics::Log("expression-map: 原生同级表达映射通道已挂载（后台扫描 + 批量原子启用）");
    InvalidateAllEditors();
    return true;
}

void OnTimerTick() {
    const ULONGLONG now = GetTickCount64();
    if (g_lastTickMs != 0 && now - g_lastTickMs < 250) return;
    g_lastTickMs = now;

    if (!g_hooksInstalled.load(std::memory_order_acquire) &&
        !g_hooksUnavailable.load(std::memory_order_acquire)) {
        TryInstallHooks();
    }

    if (EnumProjects) {
        ReaProject* proj = EnumProjects(-1, nullptr, 0);
        if (proj != g_lastProject) {
            g_lastProject = proj;
            LoadProjectBindings();
            InvalidateAllEditors();
        }
    }
}

// ============================================================================
// Mod 类与自注册
// ============================================================================
class ExpressionMapMod final : public IMod {
public:
    const char* Id() const noexcept override { return "expression-map"; }
    const char* DisplayName() const noexcept override { return "原生表达映射与演奏法（Cubase / Reaticulate）"; }
    int Priority() const noexcept override { return 26; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res;
        g_modEnabled = StateStore::GetBool("mod_expression_map_enabled", true);
        InitBuiltInPresets();
        LoadCustomMaps();
        LoadProjectBindings();

        int actions = 0;
        if (ReaperBridge::RegisterAction(
                "RMF_EXPR_OPEN_SETUP",
                "RMF：打开原生表达映射设置工作台 (Expression Map)",
                []() { OpenSetupWindow(); },
                "🎭  表达映射设置工作台...",
                "表达映射 (Expression Map)",
                0) > 0) {
            ++actions;
        }
        if (ReaperBridge::RegisterAction(
                "RMF_EXPR_OPEN_SETUP_MIDI",
                "RMF：打开原生表达映射设置工作台 (MIDI 编辑器)",
                []() { OpenSetupWindow(); },
                "", "", 32060) > 0) {
            ++actions;
        }
        if (ReaperBridge::RegisterAction(
                "RMF_EXPR_IMPORT_CUBASE",
                "RMF：导入 Cubase 表达映射 (.expressionmap)",
                []() { TriggerImportDialog(true); },
                "📂  导入 Cubase .expressionmap...",
                "表达映射 (Expression Map)",
                0) > 0) {
            ++actions;
        }
        if (ReaperBridge::RegisterAction(
                "RMF_EXPR_IMPORT_REABANK",
                "RMF：导入 Reaticulate 音色库 (.reabank)",
                []() { TriggerImportDialog(false); },
                "📂  导入 Reaticulate .reabank...",
                "表达映射 (Expression Map)",
                0) > 0) {
            ++actions;
        }
        if (ReaperBridge::RegisterAction(
                "RMF_EXPR_TOGGLE_MOD",
                "RMF：启用/暂停钢琴卷帘原生表达映射通道",
                []() {
                    const bool next = !StateStore::GetBool("mod_expression_map_enabled", true);
                    StateStore::SetBool("mod_expression_map_enabled", next, true);
                    StateStore::NotifyListeners();
                },
                "🎭  启用原生表达映射通道",
                "表达映射 (Expression Map)",
                0,
                []() -> int { return g_modEnabled ? 1 : 0; }) > 0) {
            ++actions;
        }

        timerToken_ = ReaperBridge::AddTimerCallback([]() { OnTimerTick(); });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "原生表达映射与演奏法（Expression Map）",
            "取代外置 Lua 窗口：直接在钢琴卷帘原生 CC 通道中提供 Cubase 风格声音插槽与分组泳道，兼容 Cubase .expressionmap 与 Reaticulate .reabank，并通过前置零延迟 JSFX 样本级转译键位开关/CC/通道路由。",
            []() { OpenSetupWindow(); },
            "打开表达映射设置工作台",
        });

        res.status = ModHealthStatus::Active;
        res.registeredActions = actions;
        res.detail = "Native Expression Map ready (deferred background ABI probe)";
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
        for (auto& rec : g_editors) {
            if (rec.subclassed && rec.midiViewHwnd && IsWindow(rec.midiViewHwnd)) {
                RemoveWindowSubclass(rec.midiViewHwnd, ExprMidiViewSubclassProc, kExprMidiViewSubclassId);
            }
            rec = {};
        }
        if (g_setupHwnd && IsWindow(g_setupHwnd) && !isProcessTerminating) {
            DestroyWindow(g_setupHwnd);
            g_setupHwnd = nullptr;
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
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::ExpressionMapMod)
