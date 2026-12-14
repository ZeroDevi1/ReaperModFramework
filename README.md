# Reaper Mod Framework

面向 Windows x64 **REAPER 7.x**（基线实测于 REAPER 7.83）的模块化原生 C++20 扩展框架（架构参考 `StudioOneModFramework`）。

> **核心理念**：基于官方 `ReaperPluginEntry` 原生扩展入口 + `Win32DialogObserver` + 零 AOB 脆性的原生控件融合 + 可选 vendored MinHook 链式注册中心。新增任何编曲或效率增强功能，只需在 `mods/<mod-id>/` 新建独立目录即可自动发现、编译与接入菜单/设置面板。

---

## 内置 3 大核心 Mod

| Mod ID | 功能名称 | 核心能力 |
| --- | --- | --- |
| `dialog-table-autofit` | **模态框表格列宽优化** | 统一监听 REAPER 打开的 `#32770` 模态/非模态对话框与工具窗口中的 `SysListView32` 表格：自动按表头与前 160 行内容测算列宽并限幅防撑爆；拦截列边界拖拽（`HDN_ENDTRACK`）持久化记忆用户拉宽结果；对过窄的可缩放弹窗自动适度拓宽（保持在显示器工作区内）。 |
| `scale-assistant` | **钢琴卷帘音阶助理** | 保持 REAPER `Key Snap = Off` 自由输入；通过 `midipianoview` / `midiview` 子类化 + `AlphaBlend` 原生叠加渲染主音暖金高亮、调内/调外行引导与琴键音级标注（`1–7` / `I–VII` / 唱名）；在 MIDI 编辑器顶栏内嵌紧凑原生控制条（15 种音阶、独立锁定/跟随和弦轨、选中音符吸附、选出调外音），配置随 `.RPP` 工程持久化。 |
| `chord-track` | **原生和弦轨与和声工作台** | 一键创建受管原生和弦轨 `RMF Chord Track`（普通时间轴 Empty/Text Item + 功能和声配色 + 原生拖拽/撤销）；提供和弦工作台（11 个顺阶与常用色彩离调快捷和弦、17 种和弦品质 + Slash 低音、光标自动推进、选中 MIDI 识别写入和弦轨、一键生成和弦 MIDI 轨、转位/Drop-2/低音八度加倍动作），并在播放/移动光标时通过跨 Mod `EventBus` 实时驱动 `scale-assistant`。 |

---

## 目录结构

- `framework/native/`：C++20 核心框架 SDK（`include/rmf/`、`src/`）与 vendored `third_party/minhook/`、`third_party/reaper_sdk/`
- `mods/`：独立自治的内置 Mod（每个 Mod 含 `mod.json` 与 `native/*.cpp`）
- `tools/mod_builder.py`：Mod 自动发现、manifest 校验与源码收集
- `build.py`：一键自动发现 MSVC x64 工具链并编译 `dist/reaper_mod_framework.dll`
- `scripts/install.ps1` / `scripts/uninstall.ps1`：一键安全安装至 `%APPDATA%\REAPER\UserPlugins\` 与卸载

---

## 编译与安装

需要 Windows x64、Python 3 与 Visual Studio C++ x64 工具链：

```powershell
# 1. 编译原生 x64 DLL（输出至 dist\reaper_mod_framework.dll）
python .\build.py

# 也可仅编译部分 Mod 或生成 Release ZIP：
# python .\build.py --mods dialog-table-autofit scale-assistant
# python .\build.py --release-zip v0.1.0

# 2. 保存工程并退出 REAPER 后安装（推荐 -NoLog 开启零日志 I/O 模式）
.\scripts\install.ps1 -NoLog

# 3. 卸载（加 -PurgeState 可同时清理配置与诊断日志）
.\scripts\uninstall.ps1
```

安装后重启 REAPER，在顶部菜单 **Extensions → ReaperModFramework** 即可访问所有模块开关、健康诊断与功能入口；所有动作也可直接在 Action List（含 MIDI Editor 分区）搜索 `RMF:` 绑定快捷键。
