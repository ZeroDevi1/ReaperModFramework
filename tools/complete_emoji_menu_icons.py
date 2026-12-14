#!/usr/bin/env python3
"""
Complete ALL missing menu icons (\u3000\u3000 placeholders) in the user's active
REAPER Windows 11 & macOS Emoji Menu LangPack, preserving exact style, alignment,
and creating an automatic timestamped backup before modifying anything.
"""
from __future__ import annotations

import datetime
import pathlib
import re
import shutil
import sys
from collections import Counter

LANGPACK_PATH = pathlib.Path(
    r"C:\Users\demon\AppData\Roaming\REAPER\LangPack"
    r"\Chinese-Simplified_v7.86_Windows 11 & macOS (Emoji Menu).ReaperLangPack"
)
BACKUP_ROOT = pathlib.Path(r"C:\Users\demon\AppData\Roaming\REAPER\rmf-backups")

# Ordered semantic rules (most specific first).
# All glyphs are proven monochrome/clean-rendering Windows 11 Emoji Menu glyphs
# already consistent with the LangPack's native aesthetic.
SEMANTIC_RULES: list[tuple[str, str]] = [
    # --- File / Project / Tabs / Save / Export / Render ---
    (r"新建工程标签|新建标签", "📑"),
    (r"工程另存为|另存为", "💾"),
    (r"保存.*新版本|保存所有|保存.*模板|保存.*快照|保存.*预设|保存", "💾"),
    (r"工程模板|轨道模板|模板路径|使用模板|模板", "📚"),
    (r"关闭所有|关闭工程|关闭窗口|关闭", "❎"),
    (r"导出.*MIDI|导出.*音频|导出|并轨|合并.*导出", "📤"),
    (r"导入|加载|打开.*文件|打开", "📂"),
    (r"渲染队列|渲染|冻结|应用.*效果.*片段|并轨", "🚀"),
    (r"实时保存|磁盘", "💿"),
    (r"批量.*转换|转换器|转换", "💱"),
    (r"清理|清空|清除|重置|恢复默认", "🧹"),
    (r"资源管理器|访达|文件夹|目录|路径", "📁"),
    (r"复制.*时间选区|复制.*选区|复制.*区域|复制", "📋"),
    (r"剪切.*时间选区|剪切.*选区|剪切", "✂️"),
    (r"粘贴", "📝"),
    (r"复写|副本", "🖨️"),
    (r"撤销|撤消", "↩️"),
    (r"重做|恢复", "↪️"),
    (r"历史|操作记录|撤销点", "⏳"),

    # --- Audio editing / Fades / Split / Phase / Repair ---
    (r"交叉淡变|淡入|淡出|淡变", "🌫️"),
    (r"动态分割|分割|切片|切分|剃刀", "🔪"),
    (r"相位|反相", "🌓"),
    (r"噼啪|咔哒|修复|降噪|去噪", "🩹"),
    (r"微调|摆位|对齐|量化|网格|吸附", "📐"),
    (r"拉伸标记|拉伸|时间伸缩|速率|变速", "↔️"),
    (r"瞬态|节拍|节奏", "⚡"),
    (r"频谱|光谱|响度|峰值|波形|校正峰值|平方根", "📊"),
    (r"增益|音量|声像|摆幅|电平|声道|单声道|立体声|多通道", "🎚️"),
    (r"静音|哑音", "🔇"),
    (r"独奏", "🎧"),
    (r"录音|录制|准备录制|输入|监听|预卷|节拍器", "🎙️"),
    (r"回放|播放|预览|试听|循环", "▶️"),
    (r"停止|暂停", "⏹️"),

    # --- Tracks / Lanes / Envelopes / Automation / Routing ---
    (r"插入新轨道.*虚拟乐器|虚拟乐器|乐器|音源|合成器", "🎹"),
    (r"插入新轨道.*多条|多条|批量插入", "➕"),
    (r"插入新轨道|新建轨道|添加轨道|新增|创建新|新建|添加|插入", "➕"),
    (r"删除|移除|销毁|丢弃", "♻️"),
    (r"锁定.*高度|轨道高度|高度", "↕️"),
    (r"锁定|解锁|保护", "🔒"),
    (r"轨道时间基准|时间基准|时间单位|时间码|帧|时钟|延迟|时间", "⏱️"),
    (r"轨道自动化|自动化模式|自动化|包络|曲线|点形状|点", "📈"),
    (r"轨道图标|图标", "🖼️"),
    (r"轨道颜色|颜色|着色|调色|主题", "🎨"),
    (r"轨道布局|布局|停靠|窗口|面板|界面|视图|显示|隐藏|缩进", "🪟"),
    (r"轨道编组|编组|分组|媒体.*组|剃刀编辑组", "🔗"),
    (r"轨道|通道|母线|发送|接收|路由|侧链|跳线|硬件输出", "🔀"),
    (r"自由摆放|车道|调度|片段|分组排列|有序排列|解散", "🗂️"),
    (r"评级|标记|书签|区域|区间|小节", "🚩"),

    # --- MIDI / Pitch / Notes / CC / OSC ---
    (r"MIDI.*学习|OSC.*学习|映射学习|学习|控制器|CC|PC", "🎛️"),
    (r"音符|音高|音阶|和弦|移调|力度|延音|钢琴|MIDI", "🎵"),
    (r"补全.*MIDI|追赶|过滤", "🎹"),

    # --- FX / Plugins / Chain / Preset / Offline ---
    (r"离线|绕过|旁通|禁用|不活跃|停用", "🚫"),
    (r"在线|启用|激活|开启|允许|强制使用", "✅"),
    (r"效果器|插件|FX|VST|JSFX|AU|CLAP|参数|调制|链路", "🔌"),
    (r"算法|重采样|平衡|音色|缓冲|性能|预回声|处理器|CPU", "⚙️"),
    (r"预设|快照|配置|选项|偏好|设置", "⚙️"),

    # --- Media Explorer / Database / Search / Metadata ---
    (r"搜索|查找|筛选|过滤|匹配", "🔎"),
    (r"元数据|标签|注释|备注|信息|属性|详情|统计", "🏷️"),
    (r"数据库|索引|刷新|重新扫描|扫描", "🔄"),
    (r"列|排序|升序|降序|列表", "📋"),

    # --- Video / Script / SWS / Misc ---
    (r"视频|字幕|画面|分辨率", "🎞️"),
    (r"脚本|ReaScript|操作|宏|扩展|SWS", "🧩"),
    (r"帮助|关于|说明|文档|提示|警告", "ℹ️"),
    (r"仅|只|全部|所有|全选|反选|选择|选中", "☑️"),
    (r"自动|智能", "✨"),
    (r"自定义|编辑|修改|重命名", "✏️"),
    (r"移动|上移|下移|前置|后置|末尾|顶部|底部|第 1", "↕️"),
    (r"放大|缩小|缩放", "🔍"),
    (r"固定|置顶|锚定", "📌"),
    (r"网络|同步|链接|外部|在线", "🔗"),
    (r"窗口|监视|查看|检查", "👁️"),
]

COMPILED_RULES = [(re.compile(pat, re.IGNORECASE), glyph) for pat, glyph in SEMANTIC_RULES]

SECTION_FALLBACKS: dict[str, str] = {
    "[common]": "🔹",
    "[fx]": "🔌",
    "[fxadd]": "🔌",
    "[fxmenu]": "🔌",
    "[explorer]": "📂",
    "[explorer_col]": "📋",
    "[explorer_menu]": "📂",
    "[routing]": "🔀",
    "[render]": "🚀",
    "[prefs]": "⚙️",
    "[prefs_mouse]": "🖱️",
    "[recmenu]": "🎙️",
    "[midi]": "🎹",
    "[midi_tracklist]": "🎹",
    "[undoinfo]": "⏳",
    "[undohist]": "⏳",
    "[sws_ext_menu]": "🧩",
    "[sws_menu]": "🧩",
    "[wavcfg]": "🎚️",
    "[envmenu]": "📈",
    "[env]": "📈",
    "[toolbar]": "🛠️",
    "[track]": "🎚️",
    "[video]": "🎞️",
    "[projbay]": "📦",
    "[regmgr]": "🚩",
    "[misc]": "🔹",
}


def normalize_label(text: str) -> str:
    s = text.strip()
    s = re.sub(r"\s*\(&[A-Za-z0-9]\)", "", s)
    s = re.sub(r"[…\.]+$", "", s).strip()
    return s


def extract_existing_icon(val: str) -> tuple[str, str] | None:
    if val.startswith("\u3000\u3000"):
        return None
    if "  " in val[:8]:
        prefix, rest = val.split("  ", 1)
        if prefix and ord(prefix[0]) > 127 and not ("\u4e00" <= prefix[0] <= "\u9fff"):
            return prefix, rest
    return None


def pick_icon(section: str, label: str, existing_map: dict[str, str]) -> str:
    norm = normalize_label(label)
    if norm in existing_map:
        return existing_map[norm]
    for rx, glyph in COMPILED_RULES:
        if rx.search(label):
            return glyph
    return SECTION_FALLBACKS.get(section, "🔹")


def main() -> int:
    if not LANGPACK_PATH.exists():
        print(f"ERROR: LangPack not found: {LANGPACK_PATH}", file=sys.stderr)
        return 1

    raw = LANGPACK_PATH.read_text(encoding="utf-8")
    lines = raw.splitlines(keepends=True)

    # 1. Collect existing icon mappings so identical/near-identical labels reuse the exact author glyph
    existing_map: dict[str, str] = {}
    for line in lines:
        s = line.rstrip("\r\n")
        if "=" not in s or s.startswith(";") or s.startswith("["):
            continue
        _, val = s.split("=", 1)
        got = extract_existing_icon(val)
        if got:
            glyph, rest = got
            norm = normalize_label(rest)
            if norm and norm not in existing_map:
                existing_map[norm] = glyph

    # 2. Backup original LangPack before touching it
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    backup_dir = BACKUP_ROOT / f"langpack-icons-{ts}"
    backup_dir.mkdir(parents=True, exist_ok=True)
    backup_file = backup_dir / LANGPACK_PATH.name
    shutil.copy2(LANGPACK_PATH, backup_file)

    # 3. Replace every \u3000\u3000 placeholder with "<glyph>  "
    section = ""
    replaced = 0
    reused = 0
    fallback_cnt = 0
    sec_counts: Counter[str] = Counter()
    samples: list[tuple[str, str, str]] = []
    out_lines: list[str] = []

    for line in lines:
        nl = "\r\n" if line.endswith("\r\n") else ("\n" if line.endswith("\n") else "")
        body = line[:-len(nl)] if nl else line

        if body.startswith("[") and body.endswith("]"):
            section = body
            out_lines.append(line)
            continue

        if "=" in body and not body.startswith(";"):
            key, val = body.split("=", 1)
            if val.startswith("\u3000\u3000"):
                label = val[2:]
                norm = normalize_label(label)
                if norm in existing_map:
                    glyph = existing_map[norm]
                    reused += 1
                else:
                    glyph = pick_icon(section, label, existing_map)
                    if glyph == SECTION_FALLBACKS.get(section, "🔹") and not any(
                        rx.search(label) for rx, _ in COMPILED_RULES
                    ):
                        fallback_cnt += 1
                new_val = f"{glyph}  {label}"
                out_lines.append(f"{key}={new_val}{nl}")
                replaced += 1
                sec_counts[section] += 1
                if len(samples) < 30:
                    samples.append((section, glyph, label))
                continue

        out_lines.append(line)

    LANGPACK_PATH.write_text("".join(out_lines), encoding="utf-8")

    # 4. Verify zero remaining \u3000\u3000 entries
    verify_lines = LANGPACK_PATH.read_text(encoding="utf-8").splitlines()
    remaining = sum(
        1 for l in verify_lines
        if "=" in l and not l.startswith(";") and l.split("=", 1)[1].startswith("\u3000\u3000")
    )

    print(f"Backup saved : {backup_file}")
    print(f"Total filled : {replaced} (reused exact={reused}, semantic={replaced - reused - fallback_cnt}, section-fallback={fallback_cnt})")
    print(f"Remaining    : {remaining}")
    print("By section   :", sec_counts.most_common(12))
    print("\nSample filled entries:")
    for sec, g, lbl in samples[:20]:
        print(f"  {sec:16s} {g}  {lbl}")
    return 0 if remaining == 0 else 2


if __name__ == "__main__":
    raise SystemExit(main())
