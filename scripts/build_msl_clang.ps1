<#
.SYNOPSIS
  Builds a minimal, backend-less standalone clang.exe from pinned LLVM 19.1.5
  for Alchemy's self-contained runtime MSL shader compiler (newLibraryWithSource:).

.DESCRIPTION
  Alchemy's MSL frontend runs clang with `-x clcpp -cl-no-stdinc -target spir64-unknown-unknown
  -S -emit-llvm`, so it needs zero native CPU backends, zero system headers, zero resource
  headers, and zero runtime DLLs. Building with -DLLVM_TARGETS_TO_BUILD="" and static MSVC
  CRT produces a single portable clang.exe (~20-25 MB uncompressed, ~7 MB LZMA2).
#>
param(
    [string]$SourceDirectory = "$PSScriptRoot/../artifacts/alchemy-msl-llvm-source",
    [string]$BuildDirectory = "$PSScriptRoot/../artifacts/alchemy-msl-clang-build",
    [string]$OutputDirectory = "$PSScriptRoot/../artifacts/alchemy-msl-clang-win64",
    [int]$Jobs = [Environment]::ProcessorCount,
    [switch]$Fetch
)
$ErrorActionPreference = 'Stop'
$llvmTag = 'llvmorg-19.1.5'
$llvmCommit = 'ab4b5a2db582958af1ee308a790cfdb42bd24720'

if (!(Test-Path -LiteralPath "$SourceDirectory/llvm/CMakeLists.txt")) {
    if (!$Fetch) { throw "LLVM source missing at $SourceDirectory. Pass -Fetch to clone pinned $llvmTag." }
    & git -c core.longpaths=true clone --filter=blob:none --sparse --depth 1 --branch $llvmTag https://github.com/llvm/llvm-project.git $SourceDirectory
    if ($LASTEXITCODE) { throw 'LLVM source fetch failed' }
    & git -C $SourceDirectory sparse-checkout set llvm clang cmake third-party
    if ($LASTEXITCODE) { throw 'LLVM sparse checkout failed' }
}
$actual = (& git -C $SourceDirectory rev-parse HEAD).Trim()
if ($actual -ne $llvmCommit) { throw "Expected LLVM $llvmTag commit $llvmCommit; found $actual" }

$cmakeArgs = @(
    '-S', "$SourceDirectory/llvm",
    '-B', $BuildDirectory,
    '-G', 'Ninja',
    '-DCMAKE_BUILD_TYPE=MinSizeRel',
    '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
    '-DLLVM_ENABLE_PROJECTS=clang',
    '-DLLVM_TARGETS_TO_BUILD=',
    '-DLLVM_INCLUDE_BENCHMARKS=OFF',
    '-DLLVM_INCLUDE_EXAMPLES=OFF',
    '-DLLVM_INCLUDE_TESTS=OFF',
    '-DLLVM_INCLUDE_DOCS=OFF',
    '-DLLVM_INCLUDE_UTILS=OFF',
    '-DLLVM_BUILD_TOOLS=OFF',
    '-DLLVM_ENABLE_ZLIB=OFF',
    '-DLLVM_ENABLE_ZSTD=OFF',
    '-DLLVM_ENABLE_LIBXML2=OFF',
    '-DLLVM_ENABLE_TERMINFO=OFF',
    '-DLLVM_ENABLE_BINDINGS=OFF',
    '-DLLVM_ENABLE_OCAMLDOC=OFF',
    '-DCLANG_ENABLE_ARCMT=OFF',
    '-DCLANG_ENABLE_STATIC_ANALYZER=OFF',
    '-DCLANG_INCLUDE_TESTS=OFF',
    '-DCLANG_INCLUDE_DOCS=OFF',
    '-DCLANG_BUILD_TOOLS=ON'
)
& cmake @cmakeArgs
if ($LASTEXITCODE) { throw 'CMake configure for minimal MSL clang failed' }

& cmake --build $BuildDirectory --target clang -j $Jobs
if ($LASTEXITCODE) { throw 'Minimal MSL clang build failed' }

$clangExe = Join-Path $BuildDirectory 'bin/clang.exe'
if (!(Test-Path -LiteralPath $clangExe -PathType Leaf)) { throw "Built clang.exe not found at $clangExe" }

$null = New-Item -ItemType Directory -Force -Path $OutputDirectory
Copy-Item -LiteralPath $clangExe -Destination (Join-Path $OutputDirectory 'clang.exe') -Force
foreach ($lic in @("$SourceDirectory/clang/LICENSE.TXT", "$SourceDirectory/llvm/LICENSE.TXT")) {
    if (Test-Path -LiteralPath $lic -PathType Leaf) {
        Copy-Item -LiteralPath $lic -Destination (Join-Path $OutputDirectory 'LLVM-LICENSE.txt') -Force
        break
    }
}
$hash = (Get-FileHash -LiteralPath (Join-Path $OutputDirectory 'clang.exe') -Algorithm SHA256).Hash.ToLowerInvariant()
$size = (Get-Item -LiteralPath (Join-Path $OutputDirectory 'clang.exe')).Length
$prov = @{
    source = "https://github.com/llvm/llvm-project.git"
    tag = $llvmTag
    commit = $llvmCommit
    license = "Apache-2.0 WITH LLVM-exception"
    targets = ""
    binary = "clang.exe"
    sha256 = $hash
    bytes = $size
} | ConvertTo-Json -Depth 3
Set-Content -LiteralPath (Join-Path $OutputDirectory 'provenance.json') -Value $prov -Encoding UTF8
Write-Host "Built minimal MSL clang.exe at $OutputDirectory/clang.exe ($('{0:N1}' -f ($size / 1MB)) MiB)"
