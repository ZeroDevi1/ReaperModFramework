# Reaper Mod Framework

Reaper Mod Framework（RMF）是运行在 Windows x64 版 REAPER 中的 C++20 原生扩展。它把和弦轨、MIDI 乐句、表情包络、演奏法、总谱和区域编排放进同一个工程工作流。所有 Mod 编入一份 `reaper_mod_framework.dll`，可在设置中分别开关，也可在构建时只选需要的模块。

目标环境为 REAPER 7.x x64。仓库原有基线为 7.83，随附 SDK 头文件来自 7.86。部分 MIDI 通道依赖 `reaper_midi.dll` 内部接口，升级宿主后需要重新确认兼容性。当前新增功能尚未在 REAPER 中验收。

## 快速开始

1. 安装 Python 3.10 或更高版本、Visual Studio C++ x64 工具链和 Windows SDK。
2. 在仓库根目录执行 `python .\build.py`，生成 `dist\reaper_mod_framework.dll`。
3. 保存工程并退出 REAPER。
4. 执行 `.\scripts\install.ps1`，将 DLL 复制到 `%APPDATA%\REAPER\UserPlugins\`。
5. 启动 REAPER，在 **Extensions → ReaperModFramework** 中打开设置或选择动作。在 Action List 搜索 `RMF` 绑定快捷键。

便携安装请使用 REAPER 的资源目录。下面各命令可按需单独执行。

```powershell
# 仅构建一组协同工作的 Mod
python .\build.py --mods chord-track chord-follow scale-assistant global-tracks

# 编译时移除日志与健康报告写入
python .\build.py --no-log

# 同时生成发布压缩包
python .\build.py --release-zip v0.1.0

# 在便携版资源目录安装，并关闭运行时日志
.\scripts\install.ps1 -ReaperResourceDir 'D:\REAPER' -NoLog

# 退出宿主后卸载，默认保留设置
.\scripts\uninstall.ps1
```

便携版卸载也要传入同一个 `-ReaperResourceDir`。添加 `-PurgeState` 会删除 RMF 的 INI、日志和健康报告。**使用过智能编辑预设时，卸载前先执行「恢复鼠标设置」**。鼠标修饰键由 REAPER 持久化，删除 DLL 不会自动恢复。

## 模块一览

| 模块 | 入口与用途 |
| --- | --- |
| [smart-editing](mods/smart-editing/) | 在智能编辑菜单切换 Studio One 或 Cubase 风格的鼠标操作，恢复原分配。 |
| [item-edge-smart-loop](mods/item-edge-smart-loop/) | 在编排视图片段右边缘区分上下半区：上半区拖拽循环，下半区拖拽延长留白，避让原生淡出角手柄。 |
| [aux-send-workflow](mods/aux-send-workflow/) | 在原生 FX Browser `Alt+拖拽` 插件到轨道，或从轨道/通道菜单一步新建 Aux 效果轨、自动 100% Wet 并建立发送。 |
| [channel-fx-strip](mods/channel-fx-strip/) | 在 F3 调音台内双击轨道名称/空白区，紧贴该轨右缘滑出原生主题硬件微视图抽屉并将后续轨道真实推挤至抽屉右侧交互（顶栏 FX 胶囊导航、EQ/压缩器微视图、拆分器拓扑与可折叠 Pro Tools 纵向 Sends 槽，随 F3 同步收起）。 |
| [phrase-editing](mods/phrase-editing/) | 从 Item 菜单复制、重复、拆分、拉伸和移调 MIDI 乐句，单独复制表情。 |
| [piano-roll-envelope](mods/piano-roll-envelope/) | 从原生 CC 下拉菜单绑定轨道或 FX 包络，支持画笔、直线、抛物线、周期曲线、擦除与 CC 转稀疏包络。 |
| [expression-map](mods/expression-map/) | 在 Bank/Program 通道编辑演奏法，支持紧凑单行色块切段/拖移边界与泳道矩阵，兼容 `.expressionmap` 与 `.reabank`。 |
| [chord-track](mods/chord-track/) | 在和弦工作台创建受管轨道，以原生 Item 编排和弦，识别选中音符、生成 MIDI、设置转位和 Drop-2。 |
| [chord-follow](mods/chord-follow/) | 按和弦时间线离线改写音符，支持平行移调、和弦音匹配、声部连接、低音和旋律跟随。 |
| [scale-assistant](mods/scale-assistant/) | 在钢琴卷帘显示主音、调内音和音级，跟随和弦轨，吸附选中音符或选择调外音。 |
| [global-tracks](mods/global-tracks/) | 在 MIDI 标尺显示和弦与标记、区域，或切换为速度、拍号与调性变化。 |
| [track-inspector](mods/track-inspector/) | 从轨道面板或混音器菜单设置播放偏移、整轨移调，访问 FX 链、输入、发送与输出。 |
| [arranger-track](mods/arranger-track/) | 以原生 Region 为乐段，循环试听、追加副本、交换相邻乐段或指定编曲顺序。 |
| [midi-inspector](mods/midi-inspector/) | 嵌入钢琴卷帘右侧与原生轨道列表同槽切换的 REAPER 原生中性风 MIDI 检查器（左侧琴键零闪烁、原生分隔条拖拽调宽、支持一键弹出/收回独立可停靠窗），提供时值量化（强度/摇摆）、和弦轨联动音阶吸附、Cubase 16 风格 MIDI 扫弦（起音/尾音强度、斜率、对齐、固定尾音、交替扫弦与力度斜率）、实时力度、连奏移调及一键幽灵音符。 |
| [midi-visibility-panel](mods/midi-visibility-panel/) | 将原生 MIDI Track List 停靠到左侧并与检查器协同布局，提供一键只读幽灵音符开关与网格精度菜单。 |
| [piano-roll-default-zoom](mods/piano-roll-default-zoom/) | 打开钢琴卷帘后按编辑光标附近的常见音符时值和多轨音域调整缩放。长片段聚焦当前乐句，超宽音域优先显示音符密集区。手动操作停止校正，共编切轨保留缩放。 |
| [score-sync](mods/score-sync/) | 在原生乐谱视图内显示多轨垂直总谱，支持 MuseScore 和 MusicXML 导入。 |
| [audio-tempo-sync](mods/audio-tempo-sync/) | 为音频对象设置节拍时间基准与变速拉伸，使音频随工程速度变化。 |
| [instrument-quick-open](mods/instrument-quick-open/) | 查找并开关当前轨、MIDI 发送目标或父文件夹上的音源窗口。 |
| [studio-one-import](mods/studio-one-import/) | 导入 `.song` 和 `.dawproject` 中的轨道、音频、MIDI、速度、标记及和弦等数据。插件和音色恢复取决于本机资源。 |
| [dialog-table-autofit](mods/dialog-table-autofit/) | 按表头和内容调整原生列表列宽，记忆手动调整结果。 |
| [menu-icon-polish](mods/menu-icon-polish/) | 为主窗口和 MIDI 编辑器的原生弹出菜单补全图标，按菜单字体和 DPI 统一图标列宽。 |

## 编辑工作流

### 智能编辑

首次加载不会改写鼠标设置。选择预设后，修改作用于 REAPER 全局 Mouse Modifiers。原生 Item 上下半区规则也适用于 MIDI Item 的编排视图。下半区命中取决于 REAPER 的轨道高度与分区偏好。

| 左键拖动区域 | Studio One | Cubase |
| --- | --- | --- |
| Item 上半区 | 时间选择 | Razor Edit 区域选择 |
| Item 下半区 | 移动对象 | 移动对象 |
| Item 边缘 | 裁剪，Alt 拉伸 | 裁剪，Alt 拉伸 |
| MIDI 音符主体与边缘 | 移动与改时值 | 移动与改时值 |
| Shift 拖动音符 | 调力度 | 调力度 |
| 包络空白与线段 | 插点与调曲率，Shift 移动线段 | 插点与调曲率，Shift 移动线段 |
| 复制 Item 或音符 | Ctrl 拖动 | Ctrl 或 Alt 拖动 |

REAPER 的音符主体没有独立的上下半区修饰键，因此力度使用 Shift。恢复命令只还原仍匹配上次预设的槽位，保留预设生效后手动修改的分配。关闭该 Mod 也会请求恢复。

### MIDI 乐句与表情

1. 在钢琴卷帘的原生 `+` 或下拉菜单选择 CC1、CC11，按需绑定对应的轨道包络。
2. 在编排视图选中一个未锁定、单 Take 的 MIDI Item。乐句范围从 Item 起点到终点，包含起点，排除终点。音符选区不改变这个范围。
3. 从 **MIDI 乐句** 选择命令。主窗口和 MIDI Editor 的动作都以工程中选中的 Item 为准。

| 命令 | 数据范围 |
| --- | --- |
| 复制到后方、重复乐句 | 从原 Item 末尾连续放置副本，保留音符、力度、原始 CC、Bank/Program、文本与演奏法事件。重复次数指新增副本数。 |
| 复制表情、粘贴表情 | 使用本次会话内的剪贴板。按目标时长缩放时间，替换源中存在的控制器事件及对应包络，保留目标音符。 |
| 拉伸乐句 | 按时长百分比改变 Take 播放速率和 Item 长度，同步缩放关联包络点。 |
| 乐句移调 | 按半音增量改写可见区间内起音的音符，跳过已识别的键位开关，保留控制事件。 |
| 在光标处拆分 | 调用原生拆分，并在相关曲线的分界处按原值插点。 |

默认表情集合为 CC1、CC11 和 CC2。可用「设置附加 CC」替换 CC2，输入 0 关闭附加项。CC32 保留给音色库选择。轨道包络通过 `piano-roll-envelope` 当前的 CC 通道绑定解析，显式绑定优先。粘贴到另一轨时，先建立同编号、同用途的包络。未启用该模块时只能处理 Item 内的数据。

普通拖动不触发乐句联动。命令会检查同轨重叠、目标已有包络点和自动化对象。直接编辑 MIDI 源的命令对外部文件、共享池和多次循环有限制。轨道曲线按秒映射，边界插值和变速工程的节拍位置需要复核。

### 和弦跟随与轨道检查器

在和弦工作台写入和弦后，选中一个 MIDI Item，打开 **跟随和弦轨**。模式按音符起点查询 `HarmonyContext`。和弦空隙中的音符维持原样，延音跨和弦时不拆音。

| 模式 | 处理方式 |
| --- | --- |
| 不跟随 | 清除该轨记录的模式。已写入的音高需要用撤销恢复。 |
| 平行移调 | 输入源根音的 MIDI 编号，按目标根音的最近半音差整体平移。 |
| 和弦音匹配 | 将每个音移到最近的可用和弦音。 |
| 声部连接 | 按通道和起音时间分组，在保持音高顺序的前提下兼顾原音域与前一组声部距离。 |
| 低音跟随 | 贴近斜线和弦的指定低音，普通和弦使用根音。 |
| 旋律跟随 | 将旋律吸附到当前和弦建议的音阶。 |

只选一条轨道且不选 Item 时可先记录模式，再选中 Item 执行「应用轨道模式」。这是一次性离线改写，修改和弦后需重新执行。反复应用会以当前音高为输入，尝试其他模式前建议先撤销。键位开关保护依赖绑定的表达映射，未声明的 Keyswitch 会被当作普通音符。

**轨道检查器**作用于单条选中轨。播放偏移沿用该轨的毫秒或采样单位。整轨移调会给现有 Item 的活动 Take 累加音调偏移，包括音频和 MIDI。它不识别键位开关，也不改变以后新建的 Item。需要保护演奏法时使用乐句移调。FX、输入和发送使用宿主窗口或菜单。

### 全局轨道与编曲

- **全局轨道**独立于包络 Mod。第一行显示和弦，第二行默认显示标记与区域。勾选「显示速度、拍号与调性」可切换第二行。「插入当前调性标记」会把当前调性写为 `Key ` 开头的工程标记，仅用作标注。
- **编曲轨**以编辑光标所在的 Region 为当前乐段。循环试听会设置循环范围、打开重复播放并从乐段起点播放。结束后可用宿主运输栏停止并关闭重复。
- 「复制到工程末尾」追加乐段。「前移乐段」和「后移乐段」与相邻区域交换。「编曲顺序」接受以空格分隔的全部区域编号，例如 `1 3 2 4`，每个编号恰好一次。
- 排列按秒移动区域、区间内标记、完整 Item 和普通轨道包络点。跨界或锁定的 Item、重叠区域、非连续重排、相关速度与拍号变化、轨道含自动化对象等情况会阻止操作。母轨自动化和速度图不参与移动。复制的 Item 会解除原分组。

### 菜单图标对齐

使用仓库工具指定的简体中文 Emoji 语言包时，可运行 `python .\tools\complete_emoji_menu_icons.py --align-only`。工具先将原文件备份到资源目录的 `rmf-backups`，再替换窄占位符并统一间距。重新加载语言包后生效。RMF 自建菜单在弹出前逐级校正图标，包含不发送窗口通知的包络工具菜单。动态菜单沿用 Win32 原生文字、勾选状态、快捷键和子菜单箭头，跳过自绘项与自带位图的菜单项。

### 钢琴卷帘快速输入和弦

运行 `python .\tools\configure_quick_chord_input.py` 可为 REAPER 配置混合分层和弦输入（写入前自动备份 `reaper-kb.ini` 与 `reaper-mouse.ini` 至 `rmf-backups`，重启 REAPER 后生效）：

- **高频 7 槽双击正交矩阵**（`MIDI piano roll -> double click`，保留默认单音插入，不占用 `Win` 键）：`Shift` 大三（Maj）、`Ctrl` 小三（m）、`Alt` 属七（7）、`Shift+Alt` 大七（Maj7）、`Ctrl+Alt` 小七（m7）、`Shift+Ctrl` 挂四（sus4）、`Shift+Ctrl+Alt` 挂二（sus2）；同修饰键 `left click` 同步设为 `Deselect all notes and move edit cursor`，防止光标不跟随或重叠单音。
- **键盘步进连打**（MIDI Editor 分区 `Alt+1`–`Alt+8`）：依次触发 `Maj / m / Maj7 / m7 / 7 / sus4 / sus2 / dim7` 并按网格右移光标，与 `1–8` 包络工具和 `Ctrl+1..0` 网格快捷键零冲突。
- **低频色彩和弦与声部编排**：通过内置 **和弦轨道** 工作台及转位 / Drop-2 / 低音倍八度命令完成。

## 设置、排错与兼容性

| 现象 | 检查位置 |
| --- | --- |
| 找不到扩展菜单 | 确认宿主为 Windows x64，DLL 位于当前资源目录的 `UserPlugins`，重启后查看 Extensions。 |
| 找不到右键动作 | 检查自定义菜单是否保留默认项，或从 Extensions 与 Action List 调用。 |
| MIDI 通道没有出现 | 打开独立 MIDI 编辑器与原生 CC 通道。确认模块已启用，并在日志中搜索 `native-midi-lanes`。内联编辑器不挂载这组通道。 |
| 和弦跟随没有命中 | 确认已构建并启用 `chord-track`，受管和弦 Item 覆盖目标音符起点。 |
| 想恢复默认配置 | 先恢复鼠标设置，再退出宿主并备份资源目录中的 `ReaperModFramework.ini`。工程内保存的和弦、标记和包络仍随工程保留。 |

普通构建的诊断文件为资源目录下的 `ReaperModFramework.log` 和 `ReaperModFramework.health.json`。安装时使用 `-NoLog` 会创建 `UserPlugins\rmf_disable_log`。普通构建可用环境变量 `RMF_ENABLE_LOG=1` 临时开启诊断。编译时指定 `--no-log` 的版本需要重新构建才能记录日志。

## 开发与维护

- [build.py](build.py) 发现 MSVC x64 工具链。[mod_builder.py](tools/mod_builder.py) 读取各目录的 `mod.json`，检查重复 ID 和源文件路径，收集框架与 Mod 源码。
- [mod_api.h](framework/native/include/rmf/mod_api.h) 定义 `IMod` 和 `RMF_REGISTER_MOD`。在 `mods/<id>/native/` 实现独立模块，声明 `ModDomain`，在清单的 `native.sources` 中列出源文件。动作型模块可复用 [ActionMod](framework/native/include/rmf/action_mod.h)。
- [共享上下文](framework/native/include/rmf/context_services.h) 集中采集工程、活动轨道/发送路由（含 `CreateAuxSendTrack`）、和弦、演奏法、MIDI 选区与只读幽灵音符状态。通过 `EventBus` 通知变化，由 `CommandRegistry` 注册动作。需要编辑 MIDI 乐句时，通过 [PhraseContext](framework/native/include/rmf/phrase_context.h) 查询绑定和键位开关。
- [NativeMidiLaneRegistry](framework/native/src/native_midi_lane_registry.cpp) 统一探测宿主 ABI，管理通道命名、原生菜单、LICE 绘制、坐标换算、命中检测及输入派发。探测失败时跳过该组挂钩。底层使用仓库随附的 [MinHook](framework/native/third_party/minhook/LICENSE.txt)。
- [NativeEditorLayout](framework/native/src/native_editor_layout.cpp) 按 HWND 协同管理左侧检查器（`Slot::Inspector`）、原生轨道列表（`Slot::TrackList`）与居中工具栏（`Slot::Toolbar`），维护左侧保留宽度与托管子窗口注册，在宿主处理尺寸和 DPI 变化后顺序应用调整。卸载布局项时请求宿主重新布局。
- 修改工程数据使用 `ScopedUndoBlock`。绘制路径避免磁盘 I/O 和大型 Chunk 解析。新增 SDK 调用在 [reaper_api.h](framework/native/include/rmf/reaper_api.h) 按需声明。构建产物留在 `dist/`。

更完整的贡献与验收约定见 [AGENTS.md](AGENTS.md)。
