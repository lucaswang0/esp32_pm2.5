# ============================================================================
# ESP32 PM2.5 Fan - OTA Firmware Release Script
#
# Usage:
#   .\scripts\release_ota.ps1                # Build + generate firmware/ dir
#   .\scripts\release_ota.ps1 -SkipBuild     # Skip build
#   .\scripts\release_ota.ps1 -AutoPush      # Auto commit + push to gh-pages
#
# GitHub Pages layout (on gh-pages branch):
#   firmware/
#     version.json
#     pm2_fan_v20261123.bin
# ============================================================================
param(
    [switch]$SkipBuild,
    [switch]$AutoPush
)

$ErrorActionPreference = "Stop"

# git 会把正常信息（如 "Switched to branch"、push 进度）写到 stderr，
# 在 $ErrorActionPreference = "Stop" 下 PS 5.1 会把它当成终止错误直接中断脚本，
# 所以统一用这个包装函数调用 git：失败时抛错，成功时返回输出行。
function Invoke-Git {
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"
    try {
        $output = & git @args 2>&1
        $code   = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $prevEap
    }
    $lines = @($output | ForEach-Object { "$_" })
    if ($code -ne 0) {
        throw ("git " + ($args -join " ") + " FAILED (exit=$code)`n" + ($lines -join "`n"))
    }
    return $lines
}

$ProjectRoot = Split-Path -Parent $PSScriptRoot
$ConfigFile  = Join-Path $ProjectRoot "include\config.h"
$BuildDir    = Join-Path $ProjectRoot ".pio\build\esp32c3-supermini"
$BinFile     = Join-Path $BuildDir "firmware.bin"
$OutDir      = Join-Path $ProjectRoot ".pio\ota"   # 临时产物目录（被 .gitignore 忽略）
$PioExe      = "$env:USERPROFILE\.platformio\penv\Scripts\pio.exe"
$PagesUrl    = "https://lucaswang0.github.io/esp32_pm2.5"

# ---- 1. Read version from config.h ----
Write-Host "==> Read config.h ..." -ForegroundColor Cyan
if (-not (Test-Path $ConfigFile)) {
    Write-Error "Config not found: $ConfigFile"
    exit 1
}

$versionMatch = Select-String -Path $ConfigFile -Pattern 'FIRMWARE_VERSION\s+"([^"]+)"' -AllMatches
if (-not $versionMatch.Matches.Success) {
    Write-Error "FIRMWARE_VERSION not found in config.h"
    exit 1
}
$Version = $versionMatch.Matches[0].Groups[1].Value
Write-Host "    Version: $Version" -ForegroundColor Green

# ---- 2. Build ----
if (-not $SkipBuild) {
    Write-Host "==> Build firmware ..." -ForegroundColor Cyan
    if (-not (Test-Path $PioExe)) {
        Write-Error "pio.exe not found: $PioExe"
        exit 1
    }
    Push-Location $ProjectRoot
    $prevEap = $ErrorActionPreference
    $ErrorActionPreference = "Continue"   # pio 会往 stderr 打日志，避免被当成终止错误
    & $PioExe run
    $exitCode = $LASTEXITCODE
    $ErrorActionPreference = $prevEap
    Pop-Location
    if ($exitCode -ne 0) {
        Write-Error "Build FAILED (exit=$exitCode)"
        exit 1
    }
} else {
    Write-Host "==> Skip build (-SkipBuild)" -ForegroundColor Yellow
}

if (-not (Test-Path $BinFile)) {
    Write-Error "Build artifact not found: $BinFile"
    exit 1
}

$binSize = (Get-Item $BinFile).Length
Write-Host "    Firmware size: $([math]::Round($binSize/1MB, 2)) MB" -ForegroundColor Green

# ---- 3. Prepare output ----
New-Item -ItemType Directory -Force -Path $OutDir | Out-Null

$binName   = "pm2_fan_v$Version.bin"
$binDest   = Join-Path $OutDir $binName
$jsonDest  = Join-Path $OutDir "version.json"

if (Test-Path $binDest) { Remove-Item $binDest -Force }
Copy-Item $BinFile $binDest

# ---- 4. Generate version.json ----
# gh-pages 若配置了 CNAME（自定义域名），下载地址必须用该域名，
# 否则设备会去访问国内不可达的 github.io
$publicBase = $PagesUrl
try {
    Invoke-Git fetch origin gh-pages --quiet | Out-Null
    $cname = (@(Invoke-Git show "origin/gh-pages:CNAME") | Select-Object -First 1)
    if ($cname -and $cname.Trim()) {
        $publicBase = "https://" + $cname.Trim()
        Write-Host "    CNAME: $($cname.Trim())" -ForegroundColor Green
    }
} catch {
    Write-Host "    未读到 gh-pages CNAME，使用默认地址 $PagesUrl" -ForegroundColor DarkYellow
}

$downloadUrl = "$publicBase/firmware/$binName"
$json = @"
{
  "version": "$Version",
  "url": "$downloadUrl",
  "size": $binSize,
  "build_time": "$(Get-Date -Format 'yyyy-MM-dd HH:mm:ss')"
}
"@
$json | Set-Content -Path $jsonDest -Encoding UTF8

Write-Host ""
Write-Host "==> Output files" -ForegroundColor Cyan
Write-Host "    $binDest"
Write-Host "    $jsonDest"

Write-Host ""
Write-Host "==> version.json content" -ForegroundColor Cyan
Get-Content $jsonDest | ForEach-Object { Write-Host "    $_" }

Write-Host ""
Write-Host "==> Validation" -ForegroundColor Cyan
Write-Host "    OTA_CHECK_URL -> $publicBase/firmware/version.json" -ForegroundColor Yellow
Write-Host "    Firmware URL  -> $downloadUrl" -ForegroundColor Yellow

# ---- 5. Auto push to gh-pages ----
if ($AutoPush) {
    Write-Host ""
    Write-Host "==> Push to gh-pages branch ..." -ForegroundColor Cyan

    Push-Location $ProjectRoot
    $wtDir   = Join-Path $env:TEMP ("esp32_pm25_gh_pages_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
    $wtReady = $false
    try {
        $curBranch = (@(Invoke-Git rev-parse --abbrev-ref HEAD) | Select-Object -First 1).Trim()
        if ($curBranch -eq "gh-pages") {
            throw "当前在 gh-pages 分支，请先 git checkout main 再发布"
        }

        $remoteHeads = @(Invoke-Git ls-remote --heads origin gh-pages | Where-Object { $_.Trim() })
        $hasRemote   = $remoteHeads.Count -gt 0

        # 用临时 worktree 发布：不改动当前分支和工作区（config.h 未提交也不会挡路）
        if ($hasRemote) {
            Invoke-Git fetch origin gh-pages | Out-Null
            Invoke-Git worktree add --detach $wtDir origin/gh-pages | Out-Null
        } else {
            Invoke-Git worktree add --orphan -B gh-pages $wtDir | Out-Null
        }
        $wtReady = $true

        $fwDir = Join-Path $wtDir "firmware"
        New-Item -ItemType Directory -Force -Path $fwDir | Out-Null
        Get-ChildItem -Path $fwDir -Filter "*.bin" -ErrorAction SilentlyContinue | Remove-Item -Force

        Copy-Item $binDest  $fwDir -Force
        Copy-Item $jsonDest $fwDir -Force

        $indexHtml = Join-Path $wtDir "index.html"
        if (-not (Test-Path $indexHtml)) {
            '<!doctype html><title>ESP32 PM2.5 OTA</title><p>Firmware: <a href="firmware/">firmware/</a></p><p>Version: <a href="firmware/version.json">version.json</a></p>' |
                Set-Content -Path $indexHtml -Encoding UTF8
        }

        Push-Location $wtDir
        try {
            Invoke-Git add -A -f -- firmware index.html | Out-Null
            $changes = @(Invoke-Git status --porcelain | Where-Object { $_.Trim() })

            if ($changes.Count -eq 0) {
                Write-Host "    gh-pages 上已是相同内容，无变更可提交" -ForegroundColor Yellow
            } else {
                Invoke-Git commit -m "OTA: release v$Version" | ForEach-Object { Write-Host "    $_" }
                Invoke-Git push origin "HEAD:refs/heads/gh-pages" | ForEach-Object { Write-Host "    $_" }

                $headSha   = (@(Invoke-Git rev-parse HEAD) | Select-Object -First 1).Trim()
                $remoteSha = (((@(Invoke-Git ls-remote origin gh-pages | Where-Object { $_.Trim() })[0]) -split '\s+')[0])
                if ($remoteSha -ne $headSha) {
                    throw "push 后远端 gh-pages ($remoteSha) 与本地提交 ($headSha) 不一致"
                }
                Write-Host "    远端 gh-pages 已更新: $remoteSha" -ForegroundColor Green
            }
        } finally {
            Pop-Location
        }

        # 修正历史遗留的本地 gh-pages（旧脚本可能把它建成了 main 的副本）
        try {
            Invoke-Git fetch origin gh-pages | Out-Null
            Invoke-Git branch -f gh-pages origin/gh-pages | Out-Null
        } catch {
            Write-Host "    跳过本地 gh-pages 同步: $($_.Exception.Message)" -ForegroundColor DarkYellow
        }
    } finally {
        if ($wtReady) {
            try {
                Invoke-Git worktree remove --force $wtDir | Out-Null
            } catch {
                Remove-Item $wtDir -Recurse -Force -ErrorAction SilentlyContinue
                try { Invoke-Git worktree prune | Out-Null } catch { }
            }
        }
        Pop-Location
    }

    Write-Host "    OK - pushed to gh-pages" -ForegroundColor Green
    Write-Host "    Public URL: $publicBase" -ForegroundColor Green
    Write-Host "    (Allow 1-2 min for Pages deploy)" -ForegroundColor Yellow
} else {
    Write-Host ""
    Write-Host "==> 未推送（缺少 -AutoPush）" -ForegroundColor Yellow
    Write-Host "    运行: .\scripts\release_ota.ps1 -AutoPush"
}

Write-Host ""
Write-Host "==> Done." -ForegroundColor Green
