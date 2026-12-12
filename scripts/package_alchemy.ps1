<#
.SYNOPSIS
  Stages a self-contained, zero-config Alchemy desktop & CLI distribution on Windows.

.DESCRIPTION
  Copies Alchemy.exe (GUI desktop app launcher), alchemy-fx.exe, fx-cache-fold.exe,
  m2v_capi.dll (if present), every canonical artifacts/alchemy-*-arm64 guest runtime
  (preserving each directory's provenance.json verbatim), README.txt, and licenses
  into one relocatable directory. Running `<out>\Alchemy.exe` opens the Alchemy Desktop
  App with zero flags and automatically discovers `<out>\runtimes\*` and `<out>\m2v_capi.dll`.

.EXAMPLE
  scripts/package_alchemy.ps1 -BuildDir build-fx -OutputDir dist/alchemy-win64 -Version 0.1.0 -Zip -Installer
#>
param(
    [string]$BuildDir = 'build-fx',
    [string]$Config = 'Release',
    [string]$OutputDir = 'dist/alchemy-win64',
    [string]$ArtifactsDir = 'artifacts',
    [string]$M2vCapi = '',
    [string]$MslClang = '',
    [string]$Version = '0.1.0',
    [string]$ArchivePath = '',
    [switch]$Zip,
    [switch]$Installer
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
$desktop = Find-Binary 'Alchemy-Desktop.exe'
if (-not $desktop) { throw "Alchemy-Desktop.exe not found under $buildRoot (config $Config)" }

if (Test-Path -LiteralPath $outRoot) {
    Remove-Item -LiteralPath $outRoot -Recurse -Force
}
$null = New-Item -ItemType Directory -Force -Path $outRoot
$runtimesOut = Join-Path $outRoot 'runtimes'
$null = New-Item -ItemType Directory -Force -Path $runtimesOut

# 1. Core executables (including Alchemy.exe native desktop app launcher)
Copy-Item -LiteralPath $desktop -Destination (Join-Path $outRoot 'Alchemy.exe')
foreach ($exe in @('alchemy-fx.exe', 'fx-cache-fold.exe', 'transmute-fx.exe')) {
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
            Where-Object { $_.Extension -in @('.dylib', '') -or $_.Name -in @('Combine', 'CryptoKit', 'SwiftUI', 'DeveloperToolsSupport') -or $_.Name -like 'LICENSE*' } |
            ForEach-Object { Copy-Item -LiteralPath $_.FullName -Destination (Join-Path $dest $_.Name) -Force }
        ++$stagedRuntimes
        Write-Host "Staged runtime: runtimes/$($dir.Name)"
    }
}

# 3b. Optional bundled 7-Zip (for zero-config .dmg extraction on clean user machines)
$sevenZipExe = @(
    $env:ALCHEMY_7Z,
    (Get-Command 7z.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue),
    'C:\Program Files\7-Zip\7z.exe',
    'C:\Program Files (x86)\7-Zip\7z.exe'
) | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
if ($sevenZipExe) {
    $szDir = Split-Path -Parent $sevenZipExe
    $toolsOut = Join-Path $outRoot 'tools'
    $null = New-Item -ItemType Directory -Force -Path $toolsOut
    Copy-Item -LiteralPath $sevenZipExe -Destination (Join-Path $toolsOut '7z.exe') -Force
    foreach ($extra in @('7z.dll', 'License.txt')) {
        $extraSrc = Join-Path $szDir $extra
        if (Test-Path -LiteralPath $extraSrc -PathType Leaf) {
            $destName = if ($extra -eq 'License.txt') { '7z-License.txt' } else { $extra }
            Copy-Item -LiteralPath $extraSrc -Destination (Join-Path $toolsOut $destName) -Force
        }
    }
    Write-Host "Staged DMG extractor: tools/7z.exe"
} else {
    Write-Host "Note: 7z.exe not found; .dmg extraction will look for user-installed 7-Zip at runtime"
}

# 3c. Optional self-contained runtime MSL compiler (minimal backend-less clang.exe)
$mslClangCandidates = @()
if ($MslClang) { $mslClangCandidates += $MslClang }
if ($env:ALCHEMY_MSL_CLANG_BUNDLE) { $mslClangCandidates += $env:ALCHEMY_MSL_CLANG_BUNDLE }
$mslClangCandidates += @(
    (Join-Path $artifactsRoot 'alchemy-msl-clang-win64/clang.exe'),
    (Join-Path $artifactsRoot 'alchemy-msl-clang/clang.exe')
)
$mslClangSrc = $mslClangCandidates | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
if ($mslClangSrc) {
    $tcOut = Join-Path $outRoot 'toolchain/bin'
    $null = New-Item -ItemType Directory -Force -Path $tcOut
    Copy-Item -LiteralPath $mslClangSrc -Destination (Join-Path $tcOut 'clang.exe') -Force
    $licSrc = Join-Path (Split-Path -Parent $mslClangSrc) 'LLVM-LICENSE.txt'
    if (Test-Path -LiteralPath $licSrc -PathType Leaf) {
        Copy-Item -LiteralPath $licSrc -Destination (Join-Path $outRoot 'toolchain/LLVM-LICENSE.txt') -Force
    }
    Write-Host "Staged self-contained MSL compiler: toolchain/bin/clang.exe"
} else {
    Write-Host "Note: bundled minimal clang.exe not found; runtime MSL source compilation will use host Clang if installed"
}

# 4. Licenses, notices, and Quick Start README
foreach ($doc in @('THIRD_PARTY_NOTICES.md', 'LICENSE')) {
    $docPath = Join-Path $repoRoot $doc
    if (Test-Path -LiteralPath $docPath -PathType Leaf) {
        Copy-Item -LiteralPath $docPath -Destination (Join-Path $outRoot $doc) -Force
    }
}

$readme = @"
Alchemy $Version — ARM64 macOS Application Runner for Windows x64
=================================================================

Quick Start (Desktop App):
  1. Double-click Alchemy.exe to open the Alchemy Desktop App.
  2. Click "+ Install App" (or drag any ARM64 macOS .dmg, .zip, .pkg, or .app
     directly onto Alchemy.exe or into the Install Package dropzone).
  3. Click Launch on any installed app!

Notes:
  - Installing .dmg disk images uses 7-Zip if installed (7z.exe on PATH,
    C:\Program Files\7-Zip\7z.exe, or placed in tools\7z.exe next to Alchemy.exe).
  - .zip and .app bundles install with zero external tools.
  - Bundled guest runtimes in runtimes\ and m2v_capi.dll are discovered automatically.

Command Line:
  alchemy-fx.exe ui
  alchemy-fx.exe install <MyApp.dmg | MyApp.zip | MyApp.app>
  alchemy-fx.exe list
  alchemy-fx.exe run <AppName>
  alchemy-fx.exe doctor <MyApp.app>
"@
Set-Content -LiteralPath (Join-Path $outRoot 'README.txt') -Value $readme -Encoding UTF8

Write-Host "Packaged Alchemy $Version distribution at $outRoot ($stagedRuntimes guest runtime packs)"

if ($Zip) {
    $zipPath = if ($ArchivePath) {
        if ([IO.Path]::IsPathRooted($ArchivePath)) { $ArchivePath } else { Join-Path $repoRoot $ArchivePath }
    } else {
        "$outRoot.zip"
    }
    $zipParent = Split-Path -Parent $zipPath
    if ($zipParent) { $null = New-Item -ItemType Directory -Force -Path $zipParent }
    if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath -Force }
    Compress-Archive -Path "$outRoot\*" -DestinationPath $zipPath -CompressionLevel Optimal
    Write-Host "Created archive: $zipPath"
}

if ($Installer) {
    $iss = Join-Path $repoRoot 'packaging/windows/alchemy.iss'
    if (-not (Test-Path -LiteralPath $iss -PathType Leaf)) { throw "Inno Setup script not found: $iss" }
    $isccCandidates = @(
        (Get-Command iscc.exe -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -ErrorAction SilentlyContinue),
        'C:\Program Files (x86)\Inno Setup 6\ISCC.exe',
        'C:\Program Files\Inno Setup 6\ISCC.exe',
        (Join-Path $env:LOCALAPPDATA 'Programs\Inno Setup 6\ISCC.exe')
    )
    $iscc = $isccCandidates | Where-Object { $_ -and (Test-Path -LiteralPath $_ -PathType Leaf) } | Select-Object -First 1
    if (-not $iscc) { throw 'Inno Setup (ISCC.exe) not found; install Inno Setup 6 or omit -Installer' }
    $distParent = Split-Path -Parent $outRoot
    & $iscc "/DAppVersion=$Version" "/DSourceDir=$outRoot" "/DOutputDir=$distParent" "/DOutputBaseName=Alchemy-$Version-windows-x64-setup" $iss
    if ($LASTEXITCODE -ne 0) { throw "ISCC failed with exit code $LASTEXITCODE" }
    Write-Host "Created Windows installer: $(Join-Path $distParent "Alchemy-$Version-windows-x64-setup.exe")"
}
