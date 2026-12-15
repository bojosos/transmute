# libdispatch

Queues (serial, concurrent, main, global; suspension, specifics,
initially-inactive and QoS attributes, workloops as serial queues), target-queue
hierarchies (a queue targeting a private queue runs its work as work items of
that queue, so a serial target serializes everything that targets it;
`dispatch_get_specific` searches the hierarchy), groups, sources (timer, data,
read/write, vnode, process, signal, memory pressure, and Mach send/receive when
the Mach provider is installed), semaphores, `dispatch_apply`, deadlines,
dispatch blocks (`dispatch_block_create`, `_wait`, `_notify`, `_cancel`,
`DISPATCH_BLOCK_BARRIER`), `dispatch_assert_queue*`, `dispatch_async_and_wait*`
and finalizers (`dispatch.cpp`, alchemy_core). Queue work runs on pooled guest
worker threads. `dispatch_once` is `libsystem/misc/libsystem_misc.cpp`'s.

`dispatch_queue_create_with_target` retains private targets. The target becomes
fixed on activation and an explicit QoS attribute takes priority over a global
target's QoS. `dispatch_apply` enters the queue through normal synchronous
submission. Its helpers see the queue's specific data, and a serial queue
anywhere in the target chain keeps the iterations serial. Replaced and retired
keys run their destructors on the default global queue.

The guest worker pool orders pending tasks by QoS class and relative priority,
preserving FIFO order within a queue and honoring its barriers. Asynchronous
work, `dispatch_async_and_wait` and `dispatch_apply` use the queue's QoS for
guest timeshare priority. A private target can raise that priority. Plain
`dispatch_sync` preserves the caller's QoS. Nested callbacks restore the
previous priority on return or unwind. Host thread priorities are unchanged.

Queues inherit the closest explicit autorelease frequency in their target chain.
Global queues use `NEVER` and workloops default to `WORK_ITEM`. With libobjc
installed, `WORK_ITEM` opens a pool for each asynchronous item, each
`dispatch_async_and_wait` invocation and each `dispatch_apply` iteration.
The pool includes disposal of the copied block. Plain `dispatch_sync` and
`dispatch_barrier_sync` leave the executing thread's pool unchanged.

An outstanding group enter keeps the group alive through the matching leave.
A waiter observes completion of its batch even when another batch starts
before it wakes. Groups and semaphores send their finalizers to an explicitly
assigned target queue. Without a target they run inline on disposal.
Each source delivers registration, events and cancellation
one at a time, including on concurrent targets. Cancellation finishes before
the source's finalizer may run.

* **GUI** (alchemy-fx): dispatch data objects (`dispatch_data.cpp`) and
  dispatch objects as Objective-C objects plus I/O channels
  (`dispatch_objects.cpp`). They add reference handlers to the provider
  (`add_dispatch_reference_handler`, `include/alchemy/darwin_dispatch.hpp`).
  The provider owns both `dispatch_retain` and `dispatch_release`. Each
  handler also checks whether a process fork would lose live host state.
  Nonempty data, retained data maps, I/O channels and pending operations
  prevent a snapshot. The child recreates the immortal empty data object.
* **Host dependencies:** host threads and condition variables (through the
  guest thread pool), and the steady and system clocks.
* **Unsupported:** other source types (`dispatch_source_create` returns
  NULL). Per-block QoS, workloop workgroups and QoS floors are accepted as
  hints only. Workloops currently execute in submission order.
  `dispatch_async_and_wait` uses the same
  thread selection as `dispatch_sync`. Signal sources see the signals libSystem
  delivers to the process (kill/raise to itself). Process sources report child
  exit only. The SDK also declares Darwin's fork, exec and signal masks.
  I/O channels hand data over as it is read (`dispatch_io_set_interval` does
  not pace deliveries).

The [SDK guest](../../../../tests/sdk/dispatch.c) checks queue context, group
and source lifetimes, finalizers and a binary pipe round-trip through dispatch
data and an I/O channel. The [Objective-C guest](../../../../tests/sdk/dispatch_autorelease.m)
checks actual deallocation across nested work, inherited pools and apply iterations.
The [core tests](../../../../tests/alchemy_dispatch_tests.cpp) and GUI
`alchemy_gui_dispatch_api`, `alchemy_gui_dispatch_objects` and
`alchemy_gui_dispatch_data` tests exercise the providers directly.
