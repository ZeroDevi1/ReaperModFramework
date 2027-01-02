#pragma once

#include "reaper_bridge.h"

#include <algorithm>
#include <cstdint>
#include <windows.h>

namespace rmf::theme {

struct ColorRgb {
    uint8_t r = 0;
    uint8_t g = 0;
    uint8_t b = 0;

    constexpr uint32_t PackRgb() const noexcept {
        return (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8) |
               static_cast<uint32_t>(b);
    }

    constexpr uint32_t PackBgra(uint8_t a = 255) const noexcept {
        return (static_cast<uint32_t>(a) << 24) |
               (static_cast<uint32_t>(r) << 16) |
               (static_cast<uint32_t>(g) << 8) |
               static_cast<uint32_t>(b);
    }

    constexpr COLORREF ToColorRef() const noexcept {
        return RGB(r, g, b);
    }
};

inline ColorRgb FromRgb24(uint32_t rgb) noexcept {
    return {
        static_cast<uint8_t>((rgb >> 16) & 0xFF),
        static_cast<uint8_t>((rgb >> 8) & 0xFF),
        static_cast<uint8_t>(rgb & 0xFF),
    };
}

inline ColorRgb FromNativeReaperColor(int nativeColor, ColorRgb fallback) noexcept {
    if (nativeColor == 0) return fallback;
    const COLORREF cr = static_cast<COLORREF>(nativeColor & 0x00FFFFFF);
    return {GetRValue(cr), GetGValue(cr), GetBValue(cr)};
}

inline ColorRgb AdjustLuma(ColorRgb c, int delta) noexcept {
    return {
        static_cast<uint8_t>(std::clamp(static_cast<int>(c.r) + delta, 0, 255)),
        static_cast<uint8_t>(std::clamp(static_cast<int>(c.g) + delta, 0, 255)),
        static_cast<uint8_t>(std::clamp(static_cast<int>(c.b) + delta, 0, 255)),
    };
}

inline ColorRgb MixRgb(ColorRgb a, ColorRgb b, float t) noexcept {
    t = std::clamp(t, 0.0f, 1.0f);
    const float inv = 1.0f - t;
    return {
        static_cast<uint8_t>(std::clamp(a.r * inv + b.r * t, 0.0f, 255.0f)),
        static_cast<uint8_t>(std::clamp(a.g * inv + b.g * t, 0.0f, 255.0f)),
        static_cast<uint8_t>(std::clamp(a.b * inv + b.b * t, 0.0f, 255.0f)),
    };
}

inline int PerceivedLuma(ColorRgb c) noexcept {
    return (static_cast<int>(c.r) * 299 + static_cast<int>(c.g) * 587 + static_cast<int>(c.b) * 114) / 1000;
}

// Win32 UxTheme 也声明了 GetThemeColor，避免 SDK 同名全局函数指针冲突。
inline int ReadThemeColor(const char* iniKey) noexcept {
    using ReaperGetThemeColorFn = int (*)(const char*, int);
    static const auto fn = reinterpret_cast<ReaperGetThemeColorFn>(ReaperBridge::GetReaperFunc("GetThemeColor"));
    return fn && iniKey ? fn(iniKey, 0) : -1;
}

inline ColorRgb QueryThemeKey(const char* iniKey, ColorRgb fallback) noexcept {
    const int c = ReadThemeColor(iniKey);
    if (c == -1) return fallback;
    const COLORREF cr = static_cast<COLORREF>(c & 0x00FFFFFF);
    return {GetRValue(cr), GetGValue(cr), GetBValue(cr)};
}

// 动态同步 REAPER 当前主题色的原生中性调色板（每 500ms 轻量刷新，热路径零查询开销）
struct NativePalette {
    bool isDark = true;

    ColorRgb panelBg;      // 面板主背景（对齐 MCP / Docker 中性灰）
    ColorRgb toolbarBg;    // 顶栏/表头底色
    ColorRgb surfaceBg;    // 卡片/控件底色
    ColorRgb wellBg;       // 凹槽/画布/数值槽底色
    ColorRgb rowAltBg;     // 斑马纹交替行
    ColorRgb btnBg;        // 原生扁平按钮底色
    ColorRgb btnActiveBg;  // 按钮激活微高亮底色

    ColorRgb border;       // 1px 细腻主边框
    ColorRgb borderSubtle; // 内部网格/分隔线
    ColorRgb borderFocus;  // 选中/焦点描边

    ColorRgb textPrimary;  // 主文字
    ColorRgb textSecondary;// 次级/标签文字
    ColorRgb textMuted;    // 离线/旁通文字

    ColorRgb accent;       // 克制的主题强调色（对齐主题光标/选区色）
    ColorRgb playhead;     // 主题播放头色
    ColorRgb editCursor;   // 主题编辑光标色
    ColorRgb waveOuter;    // 波形主色
    ColorRgb waveInner;    // 波形 RMS 核色

    ColorRgb vuLow;        // VU 低电平（绿）
    ColorRgb vuMid;        // VU 中电平（黄/橙）
    ColorRgb vuHigh;       // VU 削波（红）

    ColorRgb muteRed;      // M 按钮沉稳红
    ColorRgb soloYellow;   // S 按钮沉稳黄
    ColorRgb recRed;       // R 按钮沉稳深红

    // MIDI 编辑器原生主题色（供演奏法通道 / 左侧检查器 / 标尺统一跟随宿主主题）
    ColorRgb midiBg;
    ColorRgb midiOuterBg;
    ColorRgb midiSelection;
    float midiSelectionAlpha = 0.14f;
    ColorRgb midiHeaderBg;
    ColorRgb midiGridMajor;
    ColorRgb midiGridMinor;
};

inline ULONGLONG lastPaletteRefresh = 0;

inline void InvalidatePalette() noexcept {
    lastPaletteRefresh = 0;
}

inline const NativePalette& CurrentPalette() noexcept {
    static NativePalette cached{};
    const ULONGLONG now = GetTickCount64();
    if (lastPaletteRefresh != 0 && (now - lastPaletteRefresh) < 500) {
        return cached;
    }
    lastPaletteRefresh = now;

    // 读取 REAPER 真实主题色（兜底为 Reapertips / Default 7.0 中性暗灰）
    const ColorRgb mainBg2 = QueryThemeKey("col_main_bg2", FromRgb24(0x2B2B2B));
    const ColorRgb arrangeBg = QueryThemeKey("col_arrangebg", FromRgb24(0x232323));
    const ColorRgb editBk = QueryThemeKey("col_main_editbk", FromRgb24(0x1E1E1E));
    const ColorRgb mainText = QueryThemeKey("col_main_text2", FromRgb24(0xD4D4D4));
    const ColorRgb tlBg = QueryThemeKey("col_tl_bg", AdjustLuma(mainBg2, 5));
    const ColorRgb cursorCol = QueryThemeKey("col_cursor", FromRgb24(0x52A8E8));
    const ColorRgb playCol = QueryThemeKey("playcursor_color", FromRgb24(0xE8A838));

    const bool dark = PerceivedLuma(mainBg2) < 128;
    cached.isDark = dark;

    if (dark) {
        // 统一中性灰阶，彻底消除泛蓝网页感
        cached.panelBg = mainBg2;
        cached.toolbarBg = MixRgb(tlBg, AdjustLuma(mainBg2, 6), 0.5f);
        cached.surfaceBg = AdjustLuma(mainBg2, 7);
        cached.wellBg = MixRgb(arrangeBg, editBk, 0.5f);
        cached.rowAltBg = AdjustLuma(mainBg2, 4);
        cached.btnBg = AdjustLuma(mainBg2, 14);
        cached.btnActiveBg = AdjustLuma(mainBg2, 24);

        cached.border = AdjustLuma(mainBg2, 26);
        cached.borderSubtle = AdjustLuma(mainBg2, 13);
        cached.borderFocus = MixRgb(cursorCol, FromRgb24(0xB8C0CC), 0.30f);

        cached.textPrimary = PerceivedLuma(mainText) > 150 ? mainText : FromRgb24(0xD4D6DA);
        cached.textSecondary = MixRgb(cached.textPrimary, cached.panelBg, 0.34f);
        cached.textMuted = MixRgb(cached.textPrimary, cached.panelBg, 0.58f);
    } else {
        cached.panelBg = mainBg2;
        cached.toolbarBg = AdjustLuma(mainBg2, -6);
        cached.surfaceBg = AdjustLuma(mainBg2, 8);
        cached.wellBg = editBk;
        cached.rowAltBg = AdjustLuma(mainBg2, -5);
        cached.btnBg = AdjustLuma(mainBg2, -10);
        cached.btnActiveBg = AdjustLuma(mainBg2, -20);

        cached.border = AdjustLuma(mainBg2, -32);
        cached.borderSubtle = AdjustLuma(mainBg2, -18);
        cached.borderFocus = cursorCol;

        cached.textPrimary = PerceivedLuma(mainText) < 100 ? mainText : FromRgb24(0x202226);
        cached.textSecondary = MixRgb(cached.textPrimary, cached.panelBg, 0.36f);
        cached.textMuted = MixRgb(cached.textPrimary, cached.panelBg, 0.58f);
    }

    cached.accent = cursorCol;
    cached.playhead = playCol;
    cached.editCursor = cursorCol;

    // 波形色：柔和中性浅灰蓝，与 Reapertips/Default7 编排视口融为一体
    const ColorRgb peakTheme = QueryThemeKey("col_peaksedges", FromRgb24(0x88A6BC));
    cached.waveOuter = dark ? MixRgb(peakTheme, FromRgb24(0x82A6BF), 0.45f) : MixRgb(peakTheme, FromRgb24(0x426680), 0.45f);
    cached.waveInner = dark ? AdjustLuma(cached.waveOuter, 38) : AdjustLuma(cached.waveOuter, -24);

    cached.vuLow = QueryThemeKey("col_vubot", FromRgb24(0x4AB86C));
    cached.vuMid = QueryThemeKey("col_vumid", FromRgb24(0xD8A838));
    cached.vuHigh = QueryThemeKey("col_vuclip", FromRgb24(0xD84848));

    cached.muteRed = FromRgb24(0xB83C3C);
    cached.soloYellow = FromRgb24(0xC2952C);
    cached.recRed = FromRgb24(0xAD3030);

    cached.midiBg = QueryThemeKey("midi_trackbg1", cached.wellBg);
    cached.midiOuterBg = QueryThemeKey("midi_trackbg_outer1", cached.midiBg);
    cached.midiSelection = QueryThemeKey("midi_selbg", cached.accent);
    const int selectionMode = ReadThemeColor("midi_selbg_drawmode");
    cached.midiSelectionAlpha = selectionMode >= 0x20000 && selectionMode <= 0x30000
        ? static_cast<float>((selectionMode - 0x20000) >> 8) / 256.0f : 0.14f;
    cached.midiHeaderBg = QueryThemeKey("midi_rulerbg", cached.toolbarBg);
    cached.midiGridMajor = QueryThemeKey("midi_grid2", cached.border);
    cached.midiGridMinor = QueryThemeKey("midi_grid3", cached.borderSubtle);

    return cached;
}

} // namespace rmf::theme
