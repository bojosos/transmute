#include "alchemy/gui/fill_provider.hpp"

#include "alchemy/call_regs.hpp"
#include "alchemy/darwin/launchd/client.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/process_tree.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <set>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <map>
#include <optional>
#include <mutex>
#include <thread>
#include <vector>

// libSystem, libbsm and power-metrics gaps of the images Qt WebEngine links
// ("strict mode"). Fill-only: every symbol here is
// installed only when no other provider exports it.
//
// Behaviour by area:
// - Mach IPC: ports, rights, mach_msg, bootstrap, MIG reply ports, memory
//   entries, notify(3) and task policies are the in-process port namespace
//   of mach/mach_exports.cpp and mach/notify.cpp (installed earlier), and
//   kevent64 is DarwinServices'. Queries that ask "which exception ports are
//   registered" answer truthfully that none are.
// - launchd: there is no launchd. launch_msg fails with ENOTSUP.
//   launch_data_t objects are real (they are plain data containers).
// - sandbox: the process is never sandboxed. sandbox_check answers
//   "allowed" (0) as for an unsandboxed process; entering a sandbox or
//   issuing extensions fails with an error.
// - Task and thread control: only the calling task is known. task_for_pid(self)
//   and task_self_trap are real; suspending threads or tasks and reading
//   another thread's registers fail with KERN_NOT_SUPPORTED.
// - libc: termios speed accessors, creat, fgetln, getgrgid/getgrnam (the
//   user's own group and wheel), getpeereid, guarded descriptors,
//   getsect*fromheader_64, the generic
//   __atomic_load/__atomic_store, ilogbf and the arm64 page constants are real.
// - Power metrics (libpmsample, libpmenergy): pm_sample_task fails with
//   KERN_NOT_SUPPORTED; pm_energy_impact has no failure value and stops
//   the process if called.
// - terminfo (libncurses): no database; the xterm family has a built-in
//   xterm-256color entry and other names are not found (install_terminfo).
namespace alchemy::gui::fill {
namespace {

// <mach/kern_return.h>, <mach/message.h>
constexpr std::int32_t kern_success = 0, kern_invalid_address = 1, kern_invalid_argument = 4, kern_failure = 5,
    kern_not_supported = 46;
constexpr std::int32_t mach_send_invalid_dest = 0x10000003, mach_rcv_invalid_name = 0x10004002;
// <sys/errno.h>
constexpr std::uint32_t e_perm = 1, e_srch = 3, e_badf = 9, e_inval = 22, e_notty = 25, e_notsock = 38, e_notsup = 45;

struct LaunchNode {
    std::uint32_t type{};
    std::int64_t integer{};
    double real{};
    bool boolean{};
    std::string text;                                   // string or opaque bytes
    std::vector<std::pair<std::string, Address>> dict;   // owned children
    std::vector<Address> array;                         // owned children (0 = empty slot)
};
// <launch.h> launch_data_type_t
constexpr std::uint32_t launch_dictionary = 1, launch_array = 2, launch_fd = 3, launch_integer = 4, launch_real = 5, launch_bool = 6,
    launch_string = 7, launch_opaque = 8, launch_errno = 9, launch_machport = 10;

class Machsys final : public Provider {
public:
    using Provider::Provider;

    std::mutex mutex;
    std::map<Address, LaunchNode> launch;               // handle -> node
    std::map<std::int64_t, std::uint64_t> guards;       // fd -> guard id
    std::map<Address, std::pair<Address, Address>> lines; // FILE* -> (buffer slot, capacity slot) for fgetln
    std::map<Address, std::uint32_t> mutex_protocols;   // pthread_mutexattr_t* -> PTHREAD_PRIO_*
    std::map<Address, std::uint32_t> mutex_policies;    // pthread_mutexattr_t* -> PTHREAD_MUTEX_POLICY_*_NP
    std::mutex atomic_mutex;

    std::uint32_t task_self() {
        const auto found = process.resolve(libsystem, "_mach_task_self_");
        return found ? memory().read32(found->address) : 0;
    }
    std::int64_t guest_int(std::uint64_t value) { return static_cast<std::int32_t>(static_cast<std::uint32_t>(value)); }
    std::uint32_t guest_errno() {
        const auto thread = process.current_thread();
        return thread && thread->errno_address ? process.calling_engine().read32(thread->errno_address) : 0;
    }

    // ---- launch_data_t ------------------------------------------------------------------
    Address new_node(LaunchNode node) {
        const auto handle = malloc(16);
        memory().write64(handle, node.type);
        memory().write64(handle + 8, 0);
        std::lock_guard lock(mutex);
        launch[handle] = std::move(node);
        return handle;
    }
    void free_node(Address handle) {
        if (!handle) return;
        LaunchNode node;
        {
            std::lock_guard lock(mutex);
            const auto found = launch.find(handle);
            if (found == launch.end()) throw std::runtime_error("Alchemy: launch_data_free of an unknown launch_data_t");
            node = std::move(found->second);
            launch.erase(found);
        }
        for (const auto& [key, child] : node.dict) free_node(child);
        for (const auto child : node.array) free_node(child);
        free(handle);
    }
    template <class F>
    auto with_node(Address handle, F f) {
        std::lock_guard lock(mutex);
        const auto found = launch.find(handle);
        if (found == launch.end()) throw std::runtime_error("Alchemy: unknown launch_data_t");
        return f(found->second);
    }

    // struct group {char *gr_name; char *gr_passwd; gid_t gr_gid; char **gr_mem;}
    std::map<std::uint32_t, Address> groups;
    std::size_t group_cursor{};   // getgrent position in the two-entry database
    Address group(std::optional<std::uint32_t> gid, const std::string& name) {
        auto& m = memory();
        const auto user_gid = static_cast<std::uint32_t>(call(libsystem, "_getgid", {}));
        const auto record = call(libsystem, "_getpwuid", {call(libsystem, "_getuid", {})});
        const std::string user = record ? read_cstring(m, m.read64(record)) : std::string("user");
        struct Entry { std::uint32_t gid; std::string name; bool member; };
        const std::array<Entry, 2> entries{{{user_gid, user, true}, {0, "wheel", false}}};
        for (const auto& entry : entries) {
            if (gid ? *gid != entry.gid : name != entry.name) continue;
            std::lock_guard lock(mutex);
            auto& slot = groups[entry.gid];
            if (!slot) {
                const auto members = process.allocate_guest(16);
                process.main_engine().write64(members, entry.member ? cstring(user) : 0);
                process.main_engine().write64(members + 8, 0);
                slot = process.allocate_guest(32);
                process.main_engine().write64(slot, cstring(entry.name));
                process.main_engine().write64(slot + 8, cstring("*"));
                process.main_engine().write64(slot + 16, entry.gid);
                process.main_engine().write64(slot + 24, members);
            }
            return slot;
        }
        return 0;   // not found (errno unchanged, as getgrgid reports a missing group)
    }

    void install();
    void install_mach();
    void install_launchd();
    void install_sandbox();
    void install_libc();
    void install_private();
    void install_terminfo();
};

void Machsys::install_mach() {
    // Exception ports: none is registered, so reads report an empty set;
    // registering one needs a Mach port namespace Alchemy does not have.
    for (const auto* name : {"_host_get_exception_ports", "_thread_get_exception_ports"}) {
        // (target, mask, masks[], *masksCnt, old_handlers[], old_behaviors[], old_flavors[])
        raw(libsystem, name, [](CpuState& s, GuestMemory& m) {
            if (s.x[3]) m.write32(s.x[3], 0);
            s.x[0] = kern_success;
        });
    }
    for (const auto* name : {"_host_set_exception_ports", "_thread_set_exception_ports"}) failure(libsystem, name, kern_not_supported);
    for (const auto* name : {"_host_swap_exception_ports", "_task_swap_exception_ports", "_thread_swap_exception_ports"}) {
        // (target, mask, new_port, behavior, flavor, masks[], *masksCnt, ...)
        raw(libsystem, name, [](CpuState& s, GuestMemory& m) {
            if (s.x[6]) m.write32(s.x[6], 0);
            s.x[0] = kern_not_supported;
        });
    }
    // Ports and rights, file ports, mach_msg, mach_msg_destroy and MIG reply
    // ports: mach/mach_exports.cpp (gui::install_chrome_support, before this).
    // NDR_record_t: little-endian integers, ASCII, IEEE floats.
    const std::array<std::uint8_t, 8> ndr{0, 0, 0, 0, 1, 0, 0, 0};
    data(libsystem, "_NDR_record", ndr, 8);

    // mach_error_string
    raw(libsystem, "_mach_error_string", [this](CpuState& s, GuestMemory&) {
        static const std::map<std::int32_t, std::string_view> texts{
            {0, "(os/kern) successful"}, {1, "(os/kern) invalid address"}, {2, "(os/kern) protection failure"},
            {3, "(os/kern) no space available"}, {4, "(os/kern) invalid argument"}, {5, "(os/kern) failure"},
            {6, "(os/kern) resource shortage"}, {7, "(os/kern) not receiver"}, {8, "(os/kern) no access"},
            {15, "(os/kern) invalid name"}, {16, "(os/kern) invalid task"}, {17, "(os/kern) invalid right"},
            {18, "(os/kern) invalid value"}, {46, "(os/kern) not supported"},
            {mach_send_invalid_dest, "(ipc/send) invalid destination port"},
            {mach_rcv_invalid_name, "(ipc/rcv) invalid name"}, {1102, "(bootstrap) unknown service name"}};
        const auto found = texts.find(static_cast<std::int32_t>(s.x[0]));
        const auto text = found == texts.end() ? std::string_view("unknown error code") : found->second;
        std::lock_guard lock(mutex);
        static std::map<std::string_view, Address> cache;
        auto& slot = cache[text];
        if (!slot) slot = cstring(text);
        s.x[0] = slot;
    });
    // mach_error(str, error): "<str> <mach_error_string(error)> (<hex error>)" on standard error.
    raw(libsystem, "_mach_error", [this](CpuState& s, GuestMemory& m) {
        const auto prefix = s.x[0] ? read_cstring(m, s.x[0]) : std::string();
        const auto text = read_cstring(m, call(libsystem, "_mach_error_string", {s.x[1]}));
        char code[16];
        std::snprintf(code, sizeof code, "%x", static_cast<std::uint32_t>(s.x[1]));
        const auto line = prefix + " " + text + " (" + code + ")\n";
        const auto buffer = strdup(line);
        static_cast<void>(call(libsystem, "_write", {2, buffer, line.size()}));
        free(buffer);
    });

    // Tasks: only the calling task is known.
    raw(libsystem, "_task_self_trap", [this](CpuState& s, GuestMemory&) { s.x[0] = task_self(); });
    // pid_for_task: mach/mach_exports.cpp.
    // task_name_for_pid(target_tport, pid, *name): the same rule as
    // task_for_pid (a name port is a task port with fewer rights).
    raw(libsystem, "_task_name_for_pid", [this](CpuState& s, GuestMemory& m) {
        const auto pid = static_cast<std::uint32_t>(s.x[1]);
        const bool own = pid == static_cast<std::uint32_t>(call(libsystem, "_getpid", {}));
        if (s.x[2]) m.write32(s.x[2], own ? task_self() : 0);
        s.x[0] = own ? kern_success : kern_failure;
    });
    raw(libsystem, "_task_for_pid", [this](CpuState& s, GuestMemory& m) {
        // (target_tport, pid, *task): another process's task port needs
        // privileges and Mach ports; the own pid answers mach_task_self.
        const auto pid = static_cast<std::uint32_t>(s.x[1]);
        if (pid != static_cast<std::uint32_t>(call(libsystem, "_getpid", {}))) {
            if (s.x[2]) m.write32(s.x[2], 0);
            s.x[0] = kern_failure;
            return;
        }
        if (s.x[2]) m.write32(s.x[2], task_self());
        s.x[0] = kern_success;
    });
    // task_policy_get and task_policy_set: mach/mach_exports.cpp.
    for (const auto* name : {"_task_suspend", "_task_resume", "_thread_suspend"})
        failure(libsystem, name, kern_not_supported);
    raw(libsystem, "_thread_resume", [this](CpuState& s, GuestMemory&) {
        if (const auto resume = process.resolve(libsystem, "___alchemy_thread_resume")) {
            s.x[0] = call(libsystem, "___alchemy_thread_resume", {s.x[0]});
            return;
        }
        s.x[0] = kern_not_supported;
    });
    raw(libsystem, "_thread_get_state", [](CpuState& s, GuestMemory& m) {
        if (s.x[3]) m.write32(s.x[3], 0);
        s.x[0] = kern_not_supported;
    });
    // Another guest thread's registers are not reachable (as thread_get_state):
    // thread_set_state, thread_abort(_safely) and thread_get_register_pointer_values.
    for (const auto* name : {"_thread_set_state", "_thread_abort", "_thread_abort_safely"})
        failure(libsystem, name, kern_not_supported);
    raw(libsystem, "_thread_get_register_pointer_values", [](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        s.x[0] = kern_not_supported;
    });
    // thread_switch(port, option, time_ms): SWITCH_OPTION_DEPRESS/WAIT block
    // for `time` milliseconds, SWITCH_OPTION_NONE yields.
    raw(libsystem, "_thread_switch", [](CpuState& s, GuestMemory&) {
        const auto option = static_cast<std::uint32_t>(s.x[1]);
        const auto time = static_cast<std::uint32_t>(s.x[2]);
        if (option == 1 || option == 2) std::this_thread::sleep_for(std::chrono::milliseconds(std::min<std::uint32_t>(time, 60000)));
        else std::this_thread::yield();
        s.x[0] = kern_success;
    });
    // boolean_t swtch_pri(int pri), boolean_t swtch(void): the Mach yield traps. Their result
    // says whether the caller should yield again because other threads want the CPU; the
    // host does not tell, so it is FALSE (callers use it only as a spin-loop hint).
    for (const auto* name : {"_swtch_pri", "_swtch"})
        raw(libsystem, name, [](CpuState& s, GuestMemory&) { std::this_thread::yield(); s.x[0] = 0; });

    // VM: the mach_vm_* and vm_* names share implementations (identical ABI on arm64, where
    // vm_address_t and vm_size_t are 64-bit).
    for (const auto& [alias, target] : std::array<std::pair<const char*, const char*>, 7>{{
             {"_mach_vm_map", "_vm_map"}, {"_mach_vm_remap", "_vm_remap"}, {"_vm_region_64", "_mach_vm_region"},
             {"_mach_vm_allocate", "_vm_allocate"}, {"_mach_vm_deallocate", "_vm_deallocate"}, {"_mach_vm_protect", "_vm_protect"},
             {"_vm_region", "_mach_vm_region"}}}) {
        if (has(libsystem, alias)) continue;
        if (const auto found = process.resolve(libsystem, target))
            process.install_export(std::string(libsystem), alias, {found->address, ExportKind::function});
    }
    // mach_vm_read(task, address, size, *data, *count): a copy in new memory.
    raw(libsystem, "_mach_vm_read", [this](CpuState& s, GuestMemory& m) {
        if (static_cast<std::uint32_t>(s.x[0]) != task_self()) { s.x[0] = kern_invalid_argument; return; }
        const auto source = s.x[1], size = s.x[2];
        if (!s.x[3] || !s.x[4] || size > 0xffffffffULL) { s.x[0] = kern_invalid_argument; return; }
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
        try { if (size) m.read_bytes(source, bytes); } catch (const std::exception&) { s.x[0] = kern_invalid_address; return; }
        // VM_FLAGS_ANYWHERE makes the address cell output-only. Let vm_allocate
        // validate and populate the caller's cell instead of leaking a guest
        // scratch allocation on every read.
        const auto result = call(libsystem, "_vm_allocate", {task_self(), s.x[3], size, 1});
        if (result != 0) { s.x[0] = result; return; }
        const auto copy = m.read64(s.x[3]);
        try {
            if (size) m.write_bytes(copy, bytes);
            m.write32(s.x[4], static_cast<std::uint32_t>(size));
        } catch (const std::exception&) {
            if (copy) static_cast<void>(call(libsystem, "_vm_deallocate", {task_self(), copy, size}));
            m.write64(s.x[3], 0);
            s.x[0] = kern_invalid_address;
            return;
        }
        s.x[0] = kern_success;
    });
    // (mach_)vm_read_overwrite(task, address, size, data, *outsize): a copy into the caller's
    // buffer; this task only, KERN_INVALID_ADDRESS when the source is not readable.
    for (const auto* name : {"_vm_read_overwrite", "_mach_vm_read_overwrite"})
        raw(libsystem, name, [this](CpuState& s, GuestMemory& m) {
            if (static_cast<std::uint32_t>(s.x[0]) != task_self()) { s.x[0] = kern_invalid_argument; return; }
            const auto source = s.x[1], size = s.x[2], target = s.x[3];
            if ((size && !target) || size > 0xffffffffULL) { s.x[0] = kern_invalid_argument; return; }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
            try { if (size) m.read_bytes(source, bytes); } catch (const std::exception&) { s.x[0] = kern_invalid_address; return; }
            try { if (size) m.write_bytes(target, bytes); } catch (const std::exception&) { s.x[0] = kern_invalid_address; return; }
            if (s.x[4]) m.write64(s.x[4], size);
            s.x[0] = kern_success;
        });
    // vm_read is mach_vm_read (registered just above).
    if (const auto found = process.resolve(libsystem, "_mach_vm_read"); found && !has(libsystem, "_vm_read"))
        process.install_export(std::string(libsystem), "_vm_read", {found->address, ExportKind::function});
    // (mach_)vm_write(task, address, data, count) and (mach_)vm_copy(task, source, size, dest):
    // copies within this task; KERN_INVALID_ADDRESS when a range is not accessible.
    for (const auto* name : {"_vm_write", "_mach_vm_write"})
        raw(libsystem, name, [this](CpuState& s, GuestMemory& m) {
            if (static_cast<std::uint32_t>(s.x[0]) != task_self()) { s.x[0] = kern_invalid_argument; return; }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(static_cast<std::uint32_t>(s.x[3])));
            try { if (!bytes.empty()) { m.read_bytes(s.x[2], bytes); m.write_bytes(s.x[1], bytes); } }
            catch (const std::exception&) { s.x[0] = kern_invalid_address; return; }
            s.x[0] = kern_success;
        });
    for (const auto* name : {"_vm_copy", "_mach_vm_copy"})
        raw(libsystem, name, [this](CpuState& s, GuestMemory& m) {
            if (static_cast<std::uint32_t>(s.x[0]) != task_self() || s.x[2] > 0xffffffffULL) { s.x[0] = kern_invalid_argument; return; }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(s.x[2]));
            try { if (!bytes.empty()) { m.read_bytes(s.x[1], bytes); m.write_bytes(s.x[3], bytes); } }
            catch (const std::exception&) { s.x[0] = kern_invalid_address; return; }
            s.x[0] = kern_success;
        });
    // (mach_)vm_inherit(task, address, size, inheritance): fork children get copies of this
    // task's memory (VM_INHERIT_COPY 1); sharing (0) or omitting (2) a range is not supported.
    for (const auto* name : {"_vm_inherit", "_mach_vm_inherit"})
        raw(libsystem, name, [this](CpuState& s, GuestMemory&) {
            if (static_cast<std::uint32_t>(s.x[0]) != task_self()) { s.x[0] = kern_invalid_argument; return; }
            const auto inheritance = static_cast<std::uint32_t>(s.x[3]);
            s.x[0] = inheritance == 1 ? kern_success : inheritance <= 2 ? kern_not_supported : kern_invalid_argument;
        });
    // (mach_)vm_msync(task, address, size, flags): msync(2) of the range (VM_SYNC_ASYNCHRONOUS
    // 0x1 -> MS_ASYNC, else MS_SYNC; VM_SYNC_INVALIDATE 0x4 -> MS_INVALIDATE).
    for (const auto* name : {"_vm_msync", "_mach_vm_msync"})
        raw(libsystem, name, [this](CpuState& s, GuestMemory&) {
            if (static_cast<std::uint32_t>(s.x[0]) != task_self()) { s.x[0] = kern_invalid_argument; return; }
            const auto flags = static_cast<std::uint32_t>(s.x[3]);
            const std::uint64_t mode = ((flags & 1) ? 0x1 : 0x10) | ((flags & 4) ? 0x2 : 0);
            const auto page = s.x[1] & ~0x3fffULL, size = s.x[2] + (s.x[1] - page);
            s.x[0] = static_cast<std::int32_t>(call(libsystem, "_msync", {page, size, mode})) == 0 ? kern_success : kern_invalid_address;
        });
    // vm_kernel_page_size / _mask / _shift: the kernel's pages are 16 KiB too.
    {
        const std::array<std::uint8_t, 8> size{0, 0x40, 0, 0, 0, 0, 0, 0}, mask{0xff, 0x3f, 0, 0, 0, 0, 0, 0};
        const std::array<std::uint8_t, 4> shift{14, 0, 0, 0};
        data(libsystem, "_vm_kernel_page_size", size, 8);
        data(libsystem, "_vm_kernel_page_mask", mask, 8);
        data(libsystem, "_vm_kernel_page_shift", shift, 4);
    }
    // host_page_size(host, vm_size_t*): 16 KiB.
    raw(libsystem, "_host_page_size", [](CpuState& s, GuestMemory& m) {
        if (!s.x[1]) { s.x[0] = kern_invalid_argument; return; }
        m.write64(s.x[1], 16384); s.x[0] = kern_success;
    });
    // host_self is mach_host_self; the privileged host port needs root (MACH_PORT_NULL).
    if (const auto found = process.resolve(libsystem, "_mach_host_self"); found && !has(libsystem, "_host_self"))
        process.install_export(std::string(libsystem), "_host_self", {found->address, ExportKind::function});
    raw(libsystem, "_host_priv_self", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    // mach_approximate_time / mach_continuous_approximate_time are the exact clocks here.
    for (const auto& [alias, target] : std::array<std::pair<const char*, const char*>, 2>{{
             {"_mach_approximate_time", "_mach_absolute_time"}, {"_mach_continuous_approximate_time", "_mach_continuous_time"}}})
        if (const auto found = process.resolve(libsystem, target); found && !has(libsystem, alias))
            process.install_export(std::string(libsystem), alias, {found->address, ExportKind::function});
    // kern_return_t mach_get_times(uint64_t* absolute, uint64_t* continuous, struct timespec* now)
    raw(libsystem, "_mach_get_times", [this](CpuState& s, GuestMemory& m) {
        if (s.x[0]) m.write64(s.x[0], call(libsystem, "_mach_absolute_time", {}));
        if (s.x[1]) m.write64(s.x[1], call(libsystem, "_mach_continuous_time", {}));
        if (s.x[2]) static_cast<void>(call(libsystem, "_clock_gettime", {0, s.x[2]}));
        s.x[0] = kern_success;
    });
    // Mach threads without pthreads, and ending another thread, are not supported.
    for (const auto* name : {"_thread_create", "_thread_create_running", "_thread_terminate"})
        failure(libsystem, name, kern_not_supported);
    // semaphore_wait_signal(wait, signal): signals one semaphore, then waits on the other.
    raw(libsystem, "_semaphore_wait_signal", [this](CpuState& s, GuestMemory&) {
        const auto signaled = call(libsystem, "_semaphore_signal", {s.x[1]});
        s.x[0] = signaled != kern_success ? signaled : call(libsystem, "_semaphore_wait", {s.x[0]});
    });
    // vm_page_mask / vm_page_shift: arm64 Darwin pages are 16 KiB (vm_page_size).
    const std::array<std::uint8_t, 8> mask{0xff, 0x3f, 0, 0, 0, 0, 0, 0};
    data(libsystem, "_vm_page_mask", mask, 8);
    const std::array<std::uint8_t, 4> shift{14, 0, 0, 0};
    data(libsystem, "_vm_page_shift", shift, 4);
    // host_statistics64(host, flavor, info, *count): HOST_VM_INFO64 from the host's memory status.
    raw(libsystem, "_host_statistics64", [](CpuState& s, GuestMemory& m) {
        constexpr std::uint32_t vm_info64_count = 38;
        if (static_cast<std::uint32_t>(s.x[1]) != 4) { s.x[0] = kern_invalid_argument; return; }
        if (!s.x[2] || !s.x[3]) { s.x[0] = kern_invalid_argument; return; }
        if (m.read32(s.x[3]) < vm_info64_count) { s.x[0] = kern_failure; return; }
        std::uint64_t total = 0, available = 0;
        if (const auto memory = host::system::memory()) { total = memory->physical; available = memory->available; }
        constexpr std::uint64_t page = 16384;
        std::vector<std::uint8_t> block(vm_info64_count * 4, 0);
        const auto put32 = [&](std::size_t offset, std::uint64_t value) {
            const auto word = static_cast<std::uint32_t>(std::min<std::uint64_t>(value, 0xffffffffULL));
            std::memcpy(block.data() + offset, &word, 4);
        };
        put32(0, available / page);                       // free_count
        put32(4, (total - std::min(total, available)) / page);   // active_count (in use)
        put32(140, (total - std::min(total, available)) / page); // internal_page_count
        m.write_bytes(s.x[2], block);
        m.write32(s.x[3], vm_info64_count);
        s.x[0] = kern_success;
    });
    // Malloc zones: malloc/malloc_zones.cpp (core).
    // libbsm: audit_token_t (8 x uint32, passed by reference); val[5] is the pid.
    raw(libbsm, "_audit_token_to_pid", [](CpuState& s, GuestMemory& m) { s.x[0] = m.read32(s.x[0] + 20); });
}

void Machsys::install_launchd() {
    // bootstrap_port, bootstrap_look_up and bootstrap_check_in: mach/mach_exports.cpp
    // (gui::install_chrome_support, before this).
    raw(libsystem, "_bootstrap_strerror", [this](CpuState& s, GuestMemory&) {
        static const std::map<std::int32_t, std::string_view> texts{
            {1100, "Permission denied"}, {1101, "Service name already exists"}, {1102, "Unknown service name"},
            {1103, "Service already active"}, {1104, "Too many lookups were requested in one request"},
            {1105, "Out of memory"}, {1106, "No children"}};
        const auto code = static_cast<std::int32_t>(s.x[0]);
        const auto found = texts.find(code);
        std::string text = found != texts.end() ? std::string(found->second) : code == 0 ? "Success" : "Unknown error";
        std::lock_guard lock(mutex);
        static std::map<std::string, Address> cache;
        auto& slot = cache[text];
        if (!slot) slot = cstring(text);
        s.x[0] = slot;
    });
    // launch_msg: only the CheckIn request, and only in a job of the session
    // launchd (darwin/launchd/): its Label, its Sockets (fd nodes) and its
    // MachServices (receive rights, checked in here). Any other request, or a
    // process the session launchd did not start, fails with ENOTSUP as before.
    raw(libsystem, "_launch_msg", [this](CpuState& s, GuestMemory& m) {
        const auto request = s.x[0];
        bool check_in = false;
        {
            std::lock_guard lock(mutex);
            const auto found = launch.find(request);
            check_in = found != launch.end() && found->second.type == launch_string && found->second.text == "CheckIn";
        }
        const auto job = check_in ? launchd::check_in_job() : std::nullopt;
        if (!job) { set_errno(e_notsup); s.x[0] = 0; return; }
        const auto string_node = [this](const std::string& text) { LaunchNode node; node.type = launch_string; node.text = text; return new_node(std::move(node)); };
        LaunchNode sockets;
        sockets.type = launch_dictionary;
        for (const auto& [key, fd] : job->sockets) {
            auto at = std::find_if(sockets.dict.begin(), sockets.dict.end(), [&](const auto& item) { return item.first == key; });
            if (at == sockets.dict.end()) {
                LaunchNode list;
                list.type = launch_array;
                sockets.dict.emplace_back(key, new_node(std::move(list)));
                at = sockets.dict.end() - 1;
            }
            LaunchNode descriptor;
            descriptor.type = launch_fd;
            descriptor.integer = fd;
            const auto child = new_node(std::move(descriptor));
            with_node(at->second, [&](LaunchNode& list) { list.array.push_back(child); return 0; });
        }
        LaunchNode services;
        services.type = launch_dictionary;
        const auto bootstrap = process.resolve(libsystem, "_bootstrap_port");
        const auto bootstrap_port = bootstrap ? m.read32(bootstrap->address) : 0;
        const auto cell = malloc(8);
        for (const auto& service : job->services) {
            m.write32(cell, 0);
            const auto name = cstring(service);
            const auto status = call(libsystem, "_bootstrap_check_in", {bootstrap_port, name, cell});
            if (status != 0) continue;
            LaunchNode port;
            port.type = launch_machport;
            port.integer = m.read32(cell);
            services.dict.emplace_back(service, new_node(std::move(port)));
        }
        free(cell);
        LaunchNode reply;
        reply.type = launch_dictionary;
        reply.dict.emplace_back("Label", string_node(job->label));
        if (!sockets.dict.empty()) reply.dict.emplace_back("Sockets", new_node(std::move(sockets)));
        if (!services.dict.empty()) reply.dict.emplace_back("MachServices", new_node(std::move(services)));
        s.x[0] = new_node(std::move(reply));
    });
    // launch_data_new_fd / get_fd, launch_data_new_machport / get_machport (the CheckIn reply's leaves).
    raw(libsystem, "_launch_data_new_fd", [this](CpuState& s, GuestMemory&) {
        LaunchNode node; node.type = launch_fd; node.integer = static_cast<std::int32_t>(s.x[0]); s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_get_fd", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint32_t>(with_node(s.x[0], [](LaunchNode& n) { return n.type == launch_fd ? n.integer : -1; }));
    });
    raw(libsystem, "_launch_data_new_machport", [this](CpuState& s, GuestMemory&) {
        LaunchNode node; node.type = launch_machport; node.integer = static_cast<std::uint32_t>(s.x[0]); s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_get_machport", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint32_t>(with_node(s.x[0], [](LaunchNode& n) { return n.type == launch_machport ? n.integer : 0; }));
    });
    // launch_data_t containers (real).
    raw(libsystem, "_launch_data_alloc", [this](CpuState& s, GuestMemory&) {
        LaunchNode node;
        node.type = static_cast<std::uint32_t>(s.x[0]);
        s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_free", [this](CpuState& s, GuestMemory&) { free_node(s.x[0]); });
    raw(libsystem, "_launch_data_get_type", [this](CpuState& s, GuestMemory&) {
        s.x[0] = with_node(s.x[0], [](LaunchNode& n) { return std::uint64_t{n.type}; });
    });
    raw(libsystem, "_launch_data_new_bool", [this](CpuState& s, GuestMemory&) {
        LaunchNode node; node.type = launch_bool; node.boolean = (s.x[0] & 0xff) != 0; s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_new_integer", [this](CpuState& s, GuestMemory&) {
        LaunchNode node; node.type = launch_integer; node.integer = static_cast<std::int64_t>(s.x[0]); s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_new_real", [this](CpuState& s, GuestMemory&) {
        LaunchNode node; node.type = launch_real; node.real = fill::real(s, 0); s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_new_string", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        LaunchNode node; node.type = launch_string; node.text = read_cstring(m, s.x[0]); s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_new_opaque", [this](CpuState& s, GuestMemory& m) {
        LaunchNode node; node.type = launch_opaque;
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(std::min<std::uint64_t>(s.x[1], 1 << 24)));
        if (!bytes.empty()) m.read_bytes(s.x[0], bytes);
        node.text.assign(bytes.begin(), bytes.end());
        s.x[0] = new_node(std::move(node));
    });
    raw(libsystem, "_launch_data_get_integer", [this](CpuState& s, GuestMemory&) {
        s.x[0] = with_node(s.x[0], [](LaunchNode& n) { return static_cast<std::uint64_t>(n.integer); });
    });
    raw(libsystem, "_launch_data_get_errno", [this](CpuState& s, GuestMemory&) {
        s.x[0] = with_node(s.x[0], [](LaunchNode& n) { return static_cast<std::uint64_t>(n.type == launch_errno ? n.integer : 0); });
    });
    raw(libsystem, "_launch_data_dict_insert", [this](CpuState& s, GuestMemory& m) {
        // (dict, obj, key): the dictionary takes ownership of obj.
        const auto key = read_cstring(m, s.x[2]);
        Address replaced{};
        const bool ok = with_node(s.x[0], [&](LaunchNode& n) {
            if (n.type != launch_dictionary || !s.x[1]) return false;
            for (auto& [name, child] : n.dict) if (name == key) { replaced = child; child = s.x[1]; return true; }
            n.dict.emplace_back(key, s.x[1]);
            return true;
        });
        if (replaced) free_node(replaced);
        s.x[0] = ok;
    });
    raw(libsystem, "_launch_data_dict_lookup", [this](CpuState& s, GuestMemory& m) {
        const auto key = read_cstring(m, s.x[1]);
        s.x[0] = with_node(s.x[0], [&](LaunchNode& n) -> Address {
            if (n.type != launch_dictionary) return 0;
            for (const auto& [name, child] : n.dict) if (name == key) return child;
            return 0;
        });
    });
    raw(libsystem, "_launch_data_array_get_count", [this](CpuState& s, GuestMemory&) {
        s.x[0] = with_node(s.x[0], [](LaunchNode& n) { return n.type == launch_array ? std::uint64_t{n.array.size()} : 0; });
    });
    raw(libsystem, "_launch_data_array_get_index", [this](CpuState& s, GuestMemory&) {
        const auto index = s.x[1];
        s.x[0] = with_node(s.x[0], [&](LaunchNode& n) -> Address {
            return n.type == launch_array && index < n.array.size() ? n.array[static_cast<std::size_t>(index)] : 0;
        });
    });
    raw(libsystem, "_launch_data_array_set_index", [this](CpuState& s, GuestMemory&) {
        // (array, obj, index): the array takes ownership of obj.
        const auto index = s.x[2];
        Address replaced{};
        const bool ok = with_node(s.x[0], [&](LaunchNode& n) {
            if (n.type != launch_array || !s.x[1] || index > 1'000'000) return false;
            if (n.array.size() <= index) n.array.resize(static_cast<std::size_t>(index) + 1, 0);
            replaced = n.array[static_cast<std::size_t>(index)];
            n.array[static_cast<std::size_t>(index)] = s.x[1];
            return true;
        });
        if (replaced) free_node(replaced);
        s.x[0] = ok;
    });

    // notify_register_dispatch, notify_register_file_descriptor and notify_cancel:
    // mach/notify.cpp (gui::install_chrome_support, before this).
}

void Machsys::install_sandbox() {
    // <sandbox.h> named profiles (character arrays).
    for (const auto& [name, text] : std::array<std::pair<const char*, std::string_view>, 5>{{
             {"_kSBXProfileNoInternet", "no-internet"}, {"_kSBXProfileNoNetwork", "no-network"},
             {"_kSBXProfileNoWrite", "no-write"}, {"_kSBXProfileNoWriteExceptTemporary", "no-write-except-temporary"},
             {"_kSBXProfilePureComputation", "pure-computation"}}}) {
        std::vector<std::uint8_t> bytes(text.begin(), text.end());
        bytes.push_back(0);
        data(libsystem, name, bytes, 1);
    }
    // Extension classes (`extern const char *const`).
    if (!has(libsystem, "_APP_SANDBOX_READ")) value(libsystem, "_APP_SANDBOX_READ", cstring("com.apple.app-sandbox.read"));
    if (!has(libsystem, "_APP_SANDBOX_READ_WRITE"))
        value(libsystem, "_APP_SANDBOX_READ_WRITE", cstring("com.apple.app-sandbox.read-write"));
    // The process is not sandboxed: every operation is allowed.
    constant(libsystem, "_sandbox_check", 0);
    const auto refuse = [this](CpuState& s, GuestMemory& m, unsigned error_out) {
        if (error_out != ~0U) {
            const auto out = s.x[error_out];
            if (out) m.write64(out, strdup("Alchemy does not support the macOS sandbox"));
        }
        set_errno(e_notsup);
        s.x[0] = status(-1);
    };
    // sandbox_init(profile, flags, char **errorbuf), sandbox_init_with_parameters(profile, flags, params, errorbuf)
    raw(libsystem, "_sandbox_init", [refuse](CpuState& s, GuestMemory& m) { refuse(s, m, 2); });
    raw(libsystem, "_sandbox_init_with_parameters", [refuse](CpuState& s, GuestMemory& m) { refuse(s, m, 3); });
    raw(libsystem, "_sandbox_free_error", [this](CpuState& s, GuestMemory&) { free(s.x[0]); });
    raw(libsystem, "_sandbox_extension_issue_file", [this](CpuState& s, GuestMemory&) { set_errno(e_notsup); s.x[0] = 0; });
    raw(libsystem, "_sandbox_extension_consume", [this](CpuState& s, GuestMemory&) { set_errno(e_notsup); s.x[0] = status(-1); });
    raw(libsystem, "_sandbox_extension_release", [this](CpuState& s, GuestMemory&) { set_errno(e_inval); s.x[0] = status(-1); });
    // __sandbox_ms(policy, call, arg): the MAC policy syscall.
    raw(libsystem, "___sandbox_ms", [this](CpuState& s, GuestMemory&) { set_errno(78 /* ENOSYS */); s.x[0] = status(-1); });
}

void Machsys::install_libc() {
    // termios: speed_t c_ispeed at 56, c_ospeed at 64 (tcflag_t is unsigned long, cc_t c_cc[20]).
    raw(libsystem, "_cfgetispeed", [](CpuState& s, GuestMemory& m) { s.x[0] = m.read64(s.x[0] + 56); });
    raw(libsystem, "_cfgetospeed", [](CpuState& s, GuestMemory& m) { s.x[0] = m.read64(s.x[0] + 64); });
    raw(libsystem, "_cfsetispeed", [](CpuState& s, GuestMemory& m) { m.write64(s.x[0] + 56, s.x[1]); s.x[0] = 0; });
    raw(libsystem, "_cfsetospeed", [](CpuState& s, GuestMemory& m) { m.write64(s.x[0] + 64, s.x[1]); s.x[0] = 0; });
    // ttyname: libsystem/fs/terminal.cpp.
    // tcdrain: console output is written synchronously, so nothing is pending.
    raw(libsystem, "_tcdrain", [this](CpuState& s, GuestMemory&) {
        if (call(libsystem, "_isatty", {s.x[0]}) == 0) { set_errno(e_notty); s.x[0] = status(-1); return; }
        s.x[0] = 0;
    });
    // tcflush: output is never pending (TCOFLUSH succeeds); discarding unread
    // console input is not supported.
    raw(libsystem, "_tcflush", [this](CpuState& s, GuestMemory&) {
        if (call(libsystem, "_isatty", {s.x[0]}) == 0) { set_errno(e_notty); s.x[0] = status(-1); return; }
        const auto queue = static_cast<std::uint32_t>(s.x[1]);
        if (queue == 2) { s.x[0] = 0; return; }
        set_errno(queue == 1 || queue == 3 ? e_notsup : e_inval);
        s.x[0] = status(-1);
    });
    // tcflow(fd, action): TCOOFF 1, TCOON 2, TCIOFF 3, TCION 4. The console has no flow
    // control to suspend or restart, so a valid action is not supported.
    raw(libsystem, "_tcflow", [this](CpuState& s, GuestMemory&) {
        if (call(libsystem, "_isatty", {s.x[0]}) == 0) { set_errno(e_notty); s.x[0] = status(-1); return; }
        const auto action = static_cast<std::uint32_t>(s.x[1]);
        set_errno(action >= 1 && action <= 4 ? e_notsup : e_inval);
        s.x[0] = status(-1);
    });
    // tcsendbreak(fd, duration): a console is not a serial line; there is no break to send.
    raw(libsystem, "_tcsendbreak", [this](CpuState& s, GuestMemory&) {
        if (call(libsystem, "_isatty", {s.x[0]}) == 0) { set_errno(e_notty); s.x[0] = status(-1); return; }
        set_errno(e_notsup);
        s.x[0] = status(-1);
    });
    // tcgetsid(fd): the session of the terminal, which is this process's controlling terminal.
    raw(libsystem, "_tcgetsid", [this](CpuState& s, GuestMemory&) {
        if (call(libsystem, "_isatty", {s.x[0]}) == 0) { set_errno(e_notty); s.x[0] = status(-1); return; }
        s.x[0] = call(libsystem, "_getsid", {0});
    });
    // creat(path, mode) = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode) (mode is variadic).
    raw(libsystem, "_creat", [this](CpuState& s, GuestMemory&) {
        CallRegs registers{};
        registers.x[0] = s.x[0];
        registers.x[1] = 0x1 | 0x200 | 0x400;
        registers.push_variadic(static_cast<std::uint64_t>(static_cast<std::uint16_t>(s.x[1])));
        s.x[0] = call_regs(libsystem, "_open", registers).x0;
    });
    // devname: no /dev entries are modelled.
    constant(libsystem, "_devname", 0);
    // fgetln(FILE*, size_t *len): a line (with its newline, not terminated)
    // in a per-stream buffer valid until the next call on that stream.
    raw(libsystem, "_fgetln", [this](CpuState& s, GuestMemory& m) {
        const auto stream = s.x[0];
        std::pair<Address, Address> slots;
        {
            std::lock_guard lock(mutex);
            auto& entry = lines[stream];
            if (!entry.first) {
                entry.first = process.allocate_guest(8);
                entry.second = process.allocate_guest(8);
                process.main_engine().write64(entry.first, 0);
                process.main_engine().write64(entry.second, 0);
            }
            slots = entry;
        }
        const auto length = static_cast<std::int64_t>(call(libsystem, "_getline", {slots.first, slots.second, stream}));
        if (length <= 0) { if (s.x[1]) m.write64(s.x[1], 0); s.x[0] = 0; return; }
        if (s.x[1]) m.write64(s.x[1], static_cast<std::uint64_t>(length));
        s.x[0] = m.read64(slots.first);
    });
    raw(libsystem, "_getdtablesize", [this](CpuState& s, GuestMemory&) {
        s.x[0] = call(libsystem, "_sysconf", {5});   // _SC_OPEN_MAX
    });
    // Groups: the user's own primary group (named after the user) and wheel.
    raw(libsystem, "_getgrgid", [this](CpuState& s, GuestMemory&) { s.x[0] = group(static_cast<std::uint32_t>(s.x[0]), {}); });
    raw(libsystem, "_getgrnam", [this](CpuState& s, GuestMemory& m) { s.x[0] = group(std::nullopt, read_cstring(m, s.x[0])); });
    // getgrent/setgrent/endgrent walk the same database: the user's group, then wheel.
    raw(libsystem, "_getgrent", [this](CpuState& s, GuestMemory&) {
        std::size_t index;
        { std::lock_guard lock(mutex); index = group_cursor; if (index < 2) ++group_cursor; }
        s.x[0] = index == 0 ? group(static_cast<std::uint32_t>(call(libsystem, "_getgid", {})), {}) : index == 1 ? group(0, {}) : 0;
    });
    raw(libsystem, "_setgrent", [this](CpuState&, GuestMemory&) { std::lock_guard lock(mutex); group_cursor = 0; });
    raw(libsystem, "_endgrent", [this](CpuState&, GuestMemory&) { std::lock_guard lock(mutex); group_cursor = 0; });
    // int setgroupent(int stayopen): rewinds as setgrent; 1 (the database is always open).
    raw(libsystem, "_setgroupent", [this](CpuState& s, GuestMemory&) { { std::lock_guard lock(mutex); group_cursor = 0; } s.x[0] = 1; });
    // getpeereid(fd, uid*, gid*): every Alchemy process runs as the same user.
    raw(libsystem, "_getpeereid", [this](CpuState& s, GuestMemory& m) {
        const auto info = process.allocate_guest(144);
        if (static_cast<std::int32_t>(call(libsystem, "_fstat", {s.x[0], info})) != 0) { s.x[0] = status(-1); return; }
        if ((read16(m, info + 4) & 0170000) != 0140000) { set_errno(e_notsock); s.x[0] = status(-1); return; }
        if (s.x[1]) m.write32(s.x[1], static_cast<std::uint32_t>(call(libsystem, "_getuid", {})));
        if (s.x[2]) m.write32(s.x[2], static_cast<std::uint32_t>(call(libsystem, "_getgid", {})));
        s.x[0] = 0;
    });
    // Guarded descriptors (<sys/guarded.h>): guards are tracked here; a
    // guarded close checks the guard before closing.
    raw(libsystem, "_change_fdguard_np", [this](CpuState& s, GuestMemory& m) {
        // (fd, const guardid_t *guard, guardflags, const guardid_t *nguard, nguardflags, int *fdflagsp)
        const auto fd = guest_int(s.x[0]);
        if (fd < 0) { set_errno(e_badf); s.x[0] = status(-1); return; }
        std::lock_guard lock(mutex);
        const auto found = guards.find(fd);
        if (found != guards.end()) {
            if (!s.x[1] || m.read64(s.x[1]) != found->second) { set_errno(e_perm); s.x[0] = status(-1); return; }
        } else if (s.x[1]) {
            set_errno(e_inval); s.x[0] = status(-1); return;
        }
        if (s.x[3]) guards[fd] = m.read64(s.x[3]);
        else guards.erase(fd);
        s.x[0] = 0;
    });
    raw(libsystem, "_guarded_close_np", [this](CpuState& s, GuestMemory& m) {
        const auto fd = guest_int(s.x[0]);
        {
            std::lock_guard lock(mutex);
            const auto found = guards.find(fd);
            if (found == guards.end()) { set_errno(e_inval); s.x[0] = status(-1); return; }
            if (!s.x[1] || m.read64(s.x[1]) != found->second) { set_errno(e_perm); s.x[0] = status(-1); return; }
            guards.erase(found);
        }
        s.x[0] = call(libsystem, "_close", {s.x[0]});
    });
    // Mach-O section lookups in a mapped image header.
    const auto find_section = [](GuestMemory& m, Address header, const std::string& segment, const std::string& section) -> Address {
        if (!header || m.read32(header) != 0xfeedfacfU) return 0;
        const auto commands = m.read32(header + 16);
        auto cursor = header + 32;
        for (std::uint32_t index = 0; index < commands && index < 4096; ++index) {
            const auto command = m.read32(cursor), size = m.read32(cursor + 4);
            if (size < 8) return 0;
            if (command == 0x19) {
                std::array<std::uint8_t, 16> name{};
                m.read_bytes(cursor + 8, name);
                if (std::string(reinterpret_cast<const char*>(name.data()), strnlen(reinterpret_cast<const char*>(name.data()), 16)) == segment) {
                    const auto sections = m.read32(cursor + 64);
                    for (std::uint32_t at = 0; at < sections; ++at) {
                        const auto entry = cursor + 72 + at * 80ULL;
                        m.read_bytes(entry, name);
                        if (std::string(reinterpret_cast<const char*>(name.data()), strnlen(reinterpret_cast<const char*>(name.data()), 16)) == section)
                            return entry;
                    }
                }
            }
            cursor += size;
        }
        return 0;
    };
    raw(libsystem, "_getsectbynamefromheader_64", [this, find_section](CpuState& s, GuestMemory& m) {
        s.x[0] = find_section(m, s.x[0], read_cstring(m, s.x[1], 17), read_cstring(m, s.x[2], 17));
    });
    // getsectdata(segment, section, size*): the main executable's section
    // (dyld's image 0), unslid as Darwin returns it.
    raw(libsystem, "_getsectdata", [this, find_section](CpuState& s, GuestMemory& m) {
        const auto header = call(libsystem, "__dyld_get_image_header", {0});
        const auto entry = find_section(m, header, read_cstring(m, s.x[0], 17), read_cstring(m, s.x[1], 17));
        if (!entry) { if (s.x[2]) m.write64(s.x[2], 0); s.x[0] = 0; return; }
        if (s.x[2]) m.write64(s.x[2], m.read64(entry + 40));
        s.x[0] = m.read64(entry + 32);
    });
    raw(libsystem, "_getsectdatafromheader_64", [this, find_section](CpuState& s, GuestMemory& m) {
        const auto entry = find_section(m, s.x[0], read_cstring(m, s.x[1], 17), read_cstring(m, s.x[2], 17));
        if (!entry) { if (s.x[3]) m.write64(s.x[3], 0); s.x[0] = 0; return; }
        if (s.x[3]) m.write64(s.x[3], m.read64(entry + 40));
        s.x[0] = m.read64(entry + 32);   // the unslid section address, as Darwin returns it
    });
    // The segment_command_64 named `segment` in a mapped image header, or 0.
    const auto find_segment = [](GuestMemory& m, Address header, const std::string& segment) -> Address {
        if (!header || m.read32(header) != 0xfeedfacfU) return 0;
        const auto commands = m.read32(header + 16);
        auto cursor = header + 32;
        for (std::uint32_t index = 0; index < commands; ++index) {
            const auto command = m.read32(cursor), size = m.read32(cursor + 4);
            if (size < 8) return 0;
            if (command == 0x19) {
                std::array<std::uint8_t, 16> name{};
                m.read_bytes(cursor + 8, name);
                if (std::string(reinterpret_cast<const char*>(name.data()), strnlen(reinterpret_cast<const char*>(name.data()), 16)) == segment)
                    return cursor;
            }
            cursor += size;
        }
        return 0;
    };
    // getsectbyname(segment, section) / getsegbyname(segment): the main executable's (dyld's image 0)
    // section_64 / segment_command_64, in its mapped header; getsegbynamefromheader_64 for any header.
    raw(libsystem, "_getsectbyname", [this, find_section](CpuState& s, GuestMemory& m) {
        s.x[0] = find_section(m, call(libsystem, "__dyld_get_image_header", {0}), read_cstring(m, s.x[0], 17), read_cstring(m, s.x[1], 17));
    });
    raw(libsystem, "_getsegbyname", [this, find_segment](CpuState& s, GuestMemory& m) {
        s.x[0] = find_segment(m, call(libsystem, "__dyld_get_image_header", {0}), read_cstring(m, s.x[0], 17));
    });
    raw(libsystem, "_getsegbynamefromheader_64", [this, find_segment](CpuState& s, GuestMemory& m) {
        s.x[0] = find_segment(m, s.x[0], read_cstring(m, s.x[1], 17));
    });
    // get_etext / get_edata / get_end (end(3)): the first unslid address after the main
    // executable's __TEXT,__text, __DATA,__data and __DATA segment; 0 when it has none.
    const auto section_end = [this, find_section](GuestMemory& m, const char* segment, const char* section) -> Address {
        const auto entry = find_section(m, call(libsystem, "__dyld_get_image_header", {0}), segment, section);
        return entry ? m.read64(entry + 32) + m.read64(entry + 40) : 0;
    };
    raw(libsystem, "_get_etext", [section_end](CpuState& s, GuestMemory& m) { s.x[0] = section_end(m, "__TEXT", "__text"); });
    raw(libsystem, "_get_edata", [section_end](CpuState& s, GuestMemory& m) { s.x[0] = section_end(m, "__DATA", "__data"); });
    raw(libsystem, "_get_end", [this, find_segment](CpuState& s, GuestMemory& m) {
        const auto segment = find_segment(m, call(libsystem, "__dyld_get_image_header", {0}), "__DATA");
        s.x[0] = segment ? m.read64(segment + 24) + m.read64(segment + 32) : 0;
    });
    // <mach-o/arch.h>: NXArchInfo {name, cputype, cpusubtype, byteorder, description} (32 bytes), from a
    // table in guest memory built on first use, with the names and numbers of Apple's open-source cctools
    // (families first, so CPU_SUBTYPE_MULTIPLE finds the general entry). byteorder: 1 little, 2 big.
    struct ArchEntry { std::string_view name; std::int32_t type, subtype; std::uint32_t order; std::string_view description; };
    static constexpr std::array<ArchEntry, 19> arch_entries{{
        {"i386", 7, 3, 1, "Intel 80x86"}, {"x86_64", 0x01000007, 3, 1, "Intel x86-64"},
        {"x86_64h", 0x01000007, 8, 1, "Intel x86-64h Haswell"}, {"ppc", 18, 0, 2, "PowerPC"},
        {"ppc64", 0x01000012, 0, 2, "PowerPC 64-bit"}, {"arm", 12, 0, 1, "ARM"}, {"arm64", 0x0100000c, 0, 1, "ARM64"},
        {"arm64_32", 0x0200000c, 1, 1, "arm64_32_v8"}, {"any", -1, -1, 0, "Architecture Independent"},
        {"little", -1, 0, 1, "Little Endian"}, {"big", -1, 1, 2, "Big Endian"},
        {"armv6", 12, 6, 1, "arm v6"}, {"armv7", 12, 9, 1, "arm v7"}, {"armv7s", 12, 11, 1, "arm v7s"},
        {"armv7k", 12, 12, 1, "arm v7k"}, {"armv7m", 12, 15, 1, "arm v7m"}, {"armv7em", 12, 16, 1, "arm v7em"},
        {"arm64v8", 0x0100000c, 1, 1, "arm64v8"}, {"arm64e", 0x0100000c, 2, 1, "arm64e"},
    }};
    const auto arch_state = std::make_shared<std::pair<std::once_flag, Address>>();
    const auto arch_entry = [this, arch_state](GuestMemory& m, std::size_t index) -> Address {
        std::call_once(arch_state->first, [&] {
            std::uint64_t size = arch_entries.size() * 32;
            for (const auto& entry : arch_entries) size += entry.name.size() + entry.description.size() + 2;
            const auto table = process.allocate_guest(size, 16);
            auto strings = table + arch_entries.size() * 32;
            const auto text = [&m, &strings](std::string_view value) {
                const auto at = strings;
                m.write_bytes(at, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
                m.write8(at + value.size(), 0);
                strings += value.size() + 1;
                return at;
            };
            for (std::size_t at = 0; at < arch_entries.size(); ++at) {
                const auto& entry = arch_entries[at];
                const auto record = table + at * 32;
                m.write64(record, text(entry.name));
                m.write32(record + 8, static_cast<std::uint32_t>(entry.type));
                m.write32(record + 12, static_cast<std::uint32_t>(entry.subtype));
                m.write32(record + 16, entry.order);
                m.write32(record + 20, 0);
                m.write64(record + 24, text(entry.description));
            }
            arch_state->second = table;
        });
        return arch_state->second + index * 32;
    };
    // NXGetLocalArchInfo: this machine is arm64 (no pointer authentication, so not arm64e).
    raw(libsystem, "_NXGetLocalArchInfo", [arch_entry](CpuState& s, GuestMemory& m) { s.x[0] = arch_entry(m, 6); });
    raw(libsystem, "_NXGetArchInfoFromName", [this, arch_entry](CpuState& s, GuestMemory& m) {
        const auto name = read_cstring(m, s.x[0], 64);
        s.x[0] = 0;
        for (std::size_t at = 0; at < arch_entries.size(); ++at)
            if (arch_entries[at].name == name) { s.x[0] = arch_entry(m, at); return; }
    });
    // NXGetArchInfoFromCpuType(cputype, cpusubtype): the entry of that type whose subtype matches without
    // its capability bits (CPU_SUBTYPE_MASK), or the type's first entry for CPU_SUBTYPE_MULTIPLE (-1);
    // NULL for a subtype the table does not know.
    raw(libsystem, "_NXGetArchInfoFromCpuType", [arch_entry](CpuState& s, GuestMemory& m) {
        const auto type = static_cast<std::int32_t>(s.x[0]), subtype = static_cast<std::int32_t>(s.x[1]);
        constexpr std::uint32_t capabilities = 0xff000000U;
        s.x[0] = 0;
        for (std::size_t at = 0; at < arch_entries.size(); ++at) {
            const auto& entry = arch_entries[at];
            if (entry.type == type && (subtype == -1 ||
                    (static_cast<std::uint32_t>(entry.subtype) & ~capabilities) == (static_cast<std::uint32_t>(subtype) & ~capabilities))) {
                s.x[0] = arch_entry(m, at); return;
            }
        }
    });
    // kevent64: DarwinServices (net/sockets.cpp).
    // Generic (libatomic) __atomic_load(size, src, dest, order) and
    // __atomic_store(size, dest, src, order): one lock serializes them, which
    // is the libatomic contract for objects without lock-free access.
    raw(libsystem, "___atomic_load", [this](CpuState& s, GuestMemory& m) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(std::min<std::uint64_t>(s.x[0], 1 << 20)));
        std::lock_guard lock(atomic_mutex);
        if (!bytes.empty()) { m.read_bytes(s.x[1], bytes); m.write_bytes(s.x[2], bytes); }
    });
    raw(libsystem, "___atomic_store", [this](CpuState& s, GuestMemory& m) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(std::min<std::uint64_t>(s.x[0], 1 << 20)));
        std::lock_guard lock(atomic_mutex);
        if (!bytes.empty()) { m.read_bytes(s.x[2], bytes); m.write_bytes(s.x[1], bytes); }
    });
    // in6addr_loopback (::1).
    std::array<std::uint8_t, 16> loopback{};
    loopback[15] = 1;
    data(libsystem, "_in6addr_loopback", loopback, 4);
    // pthread_stack_frame_decode_np(frame, *return_address): arm64 frame
    // records are {previous fp, lr}; pointer authentication bits are stripped.
    raw(libsystem, "_pthread_stack_frame_decode_np", [](CpuState& s, GuestMemory& m) {
        const auto frame = s.x[0];
        if (!frame) { if (s.x[1]) m.write64(s.x[1], 0); s.x[0] = 0; return; }
        if (s.x[1]) m.write64(s.x[1], m.read64(frame + 8) & 0x0000ffffffffffffULL);
        s.x[0] = m.read64(frame);
    });
    // pthread_mutexattr_setpolicy_np: both policies are scheduling hints;
    // Alchemy mutexes wake waiters in arrival order under either.
    // The policy is stored on the attribute (pthread_mutexattr_getpolicy_np
    // reads it back; first-fit, 3, is the default).
    raw(libsystem, "_pthread_mutexattr_setpolicy_np", [this](CpuState& s, GuestMemory&) {
        const auto policy = static_cast<std::uint32_t>(s.x[1]);
        if (!s.x[0] || (policy != 1 && policy != 3)) { s.x[0] = e_inval; return; }
        std::lock_guard lock(mutex);
        mutex_policies[s.x[0]] = policy;
        s.x[0] = 0;
    });
    raw(libsystem, "_pthread_mutexattr_getpolicy_np", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[1]) { s.x[0] = e_inval; return; }
        std::optional<std::uint32_t> stored;
        {
            std::lock_guard lock(mutex);
            if (const auto found = mutex_policies.find(s.x[0]); found != mutex_policies.end())
                stored = found->second;
        }
        std::uint32_t policy = 3;   // _PTHREAD_MUTEX_POLICY_FIRSTFIT
        if (stored) {
            policy = *stored;
        } else {
            std::optional<std::string> env;
            if (process.resolve(libsystem, "_getenv")) {
                const auto key = process.allocate_guest(32);
                const std::string_view name = "PTHREAD_MUTEX_DEFAULT_POLICY";
                m.write_bytes(key, {reinterpret_cast<const std::uint8_t*>(name.data()), name.size()});
                m.write8(key + name.size(), 0);
                const auto value = call(libsystem, "_getenv", {key});
                process.release_guest(key);
                if (value) {
                    const auto text = m.read_string(value, 1, 32);
                    env.emplace(text.begin(), text.end());
                }
            } else {
                env = host::process::environment("PTHREAD_MUTEX_DEFAULT_POLICY");
            }
            if (env && *env == "1") policy = 1;   // _PTHREAD_MUTEX_POLICY_FAIRSHARE
        }
        m.write32(s.x[1], policy);
        s.x[0] = 0;
    });
    // PTHREAD_PRIO_NONE (0), _INHERIT (1) and _PROTECT (2) are stored on the
    // attribute (pthread_mutexattr_getprotocol reads them back). Alchemy
    // mutexes have no priority inheritance or ceiling: the host scheduler
    // sees plain waits, as for the QoS hints. base::Lock asks for PRIO_INHERIT.
    raw(libsystem, "_pthread_mutexattr_setprotocol", [this](CpuState& s, GuestMemory&) {
        const auto protocol = static_cast<std::uint32_t>(s.x[1]);
        if (!s.x[0] || protocol > 2) { s.x[0] = e_inval; return; }
        std::lock_guard lock(mutex);
        mutex_protocols[s.x[0]] = protocol;
        s.x[0] = 0;
    });
    raw(libsystem, "_pthread_mutexattr_getprotocol", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[1]) { s.x[0] = e_inval; return; }
        std::lock_guard lock(mutex);
        const auto found = mutex_protocols.find(s.x[0]);
        m.write32(s.x[1], found == mutex_protocols.end() ? 0 : found->second);
        s.x[0] = 0;
    });
    // MAP_JIT memory is mapped read-write-execute for every thread, so the
    // per-thread write-protect toggle changes no protection: after (0) the
    // thread can write the memory, after (1) it can execute it, as the
    // contract says. V8 toggles it around every code write. The engine hears
    // of it: inside a write window (0) a store to translated JIT code need not
    // invalidate at once (the contract makes it visible only after
    // sys_icache_invalidate), and closing the window (1) reconciles.
    raw(libsystem, "_pthread_jit_write_protect_np", [this](CpuState& s, GuestMemory&) {
        engine_jit_write_window(process.calling_engine(), s.x[0] == 0);
    });
    // So the toggle is supported (as on Apple silicon): 1.
    raw(libsystem, "_pthread_jit_write_protect_supported_np", [](CpuState& s, GuestMemory&) { s.x[0] = 1; });
    // posix_spawn attributes with no Alchemy meaning are refused.
    failure(libsystem, "_posix_spawnattr_set_csm_np", static_cast<std::int32_t>(e_notsup));
    failure(libsystem, "_responsibility_spawnattrs_setdisclaim", static_cast<std::int32_t>(e_notsup));
    // No responsibility (TCC attribution) exists: each process is its own.
    raw(libsystem, "_responsibility_get_pid_responsible_for_pid", [](CpuState& s, GuestMemory&) { s.x[0] = s.x[0]; });
    raw(libsystem, "_proc_get_wakemon_params", [this](CpuState& s, GuestMemory&) { set_errno(e_notsup); s.x[0] = status(-1); });
    // proc_pidinfo(pid, flavor, arg, buffer, size) for this process and any
    // other process of the Alchemy tree (process_tree.hpp): PROC_PIDTASKINFO
    // (memory and CPU times of the host process), PROC_PIDTBSDINFO and
    // PROC_PIDT_SHORTBSDINFO (identity), and PROC_PIDLISTFDS for the calling process. Other flavors
    // are not available.
    raw(libsystem, "_proc_pidinfo", [this](CpuState& s, GuestMemory& m) {
        const auto pid = static_cast<std::uint32_t>(s.x[0]);
        const auto flavor = static_cast<std::int32_t>(s.x[1]);
        const auto buffer = s.x[3];
        const auto size = static_cast<std::int32_t>(s.x[4]);
        const auto own = static_cast<std::uint32_t>(call(libsystem, "_getpid", {}));
        if (flavor == 1) {
            // PROC_PIDLISTFDS: struct proc_fdinfo {int32 proc_fd; uint32 proc_fdtype} for each open descriptor,
            // found through fcntl(F_GETFD) and typed by fstat (PROX_FDTYPE_VNODE 1, SOCKET 2, PIPE 6), so a
            // forked child before exec sees its own table (glib's g_spawn closes descriptors from it). A NULL
            // buffer answers the size needed, with room for 20 more, as xnu. Other processes' descriptors are
            // not visible here.
            if (pid != own) { set_errno(e_notsup); s.x[0] = 0; return; }
            const auto limit = std::min<std::uint64_t>(call(libsystem, "_getdtablesize", {}) & 0xffffffffU, 1U << 16);
            const auto stat_buffer = process.allocate_guest(144);
            std::vector<std::pair<std::uint32_t, std::uint32_t>> found;
            for (std::uint64_t fd = 0; fd < limit; ++fd) {
                if ((call(libsystem, "_fcntl", {fd, 1}) & 0xffffffffU) == 0xffffffffU) continue;   // F_GETFD: not open
                std::uint32_t type = 1;
                if ((call(libsystem, "_fstat", {fd, stat_buffer}) & 0xffffffffU) == 0) {
                    const auto format = m.read32(stat_buffer + 4) & 0170000;   // st_mode, the low half
                    type = format == 0140000 ? 2 : format == 0010000 ? 6 : 1;
                }
                found.emplace_back(static_cast<std::uint32_t>(fd), type);
            }
            process.release_guest(stat_buffer);
            if (!buffer) { s.x[0] = (found.size() + 20) * 8; return; }
            if (size < 0) { set_errno(e_inval); s.x[0] = 0; return; }
            const auto fits = std::min<std::size_t>(found.size(), static_cast<std::size_t>(size) / 8);
            for (std::size_t at = 0; at < fits; ++at) {
                m.write32(buffer + at * 8, found[at].first);
                m.write32(buffer + at * 8 + 4, found[at].second);
            }
            s.x[0] = fits * 8;
            return;
        }
        auto record = process_tree::lookup(pid);
        if (!record && pid == own) { record = process_tree::Record{}; record->pid = own; record->host_pid = host::process::current_pid(); }
        if (!record) { set_errno(e_srch); s.x[0] = 0; return; }
        const std::int32_t needed = flavor == 4 ? 96 : flavor == 3 ? 136 : flavor == 13 ? 64 : 0;
        if (!needed) { set_errno(e_notsup); s.x[0] = 0; return; }
        if (!buffer || size < needed) { set_errno(e_inval); s.x[0] = 0; return; }
        std::vector<std::uint8_t> info(static_cast<std::size_t>(needed), 0);
        const auto put64 = [&](std::size_t offset, std::uint64_t value) { std::memcpy(info.data() + offset, &value, 8); };
        const auto put32 = [&](std::size_t offset, std::uint32_t value) { std::memcpy(info.data() + offset, &value, 4); };
        const auto put_text = [&](std::size_t offset, std::size_t capacity, const std::string& value) {
            std::memcpy(info.data() + offset, value.data(), std::min(value.size(), capacity - 1));
        };
        if (flavor == 4) {
            const auto host = record->host_pid ? record->host_pid : record->pid;
            const auto usage = host::process::usage(host);
            if (!usage) { set_errno(e_srch); s.x[0] = 0; return; }
            put64(0, usage->private_bytes);                       // pti_virtual_size
            put64(8, usage->resident);                            // pti_resident_size
            put32(52, static_cast<std::uint32_t>(usage->page_faults));   // pti_faults
            put64(16, usage->user_ns);    // pti_total_user (mach time units are ns: timebase 1/1)
            put64(24, usage->system_ns);  // pti_total_system
        } else if (flavor == 3) {   // struct proc_bsdinfo
            put32(0, 0x10);                     // pbi_flags: PROC_FLAG_LP64
            put32(4, 2);                        // pbi_status: SRUN
            put32(12, record->pid); put32(16, record->ppid);
            for (const auto offset : {20, 28, 36}) put32(static_cast<std::size_t>(offset), record->uid);   // uid, ruid, svuid
            for (const auto offset : {24, 32, 40}) put32(static_cast<std::size_t>(offset), record->gid);   // gid, rgid, svgid
            put_text(48, 16, record->name);     // pbi_comm (MAXCOMLEN)
            put_text(64, 32, record->name);     // pbi_name
            put32(100, record->pgid);
            put32(108, 0xffffffffU);            // e_tdev: NODEV
            put64(120, record->start_seconds); put64(128, record->start_microseconds);
        } else {   // flavor 13: struct proc_bsdshortinfo
            put32(0, record->pid); put32(4, record->ppid); put32(8, record->pgid);
            put32(12, 2);                       // pbsi_status: SRUN
            put_text(16, 16, record->name);
            put32(32, 0x10);                    // pbsi_flags: PROC_FLAG_LP64
            for (const auto offset : {36, 44, 52}) put32(static_cast<std::size_t>(offset), record->uid);
            for (const auto offset : {40, 48, 56}) put32(static_cast<std::size_t>(offset), record->gid);
        }
        m.write_bytes(buffer, info);
        s.x[0] = static_cast<std::uint64_t>(needed);
    });
}

void Machsys::install_private() {
    // os_signpost: no tracing session ever enables signposts, so emission
    // (which the os_signpost macros only reach when enabled) has nothing to record.
    constant(libsystem, "_os_signpost_enabled", 0);
    raw(libsystem, "__os_signpost_emit_with_name_impl", [](CpuState&, GuestMemory&) {});
    // os_signpost_id_t os_signpost_id_generate(os_log_t): unique per process, never
    // OS_SIGNPOST_ID_NULL (0) or OS_SIGNPOST_ID_INVALID (~0); _make_with_pointer: the pointer's value.
    {
        auto next = std::make_shared<std::atomic<std::uint64_t>>(1);
        raw(libsystem, "_os_signpost_id_generate", [next](CpuState& s, GuestMemory&) { s.x[0] = next->fetch_add(1); });
        raw(libsystem, "_os_signpost_id_make_with_pointer", [](CpuState& s, GuestMemory&) {
            s.x[0] = s.x[1] == 0 || s.x[1] == UINT64_MAX ? UINT64_MAX : s.x[1];
        });
    }
    // abort_report_np(fmt, ...): prints the formatted message and aborts.
    raw(libsystem, "_abort_report_np", [this](CpuState& s, GuestMemory& m) {
        const auto buffer = process.allocate_guest(2048);
        static_cast<void>(call(libsystem, "_vsnprintf", {buffer, 2047, s.x[0], s.sp}));
        const auto text = read_cstring(m, buffer, 2048);
        std::cerr << text << std::endl;
        static_cast<void>(call(libsystem, "_abort", {}));
    });
    // asl_vlog(client, msg, level, format, va_list): ASL writes to stderr
    // (there is no syslogd to receive it).
    raw(libsystem, "_asl_vlog", [this](CpuState& s, GuestMemory& m) {
        const auto buffer = process.allocate_guest(4096);
        static_cast<void>(call(libsystem, "_vsnprintf", {buffer, 4095, s.x[3], s.x[4]}));
        std::cerr << read_cstring(m, buffer, 4096) << std::endl;
        s.x[0] = 0;
    });
    // Power metrics (private libpmsample / libpmenergy).
    failure(libpmsample, "_pm_sample_task", kern_not_supported);
    unsupported(libpmenergy, "_pm_energy_impact", "no energy model; pm_sample_task never succeeds");
    install_terminfo();
}

// libncurses terminfo (a shader compiler's terminal colours through LLVM's probe; Python's
// curses.setupterm). Alchemy ships no terminfo database: the xterm family (xterm*, screen*,
// tmux*, rxvt*, vt100/vt220, ansi, linux) is described by a built-in xterm-256color entry
// (8 colours unless the name ends in 256color), which the curses screens (terminal/curses.cpp)
// also use. Other names are not found: setupterm returns ERR with *errret = 0. tigetflag,
// tigetnum and tigetstr answer from the current terminal: -1/-2/(char*)-1 for a capability of
// another type (or with no terminal), and 0/-1/NULL for one the entry does not have.
void Machsys::install_terminfo() {
    constexpr std::int32_t err = -1;
    struct Terminfo {
        std::mutex mutex;
        Address current{};                       // TERMINAL* (cur_term)
        std::map<Address, int> terminals;        // TERMINAL* -> its colours
        std::map<std::string, Address> strings;  // capability -> guest string
    };
    const auto state = std::make_shared<Terminfo>();
    const auto cur_term = data(libncurses, "_cur_term", std::array<std::uint8_t, 8>{}, 8);
    for (const auto& [name, value] : std::initializer_list<std::pair<const char*, const char*>>{
             {"clear", "\x1b[H\x1b[2J"}, {"cup", "\x1b[%i%p1%d;%p2%dH"}, {"home", "\x1b[H"}, {"el", "\x1b[K"}, {"ed", "\x1b[J"},
             {"cuu1", "\x1b[A"}, {"cud1", "\n"}, {"cuf1", "\x1b[C"}, {"cub1", "\b"}, {"cr", "\r"}, {"bel", "\a"},
             {"bold", "\x1b[1m"}, {"dim", "\x1b[2m"}, {"smul", "\x1b[4m"}, {"rmul", "\x1b[24m"}, {"blink", "\x1b[5m"},
             {"rev", "\x1b[7m"}, {"smso", "\x1b[7m"}, {"rmso", "\x1b[27m"}, {"invis", "\x1b[8m"}, {"sgr0", "\x1b[m"},
             {"setaf", "\x1b[38;5;%p1%dm"}, {"setab", "\x1b[48;5;%p1%dm"}, {"op", "\x1b[39;49m"},
             {"smcup", "\x1b[?1049h"}, {"rmcup", "\x1b[?1049l"}, {"civis", "\x1b[?25l"}, {"cnorm", "\x1b[?25h"},
             {"smkx", "\x1b[?1h\x1b="}, {"rmkx", "\x1b[?1l\x1b>"},
             {"kcuu1", "\x1bOA"}, {"kcud1", "\x1bOB"}, {"kcuf1", "\x1bOC"}, {"kcub1", "\x1bOD"}, {"khome", "\x1bOH"},
             {"kend", "\x1bOF"}, {"kbs", "\x7f"}, {"kdch1", "\x1b[3~"}, {"kich1", "\x1b[2~"}, {"knp", "\x1b[6~"}, {"kpp", "\x1b[5~"},
             {"kf1", "\x1bOP"}, {"kf2", "\x1bOQ"}, {"kf3", "\x1bOR"}, {"kf4", "\x1bOS"}, {"kf5", "\x1b[15~"}, {"kf6", "\x1b[17~"},
             {"kf7", "\x1b[18~"}, {"kf8", "\x1b[19~"}, {"kf9", "\x1b[20~"}, {"kf10", "\x1b[21~"}, {"kf11", "\x1b[23~"}, {"kf12", "\x1b[24~"}}) {
        const std::string text(value);
        const auto address = process.allocate_guest(text.size() + 1);
        memory().write_bytes(address, std::vector<std::uint8_t>(text.begin(), text.end()));
        memory().write8(address + text.size(), 0);
        state->strings.emplace(name, address);
    }
    static const std::set<std::string> flags_on{"am", "bce", "km", "mir", "msgr", "xenl", "npc"};
    static const std::set<std::string> flags_off{"bw", "hc", "hs", "os", "eo", "gn", "hz", "in", "da", "db", "mc5i", "xon"};
    static const std::set<std::string> numbers{"cols", "lines", "colors", "pairs", "it", "lm", "ncv"};
    const auto known = [](const std::string& name) {
        for (const auto* prefix : {"xterm", "screen", "tmux", "rxvt", "vt100", "vt220"}) if (name.starts_with(prefix)) return true;
        return name == "ansi" || name == "linux";
    };
    // int setupterm(const char* term, int fd, int* errret): term NULL is $TERM.
    raw(libncurses, "_setupterm", [this, state, cur_term, known](CpuState& s, GuestMemory& m) {
        std::string name;
        if (s.x[0]) name = read_cstring(m, s.x[0], 256);
        else if (const auto value = call(libsystem, "_getenv", {cstring("TERM")})) name = read_cstring(m, value, 256);
        if (!known(name)) {
            if (s.x[2]) m.write32(s.x[2], 0);   // the terminal was not found
            s.x[0] = status(err);
            return;
        }
        const auto terminal = process.allocate_guest(64);
        m.fill_bytes(terminal, 0, 64);
        {
            std::lock_guard lock(state->mutex);
            state->terminals[terminal] = name.ends_with("256color") ? 256 : 8;
            state->current = terminal;
        }
        m.write64(cur_term, terminal);
        if (s.x[2]) m.write32(s.x[2], 1);
        s.x[0] = 0;
    });
    raw(libncurses, "_set_curterm", [state, cur_term](CpuState& s, GuestMemory& m) {
        const auto previous = m.read64(cur_term);
        m.write64(cur_term, s.x[0]);
        { std::lock_guard lock(state->mutex); state->current = s.x[0]; }
        s.x[0] = previous;
    });
    raw(libncurses, "_del_curterm", [this, state, cur_term](CpuState& s, GuestMemory& m) {
        bool found{};
        {
            std::lock_guard lock(state->mutex);
            found = state->terminals.erase(s.x[0]) != 0;
            if (found && state->current == s.x[0]) state->current = 0;
        }
        if (!found) { s.x[0] = status(err); return; }
        if (m.read64(cur_term) == s.x[0]) m.write64(cur_term, 0);
        process.release_guest(s.x[0]);
        s.x[0] = 0;
    });
    // The current terminal's colours, or nullopt without one.
    const auto colors = [state, cur_term](GuestMemory& m) -> std::optional<int> {
        std::lock_guard lock(state->mutex);
        const auto found = state->terminals.find(m.read64(cur_term));
        if (found == state->terminals.end()) return std::nullopt;
        return found->second;
    };
    raw(libncurses, "_tigetflag", [this, colors](CpuState& s, GuestMemory& m) {
        const auto name = read_cstring(m, s.x[0], 64);
        if (!colors(m) || (!flags_on.contains(name) && !flags_off.contains(name))) { s.x[0] = status(-1); return; }
        s.x[0] = flags_on.contains(name) ? 1 : 0;
    });
    raw(libncurses, "_tigetnum", [this, colors](CpuState& s, GuestMemory& m) {
        const auto name = read_cstring(m, s.x[0], 64);
        const auto count = colors(m);
        if (!count || !numbers.contains(name)) { s.x[0] = status(-2); return; }
        const std::map<std::string, int> values{{"cols", 80}, {"lines", 24}, {"colors", *count}, {"pairs", *count == 256 ? 256 : 64}, {"it", 8}, {"lm", 0}, {"ncv", 0}};
        s.x[0] = status(values.at(name));
    });
    raw(libncurses, "_tigetstr", [this, state, colors](CpuState& s, GuestMemory& m) {
        const auto name = read_cstring(m, s.x[0], 64);
        if (!colors(m)) { s.x[0] = static_cast<Address>(-1); return; }
        const auto found = state->strings.find(name);
        if (found != state->strings.end()) { s.x[0] = found->second; return; }
        s.x[0] = flags_on.contains(name) || flags_off.contains(name) || numbers.contains(name) ? static_cast<Address>(-1) : 0;
    });

    // The termcap interface over the same entry (ncurses' termcap emulation): two-letter capability codes
    // for the terminfo names above. tgetent loads the entry as setupterm does (1; 0 for a terminal not
    // found) and sets UP and BC (the cursor up and back strings) and PC (no padding character). The
    // strings keep their terminfo parameters, which tgoto expands through tparm.
    static const std::map<std::string, std::string> termcap{
        {"cl", "clear"}, {"cm", "cup"}, {"ho", "home"}, {"ce", "el"}, {"cd", "ed"}, {"up", "cuu1"}, {"do", "cud1"}, {"nd", "cuf1"},
        {"le", "cub1"}, {"bc", "cub1"}, {"cr", "cr"}, {"bl", "bel"}, {"md", "bold"}, {"mh", "dim"}, {"us", "smul"}, {"ue", "rmul"},
        {"mb", "blink"}, {"mr", "rev"}, {"so", "smso"}, {"se", "rmso"}, {"mk", "invis"}, {"me", "sgr0"}, {"AF", "setaf"},
        {"AB", "setab"}, {"op", "op"}, {"ti", "smcup"}, {"te", "rmcup"}, {"vi", "civis"}, {"ve", "cnorm"}, {"ks", "smkx"},
        {"ke", "rmkx"}, {"ku", "kcuu1"}, {"kd", "kcud1"}, {"kr", "kcuf1"}, {"kl", "kcub1"}, {"kh", "khome"}, {"@7", "kend"},
        {"kb", "kbs"}, {"kD", "kdch1"}, {"kI", "kich1"}, {"kN", "knp"}, {"kP", "kpp"}, {"k1", "kf1"}, {"k2", "kf2"}, {"k3", "kf3"},
        {"k4", "kf4"}, {"k5", "kf5"}, {"k6", "kf6"}, {"k7", "kf7"}, {"k8", "kf8"}, {"k9", "kf9"}, {"k;", "kf10"}, {"F1", "kf11"},
        {"F2", "kf12"},
        // flags
        {"am", "am"}, {"ut", "bce"}, {"km", "km"}, {"mi", "mir"}, {"ms", "msgr"}, {"xn", "xenl"}, {"NP", "npc"}, {"bw", "bw"},
        {"hc", "hc"}, {"hs", "hs"}, {"os", "os"}, {"eo", "eo"}, {"gn", "gn"}, {"hz", "hz"}, {"in", "in"}, {"da", "da"}, {"db", "db"},
        {"xo", "xon"},
        // numbers
        {"co", "cols"}, {"li", "lines"}, {"Co", "colors"}, {"pa", "pairs"}, {"it", "it"}, {"lm", "lm"}, {"NC", "ncv"}};
    // The guest copy of the terminfo name for a termcap code (made once per name); 0 for an unknown code.
    const auto names = std::make_shared<std::map<std::string, Address>>();
    const auto terminfo_name = [this, state, names](GuestMemory& m, Address id) -> Address {
        if (!id) return 0;
        const std::string code{static_cast<char>(m.read8(id)), m.read8(id) ? static_cast<char>(m.read8(id + 1)) : '\0'};
        const auto found = termcap.find(code);
        if (found == termcap.end()) return 0;
        std::lock_guard lock(state->mutex);
        auto& address = (*names)[found->second];
        if (!address) address = cstring(found->second);
        return address;
    };
    const auto pc = data(libncurses, "_PC", std::array<std::uint8_t, 1>{}, 1);
    const auto up = data(libncurses, "_UP", std::array<std::uint8_t, 8>{}, 8);
    const auto bc = data(libncurses, "_BC", std::array<std::uint8_t, 8>{}, 8);
    // int tgetent(char* bp, const char* name): bp is not used (ncurses keeps the entry itself).
    raw(libncurses, "_tgetent", [this, state, pc, up, bc](CpuState& s, GuestMemory& m) {
        const auto errret = process.allocate_guest(4);
        const auto loaded = static_cast<std::int32_t>(call(libncurses, "_setupterm", {s.x[1], 1, errret}));
        const auto found = m.read32(errret);
        process.release_guest(errret);
        if (loaded != 0) { s.x[0] = found == 0 ? 0 : status(err); return; }
        {
            std::lock_guard lock(state->mutex);
            m.write64(up, state->strings.at("cuu1"));
            m.write64(bc, state->strings.at("cub1"));
        }
        m.write8(pc, 0);
        s.x[0] = 1;
    });
    // int tgetflag(const char* id) / int tgetnum(const char* id): 0 and -1 for a capability the entry lacks.
    raw(libncurses, "_tgetflag", [this, terminfo_name](CpuState& s, GuestMemory& m) {
        const auto name = terminfo_name(m, s.x[0]);
        const auto value = name ? static_cast<std::int32_t>(call(libncurses, "_tigetflag", {name})) : -1;
        s.x[0] = value == 1 ? 1 : 0;
    });
    raw(libncurses, "_tgetnum", [this, terminfo_name](CpuState& s, GuestMemory& m) {
        const auto name = terminfo_name(m, s.x[0]);
        const auto value = name ? static_cast<std::int32_t>(call(libncurses, "_tigetnum", {name})) : -2;
        s.x[0] = status(value < 0 ? -1 : value);
    });
    // char* tgetstr(const char* id, char** area): NULL for a capability the entry lacks; with an area, the
    // string is copied there and *area moves past it, as in ncurses.
    raw(libncurses, "_tgetstr", [this, terminfo_name](CpuState& s, GuestMemory& m) {
        const auto name = terminfo_name(m, s.x[0]);
        const auto value = name ? call(libncurses, "_tigetstr", {name}) : Address{0};
        if (!value || value == static_cast<Address>(-1)) { s.x[0] = 0; return; }
        const auto area = s.x[1];
        if (!area || !m.read64(area)) { s.x[0] = value; return; }
        const auto text = read_cstring(m, value, 4096);
        const auto destination = m.read64(area);
        m.write_bytes(destination, std::vector<std::uint8_t>(text.begin(), text.end()));
        m.write8(destination + text.size(), 0);
        m.write64(area, destination + text.size() + 1);
        s.x[0] = destination;
    });
    // char* tgoto(const char* cap, int col, int row): the cursor motion string for row and column (tparm's
    // parameters are row, then column).
    raw(libncurses, "_tgoto", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        CallRegs registers;
        registers.x[0] = s.x[0];
        const std::array<std::uint64_t, 9> parameters{static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s.x[2]))),
                                                      static_cast<std::uint64_t>(static_cast<std::int64_t>(static_cast<std::int32_t>(s.x[1])))};
        for (const auto parameter : parameters) registers.push_stack(parameter);   // tparm's variadic slots
        s.x[0] = call_regs(libncurses, "_tparm", registers).x0;
    });
    // int tputs(const char* str, int affcnt, int (*putc)(int)): each character to putc; padding ($<n>) is
    // skipped (a terminal emulator needs none).
    raw(libncurses, "_tputs", [this](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || !s.x[2]) { s.x[0] = status(err); return; }
        const auto text = read_cstring(m, s.x[0], 1 << 16);
        for (std::size_t at = 0; at < text.size(); ++at) {
            if (text[at] == '$' && at + 1 < text.size() && text[at + 1] == '<') {
                const auto end = text.find('>', at);
                if (end != std::string::npos) { at = end; continue; }
            }
            const std::array<std::uint64_t, 1> argument{static_cast<unsigned char>(text[at])};
            static_cast<void>(EngineAdapter(process.calling_engine()).call(s.x[2], argument));
        }
        s.x[0] = 0;
    });
}

void Machsys::install() {
    install_mach();
    install_launchd();
    install_sandbox();
    install_libc();
    install_private();
}

} // namespace

void install_machsys(InstallContext& context) {
    const auto provider = std::make_shared<Machsys>(context);
    provider->install();
}

} // namespace alchemy::gui::fill
