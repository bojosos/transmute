<#
.SYNOPSIS
  Stages a self-contained, zero-config Alchemy distribution directory on Windows.

.DESCRIPTION
  Copies alchemy-fx.exe, fx-cache-fold.exe (if built), transmute-fx.exe (if built),
  m2v_capi.dll (if present), every canonical artifacts/alchemy-*-arm64 guest runtime
  (preserving each directory's provenance.json verbatim), and THIRD_PARTY_NOTICES.md
  into one relocatable directory. Running `<out>\alchemy-fx.exe` from that directory
  automatically discovers `<out>\runtimes\*` and `<out>\m2v_capi.dll` with zero flags.

.EXAMPLE
  scripts/package_alchemy.ps1 -BuildDir build-fx -OutputDir dist/alchemy-win64
#>
param(
    [string]$BuildDir = 'build-fx',
    [string]$Config = 'Release',
    [string]$OutputDir = 'dist/alchemy-win64',
    [string]$ArtifactsDir = 'artifacts',
    [string]$M2vCapi = '',
    [switch]$Zip
)
$ErrorActionPreference = 'Stop'

$repoRoot = (Resolve-Path "$PSScriptRoot/..").Path
$buildRoot = if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $repoRoot $BuildDir }
$artifactsRoot = if ([IO.Path]::IsPathRooted($ArtifactsDir)) { $ArtifactsDir } else { Join-Path $repoRoot $ArtifactsDir }
$outRoot = if ([IO.Path]::IsPathRooted($OutputDir)) { $OutputDir } else { Join-Path $repoRoot $OutputDir }

function Find-Binary([string]$Name) {
    foreach ($candidate in @(
        (Join-Path $buildRoot "$Config/$Name"),
        (Join-Path $buildRoot $Name)
    )) {
        if (Test-Path -LiteralPath $candidate -PathType Leaf) { return $candidate }
    }
    return $null
}

$alchemyFx = Find-Binary 'alchemy-fx.exe'
if (-not $alchemyFx) { throw "alchemy-fx.exe not found under $buildRoot (config $Config)" }

if (Test-Path -LiteralPath $outRoot) {
    Remove-Item -LiteralPath $outRoot -Recurse -Force
}
$null = New-Item -ItemType Directory -Force -Path $outRoot
$runtimesOut = Join-Path $outRoot 'runtimes'
$null = New-Item -ItemType Directory -Force -Path $runtimesOut

# 1. Core executables
foreach ($exe in @('alchemy-fx.exe', 'alchemy.exe', 'fx-cache-fold.exe', 'transmute-fx.exe')) {
    $src = Find-Binary $exe
    if ($src) {
        Copy-Item -LiteralPath $src -Destination (Join-Path $outRoot $exe) -Force
        Write-Host "Staged binary: $exe"
    }
}

# 2. Optional AIR-to-Vulkan translator (LGPL runtime plugin, discovered beside alchemy-fx.exe)
$m2vCandidates = @()
if ($M2vCapi) { $m2vCandidates += $M2vCapi }
if ($env:ALCHEMY_M2V_CAPI) { $m2vCandidates += $env:ALCHEMY_M2V_CAPI }
$m2vCandidates += @(
    (Join-Path $buildRoot "$Config/m2v_capi.dll"),
    (Join-Path $buildRoot 'm2v_capi.dll'),
    (Join-Path $artifactsRoot 'm2v-capi/m2v_capi.dll'),
    (Join-Path $artifactsRoot 'm2v-capi/bin/m2v_capi.dll'),
    (Join-Path $artifactsRoot 'm2v-capi/Release/m2v_capi.dll')
)
$m2vSrc = $m2vCandidates | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
if ($m2vSrc) {
    Copy-Item -LiteralPath $m2vSrc -Destination (Join-Path $outRoot 'm2v_capi.dll') -Force
    Write-Host "Staged AIR translator: m2v_capi.dll"
    foreach ($lgplDoc in @('COPYING', 'COPYING.LESSER')) {
        $lgplSrc = Join-Path $repoRoot "external/m2v-capi/$lgplDoc"
        if (Test-Path -LiteralPath $lgplSrc -PathType Leaf) {
            Copy-Item -LiteralPath $lgplSrc -Destination (Join-Path $outRoot $lgplDoc) -Force
            Write-Host "Staged AIR translator license: $lgplDoc"
        }
    }
} else {
    Write-Host "Note: m2v_capi.dll not found; precompiled .metallib translation will be unavailable until built via scripts/m2v/build_capi.ps1"
}

# 3. Canonical guest runtime libraries (preserve provenance.json verbatim)
$stagedRuntimes = 0
if (Test-Path -LiteralPath $artifactsRoot -PathType Container) {
    $dirs = Get-ChildItem -LiteralPath $artifactsRoot -Directory |
        Where-Object { $_.Name -match '^alchemy-[a-z0-9]+-arm64$' } |
        Sort-Object Name
    foreach ($dir in $dirs) {
        $prov = Join-Path $dir.FullName 'provenance.json'
        if (-not (Test-Path -LiteralPath $prov -PathType Leaf)) { continue }
        $dest = Join-Path $runtimesOut $dir.Name
        $null = New-Item -ItemType Directory -Force -Path $dest
        Copy-Item -LiteralPath $prov -Destination (Join-Path $dest 'provenance.json') -Force
        Get-ChildItem -LiteralPath $dir.FullName -File |
            Where-Object { $_.Extension -in @('.dylib', '') -or $_.Name -in @('Combine', 'CryptoKit', 'SwiftUI', 'DeveloperToolsSupport') } |
            ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $dest $_.Name) -Force }
        ++$stagedRuntimes
        Write-Host "Staged runtime: runtimes/$($dir.Name)"
    }
}

# 4. Licenses & notices
foreach ($doc in @('THIRD_PARTY_NOTICES.md', 'LICENSE')) {
    $docPath = Join-Path $repoRoot $doc
    if (Test-Path -LiteralPath $docPath -PathType Leaf) {
        Copy-Item -LiteralPath $docPath -Destination (Join-Path $outRoot $doc) -Force
    }
}

Write-Host "Packaged Alchemy distribution at $outRoot ($stagedRuntimes guest runtime packs)"

if ($Zip) {
    $zipPath = "$outRoot.zip"
    if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
    Compress-Archive -Path "$outRoot\*" -DestinationPath $zipPath -CompressionLevel Optimal
    Write-Host "Created archive: $zipPath"
}
