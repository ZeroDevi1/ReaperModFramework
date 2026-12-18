[CmdletBinding()]
param(
    [string]$ReaperResourceDir = (Join-Path $env:APPDATA "REAPER"),
    [string]$DestinationDir = "D:\BaiduNetdiskDownloads",
    [string]$ArchiveName = "REAPER-Config-Latest.zip",
    [switch]$IncludeRmfBackups,
    [ValidateSet("Optimal", "Fastest", "NoCompression")]
    [string]$CompressionLevel = "Fastest"
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path -LiteralPath $ReaperResourceDir)) {
    throw "未找到 REAPER 配置目录: $ReaperResourceDir"
}

$srcRoot = (Resolve-Path -LiteralPath $ReaperResourceDir).Path.TrimEnd('\', '/')
if (-not (Test-Path -LiteralPath $DestinationDir)) {
    New-Item -ItemType Directory -Path $DestinationDir -Force | Out-Null
}
$dstRoot = (Resolve-Path -LiteralPath $DestinationDir).Path.TrimEnd('\', '/')

if ($dstRoot.StartsWith($srcRoot, [System.StringComparison]::OrdinalIgnoreCase)) {
    throw "备份目标目录不能位于 REAPER 配置目录内部: $dstRoot"
}

$running = Get-Process -Name "reaper" -ErrorAction SilentlyContinue
if ($running) {
    Write-Warning "检测到 REAPER 正在运行 (PID: $($running.Id -join ', '))。建议先退出以确保 reaper.ini 已落盘；脚本将以只读共享模式继续备份。"
}

$excludedTopDirs = [System.Collections.Generic.HashSet[string]]::new([System.StringComparer]::OrdinalIgnoreCase)
[void]$excludedTopDirs.Add("MetadataCaches")
[void]$excludedTopDirs.Add("QueuedRenders")
if (-not $IncludeRmfBackups) {
    [void]$excludedTopDirs.Add("rmf-backups")
}

$finalZip = Join-Path $dstRoot $ArchiveName
$tmpZip = "$finalZip.tmp"
if (Test-Path -LiteralPath $tmpZip) {
    Remove-Item -LiteralPath $tmpZip -Force
}

Add-Type -AssemblyName System.IO.Compression
$compLevel = [System.IO.Compression.CompressionLevel]::$CompressionLevel

$sw = [System.Diagnostics.Stopwatch]::StartNew()
$fileCount = 0
$rawBytes = 0L
$skipped = [System.Collections.Generic.List[string]]::new()

Write-Host "[info] 正在全量备份 REAPER 配置..." -ForegroundColor Cyan
Write-Host "       源目录: $srcRoot"
Write-Host "       目标包: $finalZip"

$zipStream = $null
$archive = $null
try {
    $zipStream = [System.IO.File]::Open($tmpZip, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write, [System.IO.FileShare]::None)
    $archive = [System.IO.Compression.ZipArchive]::new($zipStream, [System.IO.Compression.ZipArchiveMode]::Create, $false)

    $allFiles = [System.IO.Directory]::EnumerateFiles($srcRoot, "*", [System.IO.SearchOption]::AllDirectories)
    foreach ($fullPath in $allFiles) {
        $rel = $fullPath.Substring($srcRoot.Length).TrimStart('\', '/')
        $firstSep = $rel.IndexOfAny(@('\', '/'))
        if ($firstSep -gt 0) {
            $topDir = $rel.Substring(0, $firstSep)
            if ($excludedTopDirs.Contains($topDir)) {
                continue
            }
        }
        if ($rel.EndsWith(".tmp", [System.StringComparison]::OrdinalIgnoreCase)) {
            continue
        }

        $entryName = $rel.Replace('\', '/')
        try {
            $inStream = [System.IO.File]::Open($fullPath, [System.IO.FileMode]::Open, [System.IO.FileAccess]::Read, [System.IO.FileShare]::ReadWrite -bor [System.IO.FileShare]::Delete)
            try {
                $entry = $archive.CreateEntry($entryName, $compLevel)
                $entry.LastWriteTime = [System.IO.File]::GetLastWriteTime($fullPath)
                $entryStream = $entry.Open()
                try {
                    $inStream.CopyTo($entryStream)
                } finally {
                    $entryStream.Dispose()
                }
                $fileCount++
                $rawBytes += $inStream.Length
            } finally {
                $inStream.Dispose()
            }
        } catch {
            $skipped.Add("$rel ($($_.Exception.Message))")
        }
    }

    # 写入备份清单便于核对时间与范围
    $manifest = @(
        "BackupTime=$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss zzz')"
        "Machine=$env:COMPUTERNAME"
        "User=$env:USERNAME"
        "SourceDir=$srcRoot"
        "FileCount=$fileCount"
        "RawBytes=$rawBytes"
        "IncludeRmfBackups=$($IncludeRmfBackups.IsPresent)"
        "SkippedCount=$($skipped.Count)"
    ) -join "`r`n"
    $mEntry = $archive.CreateEntry("backup-manifest.txt", [System.IO.Compression.CompressionLevel]::Optimal)
    $writer = [System.IO.StreamWriter]::new($mEntry.Open(), [System.Text.Encoding]::UTF8)
    try {
        $writer.Write($manifest)
    } finally {
        $writer.Dispose()
    }
} catch {
    if ($archive) { $archive.Dispose(); $archive = $null }
    if ($zipStream) { $zipStream.Dispose(); $zipStream = $null }
    if (Test-Path -LiteralPath $tmpZip) { Remove-Item -LiteralPath $tmpZip -Force -ErrorAction SilentlyContinue }
    throw
} finally {
    if ($archive) { $archive.Dispose() }
    if ($zipStream) { $zipStream.Dispose() }
}

# 原子替换最新备份，并清理旧版本（仅保留这一份）
if (Test-Path -LiteralPath $finalZip) {
    Remove-Item -LiteralPath $finalZip -Force
}
Move-Item -LiteralPath $tmpZip -Destination $finalZip -Force

Get-ChildItem -LiteralPath $dstRoot -Filter "REAPER-Config-*.zip" -File -ErrorAction SilentlyContinue |
    Where-Object { $_.FullName -ne $finalZip } |
    Remove-Item -Force -ErrorAction SilentlyContinue

$sw.Stop()
$zipMb = [math]::Round((Get-Item -LiteralPath $finalZip).Length / 1MB, 2)
$rawMb = [math]::Round($rawBytes / 1MB, 2)

Write-Host "[ok] 备份完成，已仅保留最新一份: $finalZip" -ForegroundColor Green
Write-Host ("     文件数: {0} | 原始: {1} MB -> 压缩后: {2} MB | 耗时: {3:N1}s" -f $fileCount, $rawMb, $zipMb, $sw.Elapsed.TotalSeconds)
if (-not $IncludeRmfBackups) {
    Write-Host "     已排除: rmf-backups, MetadataCaches, QueuedRenders（如需一并备份请加 -IncludeRmfBackups）" -ForegroundColor DarkGray
}
if ($skipped.Count -gt 0) {
    Write-Warning "跳过 $($skipped.Count) 个无法读取的文件："
    $skipped | Select-Object -First 10 | ForEach-Object { Write-Host "       - $_" -ForegroundColor Yellow }
}
