[CmdletBinding()]
param(
    [switch]$Force,
    [switch]$PurgeState,
    [string]$ReaperResourceDir = (Join-Path $env:APPDATA "REAPER")
)

$ErrorActionPreference = "Stop"

$running = Get-Process -Name "reaper" -ErrorAction SilentlyContinue
if ($running -and -not $Force) {
    throw "检测到 REAPER 正在运行 (PID: $($running.Id -join ', '))。请先退出 REAPER 后再卸载。"
}

$userPluginsDir = Join-Path $ReaperResourceDir "UserPlugins"
$targets = @(
    (Join-Path $userPluginsDir "reaper_mod_framework.dll"),
    (Join-Path $userPluginsDir "rmf_disable_log")
)

if ($PurgeState) {
    $targets += @(
        (Join-Path $ReaperResourceDir "ReaperModFramework.ini"),
        (Join-Path $ReaperResourceDir "ReaperModFramework.log"),
        (Join-Path $ReaperResourceDir "ReaperModFramework.health.json")
    )
}

foreach ($t in $targets) {
    if (Test-Path $t) {
        Remove-Item -Path $t -Force
        Write-Host "[removed] $t" -ForegroundColor Yellow
    }
}

Write-Host "[ok] Reaper Mod Framework 已卸载完成。" -ForegroundColor Green
