"""基于用户现有的 Reapertips Theme.ReaperThemeZip 生成 Cubase / Studio One 风格浅色柔和钢琴卷帘变体。

特性：
1. 不覆盖原始 Reapertips Theme.ReaperThemeZip。
2. 100% 保留原版 Reapertips 的 TCP/MCP/图标/WALTER 布局与暗色工具栏/标尺外框。
3. 对齐 Cubase / Studio One 浅色钢琴卷帘视觉规范：
   - 整张卷帘统一柔和浅灰纸面（消除刺眼黑白断层与大黑力度栏）：
     * 活动 MIDI 片段内：柔和纸白 (#E6E6E6) / 浅银灰 (#D0D0D0)
     * 活动片段外围与底部力度栏：统一平静中浅灰 (#C4C4C4 / #BEBEBE)
   - 使用 REAPER 正确的网格键位（midi_grid2=小节线、midi_grid3=拍线、midi_grid1=细分线，196608=100%不透明）
   - 深炭黑编辑/播放指针 (#14181E) + 亮白/深黑琴键 + 清晰 C 八度分隔线
"""

from __future__ import annotations

import argparse
import os
from pathlib import Path
import zipfile


def rgb_to_colorref(hex_rgb: str) -> int:
    s = hex_rgb.strip().lstrip("#")
    if len(s) != 6:
        raise ValueError(f"非法 RGB 色值: {hex_rgb}")
    r = int(s[0:2], 16)
    g = int(s[2:4], 16)
    b = int(s[4:6], 16)
    return r | (g << 8) | (b << 16)


def drawmode_normal(alpha_0_to_1: float) -> int:
    # REAPER 混合模式编码：0x20000 | (alpha_0_to_256 << 8) | 0，其中 1.0 -> 256 -> 0x30000 (196608)
    a = max(0, min(256, int(round(alpha_0_to_1 * 256.0))))
    return 0x20000 + (a << 8)


# 对齐 Cubase 图3 & Studio One 浅色卷帘的整张柔和浅灰纸面配色
MIDI_OVERRIDES: dict[str, int] = {
    # 活动 MIDI 片段内部：不刺眼的柔和浅纸白 (#E6E6E6) vs 浅灰黑键行 (#D0D0D0)
    "midi_trackbg1": rgb_to_colorref("#E6E6E6"),
    "midi_trackbg2": rgb_to_colorref("#D0D0D0"),
    # 活动片段外围（同时覆盖底部力度/CC 栏底色）：与 Cubase 一致的平静中浅灰，消除黑白割裂感
    "midi_trackbg_outer1": rgb_to_colorref("#C4C4C4"),
    "midi_trackbg_outer2": rgb_to_colorref("#BEBEBE"),
    # 内联 MIDI 编辑器背景
    "midi_inline_trackbg1": rgb_to_colorref("#E4E4E4"),
    "midi_inline_trackbg2": rgb_to_colorref("#D0D0D0"),
    # REAPER 竖向网格线（注意：grid2=小节线，grid3=拍线，grid1=细分线！）
    "midi_grid2": rgb_to_colorref("#7A7E86"),
    "midi_griddm2": drawmode_normal(1.0),    # 196608: 小节线 100% 清晰实线
    "midi_grid3": rgb_to_colorref("#9FA3AB"),
    "midi_griddm3": drawmode_normal(0.80),   # 拍线清晰可见
    "midi_grid1": rgb_to_colorref("#B4B8C0"),
    "midi_griddm1": drawmode_normal(0.55),   # 细分网格线轻盈柔和
    # 横向音高行分隔线与 C 八度分隔线
    "midi_gridh": rgb_to_colorref("#B8BCC4"),
    "midi_gridhdm": drawmode_normal(0.68),
    "midi_gridhc": rgb_to_colorref("#868A92"),
    "midi_gridhcdm": drawmode_normal(1.0),   # C 八度横线清晰稳定
    # 左侧钢琴键与八度文字（暗色边框内的亮白/纯黑琴键，高对比度）
    "midi_pkey1": rgb_to_colorref("#ECEEEF"),
    "midi_pkey2": rgb_to_colorref("#1D2026"),
    "midi_pkey3": rgb_to_colorref("#8F95A0"),
    "midioct": rgb_to_colorref("#2E3440"),
    "midioct_inline": rgb_to_colorref("#3B4252"),
    # 选中音高行：柔和淡钢蓝
    "midi_selpitch1": rgb_to_colorref("#D4E3F4"),
    "midi_selpitch2": rgb_to_colorref("#C2D5EB"),
    # 顶部标尺与左下角 CC 按钮边栏保持 Reapertips 暗色框体（右侧 CC 网格底色由 RMF 原生 LICE 渲染同步为浅纸灰，对齐 Cubase 图3）
    "midi_rulerbg": rgb_to_colorref("#2B2E34"),
    "midi_rulerfg": rgb_to_colorref("#D8DEE8"),
    "midi_leftbg": rgb_to_colorref("#2B2E34"),
    "midi_ccbut": rgb_to_colorref("#D0D6E0"),
    "midi_ccbut_text": rgb_to_colorref("#D8DEE8"),
    "midi_ccbut_arrow": rgb_to_colorref("#D8DEE8"),
    # 时间选区与深炭黑编辑指针
    "midi_selbg": rgb_to_colorref("#3B82F6"),
    "midi_selbg_drawmode": drawmode_normal(0.14),
    "midi_editcurs": rgb_to_colorref("#14181E"),
    "midi_endpt": rgb_to_colorref("#6B7280"),
}


def patch_reaper_theme_text(text: str) -> tuple[str, int]:
    lines = text.splitlines()
    seen: set[str] = set()
    patched = 0
    out_lines: list[str] = []

    for line in lines:
        if "=" in line and not line.lstrip().startswith(";"):
            key = line.split("=", 1)[0].strip()
            if key in MIDI_OVERRIDES:
                out_lines.append(f"{key}={MIDI_OVERRIDES[key]}")
                seen.add(key)
                patched += 1
                continue
        out_lines.append(line)

    missing = [k for k in MIDI_OVERRIDES if k not in seen]
    if missing:
        for k in missing:
            out_lines.append(f"{k}={MIDI_OVERRIDES[k]}")
            patched += 1

    return "\r\n".join(out_lines) + "\r\n", patched


def build_optimized_theme(src_zip: Path, dst_zip: Path) -> int:
    if not src_zip.exists():
        raise FileNotFoundError(f"未找到源主题文件: {src_zip}")
    if src_zip.resolve() == dst_zip.resolve():
        raise ValueError("目标主题路径不能与源主题相同，以保护原主题。")

    dst_zip.parent.mkdir(parents=True, exist_ok=True)
    tmp_zip = dst_zip.with_suffix(".ReaperThemeZip.tmp")
    patched_keys = 0

    with zipfile.ZipFile(src_zip, "r") as zin, zipfile.ZipFile(tmp_zip, "w", compression=zipfile.ZIP_DEFLATED) as zout:
        for info in zin.infolist():
            data = zin.read(info.filename)
            if info.filename.lower().endswith(".reapertheme"):
                text = data.decode("utf-8", errors="replace")
                new_text, patched_keys = patch_reaper_theme_text(text)
                zout.writestr(info, new_text.encode("utf-8"))
            else:
                zout.writestr(info, data)

    tmp_zip.replace(dst_zip)
    return patched_keys


def main() -> int:
    default_dir = Path(os.path.expandvars(r"%APPDATA%\REAPER\ColorThemes"))
    parser = argparse.ArgumentParser(description="生成基于 Reapertips 的 Cubase/Studio One 风格浅色钢琴卷帘变体")
    parser.add_argument("--src", type=Path, default=default_dir / "Reapertips Theme.ReaperThemeZip")
    parser.add_argument("--dst", type=Path, default=default_dir / "Reapertips Theme – RMF Clarity.ReaperThemeZip")
    args = parser.parse_args()

    count = build_optimized_theme(args.src, args.dst)
    print(f"[ok] 已基于 {args.src.name} 生成浅色柔和钢琴卷帘变体: {args.dst}")
    print(f"     已更新 MIDI 主题配色键: {count} 项（原版主题未改动）")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
