# Windows child process security audit

Tested 2026-12-12 on Windows 11 Pro x64 build 26200 with the local Release
executables in `build-fx`. The control was the same C fixture compiled for
native x64. No native ARM64 Windows machine or third-party plugin was tested.

**Treat a plugin in an ordinary child process as running with the user's
permissions.** A separate process protects the parent's private address space
from ordinary bad pointers and usually contains crashes. It does not by itself
restrict access to user files, the network, shared resources or privileged IPC.
An in-process DLL shares its host's address space. Neither runtime adds a
sandbox by default.

## What Windows enforced

The [diagnostic](../tests/fixtures/guest_child_policy.c) starts a suspended
copy of itself. It checks applicable policies on the child before resuming,
then requires a distinct guest exit status. Each row ran in a fresh parent.
The native x64 control passed every row. FX ran with `--no-cache`. Repeating
all FX cases except D with the default cache settings gave the same results.

| Mode | Check | Transmute FX | Reference engine |
|---|---|---|---|
| B | Child reaches guest code and returns 37 | Passed | Passed |
| G | Unrestricted child launches a grandchild that returns 37 | Passed | Passed |
| H | Two inheritable events, only one listed. Parent observes only the allowed signal | Passed | Passed |
| M | Extension-point disable flag queried on suspended child | Set, child ran | Attribute rejected, error 87 |
| C | Child creation prohibited, policy queried and grandchild denied | Passed | Attribute rejected, error 87 |
| J | Suspended child assigned to one-process job, membership checked, grandchild denied | Passed, error 1816 | Unsupported `CreateJobObjectW` |
| T | Restricted primary token using `DISABLE_MAX_PRIVILEGE`, then `CreateProcessAsUserW` | Passed after the FX launch fix | Unsupported `CreateRestrictedToken` |
| A | AppContainer with no requested capabilities, token type and exact SID verified | Child ran with a readable guest image. See below | Unsupported `CreateAppContainerProfile` |
| D | Prohibit dynamic code at process creation | Flag set, FX failed to start guest | Attribute rejected, error 87 |

An earlier run of C with `CREATE_NO_WINDOW` failed during initialization
(`0xC0000142`) for both native and FX children on this host. The comparison
above uses the inherited console. The cause of that separate failure was
not established.

## Interpretation and priorities

1. **Keep restricted launches restricted.** The original T run failed with
   [machine type mismatch](https://learn.microsoft.com/en-us/windows/win32/debug/system-error-codes--0-499-)
   because Windows received the ARM64 executable directly. The
   [FX launch override](../src/fx/abi/overrides.cpp#L440) now substitutes
   the FX executable for ARM64 targets in both `CreateProcessA/W` and
   `CreateProcessAsUserA/W`. The latter pass the supplied token to Windows
   without an unrestricted retry. T verified `TokenHasRestrictions` on
   the suspended child and successful ARM64 execution after resume. The
   [ABI tests](../src/fx/abi/tests/abi_override_tests.cpp#L1058) check both
   character encodings with restricted and invalid tokens. Separate
   `CreateProcessWithTokenW` and `CreateProcessWithLogonW` calls still use
   native dispatch and were not exercised.
2. **Check guest startup separately.** With [AppContainer](https://learn.microsoft.com/en-us/windows/win32/secauthz/appcontainer-isolation)
   the suspended FX process had the requested SID. With the checkout's
   default permissions the [loader](../src/fx/loader/process.cpp#L303)
   reported the guest file missing and exited 2. Granting read access to
   a disposable copy of just the fixture allowed guest execution. Verify
   the specific container can read the required guest image and libraries.
   The test did not change permissions on the original files.
3. **Preserve incompatible mitigations and report failure.** Windows applied
   [dynamic code prohibition](https://learn.microsoft.com/en-us/windows/win32/api/winnt/ns-winnt-process_mitigation_dynamic_code_policy).
   FX could not reserve its [executable code arena](../src/fx/runtime/arena.cpp#L200)
   and exited with `0xC0000409`. A successful process creation alone is
   insufficient evidence of plugin readiness. Require a startup handshake.
4. **Limit inheritance explicitly.** FX passes the caller's inheritance flag
   through. Use a minimal handle list. H measures two specific events, not
   all handles. The [reference bridge](../src/win32_bridge.cpp#L9030)
   accepts only the handle-list attribute, and [rejects explicit security
   descriptors](../src/win32_bridge.cpp#L9187). Applications must check
   attribute setup errors as well as launch errors.

These are individual checks. They do not establish equivalence for combined
policies, existing app-specific brokers, inherited secrets, network access,
cache integrity, or fallback behavior in a particular application.
The separate [Alchemy runtime](ALCHEMY_PROCESS.md#fork-and-vfork) defaults
to a shared-memory fork worker. Its experimental FX process mode isolates
supported private guest memory. Neither mode implements [macOS Seatbelt
profiles](../src/alchemy/darwin/libsystem/misc/sandbox.cpp).

## Reproduce

Run in a Visual Studio developer PowerShell with LLVM and both Windows SDK
library architectures available. Adjust the tool and SDK locations for the
installed versions. The diagnostic is standalone and outside the default
test suite. Mode A creates and deletes a temporary AppContainer profile
named `Transmute.ChildPolicy.Test`. It refuses to reuse an existing profile.
Mode D deliberately exercises an incompatible launch and may trigger Windows
Error Reporting.

```powershell
$llvm = "$env:VSINSTALLDIR\VC\Tools\Llvm\x64\bin"
$base = "$env:WindowsSdkDir\Lib\$env:WindowsSDKVersion\um"
foreach ($arch in 'x64','arm64') {
    $triple = if ($arch -eq 'x64') { 'x86_64' } else { 'arm64' }
    $out = "build-fx/child_policy_$arch"
    & "$llvm/clang-cl.exe" "--target=$triple-pc-windows-msvc" /c /GS- /O2 "/Fo$out.obj" tests/fixtures/guest_child_policy.c
    if ($LASTEXITCODE) { throw 'compile failed' }
    & "$llvm/lld-link.exe" "/machine:$arch" /entry:guest_entry /subsystem:console /nodefaultlib "/out:$out.exe" "$out.obj" "/libpath:$base/$arch" kernel32.lib advapi32.lib userenv.lib
    if ($LASTEXITCODE) { throw 'link failed' }
}
foreach ($mode in 'B','G','H','M','C','J','T','A','D') {
    & .\build-fx\child_policy_x64.exe $mode
    "native $mode $LASTEXITCODE"
    & .\build-fx\Release\transmute-fx.exe --no-cache .\build-fx\child_policy_arm64.exe $mode
    "fx $mode $LASTEXITCODE"
    & .\build-fx\Release\transmute.exe .\build-fx\child_policy_arm64.exe $mode
    "reference $mode $LASTEXITCODE"
}
```

Zero indicates a pass. For the errors above, attribute setup adds 10000
to the Windows error, creation adds 20000, and an unexpected small child
exit code adds 30000. High-bit child statuses are returned unchanged.

For the AppContainer read check, the audit used a temporary copy of the
non-sensitive test binary only. This grants All Application Packages read
access to that copy for the duration of the test. For a real deployment,
grant access only to the intended container.

```powershell
$copy = Join-Path (Resolve-Path .\build-fx) ('child_policy_copy_' + [guid]::NewGuid().ToString('N') + '.exe')
Copy-Item -LiteralPath .\build-fx\child_policy_arm64.exe -Destination $copy -ErrorAction Stop
try {
    icacls.exe $copy /grant '*S-1-15-2-1:(R)'
    if ($LASTEXITCODE) { throw 'fixture staging failed' }
    & .\build-fx\Release\transmute-fx.exe --no-cache $copy A
    "staged fx A $LASTEXITCODE"
} finally {
    Remove-Item -LiteralPath $copy
}
```
