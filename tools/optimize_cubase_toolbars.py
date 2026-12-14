"""精简并优化 REAPER 主界面与钢琴卷帘工具栏及快捷键为纯正 Cubase 风格。

自动备份原始 reaper-menu.ini 与 reaper-kb.ini 到 %APPDATA%\\REAPER\\rmf-backups\\ 后再写入。
"""

from __future__ import annotations

import datetime
import os
from pathlib import Path
import re
import shutil
import sys

from generate_cubase_icons import generate_all_icons


def get_reaper_dir() -> Path:
    appdata = os.environ.get("APPDATA")
    if not appdata:
        raise RuntimeError("未检测到 APPDATA 环境变量。")
    p = Path(appdata) / "REAPER"
    if not p.exists():
        raise FileNotFoundError(f"未找到 REAPER 配置目录: {p}")
    return p


def replace_ini_section(text: str, section_name: str, new_body_lines: list[str]) -> str:
    header = f"[{section_name}]"
    lines = text.splitlines()
    out: list[str] = []
    i = 0
    replaced = False
    while i < len(lines):
        if lines[i].strip() == header:
            replaced = True
            out.append(header)
            out.extend(new_body_lines)
            i += 1
            while i < len(lines) and not (lines[i].startswith("[") and lines[i].strip().endswith("]")):
                i += 1
            continue
        out.append(lines[i])
        i += 1

    if not replaced:
        if out and out[-1].strip() != "":
            out.append("")
        out.append(header)
        out.extend(new_body_lines)

    return "\r\n".join(out) + "\r\n"


def build_main_toolbar_1() -> list[str]:
    # 1:1 复刻 Cubase 14 主界面顶栏：全部统一扁平单色三态图标（零老旧彩色 REAPER v3 图标、零挤压文字按钮）
    entries: list[tuple[str | None, str, int | None]] = [
        # 1. 撤销 / 重做
        ("toolbar_cubase_39.png", "40029 撤销", None),
        ("toolbar_cubase_38.png", "40030 重做", None),
        (None, "-1", None),
        # 2. Cubase 全局状态区：M / S / R / W / A（统一字形粗细与扁平配色）
        ("rmf_tb_mute_all.png", "40339 M 取消全部静音", None),
        ("rmf_tb_solo_all.png", "40340 S 取消全部独奏", None),
        ("toolbar_cubase_51.png", "40086 R 全局自动化读取", None),
        ("toolbar_cubase_58.png", "40090 W 全局自动化写入", None),
        ("toolbar_cubase_62.png", "40908 A 旁通全部自动化", 5),
        (None, "-1", None),
        # 3. 核心编辑操作
        ("toolbar_cubase_41.png", "40012 分割对象", None),
        ("toolbar_cubase_14.png", "40362 粘合对象", None),
        ("rmf_tb_erase.png", "40697 删除选中对象/包络点", None),
        ("toolbar_cubase_19.png", "40183 静音选中对象", None),
        ("toolbar_cubase_57.png", "_RSfe1bf0553d60e2f504fd56d950deb851eeb1d084 调色板", None),
        (None, "-1", None),
        # 4. 磁力吸附、网格精度、节拍器、循环与走带辅助
        ("rmf_tb_snap.png", "1157 磁力吸附开关", None),
        ("toolbar_cubase_15.png", "_RS0cb3efd98a7774d07c59590428d364fbd9ae171e 网格精度", None),
        ("rmf_tb_metro.png", "40364 节拍器开关", None),
        ("rmf_tb_loop.png", "40621 循环播放", None),
        ("toolbar_cubase_36.png", "40036 播放自动滚屏", None),
        ("rmf_tb_markers.png", "40326 标记/区域管理器", None),
        (None, "-1", None),
        # 5. RMF 作曲核心快捷区（高辨识度扁平矢量图标）
        ("toolbar_cubase_50.png", "_RMF_INST_TOGGLE_MAIN 智能开关音源 (I)", None),
        ("rmf_tb_chord.png", "_RMF_CT_OPEN_WORKBENCH 打开和弦轨道工作台", None),
        ("toolbar_cubase_21.png", "40345 发送 Note-Off", None),
        (None, "-1", None),
        # 6. Cubase 14 最右「窗口布局区」四连开关 + 控制室监听 + 性能监测
        ("rmf_tb_zone_left.png", "40906 左区：轨道管理器", None),
        ("rmf_tb_zone_bottom.png", "40078 下区：调音台 (Mixer)", None),
        ("rmf_tb_zone_right.png", "50124 右区：媒体与音色库", None),
        ("rmf_tb_zone_docker.png", "40279 窗口布局：切换停靠区", None),
        ("toolbar_cubase_24.png", "41882 控制室：监听 FX 链", None),
        ("rmf_tb_perf.png", "40240 性能监测", None),
    ]

    lines = ["default=2bcb4157b56ed885"]
    for idx, (icon, _, _) in enumerate(entries):
        if icon:
            lines.append(f"icon_{idx}={icon}")
    for idx, (_, item, _) in enumerate(entries):
        lines.append(f"item_{idx}={item}")
    for idx, (_, _, tbf) in enumerate(entries):
        if tbf is not None:
            lines.append(f"tbf_{idx}={tbf}")
    lines.append("title=Toolbar 1")
    return lines


def build_midi_toolbar_1() -> list[str]:
    # 1:1 复刻 Cubase 14 钢琴卷帘顶栏：全套扁平单色矢量三态图标（零挤压文字按钮、高辨识度高亮反馈）
    entries: list[tuple[str | None, str]] = [
        # 1. 撤销 / 重做
        ("toolbar_cubase_39.png", "40013 撤销"),
        ("toolbar_cubase_38.png", "40014 重做"),
        (None, "-1"),
        # 2. Cubase 钢琴卷帘原生包络工具条（1~8 联动高亮）
        ("rmf_tb_select.png", "_RMF_PRE_MIDI_TOOL_SELECT 对象选择 (1)"),
        ("rmf_tb_pencil.png", "_RMF_PRE_MIDI_TOOL_PENCIL 画笔自动抽稀 (2)"),
        ("rmf_tb_line.png", "_RMF_PRE_MIDI_TOOL_LINE 两点直线 (3)"),
        ("rmf_tb_parabola.png", "_RMF_PRE_MIDI_TOOL_PARABOLA 两点抛物线 (4)"),
        ("rmf_tb_sine.png", "_RMF_PRE_MIDI_TOOL_SINE 正弦波 (5)"),
        ("rmf_tb_erase.png", "_RMF_PRE_MIDI_TOOL_ERASE 擦除工具 (8)"),
        (None, "-1"),
        # 3. 磁力吸附 / 网格 / 量化 / 步进输入 / CC 跟随音符
        ("rmf_tb_snap.png", "1014 磁力吸附到网格"),
        ("toolbar_cubase_15.png", "_RS7d3c_e8fa520f41e41b79c248c4e4aad6737352bf3ac7 网格精度"),
        ("toolbar_quant_off.png", "_RS7d3c_01c1c9578170bbbfa4bbfd772e5eb5f701269f88 量化"),
        ("toolbar_cubase_34.png", "40481 步进输入"),
        ("toolbar_cubase_event_follow.png", "40472 CC 选择跟随音符"),
        (None, "-1"),
        # 4. 作曲核心 & 窗口布局开关
        ("toolbar_cubase_50.png", "_RMF_INST_TOGGLE_MIDI 智能开关音源 (I)"),
        ("rmf_tb_scale.png", "_RMF_SA_MIDI_PICK_SCALE 音阶与调式助理"),
        ("rmf_tb_zone_left.png", "40818 轨道列表（多轨可见）"),
        ("toolbar_cubase_12.png", "_RS7d3c_d6c38dbd105c274d45496ee1b56d77777e720178 事件过滤"),
        ("toolbar_cubase_21.png", "40435 发送 Note-Off"),
    ]

    lines = ["default=2bcb4157b56ed885"]
    for idx, (icon, _) in enumerate(entries):
        if icon:
            lines.append(f"icon_{idx}={icon}")
    for idx, (_, item) in enumerate(entries):
        lines.append(f"item_{idx}={item}")
    return lines


def update_keybindings(kb_path: Path) -> None:
    text = kb_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    # 移除冗余的主界面 1~5 与钢琴卷帘 1~4 鼠标模式切换绑定、以及旧的 I 键占位/RMF 旧绑定
    remove_patterns = [
        re.compile(r"^KEY\s+1\s+(49|50|51|52|53)\s+_RS\S+\s+0\b"),
        re.compile(r"^KEY\s+1\s+(49|50|51|52)\s+_RS7d3c_\S+\s+32060\b"),
        re.compile(r"^KEY\s+1\s+73\s+\S+\s+(0|32060)\b"),
        re.compile(r"^KEY\s+1\s+(49|50|51|52|53|54|55|56)\s+_RMF_PRE_MIDI_TOOL_\S+\s+32060\b"),
    ]

    filtered: list[str] = []
    for line in lines:
        if any(p.match(line) for p in remove_patterns):
            continue
        filtered.append(line)

    additions = [
        "KEY 1 73 _RMF_INST_TOGGLE_MAIN 0",
        "KEY 1 73 _RMF_INST_TOGGLE_MIDI 32060",
        "KEY 1 49 _RMF_PRE_MIDI_TOOL_SELECT 32060",
        "KEY 1 50 _RMF_PRE_MIDI_TOOL_PENCIL 32060",
        "KEY 1 51 _RMF_PRE_MIDI_TOOL_LINE 32060",
        "KEY 1 52 _RMF_PRE_MIDI_TOOL_PARABOLA 32060",
        "KEY 1 53 _RMF_PRE_MIDI_TOOL_SINE 32060",
        "KEY 1 54 _RMF_PRE_MIDI_TOOL_TRIANGLE 32060",
        "KEY 1 55 _RMF_PRE_MIDI_TOOL_SQUARE 32060",
        "KEY 1 56 _RMF_PRE_MIDI_TOOL_ERASE 32060",
    ]
    filtered.extend(additions)
    kb_path.write_text("\r\n".join(filtered) + "\r\n", encoding="utf-8")


def update_reaper_ini_multitrack(ini_path: Path) -> None:
    if not ini_path.exists():
        return
    text = ini_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    out: list[str] = []
    updated = False
    for line in lines:
        if line.startswith("midieditor="):
            try:
                val = int(line.split("=", 1)[1].strip())
            except ValueError:
                val = 197377
            # 保留单工程单编辑器(0x1) + 选中联动可见(0x100) + 避免自动将其他轨设为可编辑(0x20000)
            # 关闭“选中联动可编辑”(0x200)与“默认令次要片段可编辑”(0x10000)，实现多轨可见但仅编辑当前选中轨
            val = (val | 0x20101) & ~0x10200
            out.append(f"midieditor={val}")
            updated = True
        else:
            out.append(line)
    if updated:
        ini_path.write_text("\r\n".join(out) + "\r\n", encoding="utf-8")


def main() -> int:
    reaper_dir = get_reaper_dir()
    menu_path = reaper_dir / "reaper-menu.ini"
    kb_path = reaper_dir / "reaper-kb.ini"
    ini_path = reaper_dir / "reaper.ini"
    if not menu_path.exists() or not kb_path.exists():
        print("[error] 未找到 reaper-menu.ini 或 reaper-kb.ini。", file=sys.stderr)
        return 1

    stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
    backup_dir = reaper_dir / "rmf-backups" / stamp
    backup_dir.mkdir(parents=True, exist_ok=True)
    shutil.copy2(menu_path, backup_dir / "reaper-menu.ini")
    shutil.copy2(kb_path, backup_dir / "reaper-kb.ini")
    if ini_path.exists():
        shutil.copy2(ini_path, backup_dir / "reaper.ini")

    generate_all_icons(reaper_dir / "Data" / "toolbar_icons")
    menu_text = menu_path.read_text(encoding="utf-8", errors="replace")
    menu_text = replace_ini_section(menu_text, "Floating toolbar 1", build_main_toolbar_1())
    menu_text = replace_ini_section(menu_text, "Floating MIDI toolbar 1", build_midi_toolbar_1())
    menu_path.write_text(menu_text, encoding="utf-8")

    update_keybindings(kb_path)
    update_reaper_ini_multitrack(ini_path)

    print(f"[ok] 原配置已备份至: {backup_dir}")
    print("[ok] 已优化主界面顶栏 [Floating toolbar 1] 与钢琴卷帘顶栏 [Floating MIDI toolbar 1]")
    print("[ok] 已配置多轨编辑：其他轨可作鬼音参考，仅允许编辑当前选中轨音符 (midieditor=0x20101)")
    print("[ok] 已绑定快捷键: I = 主界面/钢琴卷帘智能开关音源；钢琴卷帘 1~8 = Cubase 原生包络工具")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
