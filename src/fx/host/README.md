# src/fx/host: the fx engine's host seams

The FX engine uses this directory for portable host operations.
[`host.hpp`](host.hpp) defines the rules. The
[host boundary guide](../../../docs/FX_HOST_SEAMS.md) describes the backends
and the remaining Windows-specific calls in the PE guest personality.

* **Areas:** `sync` (RwLock, CondVar), `time`, `thread` (threads, TEB,
  activation contexts, the thread exit hook, the thread pool), `process`,
  `vm` (reservations, protection, placeholders and sections, the guest heap),
  `fault` (the first-chance fault handler and the interrupted CPU context),
  `guard` (memory accesses that may fault), `unwind` (unwind lookup for the
  code arena), `env`, `file` (the translation cache's files), `text`,
  `sample` (diagnostic thread sampling) and `diagnostics` (backend-owned
  diagnostics: core-type statistics).
* **Backends:** `win32/` and `linux/`. `TRANSMUTE_FX_HOST` (CMake,
  `component.cmake`) selects one; `TRANSMUTE_FX_HOST_<BACKEND>=1` picks its
  inline headers.
* **Hot calls are inline** in `<backend>/*.hpp`; on Windows, `win32/kernel32.hpp`
  declares the few kernel32 functions they need exactly as the SDK does, so
  fx headers stay free of `windows.h`.
* **Adding a call:** put it in its area's header, implement it in every
  backend, and test it in `tests/host_tests.cpp` (behaviour every backend
  has), `tests/host_win32_tests.cpp` (agreement with the Win32 API), or
  `tests/host_linux_tests.cpp` (Linux backend specifics).
* **Not here:** generated code keeps the Win64 calling convention across hosts
  (using `FX_GENERATED_ABI` `ms_abi` on System V hosts), and the PE guest
  personality (`loader/`, `abi/`, `seh/` Win32 layouts) is Windows-only
  (Linux uses `src/fx/runtime/pe_absent.cpp` and `src/fx/seh/arm64_nt.hpp`);
  see `docs/FX_HOST_SEAMS.md`.
