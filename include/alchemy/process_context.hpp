#pragma once

#include "alchemy/darwin_process.hpp"
#include "alchemy/darwin_runtime.hpp"
#include "alchemy/hash_map.hpp"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy {

class ObjectStore;
struct ChildLaunch;

// The child side of an emulated fork (darwin_services, docs/ALCHEMY_PROCESS.md)
// runs on a temporary guest thread that shares the parent's memory until it
// calls exec. While a thread runs it, every synthetic call passes this guard
// first; calls outside the descriptor/signal/exec subset throw.
class ForkChildGuard {
public:
    virtual ~ForkChildGuard() = default;
    virtual void check_call(std::string_view library, std::string_view symbol) = 0;
};

enum class ExportKind { function, data, thread_local_descriptor };
struct RuntimeExport { std::uint64_t address{}; ExportKind kind{ExportKind::function}; };
// Synthetic providers have no executable image ranges. Only their immutable
// metadata page and the exact addresses of live exports have an image owner.
struct ProviderImageInfo {
    static constexpr std::uint64_t size = 0x4000;
    std::uint64_t header{}, path{};
    std::string symbol;
};
struct ExecutionTotals {
    std::uint64_t instructions{}, native_guest_instructions{}, native_blocks{}, fallback_instructions{};
};

// ALCHEMY_TRACE_PROCESS=1, once the guest asked to exit: "[alchemy process] PID: <phase> T s after
// the exit request" (what keeps a host process alive after the guest's _exit; its parent's waitpid
// returns only when the host process ends).
void trace_exit_phase(std::string_view phase);

struct TlsTemplate {
    std::uint64_t module_id{};
    std::vector<std::uint8_t> initial_data;
    std::uint64_t zero_fill_size{};
    std::uint64_t alignment{16};
    std::vector<std::uint64_t> descriptors;
    std::vector<std::uint64_t> initializers;
};

struct ImageRuntimeInfo {
    struct Section { std::string segment, name; std::uint64_t address{}, size{}; std::uint32_t flags{}; };
    struct CodeRange { std::uint64_t begin{}, end{}; };
    std::uint64_t module_id{};
    std::uint64_t header{};
    std::uint64_t begin{};
    std::uint64_t end{};
    std::int64_t slide{};
    std::string name;
    std::uint64_t eh_frame{};
    std::uint64_t eh_frame_size{};
    std::uint64_t compact_unwind{};
    std::uint64_t compact_unwind_size{};
    std::vector<TlsTemplate> tls;
    std::vector<Section> sections;
    std::vector<CodeRange> code_ranges;
    bool bundle{};
};

struct AutoreleasePool { std::uint64_t token{}; std::vector<std::uint64_t> objects; };

struct ThreadContext {
    std::uint64_t identity{};
    // Darwin exposes a system-wide ID. Keep the process-local identity
    // separately for scheduler bookkeeping, port names and lock ownership.
    static std::uint64_t darwin_id(std::uint64_t identity) noexcept;
    bool pthread_exiting{};
    bool mach_only{};   // thread_create_running has no pthread_t or TSD
    std::uint64_t host_thread{};   // the host thread id, when its own thread made the context (diagnostics)
    // Guest timeshare policy. The running guest owns its QoS and active
    // scopes. A waiter can raise only the atomic floor of its blocking scope.
    std::uint32_t requested_qos{0x15}, dispatch_qos{};
    std::int32_t requested_relative{}, dispatch_relative{};
    struct PriorityScope {
        explicit PriorityScope(ThreadContext& owner) noexcept;
        ~PriorityScope();
        PriorityScope(const PriorityScope&) = delete;
        PriorityScope& operator=(const PriorityScope&) = delete;
        void donate(std::int32_t priority) noexcept;
    private:
        friend struct ThreadContext;
        ThreadContext& owner_;
        PriorityScope* outer_;
        std::atomic<std::int32_t> floor_{};
    };
    PriorityScope* priority_scope{};
    [[nodiscard]] std::int32_t effective_priority() const noexcept;
    transmute::ReferenceEngine* engine{};
    std::uint64_t errno_address{};
    std::uint64_t dlerror_address{};
    std::string dlerror;
    std::map<std::uint64_t, std::uint64_t> tls_blocks;
    // TLV descriptor -> this thread's variable address (owner thread only;
    // cleared with tls_blocks).
    hash_map<std::uint64_t, std::uint64_t, address_hash> tlv_addresses;
    // Guest table (module id -> this thread's TLS block) read by the guest
    // __tlv_bootstrap fast path through TPIDR_EL0 (engines with a thread
    // pointer); 0 until the thread's first TLV access.
    std::uint64_t tlv_table{};
    std::map<std::uint64_t, std::uint64_t> key_values;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> finalizers;
    std::optional<std::uint64_t> exit_value;
    std::vector<AutoreleasePool> autorelease_pools;
    std::vector<std::uint64_t> unpooled_autoreleases;
    // Until the first queued release or nested pool, a lone push can use
    // objc4's empty-pool placeholder. Storage stays available after a pop.
    bool autorelease_storage{};
    // Set by exit() before this thread's cleanup: its autoreleased objects then stay alive through the
    // atexit handlers and static destructors, which may still use them, and are drained after them.
    bool exiting_process{};
    // ALCHEMY_TRACE_CALLS_RING=<n>: this thread's last n traced provider calls, oldest first from
    // call_ring_next (printed when a fatal signal on this thread ends the process).
    std::vector<std::string> call_ring;
    std::size_t call_ring_next{};
    std::vector<std::string> call_stack;   // with the ring: the traced calls in progress (guest callbacks inside)
    // Darwin's pthread_self plus the direct pthread-specific slots, followed
    // by the fast lock owner token and an inline objc4 thread record. The
    // latter is published only on first class initialization on this thread.
    static constexpr std::uint64_t pthread_object_size = 8192, pthread_tsd_offset = 224, pthread_slots = 768;
    static constexpr std::uint64_t objc_key = 40, objc_offset = (pthread_slots + 1) * 8;
    static constexpr std::uint64_t objc_list_offset = 72, objc_entries_offset = objc_list_offset + 16;
    static constexpr std::uint32_t objc_inline_count = 4;
    static constexpr std::uint64_t objc_storage_size = objc_entries_offset + objc_inline_count * 8;
    static constexpr std::uint64_t pthread_storage_size = objc_offset + objc_storage_size;
    std::uint64_t pthread_storage{};
    std::uint64_t objc_initializing_array{};
    std::uint32_t objc_initializing_depth{};
    // Only the guest dispatcher owns this marker. A nested priority
    // donation or an ordinary host-side initializer cannot cross fork.
    std::uint64_t objc_guest_initializer{};
    [[nodiscard]] bool in_guest_initializer() const noexcept {
        return objc_guest_initializer && objc_initializing_depth == 1 && priority_scope && !priority_scope->outer_;
    }
    // Alternate exception handlers belong to the registering guest thread
    // and scope. The return PC distinguishes nested catches in one frame.
    struct ObjcExceptionHandler {
        std::uint64_t token, sp, return_pc, function, context;
    };
    std::vector<ObjcExceptionHandler> objc_exception_handlers;

    // Rebuild only runtime-owned links. A client may supply its own value
    // for the reserved pthread key. Never follow or overwrite that value.
    void bind_objc_storage(transmute::GuestMemory& memory, std::uint32_t count = objc_inline_count) const {
        const auto data = pthread_storage + objc_offset;
        memory.write64(data, data + objc_list_offset);
        memory.write32(data + objc_list_offset, count);
        memory.write64(data + objc_list_offset + 8, data + objc_entries_offset);
        memory.write64(pthread_storage + objc_key * 8, data);
    }
    [[nodiscard]] bool owns_objc_storage(const transmute::GuestMemory& memory) const {
        return pthread_storage && memory.read64(pthread_storage + objc_key * 8) == pthread_storage + objc_offset;
    }
};

// Owns compatibility state; engine execution and memory internals remain Transmute's.
// A guest descriptor described for another process or for later (Mach
// fileports): kind as ChildFdKind (1 handle, 2 directory, 3 random, 5
// socket), a Windows handle valid in the target process (kind 1, owned by
// whoever holds the description), Darwin status flags (O_ACCMODE, O_APPEND,
// O_NONBLOCK), the UTF-8 host path, and socket protocol information.
struct PortableDescriptor {
    std::uint32_t kind{};
    std::uint64_t handle{};
    std::uint64_t flags{};
    std::string path;
    std::vector<std::uint8_t> blob;
    std::int32_t socket_domain{}, socket_type{}, socket_protocol{};
    // The local fileport and its imports share this open description's
    // mutable flags. The wire format carries only a snapshot of the bits.
    std::shared_ptr<OpenFileStatus> status;
};

class ProcessContext {
public:
    explicit ProcessContext(transmute::ReferenceEngine& engine, OutputWriter writer);
    ~ProcessContext();
    ProcessContext(const ProcessContext&) = delete;
    ProcessContext& operator=(const ProcessContext&) = delete;

    [[nodiscard]] transmute::ReferenceEngine& main_engine() const noexcept { return engine_; }
    [[nodiscard]] transmute::ReferenceEngine& calling_engine() const;
    [[nodiscard]] std::shared_ptr<ThreadContext> thread(transmute::ReferenceEngine& engine);
    void release_thread(transmute::ReferenceEngine& engine);
    [[nodiscard]] std::shared_ptr<ThreadContext> current_thread();
    // Identities of the threads that have a context now (Mach task_threads).
    [[nodiscard]] std::vector<std::uint64_t> thread_identities() const;
    // How many threads have had a context so far (ended ones included).
    [[nodiscard]] std::uint64_t threads_seen() const;
    // Diagnostics (ALCHEMY_HANG_DUMP): each thread with a context and the
    // guest registers its engine holds. For a thread blocked in a provider
    // call they are the call's (pc = the call's address, x30 = the caller).
    struct ThreadSnapshot {
        std::uint64_t identity{};
        std::uint64_t host_thread{};   // 0: not known
        transmute::CpuState state{};
    };
    [[nodiscard]] std::vector<ThreadSnapshot> thread_snapshots() const;
    // The provider export at `address` ("symbol (library)"), or "".
    [[nodiscard]] std::string export_name(std::uint64_t address) const;
    [[nodiscard]] std::optional<ProviderImageInfo> provider_image(std::string_view library);
    [[nodiscard]] std::optional<ProviderImageInfo> provider_image_at(std::uint64_t address);
    // Checks existing metadata pages only, without resolving an export or creating a page.
    [[nodiscard]] std::uint64_t provider_header_at(std::uint64_t address) const;
    [[nodiscard]] std::uint64_t allocate_guest(std::uint64_t size, std::uint64_t alignment = 16);
    void release_guest(std::uint64_t address);
    void set_errno(std::uint32_t value);
    void set_dlerror(std::string message);
    // Frameworks write to the guest descriptor. Only libSystem, after
    // resolving redirections, sends an implicit stream to the host backend.
    [[nodiscard]] OutputResult output(unsigned descriptor, std::span<const std::uint8_t> bytes) const;
    [[nodiscard]] OutputResult host_output(unsigned descriptor, std::span<const std::uint8_t> bytes) const;
    // `where` attributes the registration for the registration audit
    // (alchemy/registration_audit.hpp); callers never pass it.
    [[nodiscard]] std::uint64_t install_function(std::string symbol,
        transmute::GuestCallHandler handler, std::string library = "/usr/lib/libSystem.B.dylib",
        const std::source_location& where = std::source_location::current());
    // A provider fast path for the call `install_function` returned for
    // `symbol` (engine_adapter.hpp's CallLeaf). Not set while `symbol` is
    // traced (ALCHEMY_TRACE_CALLS): the trace keeps every call.
    void set_call_leaf(std::uint64_t address, std::string_view symbol, bool (*leaf)(std::uint64_t* x, void* data), void* data);
    // True when a provider may export a guest-code fast path for `symbol`
    // (not traced by ALCHEMY_TRACE_CALLS and not profiled by ALCHEMY_PERF).
    [[nodiscard]] bool fast_path_allowed(std::string_view symbol) const;
    void install_export(std::string library, std::string symbol, RuntimeExport value,
        const std::source_location& where = std::source_location::current());
    [[nodiscard]] std::optional<RuntimeExport> resolve(std::string_view library,
                                                     std::string_view symbol) const;
    [[nodiscard]] static bool is_provider_library(std::string_view library);
    // Adds a system library identity that installed providers implement
    // (process-wide, additive; never removed). Installers call it before the
    // loader runs so the identity loads instead of being reported missing.
    static void add_provider_library(std::string library);
    // Registers a process-wide override rule that redirects matching bundled or
    // rpath dylibs (such as @rpath/libMoltenVK.dylib) to a host provider
    // library before disk resolution. Deduplicated by canonical_library.
    using ProviderOverrideMatcher = std::function<bool(std::string_view)>;
    static void add_provider_override(ProviderOverrideMatcher matcher, std::string canonical_library);
    [[nodiscard]] static std::string provider_override(std::string_view library);
    // Diagnostic probe (ALCHEMY_PROBE_MISSING=trap|zero, default off): Apple
    // system libraries without a provider load as empty providers and their
    // unresolved symbols bind to named stubs, so a trace shows which missing
    // interfaces a workload reaches. Never a compatibility claim.
    enum class ProbeMode { off, trap, zero };
    [[nodiscard]] static ProbeMode probe_mode();
    // A run-time lookup (dlsym) on this thread: probe stubs only stand in for
    // symbols bound at load time; dlsym of a missing symbol answers NULL, as
    // the guest expects (it often checks for optional interfaces that way).
    struct RuntimeLookup {
        RuntimeLookup() noexcept;
        ~RuntimeLookup();
        RuntimeLookup(const RuntimeLookup&) = delete;
        RuntimeLookup& operator=(const RuntimeLookup&) = delete;
        bool previous;
    };
    [[nodiscard]] static bool in_runtime_lookup() noexcept;
    [[nodiscard]] ObjectStore& objects() noexcept;
    void publish_image(ImageRuntimeInfo image, bool unloadable = false);
    std::atomic<bool> has_bundles{};
    void retire_bundle(std::uint64_t module_id);
    [[nodiscard]] bool has_bundle_roots(std::uint64_t begin, std::uint64_t end, bool after_finalizers) const;
    [[nodiscard]] std::vector<ImageRuntimeInfo> images() const;
    [[nodiscard]] bool has_image_named(std::string_view filename) const;
    // Framework providers can already be registered in a pure libobjc
    // process. Their default forwarding handler belongs to Foundation,
    // and becomes active if the guest subsequently loads a framework.
    std::atomic<bool> objc_runtime_only{};
    // A linked Foundation image changes forwarding even when no framework
    // service is referenced. Its static libobjc state can still be rebuilt.
    std::atomic<bool> objc_foundation_link_only{};
    [[nodiscard]] bool can_fork_static_objc() const noexcept {
        return !dynamic_fork_state && (objc_runtime_only || objc_foundation_link_only);
    }
    // Split tags are values, not allocations. A child needs the same
    // encoding before any provider registers its decoder or creates a tag.
    struct ObjcTags {
        bool enabled{};
        std::uint64_t obfuscator{};
        std::array<std::uint8_t, 8> permutation{0, 1, 2, 3, 4, 5, 6, 7};
        bool operator==(const ObjcTags&) const = default;
    };
    std::optional<ObjcTags> objc_tags;
    // Chosen before installing the CRT. Once the guest has used a dynamic
    // loader handle or expanded its providers, replaying only the launch
    // image would lose state, even after a later dlclose.
    bool auto_process_fork{};
    // A worker promoted to the child's only pthread still returns through
    // a pthread start routine, including after another fork.
    bool fork_pthread_entry{};
    std::atomic<bool> dynamic_fork_state{};
    std::atomic<std::size_t> open_fts_handles{};
    std::atomic<std::size_t> open_named_semaphores{};
    std::atomic<std::size_t> open_objc_hash_tables{};
    // The guest cell is private. The slot and generation identify the
    // shared semaphore even if its old name now denotes a different one.
    struct NamedSemaphore {
        std::uint64_t address{};
        std::uint32_t slot{};
        std::uint64_t generation{};
        // Parent-only reference held through the child acknowledgement.
        // No host pointer or wake handle goes into the snapshot.
        std::shared_ptr<void> pin;
    };
    std::function<std::vector<NamedSemaphore>()> capture_named_semaphores;
    std::function<bool(std::span<const NamedSemaphore>)> restore_named_semaphores;
    // 1 is objc4's per-thread empty-pool placeholder. All other tokens stay
    // unique across threads and must not be reissued after a process fork.
    [[nodiscard]] std::uint64_t allocate_pool_token() {
        auto token = next_pool_token_.load(std::memory_order_relaxed);
        while (token != UINT64_MAX) {
            if (next_pool_token_.compare_exchange_weak(token, token + 1, std::memory_order_relaxed)) return token;
        }
        throw std::overflow_error("Objective-C autorelease pool token space exhausted");
    }
    void register_finalizer(std::uint64_t function, std::uint64_t argument, std::uint64_t dso);
    // quick_exit takes its own list once, independently of exit and DSO cleanup.
    [[nodiscard]] bool register_quick_exit_function(std::uint64_t function) {
        if (!function) return false;
        std::lock_guard lock(mutex_);
        quick_exit_functions_.push_back(function);
        return true;
    }
    [[nodiscard]] std::vector<std::uint64_t> take_quick_exit_functions() {
        std::vector<std::uint64_t> functions;
        std::lock_guard lock(mutex_);
        functions.swap(quick_exit_functions_);
        return functions;
    }
    // Runs `hook` at the start of ~ProcessContext (last registered first),
    // while this context and its engine are still valid. A service owned by
    // its guest-call handlers can outlive the context (FxEngine keeps retired
    // handlers until process exit), so it releases engine state here, never
    // in its destructor.
    void at_teardown(std::function<void()> hook);
    // Diagnostics (ALCHEMY_HANG_DUMP): sections that subsystems add to every
    // hang dump (called on the dump's own thread, without guest calls).
    void at_hang_dump(std::function<std::string()> section);
    [[nodiscard]] std::string hang_dump_sections() const;
    void run_finalizers(std::optional<std::uint64_t> dso = {}, std::uint64_t dso_end = 0);
    void request_exit(std::uint32_t status);
    // ALCHEMY_TRACE_CALLS_RING: prints the calling thread's last traced provider calls to stderr.
    void print_call_ring();
    [[nodiscard]] std::optional<std::uint32_t> requested_exit() const;
    void record_worker_execution(std::uint64_t instructions, const transmute::JitStats& stats);
    [[nodiscard]] ExecutionTotals worker_execution() const;

    // ---- main-thread wake (GUI run loop) ------------------------------------
    // Work for the main thread (main dispatch queue items, run loop sources
    // signalled from other threads, Metal completions) calls
    // wake_main_thread() after queueing it, so a main thread blocked in the
    // GUI event pump (MsgWaitForMultipleObjectsEx) returns and drains it.
    // The pump registers its waker once (typically SetEvent on its wake
    // HANDLE, or PostThreadMessage) and clears it (empty function) at
    // shutdown. A replaced waker can still be running on another thread for
    // a moment, so it must hold shared ownership of whatever it touches
    // (never a raw HANDLE that is closed right after clearing). Thread-safe;
    // callable from any thread, including
    // while the main thread itself is not waiting (the wake is then a no-op
    // or a spurious return, never lost work). Without a registered waker
    // (headless process) the call does nothing: dispatch_main and
    // _dispatch_main_queue_callback_4CF poll as before.
    void set_main_thread_waker(std::function<void()> waker);
    void wake_main_thread() const;

    std::function<std::optional<std::uint64_t>(std::string_view, std::string_view)> base_resolver;
    std::function<std::optional<std::uint32_t>(const transmute::SupervisorCall&,
        transmute::CpuState&, transmute::GuestMemory&)> syscall_extension;
    std::function<void()> join_workers;
    std::function<void(ThreadContext&)> cleanup_thread;
    // On true, the pthread provider has arranged a return to pthread_exit.
    // Callers must preserve x0 and LR, and hold no service locks.
    std::function<bool(transmute::CpuState&)> pthread_cancel_point;
    std::function<void(ThreadContext&)> cleanup_objects;
    // Never call a guest IMP when a worker unwinds past normal cleanup.
    std::function<void(ThreadContext&)> abandon_objc_initializer;
    std::function<bool(std::uint64_t)> adopt_object;
    // Runtime metadata can have a guest-visible malloc base before its
    // address point. Pin the system-zone allocation without a guest callback.
    struct RuntimeBlock { std::uint64_t base{}; };
    using RuntimeStorage = std::shared_ptr<const RuntimeBlock>;
    std::function<RuntimeStorage(std::uint64_t)> allocate_runtime_block;
    // Foundation's Swift overlay makes the standard library's classes
    // visible to Objective-C. Return true when a lookup should be retried.
    std::function<bool()> load_swift_core;
    std::function<void(std::span<const ImageRuntimeInfo>)> prepare_images;
    std::function<void(std::span<const std::uint64_t>)> rollback_images;
    // A published bundle needs a live-reference check and must preserve
    // permanent runtime metadata when its last dlopen reference goes away.
    std::function<bool(std::uint64_t)> can_unload_bundle;
    std::function<void(std::uint64_t)> unload_bundle;
    std::function<bool(std::uint64_t, std::uint64_t)> darwin_references_image;
    std::function<bool(std::uint64_t, std::uint64_t)> objc_hash_references_image;
    // A signal delivered to this process (libSystem's kill/raise to itself), before its action
    // runs, whether that action is a handler, SIG_IGN or the default: dispatch signal sources.
    std::function<void(int)> signal_observed;
    // Called at guest provider boundaries only when the parent has posted a
    // signal. Delivery itself belongs to the guest's libSystem signal table.
    std::function<bool()> deliver_parent_signals;
    // Blocking providers may call this without locks between wait slices.
    // A caught signal interrupts the wait. Blocked signals stay pending.
    bool poll_parent_signals();
    // Blocking thread primitives use this without their object locks held.
    // A handler runs on the waiting guest and a masked signal stays pending.
    std::function<bool()> poll_wait_signals;
    // Called once the main executable's segments are mapped at their fixed
    // addresses (before its dependencies load): work that may allocate host
    // memory on other threads starts here, never before.
    std::function<void()> main_image_mapped;
    std::function<void(std::uint64_t)> initialize_image;
    // A host path for direct filesystem access. Guest-only /System entries
    // have no backing path and return an empty path. Enumerate via libSystem.
    std::function<std::filesystem::path(std::string_view)> map_guest_path;
    // The process-independent name of the memory at a guest address inside a
    // MAP_SHARED file or shm_open mapping ("<volume>-<file index>" of the host
    // file plus the byte offset in it), or empty for private memory. Waits on
    // shared memory (ulock, process-shared pthread objects) key their
    // cross-process wake-ups by it. Set by DarwinServices.
    struct SharedLocation { std::string object; std::uint64_t offset{}; };
    std::function<std::optional<SharedLocation>(std::uint64_t)> shared_location;
    // Mach aliases and exported sections can outlive their source mapping.
    // An unlocked result refuses a range backed by a SysV attachment. Hold
    // a successful guard through duplication to exclude a concurrent shmat.
    std::function<std::unique_lock<std::mutex>(std::uint64_t, std::uint64_t)> guard_section_alias;
    // The state of a child process of this process (dispatch PROC sources):
    // empty when `pid` is not a live or unreaped child, else whether it exited.
    // Set by DarwinServices.
    std::function<std::optional<bool>(std::uint32_t)> child_exited;
    // posix_spawn (darwin_process.inc) calls these around creating the child,
    // with the posix_spawnattr_t token (0: none) and the child's pid. The Mach
    // IPC provider passes the child its special ports this way.
    std::function<void(std::uint64_t)> spawn_starting;
    std::function<void(std::uint64_t, std::uint32_t)> spawn_started;
    // The child's special ports as wire rights (slot, bytes), asked for after the
    // child exists and before it runs, with the same token and pid; they travel
    // in its launch specification (ChildLaunch::special_ports). Set by the Mach
    // IPC provider; a child then adopts them from `child_launch`.
    std::function<std::vector<std::pair<std::uint32_t, std::vector<std::uint8_t>>>(std::uint64_t, std::uint32_t)> spawn_special_ports;
    // Set by DarwinServices (Mach fileports): guest descriptor `fd` described
    // for process `target` (a Windows pid; 0 is this process; empty for a bad
    // or untransferable descriptor), and a new guest descriptor made from a
    // description (which it consumes; -1 on failure).
    std::function<std::optional<PortableDescriptor>(int fd, std::uint32_t target)> export_descriptor;
    std::function<int(const PortableDescriptor&)> import_descriptor;
    OutputWriter descriptor_output;
    // This thread's fork-child guard (null outside an emulated fork's child side).
    [[nodiscard]] static ForkChildGuard*& fork_child_guard() noexcept;
    // Set when this process is an Alchemy child (alchemy_process.hpp): its
    // argv, environment, identity and inherited descriptors.
    std::shared_ptr<const ChildLaunch> child_launch;
    // Descriptors the launcher handed this process (RunOptions::descriptors),
    // installed after the inherited ones; the descriptor table owns their handles.
    std::vector<ChildFd> host_descriptors;
    // Runtime options a child of this process repeats on its command line
    // (--runtime-dir, --dylib-dir, --load-base, --jit, ...).
    std::vector<std::string> launch_options;
    std::filesystem::path executable;
    std::filesystem::path working_directory;
    // Guest argv, including argv[0], available before module constructors run.
    std::vector<std::string> arguments;
    // The argc/argv main receives (guest stack; argv is followed by envp and
    // the apple[] vector as on Darwin). Zero until startup is initialized.
    std::uint64_t startup_argc{}, startup_argv{};
    // crt_externs exposes mutable cells independently of main's arguments.
    // The first pair is allocated lazily, the name and its buffer by dyld.
    struct CrtCells {
        std::uint64_t argc{}, argv{}, progname{}, initial_name{}, initial_name_size{};
    } crt_cells;
    // The main thread's stack size the executable asks for (LC_MAIN stacksize;
    // 0 when it names none), set by the module loader. The engine may round
    // the stack it allocates up; pthread_get_stacksize_np reports this.
    std::uint64_t main_stack_size{};
    std::vector<std::string> environment;
    std::uint64_t instruction_limit{10'000'000};
    bool jit{};
    bool jit_stats{};

private:
    friend class ForkSnapshot;
    struct Finalizer { std::uint64_t function{}, argument{}, dso{}; };
    transmute::ReferenceEngine& engine_;
    OutputWriter writer_;
    mutable std::mutex output_mutex_;
    mutable std::mutex mutex_;
    std::map<transmute::ReferenceEngine*, std::shared_ptr<ThreadContext>> threads_;
    // "<library>\x1f<symbol>" -> export (every import binding looks one up).
    string_hash_map<RuntimeExport> exports_;
    struct ProviderExports {
        struct Name { std::string_view library, symbol; };
        hash_map<std::uint64_t, Name, address_hash> addresses;
        hash_set<std::string_view, string_hash, string_equal> libraries;
    };
    // Built only for dyld queries. Views point into exports_ and must be
    // discarded before registration can move keys.
    std::optional<ProviderExports> provider_exports_;
    std::map<std::string, ProviderImageInfo, std::less<>> provider_images_;
    const ProviderExports& provider_exports_locked();
    const ProviderImageInfo* metadata_at_locked(std::uint64_t address) const;
    std::optional<ProviderImageInfo> provider_image_locked(std::string_view library, std::uint64_t inherited = 0);
    std::uint64_t allocate_guest_locked(std::uint64_t size, std::uint64_t alignment);
    void reserve_fork_guest(std::uint64_t address, std::size_t size);
    std::vector<std::uint64_t> callbacks_;
    std::map<std::uint64_t, std::uint64_t> allocations_;
    std::vector<ImageRuntimeInfo> images_;
    std::vector<Finalizer> finalizers_;
    std::vector<std::uint64_t> quick_exit_functions_;
    std::uint64_t next_address_{0x600000000ULL};
    // A fork child starts with one thread but must not reuse identities
    // still visible in inherited guest memory (including lock owner words).
    std::uint64_t next_thread_{1};
    std::uint64_t threads_seen_{};
    std::atomic<std::uint64_t> next_pool_token_{2};
    std::optional<std::uint32_t> exit_;
    std::atomic<bool> exiting_{false};   // exit_ is set (lock-free, for per-call checks)
    ExecutionTotals worker_totals_;
    std::unique_ptr<ObjectStore> objects_;
    mutable std::mutex waker_mutex_;
    std::shared_ptr<const std::function<void()>> main_waker_;
    std::vector<std::function<void()>> teardown_;
    std::vector<std::function<std::string()>> hang_dump_sections_;
};

} // namespace alchemy
