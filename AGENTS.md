# Reaper Mod Framework 开发准则

1. **模块化 Mod 优先（强制）**：所有新增业务功能必须作为独立 Mod 落在 `mods/<mod-id>/`（含 `mod.json` 与 `native/*.cpp`，使用 `RMF_REGISTER_MOD` 自注册并声明所属 `rmf::ModDomain`），禁止在 `dllmain.cpp`、`mod_manager.cpp`、`reaper_bridge.cpp` 或 `dialog_observer.cpp` 中硬编码具体业务 Mod。
2. **优先官方 SDK 与 Win32 控件层，最小化脆弱 AOB Hook**：能通过官方 `reaper_plugin_functions.h`（按需 `#define REAPERAPI_WANT_*`）或 `Win32DialogObserver` / `SetWindowSubclass` 完成的能力，严禁引入硬编码地址或脆弱二进制补丁；确需二进制 Hook 时统一经 `rmf::HookRegistry`（vendored MinHook v1.3.4 + `ScopedHookCall`）注册。
3. **原生 REAPER UI 优先（强制）**：所有面向 MIDI 编辑器、主时间轴、轨道列表与通道（Lane）的增强功能，必须以 **REAPER 原生 UI / 原生通道布局 / 原生 Win32 右键与下拉菜单 / 原生离屏 LICE 渲染（`LICE_IBitmap*`）或宿主内嵌原生子画布** 方式无缝融入当前主题（例如与原生力度/CC 通道平级共存、共用原生 `+` / 下拉选择与分隔条拖拽，或在原生乐谱模式 `midiview` 内就地渲染）。**严禁**在钢琴卷帘或主视图上叠挂廉价外置 `WS_POPUP` 工具条、自定义 GDI+ 浮层面板或遮挡原生 CC 区域的拼接控件；仅在 REAPER 完全缺乏原生宿主面的多标签独立工作台场景（如和弦轨道工作台）允许使用独立可缩放窗口。
4. **UI/UX 自解释与零注释性说明文案（强制）**：面向所有用户的界面、菜单、弹窗、按钮、画布与空状态，必须通过清晰的控件结构、状态高亮与极简动宾短语实现**完全自解释**。**严禁**在界面中放置任何注释性说明文本、底部提示栏、使用教程段落、括号补充解释、快捷键教学长句或冗余副标题；选项与菜单标签控制在精准词组，错误提示仅保留简短事实。
5. **跨 Mod 解耦与共享上下文架构（强制）**：各 Mod 不得孤立轮询或直接引用其他 Mod 内部符号，统一通过框架 **Shared Services**（`rmf::EventBus`、`rmf::ProjectContext`、`rmf::HarmonyContext`、`rmf::MidiEditorContext`、`rmf::CommandRegistry`、`rmf::NativeUi`、`rmf::ScopedUndoBlock`）共享工程状态、和声上下文（调性/音阶/实时和弦/和弦轨时间线）与 MIDI 编辑器上下文，实现一处变更、全域自动联动（例如修改和弦轨自动同步音阶助理、多轨垂直乐谱和弦标注等）。
6. **安全撤销与热路径约束**：所有修改 REAPER 工程/轨道/Item/MIDI 的操作必须包裹在 `rmf::ScopedUndoBlock` 中；`WM_PAINT` 等绘制热路径禁止重复解析大块 Chunk 或进行磁盘 I/O。
7. **交付边界**：仓库内 `dist/` 与临时构建产物不纳入 Git 提交；REAPER 的启停、安装（`.\scripts\install.ps1`）与 GUI 验收默认由用户完成（用户明确授权时按授权执行）。
