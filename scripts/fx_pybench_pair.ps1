# Runs tests/fx/bench/pybench.py in native x64 Blender and in ARM64 Blender
# under fx simultaneously, one on each P-core (logical 0 and 2 on the
# i7-1355U), swapping cores every pair, so machine load affects both
# equally. Prints per-test seconds and fx/native ratios per pair, then the
# median ratio per test over all pairs and the geometric mean over tests.
#
# The fx process inherits the caller's environment (TRANSMUTE_FX_CACHE_DIR,
# TRANSMUTE_FX_BACKGROUND_AOT, TRANSMUTE_FX_CORE, ...); -CacheDir and
# -Env 'NAME=value' set variables for the fx process only. Run one warm-up
# pair (-Warmup, default 1, not counted) so the translation cache is warm.
# -RefFx (with -RefCacheDir, -RefEnv) replaces native Blender by another fx
# build or configuration: the ratios are then fx / reference fx (A/B runs).
# Use -NativeBlender to select the x64 build matching the ARM64 build hash.
param(
    [Parameter(Mandatory = $true)] [string] $Fx,
    [ValidateRange(1, 2147483647)] [int] $Pairs = 4,
    [ValidateRange(0, 2147483647)] [int] $Warmup = 1,
    [ValidateCount(2, 2)] [long[]] $Masks = @(1, 4),
    [string] $CacheDir,
    [string[]] $Env = @(),
    [string] $RefFx,
    [string] $RefCacheDir,
    [string[]] $RefEnv = @(),
    [string] $Script = "$PSScriptRoot\..\tests\fx\bench\pybench.py",
    [string] $NativeBlender
)
$ErrorActionPreference = 'Stop'
$repo = (Resolve-Path "$PSScriptRoot\..").Path
$arm = Join-Path $repo "artifacts\arm64-stage\Blender Foundation\Blender 4.5\blender.exe"
if (!$NativeBlender) {
    $NativeBlender = Join-Path $repo 'artifacts\x64\blender-4.5.14-windows-x64\blender.exe'
    if (!(Test-Path -LiteralPath $NativeBlender)) { $NativeBlender = 'C:\Program Files\Blender Foundation\Blender 4.5\blender.exe' }
}
$defaultSuite = (Resolve-Path $Script).Path -eq (Join-Path $repo 'tests\fx\bench\pybench.py')
$self = [Diagnostics.Process]::GetCurrentProcess()

function Start-Bench([string]$mode, [long]$mask) {
    $bargs = @('--factory-startup', '-b', '--python-exit-code', '9', '--python', $Script)
    $cache = $CacheDir; $vars = $Env
    if ($mode -eq 'fx') { $exe = $Fx; $argv = @($arm) + $bargs }
    elseif ($RefFx) { $exe = $RefFx; $argv = @($arm) + $bargs; $cache = $RefCacheDir; $vars = $RefEnv }
    else { $exe = $NativeBlender; $argv = $bargs }
    $psi = New-Object System.Diagnostics.ProcessStartInfo
    $psi.FileName = $exe
    $psi.Arguments = ($argv | ForEach-Object { if ($_ -match '[\s"]') { '"' + $_ + '"' } else { $_ } }) -join ' '
    $psi.UseShellExecute = $false
    $psi.CreateNoWindow = $true
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    if ($mode -eq 'fx' -or $RefFx) {
        if ($cache) { $psi.EnvironmentVariables['TRANSMUTE_FX_CACHE_DIR'] = $cache }
        foreach ($kv in $vars) {
            $i = $kv.IndexOf('=')
            if ($i -gt 0) { $psi.EnvironmentVariables[$kv.Substring(0, $i)] = $kv.Substring($i + 1) }
        }
    }
    $saved = $self.ProcessorAffinity
    try {
        $self.ProcessorAffinity = [IntPtr]$mask
        $p = [System.Diagnostics.Process]::Start($psi)
    } finally { $self.ProcessorAffinity = $saved }
    [pscustomobject]@{ p = $p; out = $p.StandardOutput.ReadToEndAsync(); err = $p.StandardError.ReadToEndAsync() }
}
function Get-BenchTimes($r) {
    $r.p.WaitForExit()
    if ($r.p.ExitCode -ne 0) {
        $detail = ($r.err.Result -split "`n" | Select-Object -Last 8) -join ' '
        throw "Blender exited with $($r.p.ExitCode): $detail"
    }
    if ($r.out.Result -notmatch '(?m)^Blender (.+?) \(hash (\S+) ') { throw 'Missing Blender build hash' }
    $build = "$($Matches[1]) $($Matches[2])"
    $t = [ordered]@{}
    $results = @{}
    foreach ($line in $r.out.Result -split "`n") {
        if ($line -notmatch '^PYBENCH\s+(\S+)\s+([0-9.]+)(?:\s+result=(\S+))?\s*$') { continue }
        $name = $Matches[1]
        if ($t.Contains($name) -or [double]$Matches[2] -le 0) { throw "Invalid timing for $name" }
        $t[$name] = [double]$Matches[2]
        $results[$name] = $Matches[3]
        if ($defaultSuite -and !$results[$name]) { throw "Missing result for $name" }
    }
    if (!$t.Count -or ($defaultSuite -and $t.Count -ne 12)) { throw "Incomplete PYBENCH output ($($t.Count) tests)" }
    [pscustomobject]@{ Build = $build; Times = $t; Results = $results }
}
function Median([double[]]$v) {
    $s = $v | Sort-Object
    if ($s.Count % 2) { $s[[int][math]::Floor($s.Count / 2)] } else { ($s[$s.Count / 2 - 1] + $s[$s.Count / 2]) / 2 }
}

$ratios = [ordered]@{}
$nat = [ordered]@{}
$fxs = [ordered]@{}
for ($i = -$Warmup; $i -lt $Pairs; $i++) {
    $k = [math]::Abs($i)
    $mn = $Masks[$k % 2]; $mf = $Masks[($k + 1) % 2]
    $n = $f = $null
    try {
        $n = Start-Bench 'native' $mn
        $f = Start-Bench 'fx' $mf
        $ref = Get-BenchTimes $n
        $run = Get-BenchTimes $f
    } finally {
        foreach ($child in @($n, $f)) {
            if ($child) { $child.p.WaitForExit(); $child.p.Dispose() }
        }
    }
    if ($ref.Build -ne $run.Build) { throw "Blender mismatch ($($ref.Build) vs $($run.Build)). Select a matching -NativeBlender." }
    if ($i -eq -$Warmup) { "Blender $($run.Build)" }
    $tn = $ref.Times; $tf = $run.Times
    if ($tn.Count -ne $tf.Count) { throw 'Different test counts' }
    foreach ($name in $tn.Keys) {
        if (!$tf.Contains($name) -or $ref.Results[$name] -cne $run.Results[$name]) { throw "Result mismatch for $name" }
    }
    if ($i -lt 0) { "warm-up pair done ({0} fx tests)" -f $tf.Count; continue }
    $line = @()
    foreach ($name in $tn.Keys) {
        $r = $tf[$name] / $tn[$name]
        if (-not $ratios.Contains($name)) { $ratios[$name] = @(); $nat[$name] = @(); $fxs[$name] = @() }
        $ratios[$name] += $r; $nat[$name] += $tn[$name]; $fxs[$name] += $tf[$name]
        $line += ('{0} {1:N2}' -f $name, $r)
    }
    'pair {0} (native mask {1}, fx mask {2}): {3}' -f $i, $mn, $mf, ($line -join '  ')
}
''
'{0,-14} {1,10} {2,10} {3,8}' -f 'test', 'native s', 'fx s', 'fx/nat'
$logs = @()
foreach ($name in $ratios.Keys) {
    $m = Median $ratios[$name]
    $logs += [math]::Log($m)
    '{0,-14} {1,10:N4} {2,10:N4} {3,8:N3}' -f $name, (Median $nat[$name]), (Median $fxs[$name]), $m
}
if ($logs.Count) { 'geomean of median ratios {0:N3}' -f [math]::Exp(($logs | Measure-Object -Sum).Sum / $logs.Count) }
