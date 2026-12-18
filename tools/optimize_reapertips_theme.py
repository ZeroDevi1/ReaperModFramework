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
import struct
import zipfile
import zlib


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
    # 时间选区与高可见度编辑/播放指针（100% 实色不透明，消除原版 50% 半透明发虚问题）
    "midi_selbg": rgb_to_colorref("#3B82F6"),
    "midi_selbg_drawmode": drawmode_normal(0.14),
    "midi_editcurs": rgb_to_colorref("#14181E"),
    "midi_endpt": rgb_to_colorref("#6B7280"),
    "col_cursor": rgb_to_colorref("#42A8FF"),
    "col_cursor2": rgb_to_colorref("#42A8FF"),
    "playcursor_color": rgb_to_colorref("#FFA51F"),
    "playcursor_drawmode": drawmode_normal(1.0),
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


def _paeth(a: int, b: int, c: int) -> int:
    p = a + b - c
    pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
    if pa <= pb and pa <= pc:
        return a
    return b if pb <= pc else c


def _decode_rgb_png(data: bytes) -> tuple[int, int, list[bytearray]]:
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos = 8
    w = h = 0
    idat = bytearray()
    while pos < len(data):
        length = struct.unpack(">I", data[pos:pos + 4])[0]
        ctype = data[pos + 4:pos + 8]
        chunk = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if ctype == b"IHDR":
            w, h, bit_depth, color_type = struct.unpack(">IIBB", chunk[:10])
            if bit_depth != 8 or color_type != 2:
                raise ValueError(f"仅支持 8-bit RGB PNG (当前 {bit_depth}/{color_type})")
        elif ctype == b"IDAT":
            idat.extend(chunk)
        elif ctype == b"IEND":
            break
    raw = zlib.decompress(bytes(idat))
    stride = w * 3
    rows: list[bytearray] = []
    idx = 0
    prev = bytearray(stride)
    for _ in range(h):
        flt = raw[idx]
        idx += 1
        cur = bytearray(raw[idx:idx + stride])
        idx += stride
        if flt == 1:
            for x in range(3, stride):
                cur[x] = (cur[x] + cur[x - 3]) & 0xFF
        elif flt == 2:
            for x in range(stride):
                cur[x] = (cur[x] + prev[x]) & 0xFF
        elif flt == 3:
            for x in range(stride):
                a = cur[x - 3] if x >= 3 else 0
                cur[x] = (cur[x] + ((a + prev[x]) >> 1)) & 0xFF
        elif flt == 4:
            for x in range(stride):
                a = cur[x - 3] if x >= 3 else 0
                b = prev[x]
                c = prev[x - 3] if x >= 3 else 0
                cur[x] = (cur[x] + _paeth(a, b, c)) & 0xFF
        rows.append(cur)
        prev = cur
    return w, h, rows


def _encode_rgb_png(w: int, h: int, rows: list[bytearray]) -> bytes:
    def make_chunk(ctype: bytes, payload: bytes) -> bytes:
        crc = zlib.crc32(ctype + payload) & 0xFFFFFFFF
        return struct.pack(">I", len(payload)) + ctype + payload + struct.pack(">I", crc)

    raw = bytearray()
    for r in rows:
        raw.append(0)  # Filter None
        raw.extend(r)
    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)
    return (
        b"\x89PNG\r\n\x1a\n"
        + make_chunk(b"IHDR", ihdr)
        + make_chunk(b"IDAT", zlib.compress(bytes(raw), 9))
        + make_chunk(b"IEND", b"")
    )


def _lerp_rgb(c0: tuple[int, int, int], c1: tuple[int, int, int], t: float) -> tuple[int, int, int]:
    t = max(0.0, min(1.0, t))
    return (
        int(round(c0[0] + (c1[0] - c0[0]) * t)),
        int(round(c0[1] + (c1[1] - c0[1]) * t)),
        int(round(c0[2] + (c1[2] - c0[2]) * t)),
    )


def _cubase_velocity_rgb(vel: int) -> tuple[int, int, int]:
    # Cubase 风格自然平滑力度梯度：弱音清透钢蓝 -> 中弱青绿 -> 中强琥珀金 -> 强音暖橙 -> 极强亮红
    stops = [
        (0.00, (72, 130, 206)),   # 弱音：柔和钢蓝
        (0.28, (64, 162, 178)),   # 中弱：清爽青蓝
        (0.52, (98, 178, 128)),   # 中等：自然柔绿
        (0.74, (226, 158, 58)),   # 中强：暖琥珀橙
        (0.90, (228, 96, 54)),    # 强音：珊瑚橘红
        (1.00, (214, 54, 62)),    # 极强：饱和深红
    ]
    u = max(0.0, min(1.0, vel / 127.0))
    for i in range(len(stops) - 1):
        u0, c0 = stops[i]
        u1, c1 = stops[i + 1]
        if u <= u1:
            return _lerp_rgb(c0, c1, (u - u0) / max(1e-6, u1 - u0))
    return stops[-1][1]


def patch_velocity_colormap_png(data: bytes) -> bytes:
    w, h, rows = _decode_rgb_png(data)
    if w < 128 or h < 130:
        return data

    # 仅重写 x=0..127（力度映射列），完整保留 x=128..156 的通道/音高配色列
    half = h // 2  # 65px 未选中 + 65px 选中
    for x in range(128):
        base = _cubase_velocity_rgb(x)
        # 未选中（y = 0 .. half-1）：柔和立体渐变 + 清晰深色细边框（增强活动轨与只读淡化轨边界反差）
        border_un = tuple(max(0, int(c * 0.36)) for c in base)
        top_un = tuple(min(255, int(c * 1.12 + 8)) for c in base)
        bot_un = tuple(max(0, int(c * 0.84)) for c in base)
        for y in range(half):
            if y == 0 or y == half - 1:
                rgb = border_un
            else:
                t = (y - 1) / max(1, half - 3)
                rgb = _lerp_rgb(top_un, bot_un, t)
            off = x * 3
            rows[y][off] = rgb[0]
            rows[y][off + 1] = rgb[1]
            rows[y][off + 2] = rgb[2]

        # 选中（y = half .. h-1）：更亮饱和提亮 + 清晰深黑外框，一眼区分选中状态
        sel_base = tuple(min(255, int(c * 1.15 + 34)) for c in base)
        border_sel = (28, 34, 46)
        top_sel = tuple(min(255, int(c * 1.06 + 14)) for c in sel_base)
        bot_sel = tuple(max(0, int(c * 0.92)) for c in sel_base)
        for y in range(half, h):
            ly = y - half
            if ly == 0 or ly == (h - half - 1):
                rgb = border_sel
            else:
                t = (ly - 1) / max(1, (h - half) - 3)
                rgb = _lerp_rgb(top_sel, bot_sel, t)
            off = x * 3
            rows[y][off] = rgb[0]
            rows[y][off + 1] = rgb[1]
            rows[y][off + 2] = rgb[2]

    return _encode_rgb_png(w, h, rows)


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
            lower = info.filename.lower()
            if lower.endswith(".reapertheme"):
                text = data.decode("utf-8", errors="replace")
                new_text, patched_keys = patch_reaper_theme_text(text)
                zout.writestr(info, new_text.encode("utf-8"))
            elif lower.endswith("midi_note_colormap.png"):
                zout.writestr(info, patch_velocity_colormap_png(data))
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
