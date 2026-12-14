"""生成统一 Cubase 14 / Reapertips 风格的 90×30 三态扁平矢量 PNG 工具栏图标。

特性：
- 4x 超采样抗锯齿（360×120 -> LANCZOS 下采样至 REAPER 标准 90×30 三态精灵图）
- 三态：Normal（中性浅银灰 #B2B8C0） / Hover（高亮 #EEF2F7） / Active（Cubase 强调色 + 柔和暗底）
- 彻底替换割裂的 REAPER v3/v5 老旧彩色图标与模糊挤压文字按钮，让主界面与钢琴卷帘顶栏高度统一且一眼可辨。
"""

from __future__ import annotations

import math
import os
from pathlib import Path
from PIL import Image, ImageDraw, ImageFont

S = 4  # 4x supersampling factor (30x30 -> 120x120 per state)
CELL = 30 * S

COL_NORMAL = (178, 184, 192, 255)
COL_HOVER = (238, 242, 248, 255)
COL_ACTIVE_BLUE = (82, 172, 255, 255)
COL_ACTIVE_AMBER = (242, 174, 62, 255)
COL_ACTIVE_RED = (232, 96, 114, 255)
COL_ACTIVE_GREEN = (86, 198, 134, 255)


def _load_bold_font(size_px: int) -> ImageFont.FreeTypeFont | ImageFont.ImageFont:
    candidates = [
        r"C:\Windows\Fonts\segoeuib.ttf",
        r"C:\Windows\Fonts\arialbd.ttf",
        r"C:\Windows\Fonts\msyhbd.ttc",
    ]
    for path in candidates:
        if os.path.exists(path):
            try:
                return ImageFont.truetype(path, size_px)
            except OSError:
                pass
    return ImageFont.load_default()


def _make_sprite(draw_fn, active_col=COL_ACTIVE_BLUE) -> Image.Image:
    canvas = Image.new("RGBA", (CELL * 3, CELL), (0, 0, 0, 0))
    states = [
        (0, COL_NORMAL, False),
        (1, COL_HOVER, False),
        (2, active_col, True),
    ]
    for idx, fg, is_active in states:
        tile = Image.new("RGBA", (CELL, CELL), (0, 0, 0, 0))
        d = ImageDraw.Draw(tile)
        if is_active:
            pad = 2 * S
            d.rounded_rectangle(
                [pad, pad, CELL - pad - 1, CELL - pad - 1],
                radius=4 * S,
                fill=(44, 52, 64, 210),
                outline=(active_col[0], active_col[1], active_col[2], 140),
                width=S,
            )
        draw_fn(d, fg, is_active)
        canvas.paste(tile, (idx * CELL, 0))
    return canvas.resize((90, 30), Image.Resampling.LANCZOS)


def _p(x: float, y: float) -> tuple[float, float]:
    return (x * S, y * S)


def _draw_letter_badge(letter: str, sub_slash: bool = False):
    def fn(d: ImageDraw.ImageDraw, fg, _active):
        font = _load_bold_font(15 * S)
        bbox = d.textbbox((0, 0), letter, font=font)
        tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
        tx = (CELL - tw) / 2 - bbox[0]
        ty = (CELL - th) / 2 - bbox[1]
        d.text((tx, ty), letter, fill=fg, font=font)
        if sub_slash:
            d.rounded_rectangle([_p(5, 5), _p(25, 25)], radius=3 * S, outline=fg, width=int(1.6 * S))
            # 小角标提示「全部重置」
            d.line([_p(20, 6), _p(24, 10)], fill=fg, width=int(1.6 * S))
            d.line([_p(24, 6), _p(20, 10)], fill=fg, width=int(1.6 * S))
    return fn


def _draw_select(d: ImageDraw.ImageDraw, fg, _active):
    # Cubase 标志性对象选择箭头
    poly = [_p(9, 6), _p(9, 22), _p(13.5, 18), _p(16.5, 24), _p(19.2, 22.8), _p(16.2, 16.8), _p(21.5, 16.5)]
    d.polygon(poly, fill=fg)


def _draw_pencil(d: ImageDraw.ImageDraw, fg, _active):
    # 清晰斜向画笔（带笔尖与笔尾）
    body = [_p(8, 22), _p(11, 15.5), _p(19.5, 7), _p(23, 10.5), _p(14.5, 19)]
    d.polygon(body, outline=fg, fill=None, width=int(1.8 * S))
    d.polygon([_p(8, 22), _p(11, 15.5), _p(14.5, 19)], fill=fg)
    d.line([_p(17.2, 9.3), _p(20.7, 12.8)], fill=fg, width=int(1.8 * S))


def _draw_line_tool(d: ImageDraw.ImageDraw, fg, _active):
    # 2 点直线包络图标
    d.line([_p(7.5, 21.5), _p(22.5, 8.5)], fill=fg, width=int(2.1 * S))
    for cx, cy in ((7.5, 21.5), (22.5, 8.5)):
        d.ellipse([_p(cx - 2.6, cy - 2.6), _p(cx + 2.6, cy + 2.6)], fill=fg)


def _draw_parabola(d: ImageDraw.ImageDraw, fg, _active):
    # 2 点 Bezier 抛物线包络图标
    pts = []
    for i in range(25):
        u = i / 24.0
        x = 7.0 + 16.0 * u
        y = 22.0 - 14.0 * (u * u)
        pts.append(_p(x, y))
    d.line(pts, fill=fg, width=int(2.1 * S), joint="curve")
    for cx, cy in ((7.0, 22.0), (23.0, 8.0)):
        d.ellipse([_p(cx - 2.4, cy - 2.4), _p(cx + 2.4, cy + 2.4)], fill=fg)


def _draw_sine(d: ImageDraw.ImageDraw, fg, _active):
    # 平滑正弦波图标
    pts = []
    for i in range(33):
        u = i / 32.0
        x = 5.5 + 19.0 * u
        y = 15.0 - 6.8 * math.sin(u * 2.0 * math.pi)
        pts.append(_p(x, y))
    d.line(pts, fill=fg, width=int(2.1 * S), joint="curve")


def _draw_erase(d: ImageDraw.ImageDraw, fg, _active):
    # Cubase 扁平橡皮擦图标
    pts = [_p(13, 8), _p(23, 8), _p(18, 21), _p(8, 21)]
    d.polygon(pts, outline=fg, width=int(1.9 * S))
    d.polygon([_p(10.5, 14.5), _p(20.5, 14.5), _p(18, 21), _p(8, 21)], fill=fg)
    d.line([_p(6, 22.5), _p(24, 22.5)], fill=fg, width=int(1.6 * S))


def _draw_snap(d: ImageDraw.ImageDraw, fg, _active):
    # 极简 Cubase 磁铁吸附图标（对称 U 形 + 磁极）
    w = int(2.2 * S)
    d.arc([_p(8.5, 9), _p(21.5, 23)], start=0, end=180, fill=fg, width=w)
    d.line([_p(9.6, 8), _p(9.6, 16.2)], fill=fg, width=w)
    d.line([_p(20.4, 8), _p(20.4, 16.2)], fill=fg, width=w)
    d.rectangle([_p(8.2, 6.5), _p(11.1, 10.0)], fill=fg)
    d.rectangle([_p(18.9, 6.5), _p(21.8, 10.0)], fill=fg)


def _draw_metro(d: ImageDraw.ImageDraw, fg, _active):
    # 极简 Cubase 节拍器三角锥 + 摆针
    d.polygon([_p(15, 6), _p(22.5, 23.5), _p(7.5, 23.5)], outline=fg, width=int(1.9 * S))
    d.line([_p(15, 21.5), _p(21.5, 10.5)], fill=fg, width=int(2.0 * S))
    d.ellipse([_p(19.0, 11.2), _p(22.2, 14.4)], fill=fg)
    d.line([_p(11.0, 19.5), _p(19.0, 19.5)], fill=fg, width=int(1.5 * S))


def _draw_loop(d: ImageDraw.ImageDraw, fg, _active):
    # 极简 Cubase 循环播放双箭头
    w = int(2.0 * S)
    d.line([_p(7.5, 11.5), _p(20.5, 11.5)], fill=fg, width=w)
    d.line([_p(7.5, 11.5), _p(7.5, 16.0)], fill=fg, width=w)
    d.polygon([_p(23.2, 11.5), _p(18.5, 8.2), _p(18.5, 14.8)], fill=fg)
    d.line([_p(9.5, 18.5), _p(22.5, 18.5)], fill=fg, width=w)
    d.line([_p(22.5, 14.0), _p(22.5, 18.5)], fill=fg, width=w)
    d.polygon([_p(6.8, 18.5), _p(11.5, 15.2), _p(11.5, 21.8)], fill=fg)


def _draw_markers(d: ImageDraw.ImageDraw, fg, _active):
    # 极简标记旗帜 + 列表横线
    d.line([_p(8.5, 7), _p(8.5, 23)], fill=fg, width=int(1.9 * S))
    d.polygon([_p(8.5, 7.5), _p(18.5, 10.5), _p(8.5, 14.0)], fill=fg)
    d.line([_p(13, 18), _p(23, 18)], fill=fg, width=int(1.7 * S))
    d.line([_p(13, 22), _p(21, 22)], fill=fg, width=int(1.7 * S))


def _draw_chord(d: ImageDraw.ImageDraw, fg, _active):
    # 高辨识度和弦三音块 + 音符标识（取代模糊文字“♪和弦”）
    d.rounded_rectangle([_p(5.5, 6.5), _p(24.5, 23.5)], radius=3 * S, outline=fg, width=int(1.7 * S))
    # 三个阶梯状和弦构成音块（C-E-G 三和弦视觉）
    d.rounded_rectangle([_p(8.5, 18.0), _p(14.0, 20.6)], radius=1 * S, fill=fg)
    d.rounded_rectangle([_p(11.8, 13.7), _p(18.2, 16.3)], radius=1 * S, fill=fg)
    d.rounded_rectangle([_p(15.2, 9.4), _p(21.5, 12.0)], radius=1 * S, fill=fg)


def _draw_scale(d: ImageDraw.ImageDraw, fg, _active):
    # 高辨识度调式/音阶图标（醒目 ♯ 升号 + 五线阶梯）
    w = int(1.9 * S)
    # 竖线
    d.line([_p(12.2, 7.0), _p(10.8, 23.0)], fill=fg, width=w)
    d.line([_p(18.8, 6.5), _p(17.4, 22.5)], fill=fg, width=w)
    # 横线
    d.line([_p(7.5, 12.6), _p(22.5, 10.8)], fill=fg, width=w)
    d.line([_p(7.0, 18.8), _p(22.0, 17.0)], fill=fg, width=w)


def _draw_zone(side: str):
    # 1:1 复刻 Cubase 14 右上角窗口布局四区按钮（左区 / 下区 / 右区 / 总布局）
    def fn(d: ImageDraw.ImageDraw, fg, _active):
        d.rounded_rectangle([_p(6, 7), _p(24, 23)], radius=2 * S, outline=fg, width=int(1.7 * S))
        if side == "left":
            d.rectangle([_p(7.5, 8.5), _p(12.5, 21.5)], fill=fg)
        elif side == "bottom":
            d.rectangle([_p(7.5, 16.5), _p(22.5, 21.5)], fill=fg)
        elif side == "right":
            d.rectangle([_p(17.5, 8.5), _p(22.5, 21.5)], fill=fg)
        elif side == "all":
            d.rectangle([_p(7.5, 8.5), _p(11.5, 21.5)], fill=fg)
            d.rectangle([_p(12.8, 17.2), _p(22.5, 21.5)], fill=fg)
            d.rectangle([_p(18.5, 8.5), _p(22.5, 16.0)], fill=fg)
    return fn


def _draw_perf(d: ImageDraw.ImageDraw, fg, _active):
    # 极简 CPU 柱状监测图标
    d.rounded_rectangle([_p(6, 7), _p(24, 23)], radius=2 * S, outline=fg, width=int(1.6 * S))
    d.rectangle([_p(9, 16), _p(11.5, 21)], fill=fg)
    d.rectangle([_p(13.8, 12), _p(16.3, 21)], fill=fg)
    d.rectangle([_p(18.6, 10), _p(21.1, 21)], fill=fg)


def generate_all_icons(icon_dir: Path) -> list[str]:
    icon_dir.mkdir(parents=True, exist_ok=True)
    specs = {
        "rmf_tb_mute_all.png": (_draw_letter_badge("M", sub_slash=True), COL_ACTIVE_RED),
        "rmf_tb_solo_all.png": (_draw_letter_badge("S", sub_slash=True), COL_ACTIVE_AMBER),
        "rmf_tb_select.png": (_draw_select, COL_ACTIVE_BLUE),
        "rmf_tb_pencil.png": (_draw_pencil, COL_ACTIVE_BLUE),
        "rmf_tb_line.png": (_draw_line_tool, COL_ACTIVE_BLUE),
        "rmf_tb_parabola.png": (_draw_parabola, COL_ACTIVE_BLUE),
        "rmf_tb_sine.png": (_draw_sine, COL_ACTIVE_BLUE),
        "rmf_tb_erase.png": (_draw_erase, COL_ACTIVE_RED),
        "rmf_tb_snap.png": (_draw_snap, COL_ACTIVE_BLUE),
        "rmf_tb_metro.png": (_draw_metro, COL_ACTIVE_BLUE),
        "rmf_tb_loop.png": (_draw_loop, COL_ACTIVE_BLUE),
        "rmf_tb_markers.png": (_draw_markers, COL_ACTIVE_AMBER),
        "rmf_tb_chord.png": (_draw_chord, COL_ACTIVE_AMBER),
        "rmf_tb_scale.png": (_draw_scale, COL_ACTIVE_GREEN),
        "rmf_tb_zone_left.png": (_draw_zone("left"), COL_ACTIVE_BLUE),
        "rmf_tb_zone_bottom.png": (_draw_zone("bottom"), COL_ACTIVE_BLUE),
        "rmf_tb_zone_right.png": (_draw_zone("right"), COL_ACTIVE_BLUE),
        "rmf_tb_zone_docker.png": (_draw_zone("all"), COL_ACTIVE_BLUE),
        "rmf_tb_perf.png": (_draw_perf, COL_ACTIVE_GREEN),
    }
    written: list[str] = []
    for name, (fn, col) in specs.items():
        img = _make_sprite(fn, col)
        img.save(icon_dir / name, format="PNG")
        written.append(name)
    return written


def main() -> int:
    appdata = os.environ.get("APPDATA")
    if not appdata:
        raise RuntimeError("未检测到 APPDATA 环境变量")
    icon_dir = Path(appdata) / "REAPER" / "Data" / "toolbar_icons"
    written = generate_all_icons(icon_dir)
    print(f"[ok] 已生成 {len(written)} 套 Cubase 14 扁平三态工具栏图标至: {icon_dir}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
