# Reaper Mod Framework

Reaper Mod Framework（RMF）是运行在 Windows x64 版 REAPER 中的 C++20 原生扩展。它把和弦轨、MIDI 乐句、表情包络、演奏法、总谱和区域编排放进同一个工程工作流。所有 Mod 编入一份 `reaper_mod_framework.dll`，可在设置中分别开关，也可在构建时只选需要的模块。

目标环境为 REAPER 7.x x64。仓库原有基线为 7.83，随附 SDK 头文件来自 7.86。部分 MIDI 通道依赖 `reaper_midi.dll` 内部接口，升级宿主后需要重新确认兼容性。当前新增功能尚未在 REAPER 中验收。

## 快速开始

使用 Windows x64 发布包时，先完整解压 ZIP，保存工程并退出 REAPER，在解压目录运行 `.\scripts\install.ps1 -NoLog`。也可单独下载 DLL 并复制到 `%APPDATA%\REAPER\UserPlugins\`。重新启动 REAPER 后生效。

从源码构建时按以下步骤操作。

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
| [piano-roll-colors](mods/piano-roll-colors/) | 打开卷帘默认按力度着色，采用灰色网格、浅灰选区、紫色标尺和深边力度柱。共编切轨时保留手动选择的着色模式。 |
| [piano-roll-default-zoom](mods/piano-roll-default-zoom/) | 按光标附近的短音时值和多轨音域调整缩放。密集视图临时收起音名，放大后恢复。手动操作停止缩放校正，共编切轨保留视野。 |
| [score-sync](mods/score-sync/) | 在原生乐谱视图内显示多轨垂直总谱，支持 MuseScore 和 MusicXML 导入。 |
| [audio-tempo-sync](mods/audio-tempo-sync/) | 为音频对象设置节拍时间基准与变速拉伸，使音频随工程速度变化。 |
| [instrument-quick-open](mods/instrument-quick-open/) | 查找并开关当前轨、MIDI 发送目标或父文件夹上的音源窗口。 |
| [studio-one-import](mods/studio-one-import/) | 导入 `.song` 和 `.dawproject` 中的轨道、音频、MIDI、速度、标记及和弦等数据。插件和音色恢复取决于本机资源。 |
| [dialog-table-autofit](mods/dialog-table-autofit/) | 按表头和内容调整原生列表列宽，记忆手动调整结果。 |
| [menu-icon-polish](mods/menu-icon-polish/) | 为主窗口和 MIDI 编辑器的原生弹出菜单补全图标，按菜单字体和 DPI 统一图标列宽。 |

## 编辑工作流

### 动作与快捷键

按 `Shift+?` 打开动作列表，选择「主」分区，搜索 `RMF`。**扩展 → ReaperModFramework** 下的可执行菜单项都可以分配快捷键，包括带勾选状态的开关。分组标题和分隔线没有动作。菜单短名称与动作全名可能不同。

在钢琴卷帘内按 `Shift+?`，选择「MIDI 编辑器」分区，搜索 `RMF`，选中动作后点击「添加」分配快捷键。主分区的所有非状态操作都能在这里找到，例如「打开设置」「打开和弦工作台」「多轨共编打开选中 MIDI 片段」。已有的 MIDI 开关和快捷键保留，两个分区独立绑定，新增入口没有默认按键。命令仍使用原来的操作对象，例如工程选中的轨道或 Item。

### 钢琴卷帘配色与缩放

「钢琴卷帘」菜单下的「CubaseLike 配色」临时调整 REAPER 主题色，关闭时恢复原配色。新卷帘默认按力度着色，可随时切换映射。多轨自动按轨道着色仅在显式设置 `midi_auto_color_by_track_multitrack=1` 时启用。力度通道内可清晰区分的彩色杆显示为深色细边矩形，密集或重叠处保留原生控制点。

使用 Reapertips 时，可运行 `python .\tools\optimize_reapertips_theme.py` 生成或更新 `Reapertips Theme – RMF Clarity.ReaperThemeZip`，保留原版主题。该副本的力度色从蓝紫过渡到亮红。自定义 MIDI 色图优先于主题色图。

「聚焦当前乐句」按编辑光标附近的音符时值重新取景，4/4 拍长片段通常最多显示约 12 小节。关闭自动缩放后仍可手动执行。自动缩放开启时，以附近音符时值的下四分位数估算短音宽度。低于 15 个逻辑像素时临时隐藏整窗音符名，放大到 20 个逻辑像素后恢复。手动切换音符名显示可接管当前视图。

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

### 和弦工作台

新工程默认进入「编辑」，写入时长为 1 小节。每个工程分别记住上次选中的标签和写入时长，切换工程或保存后重开都会恢复。按小节选择的时长跟随写入位置的拍号，按拍数选择的时长保留原拍数。

点击顶部时长按钮，选择小节或拍数预设，或用「自定义拍数」输入 `3`、`1.5`、`2/3` 等拍数，范围为 1/960 至 1024 拍。新写入的和弦沿用该时长，开启「自动后移」后光标移到和弦末尾。

双击已有和弦块，在时长菜单选择「调整当前和弦拍数」只改变该和弦，不影响后续写入时长。延长时最多到下一和弦起点，原地替换和弦保留原时长。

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
- `CommandRegistry::Register` 为主分区中没有 `toggleState` 的动作自动注册同名 MIDI 动作，ID 追加 `_MIDI`。已有独立 MIDI ID、MIDI 右键菜单或双分区开关时使用 `RegisterPair`，保留原 ID。仅在指定分区注册的开关不自动复制。
- [NativeMidiLaneRegistry](framework/native/src/native_midi_lane_registry.cpp) 统一探测宿主 ABI，管理通道命名、原生菜单、LICE 绘制、坐标换算、命中检测及输入派发。探测失败时跳过该组挂钩。底层使用仓库随附的 [MinHook](framework/native/third_party/minhook/LICENSE.txt)。
- [NativeEditorLayout](framework/native/src/native_editor_layout.cpp) 按 HWND 协同管理左侧检查器（`Slot::Inspector`）、原生轨道列表（`Slot::TrackList`）与居中工具栏（`Slot::Toolbar`），维护左侧保留宽度与托管子窗口注册，在宿主处理尺寸和 DPI 变化后顺序应用调整。卸载布局项时请求宿主重新布局。
- 修改工程数据使用 `ScopedUndoBlock`。绘制路径避免磁盘 I/O 和大型 Chunk 解析。新增 SDK 调用在 [reaper_api.h](framework/native/include/rmf/reaper_api.h) 按需声明。构建产物留在 `dist/`。

### 共享上下文的读取与刷新

框架在 REAPER 主线程先采集工程和 MIDI 编辑器状态，再运行各 Mod 的定时回调。Mod 用 `EventBus` 接收变化通知，从对应的 Context 读取快照。首次启用时主动读取一次，以覆盖订阅前已经生效的状态。

[ContextServices](framework/native/src/context_services.cpp) 通过官方 SDK 的 `csurf_inst` 注册一个后台 `IReaperControlSurface`，并通过 `hookpostcommand2` 接收动作完成通知。回调只设置原子标志，同一帧的重复通知合并到下一次主线程采集。回调参数中的宿主指针不会被保存。卸载时注销这两个接口。启用日志时可通过 `[Context] csurf_inst=1 hookpostcommand2=1` 确认注册结果。

| 使用场景 | 读取方式 | 更新条件 |
|---|---|---|
| 工程与编排选区 | `ProjectContext::Snapshot()`、`SelectedItems()` | 跨工程比较 `version`。轨道多选使用 `selectionVersion`，Item 选区使用 `itemSelectionVersion` 和 `project.item_selection_changed`。 |
| 播放指针和编辑光标 | `ProjectSnapshot::ReferencePositionSec()` | `project.position_changed` 通知参考位置、编辑光标或播放状态变化。播放和暂停时取播放位置，停止时快照的 `playPosSec` 与编辑光标一致。 |
| 活动轨道发送 | `ProjectContext::ActiveTrackSends()` | 按 `sendsVersion` 刷新。查询其他轨道或执行依赖最新路由的命令时使用 `QueryTrackSends(track)`。 |
| FX 链与音源 | `ProjectSnapshot::routingVersion` | FX 重排、轨道结构、发送目标或 MIDI 路由变化会使发现缓存失效。音源浮窗状态实时查询，关闭旧浮窗前通过 FX GUID 核对实例。 |
| 混音台与波形 | `project.mixer_scroll_changed`、`project.fx_display_changed`、`project.send_values_changed`、`project.mix_changed` | 滚动后重新定位抽屉。FX 链或参数信息变化时清理插件缓存。电平、静音和独奏变化在稳定 150 ms 后刷新波形。 |
| 标记和和弦绘制 | `ProjectContext::SharedMarkers()`、`HarmonyContext::SharedChordTimeline()` | 持有只读快照，分别比较 `markersVersion` 和 `timelineVersion`。需要独立副本时使用 `Markers()`、`ChordTimeline()`。 |
| 调性和实时和弦 | `HarmonyContext::Snapshot()`、`ChordAtTime()` | 排谱使用 `scaleVersion` 和 `timelineVersion`。高亮和跟随模式分别订阅 `harmony.chord_changed` 和 `harmony.follow_changed`。和弦区间包含起点，不含终点。 |
| MIDI 编辑器 | `MidiEditorContext::VisibleTakes()`、`EditableTakes()` | `midi_editor.takes_changed` 分别提供 `visible_changed`、`editable_changed`。可见集合与可编辑列表各有版本号。 |
| 原生窗口布局 | `MidiEditorSnapshot::trackListOpen`、`ProjectContext::ArrangeTrackViewHwnd()` | 用 `midi_editor.layout_changed` 同步编辑器、视图模式和轨道列表开关。用 `project.arrange_view_changed` 重新绑定编排窗口。尺寸和分隔条变化由原生窗口消息处理。 |
| CC 与演奏法 | `MidiEditorContext::Controllers(take)` | 包络和表达映射共享未静音的 CC 编号及 Bank/Program 事件。快照保存 PPQ，使用方按当前工程换算时间。依赖事件索引的写操作前后调用 `InvalidateControllers(take)`。 |
| MIDI 设备 | `MidiDeviceContext::Snapshot()` | 设备变化使用 `midi.devices_changed`，面板采集到的新输入摘要使用 `midi.input_changed`。热插拔使用系统设备通知，延后重连由 `project.transport_changed` 唤醒。 |

工程身份、编辑计数和编辑光标按宿主帧读取。播放或暂停时额外读取播放位置。选轨、走带、轨道标题、发送、FX、标记和速度依靠 Control Surface 回调触发更新。工程稳定时每秒核对轨道和走带状态，未收到标记通知的编辑也会在一秒内核对标记。若 `csurf_inst` 注册失败，框架逐帧读取走带状态和首条选轨，每 200 ms 校准轨道详情。Item 选区独立按工程变化、主窗口动作及 200 ms 间隔核对。

连续编辑期间，和弦轨在 100 ms 内合并重复刷新，切换工程和工作台写入立即同步。重叠和弦以起点最晚且仍覆盖当前位置的和弦为准。

MIDI 编辑器打开时跟踪活动 Take。编辑器切换、子窗口创建、缓存句柄失效或显式调用 `RefreshNow()` 时重新查找视图。MIDI 动作结束后重新核对 Take 和控制器哈希，并通过 `midi_editor.action_completed` 通知通道。乐谱模式每 80 ms 核对布局，其他模式每 200 ms 核对布局。所有模式的 Take 列表每 200 ms 校准一次。控制器缓存非空时每 5 秒清理过期条目。

快照中的宿主指针由 REAPER 持有。跨帧使用前在主线程调用 `ProjectContext::IsCurrent(snapshot)`，使用缓存的 Take 时还应核对 `MidiEditorSnapshot::projectVersion`。需要在命令内立即读取宿主变更时调用对应的 `RefreshNow()`，绘制回调只读缓存。

### 周期回调与延时任务

导航器和混音台启用时查找已有窗口，之后通过 [Win32DialogObserver::SubscribeVisibility](framework/native/include/rmf/dialog_observer.h) 接收主线程控件及停靠容器的创建、显示和隐藏事件。回调内筛选窗口并合并挂载请求，等宿主完成窗口初始化再绑定。销毁时通过 `WM_NCDESTROY` 解除子类化，停用时取消待执行任务。弹窗订阅仍使用 `Subscribe`。

一次性工作使用 [ReaperBridge::ScheduleUiTask](framework/native/include/rmf/reaper_bridge.h)。任务在主线程周期回调结束后按到期时间派发，返回的令牌可传给 `RemoveTimerCallback` 取消。关闭窗口、禁用 Mod 或卸载时取消未执行的任务。表达映射在 80 ms 内合并连续工程编辑，音频自动跟速在 100 ms 内合并请求，录音结束后再检查。

MIDI 控制器快照按 Take 按需创建。工程版本变化或距离上次校验达到 200 ms 后，下次读取会通过 `MIDI_GetHash` 核对内容。相同内容复用原快照，切换工程时清空缓存。乐句复制、粘贴等需要静音状态、曲线形状或实时索引的命令仍直接读取 SDK。

多轨编辑和 MIDI 检查器订阅 `midi_editor.selection_invalidated`。框架合并原生编辑器输入、活动 Take 和工程版本变化，在鼠标释放且内部同步结束后通知订阅者。事件只表示选区需要复查。编排区选轨使用 `project.item_selection_changed`，文件夹分组维护按工程事件合并到 100 ms 内执行。

`AddTimerCallback(callback, intervalMs)` 的间隔为 0 时按宿主帧派发，指定正值时按最小间隔派发，错过的周期不会补跑。以下间隔是主线程调度目标，实际延迟受宿主负载影响。

| 功能 | 主要触发条件 | 保留的周期工作 |
|---|---|---|
| 垂直乐谱 | 编辑器、和声和演奏法事件触发同步。普通工程编辑在 120 ms 内合并。播放位置事件只更新播放指针和滚动。 | 乐谱显示期间每 150 ms 核对循环区。 |
| 卷帘配色 | 启停和 `native_ui.theme_changed` 事件更新原生 MIDI 配色，同步共享调色板。 | 共享上下文每 500 ms 核对一次当前主题路径。 |
| 波形概览 | 工程、选轨和和弦事件更新背景。可见时合并 50 ms 内的编排区重绘、滚动和缩放消息，同步视野和时间选区。播放位置跨过像素列时局部重绘。 | 仅在波形可见且采集队列未完成时逐帧处理 Take。 |
| 通道效果链 | 轨道、效果器和发送事件触发刷新。窗口显示、滚动、尺寸和 DPI 消息触发抽屉布局。 | 仅可见的增益衰减表逐帧采样，停播时仍响应实时输入。展开动画结束后停止动画计时器。 |

默认缩放仅在打开编辑器后短时采样，设备面板关闭时注销信号灯回调，音阶助理和原生 MIDI 通道完成初始化后注销启动回调。

更完整的贡献与验收约定见 [AGENTS.md](AGENTS.md)。
