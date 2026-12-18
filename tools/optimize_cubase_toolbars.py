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
    # 统一 Cubase / Studio One 主界面顶栏（全套自绘扁平矢量三态图标，零外部失效脚本）
    entries: list[tuple[str | None, str, int | None]] = [
        ("rmf_tb_undo.png", "40029 撤销", None),
        ("rmf_tb_redo.png", "40030 重做", None),
        (None, "-1", None),
        ("rmf_tb_mute_all.png", "40339 取消全部静音", None),
        ("rmf_tb_solo_all.png", "40340 取消全部独奏", None),
        ("rmf_tb_auto_r.png", "40086 全局自动化读取", None),
        ("rmf_tb_auto_w.png", "40090 全局自动化写入", None),
        ("rmf_tb_auto_a.png", "40908 旁通全部自动化", 5),
        (None, "-1", None),
        ("rmf_tb_split.png", "40012 分割对象", None),
        ("rmf_tb_glue.png", "40362 粘合对象", None),
        ("rmf_tb_erase.png", "40697 删除选中对象", None),
        ("rmf_tb_mute_item.png", "40183 静音选中对象", None),
        ("rmf_tb_palette.png", "40357 轨道颜色", None),
        (None, "-1", None),
        ("rmf_tb_snap.png", "1157 磁力吸附", None),
        ("rmf_tb_grid.png", "40071 网格设置", None),
        ("rmf_tb_metro.png", "40364 节拍器", None),
        ("rmf_tb_loop.png", "40621 循环播放", None),
        ("rmf_tb_follow_play.png", "40036 播放滚屏", None),
        ("rmf_tb_markers.png", "40326 标记管理器", None),
        (None, "-1", None),
        ("rmf_tb_instrument.png", "_RMF_INST_TOGGLE_MAIN 音源", None),
        ("rmf_tb_chord.png", "_RMF_CT_OPEN_WORKBENCH 和弦工作台", None),
        ("rmf_tb_panic.png", "40345 停止发声", None),
        (None, "-1", None),
        ("rmf_tb_zone_left.png", "40906 轨道管理器", None),
        ("rmf_tb_zone_bottom.png", "40078 调音台", None),
        ("rmf_tb_zone_right.png", "50124 媒体库", None),
        ("rmf_tb_zone_docker.png", "40279 停靠区", None),
        ("rmf_tb_monitor_fx.png", "41882 监听 FX", None),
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
    # 统一 Cubase / Studio One 钢琴卷帘顶栏（全套自绘扁平矢量三态图标，零外部失效脚本）
    entries: list[tuple[str | None, str]] = [
        ("rmf_tb_undo.png", "40013 撤销"),
        ("rmf_tb_redo.png", "40014 重做"),
        (None, "-1"),
        ("rmf_tb_select.png", "_RMF_PRE_MIDI_TOOL_SELECT 对象选择"),
        ("rmf_tb_pencil.png", "_RMF_PRE_MIDI_TOOL_PENCIL 画笔"),
        ("rmf_tb_line.png", "_RMF_PRE_MIDI_TOOL_LINE 直线"),
        ("rmf_tb_parabola.png", "_RMF_PRE_MIDI_TOOL_PARABOLA 抛物线"),
        ("rmf_tb_sine.png", "_RMF_PRE_MIDI_TOOL_SINE 正弦波"),
        ("rmf_tb_erase.png", "_RMF_PRE_MIDI_TOOL_ERASE 擦除"),
        (None, "-1"),
        ("rmf_tb_focus_lock.png", "_RMF_MIDI_EDITOR_ACTIVE_ITEM_ONLY 仅编辑当前片段"),
        ("rmf_tb_color_mode.png", "_RMF_MIDI_EDITOR_COLOR_BY_TRACK 按轨道着色"),
        ("rmf_tb_item_lane.png", "40819 片段泳道"),
        (None, "-1"),
        ("rmf_tb_snap.png", "1014 磁力吸附"),
        ("rmf_tb_grid.png", "_RMF_MVP_MIDI_GRID_MENU 网格精度"),
        ("rmf_tb_quantize.png", "40009 量化"),
        ("rmf_tb_step.png", "40481 步进输入"),
        ("rmf_tb_cc_follow.png", "40472 CC 跟随音符"),
        (None, "-1"),
        ("rmf_tb_instrument.png", "_RMF_INST_TOGGLE_MIDI 音源"),
        ("rmf_tb_scale.png", "_RMF_SA_MIDI_PICK_SCALE 音阶助理"),
        ("rmf_tb_zone_left.png", "_RMF_MVP_MIDI_TOGGLE 可见通道栏"),
        ("rmf_tb_filter.png", "40762 事件过滤"),
        ("rmf_tb_notation.png", "40954 乐谱视图"),
        ("rmf_tb_panic.png", "40435 停止发声"),
    ]

    lines = ["default=2bcb4157b56ed885"]
    for idx, (icon, _) in enumerate(entries):
        if icon:
            lines.append(f"icon_{idx}={icon}")
    for idx, (_, item) in enumerate(entries):
        lines.append(f"item_{idx}={item}")
    return lines


def update_keybindings(kb_path: Path) -> int:
    text = kb_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()

    registered_rs: set[str] = set()
    for line in lines:
        m = re.match(r"^(?:SCR|ACT)\s+\d+\s+\d+\s+(\S+)", line)
        if m:
            registered_rs.add("_" + m.group(1))

    # 移除冗余的主界面 1~5 与钢琴卷帘 1~4 鼠标模式切换绑定、旧的 I/Q 键与 RMF 旧绑定
    remove_patterns = [
        re.compile(r"^KEY\s+1\s+(49|50|51|52|53)\s+_RS\S+\s+0\b"),
        re.compile(r"^KEY\s+1\s+(49|50|51|52)\s+_RS7d3c_\S+\s+32060\b"),
        re.compile(r"^KEY\s+1\s+73\s+\S+\s+(0|32060)\b"),
        re.compile(r"^KEY\s+1\s+81\s+\S+\s+32060\b"),
        re.compile(r"^KEY\s+1\s+(49|50|51|52|53|54|55|56)\s+_RMF_PRE_MIDI_TOOL_\S+\s+32060\b"),
    ]

    filtered: list[str] = []
    removed_orphans = 0
    for line in lines:
        if any(p.match(line) for p in remove_patterns):
            continue
        km = re.match(r"^KEY\s+\d+\s+\d+\s+(_RS\S+)\s+\d+", line)
        if km and km.group(1) not in registered_rs:
            removed_orphans += 1
            continue
        filtered.append(line)

    additions = [
        "KEY 1 73 _RMF_INST_TOGGLE_MAIN 0",
        "KEY 1 73 _RMF_INST_TOGGLE_MIDI 32060",
        "KEY 1 81 40009 32060",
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
    return removed_orphans


def update_reaper_ini_multitrack(ini_path: Path) -> None:
    if not ini_path.exists():
        return
    text = ini_path.read_text(encoding="utf-8", errors="replace")
    lines = text.splitlines()
    out: list[str] = []
    updated = False
    in_midiedit = False
    for line in lines:
        stripped = line.strip()
        if stripped.startswith("[") and stripped.endswith("]"):
            in_midiedit = (stripped == "[midiedit]")
        if line.startswith("midieditor="):
            try:
                val = int(line.split("=", 1)[1].strip())
            except ValueError:
                val = 197377
            # REAPER midieditor 位极性（部分为低电平有效 0=ON, 1=OFF）：
            #   &0x1 = 1 (单工程单编辑器), &0x2 = 0
            #   &0x100 = 0 (仅同轨可编辑 = ON)
            #   &0x200 = 1 (选择联动可编辑 40891 = OFF)
            #   &0x400 = 1 (选择联动可见性 40892 = OFF)
            #   &0x1000 = 0 (默认次要项可编辑 42430 = OFF)
            val = ((val & ~0x1102) | 0x601)
            out.append(f"midieditor={val}")
            updated = True
        elif in_midiedit and line.startswith("lastkeysnap="):
            out.append("lastkeysnap=0")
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

    removed_orphans = update_keybindings(kb_path)
    update_reaper_ini_multitrack(ini_path)

    print(f"[ok] 原配置已备份至: {backup_dir}")
    print("[ok] 已重建主界面顶栏 [Floating toolbar 1] 与钢琴卷帘顶栏 [Floating MIDI toolbar 1]（全统一矢量图标、零死链）")
    print("[ok] 已修正多轨只读位掩码并关闭 lastkeysnap（仅同轨可编辑 ON，选择联动可见/可编辑 OFF）")
    print(f"[ok] 已清理孤立 _RS 快捷键 {removed_orphans} 条，并修复 Q=量化(40009)、I=音源、1~8=包络工具")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
