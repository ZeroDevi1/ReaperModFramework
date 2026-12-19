#!/usr/bin/env python3
"""
Complete missing menu icons, replace monochrome-broken 🔹 placeholders,
and translate untranslated menu & MIDI action entries in the active
REAPER Chinese-Simplified (Emoji Menu) LangPack.
"""
from __future__ import annotations

import argparse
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

# Unprofessional / literal-pun upstream emojis and tiny Win11 monochrome symbols to replace
# These prefixes do not occupy one regular emoji cell in Win32 menu text.
UNEVEN_GLYPHS = {
    "〰", "〰️", "▪", "▪️", "🔹", "▶", "▶️", "↕", "↕️", "↔", "↔️",
    "↩", "↩️", "↪", "↪️", "\U0001fabe", "🏳‍🌈", "🏳️‍🌈",
}
BAD_GLYPHS: set[str] = {
    *UNEVEN_GLYPHS,
    "🚦", "👻", "🛴", "🛹", "🗞️", "⛰️", "🏔️", "👏", "🐏", "🍢",
    "🔫", "🦴", "🥩", "🥠", "🐘", "🍂", "🌳", "🎋", "🎢", "🎱", "🐾",
    "💨", "📿", "🩺", "🪄", "🪜", "⛷️", "🌌", "🌪️", "🤌", "🤏", "😀",
    "🙃", "🥳", "🚃", "🚨", "🧺", "💣", "🕳️", "🚧", "🚸", "🎏", "🪃",
    "🥏", "💧", "🪓", "⚔️", "🫙", "🧑‍🤝‍🧑", "👀", "👆", "👉", "👈",
    "👌", "🙋", "🫱", "🫲", "🗣️", "🧠", "👣", "☸️", "♒", "♐", "🈁",
    "🛫", "✈️", "🛍️", "💓", "📻", "📼", "☘️", "⚛️", "🏗️", "🪝", "🪡",
    "🤖", "🔦", "🔜", "🔝", "🔙", "🧼", "🪞", "👁️‍🗨️", "🎤",
    # Literal puns / awkward monochrome silhouettes in Windows 11 menus
    "🛤️", "🕰️", "⛓️",
}

# Exact normalized-label overrides (checked before existing_map and regex rules)
EXACT_ICON_OVERRIDES: dict[str, str] = {
    "抛物线": "📉",
    "抛物线曲率": "📉",
    "起点偏移": "📍",
    "声部": "🎶",
    "八度": "🎹",
    "连音": "🎵",
    "频谱图": "📊",
    "显示频谱": "📊",
    "锁定轨道高度": "🔒",
    "锁定轨道控制": "🔒",
    "锁定轨道对象": "🔒",
    "调度车道": "📑",
    "调度车道头按钮": "📑",
    "调度车道接选区域": "📑",
    "接选": "📑",
    "自由摆放对象": "📐",
    "节拍器与预备拍设置": "⏱️",
    "节拍器音源": "⏱️",
    "协奏": "🎧",
    "仅播放该车道": "🎧",
    "峰值显示模式": "📊",
    "普通峰值": "📊",
    "在轨道控制面板中显示插入的效果": "🔌",
    "显示已插入的效果": "🔌",
    "在轨道控制面板中显示发送": "🔀",
    "在回放时自动卷动视图": "⏩",
    "连续卷动": "🔄",
    "平滑寻轨": "⏭️",
    "让视图保持连续，无论缩放等级如何": "🔄",
    "在工程回放时补全 MIDI 的音符-开、CC、PC、音高信息": "🎹",
    "在工程回放时补全 MIDI 音符-开": "🎹",
    "原始 MIDI 数据": "🎹",
    "音阶查找器": "🎼",
    "效果浏览器": "🔌",
    "ReaConsole": "💻",
    "隐藏包络": "👁️",
    "胶合对象": "🔗",
    "胶合": "🔗",
    "此媒体对象": "📦",
    "媒体对象": "📦",
    "片段": "🗂️",
    "添加容器": "📦",
    "容器": "📦",
    "人性化": "✨",
    "人性化音符": "✨",
    "现场演出配置": "🎛️",
    "全屏": "🖥️",
    "层叠所有浮动的窗口": "📑",
    "模式：乐谱视图": "🎼",
    "模式：音乐记谱": "🎼",
    "模式：命名音符": "🔖",
    "模式：音符命名": "🔖",
    "模式：事件列表": "📋",
    "低频振荡器": "📈",
    "标尺、走带、事件属性的时间格式": "⏱️",
    "在钢琴卷帘的按键上显示音符名称": "🏷️",
    "性能表": "📊",
    "峰值显示设置": "📊",
    "走带": "⏯️",
    "轨道管理器": "📋",
    "轨道编组管理器": "🔗",
    "轨道": "🎚️",
    "此轨道": "🎚️",
    "大时钟": "🕒",
    "转到": "🧭",
    "跳转到": "🧭",
    "效果": "🔌",
}

# Semantic icon rules (monochrome-friendly Windows 11 Emoji Menu glyphs; never uses 🔹 or tiny ↕️/↔️/▶️)
SEMANTIC_RULES: list[tuple[str, str]] = [
    # --- High-priority DAW-specific disambiguation ---
    (r"乐谱|谱表|谱号|notation|score|clef|staff", "🎼"),
    (r"放大|缩小|缩放|zoom", "🔍"),
    (r"低频振荡器|lfo", "📈"),
    (r"性能表|性能|performance|CPU", "📊"),
    (r"走带|transport", "⏯️"),
    (r"转到|跳转|go to|goto", "🧭"),
    (r"锁定|解锁|保护|lock", "🔒"),
    (r"节拍器|预备拍|metronome|pre-?roll", "⏱️"),
    (r"协奏|solo in front", "🎧"),
    (r"平滑寻轨|寻轨|smooth seek|seek", "⏭️"),
    (r"连续卷动|自动卷动|卷动视图|保持连续|continuous scroll|auto-?scroll", "⏩"),
    (r"补全\s*MIDI|chase\s*midi", "🎹"),
    (r"插入的效果|已插入的效果|效果列表|效果链|效果浏览器|效果器|插件|FX|VST|JSFX|AU|CLAP|fx|plugin", "🔌"),
    (r"显示发送|发送列表|路由|母线|发送|接收|侧链|跳线|硬件输出|总线|并行运行|send|receive|routing|bus", "🔀"),
    (r"调度车道|固定车道|接选|车道|comp|lane", "📑"),
    (r"自由摆放|free item", "📐"),
    (r"峰值|频谱|光谱|响度|波形|peak|loudness|spectrum", "📊"),
    (r"ReaConsole|控制台|console", "💻"),
    (r"启动操作|启动时|startup", "🚀"),
    # --- Help / Docs / Shortcuts / Changelog ---
    (r"键盘快捷键|快捷键|鼠标修饰键|修饰键", "⌨️"),
    (r"更新日志|whatsnew|版本说明", "📜"),
    (r"操作列表|动作列表|action list", "📋"),
    (r"最近的操作|recent actions", "🕘"),
    (r"卸载|弹出|unload|eject", "⏏️"),
    (r"通知|提醒|notification", "🔔"),
    (r"超采样|oversamp", "⚡"),
    (r"吸附到调号|调号|key signature", "🧲"),
    (r"可见性|visibility", "👁️"),
    (r"可编辑性|editability|可编辑", "✏️"),

    # --- File / Project / Tabs / Save / Export / Render ---
    (r"新建工程标签|新建标签", "📑"),
    (r"工程另存为|另存为", "💾"),
    (r"保存.*新版本|保存所有|保存.*模板|保存.*快照|保存.*预设|保存|save", "💾"),
    (r"工程模板|轨道模板|模板路径|使用模板|模板|template", "📚"),
    (r"关闭所有|关闭工程|关闭窗口|关闭|close", "❎"),
    (r"导出.*MIDI|导出.*音频|导出|并轨|合并.*导出|export", "📤"),
    (r"导入|加载|打开.*文件|打开|媒体文件|import|load|open", "📂"),
    (r"渲染队列|渲染|冻结|应用.*效果.*片段|render|freeze", "🚀"),
    (r"实时保存|磁盘|disk", "💿"),
    (r"批量.*转换|转换器|转换|convert", "💱"),
    (r"清理|清空|清除|重置|恢复默认|clear|reset", "🧹"),
    (r"资源管理器|访达|文件夹|目录|路径|folder|directory|path", "📁"),
    (r"复制.*时间选区|复制.*选区|复制.*区域|复制|copy", "📋"),
    (r"剪切.*时间选区|剪切.*选区|剪切|cut", "✂️"),
    (r"粘贴|paste", "📝"),
    (r"复写|副本|duplicate", "🖨️"),
    (r"撤销|撤消|undo", "⏪"),
    (r"重做|恢复|redo", "⏩"),
    (r"历史|操作记录|撤销点|history", "⏳"),

    # --- Audio editing / Fades / Split / Phase / Repair ---
    (r"交叉淡变|淡入|淡出|淡变|fade", "🌫️"),
    (r"动态分割|分割|切片|切分|剃刀|修剪|split|trim", "✂️"),
    (r"相位|反相|phase", "🌓"),
    (r"噼啪|咔哒|修复|降噪|去噪", "🩹"),
    (r"微调|摆位|对齐|量化|网格|吸附|snap|grid|quantize", "📐"),
    (r"拉伸标记|拉伸|时间伸缩|速率|变速|stretch", "📏"),
    (r"瞬态|节拍|节奏|tempo|beat", "⚡"),
    (r"频谱|光谱|响度|峰值|波形|校正峰值|平方根|peak|loudness", "📊"),
    (r"增益|音量|声像|摆幅|电平|声道|单声道|立体声|多通道|采样|旋钮|调音|volume|pan|gain", "🎚️"),
    (r"静音|哑音|mute", "🔇"),
    (r"独奏|solo", "🎧"),
    (r"录音|录制|准备录制|准备录音|输入|监听|预卷|record|input|monitor", "🎙️"),
    (r"循环|重复|loop|repeat", "🔁"),
    (r"回放|播放|预览|试听|play|preview", "⏯️"),
    (r"停止|暂停|stop|pause", "⏹️"),

    # --- Tracks / Lanes / Envelopes / Automation / Routing ---
    (r"插入新轨道.*虚拟乐器|虚拟乐器|乐器|音源|合成器|instrument|piano", "🎹"),
    (r"插入新轨道.*多条|多条|批量插入", "➕"),
    (r"插入新轨道|新建轨道|添加轨道|新增|创建新|新建|添加|插入|insert|add|new", "➕"),
    (r"删除|移除|销毁|丢弃|delete|remove", "♻️"),
    (r"轨道高度|高度|height", "📏"),
    (r"锁定|解锁|保护|lock", "🔒"),
    (r"轨道时间基准|时间基准|时间单位|时间码|帧|时钟|延迟|时间|分\s*:\s*秒|秒$|time|bpm", "⏱️"),
    (r"轨道自动化|自动化模式|自动化|包络|曲线|点形状|点|envelope|automation", "📈"),
    (r"轨道图标|图标|icon", "🖼️"),
    (r"轨道颜色|颜色|着色|调色|主题|color|theme", "🎨"),
    (r"轨道布局|布局|停靠|窗口|面板|界面|视图|显示|隐藏|缩进|浮动|view|window|dock|show|hide|layout", "🪟"),
    (r"胶合|波纹|聚合|编组|分组|媒体.*组|剃刀编辑组|group|glue|ripple", "🔗"),
    (r"轨道|通道|母线|发送|接收|路由|侧链|跳线|硬件输出|总线|track|bus|send|receive|routing", "🔀"),
    (r"容器|container", "📦"),
    (r"自由摆放|车道|调度|片段|分组排列|有序排列|解散|空对象|媒体|lane|item|media", "🗂️"),
    (r"评级|标记|书签|区域|区间|小节|marker|region", "🚩"),

    # --- MIDI / Pitch / Notes / CC / Notation ---
    (r"乐谱|谱表|谱号|动态|力度记号|notation|score|clef|staff", "🎼"),
    (r"MIDI.*学习|OSC.*学习|映射学习|学习|控制器|CC|PC|midi", "🎛️"),
    (r"音符|音高|音阶|和弦|移调|力度|延音|钢琴|note|pitch|scale|chord", "🎵"),

    # --- FX / Plugins / Chain / Preset / Offline ---
    (r"离线|绕过|旁通|禁用|不活跃|停用|offline|bypass|disable", "🚫"),
    (r"在线|启用|激活|开启|允许|强制使用|enable|online|active", "✅"),
    (r"效果链|效果器|插件|FX|VST|JSFX|AU|CLAP|参数|调制|链路|fx|plugin", "🔌"),
    (r"算法|重采样|平衡|音色|缓冲|性能|预回声|处理器|CPU", "⚙️"),
    (r"预设|快照|配置|选项|偏好|设置|preset|option|setting|pref", "⚙️"),

    # --- Media Explorer / Database / Search / Metadata ---
    (r"搜索|查找|筛选|过滤|匹配|search|find|filter", "🔎"),
    (r"元数据|标签|注释|备注|信息|属性|详情|统计|名称|name|info|prop", "🏷️"),
    (r"数据库|索引|刷新|重新扫描|扫描|refresh|scan", "🔄"),
    (r"列|排序|升序|降序|列表|list|sort", "📋"),

    # --- Video / Script / SWS / Misc ---
    (r"视频|字幕|画面|分辨率|video", "🎞️"),
    (r"脚本|ReaScript|操作|宏|扩展|SWS|script|macro|extension", "🧩"),
    (r"帮助|关于|说明|文档|提示|警告|help|about", "ℹ️"),
    (r"仅|只|全部|所有|全选|反选|选择|选中|选区|select", "☑️"),
    (r"自动|智能|auto", "✨"),
    (r"自定义|编辑|修改|重命名|edit|rename|custom", "✏️"),
    (r"移动|上移|下移|前置|后置|末尾|顶部|底部|第 1|move|scroll", "🔄"),
    (r"放大|缩小|缩放|zoom", "🔍"),
    (r"固定|置顶|锚定|pin", "📌"),
    (r"网络|同步|链接|外部|连接|sync|connect|link", "🔗"),
    (r"监视|查看|检查|watch|inspect", "👁️"),
]

COMPILED_RULES = [(re.compile(pat, re.IGNORECASE), glyph) for pat, glyph in SEMANTIC_RULES]

# Section fallbacks — ALL clean monochrome-friendly glyphs (ZERO 🔹!)
SECTION_FALLBACKS: dict[str, str] = {
    "[common]": "📋",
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
    "[midi_menu]": "🎹",
    "[midi_tracklist]": "🎹",
    "[undoinfo]": "⏳",
    "[undohist]": "⏳",
    "[sws_ext_menu]": "🧩",
    "[sws_menu]": "🧩",
    "[wavcfg]": "🎚️",
    "[envmenu]": "📈",
    "[env]": "📈",
    "[sendmenu]": "🔀",
    "[transport_menu]": "⏱️",
    "[tracklistmenu]": "🎚️",
    "[customizemenu]": "⚙️",
    "[menus]": "📋",
    "[menu]": "📋",
    "[MENU_323]": "🔗",
    "[MENU_349]": "🛠️",
    "[toolbar]": "🛠️",
    "[track]": "🎚️",
    "[video]": "🎞️",
    "[projbay]": "📦",
    "[regmgr]": "🚩",
    "[misc]": "📋",
}

# Exact translations for key untranslated UI/menu strings (including user screenshots!)
EXACT_TRANSLATIONS: dict[str, str] = {
    "Snap to key signature": "吸附到调号",
    "Snap to key signature enabled": "已启用吸附到调号",
    "Toggle snap to key signature": "切换吸附到调号",
    "Selection is linked to visibility": "选择与可见性联动",
    "Selection is linked to editability": "选择与可编辑性联动",
    "Make secondary items editable by default": "默认让次要对象可编辑",
    "Avoid setting MIDI items on other tracks editable": "避免将其他轨道上的对象设为可编辑",
    "Avoid setting MIDI items on non-playing track lanes visible": "避免将未播放轨道车道设为可见",
    "Mode: Piano Roll": "模式：钢琴卷帘",
    "Mode: piano roll": "模式：钢琴卷帘",
    "Mode: Notation": "模式：乐谱视图",
    "Mode: musical notation": "模式：乐谱视图",
    "Mode: Named Notes": "模式：命名音符",
    "Mode: named notes": "模式：命名音符",
    "Mode: Event List": "模式：事件列表",
    "Mode: event list": "模式：事件列表",
    "View: Scroll vertically (MIDI relative/mousewheel)": "视图：垂直滚动（MIDI 相对或鼠标滚轮）",
    "View: Scroll vertically reversed (MIDI relative/mousewheel)": "视图：垂直反向滚动（MIDI 相对或鼠标滚轮）",
    "View: Scroll horizontally (MIDI relative/mousewheel)": "视图：水平滚动（MIDI 相对或鼠标滚轮）",
    "View: Scroll horizontally reversed (MIDI relative/mousewheel)": "视图：水平反向滚动（MIDI 相对或鼠标滚轮）",
    "View: Zoom vertically (MIDI relative/mousewheel)": "视图：垂直缩放（MIDI 相对或鼠标滚轮）",
    "View: Zoom vertically reversed (MIDI relative/mousewheel)": "视图：垂直反向缩放（MIDI 相对或鼠标滚轮）",
    "View: Zoom horizontally (MIDI relative/mousewheel)": "视图：水平缩放（MIDI 相对或鼠标滚轮）",
    "View: Zoom horizontally reversed (MIDI relative/mousewheel)": "视图：水平反向缩放（MIDI 相对或鼠标滚轮）",
    "Connect": "连接",
    "Disconnect": "断开连接",
    "Show plugin list": "显示插件列表",
    "In Toolbar Docker": "在工具栏停靠坞中",
    "At main toolbar": "在主工具栏处",
    "Position toolbar": "定位工具栏",
    "Floating": "浮动",
    "In MIDI Editor": "在 MIDI 编辑器中",
    "Customize toolbar...": "自定义工具栏……",
    "Open toolbar": "打开工具栏",
    "Close toolbar": "关闭工具栏",
    "Image icon": "图像图标",
    "Text icon, default tooltip": "文本图标，默认提示",
    "Text icon": "文本图标",
    "Text double-wide icon, default tooltip": "双宽文本图标，默认提示",
    "Text double-wide icon": "双宽文本图标",
    "Retitle menu": "重命名菜单",
    "Show action list...": "显示操作列表……",
    "Show recent actions": "显示最近的操作",
    "Hide lane": "隐藏通道",
    "Clear lane": "清空通道",
    "Lanes with events": "包含事件的通道",
    "Set lane (lanes with events)": "设为通道（含事件）",
    "Set lane": "设为通道",
    "Edit Note Name": "编辑音符名称",
    "Edit CC Lane Name": "编辑 CC 通道名称",
    "Select touched notes": "选中触碰的音符",
    "Remove loop points": "移除循环点",
    "Edit clef": "编辑谱号",
    "Options: MIDI track list selection is linked to editability": "选项：MIDI 轨道列表选择与可编辑性联动",
    "Options: MIDI track list selection is linked to visibility": "选项：MIDI 轨道列表选择与可见性联动",
    "Options: Avoid setting MIDI items on other tracks editable": "选项：避免将其他轨道上的 MIDI 对象设为可编辑",
    "Options: Avoid setting MIDI items on non-playing track lanes visible": "选项：避免将未播放轨道车道上的 MIDI 对象设为可见",
    "Options: Make secondary items editable by default": "选项：默认让次要对象可编辑",
}

# Prefix & phrase translator for remaining untranslated [midi_actions] entries
ACTION_PREFIX_MAP: list[tuple[str, str]] = [
    ("Edit: ", "编辑："),
    ("View: ", "视图："),
    ("Options: ", "选项："),
    ("Navigate: ", "导航："),
    ("Contents: ", "内容："),
    ("Mode: ", "模式："),
    ("Notation: ", "乐谱："),
    ("Grid: ", "网格："),
    ("File: ", "文件："),
    ("Filter: ", "筛选："),
    ("Quantize: ", "量化："),
    ("Channel: ", "通道："),
    ("CC: ", "CC："),
    ("Transport: ", "走带："),
    ("Timebase: ", "时间基准："),
    ("Insert ", "插入"),
    ("Select ", "选择"),
    ("Unselect ", "取消选择"),
    ("Delete ", "删除"),
    ("Set ", "设置"),
    ("Toggle ", "切换"),
    ("Move ", "移动"),
    ("Copy ", "复制"),
    ("Cut ", "剪切"),
    ("Paste ", "粘贴"),
    ("Show ", "显示"),
    ("Hide ", "隐藏"),
    ("Zoom ", "缩放"),
    ("Scroll ", "滚动"),
    ("Split ", "分割"),
    ("Join ", "合并"),
    ("Mute ", "静音"),
    ("Unmute ", "取消静音"),
    ("Un-mute ", "取消静音"),
    ("Lengthen ", "延长"),
    ("Shorten ", "缩短"),
    ("Invert ", "反转"),
    ("Transpose ", "移调"),
    ("Quantize ", "量化"),
    ("Humanize ", "人性化"),
    ("Close ", "关闭"),
    ("Open ", "打开"),
    ("Activate ", "激活"),
    ("Switch ", "切换"),
    ("Cycle ", "循环切换"),
    ("Pass through ", "透传"),
    ("Increase ", "增加"),
    ("Decrease ", "减少"),
    ("Reset ", "重置"),
    ("Clear ", "清除"),
    ("Load ", "加载"),
    ("Save ", "保存"),
    ("Export ", "导出"),
    ("Import ", "导入"),
    ("Preview ", "预览"),
    ("Add ", "添加"),
    ("Remove ", "移除"),
    ("Rename ", "重命名"),
    ("Reverse ", "反转"),
    ("Step ", "步进"),
]

PHRASE_REPLACERS: list[tuple[re.Pattern[str], str]] = [
    (re.compile(r"\(MIDI relative/mousewheel\)", re.I), "（MIDI 相对或鼠标滚轮）"),
    (re.compile(r"\(MIDI CC relative/mousewheel\)", re.I), "（MIDI CC 相对或鼠标滚轮）"),
    (re.compile(r"\(toggle\)", re.I), "（开关）"),
    (re.compile(r"\(when snap is enabled\)", re.I), "（启用吸附时）"),
    (re.compile(r"\(when preview is enabled\)", re.I), "（启用预览时）"),
    (re.compile(r"\bMIDI editor\b", re.I), "MIDI 编辑器"),
    (re.compile(r"\bpiano roll\b", re.I), "钢琴卷帘"),
    (re.compile(r"\bmusical notation\b", re.I), "乐谱视图"),
    (re.compile(r"\bnotation view\b", re.I), "乐谱视图"),
    (re.compile(r"\bevent list\b", re.I), "事件列表"),
    (re.compile(r"\bnamed notes\b", re.I), "命名音符"),
    (re.compile(r"\bmouse cursor\b", re.I), "鼠标光标"),
    (re.compile(r"\bedit cursor\b", re.I), "编辑光标"),
    (re.compile(r"\bplay cursor\b", re.I), "播放光标"),
    (re.compile(r"\btime selection\b", re.I), "时间选区"),
    (re.compile(r"\bloop points\b", re.I), "循环点"),
    (re.compile(r"\bactive media item\b", re.I), "活动媒体对象"),
    (re.compile(r"\bmedia item\b", re.I), "媒体对象"),
    (re.compile(r"\bactive take\b", re.I), "活动片段"),
    (re.compile(r"\bnext media item\b", re.I), "下一个媒体对象"),
    (re.compile(r"\bprevious media item\b", re.I), "上一个媒体对象"),
    (re.compile(r"\bkey signature\b", re.I), "调号"),
    (re.compile(r"\btime signature\b", re.I), "拍号"),
    (re.compile(r"\bcolor map\b", re.I), "颜色映射"),
    (re.compile(r"\bCC lane\b", re.I), "CC 通道"),
    (re.compile(r"\bvelocity handles\b", re.I), "力度柄"),
    (re.compile(r"\bvelocity numbers\b", re.I), "力度数值"),
    (re.compile(r"\bnote names\b", re.I), "音符名称"),
    (re.compile(r"\bnote rows\b", re.I), "音符行"),
    (re.compile(r"\bnote row\b", re.I), "音符行"),
    (re.compile(r"\bnote lengths\b", re.I), "音符长度"),
    (re.compile(r"\bnote length\b", re.I), "音符长度"),
    (re.compile(r"\bnote ends\b", re.I), "音符尾部"),
    (re.compile(r"\bnote starts\b", re.I), "音符起点"),
    (re.compile(r"\bnote position\b", re.I), "音符位置"),
    (re.compile(r"\bselected notes\b", re.I), "已选音符"),
    (re.compile(r"\bselected events\b", re.I), "已选事件"),
    (re.compile(r"\bselected CC events\b", re.I), "已选 CC 事件"),
    (re.compile(r"\ball notes\b", re.I), "全部音符"),
    (re.compile(r"\ball events\b", re.I), "全部事件"),
    (re.compile(r"\bgrid size\b", re.I), "网格尺寸"),
    (re.compile(r"\bgrid\b", re.I), "网格"),
    (re.compile(r"\bvertically reversed\b", re.I), "垂直反向"),
    (re.compile(r"\bhorizontally reversed\b", re.I), "水平反向"),
    (re.compile(r"\bvertically\b", re.I), "垂直"),
    (re.compile(r"\bhorizontally\b", re.I), "水平"),
    (re.compile(r"\bsemitone\b", re.I), "半音"),
    (re.compile(r"\boctave\b", re.I), "八度"),
    (re.compile(r"\bchannel\b", re.I), "通道"),
    (re.compile(r"\bvelocity\b", re.I), "力度"),
    (re.compile(r"\bpitch\b", re.I), "音高"),
    (re.compile(r"\bnotes\b", re.I), "音符"),
    (re.compile(r"\bnote\b", re.I), "音符"),
    (re.compile(r"\bevents\b", re.I), "事件"),
    (re.compile(r"\bevent\b", re.I), "事件"),
    (re.compile(r"\btracks\b", re.I), "轨道"),
    (re.compile(r"\btrack\b", re.I), "轨道"),
    (re.compile(r"\bmeasures\b", re.I), "小节"),
    (re.compile(r"\bmeasure\b", re.I), "小节"),
    (re.compile(r"\bbeats\b", re.I), "拍"),
    (re.compile(r"\bbeat\b", re.I), "拍"),
    (re.compile(r"\bto the left\b", re.I), "向左"),
    (re.compile(r"\bto the right\b", re.I), "向右"),
    (re.compile(r"\bup\b", re.I), "向上"),
    (re.compile(r"\bdown\b", re.I), "向下"),
    (re.compile(r"\bleft\b", re.I), "左"),
    (re.compile(r"\bright\b", re.I), "右"),
    (re.compile(r"\bnext\b", re.I), "下一个"),
    (re.compile(r"\bprevious\b", re.I), "上一个"),
    (re.compile(r"\bstart of\b", re.I), "起点："),
    (re.compile(r"\bend of\b", re.I), "终点："),
    (re.compile(r"\bat\b", re.I), "在"),
    (re.compile(r"\bfrom file\b", re.I), "从文件"),
    (re.compile(r"\bto file\b", re.I), "到文件"),
    (re.compile(r"\bdefault\b", re.I), "默认"),
    (re.compile(r"\bsnap\b", re.I), "吸附"),
    (re.compile(r"\bzoom\b", re.I), "缩放"),
    (re.compile(r"\bscroll\b", re.I), "滚动"),
    (re.compile(r"\bin\b", re.I), "于"),
    (re.compile(r"\bon\b", re.I), "于"),
    (re.compile(r"\bby\b", re.I), "按"),
]


def normalize_label(text: str) -> str:
    s = text.split("\t", 1)[0].split("\\t", 1)[0].strip()
    s = re.sub(r"\s*\(&[A-Za-z0-9]\)", "", s)
    s = re.sub(r"[…\.]+$", "", s).strip()
    return s


def strip_parenthetical(text: str) -> str:
    s = normalize_label(text)
    s = re.sub(r"（[^）]*）", "", s)
    s = re.sub(r"\([^)]*\)", "", s)
    return s.strip()


def has_leading_icon(val: str) -> bool:
    if not val or val.startswith("\u3000\u3000") or val.startswith("🔹"):
        return False
    if "  " in val[:8]:
        prefix = val.split("  ", 1)[0]
        if prefix and ord(prefix[0]) > 127 and not ("\u4e00" <= prefix[0] <= "\u9fff"):
            return True
    return False


def extract_existing_icon(val: str) -> tuple[str, str] | None:
    if not has_leading_icon(val):
        return None
    prefix, rest = val.split("  ", 1)
    return prefix, rest


def pick_icon(section: str, label: str, existing_map: dict[str, str]) -> str:
    norm = normalize_label(label)
    if norm in EXACT_ICON_OVERRIDES:
        return EXACT_ICON_OVERRIDES[norm]
    core = strip_parenthetical(label)
    if core in EXACT_ICON_OVERRIDES:
        return EXACT_ICON_OVERRIDES[core]
    if norm in existing_map and existing_map[norm] not in BAD_GLYPHS:
        return existing_map[norm]
    match_target = core if core else norm
    for rx, glyph in COMPILED_RULES:
        if rx.search(match_target):
            return glyph
    if section.lower().startswith("[midi_menu_"):
        return "🎼"
    return SECTION_FALLBACKS.get(section, "📋")


def translate_midi_action(en: str) -> str:
    if en in EXACT_TRANSLATIONS:
        return EXACT_TRANSLATIONS[en]
    s = en
    for pref, zh in ACTION_PREFIX_MAP:
        if s.startswith(pref):
            s = zh + s[len(pref):]
            break
    for rx, repl in PHRASE_REPLACERS:
        s = rx.sub(repl, s)
    s = re.sub(r"\s{2,}", " ", s).strip()
    return s


def is_menu_section(sec: str) -> bool:
    low = sec.lower()
    if re.match(r"^\[(?:[a-z0-9_]+_)?menu_\d+\]$", low):
        return True
    return low in (
        "[menus]", "[menu]", "[envmenu]", "[explorer_menu]", "[fxmenu]",
        "[midi_menu]", "[recmenu]", "[sendmenu]", "[sws_ext_menu]",
        "[sws_menu]", "[tracklistmenu]", "[transport_menu]",
        "[midi_tracklist]",
    )


def extract_section_name(line: str) -> str | None:
    m = re.match(r"^(\[[^\]]+\])", line)
    return m.group(1) if m else None


# Top-level menu bar headers (should NOT have icons)
TOP_LEVEL_MENU_BAR_LABELS: set[str] = {
    "文件", "编辑", "视图", "插入", "对象", "轨道", "选项", "操作", "扩展", "帮助",
    "导航", "内容", "窗口", "File", "Edit", "View", "Insert", "Item", "Track",
    "Options", "Actions", "Extensions", "Help", "Navigate", "Contents",
}


# Specific [common] keys that appear directly in REAPER's Main / MIDI Editor menus without icons
COMMON_MENU_KEYS_NEEDING_ICON: set[str] = {
    "A0CB20A955DAF552",  # 显示操作列表……
    "593D5AC384550ADA",  # 显示最近的操作
    "175035DDC5DCABA9",  # Snap to key signature -> 吸附到调号
    "28F5FFE3341FF670",  # Snap to key signature enabled -> 已启用吸附到调号
    "321684ACEE9D0E75",  # Selection is linked to visibility
    "6B715267FFEB9F05",  # Selection is linked to editability
    "FDADCA59F6C3539B",  # Make secondary items editable by default
    "A55C410D8D206824",  # Avoid setting MIDI items on other tracks editable
    "82572EDC8333D300",  # Avoid setting MIDI items on non-playing track lanes visible
    "FC08989D53C1D223",  # 显示 MIDI 轨道控制面板
    "257731EBCA5EBF0E",  # 显示网格
    "8BD3DE8B5B83C01C",  # 吸附到网格
    "94D8EC714ED10E14",  # 启用同步
    "1589D28CD62A7BF0",  # 同步设置……
    "648DC6218B71EAE3",  # 设定轨道图标……
    "2A155A1A970AC2FE",  # 自定义颜色……
    "639DD13915D0BDD2",  # 默认颜色
    "27450F3A019ACFE8",  # 同一个随机颜色
    "AB902561E815401D",  # 随机颜色
}

# Skip adding icons to menu bar titles, placeholders, dialog prompts, or pure symbols
def should_skip_menu_icon(label: str) -> bool:
    s = label.strip()
    if not s:
        return True
    if s.startswith("&") or s.startswith("<") or s.startswith("["):
        return True
    if s.endswith("：") or s.endswith(":"):
        return True
    if "\\r\\n" in s or "\\n" in s:
        return True
    clean_no_acc = re.sub(r"\s*\(&[A-Za-z0-9]\)", "", s).strip()
    if clean_no_acc in TOP_LEVEL_MENU_BAR_LABELS:
        return True
    if len(s) <= 1:
        return True
    return False


def align_prefixes(lines: list[str], existing_map: dict[str, str]) -> list[str]:
    """Only change icon prefixes. Preserve every label, shortcut and line ending."""
    section = ""
    output = []
    for line in lines:
        section = extract_section_name(line) or section
        if re.match(r"^[0-9A-Fa-f]{16}=", line):
            line = line.replace(r"\n〰️  ", r"\n📍  ")
        match = re.match(r"^([0-9A-Fa-f]{16}=)([^\s]{1,8})( +)", line)
        if match:
            key, icon, gap = match.groups()
            label = line[match.end():]
            if icon in UNEVEN_GLYPHS:
                icon = "📍" if label.startswith("起点偏移") else pick_icon(section, label, existing_map)
                line = key + icon + "  " + label
            elif len(gap) != 2 and re.fullmatch(r"[\U0001F000-\U0001FAFF\u2300-\u27BF]\ufe0f?", icon):
                if is_menu_section(section) or section == "[common]":
                    line = key + icon + "  " + label
        output.append(line)
    return output


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--align-only", action="store_true", help="只修正图标前缀，保留菜单翻译和快捷键")
    args = parser.parse_args()
    if not LANGPACK_PATH.exists():
        print(f"ERROR: LangPack not found: {LANGPACK_PATH}", file=sys.stderr)
        return 1

    raw = LANGPACK_PATH.read_bytes().decode("utf-8")
    lines = raw.splitlines(keepends=True)

    # 1. Collect existing clean icons (excluding 🔹) AND [common] active values
    existing_map: dict[str, str] = {}
    common_active: dict[str, str] = {}
    cur_sec = ""
    for line in lines:
        s = line.rstrip("\r\n")
        sn = extract_section_name(s)
        if sn:
            cur_sec = sn
            continue
        if "=" not in s or s.startswith(";"):
            continue
        k, val = s.split("=", 1)
        if cur_sec == "[common]" and len(k) == 16:
            common_active[k] = val
        got = extract_existing_icon(val)
        if got:
            glyph, rest = got
            norm = normalize_label(rest)
            if norm and norm not in existing_map and glyph not in BAD_GLYPHS:
                existing_map[norm] = glyph

    aligned = align_prefixes(lines, existing_map)
    if args.align_only and aligned == lines:
        print("No icon changes")
        return 0

    # 2. Timestamped backup
    ts = datetime.datetime.now().strftime("%Y%m%d-%H%M%S")
    backup_dir = BACKUP_ROOT / f"langpack-icons-{ts}"
    backup_dir.mkdir(parents=True, exist_ok=True)
    backup_file = backup_dir / LANGPACK_PATH.name
    shutil.copy2(LANGPACK_PATH, backup_file)

    if args.align_only:
        temp = backup_dir / "aligned.tmp"
        temp.write_bytes("".join(aligned).encode("utf-8"))
        temp.replace(LANGPACK_PATH)
        print(f"Backup saved: {backup_file}")
        print(f"Updated prefixes: {sum(a != b for a, b in zip(lines, aligned))}")
        return 0

    # 3. Process every line
    section = ""
    stats: Counter[str] = Counter()
    out_lines: list[str] = []

    for line in lines:
        nl = "\r\n" if line.endswith("\r\n") else ("\n" if line.endswith("\n") else "")
        body = line[:-len(nl)] if nl else line

        sn = extract_section_name(body)
        if sn:
            section = sn
            out_lines.append(line)
            continue

        # 3A. Commented-out entries (;HASH=... or ;^HASH=...)
        if body.startswith(";") and "=" in body:
            is_opt = body.startswith(";^")
            inner = body[2:] if is_opt else body[1:]
            k, v = inner.split("=", 1)
            is_hash = (len(k) == 16 and all(c in "0123456789ABCDEF" for c in k))
            if is_hash:
                # Exact known untranslated entries
                if v in EXACT_TRANSLATIONS:
                    zh = EXACT_TRANSLATIONS[v]
                    if section == "[midi_actions]":
                        out_lines.append(f"{k}={zh} |||||| {v}{nl}")
                        stats["midi_actions_exact"] += 1
                    elif is_menu_section(section) or k in COMMON_MENU_KEYS_NEEDING_ICON:
                        if not should_skip_menu_icon(zh):
                            g = pick_icon(section, zh, existing_map)
                            out_lines.append(f"{k}={g}  {zh}{nl}")
                        else:
                            out_lines.append(f"{k}={zh}{nl}")
                        stats["menu_translated"] += 1
                    else:
                        out_lines.append(f"{k}={zh}{nl}")
                        stats["common_translated"] += 1
                    continue

                # Untranslated [midi_actions]
                if section == "[midi_actions]" and not is_opt and v and not v.startswith("<"):
                    zh = translate_midi_action(v)
                    if zh != v:
                        out_lines.append(f"{k}={zh} |||||| {v}{nl}")
                        stats["midi_actions_auto"] += 1
                        continue

                # Inside ANY menu section:
                if is_menu_section(section) and not should_skip_menu_icon(v):
                    if is_opt:
                        # Inherits from [common]: if [common] already has translation+icon, keep inherited;
                        # if [common] has Chinese WITHOUT icon, override in this menu WITH icon;
                        # if [common] doesn't have it at all, translate + icon right here!
                        cval = common_active.get(k)
                        if cval:
                            if not has_leading_icon(cval) and not should_skip_menu_icon(cval):
                                g = pick_icon(section, cval, existing_map)
                                out_lines.append(f"{k}={g}  {cval}{nl}")
                                stats["menu_inherited_icon_added"] += 1
                                continue
                        else:
                            zh = translate_midi_action(v)
                            g = pick_icon(section, zh, existing_map)
                            out_lines.append(f"{k}={g}  {zh}{nl}")
                            stats["menu_opt_translated"] += 1
                            continue
                    else:
                        zh = translate_midi_action(v)
                        g = pick_icon(section, zh, existing_map)
                        out_lines.append(f"{k}={g}  {zh}{nl}")
                        stats["menu_sec_translated"] += 1
                        continue

            out_lines.append(line)
            continue

        # 3B. Active entries (HASH=Value)
        if "=" in body:
            key, val = body.split("=", 1)

            # Remove accidental icon from [DLG_*] dialog controls we added on previous pass
            if section.startswith("[DLG_") and key in COMMON_MENU_KEYS_NEEDING_ICON and has_leading_icon(val):
                _, rest = val.split("  ", 1)
                out_lines.append(f"{key}={rest}{nl}")
                stats["dlg_icon_cleaned"] += 1
                continue

            # Replace \u3000\u3000 placeholder
            if val.startswith("\u3000\u3000"):
                label = val[2:]
                glyph = pick_icon(section, label, existing_map)
                out_lines.append(f"{key}={glyph}  {label}{nl}")
                stats["filled_ideographic_space"] += 1
                continue

            # Replace monochrome-broken 🔹 placeholder
            if val.startswith("🔹  "):
                label = val[3:]
                glyph = pick_icon(section, label, existing_map)
                out_lines.append(f"{key}={glyph}  {label}{nl}")
                stats["replaced_diamond"] += 1
                continue

            # Replace absurd/tiny existing icons or apply exact overrides on menu/common entries
            if (is_menu_section(section) or section == "[common]") and has_leading_icon(val):
                old_glyph, rest = val.split("  ", 1)
                norm_rest = normalize_label(rest)
                core_rest = strip_parenthetical(rest)
                override = EXACT_ICON_OVERRIDES.get(norm_rest) or EXACT_ICON_OVERRIDES.get(core_rest)
                if override and override != old_glyph:
                    out_lines.append(f"{key}={override}  {rest}{nl}")
                    stats["replaced_override"] += 1
                    continue
                if old_glyph in BAD_GLYPHS:
                    new_glyph = pick_icon(section, rest, existing_map)
                    if new_glyph != old_glyph:
                        out_lines.append(f"{key}={new_glyph}  {rest}{nl}")
                        stats["replaced_bad_glyph"] += 1
                        continue

            # Add icons to targeted [common] menu keys and all menu sections missing icons
            if not has_leading_icon(val):
                if (section == "[common]" and key in COMMON_MENU_KEYS_NEEDING_ICON) or (
                    is_menu_section(section) and not should_skip_menu_icon(val)
                ):
                    if section == "[menus]" and len(val) <= 4 and not any(ch in val for ch in "…."):
                        out_lines.append(line)
                        continue
                    glyph = pick_icon(section, val, existing_map)
                    out_lines.append(f"{key}={glyph}  {val}{nl}")
                    stats["added_missing_icon"] += 1
                    continue

        out_lines.append(line)

    LANGPACK_PATH.write_bytes("".join(align_prefixes(out_lines, existing_map)).encode("utf-8"))

    # 4. Verify
    verify_lines = LANGPACK_PATH.read_text(encoding="utf-8").splitlines()
    rem_space = sum(1 for l in verify_lines if "=" in l and not l.startswith(";") and l.split("=", 1)[1].startswith("\u3000\u3000"))
    rem_diamond = sum(1 for l in verify_lines if "=" in l and not l.startswith(";") and l.split("=", 1)[1].startswith("🔹"))

    print(f"Backup saved : {backup_file}")
    print(f"Stats        : {dict(stats)}")
    print(f"Remaining \\u3000\\u3000: {rem_space}, Remaining 🔹: {rem_diamond}")
    return 0 if (rem_space == 0 and rem_diamond == 0) else 2


if __name__ == "__main__":
    raise SystemExit(main())
