# Build the macOS ARM64 demo using only the staged SDK and the build's tools.
param(
    [string] $Build = 'build-fx',
    [string] $Sdk = 'artifacts/AlchemySDK-arm64',
    [string] $OutDir = 'artifacts/metalfx-render',
    [switch] $Rebase
)
$ErrorActionPreference = 'Stop'
$buildPath = (Resolve-Path -LiteralPath $Build).Path
$sdkPath = (Resolve-Path -LiteralPath $Sdk).Path
$cache = Get-Content -LiteralPath (Join-Path $buildPath 'CMakeCache.txt')
function Get-AlchemyRenderTool([string] $Key) {
    $entry = $cache | Where-Object { $_ -like "${Key}:*=*" } | Select-Object -First 1
    if (-not $entry) { throw "Configure $Key in $Build first" }
    return ($entry -split '=', 2)[1]
}
$clang = Get-AlchemyRenderTool 'ALCHEMY_CLANG'
$lld = Get-AlchemyRenderTool 'ALCHEMY_LD64_LLD'
$engine = Join-Path $buildPath 'Release/alchemy-fx.exe'
$out = (New-Item -ItemType Directory -Force -Path $OutDir).FullName
if ($out -notmatch '^[A-Za-z]:\\') { throw 'Output must be on a local Windows drive' }
$guestPath = '/Volumes/' + $out[0] + ($out.Substring(2) -replace '\\', '/')
$scratch = (New-Item -ItemType Directory -Force -Path (Join-Path $buildPath 'metalfx-demo')).FullName
& $clang --target=arm64-apple-macos11 -isysroot $sdkPath -O2 -ffp-contract=off -fno-math-errno `
    -fblocks -fno-exceptions -fno-objc-exceptions -Wall -Wextra -Werror `
    -c "$PSScriptRoot/render.m" -o "$scratch/render.o"
if ($LASTEXITCODE) { throw "Clang exited $LASTEXITCODE" }
& $lld -arch arm64 -platform_version macos 11.0 11.0 -syslibroot $sdkPath -fixup_chains -e _main `
    "$scratch/render.o" -framework MetalFX -framework Metal -framework Foundation -framework CoreGraphics `
    -framework ImageIO -framework CoreServices -framework CoreFoundation -lobjc -lSystem -o "$scratch/render"
if ($LASTEXITCODE) { throw "Mach-O link failed with $LASTEXITCODE" }
$env:ALCHEMY_GUI_CLOAK = '1'
$env:ALCHEMY_GUI_NO_ACTIVATE = '1'
$env:ALCHEMY_GUI_NO_CRASH_DIALOG = '1'
$env:ALCHEMY_NETWORK = 'loopback'
Remove-Item Env:ALCHEMY_PROBE_MISSING -ErrorAction SilentlyContinue
$options = @()
if ($Rebase) { $options = @('--load-base', '0x120000000') }
& $engine @options "$scratch/render" $guestPath
if ($LASTEXITCODE -eq 77) { throw 'Both MetalFX compute scalers must be supported by this build and device' }
if ($LASTEXITCODE) { throw "Guest exited $LASTEXITCODE" }
Write-Output "PNG output in $out"
