<#
.SYNOPSIS
    Build a single self-contained All-in-One Nintendo Switch NSP for Real Racing 3 Switch.

.DESCRIPTION
    Starting from v0.43.0, this builds ONE single installable .nsp containing:
      - The native Switch NSO + NPDM + Control NACP + Icon (Title ID 0x0100AC50F00D8001)
      - Core RomFS (libRealRacing3.so, libc++_shared.so, libfmodex.so, libNimble.so, UI fonts, boot splash)
      - Unified deduplicated RR3 game data + HD Vehicles + HD Tracks + HD 3D Models (/rr3data/...)
      - ALL installed AC car mods + AC track mods + 256x116 preview.png thumbnails (/mods/...)

    Players install ONE single .nsp via DBI / Tinfoil / Awoo / Goldleaf — zero manual SD card
    copying, zero duplicate volumes, lower RAM (1 native romfs:/ mount instead of 14), and full
    optional SD card override support in sdmc:/switch/rr3-native-rehost/mods/.
#>
param(
    [string]$DataDir = 'E:\Eden\user\sdmc\switch\rr3-native-rehost\data',
    [string]$ModsDir = 'E:\Eden\user\sdmc\switch\rr3-native-rehost\mods',
    [string]$ApkDir  = 'E:\Eden\user\sdmc\switch\rr3-native-rehost\apk',
    [string]$DepotDir = 'E:\Eden\user\sdmc\switch\rr3-native-rehost\.depot',
    [string]$OutNsp  = '',
    [switch]$SkipCompile,
    [switch]$KeepRomfsImage
)

$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path -Parent $PSScriptRoot
$nativeRoot  = Join-Path $projectRoot 'native-switch'
$distDir     = Join-Path $projectRoot 'dist'

# Read version from native-switch/include/rr3/version.hpp
$verHdr = Get-Content -LiteralPath (Join-Path $nativeRoot 'include\rr3\version.hpp') -Raw
$verMatch = [regex]::Match($verHdr, 'RR3_PORT_VERSION\s+"([^"]+)"')
if (-not $verMatch.Success) { throw 'Could not read RR3_PORT_VERSION from version.hpp' }
$version = $verMatch.Groups[1].Value

if ($OutNsp -eq '') {
    New-Item -ItemType Directory -Force -Path $distDir | Out-Null
    $OutNsp = Join-Path $distDir ("RR3-Switch-v{0}-AllInOne.nsp" -f $version)
}

if (-not $SkipCompile) {
    Write-Host ("=== [1/3] Compiling Real Racing 3 Switch v{0} ===" -f $version) -ForegroundColor Cyan
    & (Join-Path $PSScriptRoot 'Build-NativeSwitch.ps1')
    if ($LASTEXITCODE -ne 0) { throw 'Build-NativeSwitch.ps1 failed.' }
}

$romfsStage = Join-Path $nativeRoot 'allinone-stage'
New-Item -ItemType Directory -Force -Path $romfsStage | Out-Null
$romfsImg = Join-Path $romfsStage ("rr3-v{0}-allinone.romfs" -f $version)

Write-Host ("=== [2/3] Streaming deduplicated All-in-One RomFS ({0}) ===" -f $romfsImg) -ForegroundColor Cyan
$pyArgs = @(
    '-3', (Join-Path $PSScriptRoot 'build_allinone_romfs.py'),
    '--core-romfs', (Join-Path $nativeRoot 'romfs'),
    '--data-dir', $DataDir,
    '--mods-dir', $ModsDir,
    '-o', $romfsImg
)
if ($ApkDir -and (Test-Path -LiteralPath $ApkDir -PathType Container)) {
    $pyArgs += @('--apk-dir', $ApkDir)
}
if ($DepotDir -and (Test-Path -LiteralPath $DepotDir -PathType Container)) {
    $pyArgs += @('--depot-dir', $DepotDir)
}
& py @pyArgs
if ($LASTEXITCODE -ne 0) { throw 'build_allinone_romfs.py failed.' }

Write-Host ("=== [3/3] Packing Single All-in-One Big NSP -> {0} ===" -f $OutNsp) -ForegroundColor Cyan
try {
    & (Join-Path $PSScriptRoot 'Pack-NativeSwitchNsp.ps1') `
        -ProjectRoot $projectRoot `
        -RomfsImage $romfsImg `
        -Out $OutNsp
    if ($LASTEXITCODE -ne 0) { throw 'Pack-NativeSwitchNsp.ps1 failed.' }
} finally {
    if (-not $KeepRomfsImage -and (Test-Path -LiteralPath $romfsImg)) {
        Remove-Item -LiteralPath $romfsImg -Force -ErrorAction SilentlyContinue
    }
    $sdkStage = Join-Path $nativeRoot 'nsp-sdk-stage'
    if (Test-Path -LiteralPath $sdkStage) {
        Remove-Item -LiteralPath $sdkStage -Recurse -Force -ErrorAction SilentlyContinue
    }
}

$nspInfo = Get-Item -LiteralPath $OutNsp
$sha = (Get-FileHash -LiteralPath $OutNsp -Algorithm SHA256).Hash
$shaFile = "$OutNsp.sha256.txt"
[System.IO.File]::WriteAllText($shaFile, ("{0}  {1}`n" -f $sha, $nspInfo.Name))
Write-Host ""
Write-Host ("DONE! All-in-One Big NSP ready: {0}" -f $OutNsp) -ForegroundColor Green
Write-Host ("  Size   : {0:N2} GB ({1:N0} bytes)" -f ($nspInfo.Length / 1GB), $nspInfo.Length)
Write-Host ("  SHA256 : {0}" -f $sha)
