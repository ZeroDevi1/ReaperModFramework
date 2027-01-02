"""从 Reapertips 生成 RMF Clarity 主题副本，保留原主题和 WALTER 布局。

钢琴卷帘使用浅灰音高行、灰黑琴键、紫色标尺和黑边平涂力度色。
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
    # 普通混合以 256 为单位，完全不透明为 0x30000。
    a = max(0, min(256, int(round(alpha_0_to_1 * 256.0))))
    return 0x20000 + (a << 8)


# 与 piano-roll-colors 的运行时配色一致。
MIDI_OVERRIDES: dict[str, int] = {
    "midi_trackbg1": rgb_to_colorref("#E6E6E6"),
    "midi_trackbg2": rgb_to_colorref("#CECECE"),
    "midi_trackbg_outer1": rgb_to_colorref("#D4D4D4"),
    "midi_trackbg_outer2": rgb_to_colorref("#BFBFBF"),
    "midi_selpitch1": rgb_to_colorref("#D8D8D8"),
    "midi_selpitch2": rgb_to_colorref("#C0C0C0"),
    "midi_selbg": rgb_to_colorref("#989898"),
    "midi_selbg_drawmode": drawmode_normal(0.08),
    # 小节、拍、细分线使用三个不透明灰阶，深浅音高行共用。
    "midi_grid2": rgb_to_colorref("#7D7D7D"),
    "midi_griddm2": drawmode_normal(1.0),
    "midi_grid3": rgb_to_colorref("#A3A3A3"),
    "midi_griddm3": drawmode_normal(1.0),
    "midi_grid1": rgb_to_colorref("#D0D0D0"),
    "midi_griddm1": drawmode_normal(1.0),
    "midioct": rgb_to_colorref("#AEAEAE"),
    "midi_gridh": rgb_to_colorref("#D0D0D0"),
    "midi_gridhdm": drawmode_normal(1.0),
    "midi_gridhc": rgb_to_colorref("#A3A3A3"),
    "midi_gridhcdm": drawmode_normal(1.0),
    "midi_pkey1": rgb_to_colorref("#A7A8A9"),
    "midi_pkey2": rgb_to_colorref("#121314"),
    "midi_pkey3": rgb_to_colorref("#FFFFFF"),
    "midi_noteon_flash": rgb_to_colorref("#E6E6E6"),
    "midi_rulerbg": rgb_to_colorref("#725BE5"),
    "midi_rulerfg": rgb_to_colorref("#F0EEFC"),
    "midi_leftbg": rgb_to_colorref("#242627"),
    "midi_ccbut": rgb_to_colorref("#D4D4D4"),
    "midi_ccbut_text": rgb_to_colorref("#BDBDBD"),
    "midi_ccbut_arrow": rgb_to_colorref("#D4D4D4"),
    "midi_editcurs": rgb_to_colorref("#14181E"),
    "midi_endpt": rgb_to_colorref("#58595A"),
    "midi_ofsn": rgb_to_colorref("#AB3E5B"),
    "midi_ofsnsel": rgb_to_colorref("#5138C1"),
    # 音符色图优先于后备色，文字由宿主按底色明暗选择。
    "midi_notebg": rgb_to_colorref("#AB3E5B"),
    "midi_notefg": rgb_to_colorref("#F3A9BB"),
    "midifont_col_light_unsel": rgb_to_colorref("#FFFFFF"),
    "midifont_col_dark_unsel": rgb_to_colorref("#303234"),
    "midifont_col_light": rgb_to_colorref("#FFFFFF"),
    "midifont_col_dark": rgb_to_colorref("#121314"),
    "midi_inline_trackbg1": rgb_to_colorref("#E4E4E4"),
    "midi_inline_trackbg2": rgb_to_colorref("#D0D0D0"),
    "midioct_inline": rgb_to_colorref("#3B4252"),
    "col_cursor": rgb_to_colorref("#42A8FF"),
    "col_cursor2": rgb_to_colorref("#42A8FF"),
    "playcursor_color": rgb_to_colorref("#FFA51F"),
    "playcursor_drawmode": drawmode_normal(1.0),
}


def patch_reaper_theme_text(text: str) -> tuple[str, int]:
    lines = text.splitlines()
    # 颜色键必须写在 [color theme] 内，文件末尾通常已经是 [REAPER]。
    header = next((i for i, line in enumerate(lines)
                   if line.lstrip("\ufeff").strip().lower() == "[color theme]"), None)
    if header is None:
        raise ValueError("主题缺少 [color theme] 段")
    missing = MIDI_OVERRIDES.copy()
    end = header + 1
    while end < len(lines) and not lines[end].lstrip().startswith("["):
        key = lines[end].partition("=")[0].strip()
        if key in MIDI_OVERRIDES:
            lines[end] = f"{key}={MIDI_OVERRIDES[key]}"
            missing.pop(key, None)
        end += 1
    lines[end:end] = [f"{key}={value}" for key, value in missing.items()]
    return "\r\n".join(lines) + "\r\n", len(MIDI_OVERRIDES)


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
    # 依据力度柱高度与填色取样，弱音延伸到蓝紫色。
    stops = [
        (0, (55, 119, 207)),
        (49, (108, 93, 154)),
        (89, (171, 62, 91)),
        (103, (194, 51, 68)),
        (124, (228, 34, 34)),
        (127, (233, 31, 29)),
    ]
    for (v0, c0), (v1, c1) in zip(stops, stops[1:]):
        if vel <= v1:
            return _lerp_rgb(c0, c1, (vel - v0) / (v1 - v0))
    return stops[-1][1]


def patch_velocity_colormap_png(data: bytes) -> bytes:
    w, h, rows = _decode_rgb_png(data)
    if (w, h) != (157, 130):
        return data

    # 前 12 列是音高，后 17 列是静音及通道。每个状态有 64 行填色和 1 行边框。
    for velocity in range(128):
        off = (12 + velocity) * 3
        base = _cubase_velocity_rgb(velocity)
        selected = _lerp_rgb(base, (255, 255, 255), 0.50)
        for start, color in ((0, base), (65, selected)):
            fill = bytes(color)
            for y in range(start, start + 64):
                rows[y][off:off + 3] = fill
            rows[start + 64][off:off + 3] = b"\x00\x00\x00"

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
            # 仅让主题副本回退到原生琴键绘制，避免贴图盖住 midi_pkey 配色。
            if Path(lower).name in {
                "piano_white_key.png", "piano_black_key.png",
                "piano_white_key_sel.png", "piano_black_key_sel.png",
            }:
                continue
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
