#include "rmf/mod_api.h"
#include "rmf/music_theory.h"
#include <map>
#include "rmf/native_midi_lane_registry.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace rmf::mods {
namespace {
using namespace NativeMidiLaneRegistry;
bool enabled = true;
// REAPER Windows x64 LICE_pixel 内存布局为 0xAARRGGBB
constexpr uint32_t LiceRgb(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) noexcept {
    return (static_cast<uint32_t>(a) << 24) |
           (static_cast<uint32_t>(r) << 16) |
           (static_cast<uint32_t>(g) << 8) |
           static_cast<uint32_t>(b);
}
void* g_badgeFont = nullptr;
int g_badgeFontPx = 0;
void* EnsureBadgeFont(int desiredPx) noexcept {
    if (!g_lice.TextReady()) return nullptr;
    desiredPx = std::clamp(desiredPx, 10, 22);
    if (g_badgeFont && g_badgeFontPx == desiredPx) return g_badgeFont;
    if (!g_badgeFont) {
        g_badgeFont = g_lice.createFont();
        if (!g_badgeFont) return nullptr;
    }
    LOGFONTA lf = {};
    lf.lfHeight = -desiredPx;
    lf.lfWeight = FW_NORMAL;
    lf.lfCharSet = DEFAULT_CHARSET;
    lf.lfQuality = CLEARTYPE_QUALITY;
    strcpy_s(lf.lfFaceName, sizeof(lf.lfFaceName), "Microsoft YaHei UI");
    if (HFONT hf = CreateFontIndirectA(&lf)) {
        g_lice.setFromHFont(g_badgeFont, hf, 512); // LICE_FONT_FLAG_OWNS_HFONT
        g_badgeFontPx = desiredPx;
    }
    return g_badgeFont;
}

void ReleaseBadgeFont() noexcept {
    if (g_badgeFont && g_lice.destroyFont) {
        g_lice.destroyFont(g_badgeFont);
    }
    g_badgeFont = nullptr;
    g_badgeFontPx = 0;
}

void DrawLiceRectOutline(void* bmp, int x, int y, int w, int h, uint32_t color, float alpha = 1.0f) noexcept {
    if (w <= 0 || h <= 0) return;
    g_lice.lineInt(bmp, x, y, x + w - 1, y, color, alpha, 0, false);
    g_lice.lineInt(bmp, x + w - 1, y, x + w - 1, y + h - 1, color, alpha, 0, false);
    g_lice.lineInt(bmp, x + w - 1, y + h - 1, x, y + h - 1, color, alpha, 0, false);
    g_lice.lineInt(bmp, x, y + h - 1, x, y, color, alpha, 0, false);
}

bool showConductor = false;
std::vector<ProjectMarkerItem> conductor;

void CacheConductor() {
    if (!showConductor) return;
    std::map<double, std::string> labels;
    auto add = [&](double t) {
        int num = 0, den = 0;
        double tempo = 0;
        TimeMap_GetTimeSigAtTime(nullptr, t, &num, &den, &tempo);
        char text[80]{};
        snprintf(text, sizeof(text), "%.6g BPM  %d/%d", tempo, num, den);
        labels[t] = text;
    };
    add(0);
    const int count = CountTempoTimeSigMarkers(nullptr);
    for (int i = 0; i < count; ++i) {
        int measure, num, den;
        double t, beat, bpm;
        bool linear;
        if (GetTempoTimeSigMarker(nullptr, i, &t, &measure, &beat, &bpm, &num, &den, &linear)) add(t);
    }
    const auto markers = ProjectContext::SharedMarkers();
    for (const auto& m : *markers)
        if (!m.isRegion && m.name.starts_with("Key ")) labels[m.startSec] += "  " + m.name.substr(4);
    conductor.clear();
    for (auto& [t, label] : labels)
        conductor.push_back({false, t, t, 0, 0, label});
}

void DrawStrip(void* editor, void* liceBmp, int viewW, const std::vector<Lane>&) {
    if (!g_lice.Ready() || !g_lice.TextReady() || !liceBmp || viewW < 40) return;
    const int dpi = GetEditorDpiScale256(editor);
    const int rulerH = (dpi << 6) / 256;
    if (rulerH < 44) return;

    const int fontPx = std::clamp(11 * dpi / 256, 11, 14);
    void* font = EnsureBadgeFont(fontPx);
    if (!font) return;

    // 1. 在顶部暗色标尺最上方的空白区 (y = 2..20) 绘制共享 HarmonyContext 和弦轨时间线
    // （避免在绘制热路径重复遍历全工程轨道与 Item，并高亮当前活跃和弦）
    const auto chordTimeline = HarmonyContext::SharedChordTimeline();
    const HarmonySnapshot harmSnap = HarmonyContext::Snapshot();
    if (!chordTimeline->empty()) {
        const int bandY = 2;
        const int bandH = (std::max)(16, (rulerH - 26) / 2);
        for (const auto& c : *chordTimeline) {
            if (c.label.empty() || c.endSec - c.startSec <= 0.01) continue;
            const int x0 = static_cast<int>(std::round(EditorProjTimeToX(editor, c.startSec)));
            if (x0 > viewW) break;
            const int x1 = static_cast<int>(std::round(EditorProjTimeToX(editor, c.endSec)));
            if (x1 < 0) continue;
            const int cx0 = std::clamp(x0, 0, viewW - 1);
            const int cx1 = std::clamp(x1, 0, viewW - 1);
            const int cw = cx1 - cx0;
            if (cw < 6) continue;

            const bool isActive = harmSnap.hasActiveChord &&
                                  std::fabs(c.startSec - harmSnap.activeChordStartSec) < 0.02 &&
                                  std::fabs(c.endSec - harmSnap.activeChordEndSec) < 0.02;
            const uint32_t fillCol = isActive ? LiceRgb(64, 122, 192) : LiceRgb(46, 82, 128);
            const uint32_t borderCol = isActive ? LiceRgb(164, 212, 255) : LiceRgb(96, 152, 224);

            g_lice.fillRect(liceBmp, cx0 + 1, bandY, (std::max)(2, cw - 2), bandH, fillCol, isActive ? 0.96f : 0.88f, 0);
            DrawLiceRectOutline(liceBmp, cx0 + 1, bandY, (std::max)(2, cw - 2), bandH, borderCol, 0.95f);
            if (cw >= 18) {
                RECT tr{cx0 + 5, bandY, cx1 - 3, bandY + bandH};
                g_lice.setTextColor(font, LiceRgb(248, 251, 255));
                g_lice.drawText(font, liceBmp, c.label.c_str(), -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
            }
        }
    }

    // 2. 在标尺第二行 (y = 21..37) 绘制共享 ProjectContext 缓存的全局工程标记与区域名称
    const auto sharedMarkers = ProjectContext::SharedMarkers();
    const auto& markers = showConductor ? conductor : *sharedMarkers;
    if (!markers.empty()) {
        const int bandY = 2 + (std::max)(16, (rulerH - 26) / 2) + 1;
        const int bandH = (std::max)(14, rulerH - 24 - bandY);
        if (bandH >= 12) {
            for (const auto& m : markers) {
                const int x0 = static_cast<int>(std::round(EditorProjTimeToX(editor, m.startSec)));
                if (m.isRegion) {
                    const int x1 = static_cast<int>(std::round(EditorProjTimeToX(editor, m.endSec)));
                    if (x1 < 0 || x0 > viewW) continue;
                    const int cx0 = std::clamp(x0, 0, viewW - 1);
                    const int cx1 = std::clamp(x1, 0, viewW - 1);
                    if (cx1 - cx0 >= 6) {
                        g_lice.fillRect(liceBmp, cx0 + 1, bandY, cx1 - cx0 - 2, bandH, LiceRgb(48, 108, 86), 0.80f, 0);
                        char label[128] = {};
                        _snprintf_s(label, sizeof(label), _TRUNCATE, "%d:%s", m.number, m.name.c_str());
                        RECT tr{cx0 + 4, bandY, cx1 - 2, bandY + bandH};
                        g_lice.setTextColor(font, LiceRgb(230, 246, 238));
                        g_lice.drawText(font, liceBmp, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                    }
                } else {
                    if (x0 < -4 || x0 > viewW + 4) continue;
                    g_lice.lineInt(liceBmp, x0, bandY, x0, rulerH - 1, LiceRgb(235, 162, 54), 0.9f, 0, false);
                    char label[128] = {};
                    if (showConductor) snprintf(label, sizeof(label), "%s", m.name.c_str());
                    else snprintf(label, sizeof(label), "M%d %s", m.number, m.name.c_str());
                    RECT tr{x0 + 3, bandY, (std::min)(viewW - 2, x0 + (showConductor ? 220 : 120)), bandY + bandH};
                    g_lice.setTextColor(font, LiceRgb(245, 206, 134));
                    g_lice.drawText(font, liceBmp, label, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS | DT_NOPREFIX);
                }
            }
        }
    }
}

void Refresh() {
    if (auto view = MidiEditorContext::Snapshot().midiViewHwnd) InvalidateRect(view, nullptr, FALSE);
}

class GlobalTracks : public IMod {
    std::vector<EventBus::Token> tokens;
public:
    const char* Id() const noexcept override { return "global-tracks"; }
    const char* DisplayName() const noexcept override { return "全局轨道"; }
    ModDomain Domain() const noexcept override { return ModDomain::Workflow; }
    int Priority() const noexcept override { return 27; }
    ModActivationResult Activate(const ModContext&) override {
        Register({&enabled, DrawStrip});
        showConductor = StateStore::GetBool("global_conductor", false);
        tokens.push_back(EventBus::Subscribe("project.state_changed", [](const EventPayload&) {
            if (enabled) { CacheConductor(); Refresh(); }
        }));
        int count = 0;
        if (CommandRegistry::Register(Domain(), "RMF_GLOBAL_CONDUCTOR", "RMF: 切换速度、拍号与调性", [] {
            if (!enabled) return;
            showConductor = !showConductor;
            CacheConductor();
            StateStore::SetBool("global_conductor", showConductor);
            Refresh();
        }, "⏱️  显示速度、拍号与调性", "🌐  全局轨道", 0, [] { return int(showConductor); })) ++count;
        if (CommandRegistry::Register(Domain(), "RMF_GLOBAL_KEY", "RMF: 插入当前调性标记", [] {
            if (!enabled) return;
            auto h = HarmonyContext::Snapshot();
            auto sc = theory::FindScaleById(h.scaleId);
            auto name = std::string("Key ") + theory::PitchClassName(h.keyRoot) + " " + (sc ? sc->nameZh : h.scaleId);
            ScopedUndoBlock undo("RMF：插入调性标记");
            AddProjectMarker2(nullptr, false, GetCursorPositionEx(nullptr), 0, name.c_str(), -1, 0);
            UpdateTimeline();
        }, "🚩  插入当前调性标记", "🌐  全局轨道")) ++count;
        for (auto event : {"harmony.timeline_changed", "harmony.chord_changed"})
            tokens.push_back(EventBus::Subscribe(event, [](const EventPayload&) { if (enabled) Refresh(); }));
        SettingsUi::RegisterSection({Id(), DisplayName(), "", {}, ""});
        return {ModHealthStatus::Active, 0, count, "Shared MIDI ruler"};
    }
    void OnStateChanged(const StateSnapshot& s) override {
        enabled = IsEnabledInState(s);
        if (enabled) CacheConductor();
        Refresh();
    }
    void Shutdown(bool terminating) override {
        for (auto token : tokens) EventBus::Unsubscribe(token);
        if (!terminating) ReleaseBadgeFont();
    }
};
RMF_REGISTER_MOD(GlobalTracks)
}
}
