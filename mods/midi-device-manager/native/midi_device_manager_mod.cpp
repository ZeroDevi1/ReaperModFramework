#include "rmf/mod_api.h"
#include "rmf/native_theme.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <dbt.h>
#include <dwmapi.h>
#include <mmsystem.h>
#include <objidl.h>
#include <gdiplus.h>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#pragma comment(lib, "winmm.lib")

namespace rmf::mods {
namespace {

constexpr wchar_t kWatcherClass[] = L"RMF_MidiHotplugWatcherWnd";
constexpr wchar_t kPanelClass[] = L"RMF_MidiDeviceManagerWnd";
constexpr char kDockIdent[] = "RMF_MIDI_DEVICE_MANAGER";

// GUID_DEVINTERFACE_USB_DEVICE {A5DCBF10-6530-11D2-901F-00C04FB951ED}
constexpr GUID kGuidUsbDevice = {
    0xA5DCBF10, 0x6530, 0x11D2, {0x90, 0x1F, 0x00, 0xC0, 0x4F, 0xB9, 0x51, 0xED}
};

struct MidiPortRow {
    int reaperDevIdx = -1;
    std::string sysName;
    std::string reaperDisplayName;
    std::string customAlias;
    bool online = false;
    bool enabledInReaper = false;
    ULONGLONG lastActivityTick = 0;
    std::string lastEventSummary;
};

enum class HitKind : uint8_t {
    None = 0,
    ToggleAutoHotplug,
    ToggleDeferWhilePlay,
    BtnResetAllMidi,
    BtnOpenReaperPrefs,
    InputRowAlias,
    OutputRowAlias,
    OutputRowTestNote,
    ScrollBarVTrack,
    ScrollBarVThumb,
};

struct HitZone {
    RECT rc{};
    HitKind kind = HitKind::None;
    int idx = -1;
    int auxA = 0;
    int auxB = 0;
    int auxC = 0;
};

struct GdiPlusScope {
    ULONG_PTR token = 0;
    void Ensure() {
        if (token) return;
        Gdiplus::GdiplusStartupInput in{};
        Gdiplus::GdiplusStartup(&token, &in, nullptr);
    }
    void Shutdown() {
        if (token) {
            Gdiplus::GdiplusShutdown(token);
            token = 0;
        }
    }
};

GdiPlusScope g_gdip;

double GetDpiScale(HWND hwnd) noexcept {
    return NativeUi::GetDpiScale(hwnd);
}

Gdiplus::Color PalCol(rmf::theme::ColorRgb c, uint8_t a = 255) noexcept {
    return Gdiplus::Color(a, c.r, c.g, c.b);
}

void ApplyDarkChrome(HWND hwnd) noexcept {
    NativeUi::ApplyDarkTitleBar(hwnd);
}

void AddRoundRect(Gdiplus::GraphicsPath& path, float x, float y, float w, float h, float r) {
    const float d = (std::min)(r * 2.0f, (std::min)(w, h));
    if (d <= 0.5f) {
        path.AddRectangle(Gdiplus::RectF(x, y, w, h));
        return;
    }
    path.AddArc(x, y, d, d, 180.0f, 90.0f);
    path.AddArc(x + w - d, y, d, d, 270.0f, 90.0f);
    path.AddArc(x + w - d, y + h - d, d, d, 0.0f, 90.0f);
    path.AddArc(x, y + h - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void FillRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Brush& br) {
    Gdiplus::GraphicsPath p;
    AddRoundRect(p, x, y, w, h, r);
    g.FillPath(&br, &p);
}

void DrawRoundRect(Gdiplus::Graphics& g, float x, float y, float w, float h, float r, const Gdiplus::Pen& pen) {
    Gdiplus::GraphicsPath p;
    AddRoundRect(p, x, y, w, h, r);
    g.DrawPath(&pen, &p);
}

void DrawTextUtf8(Gdiplus::Graphics& g,
                  const std::string& text,
                  const Gdiplus::Font& font,
                  const Gdiplus::RectF& rect,
                  const Gdiplus::Brush& br,
                  Gdiplus::StringAlignment hAlign = Gdiplus::StringAlignmentNear,
                  Gdiplus::StringAlignment vAlign = Gdiplus::StringAlignmentCenter) {
    const std::wstring w = ReaperBridge::Utf8ToWide(text);
    Gdiplus::StringFormat fmt;
    fmt.SetAlignment(hAlign);
    fmt.SetLineAlignment(vAlign);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    g.DrawString(w.c_str(), -1, &font, rect, &fmt, &br);
}

std::string SanitizeKey(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-') {
            out.push_back(static_cast<char>(c));
        } else {
            out.push_back('_');
        }
    }
    if (out.size() > 64) out.resize(64);
    return out;
}

std::string NoteNumberToName(int pitch) {
    static constexpr const char* kNames[12] = {"C", "C#", "D", "Eb", "E", "F", "F#", "G", "Ab", "A", "Bb", "B"};
    const int pc = ((pitch % 12) + 12) % 12;
    const int oct = (pitch / 12) - 1;
    char buf[16]{};
    std::snprintf(buf, sizeof(buf), "%s%d", kNames[pc], oct);
    return buf;
}

std::string FormatMidiMessageShort(const unsigned char* data, int len) {
    if (!data || len <= 0) return {};
    const uint8_t st = data[0];
    const uint8_t hi = st & 0xF0;
    const int ch = (st & 0x0F) + 1;
    char buf[48]{};
    if (hi == 0x90 && len >= 3) {
        if (data[2] == 0) std::snprintf(buf, sizeof(buf), "Ch%d Off %s", ch, NoteNumberToName(data[1]).c_str());
        else std::snprintf(buf, sizeof(buf), "Ch%d %s v%d", ch, NoteNumberToName(data[1]).c_str(), static_cast<int>(data[2]));
    } else if (hi == 0x80 && len >= 2) {
        std::snprintf(buf, sizeof(buf), "Ch%d Off %s", ch, NoteNumberToName(data[1]).c_str());
    } else if (hi == 0xB0 && len >= 3) {
        std::snprintf(buf, sizeof(buf), "Ch%d CC%d=%d", ch, static_cast<int>(data[1]), static_cast<int>(data[2]));
    } else if (hi == 0xE0 && len >= 3) {
        const int bend = (static_cast<int>(data[2]) << 7) | static_cast<int>(data[1]);
        std::snprintf(buf, sizeof(buf), "Ch%d PB %d", ch, bend - 8192);
    } else if (hi == 0xC0 && len >= 2) {
        std::snprintf(buf, sizeof(buf), "Ch%d PC %d", ch, static_cast<int>(data[1]));
    } else {
        std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(st));
    }
    return buf;
}

struct MidiManagerState {
    HWND watcherHwnd = nullptr;
    HDEVNOTIFY devNotify = nullptr;
    HWND panelHwnd = nullptr;
    bool docked = false;

    bool autoHotplug = true;
    bool deferWhilePlaying = true;
    uint64_t hotplugTask = 0;
    uint64_t activityTimer = 0;
    bool pendingReinitAfterStop = false;
    std::string lastWinMmFingerprint;
    std::string lastStatusBadge;
    ULONGLONG lastStatusTick = 0;

    std::vector<MidiPortRow> inputs;
    std::vector<MidiPortRow> outputs;
    std::unordered_set<std::string> knownInputHistory;
    std::unordered_set<std::string> knownOutputHistory;

    int lastRecentEventId = 0;
    std::string globalLastMidi;
    int scrollY = 0;
    int maxScrollY = 0;
    bool draggingScroll = false;
    int dragStartY = 0;
    double dragStartScrollY = 0.0;
    int dragTrackH = 1;
    int dragThumbH = 1;
    std::vector<HitZone> hits;
};

MidiManagerState g_mm;
std::atomic<bool> g_modEnabled{true};

std::string BuildWinMmFingerprint() {
    std::string fp;
    const UINT nIn = midiInGetNumDevs();
    fp += "IN:" + std::to_string(nIn) + "|";
    for (UINT i = 0; i < nIn; ++i) {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            fp += ReaperBridge::WideToUtf8(caps.szPname);
            fp += ";";
        }
    }
    const UINT nOut = midiOutGetNumDevs();
    fp += "OUT:" + std::to_string(nOut) + "|";
    for (UINT i = 0; i < nOut; ++i) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            fp += ReaperBridge::WideToUtf8(caps.szPname);
            fp += ";";
        }
    }
    return fp;
}

void RefreshDeviceLists(bool reinitialized = false) {
    using GetNoAliasFn = bool (*)(int, char*, int);
    static GetNoAliasFn getInNoAlias = reinterpret_cast<GetNoAliasFn>(ReaperBridge::GetReaperFunc("GetMIDIInputNameNoAlias"));
    static GetNoAliasFn getOutNoAlias = reinterpret_cast<GetNoAliasFn>(ReaperBridge::GetReaperFunc("GetMIDIOutputNameNoAlias"));

    // 保留旧活动时间戳
    std::unordered_map<std::string, std::pair<ULONGLONG, std::string>> prevActivity;
    for (const auto& r : g_mm.inputs) {
        prevActivity[r.sysName] = {r.lastActivityTick, r.lastEventSummary};
    }

    // 1. 收集 Windows 实时在线硬件端口
    std::unordered_set<std::string> liveWinIn;
    const UINT nWinIn = midiInGetNumDevs();
    for (UINT i = 0; i < nWinIn; ++i) {
        MIDIINCAPSW caps{};
        if (midiInGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            std::string nm = ReaperBridge::WideToUtf8(caps.szPname);
            if (!nm.empty()) {
                liveWinIn.insert(nm);
                g_mm.knownInputHistory.insert(nm);
            }
        }
    }

    std::unordered_set<std::string> liveWinOut;
    const UINT nWinOut = midiOutGetNumDevs();
    for (UINT i = 0; i < nWinOut; ++i) {
        MIDIOUTCAPSW caps{};
        if (midiOutGetDevCapsW(i, &caps, sizeof(caps)) == MMSYSERR_NOERROR) {
            std::string nm = ReaperBridge::WideToUtf8(caps.szPname);
            if (!nm.empty()) {
                liveWinOut.insert(nm);
                g_mm.knownOutputHistory.insert(nm);
            }
        }
    }

    // 2. 匹配 REAPER 内部 MIDI 输入端口表
    std::vector<MidiPortRow> nextIn;
    std::unordered_set<std::string> seenIn;
    const int nReaperIn = GetNumMIDIInputs ? GetNumMIDIInputs() : 0;
    for (int i = 0; i < nReaperIn; ++i) {
        char disp[256]{};
        const bool enabled = GetMIDIInputName ? GetMIDIInputName(i, disp, sizeof(disp)) : false;
        char raw[256]{};
        if (getInNoAlias) getInNoAlias(i, raw, sizeof(raw));
        std::string sysName = raw[0] ? std::string(raw) : std::string(disp);
        if (sysName.empty()) continue;

        seenIn.insert(sysName);
        g_mm.knownInputHistory.insert(sysName);

        MidiPortRow row{};
        row.reaperDevIdx = i;
        row.sysName = sysName;
        row.reaperDisplayName = disp[0] ? std::string(disp) : sysName;
        row.customAlias = StateStore::GetString("midi_in_alias." + SanitizeKey(sysName), "");
        row.online = liveWinIn.count(sysName) > 0 || enabled;
        row.enabledInReaper = enabled;
        if (auto it = prevActivity.find(sysName); it != prevActivity.end()) {
            row.lastActivityTick = it->second.first;
            row.lastEventSummary = it->second.second;
        }
        nextIn.push_back(std::move(row));
    }
    // 补充 Windows 已插上但尚未被 REAPER 激活的端口，以及离线历史端口
    for (const auto& nm : g_mm.knownInputHistory) {
        if (seenIn.count(nm)) continue;
        MidiPortRow row{};
        row.reaperDevIdx = -1;
        row.sysName = nm;
        row.reaperDisplayName = nm;
        row.customAlias = StateStore::GetString("midi_in_alias." + SanitizeKey(nm), "");
        row.online = liveWinIn.count(nm) > 0;
        row.enabledInReaper = false;
        nextIn.push_back(std::move(row));
    }
    std::stable_sort(nextIn.begin(), nextIn.end(), [](const MidiPortRow& a, const MidiPortRow& b) {
        if (a.online != b.online) return a.online > b.online;
        if (a.enabledInReaper != b.enabledInReaper) return a.enabledInReaper > b.enabledInReaper;
        return a.sysName < b.sysName;
    });
    g_mm.inputs = std::move(nextIn);

    // 3. 匹配 REAPER 内部 MIDI 输出端口表
    std::vector<MidiPortRow> nextOut;
    std::unordered_set<std::string> seenOut;
    const int nReaperOut = GetNumMIDIOutputs ? GetNumMIDIOutputs() : 0;
    for (int i = 0; i < nReaperOut; ++i) {
        char disp[256]{};
        const bool enabled = GetMIDIOutputName ? GetMIDIOutputName(i, disp, sizeof(disp)) : false;
        char raw[256]{};
        if (getOutNoAlias) getOutNoAlias(i, raw, sizeof(raw));
        std::string sysName = raw[0] ? std::string(raw) : std::string(disp);
        if (sysName.empty()) continue;

        seenOut.insert(sysName);
        g_mm.knownOutputHistory.insert(sysName);

        MidiPortRow row{};
        row.reaperDevIdx = i;
        row.sysName = sysName;
        row.reaperDisplayName = disp[0] ? std::string(disp) : sysName;
        row.customAlias = StateStore::GetString("midi_out_alias." + SanitizeKey(sysName), "");
        row.online = liveWinOut.count(sysName) > 0 || enabled;
        row.enabledInReaper = enabled;
        nextOut.push_back(std::move(row));
    }
    for (const auto& nm : g_mm.knownOutputHistory) {
        if (seenOut.count(nm)) continue;
        MidiPortRow row{};
        row.reaperDevIdx = -1;
        row.sysName = nm;
        row.reaperDisplayName = nm;
        row.customAlias = StateStore::GetString("midi_out_alias." + SanitizeKey(nm), "");
        row.online = liveWinOut.count(nm) > 0;
        row.enabledInReaper = false;
        nextOut.push_back(std::move(row));
    }
    std::stable_sort(nextOut.begin(), nextOut.end(), [](const MidiPortRow& a, const MidiPortRow& b) {
        if (a.online != b.online) return a.online > b.online;
        if (a.enabledInReaper != b.enabledInReaper) return a.enabledInReaper > b.enabledInReaper;
        return a.sysName < b.sysName;
    });
    g_mm.outputs = std::move(nextOut);

    // 同步至全局共享 MidiDeviceContext，供其他 Mod 零耦合感知 MIDI 端口状态
    int onIn = 0, enIn = 0, onOut = 0, enOut = 0;
    for (const auto& r : g_mm.inputs) {
        if (r.online) ++onIn;
        if (r.enabledInReaper) ++enIn;
    }
    for (const auto& r : g_mm.outputs) {
        if (r.online) ++onOut;
        if (r.enabledInReaper) ++enOut;
    }
    MidiDeviceContext::Update(onIn, enIn, onOut, enOut, g_mm.globalLastMidi, g_mm.lastStatusBadge, reinitialized);
}

void ExecuteSafeMidiReinit(const char* reasonBadge) {
    g_mm.pendingReinitAfterStop = false;
    if (midi_reinit) {
        midi_reinit();
    }
    if (Main_OnCommandEx) {
        Main_OnCommandEx(41175, 0, nullptr); // Reset all MIDI devices
    }
    g_mm.lastWinMmFingerprint = BuildWinMmFingerprint();
    g_mm.lastStatusBadge = reasonBadge ? reasonBadge : "已重载 MIDI";
    g_mm.lastStatusTick = GetTickCount64();
    RefreshDeviceLists(true);
    if (g_mm.panelHwnd && IsWindow(g_mm.panelHwnd) && IsWindowVisible(g_mm.panelHwnd)) {
        InvalidateRect(g_mm.panelHwnd, nullptr, FALSE);
    }
}

void SendTestChordToVirtualKeyboard() {
    if (!StuffMIDIMessage) return;
    // 向 REAPER 虚拟键盘注入短促 C4 测试音并延后释放
    StuffMIDIMessage(0, 0x90, 60, 96);
    ReaperBridge::PostUiTask([]() {
        if (StuffMIDIMessage) StuffMIDIMessage(0, 0x80, 60, 0);
    });
}

void PollLiveMidiActivity() {
    if (!MIDI_GetRecentInputEvent) return;
    const ULONGLONG now = GetTickCount64();
    bool anyUpdate = false;
    const int previousId = g_mm.lastRecentEventId;

    for (int idx = 0; idx < 16; ++idx) {
        char buf[64]{};
        int sz = static_cast<int>(sizeof(buf));
        int ts = 0;
        int devIdx = -1;
        double projPos = 0.0;
        int loopCnt = 0;
        const int evtId = MIDI_GetRecentInputEvent(idx, buf, &sz, &ts, &devIdx, &projPos, &loopCnt);
        if (evtId == 0 || evtId == previousId) break;
        if (idx == 0) g_mm.lastRecentEventId = evtId;
        if (sz <= 0) continue;

        const std::string summary = FormatMidiMessageShort(reinterpret_cast<const unsigned char*>(buf), sz);
        if (!summary.empty()) {
            if (idx == 0 && g_mm.globalLastMidi != summary) {
                g_mm.globalLastMidi = summary;
                MidiDeviceContext::SetLastInput(summary);
                anyUpdate = true;
            }
            for (auto& r : g_mm.inputs) {
                if (r.reaperDevIdx == (devIdx & 0xFFFF)) {
                    // 历史按新到旧返回，保留同一设备本轮最新一条。
                    if (r.lastActivityTick == now) break;
                    r.lastActivityTick = now;
                    r.lastEventSummary = summary;
                    anyUpdate = true;
                    break;
                }
            }
        }
    }

    // 信号灯只有亮、灭两态，到期时重绘一次。
    for (auto& r : g_mm.inputs) {
        if (r.lastActivityTick && now - r.lastActivityTick >= 360) {
            r.lastActivityTick = 0;
            anyUpdate = true;
        }
    }
    if (g_mm.lastStatusTick && now - g_mm.lastStatusTick >= 4000) {
        g_mm.lastStatusTick = 0;
        anyUpdate = true;
    }
    if (anyUpdate && g_mm.panelHwnd && IsWindow(g_mm.panelHwnd) && IsWindowVisible(g_mm.panelHwnd)) {
        InvalidateRect(g_mm.panelHwnd, nullptr, FALSE);
    }
}

void PushHit(float x, float y, float w, float h, HitKind kind, int idx = -1, int a = 0, int b = 0, int c = 0) {
    RECT rc{
        static_cast<LONG>(std::floor(x)),
        static_cast<LONG>(std::floor(y)),
        static_cast<LONG>(std::ceil(x + w)),
        static_cast<LONG>(std::ceil(y + h)),
    };
    g_mm.hits.push_back({rc, kind, idx, a, b, c});
}

void PaintManagerPanel(HWND hwnd) {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(hwnd, &ps);
    RECT rc{};
    GetClientRect(hwnd, &rc);
    const int w = static_cast<int>(rc.right - rc.left);
    const int h = static_cast<int>(rc.bottom - rc.top);
    if (w <= 0 || h <= 0) {
        EndPaint(hwnd, &ps);
        return;
    }

    g_gdip.Ensure();
    HDC memDc = CreateCompatibleDC(hdc);
    HBITMAP memBmp = CreateCompatibleBitmap(hdc, w, h);
    HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, memBmp));
    g_mm.hits.clear();

    const double dpi = GetDpiScale(hwnd);
    const ULONGLONG now = GetTickCount64();

    {
        Gdiplus::Graphics g(memDc);
        g.SetSmoothingMode(Gdiplus::SmoothingModeHighQuality);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);

        const auto& pal = rmf::theme::CurrentPalette();
        Gdiplus::SolidBrush rootBg(PalCol(pal.panelBg));
        g.FillRectangle(&rootBg, 0, 0, w, h);

        Gdiplus::FontFamily fam(L"Microsoft YaHei UI");
        Gdiplus::Font hdrFont(&fam, static_cast<Gdiplus::REAL>(12.2 * dpi), Gdiplus::FontStyleBold, Gdiplus::UnitPixel);
        Gdiplus::Font bodyFont(&fam, static_cast<Gdiplus::REAL>(12.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::Font smallFont(&fam, static_cast<Gdiplus::REAL>(11.0 * dpi), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);

        // REAPER 原生 Project Bay / Track Manager 风格顶栏（标准 9pt 高 DPI 适配）
        const float topH = static_cast<float>(30.0 * dpi);
        Gdiplus::SolidBrush topBg(PalCol(pal.toolbarBg));
        g.FillRectangle(&topBg, 0.0f, 0.0f, static_cast<float>(w), topH);
        Gdiplus::Pen divPen(PalCol(pal.border), 1.0f);
        g.DrawLine(&divPen, 0.0f, topH - 1, static_cast<float>(w), topH - 1);

        float tx = static_cast<float>(8.0 * dpi);
        const float by = static_cast<float>(3.0 * dpi);
        const float bh = topH - static_cast<float>(6.0 * dpi);

        auto drawCheck = [&](const std::string& lbl, float cw, bool checked, HitKind hk) {
            const float box = static_cast<float>(12.0 * dpi);
            const float cy = by + (bh - box) * 0.5f;
            Gdiplus::SolidBrush bBg(PalCol(pal.wellBg));
            g.FillRectangle(&bBg, tx, cy, box, box);
            Gdiplus::Pen bEd(PalCol(checked ? pal.accent : pal.border), 1.0f);
            g.DrawRectangle(&bEd, tx, cy, box, box);
            if (checked) {
                Gdiplus::Pen ckPen(PalCol(pal.accent), static_cast<float>(1.6 * dpi));
                g.DrawLine(&ckPen, tx + box * 0.22f, cy + box * 0.52f, tx + box * 0.44f, cy + box * 0.76f);
                g.DrawLine(&ckPen, tx + box * 0.44f, cy + box * 0.76f, tx + box * 0.80f, cy + box * 0.26f);
            }
            Gdiplus::SolidBrush tbr(PalCol(pal.textPrimary));
            DrawTextUtf8(g, lbl, smallFont, Gdiplus::RectF(tx + box + static_cast<float>(5 * dpi), by, cw - box - 4, bh), tbr);
            PushHit(tx, by, cw, bh, hk);
            tx += cw + static_cast<float>(8.0 * dpi);
        };

        auto drawFlatBtn = [&](const std::string& lbl, float bw, HitKind hk) {
            Gdiplus::SolidBrush br(PalCol(pal.btnBg));
            FillRoundRect(g, tx, by, bw, bh, static_cast<float>(2.0 * dpi), br);
            Gdiplus::Pen ed(PalCol(pal.border), 1.0f);
            DrawRoundRect(g, tx, by, bw, bh, static_cast<float>(2.0 * dpi), ed);
            Gdiplus::SolidBrush tbr(PalCol(pal.textPrimary));
            DrawTextUtf8(g, lbl, smallFont, Gdiplus::RectF(tx, by, bw, bh), tbr,
                         Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
            PushHit(tx, by, bw, bh, hk);
            tx += bw + static_cast<float>(5.0 * dpi);
        };

        drawCheck("自动热插拔", static_cast<float>(88 * dpi), g_mm.autoHotplug, HitKind::ToggleAutoHotplug);
        drawCheck("播放时延后", static_cast<float>(88 * dpi), g_mm.deferWhilePlaying, HitKind::ToggleDeferWhilePlay);
        drawFlatBtn("重置 MIDI", static_cast<float>(76 * dpi), HitKind::BtnResetAllMidi);
        drawFlatBtn("原生设置", static_cast<float>(74 * dpi), HitKind::BtnOpenReaperPrefs);

        // 右侧原生凹槽状态读数框（零药丸胶囊）
        const std::string rightTag = (!g_mm.lastStatusBadge.empty() && now - g_mm.lastStatusTick < 4000)
                                         ? g_mm.lastStatusBadge
                                         : (g_mm.globalLastMidi.empty() ? "—" : g_mm.globalLastMidi);
        const float tagW = static_cast<float>(128.0 * dpi);
        const float tagX = (std::max)(tx + 6.0f, static_cast<float>(w) - tagW - static_cast<float>(8.0 * dpi));
        Gdiplus::SolidBrush tagBg(PalCol(pal.wellBg));
        g.FillRectangle(&tagBg, tagX, by, tagW, bh);
        Gdiplus::Pen tagEd(PalCol(pal.borderSubtle), 1.0f);
        g.DrawRectangle(&tagEd, tagX, by, tagW, bh);
        Gdiplus::SolidBrush tagTxt(PalCol(pal.textSecondary));
        DrawTextUtf8(g, rightTag, smallFont, Gdiplus::RectF(tagX + 6, by, tagW - 12, bh), tagTxt,
                     Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);

        // 主体紧凑矩阵网格区（对齐 REAPER Track Manager / Project Bay）
        const Gdiplus::RectF body(0.0f, topH, static_cast<float>(w), (std::max)(20.0f, static_cast<float>(h) - topH));
        g.SetClip(body);

        const float pad = static_cast<float>(8.0 * dpi);
        const float sbReserve = static_cast<float>(12.0 * dpi);
        const float rowH = static_cast<float>(25.0 * dpi);
        float y = body.Y + pad - static_cast<float>(g_mm.scrollY);
        const float tableW = (std::max)(240.0f, body.Width - pad * 2.0f - sbReserve);
        Gdiplus::Pen gridPen(PalCol(pal.borderSubtle), 1.0f);

        auto drawSection = [&](const char* title, const std::vector<MidiPortRow>& rows, bool isInput) {
            Gdiplus::SolidBrush secTxt(PalCol(pal.textSecondary));
            char secTitle[64]{};
            int onlineCnt = 0;
            for (const auto& r : rows) if (r.online) ++onlineCnt;
            std::snprintf(secTitle, sizeof(secTitle), "%s (%d/%zu)", title, onlineCnt, rows.size());
            DrawTextUtf8(g, secTitle, hdrFont, Gdiplus::RectF(pad, y, tableW, static_cast<float>(21 * dpi)), secTxt);
            y += static_cast<float>(23 * dpi);

            const float colLed = static_cast<float>(24 * dpi);
            const float colState = static_cast<float>(70 * dpi);
            const float colRight = static_cast<float>(126 * dpi);
            const float colAlias = (std::max)(static_cast<float>(100 * dpi), (tableW - colLed - colState - colRight) * 0.34f);
            const float colName = (std::max)(static_cast<float>(120 * dpi), tableW - colLed - colState - colRight - colAlias);
            const float hdrH = static_cast<float>(23 * dpi);

            Gdiplus::SolidBrush thBg(PalCol(pal.toolbarBg));
            g.FillRectangle(&thBg, pad, y, tableW, hdrH);
            g.DrawRectangle(&divPen, pad, y, tableW, hdrH);
            Gdiplus::SolidBrush thTxt(PalCol(pal.textSecondary));
            DrawTextUtf8(g, "状态", smallFont, Gdiplus::RectF(pad + colLed, y, colState, hdrH), thTxt);
            DrawTextUtf8(g, "端口", smallFont, Gdiplus::RectF(pad + colLed + colState, y, colName, hdrH), thTxt);
            DrawTextUtf8(g, "别名", smallFont, Gdiplus::RectF(pad + colLed + colState + colName, y, colAlias, hdrH), thTxt);
            DrawTextUtf8(g, isInput ? "输入监视" : "测试", smallFont,
                         Gdiplus::RectF(pad + colLed + colState + colName + colAlias, y, colRight - 6, hdrH),
                         thTxt, Gdiplus::StringAlignmentFar);
            y += hdrH;

            for (size_t i = 0; i < rows.size(); ++i) {
                const auto& r = rows[i];
                Gdiplus::SolidBrush rowBg(PalCol((i % 2 == 0) ? pal.wellBg : pal.rowAltBg));
                g.FillRectangle(&rowBg, pad, y, tableW, rowH);
                g.DrawLine(&gridPen, pad, y + rowH, pad + tableW, y + rowH);
                g.DrawLine(&gridPen, pad, y, pad, y + rowH);
                g.DrawLine(&gridPen, pad + tableW, y, pad + tableW, y + rowH);

                // 紧凑 5px 实时信号点
                const bool pulse = isInput && r.lastActivityTick != 0 && (now - r.lastActivityTick < 360);
                const float ledR = static_cast<float>(3.2 * dpi);
                const float ledX = pad + colLed * 0.5f;
                const float ledY = y + rowH * 0.5f;
                const auto ledCol = pulse ? pal.vuLow : (r.online ? (r.enabledInReaper ? pal.accent : pal.vuMid) : pal.textMuted);
                Gdiplus::SolidBrush ledBr(PalCol(ledCol));
                g.FillEllipse(&ledBr, ledX - ledR, ledY - ledR, ledR * 2, ledR * 2);

                const char* stTxt = !r.online ? "离线" : (r.enabledInReaper ? "已启用" : "未启用");
                const auto stCol = !r.online ? pal.textMuted : (r.enabledInReaper ? pal.textPrimary : pal.vuMid);
                Gdiplus::SolidBrush stBr(PalCol(stCol));
                DrawTextUtf8(g, stTxt, smallFont, Gdiplus::RectF(pad + colLed, y, colState, rowH), stBr);

                Gdiplus::SolidBrush nameBr(PalCol(r.online ? pal.textPrimary : pal.textMuted));
                DrawTextUtf8(g, r.sysName, bodyFont,
                             Gdiplus::RectF(pad + colLed + colState, y, colName - 6, rowH), nameBr);

                const float aliasX = pad + colLed + colState + colName;
                const std::string aliasShow = r.customAlias.empty() ? "—" : r.customAlias;
                Gdiplus::SolidBrush alBr(PalCol(r.customAlias.empty() ? pal.textMuted : pal.textSecondary));
                DrawTextUtf8(g, aliasShow, bodyFont, Gdiplus::RectF(aliasX, y, colAlias - 6, rowH), alBr);
                PushHit(aliasX, y, colAlias - 4, rowH,
                        isInput ? HitKind::InputRowAlias : HitKind::OutputRowAlias, static_cast<int>(i));

                const float rightX = aliasX + colAlias;
                if (isInput) {
                    Gdiplus::SolidBrush evBr(PalCol(pulse ? pal.vuLow : pal.textSecondary));
                    DrawTextUtf8(g, r.lastEventSummary.empty() ? "—" : r.lastEventSummary, smallFont,
                                 Gdiplus::RectF(rightX, y, colRight - 6, rowH), evBr, Gdiplus::StringAlignmentFar);
                } else if (r.online) {
                    const float tbW = static_cast<float>(46 * dpi);
                    const float tbH = static_cast<float>(16 * dpi);
                    const float tbX = pad + tableW - tbW - 4;
                    const float tbY = y + (rowH - tbH) * 0.5f;
                    Gdiplus::SolidBrush tbBg(PalCol(pal.btnBg));
                    g.FillRectangle(&tbBg, tbX, tbY, tbW, tbH);
                    g.DrawRectangle(&divPen, tbX, tbY, tbW, tbH);
                    Gdiplus::SolidBrush tbTxt(PalCol(pal.textPrimary));
                    DrawTextUtf8(g, "测试", smallFont, Gdiplus::RectF(tbX, tbY, tbW, tbH), tbTxt,
                                 Gdiplus::StringAlignmentCenter, Gdiplus::StringAlignmentCenter);
                    PushHit(tbX, tbY, tbW, tbH, HitKind::OutputRowTestNote, static_cast<int>(i));
                }

                y += rowH;
            }
            y += static_cast<float>(14.0 * dpi);
        };

        drawSection("MIDI 输入端口", g_mm.inputs, true);
        drawSection("MIDI 输出端口", g_mm.outputs, false);

        const float totalH = (y + static_cast<float>(g_mm.scrollY)) - body.Y + pad;
        g_mm.maxScrollY = (std::max)(0, static_cast<int>(std::ceil(totalH - body.Height)));
        g_mm.scrollY = std::clamp(g_mm.scrollY, 0, g_mm.maxScrollY);

        // 右侧原生可拖拽纵向滚动条
        if (g_mm.maxScrollY > 0) {
            const float sbW = static_cast<float>(10.0 * dpi);
            const float sbX = body.X + body.Width - sbW;
            const float trackY = body.Y + 2.0f;
            const float trackH = (std::max)(40.0f, body.Height - 4.0f);

            Gdiplus::SolidBrush trBr(PalCol(pal.wellBg));
            g.FillRectangle(&trBr, sbX, body.Y, sbW, body.Height);
            g.DrawLine(&gridPen, sbX, body.Y, sbX, body.Y + body.Height);

            const float ratio = body.Height / (std::max)(body.Height + 1.0f, totalH);
            const float thumbH = (std::max)(static_cast<float>(28.0 * dpi), trackH * ratio);
            const float usableH = (std::max)(1.0f, trackH - thumbH);
            const float thumbY = trackY + (static_cast<float>(g_mm.scrollY) / static_cast<float>(g_mm.maxScrollY)) * usableH;

            Gdiplus::SolidBrush thBr(PalCol(g_mm.draggingScroll ? pal.borderFocus : pal.btnActiveBg));
            FillRoundRect(g, sbX + 1.5f, thumbY, sbW - 3.0f, thumbH, static_cast<float>(2.0 * dpi), thBr);
            Gdiplus::Pen thEd(PalCol(g_mm.draggingScroll ? pal.accent : pal.border), 1.0f);
            DrawRoundRect(g, sbX + 1.5f, thumbY, sbW - 3.0f, thumbH, static_cast<float>(2.0 * dpi), thEd);

            PushHit(sbX, trackY, sbW, trackH, HitKind::ScrollBarVTrack, -1,
                    static_cast<int>(std::lround(trackH)), static_cast<int>(std::lround(thumbH)), static_cast<int>(std::lround(trackY)));
            PushHit(sbX, thumbY, sbW, thumbH, HitKind::ScrollBarVThumb, -1,
                    static_cast<int>(std::lround(trackH)), static_cast<int>(std::lround(thumbH)), static_cast<int>(std::lround(trackY)));
        }

        g.ResetClip();
    }

    BitBlt(hdc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
    SelectObject(memDc, oldBmp);
    DeleteObject(memBmp);
    DeleteDC(memDc);
    EndPaint(hwnd, &ps);
}

void StopActivityTimer() {
    ReaperBridge::RemoveTimerCallback(g_mm.activityTimer);
    g_mm.activityTimer = 0;
}

void CloseMidiPanel() {
    StopActivityTimer();
    HWND h = g_mm.panelHwnd;
    if (!h) return;
    g_mm.panelHwnd = nullptr;
    const bool wasDocked = g_mm.docked;
    g_mm.docked = false;
    g_mm.draggingScroll = false;
    StateStore::SetBool("midi_mgr_open", false, true);
    if (IsWindow(h)) {
        if (wasDocked && DockWindowRemove) {
            DockWindowRemove(h);
        }
        DestroyWindow(h);
        if (wasDocked && DockWindowRefresh) {
            DockWindowRefresh();
        }
    }
}

LRESULT CALLBACK PanelWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            PaintManagerPanel(hwnd);
            return 0;
        case WM_SIZE:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            g_mm.scrollY = std::clamp(g_mm.scrollY - (delta > 0 ? 44 : -44), 0, g_mm.maxScrollY);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const int mx = static_cast<int>(static_cast<short>(LOWORD(lParam)));
            const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
            for (auto it = g_mm.hits.rbegin(); it != g_mm.hits.rend(); ++it) {
                if (mx < it->rc.left || mx > it->rc.right || my < it->rc.top || my > it->rc.bottom) continue;
                switch (it->kind) {
                    case HitKind::ToggleAutoHotplug:
                        g_mm.autoHotplug = !g_mm.autoHotplug;
                        StateStore::SetBool("midi_mgr_auto_hotplug", g_mm.autoHotplug, true);
                        StateStore::NotifyListeners();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case HitKind::ToggleDeferWhilePlay:
                        g_mm.deferWhilePlaying = !g_mm.deferWhilePlaying;
                        StateStore::SetBool("midi_mgr_defer_play", g_mm.deferWhilePlaying, true);
                        StateStore::NotifyListeners();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    case HitKind::BtnResetAllMidi:
                        ExecuteSafeMidiReinit("已手动重置 MIDI");
                        return 0;
                    case HitKind::BtnOpenReaperPrefs:
                        if (Main_OnCommandEx) Main_OnCommandEx(40016, 0, nullptr); // Options: Preferences
                        return 0;
                    case HitKind::InputRowAlias:
                    case HitKind::OutputRowAlias: {
                        const bool isIn = (it->kind == HitKind::InputRowAlias);
                        auto& list = isIn ? g_mm.inputs : g_mm.outputs;
                        if (it->idx >= 0 && it->idx < static_cast<int>(list.size()) && GetUserInputs) {
                            auto& row = list[it->idx];
                            char buf[128]{};
                            std::snprintf(buf, sizeof(buf), "%s", row.customAlias.c_str());
                            if (GetUserInputs("端口自定义别名", 1, "别名（留空清除）", buf, sizeof(buf))) {
                                row.customAlias = buf;
                                const std::string key = std::string(isIn ? "midi_in_alias." : "midi_out_alias.") + SanitizeKey(row.sysName);
                                if (row.customAlias.empty()) StateStore::RemoveKey(key, true);
                                else StateStore::SetString(key, row.customAlias, true);
                                InvalidateRect(hwnd, nullptr, FALSE);
                            }
                        }
                        return 0;
                    }
                    case HitKind::ScrollBarVTrack:
                    case HitKind::ScrollBarVThumb: {
                        g_mm.draggingScroll = true;
                        g_mm.dragStartY = my;
                        g_mm.dragTrackH = it->auxA;
                        g_mm.dragThumbH = it->auxB;
                        const double usableH = (std::max)(1.0, static_cast<double>(it->auxA - it->auxB));
                        if (it->kind == HitKind::ScrollBarVTrack && g_mm.maxScrollY > 0) {
                            const double targetTop = static_cast<double>(my - it->auxC) - static_cast<double>(it->auxB) * 0.5;
                            const double ratio = std::clamp(targetTop / usableH, 0.0, 1.0);
                            g_mm.scrollY = static_cast<int>(std::lround(ratio * g_mm.maxScrollY));
                            g_mm.dragStartScrollY = static_cast<double>(g_mm.scrollY);
                            InvalidateRect(hwnd, nullptr, FALSE);
                        } else {
                            g_mm.dragStartScrollY = static_cast<double>(g_mm.scrollY);
                        }
                        SetCapture(hwnd);
                        return 0;
                    }
                    case HitKind::OutputRowTestNote:
                        SendTestChordToVirtualKeyboard();
                        g_mm.lastStatusBadge = "已发送 C4 测试音";
                        g_mm.lastStatusTick = GetTickCount64();
                        InvalidateRect(hwnd, nullptr, FALSE);
                        return 0;
                    default:
                        break;
                }
            }
            return 0;
        }
        case WM_MOUSEMOVE:
            if (g_mm.draggingScroll) {
                const int my = static_cast<int>(static_cast<short>(HIWORD(lParam)));
                const double usableH = (std::max)(1.0, static_cast<double>(g_mm.dragTrackH - g_mm.dragThumbH));
                const double dy = static_cast<double>(my - g_mm.dragStartY);
                const double next = g_mm.dragStartScrollY + (dy / usableH) * static_cast<double>(g_mm.maxScrollY);
                g_mm.scrollY = std::clamp(static_cast<int>(std::lround(next)), 0, g_mm.maxScrollY);
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            return 0;
        case WM_LBUTTONUP:
            if (g_mm.draggingScroll) {
                g_mm.draggingScroll = false;
                ReleaseCapture();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_COMMAND:
            if (LOWORD(wParam) == IDCANCEL) {
                CloseMidiPanel();
                return 0;
            }
            break;
        case WM_SYSCOMMAND:
            if ((wParam & 0xFFF0) == SC_CLOSE) {
                CloseMidiPanel();
                return 0;
            }
            break;
        case WM_CLOSE:
            CloseMidiPanel();
            return 0;
        case WM_DESTROY:
            if (g_mm.panelHwnd == hwnd) {
                StopActivityTimer();
                g_mm.panelHwnd = nullptr;
                g_mm.docked = false;
                g_mm.draggingScroll = false;
            }
            return 0;
        default:
            break;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void CheckHotplug() {
    g_mm.hotplugTask = 0;
    if (!g_modEnabled.load(std::memory_order_acquire) || !g_mm.autoHotplug) return;
    g_mm.pendingReinitAfterStop = false;
    if (BuildWinMmFingerprint() == g_mm.lastWinMmFingerprint) return;
    const auto transport = ProjectContext::Snapshot();
    if (g_mm.deferWhilePlaying && (transport.isPlaying || transport.isRecording)) {
        g_mm.pendingReinitAfterStop = true;
        g_mm.lastStatusBadge = "待停止后重载 MIDI";
        g_mm.lastStatusTick = GetTickCount64();
        if (g_mm.panelHwnd) InvalidateRect(g_mm.panelHwnd, nullptr, FALSE);
        return;
    }
    ExecuteSafeMidiReinit("热插拔已自动重连");
}

void CancelHotplug() {
    ReaperBridge::RemoveTimerCallback(g_mm.hotplugTask);
    g_mm.hotplugTask = 0;
    g_mm.pendingReinitAfterStop = false;
}

// 零轮询系统设备插拔消息窗口
LRESULT CALLBACK WatcherWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    if (msg == WM_DEVICECHANGE) {
        if (wParam == DBT_DEVICEARRIVAL || wParam == DBT_DEVICEREMOVECOMPLETE || wParam == DBT_DEVNODES_CHANGED) {
            if (g_modEnabled.load(std::memory_order_acquire) && g_mm.autoHotplug) {
                CancelHotplug();
                g_mm.hotplugTask = ReaperBridge::ScheduleUiTask(600, CheckHotplug);
            }
        }
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

void StartDeviceWatcher() {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = WatcherWndProc;
        wc.hInstance = ReaperBridge::SelfInstance();
        wc.lpszClassName = kWatcherClass;
        if (RegisterClassExW(&wc)) reg = true;
    }

    // 使用顶层不可见窗口（非 HWND_MESSAGE）以确保完整接收系统 WM_DEVICECHANGE 广播
    g_mm.watcherHwnd = CreateWindowExW(
        0, kWatcherClass, L"", WS_POPUP,
        0, 0, 0, 0, nullptr, nullptr, ReaperBridge::SelfInstance(), nullptr);
    if (g_mm.watcherHwnd) {
        DEV_BROADCAST_DEVICEINTERFACE_W filter{};
        filter.dbcc_size = sizeof(filter);
        filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
        filter.dbcc_classguid = kGuidUsbDevice;
        g_mm.devNotify = RegisterDeviceNotificationW(g_mm.watcherHwnd, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    g_mm.lastWinMmFingerprint = BuildWinMmFingerprint();
}

void StopDeviceWatcher() {
    if (g_mm.devNotify) {
        UnregisterDeviceNotification(g_mm.devNotify);
        g_mm.devNotify = nullptr;
    }
    if (g_mm.watcherHwnd && IsWindow(g_mm.watcherHwnd)) {
        DestroyWindow(g_mm.watcherHwnd);
    }
    g_mm.watcherHwnd = nullptr;
}

void OpenOrTogglePanel(bool forceShow = false) {
    static bool reg = false;
    if (!reg) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = PanelWndProc;
        wc.hInstance = ReaperBridge::SelfInstance();
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.lpszClassName = kPanelClass;
        if (RegisterClassExW(&wc)) reg = true;
    }

    if (!g_mm.panelHwnd || !IsWindow(g_mm.panelHwnd)) {
        const double dpi = GetDpiScale(ReaperBridge::MainHwnd());
        g_mm.panelHwnd = CreateWindowExW(
            0,
            kPanelClass,
            L"MIDI 设备管理",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            static_cast<int>(std::lround(760.0 * dpi)),
            static_cast<int>(std::lround(520.0 * dpi)),
            ReaperBridge::MainHwnd(),
            nullptr,
            ReaperBridge::SelfInstance(),
            nullptr);
        if (!g_mm.panelHwnd) return;
        g_mm.activityTimer = ReaperBridge::AddTimerCallback([] {
            const HWND panel = g_mm.panelHwnd;
            if (g_modEnabled.load(std::memory_order_acquire) && panel && IsWindowVisible(panel) && !IsIconic(panel)) {
                PollLiveMidiActivity();
            }
        });
        ApplyDarkChrome(g_mm.panelHwnd);
        if (DockWindowAddEx) {
            DockWindowAddEx(g_mm.panelHwnd, "MIDI 设备管理", kDockIdent, true);
            g_mm.docked = true;
        }
        RefreshDeviceLists();
        ShowWindow(g_mm.panelHwnd, SW_SHOW);
        if (DockWindowActivate) DockWindowActivate(g_mm.panelHwnd);
        StateStore::SetBool("midi_mgr_open", true, true);
        InvalidateRect(g_mm.panelHwnd, nullptr, FALSE);
        return;
    }

    const bool visible = IsWindowVisible(g_mm.panelHwnd) != FALSE;
    if (visible && !forceShow) {
        CloseMidiPanel();
    } else {
        RefreshDeviceLists();
        ShowWindow(g_mm.panelHwnd, SW_SHOW);
        if (DockWindowActivate) DockWindowActivate(g_mm.panelHwnd);
        else SetForegroundWindow(g_mm.panelHwnd);
        StateStore::SetBool("midi_mgr_open", true, true);
        InvalidateRect(g_mm.panelHwnd, nullptr, FALSE);
    }
}

class MidiDeviceManagerMod final : public IMod {
public:
    const char* Id() const noexcept override { return "midi-device-manager"; }
    const char* DisplayName() const noexcept override { return "MIDI 设备管理与热插拔"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 38; }

    ModActivationResult Activate(const ModContext& /*ctx*/) override {
        ModActivationResult res{};
        int actions = 0;

        StartDeviceWatcher();
        RefreshDeviceLists();

        if (CommandRegistry::Register(
                Domain(),
                "RMF_MIDI_MGR_TOGGLE",
                "RMF：打开/关闭 MIDI 设备管理器",
                []() { OpenOrTogglePanel(false); },
                "🎹  MIDI 设备管理器",
                "🎹  MIDI 设备",
                0,
                []() -> int {
                    return (g_mm.panelHwnd && IsWindow(g_mm.panelHwnd) && IsWindowVisible(g_mm.panelHwnd)) ? 1 : 0;
                }) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_MIDI_MGR_REINIT",
                "RMF：立即重载全部 MIDI 设备",
                []() { ExecuteSafeMidiReinit("已手动重载 MIDI"); },
                "🔄  立即重载 MIDI 设备",
                "🎹  MIDI 设备",
                0) > 0) {
            ++actions;
        }

        if (CommandRegistry::Register(
                Domain(),
                "RMF_MIDI_MGR_HOTPLUG_TOGGLE",
                "RMF：开关 USB MIDI 热插拔自动重连",
                []() {
                    const bool next = !StateStore::GetBool("midi_mgr_auto_hotplug", true);
                    StateStore::SetBool("midi_mgr_auto_hotplug", next, true);
                    StateStore::NotifyListeners();
                },
                "⚡  热插拔自动重连",
                "🎹  MIDI 设备",
                0,
                []() -> int { return g_mm.autoHotplug ? 1 : 0; }) > 0) {
            ++actions;
        }

        // 停播事件只负责唤醒，真正执行前再次核对硬件及走带状态。
        evTransport_ = EventBus::Subscribe("project.transport_changed", [](const EventPayload& ev) {
            if (g_mm.pendingReinitAfterStop && !g_mm.hotplugTask && (ev.GetInt("play_state") & 5) == 0) {
                g_mm.hotplugTask = ReaperBridge::ScheduleUiTask(1, CheckHotplug);
            }
        });

        SettingsUi::RegisterSection(SettingsSection{
            Id(),
            "MIDI 设备管理与热插拔",
            "",
            []() { OpenOrTogglePanel(true); },
            "打开管理器",
        });

        if (StateStore::GetBool("midi_mgr_open", false)) {
            ReaperBridge::PostUiTask([]() { OpenOrTogglePanel(true); });
        }

        res.status = ModHealthStatus::Active;
        res.installedHooks = 0;
        res.registeredActions = actions;
        res.detail = "WM_DEVICECHANGE zero-polling MIDI hotplug + live port manager active";
        return res;
    }

    void OnStateChanged(const StateSnapshot& state) override {
        const bool next = IsEnabledInState(state);
        const bool prev = g_modEnabled.exchange(next, std::memory_order_acq_rel);
        g_mm.autoHotplug = state.GetBool("midi_mgr_auto_hotplug", true);
        g_mm.deferWhilePlaying = state.GetBool("midi_mgr_defer_play", true);
        if (!next || !g_mm.autoHotplug) {
            CancelHotplug();
        } else if (g_mm.pendingReinitAfterStop && !g_mm.deferWhilePlaying && !g_mm.hotplugTask) {
            g_mm.hotplugTask = ReaperBridge::ScheduleUiTask(1, CheckHotplug);
        }
        if (prev != next && !next) {
            CloseMidiPanel();
        }
    }

    void Shutdown(bool /*isProcessTerminating*/) override {
        if (evTransport_) { EventBus::Unsubscribe(evTransport_); evTransport_ = 0; }
        CancelHotplug();
        StopActivityTimer();
        StopDeviceWatcher();
        if (g_mm.panelHwnd && IsWindow(g_mm.panelHwnd)) {
            if (g_mm.docked && DockWindowRemove) {
                DockWindowRemove(g_mm.panelHwnd);
            }
            DestroyWindow(g_mm.panelHwnd);
        }
        g_mm.panelHwnd = nullptr;
        g_mm.docked = false;
        g_gdip.Shutdown();
    }

private:
    EventBus::Token evTransport_ = 0;
};

} // namespace
} // namespace rmf::mods

RMF_REGISTER_MOD(rmf::mods::MidiDeviceManagerMod)
