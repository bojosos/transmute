# Running the same macOS tools under Alchemy and Darling

[`compare_macos_tools.py`](../scripts/apps-wave/compare_macos_tools.py) runs four
unmodified universal macOS executables with the same SDK header tree. It checks
the results outside the guest. The SDK headers provide a reproducible workload
and contain no Apple binaries.

| Tool | Work | Pass condition |
|---|---|---|
| Ninja | Read a generated build graph with `-t commands headers` | Exact list of planned hash commands, in order |
| CMake | Run `-E sha256sum` on all headers | Every filename and digest matches Python's SHA-256 |
| CTest | Discover tests with `--show-only=json-v1` | One test per input, with the expected name and order |
| CPack | Build a ZIP with `-G ZIP` | Exactly one copy of each file with the correct size and SHA-256 |

Ninja plans commands and CTest discovers tests. Neither executes the generated
test commands. CPack must recreate the archive on each run. Its ZIP timestamps,
compression ratio and directory entries can differ. The checks compare payloads.

## Reproduce

Use the universal macOS Ninja executable and an intact macOS CMake.app bundle.
Copy the **same bytes** to each host, including the packaged SDK's `usr/include`
tree. Run from a writable scratch directory with host Python. If using a
Darling prefix, expose that directory and the tools under `/Volumes/SystemRoot`.
The runner constructs those guest paths from the absolute Linux paths.

```powershell
python.exe -I C:/dev/transmute/scripts/apps-wave/compare_macos_tools.py run `
  --alchemy C:/dev/transmute/build-fx/Release/alchemy-fx.exe `
  --runtime C:/dev/transmute/artifacts/alchemy-llvm-arm64 `
  --ninja C:/bench/ninja --cmake-bin C:/bench/CMake.app/Contents/bin `
  --headers C:/bench/include --runs 3 --out alchemy.json
```

```sh
python3 -I /bench/compare_macos_tools.py run \
  --darling /usr/bin/darling --ninja /bench/ninja \
  --cmake-bin /bench/CMake.app/Contents/bin --headers /bench/include \
  --runs 3 --out darling.json
python3 -I /bench/compare_macos_tools.py compare alchemy.json darling.json
```

Each tool gets one verified warmup and three measured launches by default.
Timing starts before spawning the launcher and stops when it exits. Verification
and fixture preparation are outside the timer. Reports include executable
hashes, a digest of inputs and arguments, warmup and individual times, and a
diagnostic for failures. Copy both JSON reports to one machine for comparison.
Mismatched inputs or executables invalidate the comparison. A failed case has
no median and returns a nonzero exit code from both `run` and `compare`.

## Measured on 2026-12-12

The host was an Intel Core i7-1355U laptop. Alchemy FX ran the ARM64 slice
on Windows with the Alchemy LLVM runtime. [Darling v0.1.20260608](https://github.com/darlinghq/darling/releases/tag/v0.1.20260608)
ran the x86_64 slice in a rootless Ubuntu WSL2 sandbox using a persistent
prefix, no overlay filesystem and a Linux scratch directory. The tools were
Ninja 1.13.2 and CMake 4.4.5, including its CTest and CPack. The packaged SDK
had 313 headers. Both reports matched on the four binary hashes and the input
digest `20c8ba90c68c0bb024c79f6a218fe6ff0cd37a2861a2226ee6e27e5bd50e29b9`.

| Median of three verified launches | Alchemy FX | Darling |
|---|---:|---:|
| Ninja command plan | 474.9 ms | 176.9 ms |
| CMake SHA-256 | 650.1 ms | 228.4 ms |
| CTest discovery | 924.2 ms | 321.6 ms |
| CPack ZIP | 3,117.4 ms | Warmup timed out at 60 s |

Under Alchemy, CPack needed the legacy Carbon language and region lookup
and a read-only `copyfile` metadata check with a null destination. The locale
table is a subset. The filesystem checks guest extended attributes and
exposes no extended ACLs. The archive test covers ordinary header files.

Under Darling, a separate `--trace-expand` run last reported
`CMakeDetermineSystem.cmake` invoking `/usr/bin/uname -r` with
`execute_process`. The trace identifies where progress stopped in this
sandbox. It does not establish a general Darling defect.

## Scope

This measures elapsed launch plus work, including the launcher, guest runtime
and filesystem. The same universal file can select different CPU slices.
Host OS, filesystem, virtualization and persistent services all influence the
results. A native macOS run on the same hardware would be needed for a
percentage of native speed. These four workloads cannot establish general
application compatibility or GUI performance.
