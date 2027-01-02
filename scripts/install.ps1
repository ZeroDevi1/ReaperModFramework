[CmdletBinding()]
param(
    [switch]$Force,
    [Alias("DisableLog")]
    [switch]$NoLog,
    [string]$ReaperResourceDir = (Join-Path $env:APPDATA "REAPER")
)

$ErrorActionPreference = "Stop"

$repoRoot = Split-Path -Parent $PSScriptRoot
$dllSrc = Join-Path $repoRoot "dist\reaper_mod_framework.dll"

# 发布包与 REAPER 资源目录使用相同的 UserPlugins 布局。
if (-not (Test-Path -LiteralPath $dllSrc -PathType Leaf)) {
    $dllSrc = Join-Path $repoRoot "UserPlugins\reaper_mod_framework.dll"
}
if (-not (Test-Path -LiteralPath $dllSrc -PathType Leaf)) {
    throw "未找到 reaper_mod_framework.dll，请完整解压发布包或在仓库根目录运行 python .\build.py"
}

$running = Get-Process -Name "reaper" -ErrorAction SilentlyContinue
if ($running -and -not $Force) {
    throw "检测到 REAPER 正在运行 (PID: $($running.Id -join ', '))。请先保存工程并退出 REAPER 后再安装，或使用 -Force 覆盖。"
}

$userPluginsDir = Join-Path $ReaperResourceDir "UserPlugins"
New-Item -ItemType Directory -Path $userPluginsDir -Force | Out-Null

$dllDst = Join-Path $userPluginsDir "reaper_mod_framework.dll"
if ([System.IO.Path]::GetFullPath($dllSrc) -ne [System.IO.Path]::GetFullPath($dllDst)) {
    Copy-Item -LiteralPath $dllSrc -Destination $dllDst -Force
}

$disableLogMarker = Join-Path $userPluginsDir "rmf_disable_log"
if ($NoLog) {
    Set-Content -Path $disableLogMarker -Value "1" -Encoding ASCII -NoNewline
} elseif (Test-Path $disableLogMarker) {
    Remove-Item -Path $disableLogMarker -Force
}

Write-Host "[ok] 已安装 Reaper Mod Framework 至: $dllDst" -ForegroundColor Green
if ($NoLog) {
    Write-Host "[ok] 已启用零日志 I/O 模式（临时排错可设置环境变量 RMF_ENABLE_LOG=1）。" -ForegroundColor Cyan
} else {
    Write-Host "[info] 诊断日志与健康报告: $ReaperResourceDir\ReaperModFramework.log / .health.json" -ForegroundColor DarkGray
}
Write-Host "下一步："
Write-Host "  1. 启动 REAPER，在顶部菜单 Extensions -> ReaperModFramework 中打开设置与各模块功能。"
Write-Host "  2. 打开 Actions / Track Manager / Project Bay 体验表格列宽自动适配与手动拉宽记忆。"
Write-Host "  3. 打开任意 MIDI Item 钢琴卷帘体验内嵌音阶助理；在菜单中打开「和弦轨工作台」体验实时联动。"
