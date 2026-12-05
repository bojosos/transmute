# fx follow-ups

Open correctness and performance items for the fx engine. Completed wave items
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
- Host code called through a plain import thunk runs on the guest MXCSR. If
  it calls back into guest code (host_call_bridge, e.g. a qsort comparator),
  the nested region entry loads MXCSR from `ctx.fpsr`, which lacks the flags
  raised since the last region entry: the callback's MRS FPSR misses them and
  its feclearexcept cannot clear them (invoke restores the old MXCSR after).
  Folding there needs to know whether MXCSR is the guest's (thunk) or the
  host's (host thread), e.g. from the bridge's caller.
- Guest-visible ARM64 identity covers the environment (`PROCESSOR_*`),
  GetSystemInfo/GetNativeSystemInfo, IsWow64Process2 and
  GetMachineTypeAttributes. The registry (`CentralProcessor\0`), WMI and
  `NtQuerySystemInformation(SystemProcessorInformation)` still describe the
  x64 host. x64 children started through CreateProcessW/A get the host's
  `PROCESSOR_*` values back. Children started by host code, such as the UCRT's
  `system()`/`_spawn*` or ShellExecute, or through CreateProcessAsUser, inherit
  `PROCESSOR_ARCHITECTURE=ARM64`.
- IsProcessorFeaturePresent leaves JSCVT, FP16/FHM, I8MM, SHA3 and SHA512
  unreported. The translator has emitters for them, but the interpreter has no
  fallback, and FP16 needs host F16C. Report them once the translator guarantees
  them: numpy and OIDN choose code paths from these bits.

## Performance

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
- `transmute-fx --aot <image>` still writes the main file, which the preloader
  walks in full at every start: for blender.exe that is 254k regions (~450
  MiB of code into the 1 GiB arena). `--aot-background` writes the cold
  `.fxa` instead; consider making that the default for `--aot`.
- See also the open items in [FX_PERF_WAVE2.md](FX_PERF_WAVE2.md) (RET flag
  stores, `libc_calls` host-call overhead, indirect calls, dead-target scan
  under `alchemy-fx`).
