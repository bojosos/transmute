// machsys provider tests: the libSystem/libbsm/power-metrics imports of the
// Qt WebEngine images resolve, and each area behaves as documented in
// src/alchemy/darwin/libsystem/mach/machsys.cpp (Mach IPC failures, launchd data objects,
// sandbox answers, task/thread queries, libc leftovers, os_unfair_lock).
#include "alchemy/gui/tests/strict_imports_check.hpp"

namespace {
using namespace fill_test;
constexpr std::string_view sys = "/usr/lib/libSystem.B.dylib";
constexpr std::string_view ncurses = "/usr/lib/libncurses.5.4.dylib";

void imports(Fixture& f) {
    // The main thread's TSD array is there before any pthread call (libpthread's set-up): tsd[0] is
    // pthread_self, as mimalloc reads it in an image initializer (imports runs first).
    {
        const auto probe = f.process.allocate_guest(16384, 16384);
        f.engine.write32(probe, 0xd53bd060);       // mrs x0, tpidrro_el0
        f.engine.write32(probe + 4, 0xd65f03c0);   // ret
        f.engine.set_memory_access(probe, true, false, true);
        const auto early = f.engine.invoke_callback(probe, std::span<const std::uint64_t>{});
        require(early && f.engine.read64(early) == f.call(sys, "_pthread_self"), "the main thread's TSD array before any pthread call");
    }
    imports_resolve(f, {sys, "/usr/lib/libbsm.0.dylib", "/usr/lib/libpmenergy.dylib", "/usr/lib/libpmsample.dylib", ncurses});
}

void mach(Fixture& f) {
    // Mach IPC is the in-process namespace of src/alchemy/darwin/libsystem/mach
    // (tested there); the machsys fallbacks no longer apply to these names.
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    const auto message = f.block(64);
    f.engine.write32(message, 19);   // MACH_MSG_TYPE_COPY_SEND to MACH_PORT_NULL
    require(f.status(sys, "_mach_msg", {message, 1, 24, 0, 0, 0, 0}) == 0x10000003, "mach_msg send to MACH_PORT_NULL");
    require(f.status(sys, "_mach_msg", {message, 2, 0, 64, 5, 0, 0}) == 0x10004002, "mach_msg receive on an unknown name");
    const auto name = f.block(4);
    require(f.status(sys, "_mach_port_allocate", {self, 1, name}) == 0 && f.engine.read32(name) != 0, "mach_port_allocate");
    require(f.status(sys, "_mach_port_mod_refs", {self, 0x1234, 1, 1}) == 15, "mach_port_mod_refs invalid name");
    // No exception port is registered.
    const auto count = f.block(4, 0xff);
    require(f.status(sys, "_thread_get_exception_ports", {0, 0x3ffe, f.block(64), count, f.block(64), f.block(64), f.block(64)}) == 0 &&
            f.engine.read32(count) == 0, "thread_get_exception_ports reports none");
    require(f.status(sys, "_thread_set_exception_ports", {0, 0x3ffe, 1, 1, 6}) == 46, "thread_set_exception_ports");
    require(f.read_text(f.call(sys, "_mach_error_string", {46})) == "(os/kern) not supported", "mach_error_string");
    static_cast<void>(f.call(sys, "_mach_error", {f.text("machsys test:"), 46}));   // a line on standard error
    require(f.status(sys, "_thread_set_state", {0, 6, f.block(272), 68}) == 46 && f.status(sys, "_thread_abort_safely", {0}) == 46,
            "another thread's registers are not reachable");
    // vm_read_overwrite copies within this task.
    const auto source = f.text("overwrite me"), target = f.block(16), copied = f.block(8);
    require(f.status(sys, "_vm_read_overwrite", {self, source, 12, target, copied}) == 0 && f.read_text(target).substr(0, 12) == "overwrite me" &&
            f.engine.read64(copied) == 12, "vm_read_overwrite");
    require(f.status(sys, "_mach_vm_read_overwrite", {self + 1000, source, 12, target, copied}) == 4, "another task is KERN_INVALID_ARGUMENT");
    // vm_write / mach_vm_copy within this task, vm_inherit, the page sizes and clocks.
    const auto written = f.block(16), copy_target = f.block(16);
    require(f.status(sys, "_vm_write", {self, written, source, 9}) == 0 && f.read_text(written).substr(0, 9) == "overwrite", "vm_write");
    require(f.status(sys, "_mach_vm_copy", {self, source, 12, copy_target}) == 0 && f.read_text(copy_target).substr(0, 12) == "overwrite me", "mach_vm_copy");
    require(f.status(sys, "_vm_inherit", {self, written, 16, 1}) == 0 && f.status(sys, "_mach_vm_inherit", {self, written, 16, 0}) == 46,
            "vm_inherit: children get copies only");
    require(f.memory().read64(f.symbol(sys, "_vm_kernel_page_size")) == 16384 && f.memory().read32(f.symbol(sys, "_vm_kernel_page_shift")) == 14,
            "vm_kernel_page_size/shift");
    const auto page = f.block(8), times = f.block(32);
    require(f.status(sys, "_host_page_size", {f.call(sys, "_host_self"), page}) == 0 && f.memory().read64(page) == 16384, "host_page_size");
    require(f.status(sys, "_mach_get_times", {times, times + 8, times + 16}) == 0 && f.memory().read64(times) != 0 &&
            f.memory().read64(times + 16) > 0, "mach_get_times");
    require(f.call(sys, "_mach_approximate_time") != 0, "mach_approximate_time");
    require(f.status(sys, "_thread_create", {self, page}) == 46, "Mach threads without pthreads are not supported");
    require(f.call(sys, "_mig_get_reply_port") != 0, "mig_get_reply_port");
    require(f.memory().read8(f.symbol(sys, "_NDR_record") + 4) == 1, "NDR_record int_rep");
}

void jit(Fixture& f) {
    // MAP_JIT memory is RWX for every thread: the toggle is supported and changes nothing.
    require(f.call(sys, "_pthread_jit_write_protect_supported_np") == 1, "pthread_jit_write_protect_supported_np");
    static_cast<void>(f.call(sys, "_pthread_jit_write_protect_np", {0}));
    static_cast<void>(f.call(sys, "_pthread_jit_write_protect_np", {1}));
    // The engine hook for TPIDRRO_EL0 (Darwin's TSD base): the calling thread's guest code reads it with MRS.
    const auto code = f.process.allocate_guest(16384, 16384);
    f.engine.write32(code, 0xd53bd060);       // mrs x0, tpidrro_el0
    f.engine.write32(code + 4, 0xd65f03c0);   // ret
    f.engine.set_memory_access(code, true, false, true);
    const auto main_tsd = f.engine.invoke_callback(code, std::span<const std::uint64_t>{});
    require(alchemy::set_engine_thread_readonly_pointer(f.engine, 0x5a5a5000) &&
            f.engine.invoke_callback(code, std::span<const std::uint64_t>{}) == 0x5a5a5000, "TPIDRRO_EL0 hook");
    static_cast<void>(alchemy::set_engine_thread_readonly_pointer(f.engine, main_tsd));   // the main thread's TSD again
    // Darwin's TSD array at TPIDRRO_EL0 (Go's pattern): pthread_setspecific stores in slot[key], which the
    // program finds by reading the array; slot 0 is pthread_self; a direct store is what getspecific answers.
    const auto key_slot = f.block(8);
    require(f.call(sys, "_pthread_key_create", {key_slot, 0}) == 0, "pthread_key_create");
    const auto key = f.engine.read64(key_slot);
    require(f.call(sys, "_pthread_setspecific", {key, 0xc476c475c47957ULL}) == 0, "pthread_setspecific");
    const auto tsd = f.engine.invoke_callback(code, std::span<const std::uint64_t>{});
    require(tsd == main_tsd && f.engine.read64(tsd + key * 8) == 0xc476c475c47957ULL, "the key's value is not in its TSD slot");
    require(f.engine.read64(tsd) == f.call(sys, "_pthread_self"), "TSD slot 0 is not pthread_self");
    f.engine.write64(tsd + key * 8, 0x1234);
    require(f.call(sys, "_pthread_getspecific", {key}) == 0x1234, "pthread_getspecific does not read the slot");
    require(f.call(sys, "_pthread_key_delete", {key}) == 0 && f.engine.read64(tsd + key * 8) == 0, "a deleted key's slot was not cleared");
}

void tasks(Fixture& f) {
    // Tasks: only the calling task.
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    const auto pid = static_cast<std::uint32_t>(f.call(sys, "_getpid"));
    const auto out = f.block(4);
    require(f.status(sys, "_task_for_pid", {self, pid, out}) == 0 && f.engine.read32(out) == self, "task_for_pid(self)");
    require(f.status(sys, "_task_for_pid", {self, pid + 1, out}) == 5, "task_for_pid(other)");
    require(f.status(sys, "_pid_for_task", {self, out}) == 0 && f.engine.read32(out) == pid, "pid_for_task");
    require(static_cast<std::uint32_t>(f.call(sys, "_task_self_trap")) == self, "task_self_trap");
    const auto policy = f.block(4, 0xff), policy_count = f.block(4), defaulted = f.block(4);
    f.engine.write32(policy_count, 1);
    require(f.status(sys, "_task_policy_get", {self, 1, policy, policy_count, defaulted}) == 0 && f.engine.read32(policy) == 0,
            "task_policy_get(TASK_CATEGORY_POLICY)");
    require(f.status(sys, "_task_suspend", {self}) == 46, "task_suspend");
    require(f.status(sys, "_thread_switch", {0, 0, 0}) == 0, "thread_switch");
    require(f.status(sys, "_swtch_pri", {0}) == 0 && f.status(sys, "_swtch", {}) == 0, "swtch_pri / swtch yield and answer FALSE");
}

void vm(Fixture& f) {
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    // VM constants and statistics.
    require(f.engine.read64(f.symbol(sys, "_vm_page_mask")) == 0x3fff && f.engine.read32(f.symbol(sys, "_vm_page_shift")) == 14, "page constants");
    const auto info = f.block(152), info_count = f.block(4);
    f.engine.write32(info_count, 38);
    require(f.status(sys, "_host_statistics64", {0, 4, info, info_count}) == 0 && f.engine.read32(info_count) == 38, "host_statistics64");
    require(f.engine.read32(info) > 0, "free pages reported");
    require(f.status(sys, "_host_statistics64", {0, 99, info, info_count}) == 4, "host_statistics64 unknown flavor");
    const auto zones = f.block(8), zone_count = f.block(4);
    require(f.status(sys, "_malloc_get_all_zones", {self, 0, zones, zone_count}) == 0 && f.engine.read32(zone_count) == 1, "malloc_get_all_zones");
    // mach_vm_read copies memory.
    const auto source = f.text("alchemy"), copy = f.block(8), copy_size = f.block(4);
    require(f.status(sys, "_mach_vm_read", {self, source, 8, copy, copy_size}) == 0 && f.read_text(f.engine.read64(copy)) == "alchemy", "mach_vm_read");
    require(f.status(sys, "_vm_deallocate", {self, f.engine.read64(copy), f.engine.read32(copy_size)}) == 0, "the copy is VM memory");
    require(f.status(sys, "_mach_vm_read", {self, source, 8, 1, copy_size}) == 1, "invalid VM read output address");
    require(f.status(sys, "_mach_vm_read", {self, source, 8, copy, 1}) == 1 && !f.engine.read64(copy),
            "a failed copy count write must not leave the caller a live mapping");
}

void bsm(Fixture& f) {
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    // libbsm: audit_token_t val[5] is the pid.
    const auto token = f.block(32);
    f.engine.write32(token + 20, 4321);
    require(f.call("/usr/lib/libbsm.0.dylib", "_audit_token_to_pid", {token}) == 4321, "audit_token_to_pid");
    require(f.status("/usr/lib/libpmsample.dylib", "_pm_sample_task", {self, 0, 0, 0}) == 46, "pm_sample_task");
}

void launchd(Fixture& f) {
    const auto port = f.block(4);
    const auto bootstrap = f.engine.read32(f.symbol(sys, "_bootstrap_port"));
    require(f.status(sys, "_bootstrap_look_up", {bootstrap, f.text("com.example.service"), port}) == 1102, "bootstrap_look_up");
    require(f.read_text(f.call(sys, "_bootstrap_strerror", {1102})) == "Unknown service name", "bootstrap_strerror");
    require(f.status(sys, "_bootstrap_look_up2", {bootstrap, f.text("com.example.service"), port, 0, 0}) == 1102, "bootstrap_look_up2");
    // clock_sleep on the system clock: 10 ms relative; a bad nanosecond count is KERN_INVALID_VALUE.
    const auto clock = f.block(4);
    require(f.status(sys, "_host_get_clock_service", {f.call(sys, "_mach_host_self"), 0, clock}) == 0, "host_get_clock_service");
    const auto wake = f.block(8);
    require(f.status(sys, "_clock_sleep", {f.engine.read32(clock), 1, 10'000'000ULL << 32, wake}) == 0, "clock_sleep relative");
    require(f.status(sys, "_clock_sleep", {f.engine.read32(clock), 1, 2'000'000'000ULL << 32, 0}) == 18, "clock_sleep invalid");
    // getsegbynamefromheader_64 over a synthetic header: one LC_SEGMENT_64 "__DATA".
    const auto header = f.block(32 + 72);
    f.engine.write32(header, 0xfeedfacf);
    f.engine.write32(header + 16, 1);
    f.engine.write32(header + 32, 0x19);
    f.engine.write32(header + 36, 72);
    f.engine.write_bytes(header + 40, std::vector<std::uint8_t>{'_', '_', 'D', 'A', 'T', 'A'});
    require(f.call(sys, "_getsegbynamefromheader_64", {header, f.text("__DATA")}) == header + 32 &&
            f.call(sys, "_getsegbynamefromheader_64", {header, f.text("__TEXT")}) == 0, "getsegbynamefromheader_64");
    // minherit over vm_inherit.
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    const auto cell = f.block(8);
    require(f.status(sys, "_vm_allocate", {self, cell, 16384, 1}) == 0, "vm_allocate");
    const auto region = f.engine.read64(cell);
    require(f.status(sys, "_minherit", {region, 16384, 1}) == 0 && f.status(sys, "_minherit", {region, 16384, 7}) == -1, "minherit");
    static_cast<void>(f.call(sys, "_vm_deallocate", {self, region, 16384}));
    require(f.call(sys, "_launch_msg", {0}) == 0, "launch_msg fails");
    const auto dictionary = f.call(sys, "_launch_data_alloc", {1});
    const auto value = f.call(sys, "_launch_data_new_string", {f.text("value")});
    require(f.call(sys, "_launch_data_dict_insert", {dictionary, value, f.text("key")}) == 1, "dict_insert");
    require(f.call(sys, "_launch_data_dict_lookup", {dictionary, f.text("key")}) == value, "dict_lookup");
    require(f.call(sys, "_launch_data_get_type", {value}) == 7, "string type");
    const auto array = f.call(sys, "_launch_data_alloc", {2});
    const auto number = f.call(sys, "_launch_data_new_integer", {42});
    require(f.call(sys, "_launch_data_array_set_index", {array, number, 2}) == 1, "array_set_index");
    require(f.call(sys, "_launch_data_array_get_count", {array}) == 3, "array count");
    require(f.call(sys, "_launch_data_get_integer", {f.call(sys, "_launch_data_array_get_index", {array, 2})}) == 42, "array value");
    static_cast<void>(f.call(sys, "_launch_data_dict_insert", {dictionary, array, f.text("list")}));
    static_cast<void>(f.call(sys, "_launch_data_free", {dictionary}));
    require(f.status(sys, "_notify_register_dispatch", {f.text("com.example"), f.block(4), 0, 0}) == 10, "notify_register_dispatch without a queue");
    require(f.status(sys, "_notify_cancel", {1}) == 2, "notify_cancel");
}

void sandbox(Fixture& f) {
    require(f.call(sys, "_sandbox_check", {1, f.text("file-read-data"), 0}) == 0, "unsandboxed: allowed");
    const auto error = f.block(8);
    require(f.status(sys, "_sandbox_init", {f.text("no-network"), 1, error}) == -1, "sandbox_init refused");
    require(!f.read_text(f.engine.read64(error)).empty(), "sandbox_init error text");
    static_cast<void>(f.call(sys, "_sandbox_free_error", {f.engine.read64(error)}));
    require(f.read_text(f.symbol(sys, "_kSBXProfileNoInternet")) == "no-internet", "kSBXProfileNoInternet");
    require(f.read_text(f.engine.read64(f.symbol(sys, "_APP_SANDBOX_READ"))) == "com.apple.app-sandbox.read", "APP_SANDBOX_READ");
}

void libc(Fixture& f) {
    // termios speeds (c_ispeed at 56, c_ospeed at 64).
    const auto termios = f.block(72);
    require(f.call(sys, "_cfsetispeed", {termios, 9600}) == 0 && f.call(sys, "_cfgetispeed", {termios}) == 9600, "cfsetispeed");
    require(f.call(sys, "_cfsetospeed", {termios, 19200}) == 0 && f.call(sys, "_cfgetospeed", {termios}) == 19200, "cfsetospeed");
    // Generic atomics.
    const auto from = f.text("0123456789abcdefghijklm"), to = f.block(24);
    static_cast<void>(f.call(sys, "___atomic_load", {24, from, to, 5}));
    require(f.read_text(to) == "0123456789abcdefghijklm", "__atomic_load");
    // Mach-O section lookups in a synthesized header.
    const auto header = f.block(32 + 72 + 80);
    f.engine.write32(header, 0xfeedfacf);
    f.engine.write32(header + 16, 1);
    f.engine.write32(header + 20, 72 + 80);
    const auto segment = header + 32;
    f.engine.write32(segment, 0x19);
    f.engine.write32(segment + 4, 72 + 80);
    f.engine.write_bytes(segment + 8, std::vector<std::uint8_t>{'_', '_', 'T', 'E', 'X', 'T'});
    f.engine.write32(segment + 64, 1);
    const auto section = segment + 72;
    f.engine.write_bytes(section, std::vector<std::uint8_t>{'_', '_', 't', 'e', 'x', 't'});
    f.engine.write64(section + 32, 0x100004000);
    f.engine.write64(section + 40, 0x1234);
    require(f.call(sys, "_getsectbynamefromheader_64", {header, f.text("__TEXT"), f.text("__text")}) == section, "getsectbynamefromheader_64");
    const auto size = f.block(8);
    require(f.call(sys, "_getsectdatafromheader_64", {header, f.text("__TEXT"), f.text("__text"), size}) == 0x100004000 &&
            f.engine.read64(size) == 0x1234, "getsectdatafromheader_64");
    require(f.call(sys, "_getsectbynamefromheader_64", {header, f.text("__DATA"), f.text("__data")}) == 0, "missing section");
    // proc_pidinfo PROC_PIDLISTFDS: {fd, type} for each open descriptor; a pipe's are PROX_FDTYPE_PIPE (6).
    {
        const auto ends = f.block(8);
        require(f.call(sys, "_pipe", {ends}) == 0, "pipe");
        const auto pid = f.call(sys, "_getpid");
        const auto needed = f.call(sys, "_proc_pidinfo", {pid, 1, 0, 0, 0});
        require(needed >= 22 * 8 && needed % 8 == 0, "PROC_PIDLISTFDS size with a NULL buffer");
        const auto list = f.block(needed);
        const auto written = f.call(sys, "_proc_pidinfo", {pid, 1, 0, list, needed});
        unsigned pipes = 0;
        for (std::uint64_t at = 0; at + 8 <= written; at += 8) {
            const auto fd = f.engine.read32(list + at);
            if ((fd == f.engine.read32(ends) || fd == f.engine.read32(ends + 4)) && f.engine.read32(list + at + 4) == 6) ++pipes;
        }
        require(written % 8 == 0 && pipes == 2, "PROC_PIDLISTFDS lists the pipe");
        static_cast<void>(f.call(sys, "_close", {f.engine.read32(ends)}));
        static_cast<void>(f.call(sys, "_close", {f.engine.read32(ends + 4)}));
    }
    // <mach-o/arch.h>: NXArchInfo {name, cputype, cpusubtype, byteorder, description}.
    const auto local = f.call(sys, "_NXGetLocalArchInfo");
    require(local && f.read_text(f.engine.read64(local)) == "arm64" && f.engine.read32(local + 8) == 0x0100000c &&
            f.engine.read32(local + 16) == 1, "NXGetLocalArchInfo is arm64, little-endian");
    require(f.call(sys, "_NXGetArchInfoFromName", {f.text("arm64")}) == local, "NXGetArchInfoFromName(arm64)");
    const auto x86 = f.call(sys, "_NXGetArchInfoFromCpuType", {0x01000007, 0x80000003});   // x86_64 with CPU_SUBTYPE_LIB64
    require(x86 && f.read_text(f.engine.read64(x86)) == "x86_64", "NXGetArchInfoFromCpuType ignores capability bits");
    require(f.read_text(f.engine.read64(f.call(sys, "_NXGetArchInfoFromCpuType", {0x0100000c, 2}))) == "arm64e" &&
            f.read_text(f.engine.read64(f.call(sys, "_NXGetArchInfoFromCpuType", {12, 0xffffffffULL}))) == "arm",
            "NXGetArchInfoFromCpuType subtypes and CPU_SUBTYPE_MULTIPLE");
    require(f.call(sys, "_NXGetArchInfoFromCpuType", {0x0100000c, 77}) == 0 && f.call(sys, "_NXGetArchInfoFromName", {f.text("vax")}) == 0,
            "unknown architectures are NULL");
    // ilogbf (float in s0).
    alchemy::CallRegs registers{};
    registers.set_s(0, 8.0f);
    require(f.regs(sys, "_ilogbf", registers).x0 == 3, "ilogbf");
    // Frame records: {previous fp, lr}; PAC bits stripped.
    const auto frame = f.block(16);
    f.engine.write64(frame, 0x1000);
    f.engine.write64(frame + 8, 0x8012000100002000ULL);
    const auto return_address = f.block(8);
    require(f.call(sys, "_pthread_stack_frame_decode_np", {frame, return_address}) == 0x1000 &&
            f.engine.read64(return_address) == 0x0000000100002000ULL, "pthread_stack_frame_decode_np");
    const auto attribute = f.block(16), protocol = f.block(4, 0xff);
    require(f.call(sys, "_pthread_mutexattr_setprotocol", {attribute, 1}) == 0 &&
            f.call(sys, "_pthread_mutexattr_getprotocol", {attribute, protocol}) == 0 && f.engine.read32(protocol) == 1,
            "PTHREAD_PRIO_INHERIT is a stored attribute");
    require(f.call(sys, "_pthread_mutexattr_setprotocol", {attribute, 3}) == 22, "unknown protocol");
    require(f.call(sys, "_pthread_mutexattr_getpolicy_np", {attribute, protocol}) == 0 && f.engine.read32(protocol) == 3,
            "first-fit is the default mutex policy");
    require(f.call(sys, "_pthread_mutexattr_setpolicy_np", {attribute, 1}) == 0 &&
            f.call(sys, "_pthread_mutexattr_getpolicy_np", {attribute, protocol}) == 0 && f.engine.read32(protocol) == 1 &&
            f.call(sys, "_pthread_mutexattr_setpolicy_np", {attribute, 2}) == 22, "the policy is stored");
    require(f.memory().read8(f.symbol(sys, "_in6addr_loopback") + 15) == 1, "in6addr_loopback");
    // Groups.
    const auto own = f.call(sys, "_getgrgid", {f.call(sys, "_getgid")});
    require(own && !f.read_text(f.engine.read64(own)).empty(), "getgrgid(own gid)");
    const auto wheel = f.call(sys, "_getgrnam", {f.text("wheel")});
    require(wheel && f.engine.read32(wheel + 16) == 0, "getgrnam(wheel)");
    require(f.call(sys, "_getgrnam", {f.text("no-such-group")}) == 0, "unknown group");
    // getgrent walks the user's group, then wheel; setgrent rewinds.
    static_cast<void>(f.call(sys, "_setgrent"));
    require(f.call(sys, "_getgrent") == own && f.call(sys, "_getgrent") == wheel && f.call(sys, "_getgrent") == 0, "getgrent");
    static_cast<void>(f.call(sys, "_endgrent"));
    require(f.call(sys, "_getgrent") == own && f.call(sys, "_setgroupent", {1}) == 1 && f.call(sys, "_getgrent") == own, "endgrent/setgroupent rewind");
    // getgrouplist (process/identity.cpp): basegid, then the groups that list the user (its own group).
    const auto user = f.read_text(f.engine.read64(f.call(sys, "_getpwuid", {f.call(sys, "_getuid")})));
    const auto own_gid = f.engine.read32(own + 16);
    const auto groups = f.block(64), count = f.block(4);
    f.engine.write32(count, 16);
    require(f.call(sys, "_getgrouplist", {f.text(user), 20, groups, count}) == 0 && f.engine.read32(count) == 2 &&
            f.engine.read32(groups) == 20 && f.engine.read32(groups + 4) == own_gid, "getgrouplist");
    f.engine.write32(count, 1);
    require(static_cast<std::int32_t>(f.call(sys, "_getgrouplist", {f.text(user), 20, groups, count})) == -1 && f.engine.read32(count) == 2,
            "getgrouplist too small");
    f.engine.write32(count, 16);
    require(f.call(sys, "_getgrouplist", {f.text("nobody"), 7, groups, count}) == 0 && f.engine.read32(count) == 1, "getgrouplist of another name");
    // termios on a descriptor that is not a terminal.
    const auto pipe = f.block(8);
    require(f.status(sys, "_pipe", {pipe}) == 0, "pipe");
    const auto reader = f.engine.read32(pipe);
    require(f.status(sys, "_tcflow", {reader, 1}) == -1 && f.status(sys, "_tcsendbreak", {reader, 0}) == -1 &&
            f.status(sys, "_tcgetsid", {reader}) == -1, "tcflow/tcsendbreak/tcgetsid need a terminal");
    static_cast<void>(f.call(sys, "_close", {reader}));
    static_cast<void>(f.call(sys, "_close", {f.engine.read32(pipe + 4)}));
    // Guarded descriptors.
    const auto guard = f.block(8);
    f.engine.write64(guard, 0xfeed);
    require(f.status(sys, "_change_fdguard_np", {77, 0, 0, guard, 1, 0}) == 0, "guard set");
    const auto wrong = f.block(8);
    f.engine.write64(wrong, 0xbad);
    require(f.status(sys, "_guarded_close_np", {77, wrong}) == -1, "guard mismatch refuses close");
}

void unfair_lock(Fixture& f) {
    const auto lock = f.block(4);
    static_cast<void>(f.call(sys, "_os_unfair_lock_lock", {lock}));
    require(f.call(sys, "_os_unfair_lock_trylock", {lock}) == 0, "held lock refuses trylock");
    static_cast<void>(f.call(sys, "_os_unfair_lock_unlock", {lock}));
    require(f.call(sys, "_os_unfair_lock_trylock", {lock}) == 1, "free lock trylock");
    static_cast<void>(f.call(sys, "_os_unfair_lock_unlock", {lock}));
    bool refused = false;
    try { static_cast<void>(f.call(sys, "_os_unfair_lock_unlock", {lock})); } catch (const std::exception&) { refused = true; }
    require(refused, "unlocking an unowned os_unfair_lock is fatal");
    const auto self = f.call(sys, "_pthread_self");
    const auto port = f.call(sys, "_pthread_mach_thread_np", {self});
    require(f.call(sys, "_pthread_from_mach_thread_np", {port}) == self, "pthread_from_mach_thread_np");
    require(f.call(sys, "_pthread_from_mach_thread_np", {0x7fff}) == 0, "unknown thread port");
}

void terminfo(Fixture& f) {
    // No database: an unknown terminal is not found (*errret = 0) and nothing is current.
    const auto errret = f.block(4, 0x55);
    require(f.status(ncurses, "_setupterm", {f.text("no-such-terminal"), 1, errret}) == -1 && f.engine.read32(errret) == 0,
            "an unknown terminal is not found");
    require(static_cast<std::int32_t>(f.call(ncurses, "_tigetnum", {f.text("colors")})) == -2, "tigetnum without a terminal");
    // The built-in xterm entry.
    require(f.status(ncurses, "_setupterm", {f.text("xterm"), 1, errret}) == 0 && f.engine.read32(errret) == 1, "setupterm xterm");
    require(f.call(ncurses, "_tigetnum", {f.text("colors")}) == 8, "xterm has 8 colours");
    const auto terminal = f.engine.read64(f.symbol(ncurses, "_cur_term"));
    require(terminal != 0, "cur_term is set");
    require(f.call(ncurses, "_set_curterm", {0}) == terminal && f.call(ncurses, "_set_curterm", {terminal}) == 0, "set_curterm swaps cur_term");
    require(f.status(ncurses, "_del_curterm", {terminal}) == 0 && f.engine.read64(f.symbol(ncurses, "_cur_term")) == 0, "del_curterm");
    require(f.status(ncurses, "_del_curterm", {0}) == -1, "del_curterm(NULL)");

    // The termcap interface over the same entry.
    require(f.call(ncurses, "_tgetent", {0, f.text("no-such-terminal")}) == 0, "tgetent: an unknown terminal is not found");
    require(f.call(ncurses, "_tgetent", {0, f.text("xterm-256color")}) == 1, "tgetent xterm-256color");
    require(f.call(ncurses, "_tgetflag", {f.text("am")}) == 1 && f.call(ncurses, "_tgetflag", {f.text("hc")}) == 0 &&
            f.call(ncurses, "_tgetflag", {f.text("zz")}) == 0, "tgetflag");
    require(f.call(ncurses, "_tgetnum", {f.text("Co")}) == 256 && static_cast<std::int32_t>(f.call(ncurses, "_tgetnum", {f.text("zz")})) == -1,
            "tgetnum");
    auto& memory = static_cast<transmute::GuestMemory&>(f.engine);
    const auto read = [&](std::uint64_t at) {
        std::string text;
        for (; memory.read8(at); ++at) text.push_back(static_cast<char>(memory.read8(at)));
        return text;
    };
    require(read(f.engine.read64(f.symbol(ncurses, "_UP"))) == "\x1b[A" && read(f.engine.read64(f.symbol(ncurses, "_BC"))) == "\b",
            "tgetent sets UP and BC");
    const auto area = f.block(64), cursor = f.block(8);
    f.engine.write64(cursor, area);
    const auto cm = f.call(ncurses, "_tgetstr", {f.text("cm"), cursor});
    require(cm == area && f.engine.read64(cursor) == area + read(area).size() + 1, "tgetstr copies into the area and moves it");
    require(f.call(ncurses, "_tgetstr", {f.text("zz"), 0}) == 0, "tgetstr of a capability the entry lacks");
    require(read(f.call(ncurses, "_tgoto", {cm, 4, 9})) == "\x1b[10;5H", "tgoto: row 9, column 4");
    static std::string written;
    written.clear();
    const auto putc = f.process.install_function("_machsys_test_putc", [](transmute::CpuState& s, transmute::GuestMemory&) {
        written.push_back(static_cast<char>(s.x[0]));
    });
    require(f.call(ncurses, "_tputs", {f.text("\x1b[H$<5>\x1b[2J"), 1, putc}) == 0 && written == "\x1b[H\x1b[2J", "tputs skips padding");
}

void signposts(Fixture& f) {
    const auto first = f.call(sys, "_os_signpost_id_generate", {0}), second = f.call(sys, "_os_signpost_id_generate", {0});
    require(first && second && first != second && first != UINT64_MAX, "os_signpost_id_generate");
    require(f.call(sys, "_os_signpost_id_make_with_pointer", {0, 0x1234}) == 0x1234, "os_signpost_id_make_with_pointer");
    require(f.call(sys, "_os_signpost_id_make_with_pointer", {0, 0}) == UINT64_MAX, "a NULL pointer is OS_SIGNPOST_ID_INVALID");
}

} // namespace

int main() {
    return run("machsys", {{"imports", imports}, {"mach", mach}, {"tasks", tasks}, {"jit", jit}, {"vm", vm}, {"bsm", bsm}, {"launchd", launchd}, {"sandbox", sandbox}, {"libc", libc},
                           {"os_unfair_lock", unfair_lock}, {"terminfo", terminfo}, {"signposts", signposts}});
}
