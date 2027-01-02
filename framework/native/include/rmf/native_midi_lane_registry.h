#pragma once
#include "reaper_bridge.h"
#include <optional>

namespace rmf::NativeMidiLaneRegistry {
using LiceFillRectFn = void (*)(void* dest, int x, int y, int w, int h, uint32_t color, float alpha, int mode);
using LiceGetPixelFn = uint32_t (*)(void* bm, int x, int y);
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
    LiceGetPixelFn getPixel = nullptr;
    LiceLineIntFn lineInt = nullptr;
    LiceCreateFontFn createFont = nullptr;
    LiceDestroyFontFn destroyFont = nullptr;
    LiceSetFromHFontFn setFromHFont = nullptr;
    LiceSetTextColorFn setTextColor = nullptr;
    LiceDrawTextFn drawText = nullptr;

    bool Ready() const noexcept { return fillRect != nullptr && lineInt != nullptr; }
    bool TextReady() const noexcept { return setTextColor != nullptr && drawText != nullptr && createFont && destroyFont && setFromHFont; }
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

    int32_t dpiScaleOff = 0;      // MIDIPianoWindow::dpiScale256 (0x0C24)
    int32_t editorHwndOff = 0;    // MIDIPianoWindow::hwnd (0x0798)
    int32_t laneListBufOff = 0;   // MIDIPianoWindow::velLanes.m_buf (0x02D8)
    int32_t laneListSizeOff = 0;  // MIDIPianoWindow::velLanes.m_size (0x02E4)
    int32_t laneTypeOff = 0x38;   // CCLane::laneType (0x38)
    int32_t timebaseOff = 0;      // MIDIPianoWindow::timebase (0x08B8)
    int32_t leftEdgeOff = 0;      // MIDIPianoWindow::leftEdge (0x0890)
    int32_t pxPerUnitOff = 0;     // MIDIPianoWindow::pxPerUnit (0x0898)

    std::string statusDetail;
};
struct MenuContext {
    void* editor = nullptr;
    HWND pianoViewHwnd = nullptr;
    HWND midiViewHwnd = nullptr;
    void* ccLanePtr = nullptr;
    uint32_t laneIdx = 0;
    int origLaneType = -1;
    bool handledByMod = false;
    void SetType(int type) const noexcept;
};

struct Lane { int index, type, top, height; };
using MenuHandler = std::function<bool(UINT)>;
struct Client {
    bool* enabled;
    void (*draw)(void*, void*, int, const std::vector<Lane>&);
    const char* (*name)(void*, int, char*, int, const char*) = nullptr;
    MenuHandler (*menu)(HMENU, MenuContext*) = nullptr;
    void (*afterMenu)(const MenuContext&) = nullptr;
};

using Input = std::optional<LRESULT> (*)(HWND, UINT, WPARAM, LPARAM, void*);
bool AttachInput(HWND view, Input handler, void* editor);
void DetachInput(HWND view, Input handler);
HWND GetEditorHwnd(void* editor) noexcept;
bool GetEditorContext(void* editor, MediaItem_Take*& take, MediaItem*& item, MediaTrack*& track) noexcept;
double EditorXToProjTime(void* editor, double x) noexcept;
void Register(Client client);
void Shutdown(bool terminating);
extern const LiceApi& g_lice;
extern const MidiLaneAbi& g_abi;
int GetEditorDpiScale256(void* editor) noexcept;
void* GetCCLanePtr(void* editor, int laneIdx) noexcept;
int GetCCLaneType(void* editor, int laneIdx) noexcept;
double EditorProjTimeToX(void* editor, double projSec) noexcept;
// 主线程在两次调用之间采集正常绘制结果，不强制同步重绘。无样本时各项独立缺省。
struct PianoViewport {
    double startX = 0, endX = 0;
    int noteHeight = 0, rowHeight = 0;
    int topPitch = -1, bottomPitch = -1;
    int firstLaneY = -1;
};
void BeginViewportMeasurement(HWND editor, double start, double end);
PianoViewport EndViewportMeasurement(HWND editor);
using PitchAtY = int64_t(__fastcall*)(void*, int, int*, char);
void ReportNoteRows(void* editor, int height, int rowHeight, PitchAtY pitchAtY) noexcept;
int HitTest(void* editor, int y, int* top, int* height) noexcept;
}
