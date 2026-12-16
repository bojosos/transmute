// The libSystem pieces first written for a renderer plug-in (net/, process/ and misc/libsystem_*.cpp):
// pure helpers and the guest-visible exports (split from the export-fill tests).
#include "alchemy/darwin/kit/export_fill/tests/export_fill_test_kit.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/host/process.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <tuple>

namespace {

void test_pure() {
    require(vd::test_base_name("/usr/lib/") == "lib" && vd::test_base_name("") == "." && vd::test_base_name("/") == "/" &&
            vd::test_base_name("a") == "a", "basename");
    require(vd::test_directory_name("/usr/lib") == "/usr" && vd::test_directory_name("/usr") == "/" &&
            vd::test_directory_name("a") == "." && vd::test_directory_name("a/b//") == "a" && vd::test_directory_name("//") == "/",
            "dirname");
    require(vd::test_floattidf(0, 1) == 18446744073709551616.0, "2^64");
    require(vd::test_floattidf(~0ULL, ~0ULL) == -1.0, "-1");
    require(vd::test_floattidf(0, 0x8000000000000000ULL) == -std::ldexp(1.0, 127), "INT128_MIN");
    // 2^64 + 2^11 + 1 rounds up (above the halfway point) to 2^64 + 2^12.
    require(vd::test_floattidf((1ULL << 11) + 1, 1) == std::ldexp(1.0, 64) + std::ldexp(1.0, 12), "round up past half");
    require(vd::test_floattidf(1ULL << 11, 1) == std::ldexp(1.0, 64), "ties to even");
    const auto q = vd::test_udivmod(5, 7, 3, 0, false), r = vd::test_udivmod(5, 7, 3, 0, true);
    // (7 * 2^64 + 5) = 3 * q + r
    require(r.first == 0 && r.second == 0, "umodti3");
    require(q.first == 6148914691236517207ULL, "udivti3 low word");
    require(q.second == 2, "udivti3 high word");
}

void test_alternate_glob(Fixture& f) {
    // The alternate filesystem has opaque directory handles and a single
    // reused dirent. Neither path resolution nor stat can consult the host.
    struct Tree {
        std::array<unsigned, 2> index{};
        unsigned opens{}, closes{}, follows{}, failures{};
        bool read_error{}, malformed{};
    };
    const auto tree = std::make_shared<Tree>();
    const auto result = f.process.allocate_guest(88), entry = f.process.allocate_guest(1048);
    const auto error = f.sys("___error");
    f.engine.fill_bytes(result, 0, 88);
    f.engine.write64(result + 16, 2);
    const auto path = [](transmute::GuestMemory& memory, Address address) {
        const auto data = memory.read_string(address, 1, 1024);
        return std::string(data.begin(), data.end());
    };
    const auto open = f.process.install_function("_gaps_glob_open", [tree, path, error](auto& s, auto& m) {
        const auto name = path(m, s.x[0]);
        if (name == "virtual" || name == "virtual/sub") {
            ++tree->opens;
            s.x[0] = name == "virtual" ? 1 : 2;
        } else { m.write32(error, 13); s.x[0] = 0; }
    });
    const auto read = f.process.install_function("_gaps_glob_read", [tree, entry, error](auto& s, auto& m) {
        const auto directory = s.x[0];
        require(directory == 1 || directory == 2, "glob passed an invalid directory handle");
        auto& next = tree->index[directory - 1];
        constexpr std::array<std::string_view, 5> names{"zeta", "sub", ".hidden", "vanished", "link"};
        if (tree->read_error && next == 1) { m.write32(error, 5); s.x[0] = 0; return; }
        if (tree->malformed) { m.write32(entry + 16, 1024U << 16); s.x[0] = entry; return; }
        if (next >= (directory == 1 ? names.size() : 1)) { s.x[0] = 0; return; }
        const std::string_view name = directory == 1 ? names[next] : "child";
        ++next;
        m.write32(entry + 16, 0xffffU | (static_cast<std::uint32_t>(name.size()) << 16));
        m.write8(entry + 20, 0); // DT_UNKNOWN requires a metadata lookup.
        m.write_bytes(entry + 21, bytes(name));
        m.write8(entry + 21 + name.size(), 0);
        s.x[0] = entry;
    });
    const auto close = f.process.install_function("_gaps_glob_close", [tree](auto& s, auto&) {
        require(s.x[0] == 1 || s.x[0] == 2, "glob closed an invalid directory");
        tree->index[s.x[0] - 1] = 0;
        ++tree->closes;
    });
    const auto lstat = f.process.install_function("_gaps_glob_lstat", [path, error](auto& s, auto& m) {
        const auto name = path(m, s.x[0]);
        if (name == "virtual/vanished") { m.write32(error, 2); s.x[0] = UINT64_MAX; return; }
        m.write32(s.x[1] + 4, name == "virtual/sub" ? 0040000U : name == "virtual/link" ? 0120000U : 0100000U);
        s.x[0] = 0;
    });
    const auto stat = f.process.install_function("_gaps_glob_stat", [tree, path](auto& s, auto& m) {
        require(path(m, s.x[0]) == "virtual/link", "glob followed a non-link");
        ++tree->follows;
        m.write32(s.x[1] + 4, 0040000);
        s.x[0] = 0;
    });
    const auto fail = f.process.install_function("_gaps_glob_error", [tree, path](auto& s, auto& m) {
        const auto name = path(m, s.x[0]);
        require((name == "virtual" && s.x[1] == 5) || (name == "absent" && s.x[1] == 13), "glob error path or errno");
        ++tree->failures;
        s.x[0] = name == "virtual";
    });
    f.engine.write64(result + 48, close);
    f.engine.write64(result + 56, read);
    f.engine.write64(result + 64, open);
    f.engine.write64(result + 72, lstat);
    f.engine.write64(result + 80, stat);
    const auto glob = [&](std::string_view pattern, Address flags) { return f.sys("_glob", {f.text(pattern), flags | 0x40, fail, result}); };
    const auto paths = [&] { return f.engine.read64(result + 32); };
    const auto item = [&](Address n) { return f.engine.read64(paths() + n * 8); };
    const auto host_paths = f.process.map_guest_path;
    f.process.map_guest_path = [](std::string_view) -> std::filesystem::path { throw std::runtime_error("alternate glob consulted host paths"); };
    require(glob("virtual/**", 2 | 8) == 0 && f.engine.read64(result) == 3 && f.engine.read32(result + 8) == 3 &&
            !item(0) && !item(1) && f.read(item(2)) == "virtual/link/" && f.read(item(3)) == "virtual/sub/" &&
            f.read(item(4)) == "virtual/zeta" && !item(5), "alternate glob sorting, offsets or directory marks");
    require(tree->opens == 1 && tree->closes == 1 && tree->follows == 1, "double star recursed or leaked the stream");
    const auto first = item(2);
    require(glob("virtual/s*/c*", 1 | 2) == 0 && f.engine.read64(result) == 4 && f.engine.read32(result + 8) == 1 &&
            first == item(2) && f.read(item(5)) == "virtual/sub/child" && !item(6), "alternate glob append and nested walk");
    require(tree->opens == 3 && tree->closes == 3, "nested glob stream lifetime");
    f.sys("_globfree", {result});
    require(!paths() && !f.engine.read64(result) && f.engine.read64(result + 64) == open, "globfree modified callback slots");
    require(glob("virtual/zeta", 0) == 0 && f.read(item(0)) == "virtual/zeta" && tree->opens == 3, "alternate literal lookup");
    f.sys("_globfree", {result});
    tree->read_error = true;
    require(glob("virtual/*", 0) == static_cast<std::uint32_t>(-2) && tree->failures == 1 && tree->closes == 4 && !paths(),
            "glob read error did not close and abort");
    require(glob("absent/*", 4) == static_cast<std::uint32_t>(-2) && tree->failures == 2 && tree->closes == 4,
            "GLOB_ERR did not report the failed directory open");
    tree->read_error = false;
    tree->malformed = true;
    require(glob("virtual/*", 0) == static_cast<std::uint32_t>(-2) && tree->failures == 3 && tree->closes == 5,
            "glob accepted an oversized d_namlen");
    tree->malformed = false;
    require(f.sys("_glob", {f.text("virtual/**"), 0x40, 0, result}) == 0 && f.engine.read64(result) == 3 &&
            f.read(item(0)) == "virtual/link" && f.read(item(1)) == "virtual/sub" && f.read(item(2)) == "virtual/zeta" &&
            !item(3) && tree->opens == 6 && tree->closes == 6 && tree->follows == 1, "plain alternate glob without GLOB_MARK");
    const auto previous = paths();
    require(glob("absent/*", 1 | 4) == static_cast<std::uint32_t>(-2) && paths() == previous &&
            f.engine.read64(result) == 3 && f.read(item(2)) == "virtual/zeta", "failed append destroyed earlier paths");
    f.sys("_globfree", {result});
    f.sys("_globfree", {result});
    f.process.map_guest_path = host_paths;
}

void test_named_semaphores(Fixture& f) {
    const auto suffix = "gaps.sem." + std::to_string(alchemy::host::process::current_pid());
    const auto name = f.text("/" + suffix), other = f.text("_" + suffix);
    const auto error = f.sys("___error");
    const auto create = [&](Address path, std::uint64_t initial, bool exclusive = true) {
        alchemy::CallRegs open;
        open.x[0] = path;
        open.x[1] = exclusive ? 0xa00 : 0x200;
        open.push_variadic(std::uint64_t{0600});
        open.push_variadic(initial);
        return alchemy::engine_call_regs(f.engine, f.symbol("/usr/lib/libSystem.B.dylib", "_sem_open"), open).x0;
    };
    const auto valid = [](Address cell) { return cell != UINT64_MAX && cell != 0; };
    static_cast<void>(f.sys("_sem_unlink", {name}));
    static_cast<void>(f.sys("_sem_unlink", {other}));
    const auto limit = "/" + suffix + std::string(29 - suffix.size(), 'x');
    const auto longest = f.text(limit);
    static_cast<void>(f.sys("_sem_unlink", {longest}));
    const auto bounded = create(longest, 0);
    require(valid(bounded) && create(f.text(limit + "x"), 1) == UINT64_MAX && f.engine.read32(error) == 63 &&
            !f.sys("_sem_close", {bounded}) && !f.sys("_sem_unlink", {longest}),
            "Darwin allows 30 bytes plus a terminating byte for semaphore names");
    const auto raw = f.text("/" + suffix + "\xff");
    static_cast<void>(f.sys("_sem_unlink", {raw}));
    const auto byte_named = create(raw, 1);
    require(valid(byte_named) && !f.sys("_sem_unlink", {raw}) && !f.sys("_sem_close", {byte_named}),
            "semaphore names use raw bytes");
    require(f.sys("_sem_open", {f.text(""), 0}) == UINT64_MAX && f.engine.read32(error) == 2,
            "opening an absent empty semaphore name returns ENOENT");
    require(create(name, 32768) == UINT64_MAX && f.engine.read32(error) == 22, "invalid initial semaphore value");
    const auto first = create(name, 1);
    const auto second = create(name, 7, false);
    require(valid(first) && valid(second) && first != second && f.process.open_named_semaphores == 2,
            "Darwin needs two closeable handles for one semaphore");
    require(!f.sys("_sem_trywait", {first}) && f.sys("_sem_trywait", {second}) == UINT64_MAX &&
            f.engine.read32(error) == 35, "reopen ignored the supplied initial count");
    auto pins = f.process.capture_named_semaphores();
    auto saved = pins;
    for (auto& handle : saved) handle.pin.reset(); // the child sees only identity
    require(saved.size() == 2 && saved[0].address == first && saved[1].address == second &&
            saved[0].slot == saved[1].slot && saved[0].generation == saved[1].generation,
            "fork records must preserve semaphore aliases");
    const auto distinct = create(other, 0);
    require(valid(distinct) && !f.sys("_sem_unlink", {other}) && !f.sys("_sem_close", {distinct}),
            "a slash and underscore must not collide in a host path");
    require(!f.sys("_sem_unlink", {name}) && f.sys("_sem_unlink", {name}) == UINT64_MAX &&
            f.engine.read32(error) == 2 && f.sys("_sem_open", {name, 0}) == UINT64_MAX &&
            f.engine.read32(error) == 2, "unlink must remove only the name immediately");
    const auto replacement = create(name, 32767);
    require(valid(replacement) && f.sys("_sem_post", {replacement}) == UINT64_MAX && f.engine.read32(error) == 84,
            "full Darwin semaphore count is independent of host pipe size");
    require(f.sys("_sem_trywait", {first}) == UINT64_MAX && !f.sys("_sem_post", {second}) &&
            !f.sys("_sem_close", {second}) && !f.sys("_sem_wait", {first}) && !f.sys("_sem_close", {first}),
            "old handles must remain usable independently of the replacement");
    require(!f.sys("_sem_close", {replacement}) && !f.process.open_named_semaphores,
            "parent handles not closed before fork attachment");
    // Model a resumed peer closing both handles before child restore.
    // Reserve fresh guest cells here as the snapshot reader does in a child.
    for (auto& handle : saved) handle.address = f.process.allocate_guest(8);
    if (saved[0].address > saved[1].address) std::swap(saved[0].address, saved[1].address);
    require(f.process.restore_named_semaphores(saved), "unlinked generation lost between capture and restore");
    pins.clear();
    require(!f.sys("_sem_post", {saved[0].address}) && !f.sys("_sem_trywait", {saved[1].address}) &&
            !f.sys("_sem_close", {saved[0].address}) && !f.sys("_sem_close", {saved[1].address}) &&
            !f.process.open_named_semaphores && !f.process.restore_named_semaphores(saved),
            "child handles must pin the old generation until their last close");
    require(create(name, 0) == UINT64_MAX && f.engine.read32(error) == 17, "last close must preserve the name");
    const auto reopened = f.sys("_sem_open", {name, 0});
    require(valid(reopened) && !f.sys("_sem_trywait", {reopened}) && !f.sys("_sem_post", {reopened}) &&
            f.sys("_sem_post", {reopened}) == UINT64_MAX && f.engine.read32(error) == 84 &&
            !f.sys("_sem_close", {reopened}) && !f.sys("_sem_unlink", {name}), "last close must preserve the count");
}

void test_guest_libsystem(Fixture& f) {
    // __NSGetArgc / __NSGetArgv
    const auto argc = f.sys("__NSGetArgc"), argv = f.sys("__NSGetArgv");
    require(f.engine.read32(argc) == 2 && f.read(f.engine.read64(f.engine.read64(argv) + 8)) == "-version", "_NSGetArgv");
    // argv, NULL, envp (one entry), NULL, apple, NULL: programs walk past envp to the apple strings.
    {
        const auto table = f.engine.read64(argv);
        require(f.engine.read64(table + 16) == 0 && f.read(f.engine.read64(table + 24)) == "ALCHEMY_TEST=1" && f.engine.read64(table + 32) == 0 &&
                f.read(f.engine.read64(table + 40)).starts_with("executable_path=") && f.read(f.engine.read64(table + 40)).ends_with("/tool.bin") &&
                f.engine.read64(table + 48) == 0, "_NSGetArgv vector layout");
    }
    // getifaddrs: a well-formed list containing lo0 with 127.0.0.1.
    const auto list = f.process.allocate_guest(8);
    require(f.sys("_getifaddrs", {list}) == 0, "getifaddrs");
    bool loopback = false;
    int count = 0;
    for (auto entry = f.engine.read64(list); entry; entry = f.engine.read64(entry)) {
        ++count;
        const auto name = f.read(f.engine.read64(entry + 8));
        const auto address = f.engine.read64(entry + 24);
        if (name == "lo0" && address && f.byte(address + 1) == 2 && f.engine.read32(address + 4) == 0x0100007fU) loopback = true;
        require(count < 10000, "getifaddrs list does not terminate");
    }
    require(loopback, "getifaddrs lacks lo0 127.0.0.1");
    f.sys("_freeifaddrs", {f.engine.read64(list)});
    test_named_semaphores(f);
    // OSAtomic.
    const auto word = f.process.allocate_guest(8);
    f.engine.write64(word, 40);
    require(static_cast<std::int32_t>(f.sys("_OSAtomicAdd32Barrier", {2, word})) == 42, "OSAtomicAdd32Barrier");
    require(f.sys("_OSAtomicCompareAndSwap64Barrier", {42, 7, word}) == 1 && f.engine.read64(word) == 7, "OSAtomicCompareAndSwap64Barrier");
    require(f.sys("_OSAtomicCompareAndSwap64Barrier", {42, 9, word}) == 0, "CAS with a stale value");
    f.engine.write32(word, 0x0f0);
    require(f.sys("_OSAtomicOr32Barrier", {0x101, word}) == 0x1f1 && f.engine.read32(word) == 0x1f1, "OSAtomicOr32Barrier returns the new value");
    require(f.sys("_OSAtomicAnd32OrigBarrier", {0x0ff, word}) == 0x1f1 && f.engine.read32(word) == 0x0f1, "OSAtomicAnd32OrigBarrier returns the old value");
    require(f.sys("_OSAtomicXor32", {0x001, word}) == 0x0f0 && f.sys("_OSAtomicOr32Orig", {0x100, word}) == 0x0f0 &&
            f.engine.read32(word) == 0x1f0, "OSAtomicXor32 / OSAtomicOr32Orig");
    // 128-bit division through the guest ABI.
    require(f.sys("___udivti3", {10, 1, 2, 0}) == 0x8000000000000005ULL, "__udivti3");
    // strptime.
    const auto tm = f.process.allocate_guest(56);
    f.engine.fill_bytes(tm, 0, 56);
    const auto tz = f.text("TZ");
    require(!f.sys("_setenv", {tz, f.text("UTC0"), 1}), "set guest UTC for strptime");
    const auto date = f.text("Fri, 02 Oct 2026 14:05:09 GMT");
    const auto end = f.sys("_strptime", {date, f.text("%a, %d %b %Y %H:%M:%S %Z"), tm});
    require(end == date + 29 && f.engine.read32(tm + 20) == 126 && f.engine.read32(tm + 16) == 9 && f.engine.read32(tm + 12) == 2 &&
            f.engine.read32(tm + 8) == 14 && f.engine.read32(tm) == 9 && f.engine.read32(tm + 24) == 5, "strptime fields");
    const auto numeric = f.text("%Y-%m-%d %T %z");
    const auto east = f.text("2024-03-01 01:05:00 +0530 left");
    require(f.sys("_strptime", {east, numeric, tm}) == east + 25 && f.engine.read32(tm + 12) == 29 &&
            f.engine.read32(tm + 16) == 1 && f.engine.read32(tm + 28) == 59 && f.engine.read32(tm + 24) == 4 &&
            f.engine.read32(tm + 8) == 19 && f.engine.read32(tm + 4) == 35 && !f.engine.read64(tm + 40) &&
            f.engine.read64(tm + 48), "strptime east of UTC crosses leap day");
    const auto west = f.text("2023-12-31 23:30:00 -0330");
    require(f.sys("_strptime", {west, numeric, tm}) == west + 25 && f.engine.read32(tm + 20) == 124 &&
            !f.engine.read32(tm + 16) && f.engine.read32(tm + 12) == 1 && !f.engine.read32(tm + 28) &&
            f.engine.read32(tm + 8) == 3 && !f.engine.read32(tm + 4), "strptime west of UTC crosses year");
    require(!f.sys("_strptime", {f.text("+04"), f.text("%z"), tm}) &&
            !f.sys("_strptime", {f.text("+01:45"), f.text("%z"), tm}) &&
            !f.sys("_strptime", {f.text("NOZONE"), f.text("%Z"), tm}), "malformed Darwin time zones");
    f.engine.fill_bytes(tm, 0, 56);
    const auto offset = f.text("-0330!");
    require(f.sys("_strptime", {offset, f.text("%z"), tm}) == offset + 5 &&
            static_cast<std::int64_t>(f.engine.read64(tm + 40)) == -12600 &&
            !f.engine.read32(tm + 12) && !f.engine.read32(tm + 20), "undated offset preserves missing calendar fields");
    require(!f.sys("_strptime", {f.text("+04 2020-03-01"), f.text("%z %F"), tm}) &&
            !f.engine.read32(tm + 12), "a following date also requires a four-digit zone");
    require(!f.sys("_unsetenv", {tz}), "restore guest time zone");
    // host_info(HOST_BASIC_INFO).
    const auto info = f.process.allocate_guest(64), info_count = f.process.allocate_guest(4);
    f.engine.write32(info_count, 12);
    require(f.sys("_host_info", {f.sys("_mach_host_self"), 1, info, info_count}) == 0 && f.engine.read32(info) >= 1 &&
            f.engine.read32(info + 12) == 0x0100000cU, "host_info");
    // inet_net_pton.
    const auto net = f.process.allocate_guest(16);
    require(f.sys("_inet_net_pton", {2, f.text("10.1.0.0/16"), net, 16}) == 16 && f.byte(net) == 10 && f.byte(net + 1) == 1,
            "inet_net_pton");
    // proc_pidpath for this process.
    const auto path = f.process.allocate_guest(4096);
    const auto path_length = f.sys("_proc_pidpath", {f.sys("_getpid"), path, 4096});
    require(path_length > 0 && f.read(path).size() == path_length && f.read(path).ends_with("/tool.bin"), "proc_pidpath");
    require(f.sys("_proc_pidpath", {f.sys("_getpid"), path, 4}) == 0, "proc_pidpath with a short buffer must fail");
    // vm_page_size, in6addr_any.
    require(f.engine.read64(f.symbol("/usr/lib/libSystem.B.dylib", "_vm_page_size")) == 16384, "vm_page_size");
    // The control ABI also works on engines without shared guest views.
    {
        const auto id = f.sys("_shmget", {0, 100, 0600});
        const auto info_buffer = f.process.allocate_guest(80);
        f.engine.fill_bytes(info_buffer, 0xff, 80);
        require(id != UINT64_MAX && !f.sys("_shmctl", {id, 2, info_buffer}) &&
                f.engine.read64(info_buffer + 24) == 100 && !f.engine.read32(info_buffer + 32) &&
                f.engine.read32(info_buffer + 36) == f.sys("_getpid") && !f.engine.read32(info_buffer + 40) &&
                !f.engine.read64(info_buffer + 68) && f.engine.read32(info_buffer + 76) == UINT32_MAX,
                "packed Darwin shared memory status");
        require(!f.sys("_shmctl", {id, 0, 0}) && f.sys("_shmctl", {id, 2, info_buffer}) == UINT64_MAX,
                "removed shared memory ID must be stale");
    }
    // System V semaphores.
    {
        const auto sem = [&](std::uint64_t id, std::uint16_t number, std::int16_t op, std::int16_t flags) {
            const auto buffer = f.process.allocate_guest(8);
            f.engine.write_bytes(buffer, std::vector<std::uint8_t>{static_cast<std::uint8_t>(number), static_cast<std::uint8_t>(number >> 8),
                static_cast<std::uint8_t>(op), static_cast<std::uint8_t>(static_cast<std::uint16_t>(op) >> 8),
                static_cast<std::uint8_t>(flags), static_cast<std::uint8_t>(static_cast<std::uint16_t>(flags) >> 8)});
            return f.sys("_semop", {id, buffer, 1});
        };
        const auto semctl = [&](std::uint64_t id, std::uint64_t number, std::uint64_t command, std::uint64_t argument) {
            alchemy::CallRegs registers;
            registers.x[0] = id; registers.x[1] = number; registers.x[2] = command;
            registers.push_variadic(argument);
            return alchemy::engine_call_regs(f.engine, f.symbol("/usr/lib/libSystem.B.dylib", "_semctl"), registers).x0;
        };
        const auto id = f.sys("_semget", {0, 2, 0x200 | 0600});
        require(id != UINT64_MAX, "semget IPC_PRIVATE");
        require(semctl(id, 0, 8, 1) == 0 && semctl(id, 0, 5, 0) == 1, "SETVAL/GETVAL");
        require(sem(id, 0, -1, 0x1000) == 0 && semctl(id, 0, 5, 0) == 0, "semop decrement with SEM_UNDO");
        require(sem(id, 0, -1, 0x800) == UINT64_MAX, "semop IPC_NOWAIT on zero must fail (EAGAIN)");
        require(sem(id, 1, 0, 0) == 0, "wait-for-zero on a zero semaphore");
        require(sem(id, 0, 1, 0x1000) == 0 && semctl(id, 0, 5, 0) == 1, "semop increment");
        require(sem(id, 5, 1, 0) == UINT64_MAX, "semaphore number out of range (EFBIG)");
        const auto key = 0x544f4f4c;   // 'TOOL'
        const auto keyed = f.sys("_semget", {key, 1, 0x200 | 0x400 | 0600});
        require(keyed != UINT64_MAX && f.sys("_semget", {key, 1, 0x200 | 0x400 | 0600}) == UINT64_MAX && f.sys("_semget", {key, 1, 0}) == keyed,
                "semget by key");
        require(semctl(keyed, 0, 0, 0) == 0 && f.sys("_semget", {key, 1, 0}) == UINT64_MAX, "IPC_RMID");
        require(semctl(id, 0, 0, 0) == 0 && sem(id, 0, 1, 0) == UINT64_MAX, "operations on a removed set fail");
    }
}

void test_guest_misc(Fixture& f) {
    const auto system = "/usr/lib/libSystem.B.dylib";
    // difftime / remainder return doubles in d0.
    {
        alchemy::CallRegs args;
        args.x[0] = 1000;
        args.x[1] = 1500;
        const auto result = alchemy::engine_call_regs(f.engine, f.symbol(system, "_difftime"), args);
        require(!result.complete || result.d(0) == -500.0, "difftime");
        alchemy::CallRegs pair;
        pair.set_d(0, 7.0);
        pair.set_d(1, 2.0);
        if (result.complete) {
            const auto r = alchemy::engine_call_regs(f.engine, f.symbol(system, "_remainder"), pair);
            require(r.d(0) == -1.0, "remainder(7, 2) is -1 (ties to even)");
        }
    }
    require(f.sys("_pthread_main_np") == 1, "pthread_main_np on the main thread");
    // Attribute scheduling fields.
    const auto attr = f.process.allocate_guest(64), param = f.process.allocate_guest(8), out = f.process.allocate_guest(8);
    require(f.sys("_pthread_attr_init", {attr}) == 0, "pthread_attr_init");
    require(f.sys("_pthread_attr_getschedpolicy", {attr, out}) == 0 && f.engine.read32(out) == 1, "default policy SCHED_OTHER");
    require(!f.sys("_pthread_attr_setschedpolicy", {attr, 4}) && !f.sys("_pthread_attr_getschedpolicy", {attr, out}) &&
            f.engine.read32(out) == 4, "SCHED_FIFO attribute round trip");
    f.engine.write64(param, (10ULL << 32) | 40);
    require(f.sys("_pthread_attr_setschedparam", {attr, param}) == 0, "setschedparam");
    require(f.sys("_pthread_attr_getschedparam", {attr, out}) == 0 && f.engine.read64(out) == f.engine.read64(param),
            "getschedparam preserves both words");
    require(f.sys("_pthread_attr_setinheritsched", {attr, 2}) == 0 && f.sys("_pthread_attr_setinheritsched", {attr, 7}) == 22,
            "setinheritsched");
    require(f.sys("_pthread_attr_destroy", {attr}) == 0, "pthread_attr_destroy");
    // A relative timed wait times out (ETIMEDOUT 60).
    {
        const auto mutex = f.process.allocate_guest(64), cond = f.process.allocate_guest(48), wait = f.process.allocate_guest(16);
        require(f.sys("_pthread_mutex_init", {mutex, 0}) == 0 && f.sys("_pthread_cond_init", {cond, 0}) == 0, "mutex/cond init");
        require(f.sys("_pthread_mutex_lock", {mutex}) == 0, "mutex lock");
        f.engine.write64(wait, 0);
        f.engine.write64(wait + 8, 20'000'000);
        require(f.sys("_pthread_cond_timedwait_relative_np", {cond, mutex, wait}) == 60, "relative wait times out");
        require(f.sys("_pthread_mutex_unlock", {mutex}) == 0, "mutex unlock");
    }
    // A known mutex is not validated again on each lock and unlock (each check was a VirtualQuery under
    // alchemy-fx); a new address still is.
    {
        const auto page = f.sys("_mmap", {0, 4096, 3, 0x1002, UINT64_MAX, 0});   // PROT_READ|WRITE, MAP_PRIVATE|ANON
        require(page != UINT64_MAX, "mmap a page");
        require(f.sys("_pthread_mutex_init", {page, 0}) == 0 && f.sys("_pthread_mutex_lock", {page}) == 0, "lock in the page");
        require(f.sys("_mprotect", {page, 4096, 0}) == 0, "mprotect PROT_NONE");
        require(f.sys("_pthread_mutex_unlock", {page}) == 0 && f.sys("_pthread_mutex_lock", {page}) == 0 &&
                f.sys("_pthread_mutex_unlock", {page}) == 0, "the known mutex works without another check");
        require(f.sys("_pthread_mutex_lock", {page + 64}) == 22, "a new address in an inaccessible page: EINVAL");
        require(f.sys("_munmap", {page, 4096}) == 0, "munmap");
    }
    // proc_name: the executable's file name.
    {
        const auto name = f.process.allocate_guest(64);
        require(f.sys("_proc_name", {f.sys("_getpid"), name, 64}) == 8 && f.read(name) == "tool.bin", "proc_name");
    }
    // ftok of an existing file is stable and carries the id in the top byte.
    {
        const auto file = std::filesystem::temp_directory_path() / "alchemy_export_fill_ftok.txt";
        { std::FILE* handle = std::fopen(file.string().c_str(), "wb"); if (handle) std::fclose(handle); }
        const auto path = f.text(alchemy::guest_path_string(file));
        const auto key = f.sys("_ftok", {path, 0x41});
        require(key != UINT64_MAX && (key >> 24) == 0x41 && key == f.sys("_ftok", {path, 0x41}), "ftok");
        require(f.sys("_ftok", {f.text("/nonexistent/alchemy/ftok"), 1}) == UINT64_MAX, "ftok of a missing file");
        std::error_code ignored;
        std::filesystem::remove(file, ignored);
    }
    // getgrgid_r for the virtual identity's group.
    {
        const auto group = f.process.allocate_guest(32), buffer = f.process.allocate_guest(128), result = f.process.allocate_guest(8);
        require(f.sys("_getgrgid_r", {1000, group, buffer, 128, result}) == 0 && f.engine.read64(result) == group &&
                f.read(f.engine.read64(group)) == "alchemy" && f.engine.read32(group + 16) == 1000, "getgrgid_r 1000");
        require(f.sys("_getgrgid_r", {0, group, buffer, 128, result}) == 0 && f.engine.read64(result) == 0, "getgrgid_r unknown gid");
        require(f.sys("_getgrgid_r", {1000, group, buffer, 4, result}) == 34, "getgrgid_r ERANGE");
    }
    require(f.sys("_waitid", {0, 0, 0, 4}) == UINT64_MAX, "waitid has no children");
    // mlock / munlock on guest memory.
    {
        const auto block = f.process.allocate_guest(4096, 4096);
        require(f.sys("_mlock", {block, 4096}) == 0 && f.sys("_munlock", {block, 4096}) == 0, "mlock/munlock");
    }
    // vm_map of anonymous memory, then vm_deallocate.
    {
        const std::uint64_t task = f.engine.read32(f.symbol(system, "_mach_task_self_"));
        const auto address = f.process.allocate_guest(8);
        f.engine.write64(address, 0);
        alchemy::CallRegs map;
        map.x = {task, address, 65536, 0, 1, 0, 0, 0};
        map.push_stack(std::int32_t{3});
        map.push_stack(std::int32_t{7});
        map.push_stack(std::uint32_t{1});
        // Anonymous memory: libsystem_misc.cpp's internal vm_map, behind mach_exports.cpp's export.
        const auto result = alchemy::engine_call_regs(f.engine, f.symbol("alchemy.internal", "__alchemy_vm_map_anonymous"), map);
        const auto base = f.engine.read64(address);
        require(result.x0 == 0 && base != 0, "vm_map anonymous");
        f.engine.write64(base + 65528, 42);
        require(f.engine.read64(base + 65528) == 42, "vm_map memory is writable");
        require(f.sys("_vm_deallocate", {task, base, 65536}) == 0, "vm_deallocate");
    }
    // dispatch_once runs the block's invoke exactly once.
    {
        static int runs = 0;
        runs = 0;
        const auto invoke = f.process.install_function("_export_fill_test_once", [](transmute::CpuState& s, transmute::GuestMemory&) {
            ++runs;
            s.x[0] = 0;
        }, "/alchemy/test/export_fill");
        const auto block = f.process.allocate_guest(32), predicate = f.process.allocate_guest(8);
        f.engine.fill_bytes(block, 0, 32);
        f.engine.write64(block + 16, invoke);
        f.engine.write64(predicate, 0);
        f.sys("_dispatch_once", {predicate, block});
        f.sys("_dispatch_once", {predicate, block});
        require(runs == 1, "dispatch_once ran the block more than once");
    }
    // host_processor_info / thread_info.
    {
        const auto count = f.process.allocate_guest(4), info = f.process.allocate_guest(8), info_count = f.process.allocate_guest(4);
        require(f.sys("_host_processor_info", {f.sys("_mach_host_self"), 2, count, info, info_count}) == 0, "host_processor_info");
        const auto cpus = f.engine.read32(count);
        require(cpus >= 1 && f.engine.read32(info_count) == cpus * 4, "processor count");
        require(f.engine.read32(f.engine.read64(info) + 8) > 0, "idle ticks");
        static_cast<void>(f.sys("_vm_deallocate", {f.engine.read32(f.symbol(system, "_mach_task_self_")), f.engine.read64(info), cpus * 16ULL}));
        const auto basic = f.process.allocate_guest(64), basic_count = f.process.allocate_guest(4);
        const auto caller = f.sys("_mach_thread_self");
        f.engine.write32(basic_count, 10);
        require(f.sys("_thread_info", {caller, 3, basic, basic_count}) == 0 && f.engine.read32(basic_count) == 10 &&
                f.engine.read32(basic + 20) == 1 && f.engine.read32(basic + 24) == 1,
                "thread_info THREAD_BASIC_INFO");
        require(f.sys("_thread_info", {caller + 1000, 3, basic, basic_count}) == 4, "thread_info of another thread");
        const auto priority = [&](std::uint32_t expected) {
            f.engine.fill_bytes(basic, 0x55, 24);
            f.engine.write32(basic_count, 32);
            require(f.sys("_thread_info", {caller, 10, basic, basic_count}) == 0 && f.engine.read32(basic_count) == 5 &&
                    f.engine.read32(basic) == 63 && f.engine.read32(basic + 4) == expected &&
                    f.engine.read32(basic + 8) == expected && !f.engine.read32(basic + 12) &&
                    f.engine.read32(basic + 16) == UINT32_MAX && f.engine.read32(basic + 20) == 0x55555555,
                    "thread_info timeshare priority, depression or output bounds");
        };
        priority(31);
        {
            alchemy::ThreadContext::PriorityScope scope(*f.process.current_thread());
            scope.donate(37);
            priority(37);
        }
        priority(31);
        f.engine.write32(basic_count, 4);
        require(f.sys("_thread_info", {caller, 10, basic, basic_count}) == 4 &&
                f.sys("_thread_info", {caller, 11, basic, basic_count}) == 4 &&
                f.sys("_thread_info", {caller, 12, basic, basic_count}) == 28 &&
                f.engine.read32(basic_count) == 4, "thread_info count takes precedence over policy mismatch");
        f.engine.write32(basic_count, 5);
        require(f.sys("_thread_info", {caller, 11, basic, basic_count}) == 28 &&
                f.sys("_thread_info", {caller + 1000, 10, basic, basic_count}) == 4 &&
                f.sys("_thread_info", {caller, 99, basic, basic_count}) == 4 &&
                f.sys("_thread_info", {caller, 10, 0, basic_count}) == 4 &&
                f.sys("_thread_info", {caller, 10, basic, 0}) == 4 &&
                f.sys("_thread_info", {caller, 10, UINT64_MAX - 3, basic_count}) == 4 &&
                f.engine.read32(basic_count) == 5 && f.engine.read32(basic + 4) == 31,
                "thread_info accepted invalid storage, flavor or thread");
    }
    // os_activity objects. os_log objects and os_retain/os_release are
    // misc/oslog.cpp's (QLab runtime tests); these activities are released
    // through the internal retain/release it forwards to.
    {
        const auto activity = f.sys("__os_activity_create", {0, f.text("activity"), 0, 0});
        const auto state = f.process.allocate_guest(16);
        f.sys("_os_activity_scope_enter", {activity, state});
        f.sys("_os_activity_scope_leave", {state});
        const auto retain = f.symbol("alchemy.internal", "__alchemy_os_activity_retain");
        const auto release = f.symbol("alchemy.internal", "__alchemy_os_activity_release");
        const std::array<std::uint64_t, 1> argument{activity};
        require(f.engine.invoke_callback(retain, argument) == activity, "os_activity retain");
        static_cast<void>(f.engine.invoke_callback(release, argument));
        static_cast<void>(f.engine.invoke_callback(release, argument));
    }
    // Activities nest per thread: identifiers, parents, OS_ACTIVITY_CURRENT and the active list.
    {
        const auto current = f.symbol("/usr/lib/libSystem.B.dylib", "__os_activity_current");
        const auto outer = f.sys("__os_activity_create", {0, f.text("outer"), 0, 0});
        const auto outer_state = f.process.allocate_guest(16), inner_state = f.process.allocate_guest(16);
        f.sys("_os_activity_scope_enter", {outer, outer_state});
        const auto inner = f.sys("__os_activity_create", {0, f.text("inner"), current, 0});
        f.sys("_os_activity_scope_enter", {inner, inner_state});
        const auto parent = f.process.allocate_guest(8);
        const auto inner_id = f.sys("_os_activity_get_identifier", {inner, parent});
        const auto outer_id = f.sys("_os_activity_get_identifier", {outer, 0});
        require(inner_id && outer_id && inner_id != outer_id && f.engine.read64(parent) == outer_id, "an activity's parent is the current one");
        require(f.sys("_os_activity_get_identifier", {current, 0}) == inner_id, "OS_ACTIVITY_CURRENT is the innermost");
        const auto ids = f.process.allocate_guest(16), count = f.process.allocate_guest(4);
        f.engine.write32(count, 2);
        require(f.sys("_os_activity_get_active", {ids, count}) == 2 && f.engine.read64(ids) == outer_id && f.engine.read64(ids + 8) == inner_id,
                "os_activity_get_active, outermost first");
        f.sys("_os_activity_scope_leave", {inner_state});
        f.sys("_os_activity_scope_leave", {outer_state});
        require(f.sys("_os_activity_get_identifier", {current, 0}) == 0, "no activity after leaving");
        require(f.sys("_os_activity_get_identifier", {f.symbol("/usr/lib/libSystem.B.dylib", "__os_activity_none"), 0}) == 0, "OS_ACTIVITY_NONE");
        // _os_activity_initiate_f runs the function inside a new activity.
        static Address seen{};
        static Fixture* fixture = &f;
        const auto function = f.process.install_function("_gaps_activity_function", [](transmute::CpuState& s, transmute::GuestMemory&) {
            seen = fixture->sys("_os_activity_get_identifier", {fixture->symbol("/usr/lib/libSystem.B.dylib", "__os_activity_current"), 0});
            s.x[0] = 0;
        });
        f.sys("__os_activity_initiate_f", {0, f.text("initiated"), 0, 0, function});
        require(seen != 0 && seen != outer_id && seen != inner_id, "initiate runs inside a new activity");
    }
}

// compiler-rt builtins (misc/libsystem_runtime.cpp): 128-bit operands in x0:x1 / x2:x3,
// floating-point ones in v registers.
void test_compiler_rt(Fixture& f) {
    const auto call = [&f](std::string_view name, std::initializer_list<Address> x, std::initializer_list<alchemy::VectorRegister> v = {}) {
        alchemy::CallRegs registers;
        std::size_t index = 0;
        for (const auto value : x) registers.x[index++] = value;
        index = 0;
        for (const auto value : v) registers.v[index++] = value;
        return alchemy::engine_call_regs(f.engine, f.symbol("/usr/lib/libSystem.B.dylib", name), registers);
    };
    const auto pair = [](const alchemy::CallResult& r, Address low, Address high) { return r.x0 == low && r.x1 == high; };
    require(pair(call("___multi3", {3, 1, 5, 0}), 15, 5), "__multi3");
    require(pair(call("___multi3", {~0ULL, 0, ~0ULL, 0}), 1, 0xfffffffffffffffeULL), "__multi3 carries into the high word");
    const auto remainder = f.process.allocate_guest(16);
    require(pair(call("___udivmodti4", {1, 1, 2, 0, remainder}), 0x8000000000000000ULL, 0) && f.engine.read64(remainder) == 1 &&
            f.engine.read64(remainder + 8) == 0, "__udivmodti4 quotient and remainder");
    require(pair(call("___ashlti3", {1, 0, 64}), 0, 1), "__ashlti3");
    require(pair(call("___ashrti3", {0, 0x8000000000000000ULL, 127}), ~0ULL, ~0ULL), "__ashrti3 keeps the sign");
    require(pair(call("___lshrti3", {0, 0x8000000000000000ULL, 127}), 1, 0), "__lshrti3");
    require(pair(call("___negti2", {1, 0}), ~0ULL, ~0ULL), "__negti2");
    require(f.sys("___clzti2", {0, 1}) == 63 && f.sys("___ctzti2", {0, 1}) == 64 && f.sys("___popcountti2", {~0ULL, 1}) == 65,
            "128-bit bit counts");
    require(f.sys("___ffsti2", {0, 0}) == 0 && f.sys("___ffsti2", {0, 2}) == 66, "__ffsti2");
    require(f.sys("___cmpti2", {~0ULL, ~0ULL, 1, 0}) == 0 && f.sys("___ucmpti2", {~0ULL, ~0ULL, 1, 0}) == 2 &&
            f.sys("___cmpti2", {5, 0, 5, 0}) == 1, "__cmpti2 / __ucmpti2");
    const auto overflow = f.process.allocate_guest(4);
    f.sys("___mulodi4", {1ULL << 62, 4, overflow});
    require(f.engine.read32(overflow) == 1, "__mulodi4 reports overflow");
    require(f.sys("___mulodi4", {static_cast<Address>(-3), 7, overflow}) == static_cast<Address>(-21) && f.engine.read32(overflow) == 0,
            "__mulodi4 without overflow");
    require(pair(call("___muloti4", {1ULL << 63, 0, 2, 0, overflow}), 0, 1) && f.engine.read32(overflow) == 0, "__muloti4 2^64");
    call("___muloti4", {0, 1ULL << 62, 4, 0, overflow});
    require(f.engine.read32(overflow) == 1, "__muloti4 reports overflow");
    require(f.sys("___divdi3", {static_cast<Address>(-7), 2}) == static_cast<Address>(-3) && f.sys("___udivdi3", {7, 2}) == 3, "__divdi3 / __udivdi3");
    require(f.sys("___bswapsi2", {0x11223344}) == 0x44332211 && f.sys("___bswapdi2", {0x0102030405060708ULL}) == 0x0807060504030201ULL,
            "byte swaps");
    require(f.sys("___paritysi2", {7}) == 1 && f.sys("___paritysi2", {3}) == 0, "__paritysi2");
    const auto real = [](double value) { return alchemy::VectorRegister{std::bit_cast<std::uint64_t>(value), 0}; };
    const auto single = [](float value) { return alchemy::VectorRegister{std::bit_cast<std::uint32_t>(value), 0}; };
    require(pair(call("___fixdfti", {}, {real(-2.5)}), 0xfffffffffffffffeULL, ~0ULL), "__fixdfti truncates");
    require(pair(call("___fixunsdfti", {}, {real(std::ldexp(1.0, 70))}), 0, 64), "__fixunsdfti 2^70");
    require(call("___floattisf", {0, 1}).s(0) == 18446744073709551616.0f, "__floattisf 2^64");
    require(call("___extendhfsf2", {}, {{0x3c00, 0}}).s(0) == 1.0f && call("___gnu_h2f_ieee", {0xc000}).s(0) == -2.0f, "half to float");
    require(call("___truncsfhf2", {}, {single(1.0f / 3.0f)}).v[0][0] == 0x3555 && call("___truncdfhf2", {}, {real(0.5)}).v[0][0] == 0x3800 &&
            call("___gnu_f2h_ieee", {}, {single(-2.0f)}).x0 == 0xc000, "float to half");
    const auto product = call("___muldc3", {}, {real(1), real(2), real(3), real(4)});
    require(product.d(0) == -5.0 && product.d(1) == 10.0, "__muldc3");
    const auto quotient = call("___divdc3", {}, {real(-5), real(10), real(3), real(4)});
    require(std::fabs(quotient.d(0) - 1.0) < 1e-12 && std::fabs(quotient.d(1) - 2.0) < 1e-12, "__divdc3");
    require(f.sys("___isOSVersionAtLeast", {11, 0, 0}) == 1 && f.sys("___isOSVersionAtLeast", {999, 0, 0}) == 0, "__isOSVersionAtLeast");
    require(f.sys("___isOSVersionAtLeast", {14, 0, 0xffffffffU}) == 1 &&
            f.sys("___isOSVersionAtLeast", {14, 0, 256}) == 0, "legacy availability compares signed 32-bit components");
    constexpr Address high = 0xabcdef0100000000ULL;
    require(f.sys("___isPlatformVersionAtLeast", {high | 1, high | 14, high, high}) == 1 &&
            f.sys("___isPlatformVersionAtLeast", {0x10001, 14, 0, 0}) == 0, "availability uses the full W register only");
    require(f.sys("___isPlatformVersionAtLeast", {1, 0x1000e, 0x100, 0x100}) == 1 &&
            f.sys("___isPlatformVersionAtLeast", {1, 14, 0, 0x101}) == 0, "availability packs a dyld 16.8.8 version");
    require(f.sys("___isPlatformOrVariantPlatformVersionAtLeast", {2, 1, 0, 0, high | 1, 14, 256, 0}) == 1 &&
            f.sys("___isPlatformOrVariantPlatformVersionAtLeast", {1, 14, 0, 1, 2, 1, 0, 0}) == 0 &&
            f.sys("___isPlatformOrVariantPlatformVersionAtLeast", {1, 14, 0, 0, 2, 99, 0, 0}) == 1,
            "either platform slot can describe macOS");
}

// Blocks introspection (misc/libsystem_extra.cpp).
void test_blocks(Fixture& f) {
    constexpr std::uint32_t has_signature = 1U << 30, extended = 1U << 31, is_global = 1U << 28;
    const auto signature = f.text("v8@?0");
    const auto descriptor = f.process.allocate_guest(32), block = f.process.allocate_guest(32);
    f.engine.write64(descriptor, 0); f.engine.write64(descriptor + 8, 32);
    f.engine.write64(descriptor + 16, signature); f.engine.write64(descriptor + 24, 0x1234);
    f.engine.write64(block, 0); f.engine.write32(block + 8, has_signature); f.engine.write32(block + 12, 0);
    f.engine.write64(block + 16, 0); f.engine.write64(block + 24, descriptor);
    require(f.sys("__Block_has_signature", {block}) == 1 && f.sys("__Block_signature", {block}) == signature, "_Block_signature");
    constexpr std::uint32_t stret = 1U << 29;
    require(!f.sys("__Block_use_stret", {block}) && !f.sys("__Block_use_stret", {0}), "ordinary or null block");
    f.engine.write32(block + 8, stret);
    require(!f.sys("__Block_use_stret", {block}), "stret bit has no meaning without a signature");
    f.engine.write32(block + 8, has_signature | stret);
    require(f.sys("__Block_use_stret", {block}) == 1, "block signature with a structure return");
    require(f.sys("__Block_size", {block}) == 32 && f.sys("_Block_size", {block}) == 32, "_Block_size");
    require(f.sys("__Block_layout", {block}) == 0x1234 && f.sys("__Block_extended_layout", {block}) == 0, "the old layout");
    f.engine.write32(block + 8, has_signature | extended);
    require(f.sys("__Block_layout", {block}) == 0 && f.sys("__Block_extended_layout", {block}) == 0x1234, "the extended layout");
    f.engine.write32(block + 8, 0);
    require(f.sys("__Block_has_signature", {block}) == 0 && f.sys("__Block_signature", {block}) == 0, "no signature");
    const auto copy = f.sys("__Block_copy", {block});
    const auto references = f.engine.read32(copy + 8) & 0xfffe;
    require(copy && copy != block && f.sys("__Block_tryRetain", {copy}) == 1 && (f.engine.read32(copy + 8) & 0xfffe) == references + 2,
            "_Block_tryRetain adds a reference to a heap block");
    f.sys("__Block_release", {copy});
    f.sys("__Block_release", {copy});
    f.engine.write32(block + 8, is_global);
    require(f.sys("__Block_tryRetain", {block}) == 1 && f.engine.read32(block + 8) == is_global, "global blocks are not counted");
    f.sys("__Block_use_RR2", {0});
}

// random(3) with initstate/setstate (misc/libsystem_runtime.cpp).
void test_random_states(Fixture& f) {
    f.sys("_srandom", {1});
    require(f.sys("_random") == 1804289383, "srandom(1) gives the BSD/glibc sequence");
    const auto big = f.process.allocate_guest(256), other = f.process.allocate_guest(256), tiny = f.process.allocate_guest(16);
    const auto own = f.sys("_initstate", {9, big, 256});
    require(own != 0, "initstate returns the previous array");
    const auto first = f.sys("_random"), second = f.sys("_random");
    require(f.sys("_initstate", {9, other, 256}) == big && f.sys("_random") == first && f.sys("_random") == second,
            "the same seed and size repeat the sequence");
    require(f.sys("_setstate", {big}) == other && f.sys("_random") != 0, "setstate switches back");
    require(f.sys("_initstate", {5, tiny, 16}) == big && f.sys("_random") == 84035, "a 16-byte array is the Park-Miller generator");
    require(f.sys("_setstate", {own}) == tiny, "back to the process's own array");
    require(f.sys("_initstate", {1, tiny, 4}) == 0 && f.sys("_setstate", {f.process.allocate_guest(8)}) == 0, "bad arrays fail (EINVAL)");
}

// sigsuspend waits for a handler to run (process/process_model.cpp).
void test_sigsuspend(Fixture& f) {
    static std::atomic<int> handled{0};
    static std::atomic<bool> woke{false};
    static Fixture* fixture = &f;
    const auto handler = f.process.install_function("_bsd_test_usr1", [](transmute::CpuState& s, transmute::GuestMemory&) { ++handled; s.x[0] = 0; });
    const auto raiser = f.process.install_function("_bsd_test_raiser", [](transmute::CpuState& s, transmute::GuestMemory&) {
        const auto raise = fixture->symbol("/usr/lib/libSystem.B.dylib", "_raise");
        const std::array<Address, 1> arguments{30};
        for (int round = 0; round < 200 && !woke; ++round) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            static_cast<void>(alchemy::EngineAdapter(fixture->process.calling_engine()).call(raise, arguments));
        }
        s.x[0] = 0;
    });
    f.sys("_signal", {30, handler});
    const auto thread = f.process.allocate_guest(8), mask = f.process.allocate_guest(4);
    f.engine.write32(mask, 0);
    require(f.sys("_pthread_create", {thread, 0, raiser, 0}) == 0, "pthread_create");
    require(f.sys("_sigsuspend", {mask}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 4 && handled > 0,
            "sigsuspend returns EINTR after the handler ran");
    woke = true;
    require(f.sys("_pthread_join", {f.engine.read64(thread), 0}) == 0, "pthread_join");
    require(f.sys("_pthread_is_threaded_np") == 1, "the process has had a second thread");
    f.sys("_signal", {30, 0});
}

// misc/bsd_extra.cpp.
void test_bsd_extra(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto text = f.text("abcabc");
    require(f.sys("_memrchr", {text, 'b', 6}) == text + 4 && f.sys("_memrchr", {text, 'z', 6}) == 0 && f.sys("_memrchr", {text, 'a', 0}) == 0, "memrchr");
    require(f.sys("_strchrnul", {text, 'c'}) == text + 2 && f.sys("_strchrnul", {text, 'z'}) == text + 6, "strchrnul");
    f.sys("_explicit_bzero", {text, 3});
    require(f.byte(text) == 0 && f.byte(text + 2) == 0 && f.byte(text + 3) == 'a', "explicit_bzero");
    const auto wide = f.process.allocate_guest(16);
    for (const auto& [index, c] : std::array<std::pair<int, char32_t>, 4>{{{0, U'-'}, {1, U'4'}, {2, U'2'}, {3, 0}}})
        f.engine.write32(wide + static_cast<Address>(index) * 4, static_cast<std::uint32_t>(c));
    require(f.sys("_wcstoimax", {wide, 0, 10}) == static_cast<Address>(-42), "wcstoimax");
    require(f.sys("_wctrans", {f.text("toupper")}) == 2 && f.sys("_towctrans", {'a', 2}) == 'A' && f.sys("_towctrans", {'Q', 1}) == 'q',
            "wctrans / towctrans");
    require(f.sys("_wctrans", {f.text("bogus")}) == 0 && errno_value() == 22, "an unknown mapping is EINVAL");
    // psort: qsort's order.
    const auto compare = f.process.install_function("_bsd_test_compare", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        const auto a = static_cast<std::int32_t>(m.read32(s.x[0])), b = static_cast<std::int32_t>(m.read32(s.x[1]));
        s.x[0] = static_cast<Address>(static_cast<std::int64_t>((a > b) - (a < b)));
    });
    const auto values = f.process.allocate_guest(20);
    const std::array<std::int32_t, 5> unsorted{5, -1, 3, 3, 0};
    for (std::size_t index = 0; index < unsorted.size(); ++index) f.engine.write32(values + index * 4, static_cast<std::uint32_t>(unsorted[index]));
    f.sys("_psort", {values, 5, 4, compare});
    for (std::size_t index = 0; index < 5; ++index)
        require(static_cast<std::int32_t>(f.engine.read32(values + index * 4)) == std::array<std::int32_t, 5>{-1, 0, 3, 3, 5}[index], "psort");
    f.sys("_sranddev");
    f.sys("_arc4random_stir");
    require(f.sys("_rpmatch", {f.text("yes")}) == 1 && f.sys("_rpmatch", {f.text("No")}) == 0 &&
            f.sys("_rpmatch", {f.text("?")}) == static_cast<Address>(-1), "rpmatch");
    // getbsize: 512 without BLOCKSIZE; "1k" is 1024 bytes, "1K-blocks".
    const auto header_length = f.process.allocate_guest(4), block_size = f.process.allocate_guest(8);
    f.sys("_unsetenv", {f.text("BLOCKSIZE")});
    require(f.read(f.sys("_getbsize", {header_length, block_size})) == "512-blocks" && f.engine.read32(header_length) == 10 &&
            f.engine.read64(block_size) == 512, "getbsize default");
    f.sys("_setenv", {f.text("BLOCKSIZE"), f.text("1k"), 1});
    require(f.read(f.sys("_getbsize", {header_length, block_size})) == "1K-blocks" && f.engine.read64(block_size) == 1024, "getbsize 1k");
    f.sys("_unsetenv", {f.text("BLOCKSIZE")});
    // timeoff: 1970-01-01 01:00:00 one hour east of UTC is the epoch.
    const auto tm = f.process.allocate_guest(56);
    f.engine.fill_bytes(tm, 0, 56);
    f.engine.write32(tm + 8, 1); f.engine.write32(tm + 12, 1); f.engine.write32(tm + 20, 70);
    require(f.sys("_timeoff", {tm, 3600}) == 0, "timeoff");
    // pwcache.
    require(f.read(f.sys("_user_from_uid", {424242, 0})) == "424242" && f.sys("_user_from_uid", {424242, 1}) == 0, "user_from_uid of an unknown id");
    const auto id = f.process.allocate_guest(4);
    require(f.sys("_uid_from_user", {f.text("no-such-user"), id}) == static_cast<Address>(-1), "uid_from_user of an unknown name");
    // I/O policies.
    require(f.sys("_getiopolicy_np", {0, 0}) == 0 && f.sys("_setiopolicy_np", {0, 0, 3}) == 0 && f.sys("_getiopolicy_np", {0, 0}) == 3,
            "process I/O policy");
    require(f.sys("_setiopolicy_np", {0, 1, 2}) == 0 && f.sys("_getiopolicy_np", {0, 1}) == 2 && f.sys("_getiopolicy_np", {0, 0}) == 3,
            "thread I/O policy");
    require(f.sys("_setiopolicy_np", {1, 0, 0}) == static_cast<Address>(-1) && errno_value() == 22, "an unknown type is EINVAL");
    // Fortified copies.
    const auto target = f.process.allocate_guest(8);
    f.engine.fill_bytes(target, 0x55, 8);
    require(f.sys("___stpcpy_chk", {target, f.text("abc"), 8}) == target + 3 && f.read(target) == "abc", "__stpcpy_chk");
    f.engine.fill_bytes(target, 0x55, 8);
    require(f.sys("___stpncpy_chk", {target, f.text("ab"), 5, 8}) == target + 2 && f.byte(target + 4) == 0 && f.byte(target + 5) == 0x55,
            "__stpncpy_chk pads to n");
    require(f.sys("___memccpy_chk", {target, f.text("hello"), 'l', 5, 8}) == target + 3, "__memccpy_chk stops after c");
    // fmtcheck.
    const auto suspect = f.text("%d items of %s"), fallback = f.text("%i things of %s, %f");
    require(f.sys("_fmtcheck", {suspect, fallback}) == suspect, "fmtcheck accepts a compatible prefix");
    const auto wrong = f.text("%s items");
    const auto star = f.text("%*d"), plain = f.text("%d");
    require(f.sys("_fmtcheck", {wrong, fallback}) == fallback && f.sys("_fmtcheck", {star, plain}) == plain, "fmtcheck rejects");
    const auto longs = f.text("%lx");
    require(f.sys("_fmtcheck", {longs, f.text("%ld")}) == longs, "fmtcheck: %lx matches %ld");
    // ctype helpers.
    require(f.sys("___istype", {'a', 0x100}) == 1 && f.sys("___istype", {'1', 0x100}) == 0 && f.sys("___isctype", {300, 0x100}) == 0 &&
            f.sys("___tolower_l", {'A', 0}) == 'a' && f.sys("___toupper_l", {'z', 0}) == 'Z' &&
            f.sys("____tolower_l", {'Q', 0}) == 'q' && f.sys("____toupper_l", {'q', 0}) == 'Q', "ctype helpers");
    require(f.engine.read64(f.symbol("/usr/lib/libSystem.B.dylib", "__CurrentRuneLocale")) ==
            f.symbol("/usr/lib/libSystem.B.dylib", "__DefaultRuneLocale"), "_CurrentRuneLocale is the C locale");
}

// Streams without descriptors and the scanf/wide stdio family (fs/memory_streams.cpp,
// fs/files.cpp, misc/native.cpp).
void test_memory_streams(Fixture& f) {
    const auto sys = "/usr/lib/libSystem.B.dylib";
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto variadic = [&f, sys](std::string_view name, std::initializer_list<Address> fixed, std::initializer_list<Address> rest) {
        alchemy::CallRegs registers;
        std::size_t index = 0;
        for (const auto value : fixed) registers.x[index++] = value;
        for (const auto value : rest) registers.push_variadic(value);
        return alchemy::engine_call_regs(f.engine, f.symbol(sys, name), registers).x0;
    };
    const auto wide = [&f](std::u32string_view text) {
        const auto address = f.process.allocate_guest((text.size() + 1) * 4);
        for (std::size_t index = 0; index <= text.size(); ++index)
            f.engine.write32(address + index * 4, index < text.size() ? static_cast<std::uint32_t>(text[index]) : 0);
        return address;
    };
    // fmemopen "w+": printf into the buffer, read it back.
    const auto buffer = f.process.allocate_guest(32), line = f.process.allocate_guest(32);
    f.engine.fill_bytes(buffer, 0x55, 32);
    const auto memory = f.sys("_fmemopen", {buffer, 32, f.text("w+")});
    require(memory != 0 && f.byte(buffer) == 0, "fmemopen w+ starts empty");
    require(variadic("_fprintf", {memory, f.text("x=%d")}, {5}) == 3 && f.read(buffer) == "x=5", "fprintf into a fmemopen buffer");
    require(f.sys("_fseek", {memory, 0, 2}) == 0 && f.sys("_ftell", {memory}) == 3, "SEEK_END is the contents' end");
    f.sys("_rewind", {memory});
    require(f.sys("_fgets", {line, 32, memory}) == line && f.read(line) == "x=5", "fgets reads it back");
    require(f.sys("_fileno", {memory}) == static_cast<Address>(-1) && errno_value() == 9, "no descriptor");
    require(f.sys("_setvbuf", {memory, 0, 1, 0}) == 0 && f.sys("_setlinebuf", {memory}) == 0 && f.sys("_fpurge", {memory}) == 0,
            "buffering modes are accepted");
    require(f.sys("_fclose", {memory}) == 0, "fclose");
    // A full buffer: the write is short.
    const auto small = f.process.allocate_guest(4);
    const auto tight = f.sys("_fmemopen", {small, 4, f.text("w")});
    require(f.sys("_fwrite", {f.text("abcdef"), 1, 6, tight}) == 4 && f.sys("_ferror", {tight}) == 1, "writes past the end are short");
    f.sys("_fclose", {tight});
    // fmemopen "r" with fscanf, and the va_list forms.
    const auto input = f.text("12 abc rest");
    const auto reader = f.sys("_fmemopen", {input, 11, f.text("r")});
    const auto number = f.process.allocate_guest(8), word = f.process.allocate_guest(16), set = f.process.allocate_guest(16);
    require(variadic("_fscanf", {reader, f.text("%d %s")}, {number, word}) == 2 && f.engine.read32(number) == 12 && f.read(word) == "abc",
            "fscanf over a fmemopen stream");
    const auto list = f.process.allocate_guest(16);
    f.engine.write64(list, set);
    require(f.sys("_vfscanf", {reader, f.text(" %[a-s]"), list}) == 1 && f.read(set) == "res", "vfscanf with a scan set");
    f.sys("_fclose", {reader});
    f.engine.write64(list, number); f.engine.write64(list + 8, word);
    require(f.sys("_vsscanf", {f.text("7 eight"), f.text("%d %s"), list}) == 2 && f.engine.read32(number) == 7 && f.read(word) == "eight",
            "vsscanf");
    // open_memstream: *bufp/*sizep follow fflush and fclose.
    const auto cells = f.process.allocate_guest(16);
    const auto dynamic = f.sys("_open_memstream", {cells, cells + 8});
    require(dynamic != 0, "open_memstream");
    f.sys("_fputs", {f.text("hello"), dynamic});
    require(f.sys("_fflush", {dynamic}) == 0 && f.engine.read64(cells + 8) == 5 && f.read(f.engine.read64(cells)) == "hello", "after fflush");
    variadic("_fprintf", {dynamic, f.text("%d")}, {42});
    require(f.sys("_fclose", {dynamic}) == 0 && f.engine.read64(cells + 8) == 7 && f.read(f.engine.read64(cells)) == "hello42", "after fclose");
    f.sys("_free", {f.engine.read64(cells)});
    // open_wmemstream: UTF-8 in, wchar_t out; wide printf and fputws.
    const auto wide_stream = f.sys("_open_wmemstream", {cells, cells + 8});
    f.sys("_fputs", {f.text("h\xc3\xa9"), wide_stream});
    require(f.sys("_fwide", {wide_stream, 1}) == 1 && f.sys("_fwide", {wide_stream, static_cast<Address>(-1)}) == 1, "fwide sets the orientation once");
    f.engine.write64(list, 9);
    require(f.sys("_vfwprintf", {wide_stream, wide(U"n=%d"), list}) == 3, "vfwprintf counts wide characters");
    f.sys("_fputws", {wide(U"!"), wide_stream});
    f.sys("_fclose", {wide_stream});
    const auto text = f.engine.read64(cells);
    require(f.engine.read64(cells + 8) == 6 && f.engine.read32(text) == 'h' && f.engine.read32(text + 4) == 0xe9 &&
            f.engine.read32(text + 8) == 'n' && f.engine.read32(text + 20) == '!' && f.engine.read32(text + 24) == 0, "open_wmemstream");
    f.sys("_free", {text});
    // funopen: the guest's functions with the cookie.
    static std::string written;
    static bool closed = false;
    const auto writer = f.process.install_function("_gaps_funopen_write", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        require(s.x[0] == 0x1234, "the cookie reaches writefn");
        for (std::uint64_t index = 0; index < static_cast<std::uint32_t>(s.x[2]); ++index) written.push_back(static_cast<char>(m.read8(s.x[1] + index)));
        s.x[0] = static_cast<std::uint32_t>(s.x[2]);
    });
    const auto feeder = f.process.install_function("_gaps_funopen_read", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        const auto count = std::min<std::uint64_t>(static_cast<std::uint32_t>(s.x[2]), 4);
        for (std::uint64_t index = 0; index < count; ++index) m.write8(s.x[1] + index, 'Z');
        s.x[0] = count;
    });
    const auto closer = f.process.install_function("_gaps_funopen_close", [](transmute::CpuState& s, transmute::GuestMemory&) { closed = true; s.x[0] = 0; });
    const auto custom = f.sys("_funopen", {0x1234, 0, writer, 0, closer});
    require(f.sys("_fwrite", {f.text("abc"), 1, 3, custom}) == 3 && written == "abc", "funopen writefn");
    require(f.sys("_fseek", {custom, 0, 0}) == static_cast<Address>(-1) && errno_value() == 29, "no seekfn: ESPIPE");
    require(f.sys("_fclose", {custom}) == 0 && closed, "closefn runs at fclose");
    const auto source = f.sys("_funopen", {0, feeder, 0, 0, 0});
    const auto bytes = f.process.allocate_guest(8);
    require(f.sys("_fread", {bytes, 1, 6, source}) == 6 && f.byte(bytes) == 'Z' && f.byte(bytes + 5) == 'Z', "funopen readfn");
    f.sys("_fclose", {source});
    require(f.sys("_funopen", {0, 0, 0, 0, 0}) == 0 && errno_value() == 22, "funopen needs a read or write function");
    require(f.read(f.sys("_ctermid", {0})) == "/dev/tty", "ctermid");
    // Darwin accepts the whole prefix in an explicit writable directory.
    const auto temporary = alchemy::guest_path_string(std::filesystem::temp_directory_path());
    f.sys("_setenv", {f.text("TMPDIR"), f.text(temporary), 1});
    const auto name = f.sys("_tempnam", {f.text(temporary), f.text("abcdefg")});
    const auto expected = temporary + (temporary.ends_with('/') ? "" : "/") + "abcdefg";
    require(name && f.read(name).starts_with(expected) && f.read(name).size() == expected.size() + 6, "tempnam");
    f.sys("_free", {name});
    const auto default_name = f.sys("_tempnam", {0, 0});
    require(default_name && f.read(default_name).starts_with("/var/tmp/tmp."), "tempnam prefers P_tmpdir over TMPDIR");
    f.sys("_free", {default_name});
    f.sys("_unsetenv", {f.text("TMPDIR")});
}

// B10c: malloc zone diagnostics, telldir/seekdir, getwd, the *at forms, RFC 3542 extension headers.
void test_bsd_more(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto zone = f.sys("_malloc_default_zone");
    const auto block = f.sys("_malloc", {32});
    require(f.sys("_malloc_zone_check", {zone}) == 1 && f.sys("_malloc_zone_check", {0}) == 1, "malloc_zone_check");
    require(f.sys("_malloc_zone_claimed_address", {zone, block}) == 1 && f.sys("_malloc_zone_claimed_address", {zone, 0x1000}) == 0,
            "malloc_zone_claimed_address");
    require(f.sys("_malloc_make_nonpurgeable", {block}) == 0 && f.sys("_malloc_engaged_nano") == 0, "purgeable and nano");
    f.sys("_free", {block});
    // telldir/seekdir over a directory of three files.
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-bsd-more";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory);
    for (const auto* name : {"a", "b", "c"}) std::ofstream(directory / name) << name;
    const auto guest_directory = alchemy::guest_path_string(directory);
    const auto handle = f.sys("_opendir", {f.text(guest_directory)});
    require(handle != 0, "opendir");
    const auto entry_name = [&f](Address entry) { return f.read(entry + 21); };   // struct dirent: d_name at 21
    std::vector<std::string> names;
    Address position = 0;
    for (Address entry; (entry = f.sys("_readdir", {handle}));) {
        names.push_back(entry_name(entry));
        if (names.size() == 1) position = f.sys("_telldir", {handle});
    }
    f.sys("_seekdir", {handle, position});
    const auto again = f.sys("_readdir", {handle});
    require(names.size() >= 2 && again && entry_name(again) == names[1], "seekdir back to telldir's position");
    f.sys("_closedir", {handle});
    // getwd; mkpathat_np and mkfifoat relative to AT_FDCWD.
    const auto cwd = f.process.allocate_guest(1024);
    const auto expected = f.process.allocate_guest(1024);
    require(f.sys("_getcwd", {expected, 1024}) == expected && f.sys("_getwd", {cwd}) == cwd && f.read(cwd) == f.read(expected), "getwd is getcwd");
    const auto deep = guest_directory + "/x/y";
    require(f.sys("_mkpathat_np", {static_cast<Address>(-2), f.text(deep), 0755}) == 0 &&
            std::filesystem::is_directory(directory / "x" / "y"), "mkpathat_np");
    require(f.sys("_mkfifoat", {static_cast<Address>(-2), f.text(guest_directory + "/fifo"), 0644}) == static_cast<Address>(-1) &&
            errno_value() == 78, "mkfifoat is ENOSYS, as mkfifo");
    std::filesystem::remove_all(directory, ignored);
    // RFC 3542 destination options.
    const auto buffer = f.process.allocate_guest(16), data = f.process.allocate_guest(8), type = f.process.allocate_guest(4),
               length = f.process.allocate_guest(4), value = f.process.allocate_guest(4);
    f.engine.fill_bytes(buffer, 0xee, 16);
    f.engine.write32(value, 0x11223344);
    require(f.sys("_inet6_opt_init", {buffer, 16}) == 2 && f.byte(buffer + 1) == 1, "inet6_opt_init");
    require(f.sys("_inet6_opt_append", {buffer, 16, 2, 0xc2, 4, 4, data}) == 8 && f.engine.read64(data) == buffer + 4, "inet6_opt_append aligns the data");
    require(f.sys("_inet6_opt_set_val", {f.engine.read64(data), 0, value, 4}) == 4, "inet6_opt_set_val");
    require(f.sys("_inet6_opt_append", {buffer, 16, 8, 0x05, 1, 1, data}) == 11, "a second option");
    require(f.sys("_inet6_opt_finish", {buffer, 16, 11}) == 16 && f.byte(buffer + 11) == 1 && f.byte(buffer + 12) == 3, "PadN to 16");
    require(f.sys("_inet6_opt_next", {buffer, 16, 0, type, length, data}) == 8 && f.byte(type) == 0xc2 && f.engine.read32(length) == 4 &&
            f.engine.read32(f.engine.read64(data)) == 0x11223344, "inet6_opt_next");
    require(f.sys("_inet6_opt_next", {buffer, 16, 8, type, length, data}) == 11 && f.byte(type) == 0x05, "the second option");
    require(f.sys("_inet6_opt_next", {buffer, 16, 11, type, length, data}) == 0xffffffffULL, "padding is skipped to the end");
    require(f.sys("_inet6_opt_find", {buffer, 16, 0, 0x05, length, data}) == 11, "inet6_opt_find");
    // Type 0 routing header with two addresses.
    const auto routing = f.process.allocate_guest(40), reversed = f.process.allocate_guest(40), address = f.process.allocate_guest(16);
    require(f.sys("_inet6_rth_space", {0, 2}) == 40 && f.sys("_inet6_rth_init", {routing, 40, 0, 2}) == routing, "inet6_rth_init");
    for (std::uint8_t index = 1; index <= 2; ++index) {
        f.engine.fill_bytes(address, index, 16);
        require(f.sys("_inet6_rth_add", {routing, address}) == 0, "inet6_rth_add");
    }
    require(f.sys("_inet6_rth_add", {routing, address}) == 0xffffffffULL && f.sys("_inet6_rth_segments", {routing}) == 2 &&
            f.sys("_inet6_rth_getaddr", {routing, 1}) == routing + 24, "a full routing header");
    require(f.sys("_inet6_rth_reverse", {routing, reversed}) == 0 && f.byte(reversed + 8) == 2 && f.byte(reversed + 24) == 1 &&
            f.byte(reversed + 3) == 2, "inet6_rth_reverse");
    require(f.sys("_inet6_option_space", {4}) == 20, "inet6_option_space");
}

// B11: Mach user-library helpers, libproc dirty tracking, membership UUIDs, frame-pointer
// backtraces, minherit, the *64 statfs forms, atof_l, querylocale, setmode/getmode, the
// *printf_l forms and the spawn arch preferences.
void test_b11(Fixture& f) {
    const auto sys = "/usr/lib/libSystem.B.dylib";
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto self = f.engine.read32(f.symbol(sys, "_mach_task_self_"));
    require(f.sys("_mach_task_is_self", {self}) == 1 && f.sys("_mach_task_is_self", {self + 1}) == 0, "mach_task_is_self");
    const auto cell = f.process.allocate_guest(8);
    f.sys("_mig_allocate", {cell, 16384});
    const auto region = f.engine.read64(cell);
    require(region != 0, "mig_allocate");
    static_cast<transmute::GuestMemory&>(f.engine).write8(region, 1);
    require(f.sys("_mach_vm_behavior_set", {self, region, 16384, 4}) == 0 && f.sys("_mach_vm_behavior_set", {self, region, 16384, 99}) == 4,
            "mach_vm_behavior_set");
    f.sys("_mig_deallocate", {region, 16384});
    const auto copy = f.process.allocate_guest(8);
    require(f.sys("_mig_strncpy", {copy, f.text("hello"), 4}) == 4 && f.read(copy) == "hel" && f.sys("_mig_strncpy", {copy, f.text("x"), 0}) == 0,
            "mig_strncpy");
    const auto version = f.process.allocate_guest(512);
    require(f.sys("_host_kernel_version", {0, version}) == 0 && !f.read(version).empty(), "host_kernel_version");
    // libproc dirty tracking of this process.
    const auto pid = f.sys("_getpid"), flags = f.process.allocate_guest(4);
    require(f.sys("_proc_set_dirty", {pid, 1}) == 22, "dirty needs tracking");
    require(f.sys("_proc_track_dirty", {pid, 3}) == 0 && f.sys("_proc_set_dirty", {pid, 1}) == 0 && f.sys("_proc_get_dirty", {pid, flags}) == 0 &&
            f.engine.read32(flags) == 7, "tracked, idle exit allowed, dirty");
    require(f.sys("_proc_set_dirty", {pid + 1, 1}) == 1, "another process: EPERM");
    const auto major = f.process.allocate_guest(4), minor = f.process.allocate_guest(4);
    require(f.sys("_proc_libversion", {major, minor}) == 0 && f.engine.read32(major) == 1, "proc_libversion");
    // Membership UUIDs.
    const auto uuid = f.process.allocate_guest(16), id = f.process.allocate_guest(4), type = f.process.allocate_guest(4);
    require(f.sys("_mbr_gid_to_uuid", {20, uuid}) == 0 && f.sys("_mbr_uuid_to_id", {uuid, id, type}) == 0 && f.engine.read32(id) == 20 &&
            f.engine.read32(type) == 1, "a group UUID round trip");
    require(f.sys("_getpwuuid", {uuid}) == 0, "a group UUID is no user");
    const std::vector<std::uint8_t> user{0xff, 0xff, 0xee, 0xee, 0xdd, 0xdd, 0xcc, 0xcc, 0xbb, 0xbb, 0xaa, 0xaa, 0, 6, 0x79, 0x32};
    f.engine.write_bytes(uuid, user);
    require(f.sys("_mbr_uuid_to_id", {uuid, id, type}) == 0 && f.engine.read32(id) == 424242 && f.engine.read32(type) == 0, "a user UUID");
    static_cast<transmute::GuestMemory&>(f.engine).write8(uuid, 0x12);
    require(f.sys("_mbr_uuid_to_id", {uuid, id, type}) == 2, "another UUID: ENOENT");
    // Frame-pointer backtraces.
    const auto frames = f.process.allocate_guest(64), addresses = f.process.allocate_guest(32);
    const auto code = f.process.allocate_guest(16);
    f.engine.write32(code, 0xd65f03c0); f.engine.write32(code + 4, 0xd65f03c0);
    f.engine.set_memory_access(code, true, false, true);
    f.engine.write64(frames, frames + 32); f.engine.write64(frames + 8, code);
    f.engine.write64(frames + 32, 0); f.engine.write64(frames + 40, code + 4);
    require(f.sys("_backtrace_from_fp", {frames, addresses, 4}) == 2 && f.engine.read64(addresses) == code &&
            f.engine.read64(addresses + 8) == code + 4, "backtrace_from_fp");
    f.engine.write64(frames, (1ULL << 60) | (frames + 32));
    f.engine.write64(frames + 32, frames);
    require(f.sys("_backtrace_from_fp", {frames + 32, addresses, 4}) == 2 &&
            f.engine.read64(addresses) == code + 4 && f.engine.read64(addresses + 8) == code,
            "frame traversal crosses stacks and terminates on repeated frame pointers");
    require(f.sys("_backtrace_from_fp", {frames, 1, 1}) == 0, "backtrace rejects inaccessible output");
    const auto offsets = f.process.allocate_guest(20), none = f.process.allocate_guest(8);
    f.engine.fill_bytes(offsets, 0x55, 20);
    f.engine.write64(none, 0);
    f.sys("_backtrace_image_offsets", {none, offsets, 1});
    require(f.engine.read64(offsets) == 0 && f.engine.read32(offsets + 16) == 0, "no image: zeros");
    // statfs64, atof_l, querylocale.
    const auto statistics = f.process.allocate_guest(4096);
    require(f.sys("_statfs64", {f.text(alchemy::guest_path_string(std::filesystem::temp_directory_path())), statistics}) == 0, "statfs64");
    alchemy::CallRegs number;
    number.x[0] = f.text("2.5");
    require(alchemy::engine_call_regs(f.engine, f.symbol(sys, "_atof_l"), number).d(0) == 2.5, "atof_l");
    require(f.read(f.sys("_querylocale", {0x3f, 0})) == "C" && f.sys("_querylocale", {0, 0}) == 0, "querylocale");
    // QLab's: no shared-cache constants, the macOS version, a thread's adopted voucher.
    require(f.sys("__dyld_is_objc_constant", {0, f.text("x")}) == 0, "_dyld_is_objc_constant");
    const auto system_version = f.process.allocate_guest(12);
    require(f.sys("_os_system_version_get_current_version", {system_version}) == 0 && f.engine.read32(system_version) == 14 &&
            f.engine.read32(system_version + 4) == 0 && f.engine.read32(system_version + 8) == 0 && f.sys("_os_system_version_get_current_version", {0}) == 22,
            "os_system_version_get_current_version");
    require(f.sys("_voucher_adopt", {0x1230}) == 0 && f.sys("_voucher_adopt", {0x4560}) == 0x1230 && f.sys("_voucher_adopt", {0}) == 0x4560,
            "voucher_adopt returns the voucher it replaces");
    require(f.sys("_voucher_copy", {}) == 0 && f.sys("_voucher_copy_without_importance", {}) == 0,
            "voucher_copy: NULL while the thread has adopted none");
    // setmode/getmode.
    const auto mask = f.sys("_umask", {0}) & 0777;
    f.sys("_umask", {mask});
    const auto apply = [&](std::string_view text, Address mode) {
        const auto set = f.sys("_setmode", {f.text(text)});
        require(set != 0, "setmode " + std::string(text));
        const auto result = f.sys("_getmode", {set, mode}) & 0xffff;
        f.sys("_free", {set});
        return result;
    };
    require(apply("755", 0100600) == 0100755, "an octal mode");
    require(apply("u+x,go-w", 0100664) == 0100744, "symbolic clauses");
    require(apply("a=r", 0100777) == 0100444, "a=r");
    require(apply("=w", 0100644) == ((0100644 & ~(07777 & ~mask)) | (0222 & ~mask)), "the umask applies without who");
    require(f.sys("_setmode", {f.text("u+q")}) == 0 && errno_value() == 22, "a bad mode");
    // The *printf_l forms.
    const auto buffer = f.process.allocate_guest(32);
    alchemy::CallRegs print;
    print.x[0] = buffer; print.x[1] = 0; print.x[2] = f.text("%d-%s");
    print.push_variadic(Address{7});
    print.push_variadic(f.text("x"));
    require(alchemy::engine_call_regs(f.engine, f.symbol(sys, "_sprintf_l"), print).x0 == 3 && f.read(buffer) == "7-x", "sprintf_l");
    const auto list = f.process.allocate_guest(8);
    f.engine.write64(list, 12345);
    require(f.sys("_vsnprintf_l", {buffer, 4, 0, f.text("%d"), list}) == 5 && f.read(buffer) == "123", "vsnprintf_l");
    // Spawn arch preferences.
    const auto attributes = f.process.allocate_guest(8), types = f.process.allocate_guest(8), subtypes = f.process.allocate_guest(8),
               count = f.process.allocate_guest(8);
    require(f.sys("_posix_spawnattr_init", {attributes}) == 0, "posix_spawnattr_init");
    f.engine.write32(types, 0x0100000c); f.engine.write32(subtypes, 0);
    require(f.sys("_posix_spawnattr_setarchpref_np", {attributes, 1, types, subtypes, count}) == 0 && f.engine.read64(count) == 1, "setarchpref arm64");
    f.engine.write32(types, 0x01000007);
    require(f.sys("_posix_spawnattr_setarchpref_np", {attributes, 1, types, subtypes, count}) == 45, "x86_64 is not available");
    require(f.sys("_posix_spawnattr_getarchpref_np", {attributes, 1, types, subtypes, count}) == 0 && f.engine.read32(types) == 0x0100000c &&
            f.engine.read32(subtypes) == 0xffffffffU, "getarchpref");
    f.sys("_posix_spawnattr_destroy", {attributes});
}

// ITIMER_REAL (process/process_model.cpp): SIGALRM from a timer thread.
void test_itimers(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    static std::atomic<int> alarms{0};
    const auto handler = f.process.install_function("_gaps_sigalrm", [](transmute::CpuState& s, transmute::GuestMemory&) { ++alarms; s.x[0] = 0; });
    f.sys("_signal", {14, handler});
    const auto value = f.process.allocate_guest(32), old = f.process.allocate_guest(32);
    // One shot in 20 ms: getitimer sees it pending, then the handler runs once.
    f.engine.fill_bytes(value, 0, 32);
    f.engine.write64(value + 24, 20000);   // it_value.tv_usec
    require(f.sys("_setitimer", {0, value, old}) == 0 && f.sys("_getitimer", {0, old}) == 0 && f.engine.read64(old + 24) > 0,
            "setitimer arms ITIMER_REAL");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (alarms < 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(alarms == 1, "SIGALRM ran the handler");
    require(f.sys("_getitimer", {0, old}) == 0 && f.engine.read64(old + 16) == 0 && f.engine.read64(old + 24) == 0, "a fired one-shot is disarmed");
    // A repeating timer, stopped by a zero value.
    f.engine.write64(value + 8, 10000); f.engine.write64(value + 24, 10000);
    require(f.sys("_setitimer", {0, value, 0}) == 0, "repeating timer");
    while (alarms < 4 && std::chrono::steady_clock::now() < deadline + std::chrono::seconds(5)) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    f.engine.fill_bytes(value, 0, 32);
    require(alarms >= 4 && f.sys("_setitimer", {0, value, old}) == 0 && f.engine.read64(old + 8) == 10000, "the period repeats it, old value returned");
    // alarm: the previous seconds left, rounded up; alarm(0) disarms.
    require(f.sys("_alarm", {5}) == 0 && f.sys("_alarm", {0}) == 5, "alarm returns the seconds left");
    // ualarm, waited for with sigsuspend.
    const auto before = alarms.load();
    const auto mask = f.process.allocate_guest(4);
    f.engine.write32(mask, 0);
    require(f.sys("_ualarm", {20000, 20000}) == 0, "ualarm");   // repeating, so an early alarm cannot leave sigsuspend waiting
    require(f.sys("_sigsuspend", {mask}) == UINT64_MAX && errno_value() == 4 && alarms > before, "sigsuspend wakes for SIGALRM");
    require(f.sys("_ualarm", {0, 0}) > 0, "ualarm(0) disarms and returns the time left");
    // Both CPU timers have their own deadline. A null replacement is a
    // query, and a disarmed timer can retain a nonzero reload period.
    for (const auto kind : {1U, 2U}) {
        f.engine.fill_bytes(value, 0, 32);
        f.engine.write64(value, kind);
        f.engine.write64(value + 16, 20);
        require(f.sys("_setitimer", {kind, value, old}) == 0 && !f.engine.read64(old + 16), "arm CPU timer");
    }
    for (const auto kind : {1U, 2U}) {
        require(f.sys("_setitimer", {kind, 0, old}) == 0 && f.engine.read64(old) == kind &&
                f.engine.read64(old + 16) > 0 && f.engine.read64(old + 16) <= 20, "query CPU timer without disarming");
        f.engine.write64(value + 16, 100000001);
        require(f.sys("_setitimer", {kind, value, 0}) == UINT64_MAX && errno_value() == 22, "CPU timer overflow");
        f.engine.write64(value + 16, 0);
        require(f.sys("_setitimer", {kind, value, old}) == 0 && f.engine.read64(old) == kind &&
                f.sys("_getitimer", {kind, old}) == 0 && f.engine.read64(old) == 2 &&
                !f.engine.read64(old + 16) && !f.engine.read64(old + 24), "disarm CPU timer preserving period");
    }
    require(f.sys("_setitimer", {3, value, 0}) == UINT64_MAX && errno_value() == 22, "an unknown timer is EINVAL");
    f.sys("_signal", {14, 0});
}

// fs/wordexp.cpp; getvfsbyname and getdate (misc/bsd_extra.cpp).
void test_b16(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto set = [&f](std::string_view name, std::string_view value) { f.sys("_setenv", {f.text(name), f.text(value), 1}); };
    const auto we = f.process.allocate_guest(24);
    f.engine.fill_bytes(we, 0, 24);
    const auto words = [&f, we] {
        std::vector<std::string> result;
        const auto vector = f.engine.read64(we + 8), offsets = f.engine.read64(we + 16);
        for (std::uint64_t k = 0; k < f.engine.read64(we); ++k) result.push_back(f.read(f.engine.read64(vector + (offsets + k) * 8)));
        return result;
    };
    const auto expand = [&f, we, &words](std::string_view input, std::uint64_t flags = 0) {
        const auto status = f.sys("_wordexp", {f.text(input), we, flags});
        return std::make_pair(status, status == 0 ? words() : std::vector<std::string>{});
    };
    set("WE_FOO", "a b");
    set("HOME", "/Users/test");
    set("WE_EMPTY", "");
    // Quotes, parameters, tilde, arithmetic, defaults, splitting and escapes.
    auto [status, result] = expand("x $WE_FOO 'q r' \"$WE_FOO\" ~/d ${WE_FOO#a} ${#WE_FOO} $((1+2*3)) $(( (7-1) % 4 << 2 )) ${WE_UNSET:-def} a\\ b");
    require(status == 0 && (result == std::vector<std::string>{"x", "a", "b", "q r", "a b", "/Users/test/d", "b", "3", "7", "8", "def", "a b"}),
            "wordexp expands, splits and removes quotes");
    f.sys("_wordfree", {we});
    require(f.engine.read64(we) == 0 && f.engine.read64(we + 8) == 0, "wordfree");
    std::tie(status, result) = expand("\"\" $WE_EMPTY \"$WE_EMPTY\" ${WE_FOO:+set} ${WE_NEW=made} $WE_NEW ${WE_FOO%% *}");
    require(status == 0 && (result == std::vector<std::string>{"", "", "set", "made", "made", "a"}), "empty words and the ${} operators");
    f.sys("_wordfree", {we});
    set("IFS", ":");
    set("WE_LIST", "a::b");
    std::tie(status, result) = expand("$WE_LIST");
    require(status == 0 && (result == std::vector<std::string>{"a", "", "b"}), "IFS splitting keeps empty fields");
    f.sys("_wordfree", {we});
    f.sys("_unsetenv", {f.text("IFS")});
    // Errors: no shell grammar, no command substitution with WRDE_NOCMD, WRDE_UNDEF, unbalanced quotes.
    require(f.sys("_wordexp", {f.text("a|b"), we, 0}) == 1 && f.sys("_wordexp", {f.text("a;b"), we, 0}) == 1, "WRDE_BADCHAR");
    require(f.sys("_wordexp", {f.text("$(ls)"), we, 0x04}) == 3 && f.sys("_wordexp", {f.text("`ls`"), we, 0x04}) == 3, "WRDE_CMDSUB");
    require(f.sys("_wordexp", {f.text("$WE_NOPE"), we, 0x20}) == 2 && f.sys("_wordexp", {f.text("${WE_NOPE?}"), we, 0}) == 2, "WRDE_BADVAL");
    require(f.sys("_wordexp", {f.text("'open"), we, 0}) == 6 && f.sys("_wordexp", {f.text("$((1/0))"), we, 0}) == 6, "WRDE_SYNTAX");
    // WRDE_DOOFFS reserves slots; WRDE_APPEND adds to the list.
    f.engine.write64(we + 16, 2);
    require(f.sys("_wordexp", {f.text("x"), we, 0x02}) == 0 && f.engine.read64(f.engine.read64(we + 8)) == 0 &&
            f.engine.read64(f.engine.read64(we + 8) + 8) == 0, "WRDE_DOOFFS");
    require(f.sys("_wordexp", {f.text("y z"), we, 0x02 | 0x01}) == 0 && (words() == std::vector<std::string>{"x", "y", "z"}), "WRDE_APPEND");
    require(f.sys("_wordexp", {f.text("w"), we, 0x02 | 0x08}) == 0 && (words() == std::vector<std::string>{"w"}), "WRDE_REUSE");
    f.sys("_wordfree", {we});
    // Pathname expansion; a quoted pattern stays literal.
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-wordexp";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory);
    for (const auto* name : {"a1.txt", "a2.txt", "b.dat"}) std::ofstream(directory / name) << name;
    const auto guest_directory = alchemy::guest_path_string(directory);
    std::tie(status, result) = expand(guest_directory + "/*.txt '" + guest_directory + "/*.txt' " + guest_directory + "/none*");
    require(status == 0 && (result == std::vector<std::string>{guest_directory + "/a1.txt", guest_directory + "/a2.txt",
                                                               guest_directory + "/*.txt", guest_directory + "/none*"}), "pathname expansion");
    f.sys("_wordfree", {we});

    // getvfsbyname: the type statfs reports for the temporary directory's volume.
    const auto statistics = f.process.allocate_guest(2168);
    require(f.sys("_statfs", {f.text(guest_directory), statistics}) == 0, "statfs for getvfsbyname");
    const auto type = f.read(statistics + 72);
    const auto configuration = f.process.allocate_guest(40);
    require(f.sys("_getvfsbyname", {f.text(type), configuration}) == 0 && f.read(configuration + 4) == type &&
            f.engine.read32(configuration + 24) >= 1, "getvfsbyname of a mounted type");
    require(f.sys("_getvfsbyname", {f.text("nosuchfs"), configuration}) == UINT64_MAX && errno_value() == 2, "getvfsbyname of an unknown type");

    // getdate over a DATEMSK template file.
    const auto getdate_err = f.symbol("/usr/lib/libSystem.B.dylib", "_getdate_err");
    f.sys("_unsetenv", {f.text("DATEMSK")});
    require(f.sys("_getdate", {f.text("2024-03-05 10:30")}) == 0 && f.engine.read32(getdate_err) == 1, "getdate without DATEMSK");
    std::ofstream(directory / "templates") << "%Y-%m-%d %H:%M\n%H:%M\n";
    set("DATEMSK", guest_directory + "/templates");
    const auto when = f.sys("_getdate", {f.text("2024-03-05 10:30")});
    require(when != 0 && f.engine.read32(when + 20) == 124 && f.engine.read32(when + 16) == 2 && f.engine.read32(when + 12) == 5 &&
            f.engine.read32(when + 8) == 10 && f.engine.read32(when + 4) == 30 && f.engine.read32(when) == 0 && f.engine.read32(when + 24) == 2,
            "getdate with a full template (a Tuesday)");
    const auto later = f.sys("_getdate", {f.text("23:59")});
    require(later != 0 && f.engine.read32(later + 8) == 23 && f.engine.read32(later + 4) == 59, "getdate with a time only");
    require(f.sys("_getdate", {f.text("not a date")}) == 0 && f.engine.read32(getdate_err) == 7, "getdate without a matching template");
    set("DATEMSK", guest_directory);
    // A directory: 4 (not a regular file), or 2 where the host cannot open a directory as a stream.
    require(f.sys("_getdate", {f.text("10:30")}) == 0 && (f.engine.read32(getdate_err) == 4 || f.engine.read32(getdate_err) == 2),
            "getdate with a directory as DATEMSK");
    f.sys("_unsetenv", {f.text("DATEMSK")});
    std::filesystem::remove_all(directory, ignored);

    // BSD <vis.h>: vis/strvis/strnvis/strvisx/unvis/strunvis/strunvisx round-trips.
    {
        const auto enc = f.process.allocate_guest(256);
        const auto dec = f.process.allocate_guest(256);
        const auto src = f.text("hi\t\n\\A\x01\xff");
        const auto vis_len = f.sys("_strvis", {enc, src, 0x0002 /*VIS_CSTYLE*/ | 0x0008 /*VIS_TAB*/ | 0x0010 /*VIS_NL*/});
        require(vis_len > 0 && f.read(enc).find("\\t\\n\\\\") != std::string::npos, "strvis CSTYLE encoding failed");
        const auto dec_len = f.sys("_strunvis", {dec, enc});
        require(dec_len == 8 && f.read(dec) == "hi\t\n\\A\x01\xff", "strunvis round-trip failed");
        // HTTP1808 (%XX) round-trip via strvis / strunvisx.
        const auto http_len = f.sys("_strvis", {enc, f.text("a b/c"), 0x0080 /*VIS_HTTP1808*/});
        require(http_len > 0 && f.read(enc) == "a%20b%2fc", "strvis HTTP1808 failed: " + f.read(enc));
        require(f.sys("_strunvisx", {dec, enc, 0x0080}) == 5 && f.read(dec) == "a b/c", "strunvisx HTTP1808 failed");
        // strnvis respects destination buffer size (ENOSPC).
        require(f.sys("_strnvis", {enc, 3, f.text("hello"), 0}) == UINT64_MAX && errno_value() == 28, "strnvis ENOSPC check failed");
    }
}

// B17 (process/identity.cpp, fs/files.cpp): the gaps the audited apps reach.
void test_b17(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    // ctermid_r, times, getrusage(RUSAGE_CHILDREN).
    const auto buffer = f.process.allocate_guest(64);
    require(f.sys("_ctermid_r", {buffer}) == buffer && f.read(buffer) == "/dev/tty" && f.sys("_ctermid_r", {0}) == 0, "ctermid_r");
    const auto tms = f.process.allocate_guest(32);
    require(f.sys("_times", {tms}) > 0 && f.engine.read64(tms + 16) == 0 && f.engine.read64(tms + 24) == 0, "times (no children reaped)");
    const auto usage = f.process.allocate_guest(144);
    require(f.sys("_getrusage", {0xffffffff, usage}) == 0 && f.engine.read64(usage) == 0 && f.sys("_getrusage", {2, usage}) == UINT64_MAX &&
            errno_value() == 22, "getrusage(RUSAGE_CHILDREN)");
    // sysconf: limits, CLK_TCK, physical pages, an option provided (-1 without an error for one that is not),
    // EINVAL for an unknown name.
    require(f.sys("_sysconf", {3}) == 100 && f.sys("_sysconf", {1}) == 1048576 && f.sys("_sysconf", {71}) == 4096 &&
            f.sys("_sysconf", {200}) > 0 && f.sys("_sysconf", {96}) == 200112, "sysconf");
    f.engine.write32(f.sys("___error"), 0);
    require(f.sys("_sysconf", {41}) == UINT64_MAX && errno_value() == 0 && f.sys("_sysconf", {9999}) == UINT64_MAX && errno_value() == 22,
            "sysconf options and unknown names");
    // getpwent walks the one account; setpwent rewinds.
    const auto first = f.sys("_getpwent");
    require(first != 0 && f.engine.read32(first + 16) == 1000 && f.sys("_getpwent") == 0, "getpwent");
    f.sys("_setpwent");
    require(f.sys("_getpwent") != 0, "setpwent rewinds");
    f.sys("_endpwent");
    // getgrouplist needs the group database (mach/machsys.cpp): machsys_tests.
    // lockf over fcntl locks; lutimes and utimensat(AT_SYMLINK_NOFOLLOW) on a file set its own times.
    // (open's mode is variadic, so the file is made on the host and opened O_RDWR.)
    const auto host_path = std::filesystem::temp_directory_path() / "alchemy-b17-lockf";
    std::ofstream(host_path) << "0123456789";
    const auto path = alchemy::guest_path_string(host_path);
    const auto fd = f.sys("_open", {f.text(path), 2});
    require(fd < 1024, "lockf file");
    require(f.sys("_lockf", {fd, 2, 0}) == 0 && f.sys("_lockf", {fd, 3, 0}) == 0 && f.sys("_lockf", {fd, 0, 0}) == 0 &&
            f.sys("_lockf", {fd, 9, 0}) == UINT64_MAX && errno_value() == 22, "lockf");
    f.sys("_close", {fd});
    const auto times = f.process.allocate_guest(32), status = f.process.allocate_guest(144);
    f.engine.write64(times, 1'500'000'000); f.engine.write64(times + 8, 0);
    f.engine.write64(times + 16, 1'600'000'000); f.engine.write64(times + 24, 0);
    require(f.sys("_lutimes", {f.text(path), times}) == 0 && f.sys("_stat", {f.text(path), status}) == 0 &&
            f.engine.read64(status + 48) == 1'600'000'000, "lutimes on a file");
    f.engine.write64(times + 16, 1'650'000'000); f.engine.write64(times + 24, 0);
    require(f.sys("_utimensat", {static_cast<Address>(-2), f.text(path), times, 0x20}) == 0 && f.sys("_stat", {f.text(path), status}) == 0 &&
            f.engine.read64(status + 48) == 1'650'000'000, "utimensat with AT_SYMLINK_NOFOLLOW on a file");
    f.sys("_unlink", {f.text(path)});
    // Priorities: a nice value back as set; lowering it again needs root; the thread's background mode.
    require(f.sys("_setpriority", {0, 0, 5}) == 0 && f.sys("_getpriority", {0, 0}) == 5, "setpriority and getpriority");
    require(f.sys("_setpriority", {0, 0, 0}) == UINT64_MAX && errno_value() == 13, "raising the priority needs root");
    require(f.sys("_nice", {1}) == 6 && f.sys("_nice", {0xffffffff}) == UINT64_MAX && errno_value() == 1, "nice");
    require(f.sys("_setpriority", {3, 0, 0x1000}) == 0 && f.sys("_getpriority", {3, 0}) == 1, "PRIO_DARWIN_THREAD background enter");
    const auto left_bg = f.sys("_setpriority", {3, 0, 0});
#ifdef _WIN32
    require(left_bg == 0 && f.sys("_getpriority", {3, 0}) == 0, "PRIO_DARWIN_THREAD background leave");
#else
    // Leaving background lowers nice back to 0, which Linux refuses unprivileged processes (EACCES/EPERM).
    require((left_bg == 0 && f.sys("_getpriority", {3, 0}) == 0) ||
                (left_bg == UINT64_MAX && (errno_value() == 13 || errno_value() == 1) && f.sys("_getpriority", {3, 0}) == 1),
            "PRIO_DARWIN_THREAD background leave");
#endif
    require(f.sys("_setpriority", {0, 1, 5}) == UINT64_MAX && errno_value() == 45 && f.sys("_setpriority", {1, 0, 5}) == UINT64_MAX,
            "another process's priority is ENOTSUP");
    // The guest cannot raise its priority again (only root may), so the test does it through the host: left at
    // nice 6, every later stage ran below normal priority and starved on a loaded machine (past ctest's timeout).
    const auto restored = alchemy::host::process::set_priority(0);
#ifdef _WIN32
    require(static_cast<bool>(restored) && f.sys("_getpriority", {0, 0}) == 0,
            "the test restores normal priority for the stages after it");
#else
    require((static_cast<bool>(restored) && f.sys("_getpriority", {0, 0}) == 0) ||
                restored.error() == alchemy::host::Error::access_denied || restored.error() == alchemy::host::Error::permission,
            "the test restores normal priority (or Linux refuses unprivileged nice lowering)");
#endif
}

// fs/attrlist.cpp: the getattrlist(2) family.
void test_b18(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-attrlist";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory);
    std::ofstream(directory / "attr.txt") << "hello";
    const auto guest_directory = alchemy::guest_path_string(directory), path = guest_directory + "/attr.txt";
    const auto list = f.process.allocate_guest(24), buffer = f.process.allocate_guest(1024), status = f.process.allocate_guest(144);
    const auto set_list = [&f, list](std::uint32_t common, std::uint32_t volume, std::uint32_t dir, std::uint32_t file, std::uint32_t count = 5) {
        f.engine.fill_bytes(list, 0, 24);
        f.engine.write32(list, count);
        f.engine.write32(list + 4, common); f.engine.write32(list + 8, volume); f.engine.write32(list + 12, dir); f.engine.write32(list + 16, file);
    };
    const auto reference = [&f, buffer](std::uint64_t at) { return f.read(buffer + at + static_cast<std::int32_t>(f.engine.read32(buffer + at))); };
    // A file: the returned set, then NAME, OBJTYPE, MODTIME, USERACCESS, FILEID, FULLPATH; LINKCOUNT, TOTALSIZE.
    set_list(0x80000000U | 0x1 | 0x8 | 0x400 | 0x200000 | 0x2000000 | 0x8000000, 0, 0, 0x1 | 0x2);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0}) == 0 && f.sys("_stat", {f.text(path), status}) == 0, "getattrlist of a file");
    require(f.engine.read32(buffer + 4) == (0x80000000U | 0x1 | 0x8 | 0x400 | 0x200000 | 0x2000000 | 0x8000000) &&
            f.engine.read32(buffer + 16) == 3, "the returned attribute set");
    require(reference(24) == "attr.txt" && f.engine.read32(buffer + 32) == 1, "NAME and OBJTYPE");
    require(f.engine.read64(buffer + 36) == f.engine.read64(status + 48) && f.engine.read64(buffer + 44) == f.engine.read64(status + 56), "MODTIME");
    require((f.engine.read32(buffer + 52) & 6) == 6 && f.engine.read64(buffer + 56) == f.engine.read64(status + 8), "USERACCESS and FILEID");
    const auto full = reference(64);
    require(full.size() > 9 && full.substr(full.size() - 9) == "/attr.txt" && f.engine.read32(buffer + 72) == 1 && f.engine.read64(buffer + 76) == 5,
            "FULLPATH, LINKCOUNT and TOTALSIZE");
    require(f.engine.read32(buffer) == 96 + full.size() + 1 + (4 - (full.size() + 1) % 4) % 4, "the length counts the variable data");
    // Too small a buffer: the length is what was written, or with FSOPT_REPORT_FULLSIZE the whole size.
    const auto whole = f.engine.read32(buffer);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 8, 0}) == 0 && f.engine.read32(buffer) == 8 &&
            f.sys("_getattrlist", {f.text(path), list, buffer, 8, 0x4}) == 0 && f.engine.read32(buffer) == whole, "truncation");
    // An attribute not kept here: left out, or zeros with FSOPT_PACK_INVAL_ATTRS; never in the returned set.
    set_list(0x80000000U | 0x80000, 0, 0, 0);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0}) == 0 && f.engine.read32(buffer) == 24 && f.engine.read32(buffer + 4) == 0x80000000U &&
            f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0x8}) == 0 && f.engine.read32(buffer) == 28, "GEN_COUNT is not returned");
    // A directory: OBJTYPE and ENTRYCOUNT (file attributes are not returned for it).
    set_list(0x8, 0, 0x2, 0x2);
    require(f.sys("_getattrlist", {f.text(guest_directory), list, buffer, 1024, 0}) == 0 && f.engine.read32(buffer) == 12 &&
            f.engine.read32(buffer + 4) == 2 && f.engine.read32(buffer + 8) == 1, "a directory's type and entry count");
    // The volume at /: its capabilities say attribute lists are supported.
    set_list(0, 0x80000000U | 0x20000, 0, 0);
    const auto volume_result = f.sys("_getattrlist", {f.text("/"), list, buffer, 1024, 0});
    const auto root_info = f.process.allocate_guest(2168);
    f.sys("_statfs", {f.text("/"), root_info});
    require(volume_result == 0, "getattrlist of / with volume attributes: result " + std::to_string(volume_result) + " errno " +
            std::to_string(errno_value()) + ", statfs mount point '" + f.read(root_info + 88) + "'");
    require(f.engine.read32(buffer) == 36 && (f.engine.read32(buffer + 8) & 0x2) && f.engine.read32(buffer + 24) == 0x001F7FFF,
            "the volume's capabilities");
    set_list(0x8000000, 0, 0, 0);
    const auto root_result = f.sys("_getattrlist", {f.text("/"), list, buffer, 1024, 0});
    require(root_result == 0, "FULLPATH of /: errno " + std::to_string(errno_value()));
    // (Without an Alchemy root, / is the host drive, whose path is /Volumes/C.)
    const auto root_path = reference(4);
    require(root_path == "/" || (root_path.front() == '/' && root_path.back() != '/'), "FULLPATH of / is '" + root_path + "'");
    // EINVAL: volume attributes not at the root, without ATTR_VOL_INFO, the wrong bitmap count.
    set_list(0, 0x80000000U | 0x20000, 0, 0);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0}) == UINT64_MAX && errno_value() == 22, "volume attributes of a file");
    set_list(0, 0x20000, 0, 0);
    require(f.sys("_getattrlist", {f.text("/"), list, buffer, 1024, 0}) == UINT64_MAX && errno_value() == 22, "volume attributes without ATTR_VOL_INFO");
    set_list(0x1, 0, 0, 0, 4);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0}) == UINT64_MAX && errno_value() == 22, "ATTR_BIT_MAP_COUNT");
    set_list(0x1, 0, 0, 0);
    require(f.sys("_getattrlist", {f.text(guest_directory + "/missing"), list, buffer, 1024, 0}) == UINT64_MAX && errno_value() == 2, "ENOENT");
    // fgetattrlist and getattrlistat name the same file.
    set_list(0x1, 0, 0, 0);
    const auto fd = f.sys("_open", {f.text(path), 0});
    require(fd < 1024 && f.sys("_fgetattrlist", {fd, list, buffer, 1024, 0}) == 0 && reference(4) == "attr.txt", "fgetattrlist");
    f.sys("_close", {fd});
    require(f.sys("_getattrlistat", {static_cast<Address>(-2), f.text(path), list, buffer, 1024, 0}) == 0 && reference(4) == "attr.txt", "getattrlistat");
    // setattrlist: CRTIME, MODTIME and ACCTIME, FNDRINFO, FLAGS (only the ones it has); CHGTIME cannot be set.
    set_list(0x200 | 0x400 | 0x1000 | 0x4000, 0, 0, 0);
    const std::array<std::uint64_t, 6> times{1'400'000'000, 0, 1'600'000'000, 500, 1'500'000'000, 0};
    for (std::size_t k = 0; k < times.size(); ++k) f.engine.write64(buffer + k * 8, times[k]);
    auto& memory = static_cast<transmute::GuestMemory&>(f.engine);
    for (std::uint64_t k = 0; k < 32; ++k) memory.write8(buffer + 48 + k, static_cast<std::uint8_t>(k + 1));
    {
        // Step by step: CRTIME alone, then MODTIME and ACCTIME.
        const auto step = f.process.allocate_guest(64);
        set_list(0x200, 0, 0, 0);
        f.engine.write64(step, 1'300'000'000); f.engine.write64(step + 8, 0);
        const auto crtime = f.sys("_setattrlist", {f.text(path), list, step, 16, 0});
        f.sys("_stat", {f.text(path), status});
        require(crtime == 0 && f.engine.read64(status + 80) == 1'300'000'000,
                "CRTIME alone: result " + std::to_string(crtime) + " birth " + std::to_string(f.engine.read64(status + 80)));
        set_list(0x400 | 0x1000, 0, 0, 0);
        f.engine.write64(step, 1'610'000'000); f.engine.write64(step + 8, 0); f.engine.write64(step + 16, 1'510'000'000); f.engine.write64(step + 24, 0);
        const auto times_result = f.sys("_setattrlist", {f.text(path), list, step, 32, 0});
        f.sys("_stat", {f.text(path), status});
        require(times_result == 0 && f.engine.read64(status + 48) == 1'610'000'000 && f.engine.read64(status + 32) == 1'510'000'000,
                "MODTIME and ACCTIME: result " + std::to_string(times_result) + " modified " + std::to_string(f.engine.read64(status + 48)) +
                " accessed " + std::to_string(f.engine.read64(status + 32)));
        // The three times together, then the Finder information alone.
        set_list(0x200 | 0x400 | 0x1000, 0, 0, 0);
        const auto three = f.sys("_setattrlist", {f.text(path), list, buffer, 48, 0});
        f.sys("_stat", {f.text(path), status});
        require(three == 0 && f.engine.read64(status + 80) == 1'400'000'000 && f.engine.read64(status + 48) == 1'600'000'000,
                "three times: birth " + std::to_string(f.engine.read64(status + 80)) + " modified " + std::to_string(f.engine.read64(status + 48)));
        set_list(0x4000, 0, 0, 0);
        const auto finder = f.sys("_setattrlist", {f.text(path), list, buffer + 48, 32, 0});
        f.sys("_stat", {f.text(path), status});
        require(finder == 0 && f.engine.read64(status + 80) == 1'400'000'000 && f.engine.read64(status + 48) == 1'600'000'000,
                "FNDRINFO leaves the times: birth " + std::to_string(f.engine.read64(status + 80)) + " modified " + std::to_string(f.engine.read64(status + 48)));
        set_list(0x200 | 0x400 | 0x1000 | 0x4000, 0, 0, 0);
    }
    const auto set_result = f.sys("_setattrlist", {f.text(path), list, buffer, 80, 0});
    require(set_result == 0, "setattrlist: errno " + std::to_string(errno_value()));
    require(f.sys("_stat", {f.text(path), status}) == 0 && f.engine.read64(status + 80) == 1'400'000'000 &&
            f.engine.read64(status + 48) == 1'600'000'000 && f.engine.read64(status + 56) == 500 && f.engine.read64(status + 32) == 1'500'000'000,
            "setattrlist times: birth " + std::to_string(f.engine.read64(status + 80)) + " modified " + std::to_string(f.engine.read64(status + 48)) +
            "." + std::to_string(f.engine.read64(status + 56)) + " accessed " + std::to_string(f.engine.read64(status + 32)));
    set_list(0x4000, 0, 0, 0);
    require(f.sys("_getattrlist", {f.text(path), list, buffer, 1024, 0}) == 0 && f.engine.read32(buffer) == 36 &&
            memory.read8(buffer + 4) == 1 && memory.read8(buffer + 35) == 32, "FNDRINFO round trip");
    set_list(0x40000, 0, 0, 0);
    f.engine.write32(buffer, 0x8000);
    require(f.sys("_setattrlist", {f.text(path), list, buffer, 4, 0}) == 0 && f.sys("_stat", {f.text(path), status}) == 0 &&
            f.engine.read32(status + 116) == 0x8000, "FLAGS sets UF_HIDDEN");
    f.engine.write32(buffer, 0x2);
    require(f.sys("_setattrlist", {f.text(path), list, buffer, 4, 0}) == UINT64_MAX && errno_value() == 45, "other flags are ENOTSUP");
    f.engine.write32(buffer, 0);
    require(f.sys("_setattrlist", {f.text(path), list, buffer, 4, 0}) == 0, "clearing the flags");
    set_list(0x800, 0, 0, 0);
    require(f.sys("_setattrlist", {f.text(path), list, buffer, 16, 0}) == UINT64_MAX && errno_value() == 22, "CHGTIME cannot be set");
    std::filesystem::remove_all(directory, ignored);
}

// B19: chflags (fs/files.cpp) and the network interface names (net/interface_names.hpp).
void test_b19(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto host_path = std::filesystem::temp_directory_path() / "alchemy-b19-flags";
    std::ofstream(host_path) << "flags";
    const auto path = alchemy::guest_path_string(host_path);
    const auto status = f.process.allocate_guest(144);
    require(f.sys("_chflags", {f.text(path), 0x8000}) == 0 && f.sys("_stat", {f.text(path), status}) == 0 &&
            f.engine.read32(status + 116) == 0x8000, "chflags UF_HIDDEN shows in st_flags");
    require(f.sys("_chflags", {f.text(path), 0x8002}) == UINT64_MAX && errno_value() == 45, "a flag the volume cannot keep is ENOTSUP");
    const auto fd = f.sys("_open", {f.text(path), 0});
    require(fd < 1024 && f.sys("_fchflags", {fd, 0}) == 0 && f.sys("_fstat", {fd, status}) == 0 && f.engine.read32(status + 116) == 0,
            "fchflags clears it");
    f.sys("_close", {fd});
    require(f.sys("_lchflags", {f.text(path), 0}) == 0, "lchflags on a file");
    std::error_code ignored;
    std::filesystem::remove(host_path, ignored);
    // if_nameindex, if_nametoindex and if_indextoname use getifaddrs' names (lo0, en<n>, utun<n>).
    const auto list = f.sys("_if_nameindex");
    require(list != 0, "if_nameindex");
    const auto addresses = f.process.allocate_guest(8);
    require(f.sys("_getifaddrs", {addresses}) == 0, "getifaddrs");
    std::set<std::string> listed;
    for (auto entry = f.engine.read64(addresses); entry; entry = f.engine.read64(entry)) listed.insert(f.read(f.engine.read64(entry + 8)));
    const auto name_buffer = f.process.allocate_guest(16);
    bool loopback = false;
    for (auto entry = list; f.engine.read32(entry); entry += 16) {
        const auto index = f.engine.read32(entry);
        const auto name = f.read(f.engine.read64(entry + 8));
        loopback = loopback || name == "lo0";
        require(listed.count(name) == 1, "if_nameindex name " + name + " is a getifaddrs name");
        require(f.sys("_if_nametoindex", {f.text(name)}) == index && f.sys("_if_indextoname", {index, name_buffer}) == name_buffer &&
                f.read(name_buffer) == name, "if_nametoindex and if_indextoname for " + name);
    }
    require(loopback, "lo0 is listed");
    f.sys("_if_freenameindex", {list});
    f.sys("_freeifaddrs", {f.engine.read64(addresses)});
}

// B20: pending signals (process/process_model.cpp, process/identity.cpp, process/threads.cpp).
void test_b20(Fixture& f) {
    static std::atomic<int> handled{0};
    static std::atomic<std::uint32_t> child_mask{0}, child_signal{0};
    static Fixture* fixture = &f;
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto handler = f.process.install_function("_b20_handler", [](transmute::CpuState& s, transmute::GuestMemory&) { ++handled; s.x[0] = 0; });
    f.sys("_signal", {30, handler});
    f.sys("_signal", {31, handler});
    const auto set = f.process.allocate_guest(4), old = f.process.allocate_guest(4), pending = f.process.allocate_guest(4), signal = f.process.allocate_guest(4);
    const auto mask_call = [&f, set](std::uint64_t how, std::uint32_t bits) { f.engine.write32(set, bits); return f.sys("_sigprocmask", {how, set, 0}); };
    const auto pending_now = [&f, pending] { f.sys("_sigpending", {pending}); return f.engine.read32(pending); };
    constexpr std::uint32_t usr1 = 1U << 29, usr2 = 1U << 30, alarm = 1U << 13;
    handled = 0;
    // raise while blocked: pending, delivered when unblocked.
    mask_call(1, usr1);
    require(f.sys("_raise", {30}) == 0 && handled == 0 && pending_now() == usr1, "a blocked signal stays pending");
    mask_call(2, usr1);
    require(handled == 1 && pending_now() == 0, "unblocking delivers it");
    // sigwait takes a pending signal without its handler.
    mask_call(1, usr2);
    f.sys("_raise", {31});
    f.engine.write32(set, usr2);
    require(f.sys("_sigwait", {set, signal}) == 0 && f.engine.read32(signal) == 31 && handled == 1 && pending_now() == 0, "sigwait");
    f.engine.write32(set, 0);
    require(f.sys("_sigwait", {set, signal}) == 22, "sigwait with an empty set is EINVAL");
    // kill to the process while blocked; sigsuspend with an empty mask delivers it, then the mask is back.
    mask_call(1, usr1);
    require(f.sys("_kill", {f.sys("_getpid"), 30}) == 0 && handled == 1 && pending_now() == usr1, "kill while blocked");
    f.engine.write32(set, 0);
    require(f.sys("_sigsuspend", {set}) == UINT64_MAX && errno_value() == 4 && handled == 2, "sigsuspend delivers a pending signal");
    require(f.sys("_sigprocmask", {1, 0, old}) == 0 && (f.engine.read32(old) & usr1), "the mask is back after sigsuspend");
    // SIG_IGN discards a pending signal.
    f.sys("_raise", {30});
    require(pending_now() == usr1, "pending again");
    f.sys("_signal", {30, 1});
    require(pending_now() == 0, "SIG_IGN discards it");
    f.sys("_signal", {30, handler});
    mask_call(2, usr1 | usr2);
    // The interval timer's SIGALRM, blocked by the thread that armed it, for sigwait.
    mask_call(1, alarm);
    const auto value = f.process.allocate_guest(32);
    f.engine.fill_bytes(value, 0, 32);
    f.engine.write64(value + 24, 20000);
    require(f.sys("_setitimer", {0, value, 0}) == 0, "setitimer");
    f.engine.write32(set, alarm);
    require(f.sys("_sigwait", {set, signal}) == 0 && f.engine.read32(signal) == 14, "sigwait takes the timer's SIGALRM");
    mask_call(2, alarm);
    // A new thread inherits the mask; pthread_kill to it waits in its pending set for its sigwait.
    const auto child = f.process.install_function("_b20_child", [](transmute::CpuState& s, transmute::GuestMemory&) {
        auto& engine = fixture->process.calling_engine();
        const auto cell = fixture->process.allocate_guest(8);
        const auto call = [&engine](Address function, std::initializer_list<Address> arguments) {
            return alchemy::EngineAdapter(engine).call(function, std::span(arguments.begin(), arguments.size()));
        };
        static_cast<void>(call(fixture->symbol("/usr/lib/libSystem.B.dylib", "_sigprocmask"), {1, 0, cell}));
        child_mask = engine.read32(cell);
        engine.write32(cell, 1U << 30);
        if (call(fixture->symbol("/usr/lib/libSystem.B.dylib", "_sigwait"), {cell, cell + 4}) == 0) child_signal = engine.read32(cell + 4);
        s.x[0] = 0;
    });
    mask_call(1, usr2);
    const auto thread = f.process.allocate_guest(8);
    require(f.sys("_pthread_create", {thread, 0, child, 0}) == 0, "pthread_create");
    require(f.sys("_pthread_kill", {f.engine.read64(thread), 31}) == 0, "pthread_kill to another thread");
    require(f.sys("_pthread_join", {f.engine.read64(thread), 0}) == 0, "pthread_join");
    require((child_mask & usr2) && child_signal == 31 && handled == 2, "the thread inherited the mask and sigwait took its signal");
    mask_call(2, usr2);
    f.sys("_signal", {30, 0});
    f.sys("_signal", {31, 0});
}

// B21: sigaltstack (process/process_model.cpp).
void test_b21(Fixture& f) {
    static std::atomic<std::uint64_t> handler_sp{0};
    static std::atomic<std::uint32_t> handler_flags{0};
    static Fixture* fixture = &f;
    const auto handler = f.process.install_function("_b21_onstack", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        handler_sp = s.sp;
        auto& engine = fixture->process.calling_engine();
        const auto old = fixture->process.allocate_guest(24);
        const std::array<std::uint64_t, 2> arguments{0, old};
        static_cast<void>(alchemy::EngineAdapter(engine).call(fixture->symbol("/usr/lib/libSystem.B.dylib", "_sigaltstack"), arguments));
        handler_flags = m.read32(old + 16);
        s.x[0] = 0;
    });
    const auto ss = f.process.allocate_guest(24), old = f.process.allocate_guest(24), action = f.process.allocate_guest(16);
    require(f.sys("_sigaltstack", {0, old}) == 0 && f.engine.read32(old + 16) == 4, "no alternate stack at first (SS_DISABLE)");
    constexpr std::uint64_t size = 65536;
    const auto stack = f.process.allocate_guest(size);
    f.engine.write64(ss, stack); f.engine.write64(ss + 8, size); f.engine.write32(ss + 16, 0);
    require(f.sys("_sigaltstack", {ss, old}) == 0 && f.sys("_sigaltstack", {0, old}) == 0 && f.engine.read64(old) == stack &&
            f.engine.read32(old + 16) == 0, "sigaltstack sets the stack");
    // A handler with SA_ONSTACK runs on it, and sees SS_ONSTACK.
    f.engine.write64(action, handler); f.engine.write32(action + 8, 0); f.engine.write32(action + 12, 1);   // SA_ONSTACK
    require(f.sys("_sigaction", {30, action, 0}) == 0 && f.sys("_raise", {30}) == 0, "raise with an SA_ONSTACK handler");
    require(handler_sp >= stack && handler_sp < stack + size && handler_flags == 1, "the handler ran on the alternate stack");
    require(f.sys("_sigaltstack", {0, old}) == 0 && f.engine.read32(old + 16) == 0, "no longer on it afterwards");
    // Without SA_ONSTACK the handler runs on the thread's stack.
    f.engine.write32(action + 12, 0);
    f.sys("_sigaction", {30, action, 0});
    f.sys("_raise", {30});
    require(handler_sp < stack || handler_sp >= stack + size, "without SA_ONSTACK, the thread's stack");
    // sigaltstack enforces UNIX03 MINSIGSTKSZ (32 KiB) and copies out the
    // old stack even when rejecting the new one.
    f.engine.write32(ss + 16, 2);
    require(f.sys("_sigaltstack", {ss, 0}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 22, "EINVAL");
    f.engine.write32(ss + 16, 0); f.engine.write64(ss + 8, 32767);
    f.engine.write64(old, 0);
    require(f.sys("_sigaltstack", {ss, old}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 12 &&
            f.engine.read64(old) == stack && f.engine.read64(old + 8) == size, "ENOMEM and old stack");
    f.engine.write64(ss + 8, 32768);
    require(f.sys("_sigaltstack", {ss, 0}) == 0, "minimum stack size");
    f.engine.write32(ss + 16, 4); f.engine.write64(ss, 1); f.engine.write64(ss + 8, 0);
    require(f.sys("_sigaltstack", {ss, 0}) == 0 && f.sys("_sigaltstack", {0, old}) == 0 &&
            f.engine.read32(old + 16) == 4 && f.engine.read64(old) == stack && f.engine.read64(old + 8) == 32768,
            "SS_DISABLE preserves the old stack");
    f.sys("_signal", {30, 0});
}

// B24: the $NOCANCEL variants and lstat64, mlockall, getattrlistbulk over a directory's position, the dyld image
// queries.
void test_b24(Fixture& f) {
    const auto system = "/usr/lib/libSystem.B.dylib";
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    for (const auto* name : {"_accept", "_connect", "_fsync", "_msync", "_openat", "_poll", "_pread", "_pwrite", "_readv",
                             "_writev", "_recvfrom", "_recvmsg", "_sendmsg", "_sendto", "_select$DARWIN_EXTSN"})
        require(f.symbol(system, std::string(name) + "$NOCANCEL") == f.symbol(system, name), "a $NOCANCEL variant is its call");
    const auto zero_wait = f.process.allocate_guest(16);
    f.engine.fill_bytes(zero_wait, 0, 16);
    const auto checked = std::make_shared<bool>(false);
    const auto cancel_point = f.process.pthread_cancel_point;
    f.process.pthread_cancel_point = [checked, cancel_point](auto& state) {
        *checked = true;
        return cancel_point(state);
    };
    require(f.sys("_nanosleep$NOCANCEL", {zero_wait, 0}) == 0 && !*checked, "noncancelable nanosleep skips cancellation");
    require(f.sys("_nanosleep", {zero_wait, 0}) == 0 && *checked, "ordinary nanosleep checks cancellation");
    f.process.pthread_cancel_point = cancel_point;
    require(f.symbol(system, "_lstat64") == f.symbol(system, "_lstat"), "lstat64 is lstat");
    require(f.sys("_mlockall", {3}) == UINT64_MAX && errno_value() == 78 && f.sys("_munlockall", {}) == UINT64_MAX && errno_value() == 78,
            "mlockall/munlockall: ENOSYS, as Darwin");

    // getattrlistbulk: NAME, OBJTYPE and ERROR for each entry of a directory with two files and a subdirectory.
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-bulk";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory / "inner");
    std::ofstream(directory / "one.txt") << "1";
    std::ofstream(directory / "two.txt") << "22";
    const auto guest_directory = alchemy::guest_path_string(directory);
    const auto fd = f.sys("_open", {f.text(guest_directory), 0});
    require(static_cast<std::int32_t>(fd) >= 0, "open the directory");
    const auto list = f.process.allocate_guest(24), buffer = f.process.allocate_guest(4096);
    f.engine.fill_bytes(list, 0, 24);
    f.engine.write32(list, 5);
    f.engine.write32(list + 4, 0x80000000U | 0x1 | 0x8 | 0x20000000U);   // RETURNED_ATTRS, NAME, OBJTYPE, ERROR
    const auto entries = [&](std::uint64_t count) {
        std::map<std::string, std::uint32_t> found;
        std::uint64_t at = buffer;
        for (std::uint64_t index = 0; index < count; ++index) {
            const auto length = f.engine.read32(at);
            require(length % 8 == 0 && f.engine.read32(at + 4) == (0x80000000U | 0x1 | 0x8 | 0x20000000U), "an entry with every attribute");
            const auto name = f.read(at + 24 + static_cast<std::int32_t>(f.engine.read32(at + 24)));
            require(f.engine.read32(at + 36) == 0, "ATTR_CMN_ERROR 0");
            found[name] = f.engine.read32(at + 32);
            at += length;
        }
        return found;
    };
    require(f.sys("_getattrlistbulk", {fd, list, buffer, 4096, 0}) == 3, "three entries");
    const auto all = entries(3);
    require(all.size() == 3 && all.at("one.txt") == 1 && all.at("two.txt") == 1 && all.at("inner") == 2, "names and VREG/VDIR");
    require(f.sys("_getattrlistbulk", {fd, list, buffer, 4096, 0}) == 0, "then the end");
    require(f.sys("_lseek", {fd, 0, 1}) == 3 && f.sys("_lseek", {fd, 0, 0}) == 0, "lseek reads and rewinds the position");
    // One entry at a time: the buffer holds one record; a duplicate shares the position.
    const auto one = f.engine.read32(buffer);
    require(f.sys("_getattrlistbulk", {fd, list, buffer, one, 0}) == 1, "one entry fits");
    const auto copy = f.sys("_dup", {fd});
    require(f.sys("_lseek", {copy, 0, 1}) == 1 && f.sys("_getattrlistbulk", {copy, list, buffer, 4096, 0}) == 2 &&
            f.sys("_lseek", {fd, 0, 1}) == 3, "a duplicate shares the position");
    f.sys("_lseek", {fd, 0, 0});
    require(f.sys("_getattrlistbulk", {fd, list, buffer, 8, 0}) == UINT64_MAX && errno_value() == 34, "no room for one entry: ERANGE");
    f.engine.write32(list + 4, 0x1);
    require(f.sys("_getattrlistbulk", {fd, list, buffer, 4096, 0}) == UINT64_MAX && errno_value() == 22, "RETURNED_ATTRS is required");
    const auto file = f.sys("_open", {f.text(guest_directory + "/one.txt"), 0});
    f.engine.write32(list + 4, 0x80000000U | 0x1);
    require(f.sys("_getattrlistbulk", {file, list, buffer, 4096, 0}) == UINT64_MAX && errno_value() == 20, "a file: ENOTDIR");
    require(f.sys("_lseek", {fd, 0, 2}) == UINT64_MAX && errno_value() == 22, "SEEK_END on a directory: EINVAL");
    for (const auto descriptor : {fd, copy, file}) f.sys("_close", {descriptor});
    std::filesystem::remove_all(directory, ignored);

    // The dyld image queries on a made-up header: LC_UUID found, a wrong magic refused; no shared cache.
    const auto header = f.process.allocate_guest(256), uuid = f.process.allocate_guest(16);
    f.engine.fill_bytes(header, 0, 256);
    f.engine.write32(header, 0xfeedfacfU); f.engine.write32(header + 12, 6); f.engine.write32(header + 16, 2); f.engine.write32(header + 20, 72 + 24);
    f.engine.write32(header + 32, 0x19); f.engine.write32(header + 36, 72);   // LC_SEGMENT_64
    f.engine.write32(header + 104, 0x1b); f.engine.write32(header + 108, 24);   // LC_UUID
    auto& bytes = static_cast<transmute::GuestMemory&>(f.engine);
    for (std::uint64_t index = 0; index < 16; ++index) bytes.write8(header + 112 + index, static_cast<std::uint8_t>(0xa0 + index));
    require(f.sys("__dyld_get_image_uuid", {header, uuid}) == 1 && bytes.read8(uuid) == 0xa0 && bytes.read8(uuid + 15) == 0xaf,
            "_dyld_get_image_uuid");
    f.engine.write32(header, 0xfeedfaceU);
    require(f.sys("__dyld_get_image_uuid", {header, uuid}) == 0, "not a 64-bit Mach-O header");
    const auto length = f.process.allocate_guest(8);
    f.engine.write64(length, 77);
    require(f.sys("__dyld_get_shared_cache_range", {length}) == 0 && f.engine.read64(length) == 77 &&
            f.sys("__dyld_get_shared_cache_uuid", {uuid}) == 0, "no shared cache");
    require(f.sys("__dyld_is_memory_immutable", {header, 16}) == 0 && f.sys("__dyld_image_containing_address", {header}) == 0,
            "heap memory is neither immutable nor in an image");
    require(f.sys("__dyld_bind_fully_image_containing_address", {header}) == 0, "no image to bind for heap memory");
    const auto cell = f.symbol(system, "_environ");
    const auto metadata = f.sys("__dyld_get_image_header_containing_address", {cell});
    const auto provider_path = f.sys("_dyld_image_path_containing_address", {cell});
    require(metadata && provider_path && f.sys("__dyld_image_containing_address", {cell}) &&
            f.sys("__dyld_bind_fully_image_containing_address", {cell}) &&
            f.sys("__dyld_get_image_header_containing_address", {provider_path}) == metadata &&
            !f.sys("__dyld_get_image_header_containing_address", {cell + 1}), "provider data and install name lookup");
    const auto install_name = bytes.read_string(provider_path, 1, 256);
    require(std::string(install_name.begin(), install_name.end()) == system &&
            !f.sys("__dyld_get_image_uuid", {metadata, uuid}), "synthetic provider identity");
    require(f.sys("__dyld_is_memory_immutable", {metadata, 0x4000}) &&
            !f.sys("__dyld_is_memory_immutable", {metadata + 1, 0x4000}) &&
            !f.sys("__dyld_is_memory_immutable", {cell, 8}), "only the provider metadata page is immutable");
    const auto program = f.sys("__dyld_get_prog_image_header", {});
    require(!program || f.engine.read32(program + 12) == 2, "_dyld_get_prog_image_header is an executable's");
    require(!program || f.sys("__dyld_bind_fully_image_containing_address", {program}) == 1, "the executable is fully bound");
}

// B25: fsgetpath, getifmaddrs, malloc_zones / malloc_num_zones.
void test_b25(Fixture& f) {
    const auto system = "/usr/lib/libSystem.B.dylib";
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    // fsgetpath: a file by {st_dev, 0} and st_ino, under its current name.
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-fsgetpath";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory);
    std::ofstream(directory / "before.txt") << "x";
    const auto status = f.process.allocate_guest(144), fsid = f.process.allocate_guest(8), buffer = f.process.allocate_guest(1024);
    require(f.sys("_stat", {f.text(alchemy::guest_path_string(directory / "before.txt")), status}) == 0, "stat the file");
    std::filesystem::rename(directory / "before.txt", directory / "after.txt");
    f.engine.write32(fsid, f.engine.read32(status)); f.engine.write32(fsid + 4, 0);
    const auto length = f.sys("_fsgetpath", {buffer, 1024, fsid, f.engine.read64(status + 8)});
    const auto found = f.read(buffer);
    const auto again = f.process.allocate_guest(144);
    require(length == found.size() + 1 && found.ends_with("/after.txt") && f.sys("_stat", {buffer, again}) == 0 &&
            f.engine.read64(again + 8) == f.engine.read64(status + 8), "fsgetpath follows the renamed file");
    require(f.sys("_fsgetpath", {buffer, 4, fsid, f.engine.read64(status + 8)}) == UINT64_MAX && errno_value() == 28, "ENOSPC");
    require(f.sys("_fsgetpath", {buffer, 1024, fsid, 0x7fff'ffff'ffffULL}) == UINT64_MAX && errno_value() == 2, "ENOENT");
    std::filesystem::remove_all(directory, ignored);

    // getifmaddrs: every entry names its interface (AF_LINK) and a group (AF_INET / AF_INET6); an Ethernet group's
    // link-layer address is the mapped multicast MAC.
    const auto list = f.process.allocate_guest(8);
    require(f.sys("_getifmaddrs", {list}) == 0, "getifmaddrs");
    std::size_t entries{};
    for (auto entry = f.engine.read64(list); entry; entry = f.engine.read64(entry)) {
        ++entries;
        const auto name = f.engine.read64(entry + 8), address = f.engine.read64(entry + 16), link = f.engine.read64(entry + 24);
        const auto family = static_cast<transmute::GuestMemory&>(f.engine).read8(address + 1);
        require(static_cast<transmute::GuestMemory&>(f.engine).read8(name + 1) == 18 && (family == 2 || family == 30), "ifma_name and ifma_addr");
        if (link) {
            auto& bytes = static_cast<transmute::GuestMemory&>(f.engine);
            const auto mac = link + 8 + bytes.read8(link + 5);
            require(bytes.read8(link + 1) == 18 && bytes.read8(link + 6) == 6 &&
                    (family == 2 ? bytes.read8(mac) == 0x01 && bytes.read8(mac + 2) == 0x5e : bytes.read8(mac) == 0x33 && bytes.read8(mac + 1) == 0x33),
                    "ifma_lladdr is the mapped multicast address");
        }
    }
    std::cout << "[b25] getifmaddrs entries: " << entries << '\n';
    require(f.sys("_freeifmaddrs", {f.engine.read64(list)}) == 0, "freeifmaddrs");

    // malloc_zones / malloc_num_zones follow malloc_zone_register / unregister.
    const auto zones = f.symbol(system, "_malloc_zones"), count = f.symbol(system, "_malloc_num_zones");
    const auto listed = f.process.allocate_guest(8), listed_count = f.process.allocate_guest(4);
    require(f.sys("_malloc_get_all_zones", {0, 0, listed, listed_count}) == 0 && f.engine.read32(count) == f.engine.read32(listed_count) &&
            f.engine.read64(f.engine.read64(zones)) == f.sys("_malloc_default_zone", {}), "malloc_zones starts as the registered list");
    const auto before = f.engine.read32(count);
    const auto zone = f.process.allocate_guest(256);
    f.engine.fill_bytes(zone, 0, 256);
    f.sys("_malloc_zone_register", {zone});
    require(f.engine.read32(count) == before + 1 && f.engine.read64(f.engine.read64(zones) + before * 8ULL) == zone, "a registered zone is listed");
    f.sys("_malloc_zone_unregister", {zone});
    require(f.engine.read32(count) == before, "and unlisted again");
}

// B22: getloadavg, sysctl vm.loadavg and host_statistics(HOST_LOAD_INFO) from the host's load averages.
void test_b22(Fixture& f) {
    const auto processors = static_cast<double>(std::thread::hardware_concurrency());
    const auto averages = f.process.allocate_guest(32);
    f.engine.write64(averages + 24, 0x5a5a5a5a5a5a5a5aULL);
    require(f.sys("_getloadavg", {averages, 5}) == 3 && f.engine.read64(averages + 24) == 0x5a5a5a5a5a5a5a5aULL,
            "getloadavg stores three");
    for (std::uint64_t index = 0; index < 3; ++index) {
        const auto value = std::bit_cast<double>(f.engine.read64(averages + index * 8));
#ifdef _WIN32
        const bool in_range = value >= 0 && value <= processors + 0.01;
#else
        // POSIX load averages count runnable/waiting threads and legitimately exceed CPU count under parallel load.
        const bool in_range = value >= 0 && std::isfinite(value);
#endif
        require(in_range && value * 2048 == std::round(value * 2048), "a load average in fixed point");
    }
    require(f.sys("_getloadavg", {averages, 2}) == 2 && f.sys("_getloadavg", {averages, 0}) == 0, "getloadavg stores nelem");
    const auto buffer = f.process.allocate_guest(32), length = f.process.allocate_guest(8);
    f.engine.write64(length, 32);
    require(f.sys("_sysctlbyname", {f.text("vm.loadavg"), buffer, length, 0, 0}) == 0 && f.engine.read64(length) == 24 &&
            f.engine.read64(buffer + 16) == 2048 &&
#ifdef _WIN32
            f.engine.read32(buffer) <= static_cast<std::uint32_t>(processors * 2048 + 21),
#else
            true,
#endif
            "sysctl vm.loadavg: struct loadavg");
    const auto mib = f.process.allocate_guest(8);
    f.engine.write32(mib, 2); f.engine.write32(mib + 4, 2); f.engine.write64(length, 32);
    require(f.sys("_sysctl", {mib, 2, buffer, length, 0, 0}) == 0 && f.engine.read64(length) == 24 && f.engine.read64(buffer + 16) == 2048,
            "sysctl {CTL_VM, VM_LOADAVG}");
    const auto info = f.process.allocate_guest(24), count = f.process.allocate_guest(4);
    f.engine.write32(count, 6);
    require(f.sys("_host_statistics", {0, 1, info, count}) == 0 && f.engine.read32(count) == 6, "host_statistics HOST_LOAD_INFO");
    const auto cap = static_cast<std::uint32_t>(processors * 1000);
    for (std::uint64_t index = 0; index < 3; ++index) {
        const auto load = f.engine.read32(info + index * 4), factor = f.engine.read32(info + 12 + index * 4);
#ifdef _WIN32
        require(load <= cap + 10 && load + factor + 10 >= cap && load + factor <= cap + 10,
                "avenrun and mach_factor add up to the processors");
#else
        const bool saturated = load > cap && factor == 0;
        const bool balanced = load <= cap + 10 && load + factor + 10 >= cap && load + factor <= cap + 10;
        require(saturated || balanced, "avenrun and mach_factor match the processors");
#endif
    }
}

// net/netdb_extra.cpp.
void test_netdb_extra(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto address = f.process.allocate_guest(16), out = f.process.allocate_guest(64);
    f.engine.write_bytes(address, std::vector<std::uint8_t>{10, 1, 0x1f, 0});
    const auto net = [&](Address family, Address bits, Address size = 64) { return f.sys("_inet_net_ntop", {family, address, bits, out, size}); };
    require(net(2, 16) == out && f.read(out) == "10.1/16", "inet_net_ntop /16");
    require(net(2, 20) == out && f.read(out) == "10.1.16/20", "inet_net_ntop /20 masks the partial octet");
    require(net(2, 0) == out && f.read(out) == "0/0", "inet_net_ntop /0");
    require(net(2, 33) == 0 && errno_value() == 22, "inet_net_ntop bits past 32");
    require(net(2, 16, 4) == 0 && errno_value() == 40, "inet_net_ntop with a short buffer");
    f.engine.write_bytes(address, std::vector<std::uint8_t>{0x20, 0x01, 0x0d, 0xb8, 0xff, 0xff, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});
    require(net(30, 32) == out && f.read(out) == "2001:db8::/32", "inet_net_ntop AF_INET6");
    const auto ether = f.process.allocate_guest(8), host = f.process.allocate_guest(256);
    require(f.sys("_ether_line", {f.text("00:1a:2B:3c:4d:5e  host-a # comment"), ether, host}) == 0 && f.read(host) == "host-a" &&
            f.byte(ether + 1) == 0x1a && f.byte(ether + 2) == 0x2b && f.byte(ether + 5) == 0x5e, "ether_line");
    require(f.sys("_ether_line", {f.text("zz:00 host"), ether, host}) == static_cast<Address>(-1), "ether_line rejects a bad address");
    const auto v4 = f.sys("_gethostbyname2", {f.text("127.0.0.1"), 2});
    require(v4 && f.engine.read32(v4 + 16) == 2 && f.engine.read32(v4 + 20) == 4 &&
            f.engine.read32(f.engine.read64(f.engine.read64(v4 + 24))) == 0x0100007fU, "gethostbyname2 AF_INET");
    const auto v6 = f.sys("_gethostbyname2", {f.text("::1"), 30});
    require(v6 && f.engine.read32(v6 + 16) == 30 && f.engine.read32(v6 + 20) == 16 &&
            f.byte(f.engine.read64(f.engine.read64(v6 + 24)) + 15) == 1, "gethostbyname2 AF_INET6");
    require(f.sys("_gethostbyname2", {f.text("127.0.0.1"), 99}) == 0, "gethostbyname2 with another family");
    const auto error = f.process.allocate_guest(4);
    const auto mapped = f.sys("_getipnodebyname", {f.text("127.0.0.1"), 30, 0x800, error});
    require(mapped && f.engine.read32(error) == 0 && f.engine.read32(mapped + 16) == 30 && f.engine.read32(mapped + 20) == 16, "getipnodebyname AI_V4MAPPED");
    const auto bytes = f.engine.read64(f.engine.read64(mapped + 24));
    require(f.byte(bytes + 10) == 0xff && f.byte(bytes + 11) == 0xff && f.byte(bytes + 12) == 127 && f.byte(bytes + 15) == 1, "::ffff:127.0.0.1");
    f.sys("_freehostent", {mapped});
    // The /etc databases: whatever the guest file system has (none here is fine).
    f.sys("_setservent", {0});
    for (int index = 0; index < 4 && f.sys("_getservent"); ++index) {}
    f.sys("_endservent");
    require(f.sys("_getnetbyname", {f.text("no-such-network")}) == 0, "getnetbyname of an unknown name");
}

void test_os_extras(Fixture& f) {
    // os_sync: a wait on a value that differs returns at once; a timeout expires; wakes without waiters are ENOENT.
    const auto word = f.process.allocate_guest(8);
    f.engine.write32(word, 7);
    require(f.sys("_os_sync_wait_on_address", {word, 6, 4, 0}) == 0, "a different value does not wait");
    require(f.sys("_os_sync_wait_on_address", {word, 7, 3, 0}) == UINT64_MAX, "size 3 is EINVAL");
    require(f.sys("_os_sync_wait_on_address_with_timeout", {word, 7, 4, 0, 32, 1000000}) == UINT64_MAX, "the timeout expires");
    require(f.sys("_os_sync_wait_on_address_with_timeout", {word, 7, 4, 0, 1, 1000000}) == UINT64_MAX, "only the mach clock");
    require(f.sys("_os_sync_wake_by_address_any", {word, 4, 0}) == UINT64_MAX, "no waiter: ENOENT");
    // A waiter on another guest thread is woken.
    static std::atomic<int> woke{0};
    static Fixture* fixture = &f;
    static Address shared_word{};
    shared_word = word;
    const auto waiter = f.process.install_function("_gaps_os_sync_waiter", [](transmute::CpuState& s, transmute::GuestMemory&) {
        // On this guest thread's engine (the fixture's calls run on the main engine).
        const std::array<std::uint64_t, 4> arguments{shared_word, 7, 4, 0};
        const auto result = alchemy::EngineAdapter(fixture->process.calling_engine())
                                .call(fixture->symbol("/usr/lib/libSystem.B.dylib", "_os_sync_wait_on_address"), arguments);
        if (result != UINT64_MAX) ++woke;
        s.x[0] = 0;
    });
    const auto thread = f.process.allocate_guest(8);
    require(f.sys("_pthread_create", {thread, 0, waiter, 0}) == 0, "pthread_create");
    std::uint64_t woken = UINT64_MAX;
    for (int attempt = 0; attempt < 500 && woken == UINT64_MAX; ++attempt) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        woken = f.sys("_os_sync_wake_by_address_all", {word, 4, 0});
    }
    require(woken == 0, "the waiter was woken");
    require(f.sys("_pthread_join", {f.engine.read64(thread), 0}) == 0 && woke == 1, "the wait returned");
    // Workgroups: join/leave, cancel, intervals, the working arena.
    const auto group = f.sys("_os_workgroup_interval_create", {f.text("render"), 32, 0});
    require(group != 0 && f.sys("_os_workgroup_interval_create", {f.text("bad"), 1, 0}) == 0, "os_workgroup_interval_create");
    const auto token = f.process.allocate_guest(40), other = f.process.allocate_guest(40);
    require(f.sys("_os_workgroup_join", {group, token}) == 0, "join");
    require(f.sys("_os_workgroup_join", {group, other}) == 37, "one workgroup per thread (EALREADY)");
    require(f.sys("_os_workgroup_set_working_arena", {group, 0x1000, 4, 0}) == 16, "no arena change while joined (EBUSY)");
    f.sys("_os_workgroup_leave", {group, token});
    require(f.sys("_os_workgroup_set_working_arena", {group, 0x1000, 4, 0}) == 0, "set_working_arena");
    require(f.sys("_os_workgroup_join", {group, token}) == 0, "join again");
    const auto index = f.process.allocate_guest(4);
    require(f.sys("_os_workgroup_get_working_arena", {group, index}) == 0x1000 && f.engine.read32(index) == 0, "get_working_arena");
    require(f.sys("_os_workgroup_interval_start", {group, 10, 20, 0}) == 0 && f.sys("_os_workgroup_interval_start", {group, 10, 20, 0}) == 22,
            "an interval starts once");
    require(f.sys("_os_workgroup_interval_finish", {group, 0}) == 0 && f.sys("_os_workgroup_interval_finish", {group, 0}) == 22, "finish");
    f.sys("_os_workgroup_leave", {group, token});
    // (copy_port / create_with_port need Mach IPC: mach_tests.)
    const auto twin = f.sys("_os_workgroup_create_with_workgroup", {f.text("twin"), group});
    require(twin != 0, "create_with_workgroup");
    f.sys("_os_workgroup_cancel", {group});
    require(f.sys("_os_workgroup_testcancel", {twin}) == 1 && f.sys("_os_workgroup_join", {twin, token}) == 22, "cancelling cancels the group");
    require(static_cast<std::int64_t>(f.sys("_os_workgroup_max_parallel_threads", {group, 0})) >= 1, "max_parallel_threads");
    // dnsinfo: no configuration snapshot; configd's notify key.
    require(f.sys("_dns_configuration_copy") == 0, "dns_configuration_copy is NULL without configd");
    require(f.read(f.sys("_dns_configuration_notify_key")) == "com.apple.system.SystemConfiguration.dns_configuration", "dns_configuration_notify_key");
}

void test_guest_services(Fixture& f) {
    const auto cf = alchemy::core_foundation_library;
    const auto system = "/usr/lib/libSystem.B.dylib";
    // ptrace, xpc dates, fsctl (notify(3) is mach/notify.cpp's).
    {
        require(f.sys("_ptrace", {31, 0, 0, 0}) == 0, "PT_DENY_ATTACH");
        require(f.sys("_ptrace", {0, 0, 0, 0}) == UINT64_MAX, "PT_TRACE_ME fails");
        const auto date = f.sys("_xpc_date_create_from_current");
        const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        const auto value = static_cast<std::int64_t>(f.sys("_xpc_date_get_value", {date}));
        require(date && value > 0 && now - value < 60'000'000'000LL && now >= value, "xpc_date_create_from_current");
        const auto directory = f.text(alchemy::guest_path_string(std::filesystem::temp_directory_path()));
        require(f.sys("_fsctl", {directory, 0x4004, 0, 0}) == UINT64_MAX, "fsctl fails");
    }
    // __getdirentries64 over a directory descriptor.
    {
        const auto root = std::filesystem::temp_directory_path() / "alchemy_export_fill_dirents";
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::filesystem::create_directories(root / "sub");
        { std::ofstream file(root / "alpha.txt"); file << "a"; }
        const auto descriptor = f.sys("_open", {f.text(alchemy::guest_path_string(root)), 0x100000, 0}); // O_DIRECTORY
        require(static_cast<std::int32_t>(descriptor) >= 0, "open directory");
        const auto buffer = f.process.allocate_guest(4096), base = f.process.allocate_guest(8);
        std::map<std::string, std::uint8_t> seen;
        for (;;) {
            const auto count = f.sys("___getdirentries64", {descriptor, buffer, 64, base});
            require(count != UINT64_MAX, "__getdirentries64");
            if (!count) break;
            for (std::uint64_t offset = 0; offset < count;) {
                const auto length = f.engine.read32(buffer + offset + 16) & 0xffff;
                const auto name_length = f.engine.read32(buffer + offset + 18) & 0xffff;
                const auto name = guest_bytes(f, buffer + offset + 21, name_length);
                require(f.engine.read64(buffer + offset) != 0 && length % 8 == 0 && length >= 21 + name_length + 1, "direntry layout");
                seen[std::string(name.begin(), name.end())] = f.byte(buffer + offset + 20);
                offset += length;
            }
        }
        require(seen.size() == 4 && seen["."] == 4 && seen[".."] == 4 && seen["sub"] == 4 && seen["alpha.txt"] == 8, "directory entries");
        f.sys("_close", {descriptor});
        std::filesystem::remove_all(root, ignored);
    }
    // mach_vm_region / proc_regionfilename.
    {
        const auto block = f.process.allocate_guest(4096);
        const auto address = f.process.allocate_guest(8), size = f.process.allocate_guest(8);
        const auto info = f.process.allocate_guest(64), count = f.process.allocate_guest(4), object = f.process.allocate_guest(4);
        f.engine.write64(address, block + 8);
        f.engine.write32(count, 9);
        require(f.sys("_mach_vm_region", {f.engine.read32(f.symbol(system, "_mach_task_self_")), address, size, 9, info, count, object}) == 0,
                "mach_vm_region");
        const auto region = f.engine.read64(address), length = f.engine.read64(size);
        require(region <= block + 8 && block + 8 < region + length && (f.engine.read32(info) & 3) == 3 && f.engine.read32(count) == 9,
                "mach_vm_region basic info");
        const auto name = f.process.allocate_guest(256);
        require(f.sys("_proc_regionfilename", {f.sys("_getpid"), block, name, 256}) == 0, "anonymous region has no file");
    }
}

// Names real apps import that were missing (VS Code's libSystem names, Blender's Python
// stdlib modules): rand48, ndbm, NIS/RPC, inet_aton and friends, libproc, mount info,
// copyfile states, multibyte, uuid v1, __clear_cache.
void test_threads_extra(Fixture& f) {
    require(f.sys("_qos_class_main") == 0x21, "qos_class_main is USER_INTERACTIVE");
    const auto attr = f.process.allocate_guest(64), out = f.process.allocate_guest(16);
    require(f.sys("_pthread_attr_init", {attr}) == 0, "pthread_attr_init");
    require(f.sys("_pthread_attr_setstack", {attr, out, 1024}) == 22, "invalid stack size rejected");
    require(f.sys("_pthread_attr_getstack", {attr, out, out + 8}) == 0 && f.engine.read64(out) == 0 && f.engine.read64(out + 8) != 0,
            "pthread_attr_getstack: no address, the default size");
    const auto stack = f.process.allocate_guest(65536, 16384);
    require(f.sys("_pthread_attr_setstack", {attr, stack, 65536}) == 0 &&
            f.sys("_pthread_attr_getstackaddr", {attr, out}) == 0 && f.engine.read64(out) == stack + 65536 &&
            f.sys("_pthread_attr_getstack", {attr, out, out + 8}) == 0 && f.engine.read64(out) == stack &&
            f.engine.read64(out + 8) == 65536, "stack base, initial SP and size");
    require(f.sys("_pthread_setconcurrency", {4}) == 0 && f.sys("_pthread_getconcurrency") == 4, "the concurrency level is kept");
    const auto mutexattr = f.process.allocate_guest(16);
    require(f.sys("_pthread_mutexattr_setprioceiling", {mutexattr, 30}) == 0 && f.sys("_pthread_mutexattr_getprioceiling", {mutexattr, out}) == 0 &&
            f.engine.read32(out) == 30, "priority ceilings are kept");
    require(f.sys("_sem_init", {out, 0, 1}) == UINT64_MAX, "Darwin has no unnamed semaphores");
    static Address jitted = 0;
    const auto callback = f.process.install_function("_gaps_jit_callback", [](transmute::CpuState& s, transmute::GuestMemory&) { jitted = s.x[0]; s.x[0] = 7; });
    require(f.sys("_pthread_jit_write_with_callback_np", {callback, 5}) == 7 && jitted == 5, "pthread_jit_write_with_callback_np runs the callback");
    const auto rwattr = f.process.allocate_guest(24), rwlock = f.process.allocate_guest(200);
    require(f.sys("_pthread_rwlockattr_init", {rwattr}) == 0 &&
            f.sys("_pthread_rwlockattr_getpshared", {rwattr, out}) == 0 && f.engine.read32(out) == 2 &&
            f.sys("_pthread_rwlockattr_setpshared", {rwattr, 1}) == 0 &&
            f.sys("_pthread_rwlockattr_setpshared", {rwattr, 3}) == 22 &&
            f.sys("_pthread_rwlockattr_getpshared", {rwattr, out}) == 0 && f.engine.read32(out) == 1 &&
            f.sys("_pthread_rwlockattr_setpshared", {rwattr, 2}) == 0 &&
            f.sys("_pthread_rwlockattr_getpshared", {rwattr, out}) == 0 && f.engine.read32(out) == 2, "rwlock attributes: sharing modes");
    require(f.sys("_pthread_rwlock_init", {rwlock, rwattr}) == 0 && f.sys("_pthread_rwlock_destroy", {rwlock}) == 0 &&
            f.sys("_pthread_rwlockattr_destroy", {rwattr}) == 0, "pthread_rwlock_init with attributes");
    // QoS classes and guard sizes are kept on the attribute.
    const auto qos = f.process.allocate_guest(8);
    require(f.sys("_pthread_attr_get_qos_class_np", {attr, qos, qos + 4}) == 0 && f.engine.read32(qos) == 0 && f.engine.read32(qos + 4) == 0,
            "no QoS class until one is set");
    require(f.sys("_pthread_attr_set_qos_class_np", {attr, 0x19, static_cast<Address>(-3)}) == 0 &&
            f.sys("_pthread_attr_get_qos_class_np", {attr, qos, qos + 4}) == 0 && f.engine.read32(qos) == 0x19 &&
            static_cast<std::int32_t>(f.engine.read32(qos + 4)) == -3, "QoS class round trip");
    static Fixture* fixture = &f;
    const auto inspect = f.process.install_function("_gaps_thread_qos", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        const auto thread = fixture->process.current_thread();
        m.write32(s.x[0], thread->requested_qos);
        m.write32(s.x[0] + 4, static_cast<std::uint32_t>(thread->requested_relative));
        s.x[0] = 0;
    });
    f.engine.write64(qos, 0);
    require(f.sys("_pthread_create", {out, attr, inspect, qos}) == 0 && f.sys("_pthread_join", {f.engine.read64(out), 0}) == 0 &&
            f.engine.read32(qos) == 0x19 && static_cast<std::int32_t>(f.engine.read32(qos + 4)) == -3,
            "new worker starts with its attribute's QoS class and relative priority");
    require(f.sys("_pthread_attr_getguardsize", {attr, out}) == 0 && f.engine.read64(out) == 16384, "one guard page by default");
    require(f.sys("_pthread_attr_setguardsize", {attr, 20000}) == 0 && f.sys("_pthread_attr_getguardsize", {attr, out}) == 0 &&
            f.engine.read64(out) == 32768, "guard sizes round up to whole pages");
}

void test_app_imports(Fixture& f) {
    // rand48: srand48(1) gives glibc's well-known first values.
    f.sys("_srand48", {1});
    require(f.sys("_lrand48") == 89400484 && f.sys("_lrand48") == 976015093 && f.sys("_lrand48") == 1792756325, "lrand48 after srand48(1)");
    f.sys("_srand48", {1});
    require(f.sys("_mrand48") == 178800969, "mrand48 after srand48(1)");
    {
        // nrand48 advances its own xsubi[3] and leaves the process generator alone.
        const auto xsubi = f.process.allocate_guest(8);
        f.engine.write32(xsubi, 0x0001330E); f.engine.write32(xsubi + 4, 0);   // {0x330E, 1, 0}: srand48(1)'s X
        require(f.sys("_nrand48", {xsubi}) == 89400484 && f.sys("_nrand48", {xsubi}) == 976015093, "nrand48 with its own state");
        f.sys("_srand48", {1});
        require(f.sys("_lrand48") == 89400484, "the process generator is independent");
        // seed48 returns the previous X and sets a new one.
        const auto seed = f.process.allocate_guest(8);
        f.engine.write32(seed, 0x0001330E); f.engine.write32(seed + 4, 0);
        const auto previous = f.sys("_seed48", {seed});
        require(previous && f.sys("_lrand48") == 89400484, "seed48");
        // crypt: the DES hashes (reference values from another crypt(3) implementation).
        for (const auto& [key, setting, expected] : std::array<std::tuple<const char*, const char*, const char*>, 6>{{
                 {"test", "ab", "abgOeLfPimXQo"}, {"password", "..", "..UZoIyj/Hy/c"}, {"", "ab", "abmF1QH4PEr.E"},
                 {"test", "_J9..salt", "_J9..salthGVxOQgfL1M"}, {"abcdefghij", "_J9..salt", "_J9..saltiRi1HO8NmTo"},
                 {"a long password over eight", "_J9..salt", "_J9..saltIWvpcSQoZS2"}}}) {
            const auto hashed = f.sys("_crypt", {f.text(key), f.text(setting)});
            require(hashed && f.read(hashed) == expected, std::string("crypt(\"") + key + "\", \"" + setting + "\") is " +
                    (hashed ? f.read(hashed) : std::string("NULL")));
        }
        require(f.sys("_crypt", {f.text("x"), f.text("_J9")}) == 0 && f.engine.read32(f.sys("___error")) == 22, "a short extended setting");
        // setkey and encrypt: a block encrypted and decrypted with the same key comes back.
        const auto bits = f.process.allocate_guest(64), block = f.process.allocate_guest(64);
        auto& memory = static_cast<transmute::GuestMemory&>(f.engine);
        for (std::uint64_t i = 0; i < 64; ++i) { memory.write8(bits + i, static_cast<std::uint8_t>((i * 7) % 3 == 0)); memory.write8(block + i, static_cast<std::uint8_t>(i % 5 == 1)); }
        f.sys("_setkey", {bits});
        f.sys("_encrypt", {block, 0});
        bool changed = false;
        for (std::uint64_t i = 0; i < 64; ++i) changed = changed || memory.read8(block + i) != static_cast<std::uint8_t>(i % 5 == 1);
        f.sys("_encrypt", {block, 1});
        bool same = true;
        for (std::uint64_t i = 0; i < 64; ++i) same = same && memory.read8(block + i) == static_cast<std::uint8_t>(i % 5 == 1);
        require(changed && same, "encrypt and decrypt with setkey's key");
    }
    // ndbm: store, fetch, replace, insert-exists, delete, iterate, reopen.
    {
        const auto root = std::filesystem::temp_directory_path() / "alchemy-ndbm-test";
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::filesystem::create_directories(root);
        const auto name = f.text(alchemy::guest_path_string(root / "db"));
        const auto open = [&](std::uint64_t flags) { return f.sys("_dbm_open", {name, flags, 0644}); };
        auto db = open(0x202);   // O_RDWR | O_CREAT
        require(db != 0, "dbm_open creates the database");
        const auto key = f.text("alpha"), value = f.text("one"), other = f.text("second value");
        require(f.sys("_dbm_store", {db, key, 5, value, 3, 0}) == 0, "dbm_store insert");
        require(f.sys("_dbm_store", {db, key, 5, other, 12, 0}) == 1, "dbm_store DBM_INSERT keeps an existing key");
        require(f.sys("_dbm_store", {db, key, 5, other, 12, 1}) == 0, "dbm_store DBM_REPLACE");
        const auto beta = f.text("beta");
        require(f.sys("_dbm_store", {db, beta, 4, value, 3, 1}) == 0, "second key");
        const auto fetched = f.sys("_dbm_fetch", {db, key, 5});
        require(fetched && guest_bytes(f, fetched, 12) == bytes("second value"), "dbm_fetch");
        require(f.sys("_dbm_fetch", {db, f.text("gamma"), 5}) == 0, "dbm_fetch of a missing key");
        const auto first = f.sys("_dbm_firstkey", {db});
        require(first && guest_bytes(f, first, 5) == bytes("alpha"), "dbm_firstkey in byte order");
        const auto second = f.sys("_dbm_nextkey", {db});
        require(second && guest_bytes(f, second, 4) == bytes("beta") && f.sys("_dbm_nextkey", {db}) == 0, "dbm_nextkey");
        require(f.sys("_dbm_delete", {db, beta, 4}) == 0 && f.sys("_dbm_delete", {db, beta, 4}) == UINT64_MAX, "dbm_delete");
        require(f.sys("_dbm_error", {db}) == 0 && f.sys("_dbm_clearerr", {db}) == 0, "dbm_error");
        f.sys("_dbm_close", {db});
        db = open(0);   // O_RDONLY: the log is replayed
        require(db != 0, "dbm_open reopens");
        const auto again = f.sys("_dbm_fetch", {db, key, 5});
        require(again && guest_bytes(f, again, 12) == bytes("second value") && f.sys("_dbm_fetch", {db, beta, 4}) == 0, "the database persists");
        require(f.sys("_dbm_store", {db, beta, 4, value, 3, 1}) == UINT64_MAX, "a read-only database refuses stores");
        f.sys("_dbm_close", {db});
        { std::ofstream bad(root / "bad.db"); bad << "not a database"; }
        require(f.sys("_dbm_open", {f.text(alchemy::guest_path_string(root / "bad")), 0, 0}) == 0, "a foreign file is refused (EFTYPE)");
        std::filesystem::remove_all(root, ignored);
    }
    // NIS and Sun RPC are unavailable.
    {
        const auto domain = f.process.allocate_guest(8);
        require(f.sys("_yp_get_default_domain", {domain}) == 12, "YPERR_NODOM");
        require(f.sys("_yp_match", {0, 0, 0, 0, 0, 0}) == 10, "YPERR_YPBIND");
        require(f.read(f.sys("_yperr_string", {12})) == "Local domain name not set", "yperr_string");
        require(f.sys("_clnt_create", {f.text("localhost"), 100004, 2, f.text("udp")}) == 0, "clnt_create fails");
        require(f.read(f.sys("_clnt_spcreateerror", {f.text("nis")})).starts_with("nis: RPC: Port mapper failure"), "clnt_spcreateerror");
    }
    // inet_aton and the classful helpers (network-order results).
    {
        const auto address = f.process.allocate_guest(4);
        require(f.sys("_inet_aton", {f.text("127.0.0.1"), address}) == 1 && f.engine.read32(address) == 0x0100007fU, "inet_aton dotted quad");
        require(f.sys("_inet_aton", {f.text("10.1"), address}) == 1 && f.engine.read32(address) == 0x0100000aU, "inet_aton a.b");
        require(f.sys("_inet_aton", {f.text("0x7f.1"), address}) == 1 && f.engine.read32(address) == 0x0100007fU, "inet_aton hex part");
        require(f.sys("_inet_aton", {f.text("256.1.1.1"), address}) == 0 && f.sys("_inet_aton", {f.text("1.2.3.4.5"), address}) == 0 &&
                f.sys("_inet_aton", {f.text("1.2.3.x"), address}) == 0, "inet_aton rejects malformed addresses");
        require(static_cast<std::uint32_t>(f.sys("_inet_network", {f.text("192.168.1")})) == 0xc0a801U, "inet_network");
        require(static_cast<std::uint32_t>(f.sys("_inet_makeaddr", {10, 5})) == 0x0500000aU, "inet_makeaddr class A");
        require(static_cast<std::uint32_t>(f.sys("_inet_netof", {0x0101a8c0U})) == 0xc0a801U &&
                static_cast<std::uint32_t>(f.sys("_inet_lnaof", {0x0101a8c0U})) == 1, "inet_netof/inet_lnaof class C");
    }
    // libproc: pid lists count pids, fdinfo describes this process's vnodes.
    {
        const auto pid = f.sys("_getpid");
        const auto total = static_cast<std::int32_t>(f.sys("_proc_listallpids", {0, 0}));
        require(total > 0, "proc_listallpids counts");
        const auto pids = f.process.allocate_guest(static_cast<std::uint64_t>(total) * 4);
        const auto listed = static_cast<std::int32_t>(f.sys("_proc_listallpids", {pids, static_cast<std::uint64_t>(total) * 4}));
        require(listed > 0 && listed <= total, "proc_listallpids lists");
        const auto path = std::filesystem::temp_directory_path() / "alchemy-fdinfo.txt";
        { std::ofstream file(path, std::ios::binary); file << "0123456789"; }
        const auto fd = f.sys("_open", {f.text(alchemy::guest_path_string(path)), 0, 0});
        require(static_cast<std::int32_t>(fd) >= 0, "open for fdinfo");
        const auto info = f.process.allocate_guest(1200);
        require(f.sys("_proc_pidfdinfo", {pid, fd, 2, info, 1200}) == 1200, "proc_pidfdinfo PROC_PIDFDVNODEPATHINFO");
        require(f.engine.read32(info + 16) == 1 && f.engine.read32(info + 24 + 136) == 1 && f.engine.read64(info + 24 + 88) == 10, "vnode info");
        require(f.read(info + 176) == alchemy::guest_path_string(path), "the descriptor's path");
        require(f.sys("_proc_pidfdinfo", {pid, fd, 3, info, 1200}) == 0, "socket flavors are not offered");
        require(f.sys("_proc_pidfdinfo", {pid, fd, 2, info, 100}) == 0, "a short buffer fails");
        f.sys("_close", {fd});
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        const auto token = f.process.allocate_guest(32);
        f.engine.fill_bytes(token, 0, 32); f.engine.write32(token + 20, static_cast<std::uint32_t>(pid));
        require(f.sys("_proc_signal_with_audittoken", {token, 0}) == 0, "signal 0 to self");
        require(f.sys("_proc_signal_with_audittoken", {0, 0}) == 22, "a NULL token is EINVAL");
    }
    // Mounted file systems: "/" first, every record a statfs.
    {
        const auto count = static_cast<std::int32_t>(f.sys("_getfsstat", {0, 0, 2}));
        require(count >= 1, "getfsstat counts");
        const auto buffer = f.process.allocate_guest(static_cast<std::uint64_t>(count) * 2168);
        require(static_cast<std::int32_t>(f.sys("_getfsstat", {buffer, static_cast<std::uint64_t>(count) * 2168, 2})) == count, "getfsstat fills");
        require(f.read(buffer + 88) == "/", "the first file system is mounted on /");
        const auto out = f.process.allocate_guest(8);
        require(static_cast<std::int32_t>(f.sys("_getmntinfo", {out, 2})) == count && f.read(f.engine.read64(out) + 88) == "/", "getmntinfo");
        require(static_cast<std::int32_t>(f.sys("_getmntinfo_r_np", {out, 2})) == count, "getmntinfo_r_np");
        f.sys("_free", {f.engine.read64(out)});
    }
    // copyfile states record what was copied.
    {
        const auto root = std::filesystem::temp_directory_path() / "alchemy-copyfile-state";
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
        std::filesystem::create_directories(root);
        { std::ofstream file(root / "from.txt", std::ios::binary); file << "twelve bytes"; }
        const auto state = f.sys("_copyfile_state_alloc");
        require(state != 0, "copyfile_state_alloc");
        const auto from = f.text(alchemy::guest_path_string(root / "from.txt")), to = f.text(alchemy::guest_path_string(root / "to.txt"));
        require(f.sys("_copyfile", {f.text(alchemy::guest_path_string(root)), 0, 0, 0x50007}) == 0 &&
                f.sys("_copyfile", {from, to, state, 0x10007}) == 0 && !std::filesystem::exists(root / "to.txt"),
                "COPYFILE_CHECK must inspect files and directories without creating a destination");
        require(f.sys("_copyfile", {to, 0, 0, 0x10007}) == UINT64_MAX, "COPYFILE_CHECK on missing source");
        require(f.sys("_copyfile", {from, to, state, 1 << 3}) == 0, "copyfile COPYFILE_DATA");
        const auto value = f.process.allocate_guest(8);
        require(f.sys("_copyfile_state_get", {state, 8, value}) == 0 && f.engine.read64(value) == 12, "COPYFILE_STATE_COPIED");
        require(f.sys("_copyfile_state_get", {state, 2, value}) == 0 && f.read(f.engine.read64(value)) == alchemy::guest_path_string(root / "from.txt"),
                "COPYFILE_STATE_SRC_FILENAME");
        require(f.sys("_copyfile_state_get", {state, 10, value}) == 0 && f.byte(value) == 0, "nothing is cloned");
        require(f.sys("_copyfile_state_set", {state, 7, 0x1234}) == 0 && f.sys("_copyfile_state_get", {state, 7, value}) == 0 &&
                f.engine.read64(value) == 0x1234, "COPYFILE_STATE_STATUS_CTX round trip");
        require(f.sys("_copyfile_state_get", {state, 99, value}) == UINT64_MAX, "an unknown flag is EINVAL");
        require(f.sys("_copyfile_state_free", {state}) == 0, "copyfile_state_free");
        std::filesystem::remove_all(root, ignored);
    }
    // getdomainname (no NIS domain), fchflags (as chflags), multibyte, uuid v1, __clear_cache.
    {
        const auto name = f.process.allocate_guest(64);
        static_cast<transmute::GuestMemory&>(f.engine).write8(name, 'x');
        require(f.sys("_getdomainname", {name, 64}) == 0 && f.byte(name) == 0, "getdomainname is empty");
        require(f.sys("_fchflags", {0, 0}) == UINT64_MAX, "fchflags fails as chflags does");
        const auto out = f.process.allocate_guest(8);
        require(f.sys("_wctomb", {0, 'a'}) == 0 && f.sys("_wctomb", {out, 'a'}) == 1 && f.byte(out) == 'a', "wctomb");
        require(f.sys("_wctomb", {out, 0x263a}) == UINT64_MAX, "wctomb outside the C locale");
        require(f.sys("_mblen", {f.text("abc"), 3}) == 1 && f.sys("_mblen", {0, 0}) == 0, "mblen");
        const auto first = f.process.allocate_guest(16), second = f.process.allocate_guest(16);
        require(f.sys("_uuid_generate_time", {first}) == 0 && f.sys("_uuid_generate_time", {second}) == 0, "uuid_generate_time");
        require((f.byte(first + 6) >> 4) == 1 && (f.byte(first + 8) & 0xc0) == 0x80, "version 1, RFC 4122 variant");
        require(guest_bytes(f, first, 16) != guest_bytes(f, second, 16) && guest_bytes(f, first + 10, 6) == guest_bytes(f, second + 10, 6),
                "time-ordered UUIDs share the node");
        const auto code = f.process.allocate_guest(64);
        require(f.sys("___clear_cache", {code, code + 64}) == 0, "__clear_cache");
    }
}

// B31: conformance findings (conformance/results.md).
void test_b31(Fixture& f) {
    const auto system = "/usr/lib/libSystem.B.dylib";
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    auto& bytes = static_cast<transmute::GuestMemory&>(f.engine);
    // printf %n, as Apple's Libc: stored when the format is in read-only memory (a
    // literal), with the length modifier's width; a NULL pointer is skipped; a format
    // in writable memory stops the program. wprintf stores it whatever holds the format.
    const auto literal = [&f](std::string_view value) {
        const auto address = f.process.allocate_guest(value.size() + 1);
        f.engine.write_bytes(address, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        static_cast<transmute::GuestMemory&>(f.engine).write8(address + value.size(), 0);
        f.engine.set_memory_access(address, true, false, false);
        return address;
    };
    const auto buffer = f.process.allocate_guest(64), list = f.process.allocate_guest(32), count = f.process.allocate_guest(16);
    f.engine.write64(count, ~0ULL); f.engine.write64(count + 8, ~0ULL);
    f.engine.write64(list, 7); f.engine.write64(list + 8, count);
    require(f.sys("_vsnprintf", {buffer, 64, literal("ab%dc%n!"), list}) == 5 && f.read(buffer) == "ab7c!" &&
            f.engine.read64(count) == 0xffffffff00000004ULL, "%n stores an int");
    f.engine.write64(list, count); f.engine.write64(list + 8, count + 8);
    require(f.sys("_vsnprintf", {buffer, 64, literal("xyz%hhnabc%lln"), list}) == 6 &&
            f.engine.read64(count) == 0xffffffff00000003ULL && f.engine.read64(count + 8) == 6, "%hhn and %lln");
    f.engine.write64(list, 0);
    require(f.sys("_vsnprintf", {buffer, 64, f.text("q%n"), list}) == 1, "a NULL %n pointer is skipped");
    f.engine.write64(list, count);
    bool stopped{};
    try { static_cast<void>(f.sys("_vsnprintf", {buffer, 64, f.text("q%n"), list})); } catch (const std::runtime_error&) { stopped = true; }
    require(stopped && f.engine.read64(count) == 0xffffffff00000003ULL, "%n in a writable format stopped the program");
    const std::u32string wide_format{char32_t{0xe9}, U't', char32_t{0xe9}, U'%', U'n'};   // e-acute, t, e-acute
    const auto wide = f.process.allocate_guest((wide_format.size() + 1) * 4);
    for (std::size_t at = 0; at <= wide_format.size(); ++at) f.engine.write32(wide + at * 4, at < wide_format.size() ? wide_format[at] : 0);
    f.engine.write64(count, ~0ULL);
    require(f.sys("_vswprintf", {buffer, 16, wide, list}) == 3 && f.engine.read64(count) == 0xffffffff00000003ULL,
            "wprintf %n counts wide characters");
    // __vsnprintf_chk (fortified vsnprintf): the bound must fit the destination's size.
    f.engine.write64(list, 42);
    require(f.sys("___vsnprintf_chk", {buffer, 8, 0, 64, f.text("n=%d"), list}) == 4 && f.read(buffer) == "n=42", "__vsnprintf_chk");
    stopped = false;
    try { static_cast<void>(f.sys("___vsnprintf_chk", {buffer, 65, 0, 64, f.text("x"), list})); } catch (const std::runtime_error&) { stopped = true; }
    require(stopped, "__vsnprintf_chk with a bound past the destination did not stop");

    // signgam: lgamma stores the sign of Gamma(x) there.
    const auto signgam = f.symbol(system, "_signgam");
    const auto lgamma = [&f, system](double value) {
        alchemy::CallRegs registers;
        registers.v[0] = alchemy::VectorRegister{std::bit_cast<std::uint64_t>(value), 0};
        return alchemy::engine_call_regs(f.engine, f.symbol(system, "_lgamma"), registers).d(0);
    };
    require(std::abs(lgamma(-0.5) - 1.2655121234846454) < 1e-12 && bytes.read32(signgam) == 0xffffffffU, "lgamma(-0.5) sets signgam -1");
    require(std::abs(lgamma(3.0) - std::log(2.0)) < 1e-12 && bytes.read32(signgam) == 1, "lgamma(3) sets signgam 1");

    // Names programs with _DARWIN_C_SOURCE import, and the ones that are unavailable (ENOSYS 78).
    require(f.symbol(system, "_popen$DARWIN_EXTSN") != f.symbol(system, "_popen"), "popen has a separate unlimited-stream entry point");
    require(!f.sys("_popen$DARWIN_EXTSN", {f.text("exit 0"), f.text("x")}) && errno_value() == 22,
            "popen$DARWIN_EXTSN still validates the mode");
    require(f.sys("_daemon", {0, 0}) == UINT64_MAX && errno_value() == 78, "daemon is ENOSYS");
    // Darwin LP64 message types are eight bytes and excluded from msgsz.
    {
        const auto queue = f.sys("_msgget", {0, 0600});
        const auto message = f.process.allocate_guest(16), control = f.process.allocate_guest(120);
        f.engine.write64(message, 0x100000002ULL);
        f.engine.write64(message + 8, 0x0123456789abcdefULL);
        require(queue != UINT64_MAX && !f.sys("_msgsnd", {queue, message, 8, 0x800}), "private queue send");
        f.engine.fill_bytes(control, 0x7f, 120);
        require(!f.sys("_msgctl", {queue, 2, control}) && f.engine.read64(control + 32) == 8 &&
                f.engine.read64(control + 40) == 1 && f.engine.read64(control + 48) == 2048 &&
                f.engine.read64(control + 64) && !f.engine.read64(control + 76) &&
                f.engine.read64(control + 88) && f.engine.read32(control + 116) == 0x7f7f7f7f,
                "packed Darwin message queue status");
        require(f.sys("_msgrcv", {queue, message, 3, 0, 0x800}) == UINT64_MAX && errno_value() == 7,
                "short receive must leave an oversized message on the queue");
        f.engine.fill_bytes(message, 0, 16);
        require(f.sys("_msgrcv", {queue, message, 3, 0x100000002ULL, 0x1800}) == 3 &&
                f.engine.read64(message) == 0x100000002ULL && f.engine.read64(message + 8) == 0xabcdef &&
                f.sys("_msgrcv", {queue, message, 8, 0, 0x800}) == UINT64_MAX && errno_value() == 91,
                "truncated receive and empty queue");
        require(!f.sys("_msgctl", {queue, 0, 0}) && f.sys("_msgctl", {queue, 2, control}) == UINT64_MAX &&
                errno_value() == 22, "removed queue ID must be stale");
    }

    // bind: sin_len is replaced by the length argument (xnu sockargs), so garbage there is harmless.
    const auto socket = f.sys("_socket", {2, 1, 0});
    require(static_cast<std::uint32_t>(socket) != UINT32_MAX, "socket");
    const auto address = f.process.allocate_guest(16);
    for (unsigned at = 0; at < 16; ++at) bytes.write8(address + at, 0xaa);
    bytes.write8(address + 1, 2);                                         // AF_INET
    bytes.write8(address + 2, 0); bytes.write8(address + 3, 0);          // port 0
    f.engine.write32(address + 4, 0x0100007f);                            // 127.0.0.1
    require(f.sys("_bind", {socket, address, 16}) == 0, "bind ignores sin_len and sin_zero");
    require(f.sys("_bind", {socket, address, 8}) == UINT64_MAX && errno_value() == 22, "a short address is EINVAL");
    static_cast<void>(f.sys("_close", {socket}));

    // libpthread's name for the stack probe.
    require(f.symbol(system, "_thread_chkstk_darwin") == f.symbol(system, "___chkstk_darwin"), "thread_chkstk_darwin");
}

void test_b33(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    // sbrk / brk, as Libc's emulation: a 4 MiB region handed out in order.
    const auto start = f.sys("_sbrk", {0});
    require(start && start != UINT64_MAX, "sbrk(0) answers the break");
    require(f.sys("_sbrk", {100}) == start && f.sys("_sbrk", {0}) == start + 100, "sbrk moves the break");
    f.engine.write64(start + 92, 0x1122334455667788ULL);
    require(f.engine.read64(start + 92) == 0x1122334455667788ULL, "the memory sbrk handed out is usable");
    require(f.sys("_sbrk", {static_cast<std::uint32_t>(-50)}) == start + 100, "a negative increment answers the break");
    require(f.sys("_sbrk", {5 * 1024 * 1024}) == UINT64_MAX && errno_value() == 12, "more than the region is ENOMEM");
    require(f.sys("_sbrk", {0}) == start + 100, "a failed sbrk leaves the break");
    require(f.sys("_brk", {start + 4096}) == UINT64_MAX && errno_value() == 12, "brk is ENOMEM");
    // POSIX numbered printf arguments (LLVM OpenMP's messages): %n$ and *m$; a literal '$' is text.
    const auto buffer = f.process.allocate_guest(64), list = f.process.allocate_guest(32);
    f.engine.write64(list, 7); f.engine.write64(list + 8, f.text("x"));
    require(f.sys("_vsnprintf", {buffer, 64, f.text("%2$s-%1$d"), list}) == 3 && f.read(buffer) == "x-7", "%2$s-%1$d");
    f.engine.write64(list, 42); f.engine.write64(list + 8, 5);
    require(f.sys("_vsnprintf", {buffer, 64, f.text("[%1$*2$d|%1$-*2$d]"), list}) == 13 && f.read(buffer) == "[   42|42   ]", "%1$*2$d");
    require(f.sys("_vsnprintf", {buffer, 64, f.text("$%d"), list}) == 3 && f.read(buffer) == "$42", "a literal $");
    bool mixed = false;
    try { static_cast<void>(f.sys("_vsnprintf", {buffer, 64, f.text("%1$d %d"), list})); } catch (const std::runtime_error&) { mixed = true; }
    require(mixed, "mixed numbered and unnumbered arguments were accepted");
}

void test_system_version_file(Fixture& f) {
    const auto path = f.text("/System/Library/CoreServices/SystemVersion.plist");
    const auto directory = f.text("/System/Library/CoreServices");
    const auto status = f.process.allocate_guest(144);
    require(!f.sys("_stat", {path, status}) && (f.engine.read32(status + 4) & 0xffff) == 0100444,
            "SystemVersion.plist must be a read-only regular file");
    const auto size = f.engine.read64(status + 96), inode = f.engine.read64(status + 8);
    require(size && size < 4096 && inode && !f.sys("_access", {path, 4}) && !f.sys("_lstat", {path, status}) &&
            f.engine.read64(status + 8) == inode, "inconsistent version file metadata");
    const auto buffer = f.process.allocate_guest(2 * size);
    const auto stream = f.sys("_fopen", {path, f.text("rb")});
    require(stream && !f.sys("_fstat", {f.sys("_fileno", {stream}), status}) &&
            f.engine.read64(status + 96) == size && f.engine.read64(status + 8) == inode, "stat and fstat differ");
    // Darwin libc ftell_feof. An incomplete item consumes all the bytes,
    // and asking for the position must leave the EOF indicator alone.
    require(!f.sys("_fseek", {stream, 0, 0}) && !f.sys("_fread", {buffer, 2 * size, 1, stream}) &&
            f.sys("_ftell", {stream}) == size && f.sys("_feof", {stream}) && !f.sys("_ferror", {stream}),
            "ftell lost EOF after a short final item");
    require(!f.sys("_fseek", {stream, 0, 0}) && !f.sys("_feof", {stream}) &&
            f.sys("_fgetc", {stream}) == '<' && !f.sys("_fclose", {stream}), "rewind did not clear EOF");

    const auto cf = alchemy::core_foundation_library;
    const auto data = f.call(cf, "_CFDataCreate", {0, buffer, size});
    const auto plist = f.call(cf, "_CFPropertyListCreateWithData", {0, data, 0, 0, 0});
    require(plist != 0, "system version bytes are not a property list");
    for (const auto& [key, value] : alchemy::system_version_fields)
        require(f.cf.utf8(f.cf.dictionary_value(plist, f.cf.string(key))) == value, "wrong system profile field");
    f.call(cf, "_CFRelease", {plist});
    f.call(cf, "_CFRelease", {data});

    const auto dir = f.sys("_opendir", {directory});
    require(dir && !f.sys("_stat", {directory, status}) && f.byte(status + 6) == 2, "wrong CoreServices link count");
    require(!f.sys("_dirstat_np", {directory, 0, status, 16}) && f.engine.read64(status + 8) == 1 &&
            f.engine.read64(status) == ((size + 511) & ~511ULL), "wrong CoreServices allocation or entry count");
    unsigned files = 0;
    while (const auto item = f.sys("_readdir", {dir})) {
        if (f.read(item + 21) != "SystemVersion.plist") continue;
        require(f.byte(item + 20) == 8 && f.engine.read64(item) == inode, "wrong version file type or inode");
        ++files;
    }
    const auto fd = f.sys("_openat", {f.sys("_dirfd", {dir}), f.text("SystemVersion.plist"), 0});
    require(files == 1 && fd < 1024 && !f.sys("_closedir", {dir}), "missing CoreServices version file");
    const auto other = f.sys("_open", {path, 0}), alias = f.sys("_dup", {fd});
    require(!f.sys("_flistxattr", {fd, 0, 0, 0}) &&
            f.sys("_getxattr", {path, f.text("test"), 0, 0, 0, 0}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 93,
            "unexpected system version extended attributes");
    require(other < 1024 && alias < 1024 && f.sys("_read", {fd, buffer, 1}) == 1 && f.byte(buffer) == '<' &&
            f.sys("_read", {alias, buffer, 1}) == 1 && f.byte(buffer) == '?' &&
            f.sys("_read", {other, buffer, 1}) == 1 && f.byte(buffer) == '<', "open/dup positions differ");
    require(f.sys("_pread", {alias, buffer, 1, 0}) == 1 && f.byte(buffer) == '<' &&
            f.sys("_lseek", {fd, 0, 1}) == 2 && f.sys("_lseek", {alias, UINT64_MAX, 2}) == size - 1 &&
            f.sys("_read", {fd, buffer, 2}) == 1 && !f.sys("_read", {fd, buffer, 1}), "version file seek or EOF");
    require(f.sys("_write", {alias, buffer, 1}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 9 &&
            !f.sys("_close", {fd}) && !f.sys("_close", {other}) && !f.sys("_close", {alias}), "read-only descriptor");
    require(f.sys("_open", {path, 2}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 30 &&
            f.sys("_unlink", {path}) == UINT64_MAX && f.engine.read32(f.sys("___error")) == 30,
            "version file mutation was not refused with EROFS");
}

// /System/Library/Fonts: a read-only view of the host's system fonts (fw-ui's
// design; fontconfig apps look there). Skipped on a host without Arial.
void test_fonts_view(Fixture& f) {
    const auto errno_value = [&f] { return f.engine.read32(f.sys("___error")); };
    const auto status = f.process.allocate_guest(144);
    if (f.sys("_stat", {f.text("/System/Library/Fonts/arial.ttf"), status}) != 0) {
        std::cout << "fonts view skipped: no arial.ttf among the host's fonts\n";
        return;
    }
    const auto fd = f.sys("_open", {f.text("/System/Library/Fonts/arial.ttf"), 0});
    require(fd < 1024, "a font opens for reading");
    const auto buffer = f.process.allocate_guest(4);
    require(f.sys("_read", {fd, buffer, 4}) == 4 && f.engine.read32(buffer) == 0x00000100, "its first bytes (sfnt version 1.0)");
    f.sys("_close", {fd});
    const auto directory = f.sys("_opendir", {f.text("/System/Library/Fonts")});
    require(directory != 0, "the directory lists");
    f.sys("_closedir", {directory});
    const auto refused = [&](std::uint64_t result, const char* what) {
        require(result == UINT64_MAX && errno_value() == 30, std::string(what) + " is EROFS");
    };
    refused(f.sys("_open", {f.text("/System/Library/Fonts/arial.ttf"), 2}), "open O_RDWR");
    refused(f.sys("_open", {f.text("/System/Library/Fonts/alchemy-new.ttf"), 0x201, 0644}), "open O_CREAT");
    refused(f.sys("_unlink", {f.text("/System/Library/Fonts/arial.ttf")}), "unlink");
    refused(f.sys("_mkdir", {f.text("/System/Library/Fonts/alchemy-dir"), 0755}), "mkdir");
    refused(f.sys("_rename", {f.text("/System/Library/Fonts/arial.ttf"), f.text("/System/Library/Fonts/arial2.ttf")}), "rename");
    refused(f.sys("_chmod", {f.text("/System/Library/Fonts/arial.ttf"), 0600}), "chmod");
    refused(f.sys("_mkstemp", {f.text("/System/Library/Fonts/alchemy-XXXXXX")}), "mkstemp");
    refused(f.sys("_unlinkat", {static_cast<std::uint64_t>(-2), f.text("/System/Library/Fonts/arial.ttf"), 0}), "unlinkat");
}

// Conformance exports (macOS comparison): getenv_copy_np, link_ntoa, backtrace_set_pcs_func,
// libc_set_introspection_hooks, scandir_b, fts_open_b.
void test_b39(Fixture& f) {
    const auto system = "/usr/lib/libSystem.B.dylib";
    // A global block (Block_copy answers it unchanged) whose invoke is `function`.
    const auto block = [&f, system](std::uint64_t function) {
        const auto descriptor = f.process.allocate_guest(16), value = f.process.allocate_guest(32);
        f.engine.write64(descriptor, 0); f.engine.write64(descriptor + 8, 32);
        f.engine.write64(value, f.symbol(system, "__NSConcreteGlobalBlock"));
        f.engine.write32(value + 8, 1U << 28); f.engine.write32(value + 12, 0);   // BLOCK_IS_GLOBAL
        f.engine.write64(value + 16, function); f.engine.write64(value + 24, descriptor);
        return value;
    };
    require(f.sys("_setenv", {f.text("ALCHEMY_B39"), f.text("copied"), 1}) == 0, "setenv");
    const auto copy = f.sys("_getenv_copy_np", {f.text("ALCHEMY_B39")});
    require(copy && copy != f.sys("_getenv", {f.text("ALCHEMY_B39")}) && f.read(copy) == "copied", "getenv_copy_np is a copy");
    f.sys("_free", {copy});
    require(f.sys("_getenv_copy_np", {f.text("ALCHEMY_B39_UNSET")}) == 0, "getenv_copy_np of an unset name");
    // struct sockaddr_dl {len, family, index, type, nlen, alen, slen, data[]}: "en0" and 00:1e:c2:0a:ff:01.
    const auto link = f.process.allocate_guest(32);
    const std::array<std::uint8_t, 17> sdl{20, 18, 1, 0, 6, 3, 6, 0, 'e', 'n', '0', 0x00, 0x1e, 0xc2, 0x0a, 0xff, 0x01};
    f.engine.write_bytes(link, sdl);
    require(f.read(f.sys("_link_ntoa", {link})) == "en0:0.1e.c2.a.ff.1", "link_ntoa");
    // backtrace_set_pcs_func: backtrace takes its addresses from the function; NULL restores the walk.
    const auto pcs = f.engine.register_guest_call([&f](auto& state, auto&) {
        f.engine.write64(state.x[0], 0xdeadbeef); f.engine.write32(state.x[2], 1);
    });
    static_cast<void>(f.sys("_backtrace_set_pcs_func", {pcs}));
    const auto frames = f.process.allocate_guest(16);
    f.engine.write64(frames, 0); f.engine.write64(frames + 8, 0);
    require(f.sys("_backtrace", {frames, 2}) == 1 && f.engine.read64(frames) == 0xdeadbeef && f.engine.read64(frames + 8) == 0,
            "backtrace uses the custom pcs function");
    static_cast<void>(f.sys("_backtrace_set_pcs_func", {0}));
    // libc_set_introspection_hooks: the old hooks come back, zero to begin with, then the set ones.
    const auto hooks = f.process.allocate_guest(40), old = f.process.allocate_guest(48);
    std::vector<std::pair<std::uint64_t, std::uint64_t>> writes;
    const auto will_write = f.engine.register_guest_call([&writes](auto& state, auto&) {
        writes.emplace_back(state.x[0], state.x[1]);
    });
    f.engine.fill_bytes(hooks, 0, 40);
    f.engine.write64(hooks, 1);
    f.engine.write64(hooks + 32, will_write);
    f.engine.write64(old + 40, 0x77);
    static_cast<void>(f.sys("_libc_set_introspection_hooks", {hooks, old, 48}));
    require(f.engine.read64(old) == 0 && f.engine.read64(old + 40) == 0, "the first old hooks are empty, the extra size zeroed");
    static_cast<void>(f.sys("_libc_set_introspection_hooks", {0, old, 40}));
    require(f.engine.read64(old) == 1 && f.engine.read64(old + 32) == will_write, "the set hooks come back");
    const auto file = f.sys("_fopen", {f.text("/dev/null"), f.text("r")});
    const auto dest = f.process.allocate_guest(32);
    require(file && f.sys("_fread", {dest, 4, 5, file}) == 0, "read at EOF");
    f.engine.write64(hooks + 32, 0);
    static_cast<void>(f.sys("_libc_set_introspection_hooks", {hooks, 0, 40}));
    require(f.sys("_fclose", {file}) == 0 && writes.size() == 2 &&
            writes[0].first == file && writes[0].second == 152 && writes[1].first == dest && writes[1].second == 20,
            "fread reports FILE and requested bytes even at EOF, then clearing the hook stops notifications");
    // <fstab.h>: one entry, the root file system; getfsfile("/") and getfsspec of its device find it.
    require(f.sys("_setfsent") == 1, "setfsent");
    const auto root = f.sys("_getfsent");
    require(root && f.read(f.engine.read64(root + 8)) == "/" && !f.read(f.engine.read64(root + 16)).empty() &&
            f.sys("_getfsent") == 0, "getfsent: the root file system, then the end");
    static_cast<void>(f.sys("_endfsent"));
    require(f.sys("_getfsfile", {f.text("/")}) == root && f.sys("_getfsspec", {f.engine.read64(root)}) == root &&
            f.sys("_getfsfile", {f.text("/nowhere")}) == 0, "getfsfile / getfsspec");
    // scandir_b: its selection block (called with itself first) keeps what it answers non-zero for.
    // Other processes can change /tmp between scans. Give both callbacks
    // a stable, nonempty directory so each must actually be invoked.
    const auto directory = f.text("/tmp/alchemy-scandir-XXXXXX");
    require(f.sys("_mkdtemp", {directory}) == directory, "scandir fixture directory");
    const auto child = f.text(f.read(directory) + "/entry");
    require(f.sys("_mkdir", {child, 0700}) == 0, "scandir fixture entry");
    const auto list = f.process.allocate_guest(8);
    const auto all = f.sys("_scandir", {directory, list, 0, 0});
    std::uint64_t seen_block = 0;
    const auto keep = [&](std::uint64_t answer) {
        return block(f.engine.register_guest_call([&seen_block, answer](auto& state, auto&) { seen_block = state.x[0]; state.x[0] = answer; }));
    };
    const auto keep_all = keep(1), keep_none = keep(0);
    require(all != UINT64_MAX && all > 0, "scandir sees the fixture entry");
    require(f.sys("_scandir_b", {directory, list, keep_all, 0}) == all && seen_block == keep_all,
            "scandir_b keeps entries through its block");
    require(f.sys("_scandir_b", {directory, list, keep_none, 0}) == 0 && seen_block == keep_none,
            "scandir_b rejects entries through its block");
    require(f.sys("_rmdir", {child}) == 0 && f.sys("_rmdir", {directory}) == 0, "remove scandir fixture");
}

void test_temporary_name_hooks(Fixture& f) {
    struct Event {
        char kind;
        Address pointer, size;
        bool operator==(const Event&) const = default;
    };
    std::vector<Event> events;
    const auto hook = [&](char kind) {
        return f.engine.register_guest_call([&f, &events, kind](auto& state, auto&) {
            const auto pointer = state.x[0];
            const auto size = kind == 's' ? f.read(pointer).size() + 1 : state.x[1];
            events.push_back({kind, pointer, size});
        });
    };
    const auto table = f.process.allocate_guest(40), saved = f.process.allocate_guest(40);
    f.engine.write64(table, 1);
    f.engine.write64(table + 8, hook('r'));
    f.engine.write64(table + 16, hook('s'));
    f.engine.write64(table + 24, 0);
    f.engine.write64(table + 32, hook('w'));
    const auto traced = [&](std::string_view function, std::initializer_list<Address> args) {
        events.clear();
        f.sys("_libc_set_introspection_hooks", {table, saved, 40});
        const auto result = f.sys(function, args);
        f.sys("_libc_set_introspection_hooks", {saved, 0, 40});
        return result;
    };

    // Create and remove a private file to obtain a known missing directory
    // argument and check that P_tmpdir is writable on the host.
    const auto missing = f.text("/var/tmp/alchemy-name-XXXXXX");
    const auto fd = f.sys("_mkstemp", {missing});
    require(fd != UINT64_MAX && f.sys("_close", {fd}) == 0 && f.sys("_unlink", {missing}) == 0, "writable P_tmpdir");
    const auto prefix = f.text("abcdefg");
    const auto path = traced("_tempnam", {missing, prefix});
    require(path && f.read(path).starts_with("/var/tmp/abcdefg") && f.sys("_access", {path, 0}) == UINT64_MAX,
            "tempnam names an uncreated file");
    require(events.size() == 6 && events[0] == Event{'s', missing, f.read(missing).size() + 1} &&
            events[1] == Event{'s', prefix, 8} && events[2].kind == 'r' && events[2].size == 1472 &&
            events[3].kind == 's' && events[3].size == 11 && f.read(events[3].pointer) == "%s%sXXXXXX" &&
            events[4].kind == 'r' && events[4].size == 9 && f.read(events[4].pointer) == "/var/tmp/" &&
            events[5] == Event{'r', prefix, 7}, "tempnam reports caller strings then the actual formatter reads");
    const auto global = events[2].pointer, directory = events[4].pointer;
    require(global && global != UINT64_MAX && f.sys("_querylocale", {0x3f, global}), "readable global locale object");
    f.sys("_free", {path});

    const auto locale = f.sys("_duplocale", {0});
    const auto previous = f.sys("_uselocale", {locale});
    const auto buffer = f.process.allocate_guest(1024);
    require(locale && previous && traced("_tmpnam", {buffer}) == buffer && f.read(buffer).starts_with("/var/tmp/tmp.0."),
            "tmpnam returns the supplied buffer");
    require(events.size() == 4 && events[0] == Event{'w', buffer, 1024} && events[1] == Event{'r', locale, 1472} &&
            events[2].kind == 's' && events[2].size == 17 && f.read(events[2].pointer) == "%stmp.%lu.XXXXXX" &&
            events[3] == Event{'r', directory, 9}, "tmpnam reports the active locale and the shared P_tmpdir string");
    require(f.sys("_uselocale", {previous}) == locale, "restore locale");
    f.sys("_freelocale", {locale});
    const auto shared = traced("_tmpnam", {0});
    require(shared && shared != buffer && events.size() == 4 && events[0] == Event{'w', shared, 1024} &&
            events[1] == Event{'r', global, 1472} && f.read(shared).starts_with("/var/tmp/tmp.1."),
            "tmpnam(NULL) reports the process buffer and restored global locale");
}

} // namespace

int main() {
    try {
        const auto stage = [](std::string_view name) { std::cout << "[stage] " << name << std::endl; };
        stage("pure"); test_pure();
        stage("fixture"); Fixture f;
        stage("alternate glob"); test_alternate_glob(f);
        stage("guest libSystem"); test_guest_libsystem(f);
        stage("guest misc"); test_guest_misc(f);
        stage("guest services"); test_guest_services(f);
        stage("app imports"); test_app_imports(f);
        stage("threads extra"); test_threads_extra(f);
        stage("os extras"); test_os_extras(f);
        stage("compiler-rt"); test_compiler_rt(f);
        stage("blocks"); test_blocks(f);
        stage("random states"); test_random_states(f);
        stage("sigsuspend"); test_sigsuspend(f);
        stage("bsd extra"); test_bsd_extra(f);
        stage("netdb extra"); test_netdb_extra(f);
        stage("memory streams"); test_memory_streams(f);
        stage("bsd more"); test_bsd_more(f);
        stage("b11"); test_b11(f);
        stage("itimers"); test_itimers(f);
        stage("b16"); test_b16(f);
        stage("b17"); test_b17(f);
        stage("b18"); test_b18(f);
        stage("b19"); test_b19(f);
        stage("b20"); test_b20(f);
        stage("b21"); test_b21(f);
        stage("b22"); test_b22(f);
        stage("b24"); test_b24(f);
        stage("b25"); test_b25(f);
        stage("b31"); test_b31(f);
        stage("b33"); test_b33(f);
        stage("b39"); test_b39(f);
        stage("temporary name hooks"); test_temporary_name_hooks(f);
        stage("system version file"); test_system_version_file(f);
        stage("fonts view"); test_fonts_view(f);
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "libSystem gaps tests passed\n";
    return 0;
}
