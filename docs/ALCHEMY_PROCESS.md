# Alchemy child processes

Alchemy runs Darwin child processes on Windows and Linux hosts (via
`include/alchemy/host/process.hpp`, `sections.hpp`, `ipc.hpp` and `net.hpp`).
A guest can create pipes, `fork` and `exec`, call `posix_spawn`, `popen` and
`system`, wait for its children and signal them. The Darwin layer is split
across these files:

- `src/alchemy/darwin/libsystem/process/process_model.cpp`: the libSystem interface, part of `DarwinServices`.
- `src/alchemy/darwin/libsystem/process/launch.cpp`: launch specifications, exec target resolution and process creation.
- [fork_snapshot.hpp](../src/alchemy/darwin/libsystem/process/fork_snapshot.hpp) captures and restores the supported FX guest state.
- `src/alchemy/darwin/libsystem/process/shell.cpp`: the built-in shell.
- `include/alchemy/darwin_process.hpp`: the contract between them.

The model works with both engines (`alchemy` and `alchemy-fx`). On Linux, host
spawning uses `fork` + `execve` with `pidfd_open`, `memfd` sections, and an
abstract-socket descriptor broker (`src/alchemy/host/linux/fd_broker.cpp`,
`SCM_RIGHTS`; see [ALCHEMY_HOST_LINUX.md](ALCHEMY_HOST_LINUX.md)). The
sections below describe the shared Darwin model and the Windows host mechanics
(`GetModuleFileNameW`, handle inheritance, job objects) where first designed.

## Children are Alchemy processes

Spawn, exec and the process mode of `fork` start a new instance
of the running Alchemy executable. The [fork worker](#fork-and-vfork)
can exit before starting a separate process.

- **Launch specification.** The parent writes the child's settings into a
  read-only launch specification: argv (including argv[0] as given), envp,
  working directory, Darwin identity, umask, ignored signals, signal mask and
  descriptor table. Explicit resource limits travel with the launch too.
  The specification is an inheritable anonymous file mapping, named on the
  child's command line by the internal option `--alchemy-child-spec <handle>`.
  The child maps it and closes it before any guest code runs.
- **Runtime options.** The child's command line repeats the parent's runtime
  options: `--jit`, `--load-base`, `--dylib-dir`, `--runtime-dir`,
  `--instruction-limit` and the configured `--root`. `--jit-stats` is passed as
  `--jit` so that statistics never mix into a child's stderr.
- **Environments.** The guest environment of a child is exactly the envp that
  exec received. The host environment of the Alchemy process (`ALCHEMY_*`,
  `PATH` for host DLLs, `SystemRoot`) is inherited separately.
- **Descriptors.** Alchemy passes its guest descriptor table separately.
  Windows uses `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` to restrict inheritance.
  Linux preserves the transferred descriptor numbers above 2 during setup.
  Unchanged standard streams also become the child's host standard streams.
  A redirected guest stream has one owner so closing the last writer can
  deliver EOF while the child is still running. Host diagnostics retain
  the original stderr when guest descriptor 2 is redirected. Framework
  messages such as `NSLog` and Objective-C runtime errors follow the
  guest's current descriptor 2, including redirection to a file or pipe.
  - Files, pipes and `/dev/null` (the host `NUL` device): inherited handles.
  - Directories: reopened by path.
  - `/dev/urandom`: recreated.
  - Sockets: duplicated with `WSADuplicateSocketW` for the suspended child.
  - kqueues: not inherited, as on Darwin.
- **Job object.** Every child is created suspended and placed in a
  kill-on-close job object that belongs to its parent, then resumed. When an
  Alchemy process ends, by any means, its children end too. A daemon that
  calls `setsid()` and double-forks therefore does not outlive its Alchemy
  ancestor. This is a deliberate difference from Darwin (no reparenting to
  launchd). It means a test never leaves an orphaned `alchemy-fx`.
- **No windows.** A child never opens a console window: it shares its
  parent's console, or runs with `CREATE_NO_WINDOW` when the parent has none.

### Identity

- `getpid()` is the child's Windows process id.
- `getppid()` is the parent's guest pid.
- `getpgrp()` and `getsid()` come from the specification.
- A top-level process reports `getppid() == 1`. It is its own process-group
  leader, so `setsid()` there fails with EPERM.
- `proc_pidpath` reports the guest path of the process itself and of each of
  its children. For other host processes it reports their image path.
- Users: the guest identity is uid/gid 1000. `ALCHEMY_SUPERUSER=1` in the
  environment starts a process as root, the explicit equivalent of `sudo` for
  installers. A root process may switch
  its real and effective ids between 0 and 1000 under setuid(2) rules. A
  child starts as root exactly when its parent's real or effective uid is 0:
  the parent sets or removes `ALCHEMY_SUPERUSER=1` in the child's environment,
  whatever environment `exec` or `posix_spawn` passes.

### Guest process limits

`getrlimit(RLIMIT_NPROC)` starts at 2,666 for both limits.
`sysconf(_SC_CHILD_MAX)` follows the soft limit. Alchemy counts the guest
itself, pending launches and unreaped children charged to the same real UID
in that parent's child table. Each separately running guest maintains its
own table. This accounting does not aggregate siblings or unrelated guest
trees across host processes, and never changes the host's limits.

`fork`, `vfork`, `posix_spawn`, `popen` and `system` report `EAGAIN` when
a new child would exceed the limit. Real UID 0 is exempt. A failed launch
returns its slot immediately. An `exec` keeps the child's slot, and observing
an exit with `waitid(..., WNOWAIT)` keeps it until a consuming wait.

### Exit status and signals

`waitpid`, `wait`, `wait3`, `wait4` and `waitid` translate host exits and
guest job-control changes into Darwin wait results.

| Child exit | Status |
| --- | --- |
| `exit(n)` | `WIFEXITED`, `WEXITSTATUS == n & 0xff` |
| Ended by a signal's default action after `kill`, `raise` or a fatal guest fault | `WIFSIGNALED`, `WTERMSIG`. The child exits with `0x41430000 \| signal`. A top-level process keeps the shell status 128 + signal. |
| Host crash (NTSTATUS) | `WIFSIGNALED`: SIGSEGV, SIGILL, SIGFPE, SIGINT or SIGABRT, otherwise SIGKILL |

Linux preserves only eight exit bits. Cooperating Alchemy children also
report the full status over the launch socket, so a signal can be
distinguished from an ordinary exit with code 9 or 137. Direct parent
termination records the first accepted request. A separate sibling's
forced termination on Linux can still lose the original guest signal.

- `waitpid`, `wait3` and `wait4` accept `WNOHANG`, `WUNTRACED` and
  `WCONTINUED`. A stop or continuation is reported once and leaves the
  child available for a later exit wait.
- `waitid` supports `P_ALL`, `P_PID` and `P_PGID`. Select one or more of
  `WEXITED`, `WSTOPPED` and `WCONTINUED`. `WNOWAIT` peeks without consuming
  the status. `WNOHANG` returns immediately. The result includes `si_signo`,
  `si_code`, `si_pid`, `si_uid` and `si_status`.
- `pid == 0` and `pid < -1` select a process group.
- `wait4` and `wait3` populate user and system CPU time when host usage is
  available for the reaped process. Other fields are zero.

`kill(pid, sig)` behaves as follows:

- **`pid` is a separate Alchemy child.** The child publishes its signal
  dispositions and masks in its process record.
  - Caught and blocked signals are queued for delivery in the child.
    Repeated instances of a pending standard signal coalesce. An eligible
    guest thread runs the handler at a provider call or a supported wait,
    including `select` and `poll`. A tight loop in guest code can delay
    delivery. Explicitly ignored signals are discarded.
  - `SIGKILL` and unblocked signals with a terminating default action can
    terminate the host child directly. The parent sees `WIFSIGNALED`.
    After a confirmed `SIGKILL` the parent may reap the child before host
    teardown completes. Other terminating signals wait for host exit.
  - `SIGSTOP` requests a cooperative stop. The same applies to `SIGTSTP`,
    `SIGTTIN` and `SIGTTOU` with their default disposition. A stop before
    the child publishes its process record can return `EAGAIN`.
    `SIGCONT` resumes a stopped child even if it is blocked or caught.
    Waiters can observe the stop and continuation independently of the
    child running its `SIGCONT` handler.
  - Signal 0 checks that the child exists.
- **Process groups.** `pid == 0`, `pid < -1` and `killpg` signal every child
  in the group. `pid == -1` signals every child.
- **The caller itself.** The same applies to `raise`. The calling thread
  receives the signal synchronously:
  - With `SIG_IGN`, the signal does nothing.
  - An installed handler runs at once. `SA_SIGINFO` handlers receive the
    signal information and an ARM64 `ucontext_t` snapshot, including the
    mask and stack pointer from before handler entry. For these cooperative
    signals, editing the snapshot does not redirect execution on return.
    `SA_RESETHAND` resets the handler before entry.
  - The default action ends the process with that signal and a backtrace.
- **Other host processes.** Signal 0 checks that the process exists. Any other
  signal fails with EPERM.

With `SIGCHLD` explicitly ignored or `SA_NOCLDWAIT` set, waits discard
exited children and report `ECHILD` once no matching child remains.
Automatic `SIGCHLD` handler delivery remains open. Stops are cooperative.
CPU-only loops, blocking host operations and other threads may keep running
until they reach a provider call. A temporary fork worker cannot park
independently of its parent.

## Pipes and descriptors

- **`pipe`.** Alchemy requests a 64 KiB anonymous pipe from the host.
  The effective capacity depends on host limits. Pipe descriptors support
  the following operations.
  - `read`/`write`, `dup`/`dup2`/`F_DUPFD`/`F_DUPFD_CLOEXEC`, `close`.
  - `fcntl` `FD_CLOEXEC`, `F_GETFL`, and `F_SETFL` with `O_NONBLOCK`.
  - `ioctl(FIONREAD)` and `fstat` (`S_IFIFO`).
  - `poll`, `select` and `kevent` (`EVFILT_READ`/`EVFILT_WRITE`). A read end
    is readable when data is buffered, and reports POLLHUP (and `read`
    returns 0) once every write end is closed.
- **Read waits.** A blocking read polls the pipe without holding the
  descriptor's lock. A `close()` from another thread is therefore never
  blocked by a reader.
- **Nonblocking writes.** Darwin's `PIPE_BUF` is 512 bytes. For a request
  up to this limit, `write` and `writev` transfer the whole request or
  return `EAGAIN` when there is too little space. A larger write can
  transfer only the available prefix. `poll`, `select` and `EVFILT_WRITE`
  use the 512-byte threshold for write readiness. The event's data field
  reports a snapshot of writable space. A closed read end gives the writer
  `EPIPE`. Alchemy does not deliver guest `SIGPIPE` for pipe writes.
  - Linux uses `/proc/self/fd` to obtain a separate nonblocking handle
    for each attempt. When the kernel pipe has multiple pages, Alchemy
    reserves one page in its estimate because the kernel cannot reuse
    a partly drained page at the head of the pipe.
  - Windows queries the pipe's [remaining write quota](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-fscc/de9abdc7-b974-4ec3-a4dc-42853777f412)
    and temporarily sets [`PIPE_NOWAIT`](https://learn.microsoft.com/en-us/windows/win32/api/namedpipeapi/nf-namedpipeapi-setnamedpipehandlestate).
    Alchemy serializes these attempts across inherited
    handles. Contending nonblocking writers can receive `EAGAIN`.
    Other host writers do not participate in this coordination.
- **Other descriptors.**
  - `socketpair` stays the existing TCP loopback pair; its descriptors are
    inherited as sockets.
  - `/dev/null` and `/dev/zero` use a host null handle. The guest device name
    determines whether reads return EOF or fill the caller's buffer with zeros.
  - Children inherit the parent's host standard handles. Guest files redirected
    onto descriptors 0 through 2 keep their access mode, append flag and shared
    position, including when a standard output descriptor is open for reading.
  - Duplicated regular file descriptors share changes to `O_APPEND` and
    `O_NONBLOCK`, including across process fork, spawn and shell redirection.
    Separate opens keep independent flags. `FD_CLOEXEC` belongs to each
    descriptor. Each pipe end shares `O_NONBLOCK` with its aliases.
    Sockets and PTY endpoints still pass an initial status across processes.
  - Regular writes in append mode request end-of-file placement for each
    host write. A large guest write can span multiple host writes. Darwin
    `pwrite` and `pwritev` use the supplied offset even with `O_APPEND`.
    Position restoration is serialized for aliases in one guest process.
  - `fileport_makefd` returns a new descriptor with `FD_CLOEXEC`. Local
    imports of a file or pipe share its mutable status even after the
    original descriptor closes. Sending a Mach fileport to another process
    snapshots those flags at transfer time. Repeated imports in the receiver
    share a local copy. Socket fileports have separate status handling.
- **Descriptors of the top-level process.** `alchemy(-fx) --fd N=MODE:TARGET`
  starts the guest with descriptor N (3 to 4095) open on a host object, like a
  shell's `N<`, `N>`, `N>>` and `N<>` redirections. MODE is `r`, `w` (a file
  is created or truncated), `a` (append) or `rw`. TARGET is a host path (a
  file, a named pipe such as `\\.\pipe\name`, a device) or `handle:VALUE`, a
  handle the launcher inherited. They are described and installed as a
  child's launch descriptors are, and children inherit them through their
  descriptor tables. Chrome's `--remote-debugging-pipe` (DevTools on fds 3 and
  4) uses this; see `scripts/chrome/run_windowed.ps1`.
- **Close-on-exec.** It is tracked per descriptor (`O_CLOEXEC`, `FD_CLOEXEC`,
  `F_DUPFD_CLOEXEC`, `ioctl(FIOCLEX)`). Exec and spawn pass every descriptor
  without it. There is no `pipe2` or `dup3` because Darwin has neither.
- **File limits.** On LP64, `sysconf(_SC_OPEN_MAX)` and
  `sysconf(_SC_STREAM_MAX)` report the soft limit, including `RLIM_INFINITY`.
  `getdtablesize()` and descriptor allocation cap it at 4096. A
  child can reset its own soft limit between fork and exec without changing
  the parent's limit. Other resources remain subject to the engine's limits.

## posix_spawn

`posix_spawn` and `posix_spawnp` take file actions and attributes.

- **File actions.** These run in order on a copy of the caller's descriptor
  table:
  - `addclose`, `adddup2` (`fd == newfd` clears close-on-exec), and `addopen`.
  - `addinherit_np`, `addchdir_np` and `addfchdir_np`.
- **Flags.**
  - `POSIX_SPAWN_SETPGROUP` (group 0 makes the child a group leader).
  - `POSIX_SPAWN_SETSID`.
  - `POSIX_SPAWN_SETSIGDEF` (removes the signals it names from the inherited
    `SIG_IGN` set).
  - `POSIX_SPAWN_SETSIGMASK`.
  - `POSIX_SPAWN_CLOEXEC_DEFAULT` (only descriptors named by `adddup2`,
    `addopen` or `addinherit_np` reach the child).
  - `POSIX_SPAWN_SETEXEC`.
  - `POSIX_SPAWN_RESETIDS` is accepted (there is one identity).
  - `POSIX_SPAWN_START_SUSPENDED` waits for the child's initial stop
    before returning. Both Mach-O children and built-in tools publish
    their job state before guest entry. The parent can observe the stop
    with `waitpid(WUNTRACED)` or `waitid(WSTOPPED)`, resume it immediately
    with `SIGCONT`, or terminate it while stopped. Combining this option
    with `POSIX_SPAWN_SETEXEC` returns `ENOTSUP`. The built-in `/bin/sleep`
    accepts a single nonnegative duration in seconds, including fractions.
- **Darwin extensions.** `setbinpref_np` accepts arm64 or any architecture.
  The QoS class is stored.
- **`posix_spawnp`** searches the caller's `PATH`.
- **Errors** are returned as error numbers. A missing program is ENOENT.

## exec

- **The family.** `execve`, `execv`, `execvp`, `execvP`, `execl`, `execle`
  and `execlp` are supported. The `execl` forms read their variadic arguments
  from the Apple ARM64 stack slots.
- **Exec in place.** Outside a fork child, exec replaces the process image:
  1. The new image starts as a child with this process's pid, parent pid,
     group and session in its launch specification. It inherits every
     descriptor that is not close-on-exec.
  2. Every other thread of the old image is suspended and never runs again.
  3. The old process waits for the new image and exits with its exit code
     unchanged.

  To its parent, which waits on the old Windows process, and to the new image,
  which reports the old pid from `getpid()`, the pid is unchanged. The
  differences:
  - The Windows process id of the new image differs: `tasklist` shows two
    processes.
  - Memory of the old image stays mapped until the new image ends.
- **Exec targets.** Exec resolves a guest path in the guest namespace:
  `/Volumes/<drive>/...`, the Alchemy root (`/Applications`, `/Library`),
  `/tmp`, and paths relative to the working directory.
  - **Mach-O files** (thin or universal) and `.app` bundles run as an Alchemy
    child.
  - **`#!` scripts** run their interpreter with the usual argument order
    (interpreter, optional argument, script path, arguments). Up to five
    nested interpreters are followed.
  - **Executable text without a shebang.** `execvp`, `execvP` and `execlp`
    can run a regular text file through Alchemy's `/bin/sh` when the file
    has explicit guest execute permission. The shell receives the selected
    path and arguments after `argv[0]`. An empty argument list works too.
    Direct `execv` and the spawn family return `ENOEXEC` for the same file.
    The built-in shell supports a subset of shell syntax.
  - **`/bin/sh`, `/bin/bash`, `/bin/zsh`, `/bin/dash` and `/usr/bin/sh`** are
    the built-in shell.
  - **`/usr/bin/env`** is resolved by the spawner itself: `-i`, `-u NAME` and
    `NAME=VALUE` are applied, and the utility is found on `PATH`. Without a
    utility, it prints the environment.
  - **Python aliases.** `/usr/bin/python3`, `/usr/bin/python`,
    `/usr/bin/python3.N` and the same names under `/usr/local/bin` and
    `/opt/homebrew/bin` run the guest Python. That is, in order:
    1. `ALCHEMY_GUEST_PYTHON` (a host path, from Alchemy's environment).
    2. The running program itself, when it is a `python3*` executable.
    3. The interpreter bundled with the running application
       (`<App>.app/Contents/Resources/<version>/python/bin/python3*`, which is
       Blender's bundled Python).

    Without one of these, the alias does not exist (ENOENT).
  - **Windows executables (`MZ`)** are never run from guest paths. Exec fails
    with ENOEXEC and a diagnostic. There is no mapping from guest paths to
    host programs.
  - Any other file fails with ENOEXEC.
- **Execute bit.** `access(path, X_OK)` and exec honor explicit guest modes
  for regular files on volumes that store guest metadata. With no saved mode,
  Alchemy recognizes Mach-O files, `#!` scripts, bundles, built-in programs and
  the configured Python alias. A PATH search skips a denied candidate and
  reports `EACCES` if no later entry succeeds. It also skips ELF and Windows
  executables exposed by the host in `/usr/bin`, `/bin`, `/usr/sbin` and
  `/sbin`. An explicit path to such a binary still fails with `ENOEXEC`.
  An explicit path of 1,024
  bytes or more fails with `ENAMETOOLONG` before host path normalization.
- **Guest PATH.** A Windows-style `PATH` (drive letters, `;` or `\`) in a
  top-level guest's environment becomes `/usr/bin:/bin:/usr/sbin:/sbin`.
  `execvp`, `posix_spawnp`, Python's `shutil.which` and the shell then find
  `sh`, `env` and `python3`. Children receive their parent's guest
  environment unchanged.

## fork and vfork

With the host variable `ALCHEMY_FORK_MODE` unset, FX prepares process fork
for ARM64 executables that directly import `fork` or `forkpty` and link only
libSystem or no dylibs. Flat-namespace images and images with Objective-C or
Swift metadata or runtime imports use the worker. Selecting early lets
Alchemy give shared mappings a backing section and preserve the addresses
of environment strings before the program calls `fork`.

After a guest has started another thread, the default normally selects
the worker for fork and exec. A main-thread `fork` with a section-backed
mapping, a named semaphore or a timer helper needs a separate child.
So does a call from an ordinary pthread with registered `pthread_atfork`
handlers, which can read and write the original main thread's private data.
For eligible executables, Alchemy selects that route before prepare
handlers, then checks the thread roster again and parks any live peers.
The same checks apply after an earlier pthread has joined.
`vfork` and nested calls inside a temporary worker also use the worker.
The worker cannot service `forkpty` and returns `ENOTSUP` for it.

- Set `ALCHEMY_FORK_MODE=worker` to request the temporary worker.
- Set `ALCHEMY_FORK_MODE=auto` to use the same startup checks without
  requiring a direct import. This includes lookup through `dlsym`. In this
  mode a process candidate with previous threads gets `ENOTSUP`.
- Set `ALCHEMY_FORK_MODE=process` to try process fork beyond the automatic
  selection. The SDK exercises this mode on Windows and Linux x64. The
  reference engine cannot resume a child on the caller's stack and returns
  `ENOSYS` for this operation.

For the process route, automatic selection rechecks the guest after prepare
handlers. A thread created during preparation, dynamic loading or additional
framework providers after startup can make the snapshot unsupported.
It also checks for outstanding asynchronous I/O, unparked timers,
unsupported streams, directory cursors, traversal handles and live
dispatch objects. Both automatic and explicit process mode can transfer
open named semaphores. A refused capture or failed launch never replays
the child in a worker.

For `fork`, `pthread_atfork` prepare handlers run in reverse registration
order before Alchemy captures guest state. Parent and child handlers run in
registration order, each on its own side of the fork. The parent handlers
also run after a failed fork attempt. A handler can register another handler
for the next fork. The registry holds up to 1,024 entries. Calling `fork`
recursively from a handler returns `ENOTSUP`. `vfork` bypasses these handlers.

### Pseudo-terminal children

The SDK exposes `openpty`, `login_tty` and `forkpty` through `<util.h>`.
`login_tty` makes the guest a session leader when needed, attaches the
slave as its controlling terminal and redirects descriptors 0, 1 and 2.
It closes the source descriptor if it was above 2. A session can own one
terminal. While a slave is open, `/dev/tty` resolves to that session's
slave. A transport hangup observed on the slave releases ownership.
`tcgetsid` reports the controlling session. Other processes check the
leader's guest PID and start time so ownership survives `exec` and can be
discarded when the leader exits. `tcsetpgrp` checks session membership.

The receiving foreground process applies its own signal mask and
disposition to terminal events. Delivery between processes is cooperative
at slave I/O. A control character alone cannot interrupt an already
blocked host read, so delivery may wait for data or a hangup.

For `posix_spawn` and `exec`, each inherited PTY socket carries a duplicate
of its attributes section. This keeps the terminal number and window size
valid even if the parent closes both ends immediately after spawning.
The built-in shell retains that section when passing an endpoint on to
another program.

Interactive `forkpty` requires the process route and the same
FX capabilities as process `fork`. It opens both ends before calling the
fork handlers. The child restores the pair, runs its child handlers and
attaches the slave before returning 0 to guest code. The parent keeps the
master and receives a waitable child PID. Only `forkpty` snapshots add
the tagged terminal number and descriptor pair. Both endpoints must
refer to the same shared terminal. If a child handler replaces an endpoint
after acknowledgement, child setup fails before the caller resumes.

The synchronous worker returns `ENOTSUP` because it would block the
parent during a child's terminal read. An exhausted guest process limit
returns `EAGAIN` in either mode. A failed fork closes both ends and leaves
the caller's master descriptor output unchanged.

### Experimental process mode

The child starts a new FX instance, reloads the executable and its dependencies
at the original addresses, rebinds imports and skips constructors. It resumes at
the caller's return address with `x0 = 0`. The parent waits for acknowledgement
of restoration, then gets the child's PID. Neither process needs to wait for
the other to call `exec` or `_exit`. They can exchange data over pipes or shared
mappings, and the parent can collect status with `waitpid`.

* The child acknowledges restoration before running its `pthread_atfork`
  handlers, so a handler can wait for a parent notification. It runs those
  handlers before returning zero from `fork`. The child inherits registrations
  made during preparation for future forks. Handler addresses must belong to
  executable ranges in the restored images. Host-side lock ownership and
  anonymous executable trampolines are outside the process snapshot.
* The snapshot copies registers, the active stack, writable image data, tracked
  heap allocations, thread-local blocks and finalizers, registered pthread
  keys with their values and destructors, and supported private VM mappings.
  The child rebuilds loader-owned bindings and TLS descriptors.
* For each built-in provider whose dyld metadata was requested, the snapshot
  stores its canonical install name and the guest address of its header. The
  child reuses an identical mapping or rebuilds the read-only page at that
  address. A missing provider or conflicting mapping fails restoration.
  These synthetic headers identify exact registered exports and the metadata
  pages themselves. They report the virtual Mac's OS version as the minimum,
  SDK version zero and no UUID. They add no executable ranges or files to the
  loaded image list. A saved pointer to a header or its install name remains
  valid across a process fork.
* The mutable environment vector and strings occupy tracked guest heap
  blocks. A pointer returned by `getenv` before the fork stays valid in the
  child. The snapshot also preserves a caller-supplied `*_NSGetEnviron()`
  vector in the saved stack, heap or writable image data. Changing the
  number or size of entries no longer moves the child's pthread handle.
  The child also retains the addresses and contents of the argument count,
  argument vector and program name cells, including caller replacements
  pointing into restored guest memory.
* The child inherits descriptors including their `FD_CLOEXEC` flags, signal
  dispositions and mask, the inactive alternate stack and guest credentials.
  Pending signals start empty. Shared file and anonymous mappings use inherited
  sections, so writes remain visible across processes.
* Both process routes can inherit an untouched directory descriptor opened
  with `O_RDONLY` or `O_DIRECTORY`. The child keeps its status flags,
  `FD_CLOEXEC` and guest root interpretation. The parent checks the path
  against the device, file number and creation time recorded at open. The
  child verifies the same identity before acknowledging restoration. A
  missing or replaced directory, unavailable identity, live `DIR *`, or a
  cursor created by a directory read, seek or duplication prevents capture
  with `ENOTSUP`. These descriptors remain path-based after restoration.
* The child gets private copies of the standard `FILE` records and ordinary
  descriptor-backed streams from `fopen`, `fdopen` and `tmpfile`. Their guest
  addresses, access modes, pending output, EOF and error indicators, byte or
  wide orientation and one character of pushback survive the fork. Clearing
  an error, consuming pushback or closing a stream in the child leaves the
  parent's stream state intact. The descriptors share their file positions.
  Both process routes return `ENOTSUP` for live `popen`, memory or callback
  streams, unfinished stream creation, or a nonstandard stream whose
  descriptor is missing from the inherited table.
* This is an eager copy with a 64 MiB snapshot budget, up to 65,536 tracked
  allocations and 4,096 shared mappings. There is no copy-on-write. Host-side
  framework objects, GUI and GPU resources and arbitrary JIT state are outside
  the snapshot. Do not rely on this mode for Cocoa apps or general worker pools.
* Empty Objective-C autorelease pools keep their tokens in both processes.
  Each process can pop them independently. Pending releases, including those
  outside a pool, prevent a process fork.
  A guest callback such as a sort comparator also depends on a host call frame
  that the child cannot resume. These cases return `ENOTSUP`.
* A process child uses the parent's tagged-pointer encoding, so an inherited
  tagged number keeps its value. For a single-threaded libobjc executable
  with static classes, the child checks the class and selector layout,
  restores completed initialization and starts with fresh message caches
  and synchronization monitors. It does this before child atfork handlers.
  The parent and child build static ivar descriptors and class image names
  in the same order so saved reflection pointers stay valid. A link-only
  Foundation dependency keeps framework forwarding without requiring a
  live framework object. A single main image can also add methods to its
  static classes with `class_addMethod` using existing selectors and code in
  the image. Replay preserves `Method` and encoding pointers within a 64 KiB
  arena, with limits of 1,024 entries and 4,096 bytes per encoding. Pending
  future classes, runtime class additions, swizzling, new selectors, new tag
  registrations and live guest instances prevent this fork. Both automatic
  and explicit process forks also refuse live dispatch objects that require
  host state, including private queues, groups and semaphores.
* In explicit process mode, a single-threaded class send can fork inside
  the class's own `+initialize`. The slow message dispatcher keeps the
  pending send on the guest stack. The child restores the initializer's
  ownership, inline pthread entry and empty pool before child handlers run.
  Nested initializer frames, active observers, unfinished ancestors, Swift
  classes and callbacks through the C++ exception runtime remain outside
  this path. Alchemy refuses a fork that would need a host callback frame.
* The main guest thread or an ordinary pthread can fork with a stable thread
  list in explicit process mode and in the default cases above. FX pauses
  peers at translated code boundaries or unlocked waits in sleep,
  `pthread_join` and named semaphore calls. It pins suspended threads.
  Pointers to a peer's stack,
  thread-local storage, errno and pthread data continue to point to private
  bytes in the child. Only the caller survives as a pthread. New thread
  identities skip the parent's previous identities. Peers resume before the
  child launches. A parent descriptor may then close without invalidating
  the handle retained for the child.
  A calling worker becomes the child's main pthread with its original
  handle, stack bounds, errno address and thread-local values. Returning
  from its start routine still has `pthread_exit` semantics.
* The helper for `ITIMER_REAL`, `ITIMER_VIRTUAL` and `ITIMER_PROF` can pause
  between waits and signal deliveries. The parent keeps its timers and pending
  signals. The child inherits the caller's signal mask and dispositions
  and can arm a new timer. A signal handler in a host callback can still
  prevent the pause. Explicit `ALCHEMY_FORK_MODE=auto` rejects live timers.
* This path refuses borrowed stacks, live host-backed locks, active callbacks,
  socket and PTY descriptors, and unsupported library state. A blocked worker
  or changing thread list can give `EAGAIN`. The pause has a 250 ms budget
  for reaching translated code. The 64 MiB snapshot limit includes peer
  memory. The snapshot omits zero pages from peer stacks and reserves the
  original addresses in the child, up to 1 GiB of expanded stacks in total.
  Guest locks stored entirely in memory may still be owned by
  vanished threads. The child must take the usual care after fork.
* An alternate execution stack,
  unsupported VM aliases or protections and changed
  image layouts can make `fork` fail. If host memory blocks placement of
  an image, stack, private allocation or shared mapping, the parent can launch
  one fresh child before guest execution. Overlapping guest allocations and
  inconclusive memory queries fail restoration. Each launch has a 30-second readiness
  timeout. A failed restore returns an error to the parent without running the
  continuation in shared memory.

The two dedicated CTests set process mode themselves. With guest fixtures
enabled, run them from a Windows Release build using PowerShell.

```powershell
cmake --build build --config Release --target alchemy_process_model_tests
ctest --test-dir build -C Release -R "^alchemy_fork_.*_fx$" --output-on-failure
```

The Windows `alchemy_sdk_staged` test also builds
[`fork_environment.c`](../tests/sdk/fork_environment.c) and runs it in worker,
process and automatic modes at two load addresses. It checks cached environment pointers in
process mode, replacing and restoring a vector after a failed `execvp`,
passing an explicit environment to `execve`, and the parent's subsequent
`posix_spawn`. Both modes check buffered standard output, process limits
and descriptor cleanup after a failed `forkpty`. Process mode also checks
EOF, stream errors, byte and wide pushback, a reopened standard stream,
inherited semaphore handles after unlink and name reuse, and a two-way
PTY exchange with a guest-selected window size and raw mode.
The [static Objective-C guest](../tests/sdk/fork_objc.m) checks warm and
cold message sends in a child handler, class initialization, independent
monitors, added method identities, repeated forks across method cache
flushes and refusal after runtime class creation. The
[initializer guest](../tests/sdk/fork_initialize.m) forks during the first
message and checks the pending send's integer, floating-point and stack
arguments in both processes. It first initializes two subclasses in the child.
The [pthread guest](../tests/sdk/fork_threads.c) checks one running and one
suspended peer, private writes across two generations, creation of a fresh
thread, parent joins, independent alarms and the failure handlers for a
caller-provided stack.
The [pthread caller guest](../tests/sdk/fork_pthread.c) forks from a worker
while the original main thread joins it. The child forks again and returns
a nonzero pthread result. The [main exit guest](../tests/sdk/thread_main_exit.c)
checks that the exiting main pthread's cleanup handlers and key destructors
run before surviving workers finish joining and creating threads.
The [signal guest](../tests/sdk/fork_signals.c) uses pipes to verify that
the child actually caught the signal and that `select` returned `EINTR`.
It also checks ignored and blocked signals and stop and continue reports.

### Worker mode

1. **The temporary child.** `fork()` saves the caller's stack, from SP to the
   top of its stack region. It then starts a temporary guest thread, the child
   side, on a new engine worker. That thread has the caller's registers
   (x1-x30, q0-q31, SP) and `x0 = 0`, and continues at the return address.
   It shares the parent's memory and runs on the parent's stack, as with
   vfork; the parent thread waits.
2. **The child's private table.** The child works on a private copy of the
   descriptor table. Changes to descriptor ownership and `FD_CLOEXEC`
   affect only that copy. The open file descriptions still share positions
   and status flags. It also has its own copies of the signal dispositions,
   calling thread's signal mask and alternate stack, working directory, umask,
   resource limits, pthread-specific values and
   process group and session requests (`setpgid`, `setpgrp`, `setsid`).
   Reads and writes reach the shared open files, as after a real fork. This
   covers the error pipe of boost::process and Python.
3. **Exec.** `exec*` or `posix_spawn` in the child creates the real child
   process from that table. If exec fails, `execve` returns the error to the
   child, which continues: it typically writes errno to a pipe and calls
   `_exit`.
4. **The parent resumes.** When the child side has exec'd or called `_exit`,
   the parent's stack is restored from its saved copy, so the child's writes
   to the frames it shared with the parent never reach the parent. Every
   `malloc` block the child did not free is released. `fork()` then returns
   the real child's pid. If the child called `_exit` after a failed exec, or
   after it started a grandchild with a nested fork, `fork()` returns a pseudo
   pid. `waitpid` also reports an isolated child's exit or fatal signal
   under its pseudo pid when no exec occurred.

The worker inherits the active environment. Calling `_NSGetEnviron()` in
the child returns a private cell with its own vector and strings. Rust can
replace that vector before `execvp`, and a failed exec leaves it available
for restoration. `getenv`, `setenv` and `unsetenv` use the worker's active
vector. Direct writes through the global `environ` symbol or through raw
pointers saved before fork can still touch parent memory in worker mode.

The child starts with no pending signals. `getpid()` in the worker returns
the pseudo pid and `getppid()` returns the caller's pid. The child's
`raise()` and `kill(getpid(), sig)` deliver locally. A fatal default action
ends the worker. A worker cannot signal other processes. If it execs,
the new host process uses its own pid.

Signal handlers run with `sa_mask` added to the previous mask. The delivered
signal is blocked during the call unless `SA_NODEFER` is set. An explicit
entry in `sa_mask` still applies. Alchemy restores the original mask on
return and drains unblocked pending signals before resuming the guest.

An unblocked `pthread_kill` can interrupt `sleep`, `usleep` and `nanosleep`.
The recipient runs the handler on its own guest thread. `sleep` returns the
unslept seconds, rounded up. The other two calls report `EINTR`, and
`nanosleep` stores the remaining time when requested. A CPU-bound thread
still needs to reach a signal delivery point.

The worker owns its own POSIX record locks. It sees conflicts with the
parent's ranges through `F_GETLK` and `F_SETLK`. Closing a descriptor,
replacing one with `dup2` or exiting releases the worker's locks on the
affected files. A blocking request that would wait on the suspended parent
returns `EDEADLK`. Locks acquired by the worker do not transfer to the
replacement process on exec.

**Checks.** Every libSystem call on the child side passes a guard:
`ProcessContext::install_function` wraps every provider. Allowed calls:

- Descriptor, directory, umask, identity, signal-disposition, wait and exec
  operations, including a nested `fork`.
- `posix_spawn`.
- Memory and string helpers, `malloc`/`free`, read-only queries (`stat`,
  `access`, `getenv`, `sysconf`, `opendir`), clocks, sleeps and output
  (`write`, `printf`). A `free` or `realloc` of a block the parent
  allocated leaves that block to the parent: after a real fork it would
  free the child's copy, which the exec discards anyway. The renderer add-on
  installer's process launcher (its license settings tool) frees its
  argument strings between fork and exec.

**Short-lived children.** The FX engine can collect a child that calls
`_exit`, calls `exit` or returns from the guest entry point without exec.
This requires a single guest thread, accessible writable sections across
all loaded images, tracked allocations, and no active guest VM or file mappings. Alchemy
saves up to 16 MiB across 4096 ranges and restores them before the parent
continues. Child exit skips the parent's atexit handlers. The pre-exec call
guard still applies. Programs outside these bounds must exec, attempt an
exec or start a grandchild before exiting.

On failure, the parent's `fork()` returns -1 with errno ENOSYS, and stderr
says which call the child made:

```
alchemy: fork emulation: the child called _pthread_mutex_lock before exec; ... fork() fails with ENOSYS
```

**Worker limits**

- Child `pthread_atfork` handlers run under the same pre-exec call guard as
  the rest of the worker. They require a restorable private memory snapshot.
  If Alchemy cannot isolate their writes, `fork` returns `ENOTSUP` before
  running the child. Nested `fork` with registered handlers is unsupported
  inside a temporary worker. The parent waits for that worker, so a child
  handler must not wait for a parent handler in this mode.
- `os.fork()` without exec, fork-based worker pools and anything else that
  needs a second address space fail as described above. Python's
  `multiprocessing` on macOS uses spawn (fork + exec through
  `_posixsubprocess`), which is supported.
- For larger or multithreaded fork-exec programs the worker restores the
  caller's stack and initialized thread-local blocks. Changes to globals or
  heap blocks can still reach the parent. For Go's ARM64 `asmcgocall` ABI
  the runtime also recognizes the suspended goroutine stack from its saved
  registers and stack bounds. The [Go driver check](ALCHEMY_TOOL_COMPARISON.md#check-real-mac-programs-without-collecting-timings)
  covers this path with Go 1.27.3. Other split-stack layouts are unverified.
- Another parent thread that writes into the forking thread's stack while the
  child runs has those writes overwritten by the restore.
- The worker preserves the caller's `pthread_self()`, starts with a copy of
  its errno and pthread key values and uses a private `TPIDRRO_EL0` array.
  A pthread value that points into the shared heap still refers to the same
  allocation until exec.
- `setsid()` on the child side returns a placeholder (the pseudo pid). The
  real session id exists only after exec.

### What the renderer add-on, Blender and Python do between fork and exec

- **The add-on's native library** starts its render server through
  `boost::process`. It imports `fork`, `execve`, `pipe`, `waitpid`, `kill`,
  `_exit`, `fcntl`, `open` and `environ`.
- **The add-on's render server** imports `fork`, `execv`, `waitpid`, `kill`,
  `_exit`, `pipe`, `popen`, `pclose` and `socketpair`. `popen` runs exactly
  two commands:
  - `ps ax -o pid,command 2> /dev/null`.
  - `getconf ARG_MAX 2> /dev/null`.

  Both are shell built-ins: `ps` prints only its header (no process is
  visible to a guest), so the reader sees an empty process list; `getconf
  ARG_MAX` prints Darwin's 1048576.
- **The renderer's core library** imports `posix_spawn`, `fork` and `execve`.
- **Python 3.11 `subprocess`.** It uses `_posixsubprocess.fork_exec`:
  - `fork`.
  - In the child: `sigaction` resets, `umask`, `chdir`, `setsid`/`setpgid`,
    `dup2` and `fcntl` on the standard descriptors, and `close` up to
    `sysconf(_SC_OPEN_MAX)`. `/dev/fd` does not exist, so `opendir` fails and
    Python closes by number.
  - `execve` over each `PATH` candidate.
  - On failure, the error is written to the error pipe and the child calls
    `_exit(255)`.

  All of this is supported. A `preexec_fn` runs Python code in the child,
  which is unsupported and fails the fork.
- **The add-on's Python.** `subprocess` runs a bundled tool (a Mach-O) and, on
  x86_64 macOS only, `sys.executable -m pip`. Its Windows-only branches call
  `os.system` with `robocopy` and `clip.exe`; these never run on macOS.
- **Installer scripts.** The installer payload carries four `#!/bin/bash`
  scripts, for the License Server and Unified Login services:
  `registerLicenseServerAsService`, `unregisterLicenseServerAsService`,
  `registerService` and `unregisterService`. They register launchd agents
  with `launchctl`, `sudo`, `chown` and `cp`. They are unsupported: `sudo`
  does not exist (the built-in shell reports `command not found`), the scripts
  that use `if` fail with status 2, and `launchctl load` as root acts on the
  system domain, which Alchemy does not run (exit 45 with a message; the
  user's own domain is the session launchd, `src/alchemy/darwin/launchd/`).
- **The installer** (running as root, `ALCHEMY_SUPERUSER=1`) changes
  credentials and the environment between fork and exec, asks the shell for
  `command -v`, `ps` and `getconf ARG_MAX`, and calls
  `/usr/libexec/ApplicationFirewall/socketfilterfw --add` for the render
  server. The fork child's `setenv`/`unsetenv` and `setuid`/`setgid` family
  change only the child's own state, which `exec` passes on.
  `socketfilterfw` is a tool child: no application firewall exists under
  Alchemy, so `--add`, `--remove`, `--blockapp` and `--unblockapp` succeed
  without effect, `--getglobalstate` reports a disabled firewall, and other
  options fail with status 1.

## The shell decision

macOS has no shell binary Alchemy may run, and no Windows shell is ever used.
`/bin/sh`, `system()` and `popen()` use a project-authored POSIX shell subset.
It runs as a tool child: an Alchemy process with `--alchemy-child-spec`,
where the specification names the tool `sh` and no guest code is loaded. It
gives `system()` and `popen()` a real pid and the usual status.

**Supported:**

- Simple commands with `NAME=VALUE` prefixes.
- Single and double quotes, and backslash escapes.
- `$NAME`, `${NAME}`, `${NAME:-word}`, `${NAME-word}`, `$?`, `$$`, `$#`,
  `$@`, `"$@"`, `$*` and `$0`-`$9`, with field splitting of unquoted
  expansions. The shell sets `$PPID` to its guest parent pid.
- `~` (HOME).
- Redirections `<`, `>`, `>|`, `>>`, `<>`, `N>&M`, `N<&M` and `N>&-`.
  `/dev/null` is supported.
- Pipelines with `|` and `!`. Each stage has its own variables and working
  directory.
- Lists with `;`, newlines, `&&` and `||`. Nested `{ list; }` groups share
  the current shell's variables. Redirections on a group end with the group.
- Comments.
- The built-ins `:`, `true`, `false`, `exit`, `echo` (with `-n`), `cd`, `pwd`,
  `export`, `unset` and `exec`, plus `command -v NAME`, `getconf ARG_MAX`
  (1048576) and `ps` (the header only: no process is visible).
- A guest can also spawn `/bin/echo` directly. Its arguments stay literal.
- The guest `/bin/ls` uses the same directory entries as `readdir`,
  including virtual system entries. It sorts names by byte value and
  prints one per line. It accepts `-1`, `-a`, `-A`, `-d`, `-P`, `-p`,
  `-r`, grouped options and `--`. Unsupported options produce an error.
- The guest tools `/usr/bin/uname`, `/usr/bin/sw_vers` and
  `/usr/sbin/sysctl` describe the emulated Darwin system. The read-only
  `sysctl` subset accepts `-n` and `-q` and reports unknown names as
  failures. `/usr/bin/vm_stat` supplies a single page-count snapshot with
  zeroes for unavailable inactive and wired counts.
- `test` and `[ ... ]` accept strings, `-n`, `-z`, string equality and inequality,
  signed integer comparisons and negation. A false condition returns 1.
  Malformed and unsupported expressions, including file tests, return 2.
- `read` consumes one logical line and splits fields using `IFS`. The last
  variable receives the remaining fields. Use `-r` to preserve backslashes.
  A partial line at EOF sets the variables and returns 1.
- The shell's `kill` accepts signal names and numbers, including a zero
  signal to check for a live target. It can target only the shell itself
  and its verified guest parent. A parent running guest code receives
  pending signals when it waits for children, including during `pclose`.
  This delivery is cooperative. Repeated signals of the same kind coalesce.
  The shell never sends a host signal.
- Options `-c`, `-e`, `-i`, and script files. `-u`, `-x`, `-f` and `-h` are
  accepted and have no effect.
- On a pseudo-terminal slave, or with `-i`, the shell reads one command at
  a time, keeping variables, status and working directory between prompts.
  A script or `-c` still takes precedence. The shell temporarily turns off
  kernel echo, canonical input and signal processing while editing a line,
  then restores the previous settings before running the command.
- The virtual `/usr/sbin/lsof` and `/usr/bin/lsof` handle working-directory
  queries such as `lsof -a -p PID -d cwd -Fn` for live Alchemy processes.
  VS Code uses `lsof -OPln -p PID | grep cwd`. The built-in `grep`
  filters standard input by a literal string, with optional `-F`.
  They cannot enumerate host processes or other open files.

**Unsupported, with an explicit `sh: ...` message and exit status 2:**

- `if`, `case`, loops and functions.
- Subshells.
- `$(...)`, backquotes and arithmetic.
- Pathname expansion (unquoted `*` and `?`).
- Here-documents.
- Background jobs.
- `$!`.
- The built-ins `set`, `shift`, `eval`, `.`, `trap`, `wait`, `printf` and `local`.

A command that is not found reports status 127. A command that cannot run
reports 126.

## Fixed anonymous mappings on FX

The [Go runtime on Darwin](https://go.dev/src/runtime/mem_darwin.go)
reserves inaccessible pages, then uses `mmap(MAP_PRIVATE | MAP_ANON | MAP_FIXED)`
to make a range writable at the same address. During replacement FX drops
the old guest mappings and their translations while retaining the private
host reservation. Releasing it first would allow another host allocation
to take the address. The replacement gets zero-filled pages and the requested
permissions. A final `munmap` releases the reservation when no guest mappings
remain in it.

[The FX range test](../tests/alchemy_fx_vm_ranges.cpp) checks the identity of
the reservation across replacement of the last mapped portion. The
[Mac guest fixture](../tests/fixtures/macos/fx_vm_reserve.c) exercises a
128 KiB replacement and a single `munmap` across a file view and anonymous
pages. Fixed replacement of images and guest heap allocations remains refused.

## Shared memory between Alchemy processes

Two Alchemy processes can share pages. Only alchemy-fx supports this: the
reference engine keeps private copies and reports that explicitly.

### Mappings

- File-backed `mmap` requires a readable descriptor, even for
  `MAP_PRIVATE` or `PROT_NONE`. A write-only descriptor returns `EACCES`.
  A read-only descriptor permits writable private copies. Alchemy checks
  the descriptor and reads the file before replacing a private mapping.
- **`mmap(MAP_SHARED)` of a file.** `DarwinServices::map_shared_file`
  uses a file section on Windows and a reopened or duplicated file descriptor
  on Linux.
  - The descriptor's access mode determines whether the mapping can be
    made writable.
  - The engine views that mapping at a guest address it picks
    (`engine_map_section` → `FxEngine::map_section` →
    `fx::map_section_guest_memory`). FX reserves the target address before
    mapping the file with `MapViewOfFile3` on Windows or `mmap` on Linux.
  - Every process that maps the same host file sees the same pages, and
    stores reach the file.
  - The file view ends at EOF. FX fills the remaining whole 4 KiB host
    pages in the last 16 KiB Darwin page with a separate zeroed section.
    Stores into this padding do not grow the file. The extra pages belong
    to one view. Independent mappings and process-fork restoration create
    fresh padding, so stores there need not be visible through other views.
  - Pages wholly past the end of the file stay inaccessible placeholder
    space. They correspond to the SIGBUS pages on Darwin.
  - The mapping outlives its descriptor.
  - `MAP_SHARED | MAP_FIXED` can replace one existing file view at its
    exact base with the same page-rounded size. Both files must cover
    the full extent. FX requires a single uniformly protected view and
    keeps the address reserved while switching sections. If the host
    rejects the new view, FX restores the prior file offset and protection.
    A host failure during recovery stops the guest.
  - `munmap` of the whole mapping releases it. `mprotect` works on it.
    `PROT_WRITE` needs a descriptor that was open for writing (EACCES
    otherwise), and `PROT_EXEC` is refused.
  - `msync` flushes the view (`FlushViewOfFile`).
  - An engine without section views (not alchemy-fx) serves a read-only
    request (`PROT_READ`, e.g. Qt's `QFile::map`) as a private copy of the
    file range: later writes to the file by others are not reflected. A
    writable request fails there with EINVAL and a diagnostic.
- **`shm_open`/`shm_unlink`.** A POSIX shared memory object is a host file
  in a per-root namespace: `<root>/.alchemy/shm/` with an Alchemy root, or
  `%TEMP%\alchemy-shm\` without one.
  - The name is escaped: everything except lower-case letters, digits and
    `.-_` becomes `%xx`, because Darwin names are case-sensitive.
  - The object is opened close-on-exec. `O_CREAT`, `O_EXCL`, `O_TRUNC` and
    `O_RDONLY`/`O_RDWR` are supported. Names are limited to PSHMNAMLEN (31)
    characters.
  - A file, not a pagefile section, so that `ftruncate` after `shm_open`
    (the usual order) can size it. `fstat`, `ftruncate` and `mmap` then
    behave as for any file.
- **`ftruncate`** moves the end of the file without moving the file position.
  - Growing a mapped file works.
  - Shrinking a mapped file is refused by Windows. It fails with EBUSY and
    prints a diagnostic. Darwin would allow it.
- **`unlink` of a mapped file** removes the name with POSIX semantics. The
  pages stay mapped, and the name can be created again at once.
- **`MAP_SHARED | MAP_ANON`** uses a shared section in FX process mode.
  The worker shares the parent's address space directly. Exec starts
  a fresh address space in either mode.
- **System V shared memory** uses a per-root session pool of 16 MiB, up to
  32 segments of at most 4 MiB each and eight attachments per process.
  Detaching the last view preserves an unremoved segment for later lookup.
  `IPC_RMID` retires the ID and key immediately. Existing views remain
  usable through process fork until their last detach. A child inherits
  one logical attachment even when a partial unmap split the parent's view.
  Use FX process mode for `shmat` and `shmdt` in a fork child. A worker
  shares the parent's address space and cannot change its own attachments.
  Mach remapping can copy the bytes. A zero-copy Mach alias or export
  could outlive the attachment, so Alchemy refuses those operations.
  The pool is released with the last participating host process.
- **Not supported**:
  - Fixed shared replacements that span several views, cut a view,
    include EOF padding, or target a hole, anonymous memory, a SysV
    attachment, an image, the heap or a stack. They return `EINVAL`.
  - Mapping a range wholly past the end of a file.

`ProcessContext::shared_location(address)` names shared memory independently
of the process. The name is the host file's volume serial and file index,
plus the byte offset in the file.

### Synchronization on shared memory

- **Plain atomics.** Spin locks and atomic counters work unchanged: the guest
  atomics are host atomics on the same physical pages. This is how
  Boost.Interprocess builds its mutexes on macOS.
- **Waits** (`alchemy/shared_wait.hpp`, `src/alchemy/darwin/libsystem/process/shared_wait.cpp`).
  These are waits that must be woken from another process:
  - The keys are shared locations. The table is session-wide: a named file
    mapping of 4096 slots and a named mutex (`Local\alchemy.shared-waits.v1.*`),
    plus a named semaphore per slot.
  - A waiter registers in its key's slot and waits on the semaphore. A waker
    releases one permit, or one per registered waiter.
  - Waiters also re-check their condition every 5 ms, so a lost wake is
    impossible. A wake can only be early.
- **`__ulock_wait`/`__ulock_wake`** (`UL_COMPARE_AND_WAIT` and
  `UL_COMPARE_AND_WAIT64`) on shared memory use these waits. Private memory
  keeps the process-local waits.
- **`PTHREAD_PROCESS_SHARED` mutexes and condition variables.** These are
  objects initialized with a process-shared attribute inside a shared mapping.
  Their whole state lives in the guest object:
  - Mutex: `'ALPS'`, type, state, owner, depth. The state is 0 (free),
    1 (locked) or 2 (locked with waiters); the owner is the host thread id.
  - Condition variable: `'ALPC'` and a sequence word.
  - Any process that maps the object can use it without having initialized
    it. Normal, error-checking and recursive mutexes, `trylock`, timed
    condition waits, and pairing a shared condition variable with either
    kind of mutex are supported. Process-shared objects in private memory
    use the process-local implementation.
- **System V queues and semaphore sets** share a host session and use guest
  user and group IDs for permissions. Queues support typed and nonblocking
  receives, truncation, removal while waiting, and status and limit updates.
  The session allows 40 queues, 40 messages and 16 KiB of payload in
  eight-byte segments. A queue starts with a 2,048-byte limit. A negative
  type selects the first eligible message in Darwin queue order. Semaphore
  sets allow 128 sets, 64 cells per set and 32 operations per atomic request.
  Waits poll in short slices. Normal provider teardown applies `SEM_UNDO`.
  Forced host termination cannot run that cleanup. Neither table persists
  after its last provider closes.
- **Named POSIX semaphores** share counts among Alchemy processes in the
  same host session. Unlinking removes the name. Existing handles still
  refer to the old semaphore when another one takes its name. During process
  fork the child restores each guest cell and attaches to the same shared
  slot and generation before it runs child handlers. Temporary references
  keep unlinked slots alive through the child's acknowledgement, even if a
  resumed worker closes the last parent handle. The permit count stays shared.
  Each process closes its own handles.
  The table holds 1,024 semaphores, with at most 32,767 permits each.
  Semaphore names are byte strings of up to 30 bytes plus the terminator.
  Linked names survive the last close while an Alchemy process keeps the
  table open. The table disappears when the last provider exits. Alchemy
  does not implement Darwin ownership or permission checks for these names.
- **Unfair locks** support locking, try-locking, unlocking and ownership
  assertions within one process. Use process-shared pthread mutexes when
  the owner and waiter can be in different processes.

## Mach ports between processes

Mach IPC works across the Alchemy process tree on alchemy-fx
(`src/alchemy/darwin/libsystem/mach/`: `transport.cpp`, `mach_remote.cpp`,
`mach_exports.cpp`). Each process keeps its own port name space
(`mach_ipc.cpp`); rights and messages travel between processes as frames.

### Transport

- **Endpoints.** A process that exports a right runs one endpoint, a named
  pipe `\\.\pipe\alchemy-mach-<pid>`, named by the guest pid
  (`process_tree`; the Windows pid unless the image was exec'd in place).
  Host handles go to the process's `host_pid`. It starts lazily: on the first right that leaves the process, the
  first bootstrap check-in, or before any child is created
  (`ProcessContext::spawn_starting`, from every spawn path).
- **Connections.** A peer connects once and keeps the connection.
  - One-way frames are written in order by a writer thread: messages,
    reference releases, send-once-destroyed and dead-port notices.
  - Requests wait for their response on the same pipe: reference grants,
    bootstrap, special ports.
  - All pipe I/O is overlapped, so a pending read never blocks a write.
- **Peer death.** `process_tree::watch_exit` with the peer's pid and
  generation (pidversion) reports a peer's death once; a reused pid is
  another process. A pid not yet in the tree falls back to a wait on its
  process handle.
- **Threads.** Frame handlers run on transport threads, never on guest
  threads, and never call guest code. Kernel objects that need guest calls
  (memory entries, fileports) are materialized when the message is received.
- **Handles in flight.** A section or file handle travels already
  duplicated into the recipient. A message forwarded on (its port's receive
  right moved) moves the handle to the next process; a message destroyed
  undelivered closes it.

### Ports, rights and references

- **Keys.** A port gets a key, (origin pid, port id), when a right to it
  first leaves the process. Frames name ports by key.
- **Proxies.** A send or send-once right to another process's port is a
  proxy in the receiving process. Its local rights are counted as usual. The
  units the proxy holds at the port's host are counted by the host
  (`holders`, `once_holders`).
- **Grants.** Before a right to a proxy travels to a third process, the host
  is asked to count a unit for the recipient (a request). A unit therefore
  always exists before the right arrives. When a proxy's last local right
  goes away, its units return to the host (a release frame).
- **Receive rights.** A receive right that leaves the process moves its
  port. The recipient hosts a port under the same key. The old host becomes
  a forwarding proxy that holds one send unit there, and its queued messages
  follow, in order. A receive right that comes back turns the forwarder into
  the real port again.
- **Messages.** `mach_msg` to a proxy sends a frame. The frame carries the
  message image, the sender's audit token (the receiver's trailer reports
  it: `audit_token_to_pid` is the sender's pid, `audit_token_to_pidversion`
  its generation) and the rights.
  - Out-of-line memory below 64 KiB travels in the frame. Larger regions
    travel in a new host section (`xmem`), copied into new memory on
    receive.
  - Port and out-of-line-port descriptors travel as rights.
  - Task ports travel as "the task of pid N": `pid_for_task` answers N.
  - Queue limits do not apply to remote senders.

### Notifications

- **No-senders** waits for local senders and for every remote holder.
- **Send-once.** A send-once right destroyed in another process makes its
  host send the send-once notification.
- **Dead ports.** A port that dies (its receive right destroyed) is
  announced to every holder. Their names become dead names, with dead-name
  notifications.
- **Dead processes.** When a process dies, its proxies' ports die for
  everyone else, and the units it held are dropped. Lost send-once units
  produce send-once notifications.

### Bootstrap and special ports

- **Broker.** The root Alchemy process of the tree hosts the bootstrap
  registry. `ALCHEMY_MACH_BROKER=<pid>` is set by the root and inherited
  through the host environment.
  - `bootstrap_check_in`, `bootstrap_look_up` and `bootstrap_register` work
    across the tree.
  - Entries of a process that dies are removed.
  - `bootstrap_parent` answers BOOTSTRAP_NOT_PRIVILEGED.
- **launchd jobs.** Jobs (`launchctl`, `SMJobSubmit`) belong to the session
  launchd, one per user and Alchemy root, which outlives a process tree
  (`src/alchemy/darwin/launchd/README.md`). Each job is the root of its own
  tree.
- **Special ports.**
  - `posix_spawnattr_setspecialport_np` ports are exported to the child when
    `posix_spawn` has created it (`ProcessContext::spawn_started`).
  - The child fetches them from its parent on its first
    `task_get_special_port` for that slot.
  - The `bootstrap_port` variable always names the tree's broker.

### File descriptors and memory between processes

- **Fileports.** `fileport_makeport` and `fileport_makefd` wrap a guest
  descriptor (DarwinServices: `ProcessContext::export_descriptor` and
  `import_descriptor`). A fileport sent to another process carries the file's
  host handle, duplicated into the recipient (`DuplicateHandle`).
  - Files, pipes, `/dev/null`, directories and `/dev/urandom` can travel.
  - Sockets cannot be wrapped in a fileport.
- **Memory entries.** Entries name fx shared guest memory (an anchor made
  with `vm_allocate`, or the task's own shared pages); entries over private
  memory are refused (KERN_NOT_SUPPORTED). They cross processes through
  host sections (`include/alchemy/cross_process_memory.hpp`, `xmem`):
  - The sender finds the section behind the entry (`section_of`) and
    exports the range to the recipient (`export_section`), read-only unless
    the entry is writable.
  - The recipient maps the section as the new entry's anchor
    (`map_section`, Mach-owned pages), so `mach_vm_map`, `vm_deallocate`,
    `vm_protect` and `vm_remap` work as for local entries, and both
    processes share the pages.
  - Cross-process memory is never executable.
  - Engines without section views copy entries when they cross processes.

### Task and thread policy, task_info

- **Task policy.** `task_policy_set` and `task_policy_get` store and read
  back TASK_CATEGORY_POLICY 1 (roles foreground, background, throttle,
  non-UI, default and DarwinBG; the control and graphics-server roles are
  refused), TASK_SUPPRESSION_POLICY 3, TASK_BASE_QOS_POLICY 8 and
  TASK_OVERRIDE_QOS_POLICY 9 (latency and throughput tiers). Other flavors
  fail with KERN_INVALID_ARGUMENT.
  - `get_default` TRUE on input returns the defaults (TASK_UNSPECIFIED,
    zeros); on output it says whether the default is in effect.
- **Thread policy.** `thread_policy_set` and `thread_policy_get` store per
  thread: STANDARD 0 (resets), EXTENDED 1, TIME_CONSTRAINT 2, PRECEDENCE 3,
  BACKGROUND 5, LATENCY_QOS 7 and THROUGHPUT_QOS 8. AFFINITY 4 is not
  supported, as on arm64 macOS.
- **Scheduling.** The values are hints. They are stored and readable, but
  Alchemy does not change host priorities or scheduling for them.
- **task_info.** MACH_TASK_BASIC_INFO 20, TASK_BASIC_INFO_64 5,
  TASK_THREAD_TIMES_INFO 3, TASK_VM_INFO 22 and TASK_POWER_INFO 21. CPU
  times and memory are the host process's; wakeup counters are 0.
- **Other processes.** Through another process's task port (received in a
  message), `task_policy_*` and `task_info` are answered by that process
  over the Mach transport. Its policies are its own, and its `task_info`
  reports its own figures.

### Tests

- `alchemy_fx_mach_cross` runs `fx_mach_cross` under alchemy-fx: a parent
  and its `posix_spawn`'d copy exchange:
  - a bootstrap rendezvous with a send-once reply and audit pids;
  - a special port from the spawn attributes;
  - a send right, and a receive right whose port has a queued message;
  - a fileport for a pipe;
  - a memory entry both processes map and write;
  - 128 KiB of out-of-line memory (through a section), and an audit token
    with the sender's pid version;
  - the child's task port, through which the parent sets and reads the
    child's task category and reads its `task_info`.
- When the child exits, the parent receives a dead-name and a no-senders
  notification.

## Tests

The [POSIX SDK guest](../tests/sdk/posix.c) spawns a child with a duplicate
nonblocking pipe writer. It checks full and partial writes, `writev`
atomicity with 511 bytes free, `FIONREAD`, `poll`, `EVFILT_WRITE`,
byte order after refilling the pipe, and `EPIPE` after closing the reader.

The `proc_model` guest fixture (`tests/fixtures/macos/proc_model.c`, linked
against the link-only `proc_link_system.dylib`) is both parent and child.
`alchemy_process_model_tests` runs each case in its own Alchemy process. The
cases run at the default load base and at `--load-base 0x120000000`, inside a
job object that must be empty once the top-level process has exited:

| Case | Checks |
| --- | --- |
| `pipe` | Round trip, poll, `O_NONBLOCK` EAGAIN, dup, EOF and POLLHUP after the last writer closes, double close |
| `spawn` | `posix_spawn` with `adddup2`/`addclose` capturing child stdout (argv with spaces), argv[0], `posix_spawnp("sh")`, ENOENT, `addopen` with a relative path |
| `boost` | The boost::process sequence: pipe, FD_CLOEXEC, fork, execve, error through the pipe, `_exit(1)`, plus the parent-frame write staying private |
| `forkdup` | `vfork`, `dup2` onto stdout, `close`, `execv`. The parent's own table is unchanged |
| `wait` | Normal and signaled exits, stop and continue with `waitpid` and `waitid`, `WNOWAIT`, `WNOHANG`, `SA_NOCLDWAIT` and explicit `SIGCHLD` ignore |
| `popen` | `popen` "r" with `fgets`, `pclose` statuses, `popen` "w", `system(NULL)`, `system` status, 127, an unsupported-syntax status of 2 |
| `cloexec` | `O_CLOEXEC`, `FD_CLOEXEC` and dup: exactly the right descriptors are inherited; `POSIX_SPAWN_CLOEXEC_DEFAULT` with `addinherit_np` |
| `kill` | `kill(pid, 0)`, SIGTERM and SIGKILL to a process group, then `waitpid` |
| `violation` | A forbidden worker call makes `fork()` fail with ENOSYS |
| `childexit` | FX collects a worker's bare `_exit` and restores the parent's global data |
| `forkprocess` | A separate child resumes after `fork`, exchanges pipe data with the parent and keeps stack, globals and heap private |
| `forkjoined`, `forkjoinedauto`, `forkjoinedprocess` | After joining a pthread, the default keeps the worker, explicit auto refuses, and explicit process checks live threads |
| `forkpty` | A direct `forkpty` import alone selects a separate child with a controlling terminal |
| `forktls` | First and inherited thread-local access, cached TLV pointers, independent record locks, close and `dup2` cleanup |
| `forkmap` | Private mappings diverge while shared file and anonymous writes remain visible |
| `forklimit` | A snapshot over the size limit fails without creating a worker |
| `shell` | Quoting, expansion, defaults, `&&`/`||`, a pipeline into a guest child, environment prefixes |
| `interactive` | Shell and lsof metadata, a live prompt on a PTY, single echo, editing and interruption, persistent state, working directory and exit status |
| `installer` | `command -v`, `getconf ARG_MAX`, `ps` and `socketfilterfw` through `popen` and `system` |
| `superuser` | Under `ALCHEMY_SUPERUSER=1` (alchemy-fx only): root identity; a fork child's `setenv`, `setgid` and `setuid` reach its exec'd image and leave the parent unchanged; a child spawned with an empty environment is still root |
| `exec` | `execve` in place keeps the pid and passes the exit status through |

`ctest -R alchemy_process_model` runs the reference engine (`alchemy.exe`) and
alchemy-fx.

`ALCHEMY_TRACE_PROCESS=spawn` logs every child with its argv on stderr
(`[alchemy process] child <pid> of <pid>: ...`). Use this mode to verify
which executable a compiler driver launched. The broader
`ALCHEMY_TRACE_PROCESS=1` also logs exits and teardown.

The `shm_model` fixture (`tests/fixtures/macos/shm_model.c`, linked against
`shm_link_system.dylib`) is run by `alchemy_shared_memory_fx` with the same
driver. It runs only under alchemy-fx, at both load addresses. In each case a
parent and the child it starts with `posix_spawn` share one segment:

| Case | Checks |
| --- | --- |
| `filemap` | The Boost.Interprocess sequence: `$TMPDIR/boost_interprocess`, `open(O_CREAT\|O_EXCL)`, `ftruncate`, `mmap(MAP_SHARED)` in both processes. Both processes count 20,000 times under one spin lock, released by a named semaphore. Also: `msync` and `read(2)` see the child's store; EACCES for `PROT_WRITE` on `O_RDONLY`; a read-only view; MAP_FIXED EINVAL; growing while mapped; EBUSY when shrinking while mapped; `unlink` while mapped with the name reusable; an 8-byte file |
| `shm` | `shm_open` create/EXCL, `ftruncate`, 200 ping-pong rounds, `shm_unlink`, ENOENT afterwards, PSHMNAMLEN |
| `ulock` | `__ulock_wait`/`__ulock_wake` on a shared word, in both directions |
| `pmutex` | A `PTHREAD_PROCESS_SHARED` mutex held by the parent blocks the child; both processes count under it. A shared condition variable hand-off; `pthread_cond_timedwait` ETIMEDOUT; `trylock` EBUSY |

`ALCHEMY_TRACE_CALLS=<prefixes>` (`-prefix` excludes) logs provider calls with
the process id and a thread hash. `ALCHEMY_TRACE_CALLS_FILTER=--alchemy-child-spec`
limits the log to guest children.

## Validation under headless Blender (2026-10-04)

The official macOS Blender 4.5.14 ran under alchemy-fx (`-b --factory-startup
-noaudio --python`, no windows).

- **Python `subprocess`.** Every case below works (fork emulation through
  `_posixsubprocess`, pipes, the shell and the Python alias):
  - `subprocess.run(['sh', '-c', 'echo hi; echo err >&2; exit 3'],
    capture_output=True)` captures stdout and stderr and returns status 3.
  - `subprocess.run([sys.executable, ...])` runs the bundled
    `python3.11` as a child; its `os.getppid()` is Blender's pid.
  - `subprocess.run(['python3', ...])` resolves through the PATH alias to the
    same interpreter.
  - `Popen(..., stdin=PIPE, stdout=PIPE).communicate(...)` round-trips data.
- **The renderer add-on for Blender.** The add-on's `register()` now gets past
  `boost::process`:
  - `pipe(2)` works, the fork/exec emulation runs, and the add-on's render server starts
    as a child `alchemy-fx` (argv `-p -1 -log 2 -blenderPID <pid> ...
    -headlessMode`).
  - The server then stops at its own load:
    - Strict mode: `missing guest dylib ... Security.framework` (owner:
      v-netsec).
    - With `ALCHEMY_PROBE_MISSING=zero`, a diagnostic only:
      `libQt6WebEngineCore.6.dylib` exceeds the loader's 512 MiB image limit
      (owner: loader). An experiment with a 1 GiB limit stopped next at
      `Objective-C metadata: unsupported Blocks method type`.
  - The add-on reports "ZMQ Server failed to start in 30 s" and exits, so
    ZeroMQ never connects and no render was attempted.

## Validation under headless Blender (2026-10-12)

The renderer add-on for Blender renders headless.

- The add-on's render server starts as a child, and the endpoint region is shared through
  `mmap(MAP_SHARED)`.
- ZeroMQ connects, and the license client reaches the `Host1` license
  server.
- The default cube renders to a PNG under `/private/tmp` in the
  install root.
- The node-thumbnail and material-preview renders work too.
