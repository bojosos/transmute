# Measuring FX on a hybrid CPU

The target is over 80% of native throughput on each workload. For equal
work, divide native elapsed time by translated elapsed time. The kernel
suite takes the median of paired ratios. The application results use
the ratio of medians.
80% throughput allows 1.25 times the native elapsed time. Report cold
process time and steady-state work separately.

## Setup

The [A/B suite](FX_PERF.md) compares two Alchemy builds. The pattern
benchmark below compares Windows ARM64 and x64 binaries using
`transmute-fx`. Keep the guest platform, input and timing boundary with
each result when comparing the tables.

The December 2026 measurements used a plugged-in Core i7-1355U on Windows.
GetSystemCpuSetInformation reported two P-cores with SMT on logical CPUs
0–3 and eight E-cores on 4–11. Check the topology on each machine before
reusing these decimal affinity masks. Set affinity before spawning the
child so compiler workers inherit the same mask. Run one case at a time
with no builds in progress. Alternate the order of paired runs and rotate
the first configuration when comparing three builds.

| Mask | CPUs | Use |
| ---: | --- | --- |
| 1 | 0 | Single P-core kernel |
| 16 | 4 | Single E-core kernel |
| 64 | 6 | Single E-core library and memory measurements |
| 15 | 0–3 | P-core application runs |
| 240 | 4–7 | E-core application runs |
| 4095 | 0–11 | Mixed application runs |

Build Release versions of both runners. Save the baseline executable
before rebuilding. Keep separate output directories and translation
caches for each build. For example, from a developer PowerShell session
with `$baseline` pointing to the saved Windows runner, run

```powershell
foreach ($mask in 1,16) {
    .\scripts\fx_pattern_bench.ps1 -Fx .\build-fx\Release\transmute-fx.exe -BaselineFx $baseline -Affinity $mask -Runs 5 -OutDir ".\build-fx\patterns-$mask"
}
```

Use `-Kernel mask_reduce` to investigate one pattern. Check the result
hashes before comparing time or cycles. Ratios above 100% can reflect
different compiler choices in the ARM64 and x64 binaries. A single
kernel cannot establish application throughput.

## Release kernel results

Six runs per logical CPU, with one warmup, through the narrow join
change. The ARM64 and x64 programs use the same
inputs. All result checks passed. Percentages are throughput relative
to the native x64 build on the same logical CPU.

| Kernel | P-core | E-core |
| --- | ---: | ---: |
| minmax | 85.2% | 93.4% |
| minmax_ties | 73.0% | 72.3% |
| compare_select | 93.7% | 95.0% |
| scalar_inline | 99.3% | 103.8% |
| scalar_calls | 100.1% | 103.2% |
| guarded_calls | 116.1% | 125.0% |
| texture_gather | 84.1% | 70.1% |
| texture_large | 90.0% | 85.4% |
| noise_lerp | 97.9% | 116.4% |
| mask_reduce | 62.4% | 56.0% |
| branch_live | 96.5% | 60.5% |
| index_walk | 136.0% | 103.4% |

Ten of twelve cleared 80% on CPU 0 and eight on CPU 4. A separate
six-pair test of 32-byte hot loop alignment moved mask reduction
by less than 1% in cycles on each core.

The guarded helper dispatches one key in 256 through a callback. In an
isolated five-pair run, copying only the common return path reduced its
cycle count by 73% on CPU 0 and 70% on CPU 4. Folding the shifted add
into an immediate multiply then saved another 22% and 13% in nine pairs.
This only models a short helper with a rare side exit. The earlier,
less restrictive inlining experiment slowed P-core Richards and
DeltaBlue by about 3%. The retained rule limits partial copies to eight
instructions and one conditional branch.

The tie case uses the same min/max loop with one equal lane on every
other maximum. Treating every tie like a NaN cost 43% more cycles on
the P-core and 71% more on the E-core. Checking for actual NaNs before
reconstructing payloads brought this case below its original cycle
count by 5% and 12%, respectively. Keep the tie case in future runs.

The compare-select shortcut requires a strict comparison on unchanged
operands. It keeps the original comparison for its visible mask and
exception flags. With guest flush-to-zero enabled, the original bit
select preserves a selected subnormal. This optimization does not apply
to arbitrary selections.

### Direction table walks

The `index_walk` kernel visits the set bits of a word in descending
order. In the default ARM64 build, Clang advances the index before
loading the direction number. Computing the distance from the old
index with one subtraction saved 7.3% of cycles on CPU 0 and 1.0% on
CPU 4 over eight alternating pairs.

Other schedules keep the bit position and running index in different
registers. Rebuild only the ARM64 executable with the extra clang-cl
arguments below, then use `-NoBuild -Kernel index_walk` to compare
the two runners on that same executable. The table gives median paired
cycle reductions from recognizing these schedules, relative to the build
with the subtraction change. Each row used six pairs after warmup.

| Extra ARM64 compiler arguments | CPU 0 | CPU 4 |
| --- | ---: | ---: |
| `/clang:-mcpu=apple-m2` | 36.4% | 10.3% |
| `/clang:-mllvm /clang:-enable-misched=false` | 31.2% | 10.7% |
| `/clang:-mcpu=cortex-a55` | 14.6% | 9.2% |

All checksums matched. One Cortex-A55 pair on CPU 4 took 11.6% more
cycles. These are compiler targets for a Windows ARM64 guest on the
same x64 laptop. The main sampling loop in the profiled macOS Blender
binary uses an earlier supported schedule.

## Cold starts

Each cold trial uses an empty private `TRANSMUTE_FX_CACHE_DIR`. The OS
file cache stays warm. Measure launch through exit, including writing
the translation cache. Use `ALCHEMY_FX_STATS=1` to record background work.
Set `TRANSMUTE_FX_EXTERNAL_AOT` explicitly to 0, 1 or 3. Each row gives
median wall milliseconds over three rotations.

| Workload | Mask | No workers | One worker | Three workers |
| --- | ---: | ---: | ---: | ---: |
| Electron, four V8 workloads | 15 | 5469 | 5708 | 5850 |
| Electron, four V8 workloads | 4095 | 5321 | 5324 | 5370 |
| Cycles, 16 samples, 1 thread | 15 | 6429 | 6414 | 7063 |
| Cycles, 16 samples, 1 thread | 4095 | 6582 | 7374 | 6688 |
| Cycles, 16 samples, 12 threads | 4095 | 5047 | 5196 | 5256 |

The V8 sweep preceded the worker bookkeeping changes. The Cycles sweep
included them. Compare worker counts within a row. Reducing the default
from three workers to one on the four-CPU mask saves work while keeping
background translation available. Explicit overrides still take priority.
The single-thread mixed-core trials were noisy. All 27 cold renders had
identical decoded pixel hashes.

## Loader and launcher measurements

Run `--version` with `ALCHEMY_PERF=1` on mask 15. Use
`ELECTRON_RUN_AS_NODE=1` for Electron only. These are warm process
launches through exit, in milliseconds, with one warmup followed by
six alternating pairs. Each build has its own translation cache.

| Guest | Before loader changes | After loader and logical flag changes | Time saved |
| --- | ---: | ---: | ---: |
| Blender 4.5.14 | 1618 | 1226 | 24% |
| Electron in VS Code, Node 24.21.0 | 556 | 519 | 7% |

Both programs started faster in all six pairs. The phase log helps
separate effects that depend on the executable format.

- Reading Blender's 176 MB executable to check for legacy SDL shaders
  took the pre-load phase from about 5 ms with a driver override to
  245 ms with automatic detection. Scanning mapped pages brought
  automatic detection down to 95 ms in four pairs.
- Electron Framework uses chained fixups. Checking for duplicates
  only on pages with multiple chain starts cut the median time from
  parsing the main image to mapping all libraries from 270 to 195 ms.
- Blender's main executable uses classic fixups. Indexing the sorted
  prefix directly, reading bounded fields and reusing the export trie
  path cut main image parsing from about 230 to 102 ms.

These are launch measurements. They do not measure V8 or Cycles
throughput after initialization.

## Cycles with warm translation caches

Use the same Blender 4.5.14 revision (62c1db4208e8) on both sides,
macOS ARM64 under Alchemy FX and native Windows x64. Start a new
process with `-b --factory-startup -t N` for each render. Render the
default cube on the CPU at 640 by 360, with denoising and adaptive
sampling disabled. Save a PNG. After one warmup, rotate the original
build, optimized build and native executable for six rounds. Leave
ten seconds between runs.

The table gives median seconds for the build through the independent
min/max optimization. Sampling spans the first and last sample messages.
Render covers the whole Blender render call including the PNG write.
Process includes startup and shutdown. The three percentages use
the corresponding native medians.

| Mask | Threads | Samples | Sampling | Render | Process |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 15 | 1 | 96 | 9.750 (71%) | 10.383 (67%) | 13.117 (57%) |
| 240 | 1 | 64 | 13.285 (66%) | 14.233 (63%) | 18.377 (53%) |
| 4095 | 12 | 512 | 12.425 (55%) | 13.555 (51%) | 16.361 (46%) |

Original sampling medians were 9.975, 13.400 and 12.415 seconds.
The multithreaded case showed no material improvement. All 42
translated renders including warmups had the same decoded pixel hash
as the original build at the same sample count. Native and translated
images have different hashes. Use native for timing and the original
translated build for bitwise regression checks.

Repeating the same six rounds through the return-cache and unsigned
comparison changes gave these medians in seconds. Use the
original and native timings from this batch for comparison because the
laptop's sustained clock varies between batches.

| Mask | Original render | Updated render | Native render | Updated throughput | Original process | Updated process |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 15 | 10.404 | 10.043 | 6.924 | 69% | 13.144 | 12.380 |
| 240 | 14.399 | 14.116 | 8.962 | 63% | 18.494 | 17.488 |
| 4095 | 13.200 | 13.303 | 7.272 | 55% | 15.982 | 15.725 |

Render time fell in all six pairs on each single-thread mask. With
12 threads the original build won four of six pairs. Updated sampling
took 9.675, 13.100 and 12.310 seconds respectively, or 70%, 67% and
58% of native sampling throughput. All 42 translated images, including
warmups, matched the reference pixels at the same sample count.

After the interpreter dispatch and direction table changes, a fresh
six-round comparison against the same original build gave the following
median seconds. The changes between these builds also include loader,
memory and code generation work. This comparison measures their combined
effect.

| Mask | Original render | Updated render | Native render | Updated throughput | Original process | Updated process |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 15 | 10.412 | 9.939 | 7.031 | 71% | 12.436 | 11.592 |
| 240 | 14.382 | 13.542 | 8.983 | 66% | 17.747 | 16.200 |
| 4095 | 14.558 | 13.952 | 7.795 | 56% | 16.662 | 15.668 |

Render time fell in all six pairs on each single-thread mask and five
of six pairs with 12 threads. The sampling phase took 9.545, 12.720
and 13.415 seconds, or 72.5%, 69.3% and 56.9% of native throughput.
All 42 translated images matched the original pixels. The 12-thread
result varied most between batches, with only a small change in
throughput relative to native.

For a translation-only A/B check without image saving, the repository
runner accepts the same masks and sample counts. For example, with
two saved Alchemy executables in `$before` and `$after`, run

```powershell
.\scripts\perf\fx_ab.ps1 -A $before -B $after -Out .\build-fx\ab-e -Bench cycles -Rounds 6 -CyclesAffinity 240 -CyclesThreads 1 -CyclesSamples 64 -CyclesFixedSamples
```

Use a fresh output directory per configuration. The runner records
the render call, wall time and process CPU time. Its scheduling
controls, fixed thread setting and omission of the PNG write differ
from the application comparison above.

### Worker utilization

For a separate diagnostic pass, sample process and worker CPU times
every 250 ms. Divide CPU time by elapsed time over a middle section
of each render, excluding startup and completion. One pair per row
is enough to check for gross underutilization. The sample counts
differ, so compare native and translated within a row only.

| Threads | Mask | Samples | Native CPUs busy | Translated CPUs busy | Native sampling (s) | Translated sampling (s) |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 2 | 5 | 256 | 1.98 | 1.85 | 9.67 | 14.79 |
| 8 | 4080 | 768 | 7.90 | 7.85 | 14.56 | 27.07 |
| 10 | 4085 | 1024 | 9.88 | 9.64 | 15.05 | 23.95 |
| 12 | 4095 | 1024 | 11.36 | 11.04 | 14.15 | 23.16 |

At eight threads on E-cores both builds kept almost every CPU busy.
Idle time alone cannot explain the difference. CPU time includes
spinning and runtime work, so use a separate sampling profile to
locate the hot code.

## Electron and V8

The ARM64 macOS and native Windows builds in VS Code 1.142.0 and
1.147.0 both report V8 `15.0.245.31-electron.0`. Set
`ELECTRON_RUN_AS_NODE=1` for both. Run the same JavaScript from a
fresh process, with a warm translation cache. Rotate three cases
over six rounds with a five-second pause between processes. The
two translated builds differ in their indirect lookup check.
Each workload has its own in-process warmup.

These are median steady-state milliseconds. Each pair of counts
gives warmup and timed iterations. Percentages compare the new build
with native. All four printed results agreed across runs. Navier
prints 0.0, so that comparison alone is a weak correctness check.

| Workload | Iterations | P native | P before | P after | E native | E before | E after |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Richards | 500 / 100000 | 118.3 | 343.9 | 284.7 (42%) | 190.9 | 475.1 | 419.0 (46%) |
| DeltaBlue | 200 / 6000 | 1024.7 | 1933.2 | 1921.6 (53%) | 1939.6 | 3554.9 | 3475.6 (56%) |
| Navier | 40 / 2000 | 1031.4 | 1067.6 | 1061.4 (97%) | 2570.5 | 2621.6 | 2613.2 (98%) |
| Compile churn | 100 / 8000 | 35.1 | 57.5 | 60.3 (58%) | 46.5 | 89.9 | 89.4 (52%) |

Use masks 15 and 240 for P and E respectively. The immediately
preceding build was unusually slow on Richards. Earlier P-core
builds also reached about 280 ms. Avoid attributing the whole
difference between these two builds to the lookup change.

With 1,600,000 timed Richards iterations in six rotated rounds, the
original and updated builds took 3,796 and 3,865 ms on P-cores and
5,992 and 5,952 ms on E-cores. The shorter run overstated the gain.
Raising the tier threshold from 4,096 to 65,536 reduced short P-core
compile churn from 61 to 48 ms. At 600,000 iterations the difference
was under 2% in opposite directions on P-cores and E-cores. Keep the
default when comparing sustained workloads.

### Follow-up through the byte loop changes

The same six-round rotation compared the original runner with the
combined changes through the page-local string scan. Times are median
milliseconds. Every run printed the same four results.

| Workload | P original | P updated | P native | P throughput | E original | E updated | E native | E throughput |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Richards | 282.1 | 285.5 | 113.2 | 40% | 431.3 | 414.3 | 190.5 | 46% |
| DeltaBlue | 1894.4 | 1804.7 | 972.5 | 54% | 3652.8 | 3523.7 | 1925.5 | 55% |
| Navier | 1054.0 | 1054.1 | 1019.3 | 97% | 2604.5 | 2588.8 | 2565.0 | 99% |
| Compile churn | 57.5 | 58.1 | 35.0 | 60% | 88.8 | 86.3 | 47.7 | 55% |

DeltaBlue improved by about 5% on the P-cores and 4% on the E-cores.
P-core Richards and compile churn had small regressions. Time the
application separately from the isolated byte loops.

The six-round repeat through the recursive x0 change produced the
following medians in ms. All four checksums matched in each round.

| Workload | P original | P updated | P native | P throughput | E original | E updated | E native | E throughput |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Richards | 290.7 | 284.3 | 123.0 | 43% | 434.2 | 423.7 | 190.5 | 45% |
| DeltaBlue | 1943.9 | 1875.7 | 1009.9 | 54% | 3675.6 | 3534.1 | 1915.3 | 54% |
| Navier | 1077.0 | 1063.8 | 1044.8 | 98% | 2614.4 | 2618.1 | 2570.8 | 98% |
| Compile churn | 59.9 | 57.7 | 37.1 | 64% | 88.3 | 89.0 | 47.4 | 53% |

## macOS single-thread suite

The original runner and the build through the narrow join change
ran one warmup and six alternating pairs on CPU 0 and CPU 6.
Use `-MicroScale 180 -MicroReps 5` with the fifteen kernels below.
The benchmark verifies checksums. Times are median ns per iteration.
Throughput uses the native x64 reference from the same batch.

| Kernel | P original | P updated | P throughput | E original | E updated | E throughput |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| atomics | 19.65 | 19.86 | 98% | 23.64 | 23.65 | 94% |
| branchy | 1313 | 1307 | 276% | 3360 | 3358 | 157% |
| call_ret | 13211 | 9146 | 64% | 20497 | 17588 | 51% |
| fp_float | 5.33 | 5.46 | 92% | 8.63 | 8.64 | 78% |
| fp_scalar | 119.0 | 120.4 | 107% | 312.0 | 312.1 | 101% |
| indirect_calls | 12.16 | 11.98 | 61% | 17.89 | 16.90 | 71% |
| int_hash | 210.3 | 209.4 | 181% | 322.7 | 323.4 | 201% |
| int_mix | 6.10 | 6.04 | 90% | 9.29 | 9.30 | 89% |
| interp_goto | 19.26 | 9.98 | 91% | 34.29 | 15.85 | 78% |
| interp_switch | 11.45 | 10.92 | 103% | 22.64 | 23.34 | 73% |
| libc_calls | 30.25 | 21.28 | 43% | 52.19 | 35.63 | 53% |
| mem_own | 260.7 | 84.9 | 212% | 593.8 | 169.5 | 247% |
| neon_intrin | 302.9 | 300.9 | 319% | 498.7 | 490.0 | 292% |
| ptr_chase | 204.5 | 213.5 | 96% | 424.1 | 392.0 | 99% |
| vec_portable | 336.7 | 284.3 | 78% | 626.0 | 524.5 | 75% |

Eleven of fifteen cleared 80% on CPU 0 and eight on CPU 6. The extra
LL/SC atomic variant lacks a separate native reference and is excluded
from both counts. Across all sixteen timings the geometric mean speedup
over the original translator was 1.183× and 1.196× respectively.
The largest gains came from scalar byte loops and computed goto.
The E-core switch and P-core pointer chase took longer in this batch,
with both bootstrap intervals spanning equal performance.

Computed goto benefited from keeping dispatch within the translated
region. A table scan can pick up an unrelated array of function
pointers after the labels. Limiting the retained targets to the nearby
cluster leaves the range check and ordinary lookup in place for any
outlier, including a target written after translation.

## macOS calls and byte loops

Use the ARM64 Mach-O and native Windows x64 builds of the same fxbench
source. Compare the original runner with the build through the short
guarded moves. These are medians in ns per iteration after a warmup
and six alternating pairs. Each native and guest checksum matched.

```powershell
foreach ($mask in 1,64) {
    .\scripts\perf\fx_ab.ps1 -A $before -B $after -Out ".\build-fx\ab-calls-$mask" -Bench micro -MicroAffinity $mask -MicroOnly 'libc_calls,indirect_calls,call_ret,mem_own' -MicroScale 250 -MicroReps 5 -Rounds 6 -NoQuietWait
}
```

| Kernel | P original | P updated | P native | E original | E updated | E native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| call_ret | 12804 | 8950 | 5922 | 21650 | 17579 | 8965 |
| indirect_calls | 12.12 | 12.08 | 7.36 | 18.22 | 16.86 | 17.68 |
| libc_calls | 30.01 | 20.52 | 9.18 | 51.13 | 35.59 | 19.07 |
| mem_own | 262.4 | 261.6 | 181.1 | 609.6 | 591.1 | 419.0 |

P-core indirect calls were unchanged. E-core recursive calls varied
widely on the original build. Even after the return and import changes,
library calls delivered 45% of native throughput on CPU 0 and 54% on
CPU 6. The cost includes crossing the guest/host boundary.

Two subsequent experiments targeted the compiler's scalar byte loops
in `mem_own`. Use the same command with just that kernel. Each row
compares adjacent builds within one batch, with times in ns per iteration.

| Change | Scale | P before | P after | P native | E before | E after | E native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Compare matching blocks | 470 | 262.9 | 110.7 | 181.2 | 596.0 | 217.4 | 419.4 |
| Scan for the first zero | 810 | 113.5 | 82.2 | 181.2 | 216.9 | 170.1 | 418.4 |

Both translations process up to 16 bytes at a time within a page.
The comparison only skips equal blocks inside the requested length.
Near a page boundary either loop can fall back to one byte. The native
compiler and translator chose different implementations, so the faster
translated result is specific to these loops. Use `TRANSMUTE_FX_CORE=nofold`
as a diagnostic to disable these and other instruction folds.

Two more isolated six-pair runs measured the following changes in
ns per iteration, with the same CPU masks and five repetitions.

| Kernel | Scale | P before | P after | P native | E before | E after | E native |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| libc_calls | 440 | 20.88 | 20.07 | 9.21 | 36.00 | 34.77 | 19.07 |
| call_ret | 2340 | 10420 | 8565 | 5907 | 17667 | 14853 | 8982 |

The Windows memory helper now loads up to 96 bytes into six volatile
XMM registers before any store, including when source and destination
overlap. The recursion test keeps x0 in a register across a direct
self-call and the matching return. It still checks for interrupts
and verifies the full return address. The updated results correspond
to 46% and 55% of native for library calls and 69% and 60% for recursion.

## Standalone Windows CPython

Use the Python 3.11 executables bundled with the matching Windows ARM64
and x64 Blender 4.5.14 packages. Run each with `-B -I tests/fx/bench/pybench.py`.
Start the ARM64 executable through `transmute-fx.exe`. Use masks 15 and
240 in separate batches. Each of six rounds rotates through an early
translator build, the build through the recursive x0 change, and native
x64. Discard one warmup round. Each value is the median of six process
results in ms, using the fastest of three timed iterations per process.
All twelve result fields matched across runs and architectures.

| Workload | P updated | P native | P throughput | E updated | E native | E throughput |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| loops | 767.38 | 369.81 | 48% | 1470.00 | 581.37 | 40% |
| fib | 37.15 | 25.64 | 69% | 65.05 | 39.01 | 60% |
| dicts | 419.26 | 197.27 | 47% | 992.49 | 299.80 | 30% |
| strings | 219.47 | 107.40 | 49% | 551.26 | 149.11 | 27% |
| json | 69.64 | 36.68 | 53% | 113.20 | 54.94 | 49% |
| regex | 52.61 | 34.35 | 65% | 86.02 | 49.04 | 57% |
| zlib | 57.14 | 49.27 | 86% | 89.58 | 76.65 | 86% |
| sort | 45.41 | 35.16 | 77% | 76.54 | 50.59 | 66% |
| sha256 | 29.23 | 28.31 | 97% | 48.34 | 45.40 | 94% |
| md5 | 8.26 | 8.43 | 102% | 11.77 | 12.51 | 106% |
| bigint | 6.44 | 5.20 | 81% | 10.29 | 8.83 | 86% |
| struct | 28.64 | 13.40 | 47% | 70.33 | 17.61 | 25% |

The early Windows build already included the initial bit-test, flag,
call-site cache and index-walk changes. Relative to that build, the
sum of the twelve timings fell by a paired median of 3.3% on P-cores
and 0.9% on E-cores. The P-core sum improved in all six pairs and the
E-core sum in four. P-core MD5 took longer in every pair despite its
near-native throughput. This comparison excludes Blender startup.

For sampling, append `--pybench-profile struct 90` to the standalone
command to run only the struct workload with one warmup and 90 timed
repetitions. For dicts and strings use `dicts 6` and `strings 12`.
The shared setup still runs. Keep profiling separate from timing.
On the E-core mask, 92–94% of samples in these runs fell in translated
code. String samples clustered after a signed division in PyUnicode_New.
The dictionary profile showed probes comparing keys and cached hashes.
The struct profile showed frequent transfers between interpreter regions.

### Large interpreter switches

The ARM64 interpreter reaches the same bytecode dispatch from many
regions. Replicating a 256-entry host table and an exit for each distinct
handler in each region was expensive. For indexed switches with more than
64 distinct targets spanning over 1 KiB of guest code, FX now uses the
ordinary branch lookup on the computed guest address. The threshold is a
heuristic. Compact switches and computed goto retain their table paths.
Use `TRANSMUTE_FX_CORE=tableexits` to force the per-handler exits for
diagnosis.

The isolated `--pybench-profile struct 9` comparison used one warmup
round and six alternating pairs. Median time fell from 76.69 to 39.89 ms
on E-cores and 25.57 to 25.16 ms on P-cores. The native reference took
18.01 and 14.43 ms respectively. In separate E-core profiles of 55
repetitions, seven matching interpreter regions shrank from 101,708 to
19,793 bytes combined. This includes exit stubs and tables.

The following four alternating pairs used warm translation caches and
the default twelve workloads. Values are median times in ms. The sum
uses the twelve timings from each process and excludes startup.

| Workload | P before | P after | E before | E after |
| --- | ---: | ---: | ---: | ---: |
| loops | 799.21 | 780.24 | 1617.62 | 1364.66 |
| dicts | 442.13 | 433.97 | 1077.30 | 874.57 |
| strings | 222.34 | 215.98 | 570.08 | 508.02 |
| struct | 27.60 | 25.57 | 77.86 | 42.05 |
| fib | 37.85 | 38.46 | 68.98 | 73.43 |
| regex | 52.63 | 53.23 | 96.70 | 95.14 |
| Sum of all twelve | 1808.78 | 1765.46 | 3856.76 | 3335.30 |

All results matched. The sum improved in all four pairs on both core
types. Median paired reductions were 1.9% on P-cores and 13.3% on
E-cores. E-core Fibonacci took longer in three pairs, and P-core regex
took about 1% longer in all four.

Neither slowdown repeated in isolation. Across six alternating pairs,
E-core `--pybench-profile fib 8` fell from 69.28 to 66.63 ms and P-core
`--pybench-profile regex 6` from 53.44 to 52.79 ms. The full suite and
isolated runs exercise different sets of translated code in one process.

## Windows host calls

The Windows ARM64 benchmark calls through the usual import bindings.
Each build received one untimed warmup, then six alternating pairs per
CPU. These are medians in ns per operation. The only change between the
two builds was the return-stack index load in the ABI thunk. The caller
writes one byte. Loading that byte avoids a wider, overlapping read.

| Operation | CPU 0 before | CPU 0 after | CPU 6 before | CPU 6 after |
| --- | ---: | ---: | ---: | ---: |
| GetCurrentThreadId | 6.05 | 3.43 | 7.96 | 6.11 |
| TlsGetValue | 6.13 | 4.07 | 8.02 | 6.60 |
| SetLastError + GetLastError | 11.11 | 7.65 | 17.90 | 12.40 |
| Critical section enter + leave | 17.18 | 16.93 | 26.33 | 26.50 |
| SRW lock acquire + release | 15.13 | 14.40 | 22.65 | 23.86 |

CPU 6 was a repeat with above-normal process priority after CPU 4 showed
large timing swings. Both E-core trials showed faster thread ID and TLS
calls. The lock results varied. In a separate three-run screen, heap
allocation and free reached 82–84% of native on CPU 0 but missed the
existing absolute 50 ns gate. Native medians were also just above 50 ns.

## Headless Metal startup

Blender 4.5.14 probed Metal during initialization even for a CPU render.
With a warm translation cache, compare `ALCHEMY_METAL_PREFETCH=0` and
`ALCHEMY_METAL_PREFETCH=1` on mask 4095, one render thread and eight
samples. After one warmup per setting, all six alternating pairs produced
identical pixels. Median process time outside the render fell from
2.352 s to 2.167 s, improving in every pair. Median whole-process time
fell from 4.039 s to 3.700 s, but two pairs favored the default. The
delay before the first scene synchronization varied from 10 to 530 ms.
Use this option for launch latency experiments and report it separately
from CPU rendering throughput. Command-line prefetch remains opt-in.

## Profiling short runs

Earlier builds waited up to two seconds at startup even when the sampling
window was already enabled. This could leave a short run with no samples.
With the fix, the indirect-call workload produced 1,040 samples at a
requested interval of 250 microseconds. Profile separately from timed
runs and allow the sampler a second logical CPU. Check the sample count
and per-thread breakdown before interpreting a profile.

## Ryzen 7 5800X on Windows 11

The December 2026 desktop baseline used public main `357e51ed2ddf`,
MSVC 14.44.35207, SDK 10.0.26100.0, Ninja Multi-Config Release
(`/O2 /Ob2 /DNDEBUG`), FX and sccache enabled. The translator
fingerprint was `f691335d5f3227ec`. The host had 64 GiB DDR4-2400,
AVX2, FMA, F16C, BMI1/2 and LZCNT. CPUID reported no GFNI.

`GetSystemCpuSetInformation` returned a single efficiency class and eight
adjacent pairs from 0/1 to 14/15. On this host use 0x4000 for CPU 14,
0x5555 for the first logical processor of each physical core, and 0xffff
for all 16. Inherit affinity at process creation, use AboveNormal on
both sides and check the child mask. No benchmark worker ran on CPU 15
for the single-core tests. Ordinary background activity on that sibling
was about 1–3% at the median. Other desktop processes remained active.

### Factory cube and thread scaling

Use the official Blender 4.5.14 builds at `62c1db4208e8`. Compare native
Windows x64 and macOS ARM64 under Alchemy. Pass the following arguments
after the executable or app path, replacing the thread count, script
and output paths as needed. Use guest-visible paths under Alchemy.

```text
-b --factory-startup -noaudio -t 1 --python-exit-code 9 --python tests/fx/bench/render_phases.py -- cube.png 640 48 CYCLES
```

The script selects CPU, 640×360, seed 0, fixed samples, no denoising
or adaptive sampling. Time the render separately from the PNG save.
Use one discarded warmup per build and six alternating measured pairs,
each in a fresh process with its own build's warm translation cache.
The times below are medians, with median absolute deviation (MAD).
Throughput is the ratio of medians. The last column summarizes the
six individual native/translated ratios in percent.

| Threads | Native render (s) | Translated render (s) | Throughput | Paired median ± MAD |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 4.378 ± 0.047 | 6.140 ± 0.041 | 71.3% | 71.3 ± 0.9 |
| 8 | 0.643 ± 0.003 | 0.943 ± 0.040 | 68.2% | 70.8 ± 6.8 |
| 16 | 0.463 ± 0.010 | 0.767 ± 0.007 | 60.3% | 60.3 ± 1.6 |

At one thread native/translated medians were 0.363/1.971 s to
`PREPARED`, 0.114/0.394 s to save, 0.112/0.328 s from `PHASES` to exit
and 4.970/8.855 s for the process. QueryProcessCycleTime gave
18.42/33.07 billion process cycles. The independently timed phases
need not add to the median total. Across all thread counts the decoded
RGBA SHA-256 prefixes were `a139dc06fc7f` native and `2b4044c2db81`
translated. Compare each candidate to the prior translated image.

The eight-thread run had appreciable noise. As a separate diagnostic,
sample worker CPU times every 250 ms during a 256-sample render, omitting
startup and the ends of the render. Native/translated used 7.95/7.98
logical CPUs with eight workers and 14.70/14.68 with sixteen. One pair
at each count rules out gross underutilization in those samples. This
measure includes busy waits and cannot isolate execution-unit contention.

For a cache diagnostic set `TRANSMUTE_FX_CACHE_DIR` to an empty directory
and then reuse it. With stats enabled and 16 samples on one core, the
cold/warm runs translated 20,558/252 regions, with 1.571/0.003 s of JIT
work. Time to `PREPARED` was 4.761/2.125 s. These are individual runs
with instrumentation overhead. The OS file cache was left intact.

### Interpreter workloads

For Richards, check out `chromium/octane` at
`570ad1ccfe86e3eecba0636c8f932ac08edec517` in `artifacts/octane`.
Use `ELECTRON_RUN_AS_NODE=1` with both VS Code 1.142.0 archives
(`6d62b1d5`). Run `tests/fx/bench/v8bench.js richards 36000` and check
the reported architectures, Node 24.21.0, Electron 43.7.7 and V8
`15.0.245.31-electron.0`. The script times the 500 warmup iterations
separately. For CPython use the matching Windows x64 and ARM64
interpreters from Blender, `PYTHONHASHSEED=0`, and
`tests/fx/bench/pybench.py --pybench-profile loops 4`. The Python
fixture reports its best of four after its own warmup. Use the same
process rotation and CPU 14 as above.

| Workload | Native (ms) | Translated (ms) | Throughput | Paired median ± MAD |
| --- | ---: | ---: | ---: | ---: |
| Octane Richards | 2102.2 ± 11.5 | 3776.3 ± 10.1 | 55.7% | 55.8 ± 0.5 |
| CPython loops | 414.4 ± 2.3 | 1010.8 ± 7.3 | 41.0% | 40.8 ± 0.3 |

The Richards workload here uses the upstream Octane scheduler and its
queue and hold checks. The earlier laptop numbers used a different
harness. Compare timings only within the same workload.

### Rejected non-GFNI direction-table walk

In the sampled macOS cube, 366 of 1,498 samples in Blender at
`+0x2e48e0c` fell in the CLZ/shift loop. Reversing the mask once with
BSWAP and three scalar mask/shift stages allowed TZCNT/BLSR traversal
on this host. It grew that region from 4,096 to 4,192 bytes.
Ten rounds of `fx_pattern_bench.ps1 -Kernel index_walk` cost 18.0% more
cycles per operation (range +15.7% to +20.5%, check `3a96cb13752af5`).
Six rotated cube rounds gave 6.160 s before and 6.189 s after, with
one paired win and identical translated pixels. Keep the existing
LZCNT/SHLX code on this CPU. The GFNI implementation was not exercised.

### Indirect lookup on Zen 3

The BMI2 experiment replaced `mov eax, ecx` and `shr eax, 12` with
`rorx eax, ecx, 12` before XOR and masking. An initial six-round
`call_ret` result changed sign when repeated with longer runs.
At `-only call_ret -scale 3500 -reps 7`, rotate the native,
unchanged and experimental binaries on CPU 14 for twelve rounds
after a discarded warmup. Medians were 5,927, 8,674 and 9,846 ns,
respectively. The rotate lost all twelve pairs, with a median
throughput change of -11.8% (MAD 0.9 percentage points).

Six-round application checks also favored keeping the shift.
The comparator includes the graphics fixes through `44c9e56` and
has the baseline translator fingerprint. All results checked equal.

| Workload | Iterations | Native (ms) | Shift (ms) | Rotate (ms) | Paired throughput change |
| --- | ---: | ---: | ---: | ---: | ---: |
| Richards | 36,000 | 2,112 | 3,817 | 3,953 | -3.76% |
| DeltaBlue | 7,500 | 340 | 656 | 644 | +0.06% |
| Navier-Stokes | 3,000 | 8,005 | 10,014 | 10,284 | -2.38% |
| CPython loops | 4 | 413 | 1,034 | 1,033 | -1.23% |

### Mach-O export lookup during startup

VTune software sampling on a warm Alchemy launch put about 127 ms
of effective CPU time in the image export index's `find`. A global
weak-symbol lookup can search every loaded image for a strong
definition. With `ALCHEMY_ROBIN_MAP=ON`, reuse the hash for those
probes. Keep normal name comparisons and resolve a renamed re-export
with its own name. The set of visible definitions can change on dlopen.

Use the builds and CPU 14 above. Run Blender in a new process for each
observation with `-b --factory-startup -noaudio -t 1 --python-exit-code 9`
and a small `--python` script that writes `bpy.app.build_hash` to a
fresh file. Check for `62c1db4208e8` and exit code zero. Stop timing
after process exit. Use separate warm translation caches per build.
The comparator was built from the source at `44c9e56`, with translator
fingerprint `f691335d5f3227ec`. The two intervening commits through
`4f82c31` changed profiling tools, fixtures and documentation only.

* With `ALCHEMY_PERF=1`, subtract the timestamp at
  `loader: images mapped, binding starts` from `loader: bound`.
  Two discarded warmups and eight alternating pairs gave 197.45 ±
  2.15 ms before and 105.55 ± 1.95 ms after (median ± MAD). Binding
  took less time in every pair. This interval excludes mapping and
  Metal device creation.
* With instrumentation off and one discarded warmup, nine rotations
  gave median wall times of 0.486 s native, 2.262 s before and 2.153 s
  after. The initial paired gain of 2.46% had a MAD of 5.46 percentage
  points. A further twelve alternating pairs gave 2.193 vs 2.113 s,
  7.898 vs 7.553 billion process cycles, and a paired throughput gain
  of 4.42% (MAD 3.14 points).
* Across all 21 pairs, 17 wins and a median paired throughput gain of
  3.85%. Two launches reported that the executable had to slide because
  host memory occupied the preferred range, one per build. Both are
  included. The measurement covers startup through shutdown without a
  render.

### Windows ARM64 EEVEE on the RTX 5080

Blender 4.5.14 (`62c1db4208e8`) on Windows x64 and Windows ARM64,
driver 610.62, factory scene, four CPU threads, affinity `0x5555`,
Above Normal priority. Set affinity and priority on the parent before
launch. Use a fresh process for each observation and a separate warm
FX cache per build. From the repository root, set `$backend` to
`vulkan` or `opengl` and use different output paths for each run.

```powershell
$common = @('-b', '--factory-startup', '-noaudio', '-t', '4',
            '--python-exit-code', '9', '--gpu-backend', $backend,
            '--python', "$PWD\tests\fx\bench\render_phases.py", '--')
& $nativeBlender @common $nativePng 1920 128 BLENDER_EEVEE_NEXT
& $fx $armBlender @common $guestPng 1920 128 BLENDER_EEVEE_NEXT
```

In separate 320×180, four-sample runs, add `--debug-gpu` before
`--python` and check the adapter and the per-process Windows GPU Engine
Running Time counters. Both processes showed increasing 3D time on the
RTX 5080 adapter LUID. Vulkan also identified the card and driver in
Blender's log and showed activity on the copy engine. Remove diagnostics
for timing. Check the final sample count, decoded RGB and clean exit.

Medians in milliseconds except cycles. Each cell gives native / FX.
Discard one warmup per side. Alternate seven Vulkan pairs and rotate
native, original and fixed builds for six OpenGL rounds.

| Backend | Launch to PREPARED | Render ± MAD | Save PNG | After PHASES | Entire process | Billion process cycles |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Vulkan | 460 / 1138 | 284.8 ± 12.4 / 294.1 ± 5.4 | 208 / 343 | 251 / 280 | 1196 / 2069 | 4.21 / 8.63 |
| OpenGL | 326 / 1025 | 794.2 ± 5.2 / 797.8 ± 5.7 | 210 / 345 | 173 / 208 | 1500 / 2372 | 8.17 / 12.41 |

Render throughput was 96.86% for Vulkan and 99.56% for OpenGL, with
paired medians of 96.81 ± 3.77 and 99.35 ± 1.05 percentage points.
This measures the entire Blender render call including CPU submission
and synchronization. Full-process throughput was 57.81% and 63.25%.
The largest gap was before the script printed `PREPARED`.

The original FX build at `357e51e` exited with `0xc0000005` during
Vulkan instance creation. Using the system Vulkan loader kept the
native layer chain intact. On OpenGL, the original FX render median
was 827.9 ms and all translated images matched it pixel for pixel.
On each backend, native and translated RGB differed by one level in
one channel at 17 of 2,073,600 pixels. Each side produced a stable
image across rounds. These are headless tests and exclude viewport
presentation and interactive input.

### Windows cached-region startup on Zen 3

Use the Windows x64 and ARM64 Blender builds above. For a populated
cache, run the CPU cube plus the OpenGL and Vulkan EEVEE workloads
before timing. Copy that closed cache to a separate directory for each
build. A cache populated only by the startup test can miss the largest
resize. Keep the default preload policy, set `TRANSMUTE_FX_CACHE_DIR`
per build and enable `TRANSMUTE_FX_STATS=1` for the diagnostic launches.
Compare native, the runtime at `1b56673` and the changed runtime.
Rotate the order after one discarded round. Check the revision printed
by the guest and wait for clean process exit. Use a fresh marker path
on every launch. Save this as `startup.py`.

```python
import bpy, sys
with open(sys.argv[-1], "w") as f:
    print("STARTUP-OK", bpy.app.version_string, bpy.app.build_hash, file=f)
```

Append these arguments to the Blender command and use `-t 1` for the
single-CPU measurement.

```text
-b --factory-startup -noaudio -t 4 --python-exit-code 9 --python startup.py -- marker.txt
```

Both translated builds reported
44,372 regions at the median, 100% cache hits and zero JIT translations.
The table below gives wall time from process creation through exit.
The final column is the median of paired old/new throughput changes
with MAD in percentage points.

| Affinity and Blender threads | Rounds | Native ms | Before ms | After ms | Paired gain |
| --- | ---: | ---: | ---: | ---: | ---: |
| 0x5555, 4 | 10 | 440.7 ± 8.0 | 1177.7 ± 11.7 | 790.5 ± 11.6 | 48.55 ± 4.28% |
| 0x4000, 1 | 8 | 448.2 ± 10.6 | 1318.6 ± 8.2 | 941.7 ± 7.6 | 41.10 ± 2.28% |

All 18 matched launches improved. On the first mask, process cycles
fell from 5.02 to 3.57 billion (native 1.37), and throughput rose
from 37.4% to 55.8% of native. Cumulative preloader time across
workers fell from 708 to 258 ms. Peak working set stayed near 440 MB.

VTune software sampling pointed to `FlatMap<MapEntry>`. In a separate
instrumented launch, growing at 196,608 live entries spent 348.6 ms
allocating and filling 2,097,152 slots, then 3.1 ms rehashing. MSVC
compiled the fill from one empty slot into `rep movsq` with source and
destination only 32 bytes apart. Constructing the slots in place
emitted direct stores. This leaves the hash, load factor, invalidation
and cache format unchanged. The effect depends on compiler output
and which table sizes a workload crosses.

For Windows Cycles use the factory-cube command above with `-t 8`,
mask 0x5555, 640×360 and 192 samples. An initial 80-sample run
(eight rounds) showed a 4% render-only loss. Extending to 12 rounds
at 192 samples split render wins evenly, with paired throughput
change −0.03% and MAD 7.59 percentage points. Treat this as a startup
improvement. The decoded RGBA images matched the previous translated
build in every round of both runs.

| Phase in seconds, 192 samples | Native | Before | After |
| --- | ---: | ---: | ---: |
| Launch to PREPARED | 0.349 | 1.035 | 0.638 |
| Render | 2.353 | 3.192 | 3.214 |
| Save PNG | 0.107 | 0.212 | 0.216 |
| After PHASES | 0.108 | 0.156 | 0.165 |
| Whole process | 2.920 | 4.639 | 4.261 |

Each phase is a separate median. All 12 preparation times improved.
Whole-process paired throughput rose 9.61% (MAD 5.57 percentage
points). Median process cycles through the PREPARED marker fell
from 4.69 to 3.20 billion. Between PREPARED and Blender's Finished
message they were 96.50 and 97.27 billion.

### Vector min/max with live branch flags

The Windows ARM64 BVH4 slab kernel places `SUBS` before twelve
min/max instructions and uses its flags for the loop backedge.
When RCX is available, a single `MOVMSKPS` and `JRCXZ` can guard the
entire group without overwriting those flags. The cold path must
also preserve flags, including for equal operands and NaNs. In the
sampled region at `bench_simd.exe+0x18c0` the guard count fell from
12 to 1, total code from 3,376 to 3,264 bytes and hot code from
1,107 to 981 bytes.

On an AVX2/FMA host run `scripts/fx_bench.ps1 -Groups simd -NoOld
-Cpu 14 -Runs 10` with the CPU adjusted for the host. This checks five
kernel results, including the corrected four-lane cross product.
For matched rounds, first build with `tests/fx/bench/build.ps1`.
Launch `build-fx-corpus/fx/bench/x64/bench_simd.exe scale=1` directly
and the ARM64 sibling through each `transmute-fx.exe`, rotating
the three launches. Use a separate cache per build. For cold runs
use a fresh directory per process. Each kernel also warms up in
process before reporting its timed interval.

One discarded round and ten measured rounds per cache setting on
the runtime at `2e9fd05`. The table gives ns per group of four boxes
and paired throughput gain with MAD in percentage points.

| FX cache | Native | Before | After | Paired gain |
| --- | ---: | ---: | ---: | ---: |
| Warm | 2.056 | 5.231 | 4.291 | 21.33 ± 0.94% |
| Fresh | 2.058 | 5.124 | 4.291 | 20.05 ± 1.35% |

Each run checked 51,200,000 slab operations with checksum `2b7cd00`.
Throughput rose from 39.3% to 47.9% of native in the warm case.
Across the whole five-kernel process, median cycles fell from 2.389
to 2.203 billion. The later table-shuffle kernel lost 3.4% in this
order. Its sampled 864-byte region was byte-identical across builds,
at different addresses. Running just that kernel in a separate
process on `ee42e76` split twelve pairs evenly (0.0 ± 0.42%).
The isolated slab still gained 18.85 ± 0.54% across ten pairs.

The application results do not establish a Cycles render speedup.
On `ee42e76`, CPU 14, one thread, the Windows Classroom render
(320×180, 16 samples) changed by −0.18 ± 3.00% across ten rounds.
The macOS guest factory cube (640×360, 48 samples) changed by
+1.00 ± 1.07% across eight. All single-thread guest images matched
their translated references exactly. Eight-thread Classroom varied
by 14 pixels in an unchanged reference pair and seven in an unchanged
candidate pair. Use the single-thread scene for exact comparisons.

### macOS Blender EEVEE shader compilation on Zen 3

The factory cube exercises shader startup even at 160×90. On a
Ryzen 7 5800X with an RTX 5080, Blender 4.5.14 selected the NVIDIA
Metal device. In a separate diagnostic run the guest process's
Windows GPU counters advanced on the RTX adapter (3D and copy).
The run created 95 Vulkan pipelines. There is no native macOS Metal
reference on this host.

To reproduce, use the macOS ARM64 build under `alchemy-fx` with
`-b --factory-startup -noaudio -t 4 --python-exit-code 9` and
`--python` pointing to `tests/fx/bench/render_phases.py` in the
guest filesystem. Pass `-- <output.png> 160 4 BLENDER_EEVEE_NEXT`.
Use a fresh process, one logical processor per core (here `0x5555`),
above-normal priority, `ALCHEMY_PERF=1`, `ALCHEMY_METAL_DEVICE=RTX 5080`
and an independent warm FX cache per build. For each cold shader
observation, set `ALCHEMY_MSL_CACHE` to an empty directory and
`ALCHEMY_METAL_PIPELINE_CACHE` to a separate copy of the same
warmed Vulkan cache. Leave the driver's own caches alone.

A VTune software profile of the largest captured fragment shader
put `Structurizer::dominates` first. Propagating loop membership in
reverse postorder avoids walking the dominator chain for every
block of every loop. Recording a selection retains the analysis
until a new join or unreachable merge changes the graph.
Use `ALCHEMY_MSL_DUMP` to capture sources in a separate run and
`ALCHEMY_MSL_TIMING=1` with `alchemy_msl_tests compile <file.metal> <dir>`
to isolate lowering. Keep the matching `.options` beside each source.

On CPU 14, one warmup and six alternating pairs per change, the
largest shader's median lowering time fell from 922 to 461 ms with
analysis reuse, then from 458 to 228 ms in the loop comparison.
Both changes together produced byte-identical SPIR-V to the
deterministic compiler at `2cdae8a` for all 77 functions in 76
captured libraries. Both sets passed `spirv-val --target-env vulkan1.3`.

Compared with `3ef410a`, after one discarded pair, eight alternating
pairs with fresh shader caches gave the following medians. Paired
throughput changes are medians with MAD in percentage points.

| Interval | Before | After | Paired change |
| --- | ---: | ---: | ---: |
| Preparation | 1.738 s | 1.703 s | +1.85 ± 1.79% |
| Render including shader compilation | 11.455 s | 9.873 s | +16.86 ± 1.38% |
| Save PNG | 404 ms | 432 ms | −7.40 ± 4.06% |
| Shutdown | 452 ms | 463 ms | −3.76 ± 4.71% |
| Full process | 14.088 s | 12.474 s | +13.09 ± 1.29% |

All eight render and full-process pairs improved. Median process cycles
fell from 49.32 to 38.85 billion, excluding child Clang processes.
Six additional pairs with warm caches and source dumping enabled
gave 221.0 vs 221.9 ms to render and 2.669 vs 2.671 s end to end
(+0.15 ± 1.73% paired). PNG saving was also slower here, 382 vs
422 ms. The cause remains open. All decoded images matched the
original translated reference exactly. The improvement is in cold
shader compilation, with no demonstrated warm render gain.

### Avoiding a second Clang pass on large Metal sources

The same EEVEE scene submitted seven large sources with few entry points.
Each first ran through preprocessing, rewriting and Clang syntax checking,
then repeated the front end for full compilation. With the eager or lazy
decision made after rewriting, a separate `-fsyntax-only` pass remains
necessary only for lazy libraries. A diagnostic pair with
`ALCHEMY_MSL_TIMING=1` showed seven such passes before and zero after.

Against `6ca31e5`, using the cold shader procedure above and a new series
of eight alternating pairs after warmup, median render time dropped from
10.162 to 8.959 s (+13.78 ± 1.82% paired throughput). Total process time
fell from 12.794 to 11.559 s (+10.18 ± 0.83%). Both intervals improved in
all eight pairs. Process cycles excluding Clang children fell from 39.56
to 38.00 billion. Preparation was 1.723 vs 1.714 s, PNG output 439 vs
420 ms, and shutdown 448 vs 474 ms. All decoded pixels matched the
original translated reference. These are separate comparisons with
different baselines. Do not add the percentages.

### Cold translation and loop detection on Zen 3

The planner used to search the control-flow graph from every candidate
loop header. A diagnostic cold DeltaBlue run visited 30.1 million nodes
in graphs with 2.70 million instructions and 127,672 candidate headers.
An edge from a later instruction to an earlier one closes a cycle exactly
when the two instructions belong to the same strongly connected component.
The planner now computes those components once and still records the
furthest source of a cycle for each header, including self-loops.
An instrumented build ran the former search on the same graphs as the
new pass during Blender, CPython and Electron runs. The boundaries
agreed on over 32,000 graphs with backward edges.

Compare Release builds with the FX source at `8ddf588` on CPU 14. Use the
Blender 4.5.14 startup marker above and the matched Electron archives with
`v8bench.js deltablue 18000`. Set `TRANSMUTE_FX_CACHE_DIR` to a new empty
directory for **every** invocation. For translated Blender enable
`TRANSMUTE_FX_STATS=1`, `ALCHEMY_FX_STATS=1` and `ALCHEMY_PERF=1`.
Discard one rotation, then rotate native x64, candidate and prior FX
over eight rounds. These medians cover process creation through exit.
The paired column gives the median of before/after throughput changes
and its MAD in percentage points.

| Cold process | Native | Before | After | Paired change | Wins |
| --- | ---: | ---: | ---: | ---: | ---: |
| Windows ARM64 Blender | 457 ms | 2,356 ms | 2,264 ms | +4.62 ± 1.44% | 7/8 |
| macOS ARM64 Blender | 461 ms | 4,988 ms | 4,900 ms | +1.98 ± 0.70% | 8/8 |
| macOS ARM64 Electron, DeltaBlue | 904 ms | 5,068 ms | 4,835 ms | +5.33 ± 3.21% | 6/8 |

On Windows, FX translated a median 2,103,378 guest instructions on both
builds. JIT time fell from 1,008 to 928 ms (479 to 441 ns/instruction),
winning all eight pairs. Installation took 92 vs 91 ms and cache flush
202 vs 205 ms. Median process cycles in billions fell from 8.34 to 7.95
on Windows, 18.34 to 18.00 on macOS Blender and 18.08 to 17.18 on
Electron. macOS background translation can change how much work runs
on the main thread. DeltaBlue returned 208 throughout, but its timed
JavaScript interval had 12.1 points of paired dispersion with a cold
cache. These results establish a cold-start benefit only.

With warm translation caches and 36,000 iterations per process, median
DeltaBlue time was 2,796 vs 2,790 ms over 12 alternating pairs and
Richards was 3,761 vs 3,782 ms over eight. Both paired changes were
smaller than their MAD. Six warm Windows Cycles cube pairs at eight
threads and 80 samples produced identical decoded pixels between FX
builds (1.303 vs 1.297 s median render time).

### Reducing four weighted lane masks

The same BVH4 slab loop also computes the four-bit hit mask with
`AND Vd.16B, Vn.16B, Vm.16B`, `ADDV Sd, Vd.4S`, `FMOV Wt, Sd`.
When every lane of Vn is all ones or all zeros and Vm contains
`{1, 2, 4, 8}`, bit i of the sum is the sign bit of lane i.
FX can use `MOVMSKPS` and write the scalar back with `MOVD` if Vd
is live. An invariant weight vector can be checked once outside
the loop. On mismatch the cold code performs the actual AND and
wrapping horizontal sum. The sampled slab region grew from 3,264
to 3,328 bytes (981 to 991 hot), including the check and fallback.

Use the Windows SIMD procedure above with warm caches. The reference
FX build was `a29579f`, the candidate was based on `356ba84`. The
intervening commit changed the macOS runtime. All runs used CPU 14
and one discarded round. There were twelve rotated rounds with
native x64, reference, an intermediate build and the final build.

| Metric | Native | Reference | Final | Paired throughput gain ± MAD |
|---|---:|---:|---:|---:|
| Slab, ns per four boxes | 2.061 | 4.286 | 3.848 | 11.13% ± 1.28 pp |
| All five kernels, process ms | 446.5 | 611.0 | 589.3 | 3.42% ± 1.37 pp |
| All five kernels, process Gcycles | 1.588 | 2.207 | 2.127 | 3.84% ± 1.17 pp |

For a longer check, run only the slab call in `bench_simd.c` with
`scaled(2000000)` repetitions. Eight rotated rounds of 512 million
groups gave 2.066, 4.279 and 3.808 ns per group respectively, or
54.3% of native throughput. FX improved in all eight pairs, by
13.26% median with 0.43 points MAD. Median process cycles fell
from 8.789 to 7.827 billion. The checksum was `1b2e0200` on all
three builds.

Code placement matters here. An intermediate fallback left one XMM
spill and slowed the following saturation filter by 18% despite
byte-identical filter code. The final fallback can overwrite a live
destination after reading both operands. Only two slab records in
the five-kernel cache changed, each by 64 bytes. The following filter
took 0.781 vs 0.775 ns per operation (paired +1.06% ± 3.37 pp).
In isolation all five cache records were byte-identical. An initial
−0.45% across eight pairs shrank to −0.22% ± 0.61 pp across another
20 alternating pairs (0.7328 vs 0.7326 ns per operation).

Eight rotated Windows Cycles rounds preserved every decoded pixel
between FX builds. Classroom at 320×180, 16 samples on one thread
took 6.871, 10.420 and 10.178 s for native, reference and final.
The 640×360 factory cube at 96 samples on eight physical cores took
1.165, 1.554 and 1.547 s. The paired render changes were +1.56%
± 1.37 pp and −0.13% ± 1.83 pp. The guarded sequence was present
in the slab benchmark and absent from the cached Blender and Embree
code inspected here. These runs establish a kernel improvement only.

### Concurrent Metal library requests

Blender can request the same uncached Metal library on several worker
threads. Serialize the cache lookup and compile for that key. Workers
on other keys can keep compiling, and a waiter rechecks its own full
or outline requirements when the first worker finishes.

Repeat the macOS EEVEE procedure above at 160×90, four samples and
four render threads on mask `0x5555`. Start each process with an
empty MSL directory, the same seeded Vulkan pipeline cache and a
warm FX cache. Use `ALCHEMY_PERF=1` to count compiles and cache hits.
Against `bb0d94d`, two sets of eight alternating pairs after warmup
showed 79–81 compiles before and exactly 78 after, out of 86 library
requests. All 78 on-disk results were byte-identical across builds,
as were the decoded images. In the second set, Windows job accounting
showed a median of 303 vs 291 processes including descendants, fewer
in every pair. Total process-tree CPU time varied by more than the
paired change. The cold wall-time gains of 0.66% and 0.62% were
within their respective 1.63 and 1.19 point MAD. Eight warm-cache
pairs gave 2.633 vs 2.632 s.

To isolate contention, place four copies of the same captured library
and its matching options under distinct stems in an otherwise empty
`ALCHEMY_MSL_CORPUS`. Set `ALCHEMY_MSL_CORPUS_THREADS=4` and
`ALCHEMY_MSL_TIMING=1`, then run `alchemy_msl_tests corpus` in a fresh
process per trial. For the 6,642-byte Blender source with dump suffix
`417ff23045ba6897`, the worker interval dropped from 514.4 to 481.9 ms
over ten alternating pairs (paired +9.00% ± 3.74 pp, nine wins).
All four outputs passed SPIR-V validation, with one compile instead
of four. The benefit is specific to concurrent cache misses.
