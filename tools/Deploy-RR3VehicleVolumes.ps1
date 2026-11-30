<#
.SYNOPSIS
    Install the verified ETC vehicle volumes on an existing RR3 Switch card.
.DESCRIPTION
    Defaults to a dry run. The verified DXT volumes on the PC are the rollback
    copies for a matching card. Each SD replacement is staged and verified
    before swapping it into place. Supply a closed game's mounted card root.
.EXAMPLE
    .\Deploy-RR3VehicleVolumes.ps1 -CardRoot 'X:\'
.EXAMPLE
    .\Deploy-RR3VehicleVolumes.ps1 -CardRoot 'X:\' -Apply
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$CardRoot,
    [string]$SourceRoot,
    [string]$BackupRoot,
    [switch]$Apply
)

$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
if (!$SourceRoot) { $SourceRoot = Join-Path $PSScriptRoot '..\dist\rr3-native-rehost-complete-hybrid\switch\rr3-native-rehost\data' }
if (!$BackupRoot) { $BackupRoot = Join-Path $PSScriptRoot '..\dist\rr3-native-rehost-complete-dxt\switch\rr3-native-rehost\data' }
$manifestName = 'rr3-data-manifest.json'
$vehicleVolumes = @('vehicles-modern', 'vehicles-mid', 'vehicles-classic')
$format = 'rr3-native-rehost-external-romfs-v1'

function Get-Directory([string]$Path) {
    $entry = Get-Item -LiteralPath $Path -Force
    if (!$entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular directory at $Path"
    }
    return $entry.FullName
}

function Get-RegularFile([string]$Path) {
    $entry = Get-Item -LiteralPath $Path -Force
    if ($entry.PSIsContainer -or ($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
        throw "Expected a regular file at $Path"
    }
    return $entry
}

function Read-Manifest([string]$Directory) {
    $entry = Get-RegularFile (Join-Path $Directory $manifestName)
    $manifest = [IO.File]::ReadAllText($entry.FullName) | ConvertFrom-Json
    if ($manifest.format -ne $format) { throw "Unsupported manifest at $($entry.FullName)" }
    return $manifest
}

function Get-VolumeRecord($Manifest, [string]$Name) {
    $record = $Manifest.volumes.$Name
    if ($record.file -cne "$Name.romfs" -or $record.sha256 -notmatch '^[a-fA-F0-9]{64}$' -or
        [long]$record.romfs_bytes -le 0 -or [long]$record.romfs_bytes -gt 4294967295) {
        throw "Invalid volume record for $Name"
    }
    return $record
}

function Test-FileMatch([IO.FileInfo]$File, $Record, [string]$Hash) {
    return $File.Length -eq [long]$Record.romfs_bytes -and $Hash -eq $Record.sha256
}

function Get-Sha256([string]$Path) {
    $stream = [IO.File]::OpenRead($Path)
    $sha = [Security.Cryptography.SHA256]::Create()
    try { return [BitConverter]::ToString($sha.ComputeHash($stream)).Replace('-', '') }
    finally { $stream.Dispose(); $sha.Dispose() }
}

function Confirm-File([string]$Path, $Record) {
    $file = Get-RegularFile $Path
    if ($file.Length -ne [long]$Record.romfs_bytes -or (Get-Sha256 $Path) -ne $Record.sha256) {
        throw "Length or SHA-256 mismatch at $Path"
    }
}

function Install-VerifiedFile([string]$Source, [string]$Destination, $Record) {
    $prefix = "$Destination.rr3-update-$([guid]::NewGuid().ToString('N'))"
    $staged = "$prefix.new"
    $previous = "$prefix.previous"
    try {
        [IO.File]::Copy($Source, $staged)
        Confirm-File $staged $Record
        [IO.File]::Move($Destination, $previous)
        try {
            [IO.File]::Move($staged, $Destination)
        } catch {
            [IO.File]::Move($previous, $Destination)
            throw
        }
        # A same-directory rename moves the staged file that was hash-verified.
        # If cleanup fails, keep the verified replacement and its prior copy.
        try { [IO.File]::Delete($previous) } catch { Write-Warning "Previous file retained at $previous" }
    } finally {
        try { [IO.File]::Delete($staged) } catch { Write-Warning "Staged file retained at $staged" }
    }
}

$sourceDirectory = Get-Directory $SourceRoot
$backupDirectory = Get-Directory $BackupRoot
$cardDirectory = Get-Directory $CardRoot
foreach ($child in @('switch', 'rr3-native-rehost', 'data')) {
    $cardDirectory = Get-Directory (Join-Path $cardDirectory $child)
}
if ($cardDirectory -eq $sourceDirectory -or $cardDirectory -eq $backupDirectory) {
    throw 'The card and the local source and backup must be separate directories.'
}

$hybrid = Read-Manifest $sourceDirectory
$dxt = Read-Manifest $backupDirectory
$card = Read-Manifest $cardDirectory
$originalManifestJson = $card | ConvertTo-Json -Depth 16
if ($hybrid.source_archive -notlike 'HYBRID:*') { throw 'The source must be the hybrid data set.' }
# Check the card's existing front-end and track data against the hybrid
# manifest before updating the provenance recorded by that manifest.
foreach ($name in @('core', 'gui-hd', 'gui-sd', 'tracks')) {
    $record = Get-VolumeRecord $hybrid $name
    Confirm-File (Join-Path $cardDirectory $record.file) $record
    Write-Host "$name verified on the card"
}

$plan = @(foreach ($name in $vehicleVolumes) {
    $new = Get-VolumeRecord $hybrid $name
    $old = Get-VolumeRecord $dxt $name
    $source = Join-Path $sourceDirectory $new.file
    $backup = Join-Path $backupDirectory $old.file
    $destination = Join-Path $cardDirectory $new.file
    Confirm-File $source $new
    $current = Get-RegularFile $destination
    $currentHash = Get-Sha256 $destination
    $alreadyHybrid = Test-FileMatch $current $new $currentHash
    if (!$alreadyHybrid) {
        if (!(Test-FileMatch $current $old $currentHash)) {
            throw "The card's $name matches neither the hybrid source nor its reproducible DXT backup."
        }
        Confirm-File $backup $old
    }
    $card.volumes.$name = $new
    [pscustomobject]@{
        Name = $name; Source = $source; Backup = $backup; Destination = $destination
        New = $new; Old = $old; AlreadyHybrid = $alreadyHybrid
    }
})
$card.source_archive = $hybrid.source_archive
$card.source_sha256 = $hybrid.source_sha256
# Retain the card manifest's current program record and other metadata.
$manifestJson = $card | ConvertTo-Json -Depth 16
$manifestPath = Join-Path $cardDirectory $manifestName
$needsManifest = $manifestJson -cne $originalManifestJson

$changes = @($plan | Where-Object { !$_.AlreadyHybrid })
$peakStage = [long]0
foreach ($item in $changes) {
    $peakStage = [Math]::Max($peakStage, [Math]::Max([long]$item.New.romfs_bytes, [long]$item.Old.romfs_bytes))
    Write-Host "Replace $($item.Name).romfs with SHA-256 $($item.New.sha256)"
}
foreach ($item in ($plan | Where-Object { $_.AlreadyHybrid })) { Write-Host "$($item.Name) already verified as hybrid" }
if ($changes.Count -gt 0 -or $needsManifest) {
    $free = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($cardDirectory)).AvailableFreeSpace
    if ($free -lt ($peakStage + 1MB)) {
        throw "The card has $free bytes free. Staging and rollback need $($peakStage + 1MB) free bytes."
    }
}
if (!$Apply) { Write-Host 'Dry run complete. The card was not written.'; return }

$committed = [Collections.Generic.List[object]]::new()
$localManifest = $null
try {
    foreach ($item in $changes) {
        Install-VerifiedFile $item.Source $item.Destination $item.New
        $committed.Add($item)
    }
    if ($needsManifest) {
        $localManifest = [IO.Path]::GetTempFileName()
        [IO.File]::WriteAllText($localManifest, $manifestJson, [Text.UTF8Encoding]::new($false))
        $manifestRecord = @{
            romfs_bytes = (Get-Item -LiteralPath $localManifest).Length
            sha256 = Get-Sha256 $localManifest
        }
        Install-VerifiedFile $localManifest $manifestPath $manifestRecord
    }
} catch {
    for ($i = $committed.Count - 1; $i -ge 0; --$i) {
        $item = $committed[$i]
        try { Install-VerifiedFile $item.Backup $item.Destination $item.Old }
        catch { Write-Warning "Rollback failed for $($item.Destination). Verified PC backup: $($item.Backup)" }
    }
    throw
} finally {
    if ($null -ne $localManifest) {
        try { [IO.File]::Delete($localManifest) } catch { Write-Warning "Temporary manifest retained at $localManifest" }
    }
}
Write-Host 'ETC vehicle volumes ready. Eject the card before moving it to the Switch.'
