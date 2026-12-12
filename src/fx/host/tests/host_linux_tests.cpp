// fx host seams, linux backend: the inline accessors agree with the kernel's
// structures, and the address-space table agrees with /proc/self/maps.

#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

#include "fx/host/fault.hpp"
#include "fx/host/guard.hpp"
#include "fx/host/sync.hpp"
#include "fx/host/thread.hpp"
#include "fx/host/time.hpp"
#include "fx/host/unwind.hpp"
#include "fx/host/vm.hpp"
#include "fx/testing/test.hpp"

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace transmute::fx {

void remove_directory_for_tests(const std::wstring& path) {
    std::string narrow;
    for (const auto c : path) narrow += static_cast<char>(c);   // the test directory name is ASCII
    rmdir(narrow.c_str());
}

namespace {

FX_TEST(host_available_processors_follows_affinity) {
    cpu_set_t cpus{};
    FX_REQUIRE(sched_getaffinity(0, sizeof(cpus), &cpus) == 0);
    FX_CHECK_EQ(host::available_processors(), static_cast<unsigned>(CPU_COUNT(&cpus)));
}

// The permissions column of /proc/self/maps for the mapping holding `address`.
std::string maps_permissions(const void* address) {
    const auto at = reinterpret_cast<unsigned long long>(address);
    FILE* maps = std::fopen("/proc/self/maps", "r");
    char line[512];
    std::string found;
    while (maps && std::fgets(line, sizeof(line), maps)) {
        unsigned long long begin = 0, end = 0;
        char perms[8]{};
        if (std::sscanf(line, "%llx-%llx %7s", &begin, &end, perms) == 3 && at >= begin && at < end) {
            found = perms;
            break;
        }
    }
    if (maps) std::fclose(maps);
    return found;
}

FX_TEST(host_linux_inline_calls_match) {
    FX_CHECK_EQ(host::current_thread_id(), static_cast<std::uint32_t>(syscall(SYS_gettid)));
    FX_CHECK(host::thread_block() == nullptr);
    pthread_attr_t attributes;
    FX_CHECK(pthread_getattr_np(pthread_self(), &attributes) == 0);
    void* low = nullptr;
    std::size_t size = 0;
    pthread_attr_getstack(&attributes, &low, &size);
    pthread_attr_destroy(&attributes);
    FX_CHECK_EQ(host::thread_stack_base(), reinterpret_cast<std::uint64_t>(low) + size);
    int local = 0;
    FX_CHECK(reinterpret_cast<std::uint64_t>(&local) < host::thread_stack_base());
    FX_CHECK_EQ(host::tick_frequency(), 1000000000u);
    host::RwLock lock;
    lock.lock();
    FX_CHECK(!lock.try_lock_shared());
    lock.unlock();
    FX_CHECK(lock.try_lock_shared());
    lock.unlock_shared();
}

FX_TEST(host_linux_context_accessors) {
    ucontext_t context{};
    _libc_fpstate fpstate{};
    context.uc_mcontext.fpregs = &fpstate;
    context.uc_mcontext.gregs[REG_RAX] = 1;
    context.uc_mcontext.gregs[REG_RSP] = 2;
    context.uc_mcontext.gregs[REG_R10] = 3;
    context.uc_mcontext.gregs[REG_R15] = 4;
    context.uc_mcontext.gregs[REG_RIP] = 5;
    context.uc_mcontext.gregs[REG_EFL] = 0x246;
    context.uc_mcontext.gregs[REG_RSI] = 6;
    fpstate._xmm[7].element[0] = 0x05060708u;
    auto& c = *reinterpret_cast<host::CpuContext*>(&context);
    FX_CHECK_EQ(host::gpr(c, 0), 1u);
    FX_CHECK_EQ(host::gpr(c, 4), 2u);
    FX_CHECK_EQ(host::rsp(c), 2u);
    FX_CHECK_EQ(host::gpr(c, 6), 6u);
    FX_CHECK_EQ(host::gpr(c, 10), 3u);
    FX_CHECK_EQ(host::gpr(c, 15), 4u);
    FX_CHECK_EQ(host::rip(c), 5u);
    FX_CHECK_EQ(host::eflags(c), 0x246u);
    FX_CHECK_EQ(host::xmm(c, 7)[0], 0x08);
    host::rip(c) = 6;
    FX_CHECK_EQ(context.uc_mcontext.gregs[REG_RIP], 6);
}

FX_TEST(host_linux_protection_codes) {
    namespace vm = host::vm;
    void* page = vm::allocate(nullptr, 0x1000, vm::kExecuteRead);
    FX_CHECK(page != nullptr);
    FX_CHECK(maps_permissions(page).substr(0, 3) == "r-x");
    FX_CHECK(vm::protect(page, 0x1000, vm::kReadWrite));
    FX_CHECK(maps_permissions(page).substr(0, 3) == "rw-");
    vm::RegionInfo info;
    FX_CHECK(vm::query(page, info));
    FX_CHECK(info.committed());
    FX_CHECK_EQ(info.protect, vm::kReadWrite);
    FX_CHECK_EQ(info.allocation_base, reinterpret_cast<std::uint64_t>(page));
    FX_CHECK_EQ(reinterpret_cast<std::uint64_t>(page) & 0xffff, 0u);   // 64 KiB granules, as on Windows
    FX_CHECK(vm::release(page));
    FX_CHECK(maps_permissions(page).empty());
}

FX_TEST(host_linux_guard_page_fires_once) {
    namespace vm = host::vm;
    auto* page = static_cast<volatile std::uint8_t*>(vm::allocate(nullptr, 0x1000, vm::kReadWrite | vm::kGuard));
    FX_CHECK(page != nullptr);
    std::uint32_t code = 0;
    host::FaultRecord fault{};
    FX_CHECK(!host::call_guarded([&] { page[0] = 1; }, fault));
    code = fault.code;
    FX_CHECK_EQ(code, host::kFaultGuardPage);
    page[0] = 2;   // the guard is gone
    FX_CHECK_EQ(static_cast<int>(page[0]), 2);
    vm::release(const_cast<std::uint8_t*>(page));
}

FX_TEST(host_linux_placeholder_views) {
    namespace vm = host::vm;
    auto* base = static_cast<std::uint8_t*>(vm::reserve_placeholder(nullptr, 0x20000));
    FX_CHECK(base != nullptr);
    FX_CHECK(vm::split_placeholder(base, 0x10000));
    const auto section = vm::create_section(0x10000);
    FX_CHECK(section != nullptr);
    auto* first = static_cast<std::uint8_t*>(vm::map_view_into_placeholder(section, base, 0, 0x10000, vm::kReadWrite));
    auto* second =
        static_cast<std::uint8_t*>(vm::map_view_into_placeholder(section, base + 0x10000, 0, 0x10000, vm::kReadWrite));
    FX_CHECK(first == base && second == base + 0x10000);
    first[5] = 42;
    FX_CHECK_EQ(static_cast<int>(second[5]), 42);   // two views of one section alias
    vm::RegionInfo info;
    FX_CHECK(vm::query(second, info));
    FX_CHECK(info.type == vm::Type::mapped);
    FX_CHECK_EQ(info.allocation_base, reinterpret_cast<std::uint64_t>(second));
    FX_CHECK(vm::unmap_view_to_placeholder(second));
    FX_CHECK(vm::query(second, info));
    FX_CHECK(info.state == vm::State::reserved);
    FX_CHECK(maps_permissions(second).substr(0, 3) == "---");   // the address stays taken
    FX_CHECK(vm::unmap_view_to_placeholder(first));
    FX_CHECK(vm::coalesce_placeholders(base, 0x20000));
    vm::close_section(section);
}

// ---- DWARF .eh_frame unwinding through dynamically emitted Win64-style arena frames ----
struct UnwindTestOp {
    std::uint8_t offset;
    std::uint8_t op;
    std::uint8_t info;
    std::int32_t extra;
};

std::vector<std::uint8_t> build_test_win64_unwind(const std::vector<UnwindTestOp>& ops, std::size_t prolog_size,
                                                  bool generic) {
    std::vector<std::uint16_t> codes;
    for (auto it = ops.rbegin(); it != ops.rend(); ++it) {
        const std::uint16_t offset = generic ? 0 : it->offset;
        codes.push_back(static_cast<std::uint16_t>(offset | ((it->op | (it->info << 4)) << 8)));
        if (it->extra >= 0) codes.push_back(static_cast<std::uint16_t>(it->extra));
    }
    const auto count = codes.size();
    if (codes.size() % 2) codes.push_back(0);
    std::vector<std::uint8_t> bytes = {
        1,
        static_cast<std::uint8_t>(generic ? 0 : prolog_size),
        static_cast<std::uint8_t>(count),
        0,
    };
    for (auto code : codes) {
        bytes.push_back(static_cast<std::uint8_t>(code));
        bytes.push_back(static_cast<std::uint8_t>(code >> 8));
    }
    return bytes;
}

void emit_mov_imm64(std::vector<std::uint8_t>& out, std::uint8_t x64_reg, std::uint64_t value) {
    out.push_back(static_cast<std::uint8_t>(0x48u | (x64_reg >= 8 ? 1u : 0u)));
    out.push_back(static_cast<std::uint8_t>(0xb8u + (x64_reg & 7u)));
    for (unsigned i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>(value >> (8 * i)));
}

using TestEnterFn = void (__attribute__((ms_abi)) *)(const void* code);

struct UnwindTestState {
    TestEnterFn enter{};
    const void* throw_region{};
    std::uint64_t bt_begin{};
    std::uint64_t bt_end{};
    bool raii_destroyed{};
    bool bt_captured{};
    bool bt_next{};
    std::uint64_t regs[8]{}; // rbx, rbp, rdi, rsi, r12, r13, r14, r15
};
UnwindTestState g_unwind_state;

[[gnu::ms_abi, gnu::noinline]] void test_throwing_helper() {
    throw std::runtime_error("unwound through dynamic arena");
}

_Unwind_Reason_Code test_bt_callback(struct _Unwind_Context* ctx, void*) {
    if (g_unwind_state.bt_next) {
        // DWARF x86-64 reg numbers: rbx=3, rbp=6, rdi=5, rsi=4, r12..r15=12..15.
        constexpr int kDwarfOrder[8] = {3, 6, 5, 4, 12, 13, 14, 15};
        for (unsigned i = 0; i < 8; ++i) g_unwind_state.regs[i] = _Unwind_GetGR(ctx, kDwarfOrder[i]);
        g_unwind_state.bt_captured = true;
        return _URC_END_OF_STACK;
    }
    const auto ip = static_cast<std::uint64_t>(_Unwind_GetIP(ctx));
    if (ip >= g_unwind_state.bt_begin && ip < g_unwind_state.bt_end) g_unwind_state.bt_next = true;
    return _URC_NO_REASON;
}

[[gnu::ms_abi, gnu::noinline]] void test_bt_helper() {
    _Unwind_Backtrace(&test_bt_callback, nullptr);
}

[[gnu::noinline]] void test_bridge_entry_sysv() {
    struct Guard {
        ~Guard() { g_unwind_state.raii_destroyed = true; }
    } guard;
    g_unwind_state.enter(g_unwind_state.throw_region);
}

FX_TEST(host_linux_unwind_through_dynamic_code_arena) {
    namespace vm = host::vm;
    // Reserve a 16 MiB arena and commit only the first 64 KiB, mirroring arena.cpp.
    constexpr std::uint32_t kArenaBytes = 16u << 20;
    constexpr std::size_t kCommitBytes = 64u << 10;
    auto* arena = static_cast<std::uint8_t*>(vm::reserve(nullptr, kArenaBytes, vm::kExecuteReadWrite, true));
    FX_REQUIRE(arena != nullptr);
    FX_REQUIRE(vm::commit(arena, kCommitBytes, vm::kExecuteReadWrite));

    // 1. Emit an enter-shaped stub matching stubs.cpp's Win64 frame:
    //    push rbx, rbp, rdi, rsi, r12..r15; sub rsp, 232; save xmm6..xmm15; jmp rcx.
    constexpr std::uint8_t kPushNonvol = 0, kAllocLarge = 1, kSaveXmm128 = 8;
    constexpr std::uint8_t kSavedX64[8] = {3, 5, 7, 6, 12, 13, 14, 15};
    constexpr std::int32_t kFrameSize = 232;
    constexpr std::int32_t kXmmSave = 64;

    std::vector<std::uint8_t> enter_code;
    std::vector<UnwindTestOp> enter_ops;
    for (std::uint8_t reg : kSavedX64) {
        if (reg >= 8) enter_code.push_back(0x41);
        enter_code.push_back(static_cast<std::uint8_t>(0x50u + (reg & 7u)));
        enter_ops.push_back({static_cast<std::uint8_t>(enter_code.size()), kPushNonvol, reg, -1});
    }
    enter_code.insert(enter_code.end(), {0x48, 0x81, 0xec, static_cast<std::uint8_t>(kFrameSize), 0, 0, 0});
    enter_ops.push_back({static_cast<std::uint8_t>(enter_code.size()), kAllocLarge, 0, kFrameSize / 8});
    for (unsigned i = 0; i < 10; ++i) {
        const unsigned reg = 6 + i;
        const auto disp = static_cast<std::uint8_t>(kXmmSave + 16 * i);
        enter_code.push_back(0x66);
        if (reg >= 8) enter_code.push_back(0x44);
        enter_code.push_back(0x0f);
        enter_code.push_back(0x7f);
        if (disp < 128) {
            enter_code.push_back(static_cast<std::uint8_t>(0x44u | ((reg & 7u) << 3)));
            enter_code.push_back(0x24);
            enter_code.push_back(disp);
        } else {
            enter_code.push_back(static_cast<std::uint8_t>(0x84u | ((reg & 7u) << 3)));
            enter_code.push_back(0x24);
            enter_code.insert(enter_code.end(), {disp, 0, 0, 0});
        }
        enter_ops.push_back({static_cast<std::uint8_t>(enter_code.size()), kSaveXmm128,
                             static_cast<std::uint8_t>(reg), static_cast<std::int32_t>((kXmmSave + 16 * i) / 16)});
    }
    const std::size_t enter_prolog = enter_code.size();
    enter_code.insert(enter_code.end(), {0xff, 0xe1}); // jmp rcx

    constexpr std::uint32_t kEnterOff = 0x100;
    std::memcpy(arena + kEnterOff, enter_code.data(), enter_code.size());
    const auto enter_end = static_cast<std::uint32_t>(kEnterOff + enter_code.size());

    // 2. Emit a host_call_bridge-shaped SysV stub: sub rsp, 184; call test_bridge_entry_sysv; add rsp, 184; ret.
    constexpr std::uint8_t kBridgeFrame = 184;
    std::vector<std::uint8_t> bridge_code = {0x48, 0x81, 0xec, kBridgeFrame, 0, 0, 0};
    const std::size_t bridge_prolog = bridge_code.size();
    const std::vector<UnwindTestOp> bridge_ops = {
        {static_cast<std::uint8_t>(bridge_prolog), kAllocLarge, 0, kBridgeFrame / 8},
    };
    emit_mov_imm64(bridge_code, 0, reinterpret_cast<std::uint64_t>(&test_bridge_entry_sysv));
    bridge_code.insert(bridge_code.end(), {0xff, 0xd0}); // call rax
    bridge_code.insert(bridge_code.end(), {0x48, 0x81, 0xc4, kBridgeFrame, 0, 0, 0});
    bridge_code.push_back(0xc3);

    constexpr std::uint32_t kBridgeOff = 0x300;
    std::memcpy(arena + kBridgeOff, bridge_code.data(), bridge_code.size());
    const auto bridge_end = static_cast<std::uint32_t>(kBridgeOff + bridge_code.size());

    // 3. Emit two "translated" regions covered by generic_unwind:
    //    (a) throw_region: clobbers all 8 Win64 callee-saved GPRs + xmm6..xmm15, then calls test_throwing_helper.
    std::vector<std::uint8_t> throw_code;
    for (std::uint8_t reg : kSavedX64) emit_mov_imm64(throw_code, reg, 0xdeadbeef0000ULL | reg);
    for (unsigned reg = 6; reg < 16; ++reg) {
        // pcmpeqb xmm(reg), xmm(reg) -> all 1s
        throw_code.push_back(0x66);
        if (reg >= 8) throw_code.push_back(0x45);
        throw_code.insert(throw_code.end(), {0x0f, 0x74, static_cast<std::uint8_t>(0xc0u | ((reg & 7u) << 3) | (reg & 7u))});
    }
    emit_mov_imm64(throw_code, 0, reinterpret_cast<std::uint64_t>(&test_throwing_helper));
    throw_code.insert(throw_code.end(), {0xff, 0xd0, 0xcc});

    constexpr std::uint32_t kThrowOff = 0x2000;
    std::memcpy(arena + kThrowOff, throw_code.data(), throw_code.size());

    //    (b) bt_region: clobbers all 8 Win64 callee-saved GPRs, calls test_bt_helper, then runs enter's epilog.
    std::vector<std::uint8_t> bt_code;
    for (std::uint8_t reg : kSavedX64) emit_mov_imm64(bt_code, reg, 0xbadc0de0000ULL | reg);
    emit_mov_imm64(bt_code, 0, reinterpret_cast<std::uint64_t>(&test_bt_helper));
    bt_code.insert(bt_code.end(), {0xff, 0xd0}); // call rax
    bt_code.insert(bt_code.end(), {0x48, 0x81, 0xc4, static_cast<std::uint8_t>(kFrameSize), 0, 0, 0});
    for (int i = 7; i >= 0; --i) {
        if (kSavedX64[i] >= 8) bt_code.push_back(0x41);
        bt_code.push_back(static_cast<std::uint8_t>(0x58u + (kSavedX64[i] & 7u)));
    }
    bt_code.push_back(0xc3);

    constexpr std::uint32_t kBtOff = 0x3000;
    std::memcpy(arena + kBtOff, bt_code.data(), bt_code.size());

    // 4. Write Win64 UNWIND_INFO blocks into the arena and register DWARF .eh_frame via host::register_unwind_table.
    const auto enter_uw = build_test_win64_unwind(enter_ops, enter_prolog, false);
    const auto generic_uw = build_test_win64_unwind(enter_ops, enter_prolog, true);
    const auto bridge_uw = build_test_win64_unwind(bridge_ops, bridge_prolog, false);

    std::uint32_t uw_at = 0x4000;
    const std::uint32_t enter_uw_rva = uw_at;
    std::memcpy(arena + uw_at, enter_uw.data(), enter_uw.size());
    uw_at = (uw_at + static_cast<std::uint32_t>(enter_uw.size()) + 3u) & ~3u;
    const std::uint32_t generic_uw_rva = uw_at;
    std::memcpy(arena + uw_at, generic_uw.data(), generic_uw.size());
    uw_at = (uw_at + static_cast<std::uint32_t>(generic_uw.size()) + 3u) & ~3u;
    const std::uint32_t bridge_uw_rva = uw_at;
    std::memcpy(arena + uw_at, bridge_uw.data(), bridge_uw.size());

    const auto base = reinterpret_cast<std::uint64_t>(arena);
    const host::UnwindEntry precise[2] = {
        {kEnterOff, enter_end, enter_uw_rva},
        {kBridgeOff, bridge_end, bridge_uw_rva},
    };
    FX_REQUIRE(host::register_unwind_table(base, kArenaBytes, precise, 2, generic_uw_rva, nullptr));
    FX_CHECK(!host::register_unwind_table(base, kArenaBytes, precise, 2, generic_uw_rva, nullptr));

    g_unwind_state = {};
    g_unwind_state.enter = reinterpret_cast<TestEnterFn>(arena + kEnterOff);
    g_unwind_state.throw_region = arena + kThrowOff;
    g_unwind_state.bt_begin = base + kBtOff;
    g_unwind_state.bt_end = base + kBtOff + bt_code.size();

    // 5. Verify _Unwind_Backtrace recovers all 8 Win64 callee-saved GPRs through the generic arena FDE.
    auto* bt_target = arena + kBtOff;
    auto* enter_target = arena + kEnterOff;
    asm volatile(
        "pushq %%rbx\n\t"
        "pushq %%rbp\n\t"
        "pushq %%r12\n\t"
        "pushq %%r13\n\t"
        "pushq %%r14\n\t"
        "pushq %%r15\n\t"
        "subq $32, %%rsp\n\t"
        "movabsq $0x1111000000000003, %%rbx\n\t"
        "movabsq $0x1111000000000005, %%rbp\n\t"
        "movabsq $0x1111000000000007, %%rdi\n\t"
        "movabsq $0x1111000000000006, %%rsi\n\t"
        "movabsq $0x111100000000000c, %%r12\n\t"
        "movabsq $0x111100000000000d, %%r13\n\t"
        "movabsq $0x111100000000000e, %%r14\n\t"
        "movabsq $0x111100000000000f, %%r15\n\t"
        "call *%%rax\n\t"
        "addq $32, %%rsp\n\t"
        "popq %%r15\n\t"
        "popq %%r14\n\t"
        "popq %%r13\n\t"
        "popq %%r12\n\t"
        "popq %%rbp\n\t"
        "popq %%rbx\n\t"
        : "+c"(bt_target), "+a"(enter_target)
        :
        : "rdx", "rsi", "rdi", "r8", "r9", "r10", "r11", "cc", "memory");
    FX_REQUIRE(g_unwind_state.bt_captured);
    for (unsigned i = 0; i < 8; ++i) {
        FX_CHECK_EQ(g_unwind_state.regs[i], 0x1111000000000000ULL | kSavedX64[i]);
    }

    // 6. Verify real C++ throw/catch unwinds across translated code (generic FDE), runs RAII
    //    destructors in the intermediate C++ frame, unwinds across host_call_bridge (precise FDE),
    //    and restores all callee-saved registers to the catching caller.
    std::uint64_t s1 = 0x1111222233334444ULL;
    std::uint64_t s2 = 0x5555666677778888ULL;
    std::uint64_t s3 = 0x9999aaaabbbbccccULL;
    std::uint64_t s4 = 0xddddeeeeffff0001ULL;
    std::uint64_t s5 = 0x123456789abcdef0ULL;
    asm volatile("" : "+r"(s1), "+r"(s2), "+r"(s3), "+r"(s4), "+r"(s5));

    bool caught = false;
    try {
        reinterpret_cast<void (*)()>(arena + kBridgeOff)();
    } catch (const std::runtime_error& e) {
        caught = std::strcmp(e.what(), "unwound through dynamic arena") == 0;
    }
    FX_CHECK(caught);
    FX_CHECK(g_unwind_state.raii_destroyed);
    FX_CHECK_EQ(s1, 0x1111222233334444ULL);
    FX_CHECK_EQ(s2, 0x5555666677778888ULL);
    FX_CHECK_EQ(s3, 0x9999aaaabbbbccccULL);
    FX_CHECK_EQ(s4, 0xddddeeeeffff0001ULL);
    FX_CHECK_EQ(s5, 0x123456789abcdef0ULL);

    FX_CHECK(host::unregister_unwind_table(base));
    FX_CHECK(!host::unregister_unwind_table(base));
    FX_CHECK(vm::release(arena));
}

} // namespace
} // namespace transmute::fx
