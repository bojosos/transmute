# Transmute and Alchemy documentation

Use [Transmute](TRANSMUTE.md) for Windows ARM64 executables on Windows x64.
Use [Alchemy](ALCHEMY.md) for macOS ARM64 applications on Windows or Linux x64.
The [Intel Mac interpreter](ALCHEMY.md#intel-mac-executables) has a narrower
instruction and library profile.

## Start here

* [ALCHEMY_BUILD.md](ALCHEMY_BUILD.md): building on Windows (Ninja + sccache or Visual Studio) and Linux (Clang + Ninja + ccache).
* [TRANSMUTE.md](TRANSMUTE.md): the ARM64 Windows (PE) runtime, its command line and probes.
* [ALCHEMY.md](ALCHEMY.md): the macOS runtime's command line, supported profile and provenance.
* [Build and test the Alchemy SDK](ALCHEMY.md#alchemy-sdk) for ARM64 macOS guests.
* [Run the same tools under different engines](ALCHEMY_TOOL_COMPARISON.md) with checks for matching output.
* [Windows child process policy](TRANSMUTE_CHILD_POLICY.md) and [Darwin fork modes](ALCHEMY_PROCESS.md#fork-and-vfork).
* [ARCHITECTURE.md](ARCHITECTURE.md): translator and operating-system boundaries.
* [ALCHEMY_PROVIDERS.md](ALCHEMY_PROVIDERS.md): how the macOS layer is organized: one directory per
  framework under `src/alchemy/darwin/`, each with a README saying what is real and what is unavailable.
* [../ROADMAP.md](../ROADMAP.md) and [../THIRD_PARTY_NOTICES.md](../THIRD_PARTY_NOTICES.md).

## The fx engine

* [FX_ENGINE.md](FX_ENGINE.md): design, invariants, code generation, caching and profiling.
* [FX_HOST_SEAMS.md](FX_HOST_SEAMS.md): OS seam inventory across Win32 and Linux.
* [FX_FOLLOWUPS.md](FX_FOLLOWUPS.md): remaining correctness and performance items.
* [ALCHEMY_MEMORY.md](ALCHEMY_MEMORY.md): shared image pages, translation cache views and code-arena reclamation.
* [Profile translated code](FX_PERF.md) and [measure P-cores and E-cores separately](FX_HYBRID_PERFORMANCE.md).
* Recorded measurements include [wave 1](FX_PERF_WAVE1.md), [wave 2](FX_PERF_WAVE2.md),
  [Cycles Classroom](FX_CLASSROOM_PROFILE.md) and [macOS Blender](ALCHEMY_PERF.md).

## Alchemy subsystems and hosts

* [ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md): Linux host backend (`ALCHEMY_HOST=linux`), status and CI.
* [ALCHEMY_OBJC_CF.md](ALCHEMY_OBJC_CF.md): Objective-C and CoreFoundation.
* [ALCHEMY_QUARTZ2D.md](ALCHEMY_QUARTZ2D.md): Quartz 2D, CoreText and ImageIO.
* [Metal](../src/alchemy/darwin/metal/README.md), [MetalFX render results](ALCHEMY_METALFX.md),
  [Core ML inference](../src/alchemy/darwin/coreml/README.md) and [Vision](../src/alchemy/darwin/vision/README.md).
* [../src/alchemy/darwin/msl/README.md](../src/alchemy/darwin/msl/README.md): the MSL-to-SPIR-V compiler.
* [ALCHEMY_NETSEC.md](ALCHEMY_NETSEC.md): network and security providers.
* [ALCHEMY_PROCESS.md](ALCHEMY_PROCESS.md): child processes and shared memory.
* [ALCHEMY_SWIFT.md](ALCHEMY_SWIFT.md), [ALCHEMY_OSS_RUNTIMES.md](ALCHEMY_OSS_RUNTIMES.md), and
  [../runtime/README.md](../runtime/README.md): guest Swift, LLVM and vendored `/usr/lib` runtimes.
* [../scripts/conformance/README.md](../scripts/conformance/README.md): open-source conformance suites and macOS baselines.
* Plans: [ALCHEMY_TOOLCHAIN_PLAN.md](ALCHEMY_TOOLCHAIN_PLAN.md).

## Applications

Static import inventories record one scan of one build. They can include
unused dependencies and cannot establish how an application behaves. Use the
execution reports for tested workflows and the inventories to reproduce a scan.

* Chrome: [ALCHEMY_CHROME_AUDIT.md](ALCHEMY_CHROME_AUDIT.md) (real web, benchmarks, follow-ups),
  [ALCHEMY_CHROME_GAPS.md](ALCHEMY_CHROME_GAPS.md), [ALCHEMY_CHROME_GAPS_SYMBOLS.md](ALCHEMY_CHROME_GAPS_SYMBOLS.md).
* Visual Studio Code (Electron): [ALCHEMY_VSCODE.md](ALCHEMY_VSCODE.md) (folder and editor, ripgrep search,
  integrated terminals over node-pty).
* Blender: [BLENDER_TARGET.md](BLENDER_TARGET.md), [BLENDER_GUI.md](BLENDER_GUI.md),
  [ALCHEMY_FX.md](ALCHEMY_FX.md), [ALCHEMY_BLENDER_AUDIT.md](ALCHEMY_BLENDER_AUDIT.md).
* QLab: [ALCHEMY_QLAB_AUDIT.md](ALCHEMY_QLAB_AUDIT.md), [ALCHEMY_QLAB_GAPS.md](ALCHEMY_QLAB_GAPS.md).
* Python: [ALCHEMY_PYTHON.md](ALCHEMY_PYTHON.md), [ALCHEMY_PYTHON_AUDIT.md](ALCHEMY_PYTHON_AUDIT.md).

## Historical milestones and follow-up logs

Dated records kept for provenance, baseline measurements and remaining deferred items:

* Provider refactor follow-ups: [ALCHEMY_REFACTOR_FOLLOWUPS.md](ALCHEMY_REFACTOR_FOLLOWUPS.md).
* Early Transmute reference-engine & legacy-JIT Blender records (Sept–Oct 2026):
  [BENCHMARK_STATUS.md](BENCHMARK_STATUS.md), [COMPATIBILITY_AUDIT.md](COMPATIBILITY_AUDIT.md),
  [PERFORMANCE_IMPLEMENTATION_RESULTS.md](PERFORMANCE_IMPLEMENTATION_RESULTS.md),
  [PERFORMANCE_NEXT_STEPS.md](PERFORMANCE_NEXT_STEPS.md).
* Early Alchemy expansion & engine-requirement logs (Oct 2026):
  [ALCHEMY_EXPANSION.md](ALCHEMY_EXPANSION.md), [ALCHEMY_ENGINE_REQUIREMENTS.md](ALCHEMY_ENGINE_REQUIREMENTS.md),
  [ALCHEMY_PYTHON_FOLLOWUP.md](ALCHEMY_PYTHON_FOLLOWUP.md).

Some early commit hashes refer to development history predating the public
squash. Use the linked source paths and reproduction steps on public checkouts.
