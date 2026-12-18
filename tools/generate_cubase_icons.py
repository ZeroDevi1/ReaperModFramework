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


def _draw_undo(d: ImageDraw.ImageDraw, fg, _active):
    w = int(2.0 * S)
    d.arc([_p(8.5, 10.5), _p(22.5, 23.5)], start=190, end=20, fill=fg, width=w)
    d.polygon([_p(6.2, 13.0), _p(11.8, 9.2), _p(11.8, 16.5)], fill=fg)


def _draw_redo(d: ImageDraw.ImageDraw, fg, _active):
    w = int(2.0 * S)
    d.arc([_p(7.5, 10.5), _p(21.5, 23.5)], start=160, end=350, fill=fg, width=w)
    d.polygon([_p(23.8, 13.0), _p(18.2, 9.2), _p(18.2, 16.5)], fill=fg)


def _draw_split(d: ImageDraw.ImageDraw, fg, _active):
    w = int(1.9 * S)
    d.line([_p(15, 6), _p(15, 24)], fill=fg, width=w)
    d.rounded_rectangle([_p(6.5, 10), _p(12.2, 20)], radius=1.5 * S, outline=fg, width=int(1.6 * S))
    d.rounded_rectangle([_p(17.8, 10), _p(23.5, 20)], radius=1.5 * S, outline=fg, width=int(1.6 * S))


def _draw_glue(d: ImageDraw.ImageDraw, fg, _active):
    d.rounded_rectangle([_p(6.5, 10), _p(23.5, 20)], radius=2 * S, outline=fg, width=int(1.8 * S))
    d.line([_p(11.5, 15), _p(18.5, 15)], fill=fg, width=int(2.0 * S))
    d.ellipse([_p(9.8, 13.3), _p(13.2, 16.7)], fill=fg)
    d.ellipse([_p(16.8, 13.3), _p(20.2, 16.7)], fill=fg)


def _draw_mute_item(d: ImageDraw.ImageDraw, fg, _active):
    d.rounded_rectangle([_p(6.5, 8.5), _p(23.5, 21.5)], radius=2 * S, outline=fg, width=int(1.7 * S))
    d.line([_p(8.5, 20.0), _p(21.5, 10.0)], fill=fg, width=int(2.0 * S))


def _draw_palette(d: ImageDraw.ImageDraw, fg, _active):
    d.ellipse([_p(6.5, 6.5), _p(23.5, 23.5)], outline=fg, width=int(1.8 * S))
    for cx, cy in ((11.5, 11.5), (16.5, 10.5), (19.0, 14.8), (11.5, 16.8)):
        d.ellipse([_p(cx - 1.5, cy - 1.5), _p(cx + 1.5, cy + 1.5)], fill=fg)


def _draw_grid(d: ImageDraw.ImageDraw, fg, _active):
    w = int(1.6 * S)
    for pos in (9.0, 15.0, 21.0):
        d.line([_p(pos, 6.5), _p(pos, 23.5)], fill=fg, width=w)
        d.line([_p(6.5, pos), _p(23.5, pos)], fill=fg, width=w)


def _draw_quantize(d: ImageDraw.ImageDraw, fg, _active):
    font = _load_bold_font(15 * S)
    bbox = d.textbbox((0, 0), "Q", font=font)
    tw, th = bbox[2] - bbox[0], bbox[3] - bbox[1]
    d.text(((CELL - tw) / 2 - bbox[0], (CELL - th) / 2 - bbox[1] - S), "Q", fill=fg, font=font)


def _draw_step_input(d: ImageDraw.ImageDraw, fg, _active):
    d.ellipse([_p(10.0, 10.0), _p(20.0, 20.0)], outline=fg, width=int(2.0 * S))
    d.ellipse([_p(12.8, 12.8), _p(17.2, 17.2)], fill=fg)


def _draw_cc_follow(d: ImageDraw.ImageDraw, fg, _active):
    d.rounded_rectangle([_p(7.0, 8.0), _p(17.5, 12.5)], radius=1.2 * S, fill=fg)
    d.line([_p(9.0, 22.0), _p(9.0, 15.0)], fill=fg, width=int(2.0 * S))
    d.line([_p(15.0, 22.0), _p(15.0, 17.0)], fill=fg, width=int(2.0 * S))
    d.line([_p(21.0, 22.0), _p(21.0, 14.0)], fill=fg, width=int(2.0 * S))
    d.line([_p(6.5, 22.0), _p(23.5, 22.0)], fill=fg, width=int(1.4 * S))


def _draw_instrument(d: ImageDraw.ImageDraw, fg, _active):
    # 极简钢琴键盘图标
    d.rounded_rectangle([_p(6.0, 8.0), _p(24.0, 22.0)], radius=2 * S, outline=fg, width=int(1.7 * S))
    for x in (10.5, 15.0, 19.5):
        d.line([_p(x, 8.5), _p(x, 21.5)], fill=fg, width=int(1.3 * S))
    for x in (9.0, 13.5, 18.0):
        d.rectangle([_p(x, 8.5), _p(x + 2.8, 15.8)], fill=fg)


def _draw_filter(d: ImageDraw.ImageDraw, fg, _active):
    pts = [_p(6.5, 7.5), _p(23.5, 7.5), _p(17.2, 15.0), _p(17.2, 22.0), _p(12.8, 20.0), _p(12.8, 15.0)]
    d.polygon(pts, outline=fg, width=int(1.7 * S))


def _draw_panic(d: ImageDraw.ImageDraw, fg, _active):
    d.ellipse([_p(6.5, 6.5), _p(23.5, 23.5)], outline=fg, width=int(1.8 * S))
    d.rectangle([_p(13.8, 10.2), _p(16.2, 16.5)], fill=fg)
    d.rectangle([_p(13.8, 18.2), _p(16.2, 20.4)], fill=fg)


def _draw_follow_play(d: ImageDraw.ImageDraw, fg, _active):
    d.line([_p(15.0, 6.5), _p(15.0, 23.5)], fill=fg, width=int(1.9 * S))
    d.polygon([_p(8.0, 15.0), _p(12.5, 11.5), _p(12.5, 18.5)], fill=fg)
    d.polygon([_p(22.0, 15.0), _p(17.5, 11.5), _p(17.5, 18.5)], fill=fg)


def _draw_monitor_fx(d: ImageDraw.ImageDraw, fg, _active):
    d.polygon([_p(7.5, 12.0), _p(11.5, 12.0), _p(16.0, 8.2), _p(16.0, 21.8), _p(11.5, 18.0), _p(7.5, 18.0)], fill=fg)
    d.arc([_p(15.5, 10.5), _p(21.0, 19.5)], start=-50, end=50, fill=fg, width=int(1.8 * S))
    d.arc([_p(17.5, 8.0), _p(24.0, 22.0)], start=-55, end=55, fill=fg, width=int(1.6 * S))


def _draw_focus_lock(d: ImageDraw.ImageDraw, fg, _active):
    # Cubase 仅编辑激活片段：背景淡条 + 前景锁扣
    d.rounded_rectangle([_p(8.5, 13.5), _p(21.5, 22.5)], radius=2 * S, fill=fg)
    d.arc([_p(10.5, 7.0), _p(19.5, 16.5)], start=180, end=360, fill=fg, width=int(2.1 * S))


def _draw_color_mode(d: ImageDraw.ImageDraw, fg, _active):
    # 三个重叠色块条（按轨道/力度着色切换）
    d.rounded_rectangle([_p(6.5, 8.0), _p(19.5, 11.8)], radius=1.2 * S, fill=fg)
    d.rounded_rectangle([_p(10.5, 13.2), _p(23.5, 17.0)], radius=1.2 * S, outline=fg, width=int(1.6 * S))
    d.rounded_rectangle([_p(6.5, 18.4), _p(18.5, 22.2)], radius=1.2 * S, fill=fg)


def _draw_item_lane(d: ImageDraw.ImageDraw, fg, _active):
    d.rounded_rectangle([_p(6.0, 7.0), _p(24.0, 23.0)], radius=2 * S, outline=fg, width=int(1.7 * S))
    d.rectangle([_p(7.5, 8.8), _p(22.5, 12.6)], fill=fg)
    d.line([_p(7.5, 15.0), _p(22.5, 15.0)], fill=fg, width=int(1.2 * S))


def _draw_notation(d: ImageDraw.ImageDraw, fg, _active):
    # 极简八分音符
    d.line([_p(16.5, 8.0), _p(16.5, 19.5)], fill=fg, width=int(2.0 * S))
    d.line([_p(16.5, 8.0), _p(21.5, 10.5)], fill=fg, width=int(2.2 * S))
    d.ellipse([_p(10.5, 17.0), _p(17.5, 22.0)], fill=fg)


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
        "rmf_tb_undo.png": (_draw_undo, COL_ACTIVE_BLUE),
        "rmf_tb_redo.png": (_draw_redo, COL_ACTIVE_BLUE),
        "rmf_tb_split.png": (_draw_split, COL_ACTIVE_BLUE),
        "rmf_tb_glue.png": (_draw_glue, COL_ACTIVE_BLUE),
        "rmf_tb_mute_item.png": (_draw_mute_item, COL_ACTIVE_RED),
        "rmf_tb_palette.png": (_draw_palette, COL_ACTIVE_AMBER),
        "rmf_tb_grid.png": (_draw_grid, COL_ACTIVE_BLUE),
        "rmf_tb_quantize.png": (_draw_quantize, COL_ACTIVE_BLUE),
        "rmf_tb_step.png": (_draw_step_input, COL_ACTIVE_RED),
        "rmf_tb_cc_follow.png": (_draw_cc_follow, COL_ACTIVE_BLUE),
        "rmf_tb_instrument.png": (_draw_instrument, COL_ACTIVE_AMBER),
        "rmf_tb_filter.png": (_draw_filter, COL_ACTIVE_BLUE),
        "rmf_tb_panic.png": (_draw_panic, COL_ACTIVE_RED),
        "rmf_tb_follow_play.png": (_draw_follow_play, COL_ACTIVE_BLUE),
        "rmf_tb_monitor_fx.png": (_draw_monitor_fx, COL_ACTIVE_AMBER),
        "rmf_tb_auto_r.png": (_draw_letter_badge("R"), COL_ACTIVE_GREEN),
        "rmf_tb_auto_w.png": (_draw_letter_badge("W"), COL_ACTIVE_RED),
        "rmf_tb_auto_a.png": (_draw_letter_badge("A"), COL_ACTIVE_AMBER),
        "rmf_tb_focus_lock.png": (_draw_focus_lock, COL_ACTIVE_AMBER),
        "rmf_tb_color_mode.png": (_draw_color_mode, COL_ACTIVE_BLUE),
        "rmf_tb_item_lane.png": (_draw_item_lane, COL_ACTIVE_BLUE),
        "rmf_tb_notation.png": (_draw_notation, COL_ACTIVE_BLUE),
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
