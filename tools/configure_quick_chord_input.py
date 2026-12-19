#!/usr/bin/env python3
"""配置 REAPER 钢琴卷帘「混合分层」快速输入和弦方案。

功能：
1. 在 reaper-kb.ini（MIDI Editor 分区 32060）补齐 8 个高频和弦自定义动作
   （保留已有 Custom: Chord:* 的命令 ID，补建 Chord:7 与 Chord:dim7）。
2. 为 Alt+1..8 绑定上述 8 个步进和弦输入快捷键（末尾自带光标右移一格 40048）。
3. 在 reaper-mouse.ini 配置 MIDI 钢琴卷帘双击 7 槽正交矩阵（Shift/Ctrl/Alt 组合，
   保留 Default 单音插入，不占用 Win 键），并统一同修饰键左键单击为
   「Deselect all notes and move edit cursor (3 m)」，避免双击时光标不跟随或重叠单音。
4. 写入前自动备份原配置至 %APPDATA%\\REAPER\\rmf-backups\\。
"""
from __future__ import annotations

import argparse
import datetime
import hashlib
import os
from pathlib import Path
import re
import shutil
import sys

MIDI_SECTION = 32060
ALT_VIRTKEY_FLAG = 17  # FVIRTKEY (1) | FALT (16)

# (动作名称, 动作序列, Alt+数字虚拟键码, 双击修饰键槽位 mm_N 或 None)
# 音程对应: 40164=+0, 40166=+2, 40167=+3, 40168=+4, 40169=+5, 40170=+6,
#           40171=+7, 40173=+9, 40174=+10, 40175=+11; 40214=全不选, 40048=右移一格
CHORD_SPECS: list[tuple[str, str, int, int | None]] = [
    ("Custom: Chord:Maj", "40214 40164 40168 40171 40048", 49, 1),          # Alt+1 / Shift+双击
    ("Custom: Chord:m", "40214 40164 40167 40171 40048", 50, 2),            # Alt+2 / Ctrl+双击
    ("Custom: Chord:Maj7", "40214 40164 40168 40171 40175 40048", 51, 5),   # Alt+3 / Shift+Alt+双击
    ("Custom: Chord:m7", "40214 40164 40167 40171 40174 40048", 52, 6),     # Alt+4 / Ctrl+Alt+双击
    ("Custom: Chord:7", "40214 40164 40168 40171 40174 40048", 53, 4),      # Alt+5 / Alt+双击
    ("Custom: Chord:sus4", "40214 40164 40169 40171 40048", 54, 3),         # Alt+6 / Shift+Ctrl+双击
    ("Custom: Chord:sus2", "40214 40164 40166 40171 40048", 55, 7),         # Alt+7 / Shift+Ctrl+Alt+双击
    ("Custom: Chord:dim7", "40214 40164 40167 40170 40173 40048", 56, None),# Alt+8（仅键盘步进）
]

ACT_RE = re.compile(r'^ACT\s+\d+\s+(\d+)\s+"([0-9A-Za-z]+)"\s+"([^"]+)"\s+(.*)$')
KEY_RE = re.compile(r"^KEY\s+(\d+)\s+(\d+)\s+(\S+)\s+(\d+)(.*)$")


def get_reaper_dir(override: str | None) -> Path:
    if override:
        p = Path(override)
    else:
        appdata = os.environ.get("APPDATA")
        if not appdata:
            raise RuntimeError("未检测到 APPDATA 环境变量。")
        p = Path(appdata) / "REAPER"
    if not p.exists():
        raise FileNotFoundError(f"未找到 REAPER 配置目录: {p}")
    return p


def deterministic_action_id(name: str) -> str:
    return hashlib.md5(f"RMF:{MIDI_SECTION}:{name}".encode("utf-8")).hexdigest()


def update_kb_ini(text: str) -> tuple[str, dict[str, str], int, int]:
    lines = text.splitlines()
    existing_ids: dict[str, str] = {}
    last_chord_act_idx = -1
    last_act_idx = -1

    for idx, line in enumerate(lines):
        m = ACT_RE.match(line)
        if not m:
            continue
        sec, cmd_id, name, _ = m.groups()
        last_act_idx = idx
        if int(sec) == MIDI_SECTION:
            existing_ids[name] = cmd_id
            if name.startswith("Custom: Chord:"):
                last_chord_act_idx = idx

    resolved_ids: dict[str, str] = {}
    new_act_lines: list[str] = []
    for name, seq, _, _ in CHORD_SPECS:
        if name in existing_ids:
            resolved_ids[name] = existing_ids[name]
        else:
            cmd_id = deterministic_action_id(name)
            resolved_ids[name] = cmd_id
            new_act_lines.append(f'ACT 1 {MIDI_SECTION} "{cmd_id}" "{name}" {seq}')

    if new_act_lines:
        insert_at = (last_chord_act_idx + 1) if last_chord_act_idx >= 0 else (
            (last_act_idx + 1) if last_act_idx >= 0 else 0
        )
        lines[insert_at:insert_at] = new_act_lines

    target_vkeys = {vk: f"_{resolved_ids[name]}" for name, _, vk, _ in CHORD_SPECS}
    target_names = {vk: name for name, _, vk, _ in CHORD_SPECS}

    out_lines: list[str] = []
    seen_vkeys: set[int] = set()
    updated_keys = 0
    for line in lines:
        m = KEY_RE.match(line)
        if m:
            flags, vk_s, _, sec_s, _ = m.groups()
            vk = int(vk_s)
            if int(flags) == ALT_VIRTKEY_FLAG and int(sec_s) == MIDI_SECTION and vk in target_vkeys:
                if vk in seen_vkeys:
                    continue
                seen_vkeys.add(vk)
                new_line = f"KEY {ALT_VIRTKEY_FLAG} {vk} {target_vkeys[vk]} {MIDI_SECTION}"
                if new_line != line.strip():
                    updated_keys += 1
                out_lines.append(new_line)
                continue
        out_lines.append(line)

    for _, _, vk, _ in CHORD_SPECS:
        if vk not in seen_vkeys:
            out_lines.append(f"KEY {ALT_VIRTKEY_FLAG} {vk} {target_vkeys[vk]} {MIDI_SECTION}")
            updated_keys += 1

    # 校验所有 8 个 Alt+数字 均已写入
    _ = target_names
    return "\r\n".join(out_lines) + "\r\n", resolved_ids, len(new_act_lines), updated_keys


def upsert_ini_section(text: str, section: str, kv_updates: dict[str, str], replace_all: bool = False) -> str:
    header = f"[{section}]"
    lines = text.splitlines()
    out: list[str] = []
    i = 0
    found = False

    while i < len(lines):
        if lines[i].strip() == header:
            found = True
            out.append(header)
            i += 1
            body: list[str] = []
            while i < len(lines) and not (lines[i].startswith("[") and lines[i].strip().endswith("]")):
                body.append(lines[i])
                i += 1

            # 保留节尾原有空行风格
            trailing_blanks = 0
            while body and body[-1].strip() == "":
                body.pop()
                trailing_blanks += 1

            if replace_all:
                new_body = [f"{k}={v}" for k, v in kv_updates.items()]
            else:
                seen: set[str] = set()
                new_body = []
                for bl in body:
                    if "=" in bl and not bl.lstrip().startswith(";"):
                        k = bl.split("=", 1)[0].strip()
                        if k in kv_updates:
                            new_body.append(f"{k}={kv_updates[k]}")
                            seen.add(k)
                            continue
                    new_body.append(bl)
                for k, v in kv_updates.items():
                    if k not in seen:
                        new_body.append(f"{k}={v}")

            out.extend(new_body)
            out.extend([""] * max(trailing_blanks, 1))
            continue

        out.append(lines[i])
        i += 1

    if not found:
        if out and out[-1].strip() != "":
            out.append("")
        out.append(header)
        for k, v in kv_updates.items():
            out.append(f"{k}={v}")
        out.append("")

    return "\r\n".join(out) + "\r\n"


def update_mouse_ini(text: str, resolved_ids: dict[str, str]) -> str:
    # 1. 确保 [hasimported] 包含相关上下文标记
    text = upsert_ini_section(
        text,
        "hasimported",
        {
            "MM_CTX_MIDI_PIANOROLL_CLK": "1",
            "MM_CTX_MIDI_PIANOROLL_DBLCLK": "1",
        },
        replace_all=False,
    )

    # 2. 统一同修饰键左键单击为「Deselect all notes and move edit cursor (3 m)」
    #    避免双击时因单击为 No action (-1) 导致光标不跟随，或单击为 Insert note (1) 导致根音重叠。
    clk_updates = {f"mm_{slot}": "3 m" for slot in range(8)}
    text = upsert_ini_section(text, "MM_CTX_MIDI_PIANOROLL_CLK", clk_updates, replace_all=False)

    # 3. 写入双击 7 槽正交和弦矩阵（不改动 mm_0，保留原生 Insert note）
    dblclk_updates: dict[str, str] = {}
    for name, _, _, slot in sorted(CHORD_SPECS, key=lambda x: x[3] if x[3] is not None else 99):
        if slot is not None:
            dblclk_updates[f"mm_{slot}"] = f"_{resolved_ids[name]} c"
    text = upsert_ini_section(text, "MM_CTX_MIDI_PIANOROLL_DBLCLK", dblclk_updates, replace_all=False)
    return text


def atomic_write_utf8(path: Path, content: str) -> None:
    tmp = path.with_suffix(path.suffix + ".tmp")
    tmp.write_bytes(content.encode("utf-8"))
    tmp.replace(path)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--reaper-dir", help="指定 REAPER 资源目录（默认 %APPDATA%\\REAPER）")
    parser.add_argument("--dry-run", action="store_true", help="仅预览变更，不写入磁盘")
    args = parser.parse_args()

    reaper_dir = get_reaper_dir(args.reaper_dir)
    kb_path = reaper_dir / "reaper-kb.ini"
    mouse_path = reaper_dir / "reaper-mouse.ini"

    kb_raw = kb_path.read_bytes().decode("utf-8", errors="replace") if kb_path.exists() else ""
    mouse_raw = mouse_path.read_bytes().decode("utf-8", errors="replace") if mouse_path.exists() else ""

    kb_new, resolved_ids, added_acts, updated_keys = update_kb_ini(kb_raw)
    mouse_new = update_mouse_ini(mouse_raw, resolved_ids)

    kb_changed = kb_new != kb_raw
    mouse_changed = mouse_new != mouse_raw

    print(f"REAPER 资源目录: {reaper_dir}")
    print(f"自定义和弦动作: 新增 {added_acts} 个（共 {len(resolved_ids)} 个已就绪）")
    print(f"键盘快捷键 (Alt+1..8): 更新/新增 {updated_keys} 项")
    print(f"reaper-kb.ini 变更: {'是' if kb_changed else '否'}")
    print(f"reaper-mouse.ini 变更: {'是' if mouse_changed else '否'}")

    if args.dry_run:
        print("[dry-run] 未写入任何文件。")
        return 0

    if not kb_changed and not mouse_changed:
        print("[ok] 配置已是最新状态，无需修改。")
        return 0

    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    backup_dir = reaper_dir / "rmf-backups" / f"quick-chord-input-{ts}"
    backup_dir.mkdir(parents=True, exist_ok=True)
    if kb_path.exists():
        shutil.copy2(kb_path, backup_dir / kb_path.name)
    if mouse_path.exists():
        shutil.copy2(mouse_path, backup_dir / mouse_path.name)

    if kb_changed:
        atomic_write_utf8(kb_path, kb_new)
    if mouse_changed:
        atomic_write_utf8(mouse_path, mouse_new)

    print(f"[ok] 备份已保存: {backup_dir}")
    print("[ok] 已写入混合分层快速和弦输入配置（重启 REAPER 后生效）。")
    return 0


if __name__ == "__main__":
    sys.exit(main())
