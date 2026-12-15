# Optional CI. Reuse the objc4 binaries and upstream output expectations
# on both hosts. A filtered run merges results with any existing output, so
# keep this runtime configuration in a fresh tree separate from the gate.
param([Parameter(Mandatory)][string]$RunnerTemp)

$ErrorActionPreference = 'Stop'
$cases = 'retain-release-helpers', 'swiftobject-no-custom-core'
$source = "$RunnerTemp/conformance"
$out = "$RunnerTemp/objc4-swift"
$swift = "$RunnerTemp/guest-swift-core"
$python = if ($IsWindows) { 'python' } else { 'python3' }
$engine = if ($IsWindows) { 'alchemy-fx.exe' } else { 'alchemy-fx' }

New-Item -ItemType Directory -Path $out | Out-Null
New-Item -ItemType Directory -Path "$out/tests", "$out/objc4/build" | Out-Null
Copy-Item -LiteralPath "$source/tests/objc4.json" -Destination "$out/tests"
Copy-Item -LiteralPath "$source/objc4/expectations.json" -Destination "$out/objc4"
foreach ($case in $cases) {
    # A failed build or a skipped case has a manifest entry but may have no binary.
    $dir = "$source/objc4/build/$case"
    if (Test-Path -LiteralPath $dir) {
        Copy-Item -LiteralPath $dir -Destination "$out/objc4/build" -Recurse
    }
}

$filter = '^objc4/(' + ($cases -join '|') + ')$'
& $python -I scripts/conformance/conformance.py run objc4 --filter $filter --verbose --jobs 2 `
    --out $out --alchemy "$RunnerTemp/fx/$engine" `
    --runtime-dir artifacts/alchemy-llvm-arm64 --runtime-dir $swift
if ($LASTEXITCODE) { exit $LASTEXITCODE }

# The regular gate accepts known failures. This job requires a positive
# result from each case, including the usual objc4 exit and output checks.
$results = Get-Content -LiteralPath "$out/results/objc4.json" -Raw | ConvertFrom-Json
$failed = @()
$summary = @('## Objective-C interop with Swift Core', '', '| Test | Status |', '|---|---|')
foreach ($case in $cases) {
    $rows = @($results | Where-Object { $_.name -ceq "objc4/$case" })
    $status = if ($rows.Count -eq 1) { $rows[0].status } else { 'MISSING' }
    $summary += "| objc4/$case | $status |"
    if ($status -cne 'PASS') { $failed += "$case ($status)" }
}
# Swift-source guests have their own exact-output checks. Keep them out of
# the default objc4 manifest and its native-vs-translated pass counts.
foreach ($case in 'swift_core', 'swift-allocateClassPair') {
    & cmake "-DALCHEMY=$RunnerTemp/fx/$engine" "-DPROGRAM=$swift/tests/$case" `
        "-DRUNTIME_DIRS=artifacts/alchemy-llvm-arm64;$swift" "-DEXPECTED=tests/fixtures/macos/$case.expected" `
        -P tests/alchemy_swift_run.cmake
    $status = if ($LASTEXITCODE) { 'FAIL' } else { 'PASS' }
    $summary += "| Swift/$case | $status |"
    if ($status -cne 'PASS') { $failed += "$case ($status)" }
}
if ($env:GITHUB_STEP_SUMMARY) { Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Value $summary }
if ($failed.Count) { throw "Swift Core interop failed for $($failed -join ', ')" }
