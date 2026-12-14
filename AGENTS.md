# Reaper Mod Framework 开发准则

1. **模块化 Mod 优先（强制）**：所有新增业务功能必须作为独立 Mod 落在 `mods/<mod-id>/`（含 `mod.json` 与 `native/*.cpp`，使用 `RMF_REGISTER_MOD` 自注册），禁止在 `dllmain.cpp`、`mod_manager.cpp`、`reaper_bridge.cpp` 或 `dialog_observer.cpp` 中硬编码具体业务 Mod。
2. **优先官方 SDK 与 Win32 控件层，最小化脆弱 AOB Hook**：能通过官方 `reaper_plugin_functions.h`（按需 `#define REAPERAPI_WANT_*`）或 `Win32DialogObserver` / `SetWindowSubclass` 完成的能力，严禁引入硬编码地址或脆弱二进制补丁；确需二进制 Hook 时统一经 `rmf::HookRegistry`（vendored MinHook v1.3.4 + `ScopedHookCall`）注册。
3. **原生 REAPER UI 优先（强制）**：所有面向 MIDI 编辑器、主时间轴、轨道列表与通道（Lane）的增强功能，必须以 **REAPER 原生 UI / 原生通道布局 / 原生 Win32 右键与下拉菜单 / 原生离屏 LICE 渲染（`LICE_IBitmap*`）** 方式无缝融入当前主题（例如与原生力度/CC 通道平级共存、共用原生 `+` / 下拉选择与分隔条拖拽）。**严禁**在钢琴卷帘或主视图上叠挂廉价外置 `WS_POPUP` 工具条、自定义 GDI+ 浮层面板或遮挡原生 CC 区域的拼接控件；仅在 REAPER 完全缺乏原生宿主面的多标签独立工作台场景（如和弦轨道工作台）允许使用独立可缩放窗口。
4. **跨 Mod 解耦**：Mod 间协作（如 `chord-track` 驱动 `scale-assistant`）一律通过 `rmf::EventBus` 通信，禁止跨 Mod 直接引用内部符号。
5. **安全撤销与热路径约束**：所有修改 REAPER 工程/轨道/Item/MIDI 的操作必须包裹在 `rmf::ScopedUndoBlock` 中；`WM_PAINT` 等绘制热路径禁止重复解析大块 Chunk 或进行磁盘 I/O。
6. **交付边界**：仓库内 `dist/` 与临时构建产物不纳入 Git 提交；REAPER 的启停、安装（`.\scripts\install.ps1`）与 GUI 验收由用户完成。
