# fx follow-ups

This page collects compatibility checks and profiling leads. The October
performance notes record the hardware and builds used at the time. For
later results and reproduction commands, see the
[hybrid CPU measurements](FX_HYBRID_PERFORMANCE.md) and [benchmark guide](FX_PERF.md).

Completed wave items
(FPSR bracketing at host-code boundaries, Embree movemask fusion, tier-2
optimizing translation, hot/cold code layout, exact NZCV with raw-form exits
and skip links, code-arena reclamation, and section-backed `alias_guest_memory`
/ `map_shared_guest_memory`) are documented in [FX_ENGINE.md](FX_ENGINE.md),
[FX_PERF_WAVE2.md](FX_PERF_WAVE2.md), and [ALCHEMY_MEMORY.md](ALCHEMY_MEMORY.md).

## Correctness

- Intel OpenGL driver crash: `igxelpicd64.dll` null+0x20 on a driver worker
  thread, OpenGL + viewport Cycles only, about 1 in 7 runs. fx-specific: native
  is 10/10 clean. No guest frames on the faulting thread. Vulkan is clean and is
  the GUI default.
- Guest-visible ARM64 identity covers the environment (`PROCESSOR_*`),
  GetSystemInfo/GetNativeSystemInfo, IsWow64Process2 and
  GetMachineTypeAttributes. The registry (`CentralProcessor\0`), WMI and
  `NtQuerySystemInformation(SystemProcessorInformation)` still describe the
  x64 host. Native children started through `CreateProcessW/A`, the CRT
  `_spawn*`, `_wspawn*`, `_exec*` and `_wexec*` families, `system` and `_wsystem` get the host's
  `PROCESSOR_*` values back. Calls through `ShellExecute`,
  `CreateProcessAsUser` and launches internal to native libraries can still
  inherit `PROCESSOR_ARCHITECTURE=ARM64`. A native shell also resolves its
  own commands, so it cannot launch ARM64 programs through fx automatically.
- Both Windows and Darwin leave full `FEAT_FP16` unadvertised. The JIT
  implements many half-precision operations with F16C. The interpreter still
  rejects scalar and vector half-precision fixed-point conversions, and the
  JIT does not model FPCR.FZ16 or FPCR.AHP. Run
  `fx_emit_fp_tests.exe --filter fp_half` to check the implemented operations.
  The tests count declined operations separately when simulating an older
  host. `FHM` is a separate extension and is already advertised.

## Checking Win32 compatibility

Run the same programs as native x64 and translated ARM64 from the repository
root after building the Release launcher. Check that the summary includes
both native and fx results. The script can also run with only the native
reference when it cannot find the launcher.

~~~powershell
powershell -ExecutionPolicy Bypass -File scripts\fx_corpus.ps1 -FxExe build-fx\Release\transmute-fx.exe
~~~

Use the following cases to reproduce process and loader behavior.

- Add `-Filter args_env,dynload` to the command for a quick comparison.
  `args_env` checks CPU level and revision against the process environment
  and exercises both accepted and rejected handles. It starts itself with
  `CreateProcessA` and `CreateProcessW`, checks a suspended child through
  the original and reopened handles, then waits for the child's loader to
  initialize before checking the module name. The child checks its quoted
  alias, whitespace and empty argument before returning a distinct exit code.
  It also checks a detached CRT child with an explicit environment, an
  asynchronous variadic launch through `PATH`, synchronous exit codes,
  missing programs and the processor environment in the native shell.
  A replacement chain uses `_wexecv` and `_execlpe` to verify that the
  original exits and the final ARM64 program receives its arguments and environment.
  `dynload` checks the current executable's Win32 and device paths.
  It loads and unloads a DLL
  between search policy changes so a cached handle cannot mask a lookup error.
- Run `ctest --test-dir build-fx -C Release -R "^fx_(abi|loader)_tests$" --output-on-failure`
  for isolated checks, including the distinction between an empty DLL
  directory and a null pointer for code and resource loads.

The parent tracks its own translated children by PID and creation time
when `CreateProcess` or asynchronous CRT spawn returns a process handle.
It reports the guest image through `QueryFullProcessImageName`,
`GetProcessImageFileName` and main-module queries with a null module handle,
and reports ARM64 through `IsWow64Process2`. This information stays local to
the parent. Independently launched guests, siblings and grandchildren still
go through Windows' process APIs. Cross-process module enumeration can also
show the launcher and its host DLLs.

## Performance observations and follow-up experiments

- Cold-cache throughput (measured 2 October 2026, 15 W i7-1355U).
  - Headless EEVEE (64x64, 1 sample): the first run took 43 s, but JIT was
    only 0.8 s of it; the GL driver's own shader compile is the rest (native
    pays it too). The 161 s GUI case has not been reproduced headless. It
    probably adds Blender's shader-compilation subprocesses, each a cold fx
    process.
  - The JIT cost about 350 ns per guest instruction (`TRANSMUTE_FX_STATS`
    `aot:` line). It now costs about 250 ns: getenv was called on every
    translation, emission was byte-wise, and plan dataflow passes were
    repeated. The generated code is unchanged (hash from
    `TRANSMUTE_FX_JIT_BENCH`, docs/FX_ENGINE.md). A Blender render translates
    2–2.5M guest instructions, about 0.65 s.
  - Remaining hot spots (`TRANSMUTE_FX_JIT_BENCH_SAMPLE`): `core::build_plan`
    (~20%, mostly discovery), `RegionEmitter::evict_cost` (~6%, the Belady
    lookahead), `modrm_mem`/`decode`. There are also about 6 us of fixed
    cost per region (install, cache store, dispatcher round trip) for about
    40k regions per render.
  - Tier 0 does not shrink Windows JIT work (docs/FX_ENGINE.md, Region
    formation and tiers). A cut that does not re-cover shared code would need
    entries at join points, or side exits translated only up to the next join.
  - Background AOT (cache `background.cpp`) is in place but helps little for
    renders: Classroom after a tiny render JITs 1023 instead of 4056 regions,
    within run-to-run noise. It is delayed by 20 s so short runs never pay for
    it. A lookup that hits a cold record costs about 21 µs, mostly page faults
    on the mapped `.fxa`.
- Done: tier-0 region size on huge cold binaries (Alchemy request). Code
  without .pdata now gets synthetic function bounds. macOS Blender `--version`
  translates 10952 regions holding 0.88M guest instructions (was 14516 regions
  and 14.1M): translate 0.45 s instead of 12.7 s, arena 16 MB instead of 225 MB,
  wall 5.5 s instead of 17.7 s. Tier-up infrastructure (entry counters,
  replacement, tier-1 cache records) is in place, behind
  `TRANSMUTE_FX_TIER_*` knobs.
- Alchemy JIT: `LiveCodeSource` called VirtualQuery for every new code page
  outside PE text. In alchemy-fx that took ~150 us per call (large
  reservations), ~2 s per start. It is now cached per thread and invalidation
  epoch.
- First Vulkan start compiles shaders through the translated
  `shaderc_shared.dll` and takes tens of seconds.
- CPU-bound GUI workload for profiling: sculpting a 31k-face mesh on Vulkan
  runs at 5.6 fps, against 7.8 fps native.
- "Dead upper lanes" query for vector reductions (ADDV etc.), so they can drop
  the remaining `insertps`.
- See also the proposals recorded in [wave 2](FX_PERF_WAVE2.md) (RET flag
  stores, `libc_calls` host-call overhead, indirect calls, dead-target scan
  under `alchemy-fx`).
