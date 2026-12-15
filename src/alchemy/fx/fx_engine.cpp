#include "alchemy/fx/fx_engine.hpp"

#include "fx/cache/cache.hpp"
#include "fx/host/env.hpp"
#include "fx/host/fault.hpp"
#include "fx/host/guard.hpp"
#include "fx/host/process.hpp"
#include "fx/host/text.hpp"
#include "fx/host/thread.hpp"
#include "fx/host/time.hpp"
#include "fx/host/vm.hpp"
#include "fx/runtime/runtime.hpp"
#include "fx/translator/translator.hpp"
#include "transmute/fx/context.hpp"
#include "transmute/fx/process.hpp"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <shared_mutex>
#include <sstream>
#include <stdexcept>
#include <thread>
#if defined(_M_X64) || defined(__x86_64__)
#include <emmintrin.h>
#endif
#include <unordered_map>
#include <utility>
#include <vector>

// Alchemy's engine-neutral termination type, parsed exactly as the other
// alchemy-fx sources see it (ReferenceEngine names FxEngine there).
#include "alchemy/fx/alchemy_fx_prelude.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/released_ranges.hpp"
#undef ReferenceEngine

namespace transmute {
namespace {

namespace fx = transmute::fx;

// Matches the reference engine's synthetic call layout so guest-visible
// function pointers keep the same values in both builds.
constexpr std::uint64_t kGuestCallBase = 0x0000710000000000ULL;
constexpr std::uint64_t kGuestCallStride = 16;
constexpr std::uint64_t kMaximumGuestCalls = 65'536;
constexpr std::uint64_t kGuestCallEnd = kGuestCallBase + kGuestCallStride * kMaximumGuestCalls;
constexpr std::uint32_t kGuestCallImmediate = 0x7a1c;
constexpr std::uint64_t kPage = 0x1000;
constexpr std::uint64_t kGranule = 0x10000;
constexpr std::uint64_t kLowLimit = 0x100000000ULL;   // __PAGEZERO is bookkeeping only
constexpr std::uint64_t kDefaultStack = 1024ULL * 1024;
// Demand commit: a Darwin page (16 KiB) is committed on its first touch.
constexpr std::uint64_t kDarwinPage = 0x4000;
// Darwin reservations made accessible in one call of at least this size
// (V8's 256 MiB code range made RWX in one mprotect) commit on first touch;
// smaller ones commit up front, as before (no faults on their first use).
constexpr std::uint64_t kLazyCommitMinimum = 8ULL << 20;

std::uint64_t align_down(std::uint64_t value, std::uint64_t alignment) { return value & ~(alignment - 1); }
std::uint64_t align_up(std::uint64_t value, std::uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

namespace vm = fx::host::vm;

// The main executable's load range, held from the start of the process.
// Host allocations made while Alchemy starts (thread stacks, heap segments)
// are placed bottom-up from a per-process random base. Once the engine's
// placeholder below is released, they could take the range the executable
// is about to load at, and mapping it then fails ("requested segment address
// is unavailable"): the intermittent rebased runs of alchemy_process_tree_fx
// under load. FxEngine::hold_load_range reserves the range first thing in
// main; the first guest placement inside it releases the hold, and the
// placement takes the range.
namespace load_range {
constexpr std::uint64_t kSize = 0x100000000ULL;   // 4 GiB past the load base
// The free parts of the range when main started (something may already sit
// in it then), each its own reservation.
constexpr std::size_t kMaxPieces = 64;
void* pieces[kMaxPieces]{};
std::uint64_t piece_sizes[kMaxPieces]{};
std::size_t piece_count{};
std::atomic<bool> held{false};
std::uint64_t begin{}, end{};   // written once, before the hold is published

void release_if_overlaps(std::uint64_t base, std::uint64_t size) noexcept {
    if (!held.load(std::memory_order_acquire) || size == 0) return;
    if (base >= end || base + size <= begin) return;
    if (!held.exchange(false, std::memory_order_acq_rel)) return;
    for (std::size_t index = 0; index < piece_count; ++index) vm::release(pieces[index]);
}
} // namespace load_range

[[noreturn]] void memory_fault(const char* operation, std::uint64_t address) {
    std::ostringstream message;
    message << "guest memory " << operation << " fault at 0x" << std::hex << address;
    // A stale pointer into a mapping Alchemy released: whose it was (released_ranges.hpp).
    if (const auto released = alchemy::released_ranges::find(address)) {
        const auto& [entry, later] = *released;
        message << " (in a released 0x" << entry.size << "-byte mapping at 0x" << entry.address << ", freed by the call at pc 0x"
                << entry.pc;
        if (const auto name = alchemy::perf::address_name(entry.pc); !name.empty()) message << " (" << name << ')';
        message << " from lr 0x" << entry.lr << std::dec << ", " << later << " releases ago)";
    }
    throw std::runtime_error(message.str());
}

// Guest memory accesses that may fault (fx/host/guard.hpp: access
// violations, in-page errors and guard pages fail; guarded_length is the
// number of characters before the first zero, up to `maximum`, or -1).
using fx::host::guarded_compare;
using fx::host::guarded_fill;
using fx::host::guarded_length;
using fx::host::guarded_move;

void* host(std::uint64_t address) { return reinterpret_cast<void*>(address); }

// Private growable heap for guest malloc (low-fragmentation front end).
vm::Heap guest_heap() {
    static const vm::Heap heap = vm::create_heap();
    return heap;
}

// Commits, protection changes and decommits (VirtualAlloc(MEM_COMMIT),
// VirtualProtect, VirtualFree(MEM_DECOMMIT) on win32) must stay inside one
// reservation; guest ranges can span several of ours.
template <typename Function>
bool for_each_allocation_piece(std::uint64_t begin, std::uint64_t end, Function&& function) {
    auto address = begin;
    while (address < end) {
        vm::RegionInfo info;
        if (!vm::query(host(address), info)) return false;
        const auto piece_end = std::min(end, info.base + info.size);
        if (!function(address, piece_end - address)) return false;
        address = piece_end;
    }
    return true;
}

bool commit(std::uint64_t begin, std::uint64_t end) {
    return for_each_allocation_piece(begin, end, [](std::uint64_t address, std::uint64_t size) {
        // Shared memory (map_shared_memory, fx views) is committed already.
        vm::RegionInfo info;
        if (vm::query(host(address), info) && info.type == vm::Type::mapped && info.committed()) return true;
        return vm::commit(host(address), static_cast<std::size_t>(size), vm::kReadWrite) != nullptr;
    });
}

bool protect(std::uint64_t begin, std::uint64_t end, vm::Protection protection) {
    return for_each_allocation_piece(begin, end, [protection](std::uint64_t address, std::uint64_t size) {
        // Reserved pages of a reservation are inaccessible already (PROT_NONE
        // over a partly committed range); a later commit sets their protection.
        vm::RegionInfo info;
        if (protection == vm::kNoAccess && vm::query(host(address), info) && info.state == vm::State::reserved)
            return true;
        return vm::protect(host(address), static_cast<std::size_t>(size), protection);
    });
}

void decommit(std::uint64_t begin, std::uint64_t end) {
    for_each_allocation_piece(begin, end, [](std::uint64_t address, std::uint64_t size) {
        vm::decommit(host(address), static_cast<std::size_t>(size));
        return true;
    });
}

// Committed pieces of [begin, end) (vm::query runs). Reserved
// address space is skipped, so huge sparse reservations cost one query per run.
template <typename Function>
void for_each_committed_piece(std::uint64_t begin, std::uint64_t end, Function function) {
    auto address = begin;
    while (address < end) {
        vm::RegionInfo info;
        if (!vm::query(host(address), info)) return;
        const auto piece_end = std::min(end, info.base + info.size);
        if (info.committed()) function(address, piece_end - address);
        address = piece_end;
    }
}

// Drops translations (and fx's write protection of translated pages) in the
// committed parts of [begin, end); uncommitted pages hold no translated code.
void invalidate_committed(std::uint64_t begin, std::uint64_t end) {
    for_each_committed_piece(begin, end, [](std::uint64_t address, std::uint64_t size) {
        fx::invalidate_guest_code(address, size);
    });
}

// Ranges of guest-code registration dropped with the memory under them, as
// a whole: accessible pages may be uncommitted (committed on first touch)
// and still registered. fx's invalidation of a huge range visits only the
// pages that hold translations.
void unregister_code(std::uint64_t begin, std::uint64_t end) { fx::unregister_guest_code_memory(begin, end - begin); }

// Disjoint runs [begin, end) of 64 KiB granule indices (a terabyte
// reservation is one run, not sixteen million set entries).
struct GranuleSet {
    std::map<std::uint64_t, std::uint64_t> runs;   // begin -> end
    [[nodiscard]] bool contains(std::uint64_t granule) const {
        auto it = runs.upper_bound(granule);
        if (it == runs.begin()) return false;
        --it;
        return granule < it->second;
    }
    // End of the run that contains `granule`.
    [[nodiscard]] std::uint64_t run_end(std::uint64_t granule) const {
        auto it = runs.upper_bound(granule);
        --it;
        return it->second;
    }
    // First granule >= `granule` in the set, at most `limit` (for a granule outside the set).
    [[nodiscard]] std::uint64_t next(std::uint64_t granule, std::uint64_t limit) const {
        const auto it = runs.upper_bound(granule);
        return it == runs.end() ? limit : std::min(limit, it->first);
    }
    void insert(std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) return;
        auto it = runs.upper_bound(begin);
        if (it != runs.begin() && std::prev(it)->second >= begin) {
            --it;
            begin = it->first;
            end = std::max(end, it->second);
            it = runs.erase(it);
        }
        while (it != runs.end() && it->first <= end) {
            end = std::max(end, it->second);
            it = runs.erase(it);
        }
        runs.emplace(begin, end);
    }
    void erase(std::uint64_t begin, std::uint64_t end) {
        if (begin >= end) return;
        auto it = runs.upper_bound(begin);
        if (it != runs.begin()) --it;
        while (it != runs.end() && it->first < end) {
            const auto run_begin = it->first, run_end = it->second;
            if (run_end <= begin) { ++it; continue; }
            it = runs.erase(it);
            if (run_begin < begin) runs.emplace(run_begin, begin);
            if (run_end > end) {
                runs.emplace(end, run_end);
                break;
            }
        }
    }
};

struct Region {
    std::uint64_t base{};
    std::uint64_t size{};
    bool readable{true}, writable{true}, executable{false};
    bool mapped{true};       // false: reservation without backing (__PAGEZERO)
    bool stack{false};       // fx-owned guest stack, registered for queries only
    bool lazy{false};        // reservation whose pages commit through protect_range
    bool shared{false};      // fx shared guest memory (map_shared_memory / alias_memory)
    bool copy_on_write{false};   // with shared: a copy-on-write file view (map_file_copy), never aliased
};

vm::Protection protection(bool readable, bool writable) {
    if (writable) return vm::kReadWrite;
    if (readable) return vm::kReadOnly;
    return vm::kNoAccess;
}

struct GuestExit {
    std::uint32_t code;
};

template <typename Function>
struct ScopeExit {
    Function function;
    ~ScopeExit() { function(); }
};
template <typename Function>
ScopeExit(Function) -> ScopeExit<Function>;

thread_local FxEngine* t_current = nullptr;
// An exception from a synthetic call entered as a native host callback: it is
// rethrown from the dispatcher (the rethrow slot's SVC), never unwound
// through translated frames.
thread_local std::exception_ptr t_callback_error;
thread_local std::uint64_t t_callback_pc = 0;
std::uint64_t g_rethrow_call = 0;
// ALCHEMY_FX_SVC_CALLS=1 keeps every synthetic call on the SVC exit path
// (diagnostic / A-B measurement); by default each becomes a native host
// callback at its first call (install_native_entry).
bool native_synthetic_calls() {
    static const bool enabled = [] {
        char value[8]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_SVC_CALLS", value, sizeof(value));
        return !(length == 1 && value[0] == '1');
    }();
    return enabled;
}

struct ActiveEngine {
    FxEngine* previous;
    explicit ActiveEngine(FxEngine* engine) : previous(t_current) { t_current = engine; }
    ~ActiveEngine() { t_current = previous; }
};

// `vectors` false: integer-only synthetic calls (set_guest_call_integer_only)
// neither read nor write the SIMD/FP registers, so they are not copied.
void load_state(CpuState& state, const fx::GuestContext& ctx, bool vectors = true) {
    std::memcpy(state.x.data(), ctx.x, sizeof(std::uint64_t) * 31);
    state.sp = ctx.x[31];
    if (vectors)
        for (unsigned i = 0; i < 32; ++i) state.v[i] = {ctx.v[i][0], ctx.v[i][1]};
    state.nzcv = static_cast<std::uint32_t>(fx::nzcv_value(ctx));   // also a region exit's raw form
    state.fpcr = ctx.fpcr;
    state.fpsr = ctx.fpsr;
}

void store_state(const CpuState& state, fx::GuestContext& ctx, bool vectors = true) {
    std::memcpy(ctx.x, state.x.data(), sizeof(std::uint64_t) * 31);
    ctx.x[31] = state.sp;
    if (vectors)
        for (unsigned i = 0; i < 32; ++i) {
            ctx.v[i][0] = state.v[i][0];
            ctx.v[i][1] = state.v[i][1];
        }
    ctx.nzcv = state.nzcv;
    ctx.fpcr = state.fpcr;
    ctx.fpsr = state.fpsr;
}

void svc_hook(fx::GuestContext& ctx, std::uint32_t immediate) {
    auto* engine = t_current;
    if (!engine) {
        std::fprintf(stderr, "alchemy-fx: SVC #0x%x on a thread without an engine (pc 0x%llx)\n", immediate,
                     static_cast<unsigned long long>(ctx.pc - 4));
        std::abort();
    }
    engine->handle_svc(&ctx, immediate);
}

// ---- guest faults -------------------------------------------------------------
// fx dispatches guest faults to PE SEH (vectored handlers, .pdata frame
// handlers, the unhandled-exception filter). Mach-O code has none of these, so
// Alchemy installs the process unhandled-exception filter: a synthetic call
// that maps the NT status to the Darwin signal, then resumes the faulting
// thread at a second synthetic call on that thread's own dispatcher (never
// inside SEH dispatch frames). There a guest handler for the signal runs
// (alchemy::fault_signal_delivery), else GuestSignalTermination applies the
// default action. Unknown codes continue the search to fx's own report.
struct PendingFault {
    int signal{};
    std::string reason;
    std::uint64_t pc{};
    alchemy::FaultSignal info{};
};
thread_local std::optional<PendingFault> t_fault;


const char* access_name(std::uint64_t kind) { return kind == 1 ? "write" : kind == 8 ? "execute" : "read"; }

// Code rewritten under translations (JIT guests): SMC faults and explicit
// flushes. `when` (" (pid N, T s)") marks the periodic lines.
void print_invalidation_statistics(const fx::RuntimeStats& stats, const char* when) {
    std::fprintf(stderr,
                 "alchemy-fx invalidation%s: smc faults %llu (%.3f s in the fault path), icache flushes %llu "
                 "(%llu KiB, %llu dropped code), invalidations that interrupted threads %llu, pages kept protected %llu, "
                 "translations of registered code %llu, re-translations %llu (reused unchanged %llu), code ranges %llu "
                 "(published %llu); translations %llu (jit %.3f s, install %.3f s); jit write windows: deferred "
                 "faults %llu, pages checked %llu, regions kept %llu, killed %llu; code copies: translations %llu, "
                 "from the source's cache %llu\n",
                 when ? when : "", static_cast<unsigned long long>(stats.smc_write_faults), stats.smc_fault_seconds,
                 static_cast<unsigned long long>(stats.code_flushes),
                 static_cast<unsigned long long>(stats.code_flush_bytes / 1024),
                 static_cast<unsigned long long>(stats.code_flush_hits),
                 static_cast<unsigned long long>(stats.invalidation_interrupts),
                 static_cast<unsigned long long>(stats.invalidation_pages_kept),
                 static_cast<unsigned long long>(stats.registered_code_translations),
                 static_cast<unsigned long long>(stats.retranslations),
                 static_cast<unsigned long long>(stats.jit_reuses),
                 static_cast<unsigned long long>(stats.code_ranges),
                 static_cast<unsigned long long>(stats.code_range_publishes),
                 static_cast<unsigned long long>(stats.translations), stats.jit_seconds, stats.install_seconds,
                 static_cast<unsigned long long>(stats.jit_window_deferred),
                 static_cast<unsigned long long>(stats.jit_window_pages_checked),
                 static_cast<unsigned long long>(stats.jit_window_regions_kept),
                 static_cast<unsigned long long>(stats.jit_window_regions_killed),
                 static_cast<unsigned long long>(stats.copy_translations),
                 static_cast<unsigned long long>(stats.copy_cache_hits));
    // The code arena's reclaim (fx runtime, "arena reclaim").
    std::fprintf(stderr,
                 "alchemy-fx arena%s: used %llu KiB in %llu chunks (%llu free), committed %llu KiB, region metadata "
                 "%llu KiB; reclaim passes %llu (%.3f s, threads stopped %.3f s), reclaimed %llu KiB, pinned %llu, "
                 "evicted regions %llu, retired lower tiers %llu, failed scans %llu\n",
                 when ? when : "", static_cast<unsigned long long>(stats.arena_used / 1024),
                 static_cast<unsigned long long>(stats.arena_chunks_used),
                 static_cast<unsigned long long>(stats.arena_chunks_free),
                 static_cast<unsigned long long>(stats.arena_committed / 1024),
                 static_cast<unsigned long long>(stats.arena_metadata / 1024),
                 static_cast<unsigned long long>(stats.reclaim_passes), stats.reclaim_seconds, stats.reclaim_scan_seconds,
                 static_cast<unsigned long long>(stats.reclaimed_bytes / 1024),
                 static_cast<unsigned long long>(stats.reclaim_pinned),
                 static_cast<unsigned long long>(stats.evicted_regions),
                 static_cast<unsigned long long>(stats.retired_regions),
                 static_cast<unsigned long long>(stats.reclaim_scan_failures));
}

std::shared_ptr<FxEngine::Shared> make_shared_space();
void print_memory_statistics(const FxEngine::Shared& shared, const char* when);

// The persistent translation cache (Mach-O images are keyed by LC_UUID,
// register_image). `when` (" (pid N, T s)") marks the periodic lines.
void print_cache_statistics(const char* when) {
    const auto cache = fx::cache_stats();
    std::fprintf(stderr,
                 "alchemy-fx cache%s: modules %llu (with cache %llu, rejected files %llu), lookups %llu, hits %llu "
                 "(cold %llu), stores %llu (ignored %llu, unrelocatable %llu), rejected records %llu, guest mismatches %llu, "
                 "pinned mismatches %llu, journal %llu KiB, merges %llu\n",
                 when ? when : "",
                 static_cast<unsigned long long>(cache.modules_loaded), static_cast<unsigned long long>(cache.modules_with_cache),
                 static_cast<unsigned long long>(cache.files_rejected), static_cast<unsigned long long>(cache.lookups),
                 static_cast<unsigned long long>(cache.hits), static_cast<unsigned long long>(cache.cold_hits),
                 static_cast<unsigned long long>(cache.stores), static_cast<unsigned long long>(cache.stores_ignored),
                 static_cast<unsigned long long>(cache.stores_unrelocatable),
                 static_cast<unsigned long long>(cache.records_rejected), static_cast<unsigned long long>(cache.guest_mismatches),
                 static_cast<unsigned long long>(cache.pinned_mismatches),
                 static_cast<unsigned long long>(cache.journal_bytes / 1024), static_cast<unsigned long long>(cache.merges));
}

// ALCHEMY_FX_STATS_PERIOD=<seconds>: the invalidation, memory and cache lines every period on
// stderr. Processes that are terminated (Chrome's renderers at browser exit)
// never print their statistics at exit.
void start_periodic_statistics() {
    static std::once_flag once;
    std::call_once(once, [] {
        char value[16]{};
        if (fx::host::get_env("ALCHEMY_FX_STATS_PERIOD", value, sizeof(value)) == 0) return;
        const auto seconds = static_cast<unsigned>(std::strtoul(value, nullptr, 10));
        if (seconds == 0 || seconds > 3600) return;
        std::thread([seconds] {
            for (;;) {
                fx::host::sleep_ms(seconds * 1000);
                char when[64];
                std::snprintf(when, sizeof(when), " (pid %u, %.0f s)", fx::host::process_id(),
                              fx::host::process_age_ms() / 1000.0);
                print_invalidation_statistics(fx::runtime_stats(), when);
                print_memory_statistics(*make_shared_space(), when);
                print_cache_statistics(when);
            }
        }).detach();
    });
}

// ALCHEMY_FX_STATS=1: fx runtime counters at the end of a process (stderr).
void print_runtime_statistics() {
    alchemy::perf::report_exit();
    char value[8]{};
    if ((fx::host::get_env("ALCHEMY_FX_STATS", value, sizeof(value)) == 0 || value[0] == '0') &&
        !alchemy::perf::enabled())
        return;
    print_cache_statistics(nullptr);
    const auto stats = fx::runtime_stats();
    static constexpr const char* reasons[] = {"none", "link", "lookup_miss", "interpret", "svc", "brk",
                                              "return_to_host", "interrupt", "raise", "redispatch", "tier_up",
                                              "tier_up_loop", "table_shadow"};
    std::fprintf(stderr,
                 "alchemy-fx stats: translations %llu (%llu guest instructions), translate %.3f s "
                 "(jit %.3f s, install %.3f s), interpreted %llu, threads %llu, arena %llu KiB (dead %llu KiB), "
                 "regions %llu, links %llu (BLR inline caches %llu), invalidated %llu, smc faults %llu, "
                 "guest exceptions %llu\n  exits:",
                 static_cast<unsigned long long>(stats.translations),
                 static_cast<unsigned long long>(stats.jit_guest_instructions), stats.translate_seconds,
                 stats.jit_seconds, stats.install_seconds, static_cast<unsigned long long>(stats.interpreted),
                 static_cast<unsigned long long>(stats.threads_created),
                 static_cast<unsigned long long>(stats.arena_used / 1024),
                 static_cast<unsigned long long>(stats.arena_dead / 1024),
                 static_cast<unsigned long long>(stats.regions), static_cast<unsigned long long>(stats.links),
                 static_cast<unsigned long long>(stats.inline_cache_fills),
                 static_cast<unsigned long long>(stats.invalidated_regions),
                 static_cast<unsigned long long>(stats.smc_write_faults),
                 static_cast<unsigned long long>(stats.guest_exceptions));
    for (unsigned i = 1; i < std::size(reasons); ++i)
        if (stats.exits[i]) std::fprintf(stderr, " %s %llu", reasons[i], static_cast<unsigned long long>(stats.exits[i]));
    std::fprintf(stderr, "\n");
    print_invalidation_statistics(stats, nullptr);
    // Background translation of Mach-O images (fx::aot_external_module).
    const auto aot = fx::cache_external_aot_stats();
    if (aot.regions || aot.hits)
        std::fprintf(stderr,
                     "alchemy-fx aot: regions %llu (%llu guest instructions, %.3f s worker time, %llu flow jobs, "
                     "%llu static, %llu recorded of %llu), lookups %llu (%.3f s), hits %llu, waits %llu (%.3f s), discarded %llu, "
                     "cold files %llu\n",
                     static_cast<unsigned long long>(aot.regions), static_cast<unsigned long long>(aot.guest_instructions),
                     aot.translate_seconds, static_cast<unsigned long long>(aot.flow_jobs),
                     static_cast<unsigned long long>(aot.static_regions), static_cast<unsigned long long>(aot.recorded_jobs),
                     static_cast<unsigned long long>(aot.recorded_starts), static_cast<unsigned long long>(aot.lookups),
                     aot.lookup_seconds, static_cast<unsigned long long>(aot.hits),
                     static_cast<unsigned long long>(aot.waits), aot.wait_seconds,
                     static_cast<unsigned long long>(aot.discarded), static_cast<unsigned long long>(aot.cold_files));
}

std::optional<std::uint32_t> guarded_word(std::uint64_t address) {
    std::uint32_t word = 0;
    if ((address & 3) || !guarded_move(&word, host(address), 4)) return std::nullopt;
    return word;
}

} // namespace

struct FxEngine::Stack {
    fx::GuestStack stack{};
    fx::GuestStack previous{};
    fx::GuestContext* outer_context{};
    bool switched{};
    enum class ForkState { none, prepared, armed, resumed } fork_state{ForkState::none};
    void attach(FxEngine& owner, fx::GuestStack allocated);
};

struct FxEngine::Shared {
    mutable std::shared_mutex memory_lock;
    std::map<std::uint64_t, Region> regions;     // by base
    std::map<std::uint64_t, std::uint64_t> unloadable_images;   // [begin, end), memory_lock
    // Losing even a non-header segment invalidates the loader's ownership
    // of the range. A later mapping at that address need not be its own.
    void forget_unloadable_images(std::uint64_t begin, std::uint64_t end) {
        if (unloadable_images.empty()) return;
        auto it = unloadable_images.lower_bound(begin);
        if (it != unloadable_images.begin()) --it;
        while (it != unloadable_images.end() && it->first < end) {
            if (it->second > begin) it = unloadable_images.erase(it);
            else ++it;
        }
    }
    // Reservations of the guest malloc heap (base -> size) that served a
    // block. Heap blocks are guest memory too (query_region reports them).
    mutable std::shared_mutex heap_lock;
    std::map<std::uint64_t, std::uint64_t> heap_segments;
    [[nodiscard]] const std::pair<const std::uint64_t, std::uint64_t>* heap_segment(std::uint64_t address) const {
        auto it = heap_segments.upper_bound(address);
        if (it == heap_segments.begin()) return nullptr;
        --it;
        return address - it->first < it->second ? &*it : nullptr;
    }
    // Our host reservations by base. A releasable one (made for a
    // Darwin mmap reservation) is freed once no guest region is left in it.
    // A guest-space one (fx placeholders, made private where provided) is made
    // of several host allocations: test addresses with ours(), not by their
    // allocation base.
    struct Allocation { std::uint64_t extent{}; bool releasable{}; bool guest_space{}; };
    std::map<std::uint64_t, Allocation> allocations;
    GranuleSet granules;                         // reserved 64 KiB granules (index runs)
    [[nodiscard]] bool ours(std::uint64_t address) const { return granules.contains(address / kGranule); }
    // [begin, end) lies inside one guest-space reservation.
    [[nodiscard]] bool in_guest_space(std::uint64_t begin, std::uint64_t end) const {
        auto it = allocations.upper_bound(begin);
        if (it == allocations.begin()) return false;
        --it;
        return it->second.guest_space && end <= it->first + it->second.extent;
    }
    // Makes the guest-space parts of [begin, end) private reserved memory
    // (commit and protect need it); false when the host refuses.
    bool make_private(std::uint64_t begin, std::uint64_t end) {
        auto it = allocations.upper_bound(begin);
        if (it != allocations.begin()) --it;
        for (; it != allocations.end() && it->first < end; ++it) {
            if (!it->second.guest_space || it->first + it->second.extent <= begin) continue;
            if (!fx::provide_guest_space(std::max(begin, it->first), std::min(end, it->first + it->second.extent)))
                return false;
        }
        return true;
    }

    // ---- demand commit --------------------------------------------------------
    // Ranges of Darwin reservations the guest made accessible without their
    // pages being committed: `protection` is the host protection a page there
    // gets when the guest first touches it (demand_commit_hook, from fx's fault
    // handler). Committed pages inside a range have that protection already;
    // their host state is authoritative. Changed with memory_lock held
    // exclusively and commit_lock held; read under memory_lock or commit_lock.
    struct Pending { std::uint64_t end{}; vm::Protection protection{}; };
    std::map<std::uint64_t, Pending> pending;    // begin -> range, disjoint
    // Serializes demand commits with changes of `pending`. Never held while
    // touching guest memory or calling into fx (the fault handler takes it).
    mutable std::shared_mutex commit_lock;
    std::atomic<bool> any_pending{false};
    // Some hosts do not timestamp stores to mapped files. Only file views
    // explicitly opting in participate. A logically writable page starts
    // read-only and its first write makes it writable until the next sync.
    // All storage is provisioned at map time. Faults use commit_lock alone,
    // never the guest memory lock, file I/O, callbacks or allocation.
    static constexpr std::uint8_t write_allowed = 1, written = 2;
    struct FilePages {
        std::uint64_t base{};
        std::vector<std::uint8_t> flags;
        std::uint8_t& at(std::uint64_t address) { return flags[(address - base) / kPage]; }
    };
    struct FileRange { std::uint64_t end; std::shared_ptr<FilePages> pages; };
    using FileWatches = std::map<std::uint64_t, FileRange>;
    FileWatches file_watches;   // splits share a bitmap, never a removed address
    std::atomic<bool> any_file_watches{};

    static FileWatches::node_type prepare_watch(std::uint64_t size, bool writable) {
        if (!size) return {};
        auto pages = std::make_shared<FilePages>();
        pages->flags.resize(align_up(size, kPage) / kPage, writable ? write_allowed : std::uint8_t{0});
        FileWatches prepared;
        prepared.emplace(0, FileRange{align_up(size, kPage), std::move(pages)});
        return prepared.extract(prepared.begin());
    }

    // memory_lock is held across each map change. Remove the fault record
    // before a guest address can become unrelated memory. Splitting never
    // copies the bitmap and the removed node can be put back on rollback.
    FileWatches::node_type detach_watch(std::uint64_t begin, std::uint64_t end) {
        auto it = file_watches.upper_bound(begin);
        if (it == file_watches.begin() || std::prev(it)->second.end <= begin) return {};
        --it;
        std::unique_lock guard(commit_lock);
        if (it->first < begin) {
            const auto part = file_watches.emplace(begin, it->second).first;
            it->second.end = begin;
            it = part;
        }
        if (it->second.end > end) {
            file_watches.emplace(end, it->second);
            it->second.end = end;
        }
        auto removed = file_watches.extract(it);
        any_file_watches.store(!file_watches.empty(), std::memory_order_release);
        return removed;
    }

    void attach_watch(FileWatches::node_type node, std::uint64_t base = 0) {
        if (!node) return;
        if (base) {
            node.key() = node.mapped().pages->base = base;
            node.mapped().end += base;
        }
        std::unique_lock guard(commit_lock);
        auto it = file_watches.insert(std::move(node)).position;
        if (!base) {
            // Undo splits if a partial unmap was rejected.
            const auto next = std::next(it);
            if (next != file_watches.end() && it->second.end == next->first && it->second.pages == next->second.pages) {
                it->second.end = next->second.end;
                file_watches.erase(next);
            }
            if (it != file_watches.begin()) {
                const auto before = std::prev(it);
                if (before->second.end == it->first && before->second.pages == it->second.pages) {
                    before->second.end = it->second.end;
                    file_watches.erase(it);
                }
            }
        }
        any_file_watches.store(true, std::memory_order_release);
    }

    std::uint8_t* file_page(std::uint64_t address) const {
        auto it = file_watches.upper_bound(address);
        if (it == file_watches.begin() || (--it)->second.end <= address) return nullptr;
        return &it->second.pages->at(address);
    }

    // The guest's protection is independent of the temporary first-write
    // trap. In particular PROT_READ or PROT_NONE cannot be upgraded by it.
    bool protect_views(std::uint64_t begin, std::uint64_t end, vm::Protection access) {
        auto it = file_watches.upper_bound(begin);
        if (it != file_watches.begin() && std::prev(it)->second.end > begin) --it;
        for (; it != file_watches.end() && it->first < end; ++it) {
            if (begin < it->first && !protect(begin, it->first, access)) return false;
            const auto first = std::max(begin, it->first), last = std::min(end, it->second.end);
            const bool writable = access == vm::kReadWrite;
            std::unique_lock guard(commit_lock);
            if (!protect(first, last, writable ? vm::kReadOnly : access)) return false;
            for (auto page = first; page < last; page += kPage) {
                auto& flags = it->second.pages->at(page);
                flags = static_cast<std::uint8_t>((flags & written) | (writable ? write_allowed : 0));
            }
            begin = last;
        }
        return begin == end || protect(begin, end, access);
    }

    bool visible_file_write(std::uint64_t page) const {
        if (file_watches.empty()) return false;
        // The map and the write_allowed bit change under memory_lock. The
        // fault handler updates the byte's dirty bit under commit_lock.
        std::shared_lock guard(commit_lock);
        const auto* flags = file_page(page);
        return flags && (*flags & write_allowed);
    }
    std::atomic<std::uint64_t> demand_commits{}, demand_committed_bytes{}, demand_commit_failures{};
    // ALCHEMY_FX_LAZY_COMMIT=0 commits every accessible range up front (A/B measurement).
    const bool lazy_commit = [] {
        char value[8]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_LAZY_COMMIT", value, sizeof(value));
        return !(length == 1 && value[0] == '0');
    }();
    // Large Darwin mmap reservations (reserve_at, reserve_anywhere, at least
    // kLazyCommitMinimum: V8's sandbox and cage, allocator pools) are fx guest
    // space (process.hpp: reserve_guest_space): placeholders made private where
    // the guest makes them accessible, so shared memory can be aliased into
    // the untouched rest (vm_remap over mmap'd pages). Smaller ones stay plain
    // host reservations (one system call each). ALCHEMY_FX_GUEST_SPACE=0 makes
    // every one plain (no such aliases).
    const bool guest_space = [] {
        char value[8]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_GUEST_SPACE", value, sizeof(value));
        return !(length == 1 && value[0] == '0');
    }();

    // MAP_JIT ranges tracked until the guest actually uses the Apple Silicon
    // MAP_JIT W^X contract (pthread_jit_write_protect_np): programs that never
    // call it (e.g. synthetic tests rewriting MAP_JIT without icache flushes)
    // keep exact SMC write protection; real JITs (V8, JSC) activate explicit-
    // flush mode on their very first pthread_jit_write_protect_np call.
    std::mutex explicit_flush_lock;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> map_jit_ranges;
    std::atomic<bool> explicit_flush_active{false};

    mutable std::shared_mutex call_lock;
    // Addresses are never reused. Each slot is written once, then remains
    // alive until Shared dies, including during self-unregister and reentry.
    // Only the published pointer changes when a handler is unregistered.
    std::unique_ptr<std::atomic<const GuestCallHandler*>[]> call_table{
        new std::atomic<const GuestCallHandler*>[kMaximumGuestCalls]{}};
    static constexpr std::size_t handlers_per_block = 256;
    std::unique_ptr<GuestCallHandler[]> call_blocks[kMaximumGuestCalls / handlers_per_block];
    static_assert(kMaximumGuestCalls % handlers_per_block == 0);

    // Under call_lock, or during construction for the fault continuation.
    void publish_call(std::uint64_t index, GuestCallHandler handler) {
        auto& block = call_blocks[index / handlers_per_block];
        if (!block) block = std::make_unique<GuestCallHandler[]>(handlers_per_block);
        auto& slot = block[index % handlers_per_block];
        slot = std::move(handler);
        call_table[index].store(&slot, std::memory_order_release);
    }

    // Slots whose handlers use no SIMD/FP register (set_guest_call_integer_only).
    std::unique_ptr<std::atomic<std::uint8_t>[]> integer_only{new std::atomic<std::uint8_t>[kMaximumGuestCalls]{}};
    // Slots with a leaf fast path (set_guest_call_leaf): a Leaf value.
    std::unique_ptr<std::atomic<std::uint8_t>[]> leaf{new std::atomic<std::uint8_t>[kMaximumGuestCalls]{}};
    // Provider leaves (kLeafCustom slots, set_guest_call_custom_leaf), under
    // call_lock; a node's address is the leaf data of its native entry.
    struct CustomLeaf {
        bool (*leaf)(std::uint64_t* x, void* data);
        void* data;
    };
    std::unordered_map<std::uint64_t, CustomLeaf> custom_leaves;
    // Slots that have their native host-callback entry (set under call_lock).
    // A slot gets it at its first call, through the SVC slot: a Chrome process
    // registers about 14,000 provider calls and calls a small part of them,
    // and each entry costs arena code, map entries and an instruction-cache
    // flush.
    std::unique_ptr<std::atomic<std::uint8_t>[]> native_entry{new std::atomic<std::uint8_t>[kMaximumGuestCalls]{}};
    std::atomic<std::uint64_t> native_entries{};   // installed so far (ALCHEMY_FX_STATS)
    std::uint64_t next_call{};

    SupervisorCallHandler supervisor;
    std::uint64_t default_worker_stack{kDefaultStack};

    // ---- process stop (stop_lock) -------------------------------------------
    mutable std::mutex stop_lock;
    struct Registration {
        FxEngine* engine{};
        unsigned count{};
        bool outer_run{};
        std::uint64_t probe{}, queued{};

        void request_pause(fx::GuestContext& ctx, const std::shared_ptr<Shared>& shared) {
            const auto id = shared->pause_id.load();
            // A long wait can service multiple pauses without returning
            // to the dispatcher. Leave at most one wakeup in its queue.
            if (!queued) {
                fx::request_interrupt(ctx, [weak = std::weak_ptr<Shared>(shared), id](fx::GuestContext& target) {
                    if (const auto owner = weak.lock()) owner->pause_interrupt(target, id);
                });
                queued = id;
            }
            probe = id;
        }
    };
    std::map<fx::GuestContext*, Registration> running;
    std::atomic<bool> stopping{false};
    std::atomic<std::uint32_t> stop_status{};
    std::optional<FxEngine::Termination> termination;
    std::function<void(std::uint32_t)> stop_observer;
    std::uint64_t stop_generation{};   // stale interrupts of an earlier run are ignored
    std::uint64_t fault_raise_call{};

    // The atomic is also the fast path for nested callbacks. All other
    // pause state and guest registration changes are under stop_lock.
    std::atomic<std::uint64_t> pause_id{};
    std::uint64_t next_pause{};
    std::set<FxEngine*> starting;   // pinned by the caller until acquisition finishes
    std::size_t remaining{};
    bool held{};
    const char* cancelled{};  // first refusal, always a string literal
    // The last arrival wakes only the collector. Parked workers must not
    // all contend for stop_lock with it just before the deadline.
    std::condition_variable pause_ready, pause_released;

    void cancel_pause(const char* reason) noexcept {
        if (!pause_id || cancelled) return;
        cancelled = reason;
        if (!held) {
            pause_ready.notify_one();
            pause_released.notify_all();
        }
    }

    void check_pause_entry() {
        if (!pause_id) return;
        cancel_pause("unexpected guest entry during collection");
        // Never block a new callback here. Its caller may hold a provider
        // lock needed by the thread taking the snapshot.
        if (held) throw std::runtime_error("alchemy-fx: guest entry during fork snapshot");
    }

    void pause_interrupt(fx::GuestContext& ctx, std::uint64_t id, bool checkpoint = false) {
        // The dispatcher invokes us on the worker, outside its interrupt
        // lock. A timeout may leave an old probe in a blocked host call,
        // even across reuse of the same host thread's GuestContext.
        std::unique_lock lock(stop_lock);
        const auto found = running.find(&ctx);
        if (found == running.end()) return;
        if (!checkpoint) {
            // A queued wakeup belongs to one registration only. It can
            // service a newer request coalesced on that same registration.
            if (found->second.queued != id) return;
            found->second.queued = 0;
            id = found->second.probe;
        }
        if (!id || found->second.probe != id) return;
        found->second.probe = 0;
        if (pause_id != id || cancelled) return;
        auto* engine = found->second.engine;
        if (engine != t_current || !engine->in_main_run_ || engine->depth_ != 1 ||
            engine->stack_->outer_context != &ctx || ctx.nesting != 1 || found->second.count != 1) {
            cancel_pause("worker reached a nested or non-run guest frame");
            return;
        }
        if (--remaining == 0) pause_ready.notify_one();
        // Only the collecting owner times out. Once copying has started,
        // cancellation invalidates the snapshot without resuming writers.
        pause_released.wait(lock, [&] { return pause_id != id || (cancelled && !held); });
    }

    Shared() {
        // Keep the fx code arena and runtime allocations out of the range
        // Mach-O executables prefer (0x1'0000'0000 upward).
        void* placeholder = vm::reserve(host(kLowLimit), 0x100000000ULL, vm::kNoAccess);
        // Instruction families beyond the core: FP, NEON/vector memory and
        // atomics/system. Without them every such instruction takes the
        // one-instruction interpreter, which is far slower (fx's own loader
        // registers them at startup too).
        // ALCHEMY_FX_FAMILIES (diagnostic, default "fp,neon,system") selects
        // them for measurements; "system" is required for correct atomics.
        char families[64]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_FAMILIES", families, sizeof(families));
        const std::string_view selected = length && length < sizeof(families) ? std::string_view(families)
                                                                                : "fp,neon,system";
        if (selected.find("fp") != std::string_view::npos) fx::register_fp_emitters();
        if (selected.find("neon") != std::string_view::npos) fx::register_neon_emitters();
        if (selected.find("system") != std::string_view::npos) fx::register_system_emitters();
        fx::RuntimeOptions options;
        // Mach-O images register as external modules keyed by LC_UUID, so
        // translations persist across runs. ALCHEMY_FX_CACHE=0 disables.
        char cache_setting[8]{};
        const auto cache_length = fx::host::get_env("ALCHEMY_FX_CACHE", cache_setting, sizeof(cache_setting));
        const bool cache = !(cache_length == 1 && cache_setting[0] == '0');
        options.enable_translation_cache = cache;
        // An Alchemy child process does not preload (TRANSMUTE_FX_PRELOAD=0 from
        // run_program, alchemy::child_preload_setting).
        options.preload_cached_regions = cache;
        alchemy::perf::phase("fx runtime initialize: start");
        fx::runtime_initialize(options);
        // Journals of large main files (Chrome Framework's) are folded by
        // fx-cache-fold.exe after the exit, not before the exit code is set.
        if (cache) fx::cache_enable_fold_helper(fx::cache_default_fold_helper());
        alchemy::perf::phase("fx runtime initialize: done");
        fx::set_svc_handler(&svc_hook);
        if (placeholder) vm::release(placeholder);

        // Synthetic call slots: `svc #kGuestCallImmediate; brk #0 ...`.
        const auto size = static_cast<std::size_t>(kGuestCallEnd - kGuestCallBase);
        auto* slots = static_cast<std::uint32_t*>(vm::allocate(host(kGuestCallBase), size, vm::kReadWrite));
        if (reinterpret_cast<std::uint64_t>(slots) != kGuestCallBase)
            throw std::runtime_error("alchemy-fx: cannot reserve the synthetic call range");
        for (std::size_t i = 0; i < size / 4; i += 4) {
            slots[i] = 0xd4000001u | (kGuestCallImmediate << 5);
            slots[i + 1] = slots[i + 2] = slots[i + 3] = 0xd4200000u;
        }
        vm::protect(slots, size, vm::kReadOnly);
        fx::register_guest_code_memory(kGuestCallBase, kGuestCallEnd - kGuestCallBase);
        alchemy::perf::set_slot_layout(kGuestCallBase, kGuestCallStride);

        // The two highest slots stay reserved (the second is the fault raise
        // continuation), so lower slots keep the reference engine's numbering.
        const auto raise_index = kMaximumGuestCalls - 1;
        g_rethrow_call = kGuestCallBase + (kMaximumGuestCalls - 2) * kGuestCallStride;
        fault_raise_call = kGuestCallBase + raise_index * kGuestCallStride;
        publish_call(raise_index, [](CpuState& state, GuestMemory& memory) {
            if (!t_fault) throw std::runtime_error("alchemy-fx: fault continuation without a pending fault");
            const auto fault = std::move(*t_fault);
            t_fault.reset();
            state.pc = fault.pc;   // the handler's mcontext; diagnostics name the faulting instruction
            if (const auto& deliver = alchemy::fault_signal_delivery(); deliver && deliver(state, memory, fault.info)) return;
            alchemy::terminate_by_signal(fault.signal, fault.reason);
        });
        fx::set_guest_fault_hook(&Shared::fault_hook, this);
        fx::set_demand_commit_hook(&Shared::demand_commit_hook, this);
        take_load_range_for_test();
    }

    // Diagnostic (tests): ALCHEMY_FX_TEST_TAKE_LOAD_RANGE=<address> reserves
    // 64 KiB there right after the placeholder above is released, as a host
    // thread stack or heap segment would. With the executable's range held
    // (hold_load_range) the reservation is refused and the program loads.
    static void take_load_range_for_test() {
        char text[32]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_TEST_TAKE_LOAD_RANGE", text, sizeof(text));
        if (!length || length >= sizeof(text)) return;
        const auto address = align_down(std::strtoull(text, nullptr, 0), kGranule);
        void* taken = vm::reserve(host(address), static_cast<std::size_t>(kGranule), vm::kNoAccess);
        const bool exact = reinterpret_cast<std::uint64_t>(taken) == address;
        if (taken && !exact) vm::release(taken);
        std::fprintf(stderr, "alchemy-fx: test: 0x%llx %s\n", static_cast<unsigned long long>(address),
                     exact ? "taken by a host reservation" : "refused (held)");
    }

    // fx's demand-commit hook: the first touch of a page in a pending range
    // commits its Darwin page (clipped to the range) with the range's
    // protection. Runs in the fault handler on any thread: no allocation, no
    // guest code, commit_lock only.
    static bool demand_commit_hook(std::uint64_t address, std::uint32_t access, void* user) {
        auto& self = *static_cast<Shared*>(user);
        const bool check_file = access == fx::host::kFaultWrite && self.any_file_watches.load(std::memory_order_acquire);
        if (!check_file && !self.any_pending.load(std::memory_order_acquire)) return false;
        std::unique_lock commit_guard(self.commit_lock);
        if (check_file) {
            auto* flags = self.file_page(address);
            if (flags && (*flags & write_allowed)) {
                vm::RegionInfo info;
                if (!vm::query(host(address), info) || !info.committed() || info.type != vm::Type::mapped ||
                    (info.protect & vm::kGuard)) return false;
                // A racing first store may already have opened the page.
                if ((info.protect & 0xff) == vm::kReadWrite) return (*flags & written) != 0;
                if ((info.protect & 0xff) != vm::kReadOnly ||
                    !vm::protect(host(align_down(address, kPage)), kPage, vm::kReadWrite)) return false;
                *flags |= written;
                return true;
            }
        }
        const auto* entry = self.pending_at(address);
        if (!entry) return false;
        const auto protection = entry->second.protection;
        // A write to read-only memory faults as it would after the commit.
        if (access == fx::host::kFaultWrite && protection != vm::kReadWrite) return false;
        const auto page = align_down(address, kDarwinPage);
        const auto begin = std::max(entry->first, page), end = std::min(entry->second.end, page + kDarwinPage);
        bool committed = false;
        for (auto at = begin; at < end;) {
            vm::RegionInfo info;
            if (!vm::query(host(at), info) || info.state == vm::State::free) return false;
            const auto run_end = std::min(end, info.base + info.size);
            if (info.state == vm::State::reserved) {
                if (!vm::commit(host(at), static_cast<std::size_t>(run_end - at), protection)) {
                    self.demand_commit_failures.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                self.demand_committed_bytes.fetch_add(run_end - at, std::memory_order_relaxed);
                committed = true;
            }
            at = run_end;
        }
        if (committed) {
            self.demand_commits.fetch_add(1, std::memory_order_relaxed);
            return true;
        }
        // Another thread committed the page meanwhile: retry if it allows the
        // access now. Execute faults are fx's own business on committed pages
        // (guest pages are never host executable).
        if (access == fx::host::kFaultExecute) return false;
        vm::RegionInfo info;
        if (!vm::query(host(address), info) || !info.committed() || (info.protect & vm::kGuard)) return false;
        const auto now = info.protect & 0xff;
        return access == fx::host::kFaultWrite ? now == vm::kReadWrite : (now == vm::kReadWrite || now == vm::kReadOnly);
    }

    // ---- pending ranges (memory_lock or commit_lock held to read; both to change)
    const std::pair<const std::uint64_t, Pending>* pending_at(std::uint64_t address) const {
        auto it = pending.upper_bound(address);
        if (it == pending.begin()) return nullptr;
        --it;
        return address < it->second.end ? &*it : nullptr;
    }
    bool pending_overlaps(std::uint64_t begin, std::uint64_t end) const {
        auto it = pending.upper_bound(begin);
        if (it != pending.begin() && std::prev(it)->second.end > begin) return true;
        return it != pending.end() && it->first < end;
    }
    // Lowest pending range start at or above `address` (or `limit`).
    std::uint64_t next_pending(std::uint64_t address, std::uint64_t limit) const {
        const auto it = pending.lower_bound(address);
        return it == pending.end() ? limit : std::min(limit, it->first);
    }
    void erase_pending(std::uint64_t begin, std::uint64_t end) {
        auto it = pending.upper_bound(begin);
        if (it != pending.begin()) --it;
        while (it != pending.end() && it->first < end) {
            const auto range_begin = it->first;
            const auto range = it->second;
            if (range.end <= begin) { ++it; continue; }
            it = pending.erase(it);
            if (range_begin < begin) pending.emplace(range_begin, Pending{begin, range.protection});
            if (range.end > end) {
                pending.emplace(end, Pending{range.end, range.protection});
                break;
            }
        }
        any_pending.store(!pending.empty(), std::memory_order_release);
    }
    void set_pending(std::uint64_t begin, std::uint64_t end, vm::Protection protection) {
        erase_pending(begin, end);
        // Merge with neighbours of the same protection.
        auto it = pending.lower_bound(begin);
        if (it != pending.begin()) {
            const auto before = std::prev(it);
            if (before->second.end == begin && before->second.protection == protection) {
                begin = before->first;
                pending.erase(before);
            }
        }
        it = pending.lower_bound(end);
        if (it != pending.end() && it->first == end && it->second.protection == protection) {
            end = it->second.end;
            pending.erase(it);
        }
        pending.emplace(begin, Pending{end, protection});
        any_pending.store(true, std::memory_order_release);
    }
    void forget_pending(std::uint64_t begin, std::uint64_t end) {   // memory_lock held exclusively
        if (!pending_overlaps(begin, end)) return;
        std::unique_lock commit_guard(commit_lock);
        erase_pending(begin, end);
    }
    // Code registration of the pending (uncommitted) parts of [begin, end),
    // which unregister_code's walk of committed pieces does not see. Call
    // before forget_pending when the memory goes away.
    void unregister_pending_code(std::uint64_t begin, std::uint64_t end) const {   // memory_lock held
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pieces;
        auto it = pending.upper_bound(begin);
        if (it != pending.begin()) --it;
        for (; it != pending.end() && it->first < end; ++it)
            if (it->second.end > begin) pieces.emplace_back(std::max(begin, it->first), std::min(end, it->second.end));
        for (const auto& [from, to] : pieces) fx::unregister_guest_code_memory(from, to - from);
    }
    // Makes [begin, end) (page aligned, inside our reservations) accessible
    // with `protection`: on first touch when `lazy`, else committed now
    // (std::bad_alloc when the host cannot commit it).
    void provide(std::uint64_t begin, std::uint64_t end, vm::Protection protection, bool lazy) {
        if (!make_private(begin, end)) throw std::bad_alloc();
        if (lazy) {
            std::unique_lock commit_guard(commit_lock);
            set_pending(begin, end, protection);
            bool protected_all = true;
            for_each_committed_piece(begin, end, [&](std::uint64_t address, std::uint64_t size) {
                protected_all = vm::protect(host(address), static_cast<std::size_t>(size), protection) && protected_all;
            });
            if (!protected_all) throw std::runtime_error("alchemy-fx: VirtualProtect failed");
            return;
        }
        forget_pending(begin, end);
        if (!commit(begin, end)) throw std::bad_alloc();
        if (!protect_views(begin, end, protection)) throw std::runtime_error("alchemy-fx: VirtualProtect failed");
    }

    // Last-chance guest fault hook: a fault no guest handler took becomes the
    // Darwin default action for its signal, raised from the dispatcher.
    static bool fault_hook(fx::GuestContext& ctx, const fx::GuestFaultInfo& info, void* user) {
        auto& self = *static_cast<Shared*>(user);
        auto fault = self.classify_fault(info.code, info.parameter_count, info.parameters, info.pc, ctx.x[31]);
        if (!fault) return false;   // fx reports the NT exception and terminates with its code
        t_fault = std::move(*fault);
        ctx.pc = self.fault_raise_call;
        return true;
    }

    // Maps an unhandled guest exception to its Darwin signal and diagnostic.
    std::optional<PendingFault> classify_fault(std::uint32_t code, std::uint32_t count,
                                               const std::uint64_t* parameters, std::uint64_t pc,
                                               std::uint64_t sp) const {
        const auto parameter = [&](unsigned index) -> std::uint64_t {
            return index < count ? parameters[index] : 0;
        };
        std::ostringstream reason;
        reason << std::hex;
        int signal = 0;
        alchemy::FaultSignal signal_info{};
        switch (code) {
        case fx::host::kFaultAccessViolation:
        case fx::host::kFaultGuardPage: {
            // Darwin: an unmapped address is KERN_INVALID_ADDRESS (SIGSEGV);
            // a mapped page without the access is KERN_PROTECTION_FAILURE (SIGBUS).
            const auto address = parameter(1);
            // A host allocation can already have reused an address released by
            // guest munmap when exception handling queries it. Only guest-owned
            // regions (including stacks), or committed guest heap pages count.
            vm::RegionInfo info{};
            const bool committed = vm::query(host(address), info) && info.committed();
            bool mapped = false;
            {
                std::shared_lock lock(memory_lock);
                if (const auto* region = find(address)) mapped = region->mapped;
                else if (committed) {
                    std::shared_lock heap(heap_lock);
                    mapped = heap_segment(address) != nullptr;
                }
            }
            signal = mapped ? 10 : 11;
            // xnu: SIGSEGV is SEGV_MAPERR, SIGBUS BUS_ADRALN; esr an instruction
            // abort (a fetch: the address is the pc) or data abort from EL0,
            // translation or permission fault at level 3.
            const bool fetch = address == pc, write = parameter(0) == 1;
            signal_info = {signal, 1, address,
                    (fetch ? 0x20u : 0x24u) << 26 | 1u << 25 | (write ? 0x40u : 0u) | (mapped ? 0x0fu : 0x07u), 1};
            reason << "EXC_BAD_ACCESS: guest " << (fetch ? "execute" : access_name(parameter(0))) << " of 0x" << address
                   << (mapped ? " (protection failure)" : " (unmapped)") << " at pc 0x" << pc;
            if (mapped) {
                // What the host and fx know about the page (a protection failure
                // on memory the guest made writable is an Alchemy bug).
                reason << " [host page 0x" << info.base << " protect 0x" << static_cast<std::uint32_t>(info.protect)
                       << " allocation 0x" << info.allocation_base;
                if (const auto saved = fx::guest_page_protection(address)) reason << ", fx write-protected (guest 0x" << saved << ')';
                std::shared_lock lock(memory_lock);
                if (const auto* region = find(address))
                    reason << ", region 0x" << region->base << "+0x" << region->size << (region->readable ? " r" : " -")
                           << (region->writable ? "w" : "-") << (region->executable ? "x" : "-") << (region->lazy ? " lazy" : "")
                           << (region->shared ? " shared" : "");
                reason << ']';
            }
            break;
        }
        case fx::host::kFaultStackOverflow:
            signal = 11;
            signal_info = {signal, 1, sp, 0x24u << 26 | 1u << 25 | 0x47u, 1};
            reason << "EXC_BAD_ACCESS: guest stack overflow (sp 0x" << sp << ") at pc 0x" << pc;
            break;
        case fx::host::kFaultInPageError:
        case fx::host::kFaultDatatypeMisalignment:
            signal = 10;
            reason << "EXC_BAD_ACCESS: guest " << (code == fx::host::kFaultInPageError
                                                       ? "in-page error" : "misaligned access")
                   << " at 0x" << parameter(1) << ", pc 0x" << pc;
            break;
        case fx::host::kFaultIllegalInstruction:
        case fx::host::kFaultPrivilegedInstruction: {
            signal = 4;
            reason << "EXC_BAD_INSTRUCTION: guest ";
            if (const auto word = guarded_word(pc)) reason << "instruction 0x" << *word;
            else reason << "instruction";
            reason << (code == fx::host::kFaultIllegalInstruction ? " is illegal or unsupported"
                                                                                   : " is privileged")
                   << " at pc 0x" << pc;
            break;
        }
        case fx::host::kFaultBreakpoint: {
            signal = 5;
            reason << "EXC_BREAKPOINT: guest ";
            if (const auto word = guarded_word(pc); word && (*word & 0xffe0001fU) == 0xd4200000U)
                reason << "brk #0x" << ((*word >> 5) & 0xffff);
            else reason << "breakpoint";
            reason << " at pc 0x" << pc;
            break;
        }
        case fx::host::kFaultIntegerDivideByZero:
        case fx::host::kFaultIntegerOverflow:
            signal = 8;
            reason << "EXC_ARITHMETIC: guest integer exception 0x" << code << " at pc 0x" << pc;
            break;
        default:
            return std::nullopt;
        }
        if (!signal_info.signal) {
            // EXC_BAD_ACCESS (misaligned, in-page): BUS_ADRALN; EXC_BAD_INSTRUCTION:
            // ILL_ILLOPC; EXC_BREAKPOINT: TRAP_BRKPT; EXC_ARITHMETIC: FPE_INTDIV.
            const std::uint32_t exception = signal == 4 ? 2 : signal == 5 ? 6 : signal == 8 ? 3 : 1;
            signal_info = {signal, 1, signal == 10 ? parameter(1) : pc, 0, exception};
        }
        return PendingFault{signal, reason.str(), pc, signal_info};
    }

    // ---- region table (memory_lock held) -----------------------------------
    const Region* find(std::uint64_t address) const {
        auto it = regions.upper_bound(address);
        if (it == regions.begin()) return nullptr;
        --it;
        return address - it->second.base < std::max<std::uint64_t>(it->second.size, 1) ? &it->second : nullptr;
    }
    bool overlaps(std::uint64_t base, std::uint64_t size) const {
        const auto end = base + size;
        auto it = regions.lower_bound(base);
        if (it != regions.end() && it->second.base < end) return true;
        if (it == regions.begin()) return false;
        --it;
        return it->second.base + std::max<std::uint64_t>(it->second.size, 1) > base;
    }
    // Pages touched by any region other than `skip` in [begin, end).
    bool page_shared(std::uint64_t page, std::uint64_t skip) const {
        for (auto it = regions.lower_bound(page > kPage * 8 ? page - kPage * 8 : 0);
             it != regions.end() && it->second.base < page + kPage; ++it) {
            const auto& r = it->second;
            if (r.base == skip || !r.mapped || r.stack) continue;
            if (r.base < page + kPage && r.base + r.size > page) return true;
        }
        return false;
    }
    bool host_free(std::uint64_t base, std::uint64_t size, bool* occupied = nullptr) const {
        if (base + size <= kLowLimit) return true;
        if (base + size > UINT64_MAX - (kGranule - 1)) return false;
        load_range::release_if_overlaps(base, size);
        // Granule-aligned: reserve_granules claims whole 64 KiB granules, and
        // on Linux host allocations can sit at 4 KiB boundaries inside one.
        auto address = align_down(std::max(base, kLowLimit), kGranule);
        const auto end = align_up(base + size, kGranule);
        while (address < end) {
            vm::RegionInfo info;
            if (!vm::query(host(address), info) || info.base > address || info.size <= address - info.base ||
                info.size > UINT64_MAX - info.base) return false;
            const auto region_end = info.base + info.size;
            if (info.state != vm::State::free && !ours(address)) {
                if (occupied) *occupied = true;
                return false;
            }
            address = region_end;
        }
        return true;
    }
    // Every enclosing 64 KiB granule of [base, base + size) is completely free
    // on the host and not held by a private FxEngine reservation, so fx shared
    // memory (which reserves placeholders by 64 KiB granule) can take it.
    bool host_free_for_shared(std::uint64_t base, std::uint64_t size) const {
        if (size == 0 || base < kLowLimit || base + size < base || base + size > UINT64_MAX - (kGranule - 1)) return false;
        load_range::release_if_overlaps(base, size);
        auto address = align_down(base, kGranule);
        const auto end = align_up(base + size, kGranule);
        while (address < end) {
            if (ours(address)) return false;
            vm::RegionInfo info;
            if (!vm::query(host(address), info) || info.state != vm::State::free || info.size == 0) return false;
            const auto region_end = info.base + info.size;
            // ours() tracks 64 KiB granules; step by at most one granule if a
            // large free region is checked, or skip past it when none of our
            // granules intersect [address, min(end, region_end)).
            const auto span_end = std::min(end, region_end);
            const auto next_ours = granules.next(address / kGranule, (span_end + kGranule - 1) / kGranule);
            if (next_ours * kGranule < span_end) return false;
            address = region_end;
        }
        return true;
    }
    [[nodiscard]] bool guest_space_for(std::uint64_t size) const { return guest_space && size >= kLazyCommitMinimum; }
    void reserve_granules(std::uint64_t begin, std::uint64_t end, bool releasable = false, bool space_wanted = false) {
        load_range::release_if_overlaps(begin, end - begin);
        auto granule = align_down(begin, kGranule) / kGranule;
        const auto last = align_up(end, kGranule) / kGranule;
        while (granule < last) {
            if (granules.contains(granule)) { granule = std::min(last, granules.run_end(granule)); continue; }
            const auto run_end = granules.next(granule, last);
            const bool space = releasable && space_wanted;
            void* reserved = nullptr;
            if (space) {
                if (fx::reserve_guest_space(granule * kGranule, (run_end - granule) * kGranule))
                    reserved = host(granule * kGranule);
            } else {
                reserved = vm::reserve(host(granule * kGranule), static_cast<std::size_t>((run_end - granule) * kGranule),
                                       vm::kNoAccess);
            }
            if (reinterpret_cast<std::uint64_t>(reserved) != granule * kGranule) {
                if (reserved && !space) vm::release(reserved);
                std::ostringstream message;
                message << "alchemy-fx: host address range 0x" << std::hex << granule * kGranule << "-0x"
                        << run_end * kGranule << " is not available";
                throw std::runtime_error(message.str());
            }
            allocations[granule * kGranule] = Allocation{(run_end - granule) * kGranule, releasable, space};
            granules.insert(granule, run_end);
            granule = run_end;
        }
    }
    // Decommits the pages of [begin, end) inside our reservations only (a
    // munmap range may span host memory that is not the guest's).
    void decommit_ours(std::uint64_t begin, std::uint64_t end) {
        for_each_committed_piece(begin, end, [this](std::uint64_t address, std::uint64_t size) {
            if (ours(address)) vm::decommit(host(address), static_cast<std::size_t>(size));
        });
    }
    // Frees the releasable reservations overlapping [begin, end) that no
    // guest region uses any more (after a Darwin munmap).
    void release_empty(std::uint64_t begin, std::uint64_t end) {
        auto it = allocations.upper_bound(begin);
        if (it != allocations.begin()) --it;
        while (it != allocations.end() && it->first < end) {
            const auto base = it->first;
            const auto allocation = it->second;
            if (!allocation.releasable || base + allocation.extent <= begin || overlaps(base, allocation.extent)) {
                ++it;
                continue;
            }
            invalidate_committed(base, base + allocation.extent);
            forget_pending(base, base + allocation.extent);
            if (allocation.guest_space) fx::release_guest_space(base, allocation.extent);
            else vm::release(host(base));
            granules.erase(base / kGranule, (base + allocation.extent) / kGranule);
            it = allocations.erase(it);
        }
    }
    // Drop the guest mappings but keep the private host reservations until
    // the caller knows whether this is a munmap or a fixed replacement.
    // For [begin, end) (page aligned), every region it overlaps
    // loses that part, translations there are dropped, private pages are
    // decommitted and shared views cut (fx::unmap_shared_guest_range).
    // Stacks and bookkeeping-only ranges refuse.
    void remove_mappings(std::uint64_t begin, std::uint64_t end) {
        std::vector<Region> cut;
        auto it = regions.upper_bound(begin);
        if (it != regions.begin()) --it;
        for (; it != regions.end() && it->first < end; ++it) {
            const auto& region = it->second;
            if (region.base + std::max<std::uint64_t>(region.size, 1) <= begin) continue;
            if (region.stack || !region.mapped) {
                std::ostringstream message;
                message << "alchemy-fx: partial unmap of a " << (region.stack ? "stack" : "reserved")
                        << " guest region at 0x" << std::hex << region.base;
                throw std::runtime_error(message.str());
            }
            cut.push_back(region);
        }
        forget_unloadable_images(begin, end);
        // Shared views (file and section mappings, shared guest memory): fx
        // cuts them, keeping the parts outside the range mapped.
        for (const auto& region : cut)
            if (region.shared) {
                const auto from = std::max(begin, region.base), to = std::min(end, region.base + region.size);
                if (to > from) {
                    auto watch = detach_watch(from, to);
                    try { fx::unmap_shared_guest_range(from, to - from); }
                    catch (...) { attach_watch(std::move(watch)); throw; }
                }
            }
        for (const auto& region : cut) {
            regions.erase(region.base);
            if (region.base < begin) {
                Region head = region;
                head.size = begin - region.base;
                regions[head.base] = head;
            }
            if (region.base + region.size > end) {
                Region tail = region;
                tail.base = end;
                tail.size = region.base + region.size - end;
                regions[tail.base] = tail;
            }
        }
        unregister_pending_code(begin, end);
        forget_pending(begin, end);
        fx::unregister_explicit_flush_code_memory(begin, end - begin);
        unregister_code(begin, end);
        invalidate_committed(begin, end);
        auto first = align_down(begin, kPage), last = align_up(end, kPage);
        if (page_shared(first, 0)) first += kPage;
        if (last > first && page_shared(last - kPage, 0)) last -= kPage;
        if (last > first) decommit_ours(first, last);
    }
    void unmap_range(std::uint64_t begin, std::uint64_t end) {
        remove_mappings(begin, end);
        release_empty(begin, end);
    }
    // A fresh lazy region at exactly [base, base + size) in free or our own
    // unused address space; false when any of it is in use. Pages are zero
    // filled: leftovers of earlier regions there are dropped first.
    bool reserve_at(std::uint64_t base, std::uint64_t size, bool readable, bool writable) {
        if (!size || base % kPage || base < kLowLimit || base + size < base) return false;
        const auto end = align_up(base + size, kPage);
        if (overlaps(base, size) || !host_free(base, size)) return false;
        try {
            reserve_granules(base, end, true, guest_space_for(end - base));
        } catch (const std::runtime_error&) {
            return false;   // another host thread took part of it
        }
        invalidate_committed(base, end);
        decommit_ours(base, end);
        forget_pending(base, end);
        if (readable || writable) {
            try {
                provide(base, end, protection(readable, writable), lazy_commit && end - base >= kLazyCommitMinimum);
            } catch (const std::bad_alloc&) {
                release_empty(base, end);
                throw;
            }
        }
        Region region;
        region.base = base;
        region.size = size;
        region.readable = readable;
        region.writable = writable;
        region.lazy = true;
        regions[base] = region;
        return true;
    }
};

namespace {
// The memory line of ALCHEMY_FX_STATS (at exit, and every ALCHEMY_FX_STATS_PERIOD):
// committed bytes of the guest's own memory (the Darwin reservations, mmap and
// Mach VM, and the guest malloc heap), the fx code arena, and the process's
// private bytes and host heap. Private memory beyond the guest's, the arena's and
// the host heap's is the host runtime's other allocations (fx tables, stacks).
void print_memory_statistics(const FxEngine::Shared& shared, const char* when) {
    const auto committed = [](std::uint64_t begin, std::uint64_t end) {
        std::uint64_t total = 0;
        for (auto address = begin; address < end;) {
            vm::RegionInfo info;
            if (!vm::query(host(address), info) || info.size == 0) break;
            const auto next = std::min(end, info.base + info.size);
            if (info.committed()) total += next - std::max(address, info.base);
            address = next;
        }
        return total;
    };
    std::uint64_t reservations = 0, heap = 0;
    {
        std::shared_lock lock(shared.memory_lock);
        for (const auto& [base, allocation] : shared.allocations) reservations += committed(base, base + allocation.extent);
    }
    {
        std::shared_lock lock(shared.heap_lock);
        for (const auto& [base, size] : shared.heap_segments) heap += committed(base, base + size);
    }
    const auto usage = alchemy::host::process::memory_usage();
    std::fprintf(stderr, "alchemy-fx memory: guest reservations %llu KiB, guest heap %llu KiB, fx arena %llu KiB, "
                 "process private %llu KiB, host heap %llu KiB%s\n",
                 static_cast<unsigned long long>(reservations / 1024), static_cast<unsigned long long>(heap / 1024),
                 static_cast<unsigned long long>(fx::runtime_stats().arena_used / 1024),
                 static_cast<unsigned long long>(usage ? usage->private_bytes / 1024 : 0),
                 static_cast<unsigned long long>(usage ? usage->heap_committed_bytes / 1024 : 0), when);
}

// ALCHEMY_FX_STATS=1: demand commits of Darwin reservations and memory at the end of a process (stderr).
void print_demand_commit_statistics(const FxEngine::Shared& shared) {
    char value[8]{};
    if ((fx::host::get_env("ALCHEMY_FX_STATS", value, sizeof(value)) == 0 || value[0] == '0') &&
        !alchemy::perf::enabled())
        return;
    std::fprintf(stderr, "alchemy-fx vm: demand commits %llu (%llu KiB), failed %llu, lazy commit %s\n",
                 static_cast<unsigned long long>(shared.demand_commits.load()),
                 static_cast<unsigned long long>(shared.demand_committed_bytes.load() / 1024),
                 static_cast<unsigned long long>(shared.demand_commit_failures.load()),
                 shared.lazy_commit ? "on" : "off");
    {
        std::shared_lock lock(shared.call_lock);
        std::fprintf(stderr, "alchemy-fx synthetic calls: registered %llu, native entries %llu\n",
                     static_cast<unsigned long long>(shared.next_call),
                     static_cast<unsigned long long>(shared.native_entries.load()));
    }
    char when[32];
    std::snprintf(when, sizeof(when), " (pid %u, exit)", fx::host::process_id());
    print_memory_statistics(shared, when);
}

// One host address space, one fx runtime and one synthetic call range per
// process, so every top-level engine (doctor or run) shares them.
std::shared_ptr<FxEngine::Shared> make_shared_space() {
    static const auto space = std::make_shared<FxEngine::Shared>();
    return space;
}
} // namespace

// ============================================================================
// construction and threads
// ============================================================================

FxEngine::FxEngine(ExecutionStart start)
    : shared_(make_shared_space()), stack_size_(start.stack_size ? start.stack_size : kDefaultStack),
      main_(true), stack_(std::make_unique<Stack>()) {
    state_.pc = start.entry_pc;
    start_periodic_statistics();
    // A new top-level process in this host process starts unstopped.
    std::lock_guard lock(shared_->stop_lock);
    if (shared_->running.empty()) {
        shared_->stopping = false;
        shared_->stop_status = 0;
        shared_->termination.reset();
        shared_->stop_observer = {};
        ++shared_->stop_generation;
    }
}

FxEngine::FxEngine(std::shared_ptr<Shared> shared, std::uint64_t entry, std::uint64_t argument,
                   std::uint64_t stack_size)
    : shared_(std::move(shared)), stack_size_(stack_size ? stack_size : shared_->default_worker_stack),
      stack_(std::make_unique<Stack>()) {
    state_.pc = entry;
    state_.x[0] = argument;
}

FxEngine::~FxEngine() {
    if (main_) {
        {
            std::lock_guard lock(shared_->stop_lock);
            shared_->stop_observer = {};   // it refers to the ending process's state
        }
        print_runtime_statistics();
        print_demand_commit_statistics(*shared_);
        fx::runtime_profile_flush();
    }
    if (stack_ && stack_->stack.allocation) {
        {
            std::unique_lock lock(shared_->memory_lock);
            shared_->regions.erase(stack_->stack.guard_end);
        }
        // A worker's stack is current on its thread only inside run() or an
        // outermost invoke_callback; afterwards it can be freed anywhere.
        if (!stack_->switched) fx::free_guest_stack(stack_->stack);
    }
}

// Called with the engine's stack lock held. Guest mappings can include
// bookkeeping-only reservations, so also check the region table.
void FxEngine::Stack::attach(FxEngine& owner, fx::GuestStack allocated) {
    try {
        std::unique_lock lock(owner.shared_->memory_lock);
        if (owner.shared_->overlaps(allocated.allocation, allocated.size))
            throw std::runtime_error("alchemy-fx: guest stack overlaps an existing region");
        Region region;
        region.base = allocated.guard_end;
        region.size = allocated.base - allocated.guard_end;
        region.stack = true;
        owner.shared_->regions.emplace(region.base, region);
    } catch (...) {
        fx::free_guest_stack(allocated);
        throw;
    }
    stack = allocated;
    if (!owner.initial_sp_set_) owner.state_.sp = stack.base;
    owner.stack_ready_ = true;
}

void FxEngine::ensure_stack() {
    std::lock_guard guard(stack_lock_);
    if (!stack_ready_) stack_->attach(*this, fx::allocate_guest_stack(align_up(stack_size_, kGranule)));
}

bool FxEngine::prepare_fork_stack(std::uint64_t lower, std::uint64_t upper) {
    std::lock_guard guard(stack_lock_);
    if (!main_ || stack_ready_ || initial_sp_set_)
        throw std::logic_error("alchemy-fx: fork needs a fresh process engine");
    if (lower >= upper || upper - lower > (1ULL << 30))
        throw std::invalid_argument("alchemy-fx: invalid fork stack size");
    fx::GuestStack allocated;
    try {
        allocated = fx::allocate_guest_stack_at(lower, upper);
    } catch (const std::bad_alloc&) {
        // The fixed stack reservation includes one 64 KiB guard below
        // lower (fx/runtime/runtime.hpp). A fresh host process can place
        // its arena or libraries anywhere in that interval. Only a proven
        // clash permits a new child, never a failed query or ordinary OOM.
        for (auto at = lower - kGranule; at < upper;) {
            vm::RegionInfo info;
            if (!vm::query(host(at), info) || info.base > at || info.size <= at - info.base) break;
            if (info.state != vm::State::free) {
                std::fprintf(stderr, "alchemy-fx: fork stack [0x%llx, 0x%llx) conflicts with host memory at 0x%llx (%s)\n",
                             static_cast<unsigned long long>(lower), static_cast<unsigned long long>(upper),
                             static_cast<unsigned long long>(at), at < lower ? "guard" : "stack");
                return false;
            }
            at = info.base + info.size;
        }
        std::fprintf(stderr, "alchemy-fx: cannot allocate fork stack [0x%llx, 0x%llx) and guard\n",
                     static_cast<unsigned long long>(lower), static_cast<unsigned long long>(upper));
        throw;
    }
    stack_->attach(*this, allocated);
    stack_->fork_state = Stack::ForkState::prepared;
    stack_size_ = upper - lower;
    return true;
}

void FxEngine::resume_fork(const CpuState& state) {
    std::lock_guard guard(stack_lock_);
    if (stack_->fork_state != Stack::ForkState::prepared || depth_ != 0)
        throw std::logic_error("alchemy-fx: fork stack was not prepared or was already resumed");
    if ((state.sp & 15) || state.sp < stack_->stack.guard_end || state.sp > stack_->stack.base)
        throw std::invalid_argument("alchemy-fx: invalid fork stack pointer");
    const auto code = query_region(state.pc);
    if (state.x[0] || state.pc != state.x[30] || (state.pc & 3) || !code || !code->mapped ||
        !code->executable || code->base + code->size - state.pc < 4)
        throw std::invalid_argument("alchemy-fx: invalid fork return state");
    state_ = state;
    initial_sp_set_ = true;
    stack_->fork_state = Stack::ForkState::armed;
}

// Makes this engine's stack the calling thread's guest stack.
void FxEngine::enter_thread() {
    ensure_stack();
    if (!stack_->switched) {
        stack_->previous = fx::switch_guest_stack(stack_->stack);
        stack_->switched = true;
    }
}

// Workers and restored processes return their stack to the engine after
// the outermost guest entry. An ordinary main engine keeps its stack current.
void FxEngine::leave_thread() noexcept {
    if ((!main_ || stack_->fork_state != Stack::ForkState::none) && stack_->switched) {
        fx::switch_guest_stack(stack_->previous);
        stack_->switched = false;
    }
}

std::pair<std::uint64_t, std::uint64_t> FxEngine::stack_bounds() const {
    const_cast<FxEngine*>(this)->ensure_stack();
    return {stack_->stack.guard_end, stack_->stack.base};
}

std::pair<std::uint64_t, std::uint64_t> FxEngine::materialized_stack_bounds() const noexcept {
    std::lock_guard guard(stack_lock_);
    if (!stack_ready_) return {};
    return {stack_->stack.guard_end, stack_->stack.base};
}

// ---- process fork and stop ----------------------------------------------------

void FxEngine::fork_wait_checkpoint() {
    const auto id = shared_->pause_id.load(std::memory_order_relaxed);
    if (!id || t_current != this) return;
    // pause_interrupt checks the registration, outer run and callback
    // depth under stop_lock. A nested provider cannot park here.
    if (auto* ctx = fx::current_context()) shared_->pause_interrupt(*ctx, id, true);
}

FxEngine::ForkPause::~ForkPause() { release(); }

FxEngine::ForkPause& FxEngine::ForkPause::operator=(ForkPause&& other) noexcept {
    if (this != &other) {
        release();
        shared_ = std::move(other.shared_);
        id_ = other.id_;
    }
    return *this;
}

FxEngine::ForkPause::operator bool() const noexcept {
    if (!shared_) return false;
    std::lock_guard lock(shared_->stop_lock);
    return shared_->pause_id == id_ && shared_->held && !shared_->cancelled;
}

bool FxEngine::ForkPause::release() noexcept {
    auto shared = std::move(shared_);
    if (!shared) return false;
    std::lock_guard lock(shared->stop_lock);
    if (shared->pause_id != id_) return false;
    const bool success = shared->held && !shared->cancelled;
    shared->pause_id = 0;
    shared->starting.clear();
    shared->pause_released.notify_all();
    return success;
}

FxEngine::ForkPause FxEngine::try_pause_for_fork(std::span<FxEngine* const> workers,
                                                 std::chrono::milliseconds timeout) {
    using Clock = std::chrono::steady_clock;
    const auto now = Clock::now();
    // Sample only registration state protected by stop_lock. Inspecting a
    // running worker's registers or callback depth from here would race it.
    // Print after the lock and any partially acquired pause are released.
    const char* refusal = nullptr;
    std::size_t starting{}, parked{};
    const ScopeExit trace{[&]() noexcept {
        if (!refusal) return;
        char setting[32]{};
        if (!fx::host::get_env("ALCHEMY_TRACE_PROCESS", setting, sizeof(setting)) || setting[0] != '1') return;
        std::fprintf(stderr, "[alchemy process] FX fork pause refused: %s (requested=%zu, starting=%zu, parked=%zu)\n",
                     refusal, workers.size(), starting, parked);
    }};
    const auto refuse = [&](const char* reason) {
        refusal = reason;
        return ForkPause{};
    };
    if (timeout <= std::chrono::milliseconds::zero() ||
        timeout > std::chrono::duration_cast<std::chrono::milliseconds>(Clock::time_point::max() - now))
        return refuse("invalid deadline");
    const auto deadline = now + timeout;
    const auto* caller = fx::current_context();
    if (t_current != this || !can_snapshot_fork() || !caller || caller != stack_->outer_context ||
        caller->nesting != 1) return refuse("caller is outside an outer run or inside a callback");
    std::set<FxEngine*> expected(workers.begin(), workers.end());
    if (expected.size() != workers.size() || expected.contains(nullptr) || !expected.insert(this).second)
        return refuse("invalid or duplicate worker in roster");

    // Destroy the lock before the guard on every failed return, including
    // allocation failure after only some of the interrupts were queued.
    ForkPause pause;
    std::unique_lock lock(shared_->stop_lock);
    if (shared_->stopping || shared_->pause_id) return refuse("process stopping or another pause active");
    if (shared_->running.size() > expected.size()) return refuse("extra guest contexts running");
    for (const auto& [ctx, entry] : shared_->running) {
        if (!entry.outer_run || entry.count != 1) return refuse("registered callback or nested run");
        if (entry.probe) return refuse("worker has not drained an expired pause request");
        if (!expected.erase(entry.engine) || (ctx == caller) != (entry.engine == this))
            return refuse("registered guest does not match roster");
    }
    if (expected.contains(this)) return refuse("calling run not registered");
    // Only a freshly created pthread may still be on its way into run().
    // The original main run must already be registered if a pthread forks.
    if (std::ranges::any_of(expected, [](const auto* peer) { return peer->main_; }))
        return refuse("main peer not registered");
    // pthread_create can return before the worker enters run(). Account for
    // those workers now. Only their first outer runs may join this roster.
    shared_->starting = std::move(expected);
    pause.shared_ = shared_;
    pause.id_ = ++shared_->next_pause;
    shared_->remaining = workers.size();
    shared_->held = false;
    shared_->cancelled = nullptr;
    shared_->pause_id = pause.id_;
    starting = shared_->starting.size();
    for (auto& [ctx, entry] : shared_->running) {
        if (ctx == caller) continue;
        if (Clock::now() >= deadline) return refuse("deadline while queueing worker requests");
        entry.request_pause(*ctx, shared_);
    }
    shared_->pause_ready.wait_until(lock, deadline, [&] {
        return shared_->cancelled || shared_->remaining == 0;
    });
    starting = shared_->starting.size();
    parked = workers.size() - shared_->remaining;
    if (shared_->cancelled) return refuse(shared_->cancelled);
    if (shared_->remaining) return refuse(starting ? "deadline waiting for worker registration" :
                                                   "deadline waiting for worker safe points");
    if (Clock::now() >= deadline) return refuse("collector missed deadline after all workers parked");
    shared_->held = true;
    return pause;
}

bool FxEngine::enter_guest(void* guest_context, bool from_run) {
    auto* ctx = static_cast<fx::GuestContext*>(guest_context);
    // The owning thread cannot leave the outer frame while a callback
    // runs. Its registration already covers stop interrupts, including a
    // stop racing this load. Every frame still blocks a fork at depth > 1.
    if (depth_ && stack_->outer_context == ctx) {
        if (shared_->stopping.load()) return false;
        if (shared_->pause_id.load(std::memory_order_relaxed)) {
            std::lock_guard lock(shared_->stop_lock);
            if (shared_->stopping.load()) return false;
            shared_->check_pause_entry();
        }
        ++depth_;
        return true;
    }
    std::lock_guard lock(shared_->stop_lock);
    if (shared_->stopping.load()) return false;
    const bool outer_run = from_run && !depth_ && !ctx->nesting;
    const bool joining = shared_->pause_id && outer_run && !main_ && !shared_->cancelled &&
                         !shared_->running.contains(ctx) && shared_->starting.contains(this);
    if (!joining) shared_->check_pause_entry();
    auto& entry = shared_->running[ctx];
    if (!entry.count) {
        entry.engine = this;
        entry.outer_run = outer_run;
    }
    ++entry.count;
    if (!depth_) stack_->outer_context = ctx;
    ++depth_;
    if (joining) {
        shared_->starting.erase(this);
        // The dispatcher handles this after stack setup and before the
        // first guest instruction. A failed enqueue cancels the fork only.
        try { entry.request_pause(*ctx, shared_); }
        catch (...) { shared_->cancel_pause("failed to queue a starting worker's pause"); }
    }
    return true;
}

void FxEngine::leave_guest(void* guest_context) noexcept {
    auto* ctx = static_cast<fx::GuestContext*>(guest_context);
    if (depth_ > 1 && stack_->outer_context == ctx) {
        --depth_;
        return;
    }
    std::lock_guard lock(shared_->stop_lock);
    shared_->cancel_pause("guest run ended during collection");
    if (const auto found = shared_->running.find(ctx); found != shared_->running.end() && --found->second.count == 0)
        shared_->running.erase(found);
    --depth_;
    if (!depth_) stack_->outer_context = nullptr;
}

void FxEngine::request_stop(std::uint32_t status) {
    std::function<void(std::uint32_t)> observer;
    {
        std::lock_guard lock(shared_->stop_lock);
        if (shared_->stopping.exchange(true)) return;
        shared_->cancel_pause("process stopping");
        shared_->stop_status = status;
        observer = shared_->stop_observer;
    }
    // The personality records the exit status before any thread sees the stop.
    if (observer) observer(status);
    std::lock_guard lock(shared_->stop_lock);
    const auto generation = shared_->stop_generation;
    auto* shared = shared_.get();
    // Every thread inside guest code, the caller included: a caller that
    // returns into guest code (exit() below a host frame) stops there too.
    for (const auto& [ctx, entry] : shared_->running) {
        static_cast<void>(entry);
        fx::request_interrupt(*ctx, [shared, generation](fx::GuestContext&) {
            if (shared->stopping.load() && shared->stop_generation == generation) throw ThreadUnwind{};
        });
    }
}

bool FxEngine::stop_requested() const noexcept { return shared_->stopping.load(); }

std::optional<FxEngine::Termination> FxEngine::termination() const {
    std::lock_guard lock(shared_->stop_lock);
    return shared_->termination;
}

void FxEngine::set_stop_observer(std::function<void(std::uint32_t)> observer) {
    std::lock_guard lock(shared_->stop_lock);
    shared_->stop_observer = std::move(observer);
}

void FxEngine::record_termination(int signal, std::uint32_t status, const std::string& reason) {
    {
        std::lock_guard lock(shared_->stop_lock);
        // Once the process stops (_exit, an earlier fatal signal) its status is
        // settled: on Darwin no thread runs after _exit, so a later fault on a
        // thread still on its way to the stop does not change it.
        if (!shared_->termination && !shared_->stopping.load())
            shared_->termination = Termination{status, signal, reason, state_.pc, state_.x[30], state_.x[29], main_};
    }
    request_stop(status);
}

void FxEngine::unwind_current_thread(bool) {
    if (t_current && t_current->depth_ > 0) throw ThreadUnwind{};
}

void FxEngine::force_exit(std::uint32_t status, std::string_view diagnostic) {
    std::cout.flush();
    if (!diagnostic.empty()) {
        std::cerr.write(diagnostic.data(), static_cast<std::streamsize>(diagnostic.size()));
        std::cerr << std::endl;
    }
    std::cerr.flush();
    std::fflush(nullptr);
    print_runtime_statistics();
    fx::runtime_prepare_exit();   // stops the preloader before the cache flush, as fx's loader does
    fx::cache_flush();
    fx::runtime_profile_flush();
    // Darwin ends every thread at exit; threads still blocked in host calls
    // cannot be joined, so the host process ends without running its exit code.
    fx::host::terminate_process(status);
    std::abort();
}

void FxEngine::set_initial_register(unsigned index, std::uint64_t value) {
    if (index >= 31) throw std::out_of_range("initial register index");
    state_.x[index] = value;
}

void FxEngine::set_initial_vector(unsigned index, std::array<std::uint64_t, 2> value) {
    if (index >= 32) throw std::out_of_range("initial vector register index");
    state_.v[index] = value;
}

void FxEngine::set_initial_stack_pointer(std::uint64_t value) {
    state_.sp = value;
    initial_sp_set_ = true;
}

void FxEngine::set_supervisor_call_handler(SupervisorCallHandler handler) {
    shared_->supervisor = std::move(handler);
}

// fx counts per process, so only the main engine reports (workers add zero):
// native blocks = translated regions, fallback = interpreted instructions.
JitStats FxEngine::jit_stats(std::size_t) const {
    JitStats stats{};
    if (!main_) return stats;
    const auto runtime = fx::runtime_stats();
    stats.native_blocks = runtime.translations;
    stats.compiled_blocks = runtime.translations;
    stats.native_guest_instructions = runtime.jit_guest_instructions;
    stats.fallback_instructions = runtime.interpreted;
    return stats;
}

void FxEngine::resize_stack(std::uint64_t size) {
    if (stack_ready_) throw std::runtime_error("alchemy-fx: stack already allocated");
    stack_size_ = size;
}

void FxEngine::set_default_worker_stack_size(std::uint64_t size) { shared_->default_worker_stack = size; }
std::uint64_t FxEngine::default_worker_stack_size() const noexcept { return shared_->default_worker_stack; }
FxEngine* FxEngine::current() noexcept { return t_current; }

std::unique_ptr<FxEngine> FxEngine::fork_thread(std::uint64_t entry, std::uint64_t argument,
                                                std::uint64_t stack_size, std::uint64_t borrowed_stack_top) {
    auto worker = std::unique_ptr<FxEngine>(new FxEngine(shared_, entry, argument, stack_size));
    if (borrowed_stack_top) {
        if (!stack_size || stack_size >= borrowed_stack_top || (borrowed_stack_top & 15))
            throw std::invalid_argument("invalid caller-provided guest stack");
        // This memory is already registered as a normal guest mapping. Leave
        // allocation null so the runtime won't grow a guard or free the range.
        auto& stack = worker->stack_->stack;
        stack.base = borrowed_stack_top;
        stack.size = stack_size;
        stack.guard_end = stack.limit = borrowed_stack_top - stack_size;
        worker->state_.sp = stack.base;
        worker->stack_ready_ = true;
    }
    return worker;
}

RunResult FxEngine::run(std::uint64_t) {
    if (stack_->fork_state == Stack::ForkState::prepared)
        throw std::logic_error("alchemy-fx: cannot run without restoring fork registers");
    ActiveEngine active(this);
    const bool outermost = depth_ == 0;
    auto& ctx = fx::ensure_thread_context();
    if (!enter_guest(&ctx, true)) {
        // The process is stopping: this thread runs no guest code.
        if (!outermost) throw ThreadUnwind{};
        return {shared_->stop_status.load(), 0};
    }
    const ScopeExit leave{[&]() noexcept {
        if (outermost) in_main_run_ = false;
        leave_guest(&ctx);
    }};
    // Keep stack allocation, switching and restoration inside the registered
    // interval so a rejected entry cannot mutate the guest memory map.
    enter_thread();
    const ScopeExit restore_stack{[&]() noexcept { if (outermost) leave_thread(); }};
    if (outermost) in_main_run_ = true;
    store_state(state_, ctx);
    std::uint32_t exit_code = 0;
    try {
        if (stack_->fork_state == Stack::ForkState::armed) {
            stack_->fork_state = Stack::ForkState::resumed;
            fx::resume_guest_prepared(ctx, state_.pc);
        } else {
            fx::call_guest_prepared(ctx, state_.pc);
        }
        load_state(state_, ctx);
        state_.pc = fx::kReturnToHostPc;
        exit_code = static_cast<std::uint32_t>(state_.x[0]);
    } catch (const GuestExit& exit) {
        exit_code = exit.code;
    } catch (const ThreadUnwind&) {
        // Process stop at a safe point, or pthread_exit below a host frame
        // (the thread's exit value is already recorded by the personality).
        if (!outermost) throw;
        exit_code = shared_->stopping.load() ? shared_->stop_status.load() : static_cast<std::uint32_t>(state_.x[0]);
    }
    return {exit_code, 0};
}

void FxEngine::set_thread_pointer(std::uint64_t value) { fx::ensure_thread_context().tpidr_el0 = value; }
void FxEngine::set_thread_readonly_pointer(std::uint64_t value) { fx::ensure_thread_context().tpidrro_el0 = value; }
void FxEngine::register_explicit_flush_code(std::uint64_t base, std::uint64_t size) {
    if (size == 0) return;
    const auto end = base + size < base ? ~std::uint64_t{0} : base + size;
    {
        std::lock_guard lock(shared_->explicit_flush_lock);
        shared_->map_jit_ranges.emplace_back(base, end);
    }
    if (shared_->explicit_flush_active.load(std::memory_order_acquire))
        fx::register_explicit_flush_code_memory(base, size);
}
void FxEngine::unregister_explicit_flush_code(std::uint64_t base, std::uint64_t size) {
    if (size == 0) return;
    const auto end = base + size < base ? ~std::uint64_t{0} : base + size;
    {
        std::lock_guard lock(shared_->explicit_flush_lock);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> kept;
        kept.reserve(shared_->map_jit_ranges.size());
        for (const auto& r : shared_->map_jit_ranges) {
            if (r.second <= base || r.first >= end) { kept.push_back(r); continue; }
            if (r.first < base) kept.emplace_back(r.first, base);
            if (r.second > end) kept.emplace_back(end, r.second);
        }
        shared_->map_jit_ranges = std::move(kept);
    }
    fx::unregister_explicit_flush_code_memory(base, size);
}

std::uint64_t FxEngine::invoke_callback(std::uint64_t address, std::uint64_t argument) {
    return invoke_callback(address, std::span(&argument, 1));
}

std::uint64_t FxEngine::invoke_callback(std::uint64_t address, std::span<const std::uint64_t> arguments) {
    if (arguments.size() > 8) throw std::runtime_error("guest callback has too many register arguments");
    ActiveEngine active(this);
    const bool outermost = depth_ == 0;
    auto& ctx = fx::ensure_thread_context();
    if (!enter_guest(&ctx)) {
        // The process is stopping. Inside guest execution the thread unwinds;
        // host-initiated callbacks (initializers, TSD destructors of a
        // stopped thread) do not run, as on Darwin where exit ends them.
        if (!outermost) throw ThreadUnwind{};
        return 0;
    }
    const ScopeExit leave{[&]() noexcept { leave_guest(&ctx); }};
    enter_thread();
    const ScopeExit restore_stack{[&]() noexcept { if (outermost) leave_thread(); }};
    const auto saved = state_;
    return call_registers(ctx, address, arguments, saved, outermost);
}

FxEngine::RepeatedCallback::RepeatedCallback(FxEngine& engine, std::uint64_t address)
    : engine_(engine), address_(address) {
    if (t_current == &engine && engine.depth_) {
        context_ = &fx::ensure_thread_context();
        saved_ = engine.state_;
    }
}

std::uint64_t FxEngine::RepeatedCallback::operator()(std::span<const std::uint64_t> arguments) const {
    if (!context_ || t_current != &engine_ || engine_.stack_->outer_context != context_)
        return engine_.invoke_callback(address_, arguments);
    if (arguments.size() > 8) throw std::runtime_error("guest callback has too many register arguments");
    if (!engine_.enter_guest(context_)) throw ThreadUnwind{};
    const ScopeExit leave{[&]() noexcept { engine_.leave_guest(context_); }};
    return engine_.call_registers(*context_, address_, arguments, saved_, false);
}

std::uint64_t FxEngine::call_registers(fx::GuestContext& ctx, std::uint64_t address,
                                      std::span<const std::uint64_t> arguments, const CpuState& saved, bool outermost) {
    const auto outer_sp = ctx.x[31];
    // A restored child can run pthread_atfork handlers before run() has
    // loaded the inherited guest registers and floating-point environment.
    if (outermost && stack_->fork_state == Stack::ForkState::armed) store_state(saved, ctx);
    const ScopeExit restore{[&]() noexcept {
        ctx.x[31] = outer_sp;
        state_ = saved;
    }};
    // Like the reference engine: below the current guest SP, past its red zone.
    ctx.x[31] = (state_.sp - 256) & ~15ULL;
    for (std::size_t i = 0; i < arguments.size(); ++i) ctx.x[i] = arguments[i];
    try {
        fx::call_guest_prepared(ctx, address);
        return ctx.x[0];
    } catch (const GuestExit&) {
        return state_.x[0];
    } catch (const ThreadUnwind&) {
        if (!outermost) throw;
        return 0;
    }
}

alchemy::CallResult FxEngine::invoke_callback_regs(std::uint64_t address, const alchemy::CallRegs& registers) {
    constexpr std::size_t kMaximumStackArguments = 64 * 1024;
    if (registers.stack.size() > kMaximumStackArguments)
        throw std::runtime_error("guest callback stack arguments exceed 64 KiB");
    ActiveEngine active(this);
    const bool outermost = depth_ == 0;
    auto& ctx = fx::ensure_thread_context();
    alchemy::CallResult result{};
    result.complete = true;
    if (!enter_guest(&ctx)) {
        // As invoke_callback: unwind inside guest execution, else do not run.
        if (!outermost) throw ThreadUnwind{};
        return result;
    }
    const ScopeExit leave{[&]() noexcept { leave_guest(&ctx); }};
    enter_thread();
    const ScopeExit restore_stack{[&]() noexcept { if (outermost) leave_thread(); }};
    const auto saved = state_;
    const auto outer_sp = ctx.x[31];
    const ScopeExit restore{[&]() noexcept {
        ctx.x[31] = outer_sp;
        state_ = saved;
    }};
    // Like invoke_callback, below the current guest SP past its red zone; the
    // stack arguments start at the new SP.
    const auto stack_bytes = align_up(registers.stack.size(), 16);
    const auto sp = ((state_.sp - 256) & ~15ULL) - stack_bytes;
    if (!registers.stack.empty()) write_bytes(sp, registers.stack);
    ctx.x[31] = sp;
    for (std::size_t i = 0; i < registers.x.size(); ++i) ctx.x[i] = registers.x[i];
    ctx.x[8] = registers.indirect_result;
    for (std::size_t i = 0; i < registers.v.size(); ++i) {
        ctx.v[i][0] = registers.v[i][0];
        ctx.v[i][1] = registers.v[i][1];
    }
    try {
        fx::call_guest_prepared(ctx, address);
        result.x0 = ctx.x[0];
        result.x1 = ctx.x[1];
        for (std::size_t i = 0; i < result.v.size(); ++i) result.v[i] = {ctx.v[i][0], ctx.v[i][1]};
        return result;
    } catch (const GuestExit&) {
        result.x0 = state_.x[0];
        return result;
    } catch (const ThreadUnwind&) {
        if (!outermost) throw;
        return result;
    }
}

std::uint64_t FxEngine::register_guest_call(GuestCallHandler handler) {
    if (!handler) throw std::runtime_error("synthetic guest call handler is empty");
    std::unique_lock lock(shared_->call_lock);
    if (shared_->next_call == kMaximumGuestCalls - 2)   // the top two slots belong to the fault filter
        throw std::runtime_error("synthetic guest call address space exhausted");
    const auto index = shared_->next_call;
    shared_->publish_call(index, std::move(handler));
    ++shared_->next_call;
    // The native entry comes with the first call (install_native_entry).
    return kGuestCallBase + index * kGuestCallStride;
}

// ---- leaf fast paths ----------------------------------------------------------
// libSystem's pure memory/string functions, run on the guest registers by a
// leaf entry (fx::register_host_leaf): no adapter, FP handoff, CpuState
// copies, handler chain or perf frame. They do exactly what their handlers
// (darwin/libsystem/services.cpp) do when no guest byte faults, including
// x1 = 0 (DarwinServices::Impl::install) and x0 untouched by bzero/bcopy.
// Anything else -- a fault, a string longer than the handler's limit --
// declines (changing nothing), and
// the call runs the handler from the start through host_callback, which
// faults or fails exactly as before. A copy or fill that faulted part-way is
// then redone; the call faults anyway. ___chkstk_darwin (darwin/libsystem/
// misc/support.cpp), called by every function with a large frame, returns at
// once when the probed range is inside the thread's guest stack.
namespace {
enum Leaf : std::uint8_t {
    kLeafNone, kLeafMemcpy, kLeafBcopy, kLeafMemset, kLeafBzero, kLeafMemcmp, kLeafStrlen, kLeafStackProbe, kLeafCustom,
    // Runtime & MAP_JIT maintenance leaves (skip invoke_synthetic + FP handoff).
    kLeafSchedYield, kLeafJitWriteProtect, kLeafJitWriteProtectSupported,
    kLeafIcacheInvalidate, kLeafClearCache, kLeafDcacheFlush,
    // libm FP leaves (run directly on GuestContext::v when FPCR has default RN,
    // no FZ, no FP traps enabled, and inputs/results stay in-domain & normal;
    // any edge case declines cleanly to numeric_math.cpp's FloatingEnvironment).
    kLeafSincosfStret, kLeafSincosStret,
    kLeafSinf, kLeafSin, kLeafCosf, kLeafCos, kLeafTanf, kLeafTan,
    kLeafAsinf, kLeafAsin, kLeafAcosf, kLeafAcos, kLeafAtanf, kLeafAtan,
    kLeafExpf, kLeafExp, kLeafExp2f, kLeafExp2,
    kLeafLogf, kLeafLog, kLeafLog2f, kLeafLog2, kLeafLog10f, kLeafLog10,
    kLeafSqrtf, kLeafSqrt,
    kLeafFloorf, kLeafFloor, kLeafCeilf, kLeafCeil,
    kLeafTruncf, kLeafTrunc, kLeafRoundf, kLeafRound, kLeafFabsf, kLeafFabs,
    kLeafAtan2f, kLeafAtan2, kLeafPowf, kLeafPow,
    kLeafFmodf, kLeafFmod, kLeafHypotf, kLeafHypot, kLeafCopysignf, kLeafCopysign,
};

constexpr std::size_t kLeafStringLimit = std::size_t{1} << 20;   // = services' string_limit
// Non-default rounding mode (23:22), FZ (24), or any FP exception trap enable (15, 12..8).
constexpr std::uint32_t kNonDefaultFpcrMask = 0x01c09f00u;

// ALCHEMY_FX_STACK_PROBE_LEAF=0: ___chkstk_darwin always runs its handler (A/B measurement).
bool stack_probe_leaf() {
    static const bool on = [] {
        char value[8]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_STACK_PROBE_LEAF", value, sizeof(value));
        return !(length == 1 && value[0] == '0');
    }();
    return on;
}

// ALCHEMY_FX_MATH_LEAF=0: libm calls always run numeric_math.cpp's handler (A/B measurement).
bool math_leaf() {
    static const bool on = [] {
        char value[8]{};
        const auto length = fx::host::get_env("ALCHEMY_FX_MATH_LEAF", value, sizeof(value));
        return !(length == 1 && value[0] == '0');
    }();
    return on;
}

template <typename R>
R fp_arg(const fx::GuestContext& ctx, unsigned index) noexcept {
    if constexpr (sizeof(R) == 4) return std::bit_cast<float>(static_cast<std::uint32_t>(ctx.v[index][0]));
    else return std::bit_cast<double>(ctx.v[index][0]);
}

template <typename R>
void fp_ret(fx::GuestContext& ctx, R value, unsigned index = 0) noexcept {
    if constexpr (sizeof(R) == 4) ctx.v[index][0] = std::bit_cast<std::uint32_t>(value);
    else ctx.v[index][0] = std::bit_cast<std::uint64_t>(value);
    ctx.v[index][1] = 0;
}

template <typename R>
bool is_finite_fast(R value) noexcept {
    if constexpr (sizeof(R) == 4)
        return (std::bit_cast<std::uint32_t>(value) & 0x7f800000u) != 0x7f800000u;
    else
        return (std::bit_cast<std::uint64_t>(value) & 0x7ff0000000000000ull) != 0x7ff0000000000000ull;
}

template <typename R>
bool is_normal_fast(R value) noexcept {
    if constexpr (sizeof(R) == 4) {
        const auto a = std::bit_cast<std::uint32_t>(value) & 0x7fffffffu;
        return a >= 0x00800000u && a < 0x7f800000u;
    } else {
        const auto a = std::bit_cast<std::uint64_t>(value) & 0x7fffffffffffffffull;
        return a >= 0x0010000000000000ull && a < 0x7ff0000000000000ull;
    }
}

template <typename R>
bool safe_normal_or_zero(R value) noexcept {
    if constexpr (sizeof(R) == 4) {
        const auto a = std::bit_cast<std::uint32_t>(value) & 0x7fffffffu;
        return a == 0 || (a >= 0x00800000u && a < 0x7f800000u);
    } else {
        const auto a = std::bit_cast<std::uint64_t>(value) & 0x7fffffffffffffffull;
        return a == 0 || (a >= 0x0010000000000000ull && a < 0x7ff0000000000000ull);
    }
}

template <typename R>
bool signbit_fast(R value) noexcept {
    if constexpr (sizeof(R) == 4) return (std::bit_cast<std::uint32_t>(value) >> 31) != 0;
    else return (std::bit_cast<std::uint64_t>(value) >> 63) != 0;
}

#if defined(_MSC_VER)
#define ALCHEMY_FORCEINLINE __forceinline
#else
#define ALCHEMY_FORCEINLINE __attribute__((always_inline)) inline
#endif

// Single-precision trig/inverse-trig fast paths computed in IEEE double
// precision (error < 1e-11 -> correctly rounded to <= 0.501 ULP in binary32),
// avoiding slow ucrtbase.dll DLL calls, double range reductions, and branch
// mispredictions on random inputs in ___sincosf_stret / sinf / cosf / atan2f /
// acosf / asinf / atanf. True leaf functions (zero CRT calls on the fast path).
struct SincosfResult {
    float s;
    float c;
    bool ok;
};

ALCHEMY_FORCEINLINE SincosfResult fast_sincosf_core(float xf) noexcept {
    const std::uint32_t abits = std::bit_cast<std::uint32_t>(xf) & 0x7fffffffu;
    if (abits == 0u) return {xf, 1.0f, true};   // preserve -0.0f
    // Decline |xf| < 2^-27 (so Estrin r^8 never underflows double and raises
    // spurious FE_UNDERFLOW on tiny normals like 0x1p-126) or |xf| > 1e6.
    if (abits - 0x32000000u > 0x49742400u - 0x32000000u) return {0.0f, 0.0f, false};
    const double x = static_cast<double>(xf);
    // 3-part Cody-Waite split of pi/2: top two parts have 20 trailing zero
    // mantissa bits so kd * kPi2_1 and kd * kPi2_2 are exact for all |k| < 2^20.
    constexpr double kInvPiOver2 = 0.636619772367581343075535053490057448;
    constexpr double kPi2_1 = 1.57079632673412561417e+00;   // 0x3ff921fb54400000
    constexpr double kPi2_2 = 6.07710050630396597660e-11;   // 0x3dd0b4611a600000
    constexpr double kPi2_3 = 2.02226624879595063154e-21;   // 0x3ba3198a2e037073
#if defined(_M_X64) || defined(__x86_64__)
    const int k = _mm_cvtsd_si32(_mm_set_sd(x * kInvPiOver2));
    const double kd = static_cast<double>(k);
    const double r = ((x - kd * kPi2_1) - kd * kPi2_2) - kd * kPi2_3;
    // Packed 2-wide SSE2 Estrin evaluation: lane 0 = sin(r), lane 1 = cos(r),
    // followed by branchless quadrant swap and sign flip.
    const __m128d vr2 = _mm_set1_pd(r * r);
    const __m128d vr4 = _mm_mul_pd(vr2, vr2);
    const __m128d vr8 = _mm_mul_pd(vr4, vr4);
    const __m128d a = _mm_add_pd(_mm_set_pd(-5.00000000000000000000e-01, -1.66666666666666657415e-01),
                                 _mm_mul_pd(vr2, _mm_set_pd(4.16666666666666643537e-02, 8.33333333333333321769e-03)));
    const __m128d b = _mm_add_pd(_mm_set_pd(-1.38888888888888894190e-03, -1.98412698412698412525e-04),
                                 _mm_mul_pd(vr2, _mm_set_pd(2.48015873015873015657e-05, 2.75573192239858925106e-06)));
    const __m128d c = _mm_mul_pd(vr8, _mm_set_pd(-2.75573192239858882745e-07, -2.50521083854417202247e-08));
    const __m128d poly = _mm_add_pd(_mm_add_pd(a, _mm_mul_pd(vr4, b)), c);
    const __m128d base = _mm_set_pd(1.0, r);
    const __m128d vsc = _mm_add_pd(base, _mm_mul_pd(_mm_mul_pd(base, vr2), poly));   // [lo=sn, hi=cs]
    const auto ku = static_cast<unsigned>(k);
    const __m128d vswapped = _mm_shuffle_pd(vsc, vsc, 1);   // [lo=cs, hi=sn]
    const __m128d odd_mask = _mm_castsi128_pd(_mm_set1_epi64x(-static_cast<std::int64_t>(ku & 1u)));
    const __m128d vmag = _mm_or_pd(_mm_and_pd(odd_mask, vswapped), _mm_andnot_pd(odd_mask, vsc));
    const auto s_sign = static_cast<std::int64_t>(static_cast<std::uint64_t>(ku & 2u) << 62);
    const auto c_sign = static_cast<std::int64_t>(static_cast<std::uint64_t>((ku + 1u) & 2u) << 62);
    const __m128d vsign = _mm_castsi128_pd(_mm_set_epi64x(c_sign, s_sign));
    const __m128 vf = _mm_cvtpd_ps(_mm_xor_pd(vmag, vsign));
    const auto bits = static_cast<std::uint64_t>(_mm_cvtsi128_si64(_mm_castps_si128(vf)));
    return {std::bit_cast<float>(static_cast<std::uint32_t>(bits)),
            std::bit_cast<float>(static_cast<std::uint32_t>(bits >> 32)), true};
#else
    const double kd = std::rint(x * kInvPiOver2);
    const auto k = static_cast<int>(kd);
    const double r = ((x - kd * kPi2_1) - kd * kPi2_2) - kd * kPi2_3;
    const double r2 = r * r, r4 = r2 * r2, r8 = r4 * r4;
    const double sn = r + (r * r2) * ((-1.66666666666666657415e-01 + r2 * 8.33333333333333321769e-03) +
                                      r4 * (-1.98412698412698412525e-04 + r2 * 2.75573192239858925106e-06) +
                                      r8 * (-2.50521083854417202247e-08));
    const double cs = 1.0 + r2 * ((-5.00000000000000000000e-01 + r2 * 4.16666666666666643537e-02) +
                                  r4 * (-1.38888888888888894190e-03 + r2 * 2.48015873015873015657e-05) +
                                  r8 * (-2.75573192239858882745e-07));
    double s = sn, c = cs;
    switch (static_cast<unsigned>(k) & 3u) {
    case 0: break;
    case 1: s = cs; c = -sn; break;
    case 2: s = -sn; c = -cs; break;
    default: s = -cs; c = sn; break;
    }
    return {static_cast<float>(s), static_cast<float>(c), true};
#endif
}

// atan(z) for z in [0, 1] in double precision (error < 2e-11), branchless Estrin.
ALCHEMY_FORCEINLINE double fast_atan_unit(double z) noexcept {
    constexpr double kTanPi12 = 0.26794919243112270647;   // 2 - sqrt(3)
    constexpr double kSqrt3 = 1.73205080756887729353;
    constexpr double kPi6 = 0.52359877559829887308;
    constexpr double kPi4 = 0.78539816339744830962;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128d vz = _mm_set_sd(z);
    const __m128d m1 = _mm_cmpgt_sd(vz, _mm_set_sd(kTanPi12));
    const __m128d m2 = _mm_cmpgt_sd(vz, _mm_set_sd(0.66));
    const __m128d vone = _mm_set_sd(1.0);
    const __m128d vs3 = _mm_set_sd(kSqrt3);
    const __m128d n1 = _mm_sub_sd(_mm_mul_sd(vz, vs3), vone);
    const __m128d d1 = _mm_add_sd(vz, vs3);
    const __m128d n2 = _mm_sub_sd(vz, vone);
    const __m128d d2 = _mm_add_sd(vz, vone);
    const __m128d num01 = _mm_or_pd(_mm_and_pd(m1, n1), _mm_andnot_pd(m1, vz));
    const __m128d den01 = _mm_or_pd(_mm_and_pd(m1, d1), _mm_andnot_pd(m1, vone));
    const __m128d off01 = _mm_and_pd(m1, _mm_set_sd(kPi6));
    const __m128d num = _mm_or_pd(_mm_and_pd(m2, n2), _mm_andnot_pd(m2, num01));
    const __m128d den = _mm_or_pd(_mm_and_pd(m2, d2), _mm_andnot_pd(m2, den01));
    const double off = _mm_cvtsd_f64(_mm_or_pd(_mm_and_pd(m2, _mm_set_sd(kPi4)), _mm_andnot_pd(m2, off01)));
    const double t = _mm_cvtsd_f64(_mm_div_sd(num, den));
#else
    double t = z;
    double off = 0.0;
    if (z > 0.66) {
        t = (z - 1.0) / (z + 1.0);
        off = kPi4;
    } else if (z > kTanPi12) {
        t = (z * kSqrt3 - 1.0) / (z + kSqrt3);
        off = kPi6;
    }
#endif
    // |t| <= 0.26795 -> degree-15 Taylor has max error < 2e-11 (3-level Estrin).
    const double u = t * t;
    const double u2 = u * u;
    const double u4 = u2 * u2;
    const double p0 = (-1.0 / 3.0) + u * (1.0 / 5.0);
    const double p1 = (-1.0 / 7.0) + u * (1.0 / 9.0);
    const double p2 = (-1.0 / 11.0) + u * (1.0 / 13.0);
    const double poly = (p0 + u2 * p1) + u4 * (p2 + u2 * (-1.0 / 15.0));
    return off + t + (t * u) * poly;
}

ALCHEMY_FORCEINLINE bool fast_atanf_core(float xf, float& out) noexcept {
    const std::uint32_t abits = std::bit_cast<std::uint32_t>(xf) & 0x7fffffffu;
    if (abits == 0u) {
        out = xf;
        return true;
    }
    // Keep |xf| in [2^-27, 2^27] so Estrin u^4 never underflows double.
    if (abits - 0x32000000u > 0x4d000000u - 0x32000000u) return false;
    const double ax = std::fabs(static_cast<double>(xf));
    constexpr double kPi2 = 1.57079632679489661923;
    const double a = ax <= 1.0 ? fast_atan_unit(ax) : (kPi2 - fast_atan_unit(1.0 / ax));
    out = static_cast<float>(signbit_fast(xf) ? -a : a);
    return true;
}

ALCHEMY_FORCEINLINE bool fast_atan2f_core(float yf, float xf, float& out) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kPi2 = 1.57079632679489661923;
    if (yf == 0.0f) {
        out = signbit_fast(xf) ? (signbit_fast(yf) ? static_cast<float>(-kPi) : static_cast<float>(kPi)) : yf;
        return true;
    }
    if (xf == 0.0f) {
        out = signbit_fast(yf) ? static_cast<float>(-kPi2) : static_cast<float>(kPi2);
        return true;
    }
#if defined(_M_X64) || defined(__x86_64__)
    const __m128d vsign = _mm_set_sd(-0.0);
    const __m128d vy = _mm_set_sd(static_cast<double>(yf));
    const __m128d vx = _mm_set_sd(static_cast<double>(xf));
    const __m128d vay = _mm_andnot_pd(vsign, vy);
    const __m128d vax = _mm_andnot_pd(vsign, vx);
    const __m128d vswap = _mm_cmpgt_sd(vay, vax);
    const double z = _mm_cvtsd_f64(_mm_div_sd(_mm_min_sd(vay, vax), _mm_max_sd(vay, vax)));
    if (z < 0x1p-30) return false;   // avoid Estrin u^4 double underflow on extreme ratios
    const __m128d va0 = _mm_set_sd(fast_atan_unit(z));
    const __m128d va1 = _mm_or_pd(_mm_and_pd(vswap, _mm_sub_sd(_mm_set_sd(kPi2), va0)), _mm_andnot_pd(vswap, va0));
    const __m128d vxneg = _mm_cmplt_sd(vx, _mm_setzero_pd());
    const __m128d va2 = _mm_or_pd(_mm_and_pd(vxneg, _mm_sub_sd(_mm_set_sd(kPi), va1)), _mm_andnot_pd(vxneg, va1));
    const __m128d vres = _mm_xor_pd(va2, _mm_and_pd(vy, vsign));
    out = static_cast<float>(_mm_cvtsd_f64(vres));
    return true;
#else
    const double ay = std::fabs(static_cast<double>(yf));
    const double ax = std::fabs(static_cast<double>(xf));
    const double z = ay <= ax ? (ay / ax) : (ax / ay);
    if (z < 0x1p-30) return false;
    double a = ay <= ax ? fast_atan_unit(z) : (kPi2 - fast_atan_unit(z));
    if (xf < 0.0f) a = kPi - a;
    out = static_cast<float>(yf < 0.0f ? -a : a);
    return true;
#endif
}

// asin(u) for u in [0, 0.5] in double precision (error < 5e-11), division-free
// packed SSE2 Estrin evaluation of the degree-25 Taylor series.
ALCHEMY_FORCEINLINE double fast_asin_half(double u) noexcept {
    constexpr double a1 = 1.0 / 6.0;
    constexpr double a2 = 3.0 / 40.0;
    constexpr double a3 = 5.0 / 112.0;
    constexpr double a4 = 35.0 / 1152.0;
    constexpr double a5 = 63.0 / 2816.0;
    constexpr double a6 = 231.0 / 13312.0;
    constexpr double a7 = 143.0 / 10240.0;
    constexpr double a8 = 6435.0 / 557056.0;
    constexpr double a9 = 12155.0 / 1245184.0;
    constexpr double a10 = 46189.0 / 5505024.0;
    constexpr double a11 = 88179.0 / 12058624.0;
    constexpr double a12 = 676039.0 / 104857600.0;
    const double w = u * u;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128d vw2 = _mm_set1_pd(w * w);
    const __m128d vw4 = _mm_mul_pd(vw2, vw2);
    const __m128d vw8 = _mm_mul_pd(vw4, vw4);
    const __m128d p0 = _mm_add_pd(_mm_set_pd(a2, a1), _mm_mul_pd(vw2, _mm_set_pd(a4, a3)));
    const __m128d p1 = _mm_add_pd(_mm_set_pd(a6, a5), _mm_mul_pd(vw2, _mm_set_pd(a8, a7)));
    const __m128d p2 = _mm_add_pd(_mm_set_pd(a10, a9), _mm_mul_pd(vw2, _mm_set_pd(a12, a11)));
    const __m128d vsum = _mm_add_pd(_mm_add_pd(p0, _mm_mul_pd(vw4, p1)), _mm_mul_pd(vw8, p2));
    const double poly = _mm_cvtsd_f64(vsum) + w * _mm_cvtsd_f64(_mm_unpackhi_pd(vsum, vsum));
#else
    const double w2 = w * w, w4 = w2 * w2, w8 = w4 * w4;
    const double even = (a1 + w2 * a3) + w4 * (a5 + w2 * a7) + w8 * (a9 + w2 * a11);
    const double odd = (a2 + w2 * a4) + w4 * (a6 + w2 * a8) + w8 * (a10 + w2 * a12);
    const double poly = even + w * odd;
#endif
    return u + (u * w) * poly;
}

ALCHEMY_FORCEINLINE float fast_acosf_core(float xf) noexcept {
    constexpr double kPi = 3.14159265358979323846;
    constexpr double kPi2 = 1.57079632679489661923;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128d vx = _mm_set_sd(static_cast<double>(xf));
    const __m128d vsign = _mm_set_sd(-0.0);
    const __m128d vax = _mm_andnot_pd(vsign, vx);
    const __m128d vhi = _mm_cmpgt_sd(vax, _mm_set_sd(0.5));
    const __m128d vneg = _mm_cmplt_sd(vx, _mm_setzero_pd());
    const __m128d vsqrt = _mm_sqrt_sd(_mm_setzero_pd(), _mm_mul_sd(_mm_set_sd(0.5), _mm_sub_sd(_mm_set_sd(1.0), vax)));
    const __m128d vu = _mm_or_pd(_mm_and_pd(vhi, vsqrt), _mm_andnot_pd(vhi, vax));
    const double a = fast_asin_half(_mm_cvtsd_f64(vu));
    const __m128d voff_hi = _mm_and_pd(vneg, _mm_set_sd(kPi));
    const __m128d voff = _mm_or_pd(_mm_and_pd(vhi, voff_hi), _mm_andnot_pd(vhi, _mm_set_sd(kPi2)));
    const __m128d vscale_lo = _mm_xor_pd(_mm_set_sd(-1.0), _mm_and_pd(vneg, vsign));
    const __m128d vscale_hi = _mm_xor_pd(_mm_set_sd(2.0), _mm_and_pd(vneg, vsign));
    const __m128d vscale = _mm_or_pd(_mm_and_pd(vhi, vscale_hi), _mm_andnot_pd(vhi, vscale_lo));
    return static_cast<float>(_mm_cvtsd_f64(_mm_add_sd(voff, _mm_mul_sd(vscale, _mm_set_sd(a)))));
#else
    const double x = static_cast<double>(xf);
    const double ax = std::fabs(x);
    if (ax <= 0.5) {
        const double a = fast_asin_half(ax);
        return static_cast<float>(x < 0.0 ? (kPi2 + a) : (kPi2 - a));
    }
    const double a = 2.0 * fast_asin_half(std::sqrt(0.5 * (1.0 - ax)));
    return static_cast<float>(x < 0.0 ? (kPi - a) : a);
#endif
}

ALCHEMY_FORCEINLINE float fast_asinf_core(float xf) noexcept {
    if (xf == 0.0f) return xf;   // preserve -0.0f
    constexpr double kPi2 = 1.57079632679489661923;
#if defined(_M_X64) || defined(__x86_64__)
    const __m128d vx = _mm_set_sd(static_cast<double>(xf));
    const __m128d vsign = _mm_set_sd(-0.0);
    const __m128d vax = _mm_andnot_pd(vsign, vx);
    const __m128d vhi = _mm_cmpgt_sd(vax, _mm_set_sd(0.5));
    const __m128d vsqrt = _mm_sqrt_sd(_mm_setzero_pd(), _mm_mul_sd(_mm_set_sd(0.5), _mm_sub_sd(_mm_set_sd(1.0), vax)));
    const __m128d vu = _mm_or_pd(_mm_and_pd(vhi, vsqrt), _mm_andnot_pd(vhi, vax));
    const __m128d va = _mm_set_sd(fast_asin_half(_mm_cvtsd_f64(vu)));
    const __m128d vmag_hi = _mm_sub_sd(_mm_set_sd(kPi2), _mm_add_sd(va, va));
    const __m128d vmag = _mm_or_pd(_mm_and_pd(vhi, vmag_hi), _mm_andnot_pd(vhi, va));
    return static_cast<float>(_mm_cvtsd_f64(_mm_xor_pd(vmag, _mm_and_pd(vx, vsign))));
#else
    const double ax = std::fabs(static_cast<double>(xf));
    const double mag = ax <= 0.5 ? fast_asin_half(ax) : (kPi2 - 2.0 * fast_asin_half(std::sqrt(0.5 * (1.0 - ax))));
    return static_cast<float>(signbit_fast(xf) ? -mag : mag);
#endif
}

template <typename R, R (*Fn)(R)>
FX_GENERATED_ABI bool leaf_trig(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!safe_normal_or_zero(x)) return false;
    R r;
    if constexpr (sizeof(R) == 4) {
        if constexpr (Fn == static_cast<float (*)(float)>(&std::sin)) {
            const auto sc = fast_sincosf_core(x);
            if (!sc.ok) return false;
            r = sc.s;
        } else if constexpr (Fn == static_cast<float (*)(float)>(&std::cos)) {
            const auto sc = fast_sincosf_core(x);
            if (!sc.ok) return false;
            r = sc.c;
        } else if constexpr (Fn == static_cast<float (*)(float)>(&std::atan)) {
            if (!fast_atanf_core(x, r)) return false;
        } else {
            r = Fn(x);
        }
    } else {
        if constexpr (Fn == static_cast<double (*)(double)>(&std::atan)) {
            // Some host libms signal underflow before rounding at DBL_MIN.
            // Let ieee_atan determine tininess from the guest result instead.
            if (x != 0.0 && std::fabs(x) < 0x1p-27) return false;
        }
        r = Fn(x);
    }
    if (!safe_normal_or_zero(r)) return false;
    fp_ret(ctx, r);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_sincos_stret(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!safe_normal_or_zero(x)) return false;
    R s, c;
    if constexpr (sizeof(R) == 4) {
        const auto sc = fast_sincosf_core(x);
        if (!sc.ok) return false;
        s = sc.s;
        c = sc.c;
    } else {
        s = std::sin(x);
        c = std::cos(x);
    }
    if (!safe_normal_or_zero(s) || !is_finite_fast(c)) return false;
    fp_ret(ctx, s, 0);
    fp_ret(ctx, c, 1);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_asin(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!safe_normal_or_zero(x)) return false;
    if (!(x >= R{-1} && x <= R{1})) return false;
    if constexpr (sizeof(R) == 4) {
        const std::uint32_t abits = std::bit_cast<std::uint32_t>(x) & 0x7fffffffu;
        if (abits != 0u && abits < 0x32000000u) return false;   // avoid Estrin w^8 double underflow
        fp_ret(ctx, fast_asinf_core(x));
    } else {
        fp_ret(ctx, std::asin(x));
    }
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_acos(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    if (!(x >= R{-1} && x <= R{1})) return false;
    if constexpr (sizeof(R) == 4) {
        const std::uint32_t abits = std::bit_cast<std::uint32_t>(x) & 0x7fffffffu;
        if (abits != 0u && abits < 0x32000000u) return false;   // avoid Estrin w^8 double underflow
        fp_ret(ctx, fast_acosf_core(x));
    } else {
        fp_ret(ctx, std::acos(x));
    }
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_exp(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    if constexpr (sizeof(R) == 4) { if (!(x >= -87.0f && x <= 88.0f)) return false; }
    else { if (!(x >= -708.0 && x <= 709.0)) return false; }
    fp_ret(ctx, std::exp(x));
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_exp2(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    if constexpr (sizeof(R) == 4) { if (!(x >= -125.0f && x <= 127.0f)) return false; }
    else { if (!(x >= -1021.0 && x <= 1023.0)) return false; }
    fp_ret(ctx, std::exp2(x));
    return true;
}

template <typename R, R (*Fn)(R)>
FX_GENERATED_ABI bool leaf_log(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    if (!(x > R{0})) return false;
    fp_ret(ctx, Fn(x));
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_sqrt(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    if (!(x >= R{0})) return false;
    fp_ret(ctx, std::sqrt(x));
    return true;
}

template <typename R, R (*Fn)(R)>
FX_GENERATED_ABI bool leaf_finite_unary(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0);
    if (!is_finite_fast(x)) return false;
    fp_ret(ctx, Fn(x));
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_atan2(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R y = fp_arg<R>(ctx, 0), x = fp_arg<R>(ctx, 1);
    if (!is_finite_fast(y) || !is_finite_fast(x)) return false;
    R r;
    if constexpr (sizeof(R) == 4) {
        if (!fast_atan2f_core(y, x, r)) return false;
    } else {
        r = std::atan2(y, x);
    }
    if (!safe_normal_or_zero(r) || (r == R{0} && y != R{0})) return false;
    fp_ret(ctx, r);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_pow(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0), y = fp_arg<R>(ctx, 1);
    if (!is_finite_fast(x) || !is_finite_fast(y)) return false;
    if (y == R{0} || x == R{1}) {
        fp_ret(ctx, R{1});
        return true;
    }
    if (y == R{1}) {
        fp_ret(ctx, x);
        return true;
    }
    if (x == R{0} && !signbit_fast(x) && y > R{0}) {
        fp_ret(ctx, R{0});
        return true;
    }
    if (!(x > R{0})) return false;
    const R r = std::pow(x, y);
    if (!is_normal_fast(r)) return false;
    fp_ret(ctx, r);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_fmod(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0), y = fp_arg<R>(ctx, 1);
    if (!is_finite_fast(x) || !is_finite_fast(y) || y == R{0}) return false;
    const R r = std::fmod(x, y);
    if (!safe_normal_or_zero(r)) return false;
    fp_ret(ctx, r);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_hypot(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0), y = fp_arg<R>(ctx, 1);
    if (!is_finite_fast(x) || !is_finite_fast(y)) return false;
    const R r = std::hypot(x, y);
    if (!safe_normal_or_zero(r)) return false;
    fp_ret(ctx, r);
    return true;
}

template <typename R>
FX_GENERATED_ABI bool leaf_copysign(fx::GuestContext& ctx) {
    if ((ctx.fpcr & kNonDefaultFpcrMask) != 0) return false;
    const R x = fp_arg<R>(ctx, 0), y = fp_arg<R>(ctx, 1);
    if (!is_finite_fast(x) || !is_finite_fast(y)) return false;
    fp_ret(ctx, std::copysign(x, y));
    return true;
}

template <Leaf kind>
FX_GENERATED_ABI bool leaf_call(fx::GuestContext& ctx) {
    auto& x = ctx.x;
    if constexpr (kind == kLeafStackProbe) {
        // ___chkstk_darwin probes [sp - x9, sp) and keeps every register. A
        // range inside this thread's guest stack (committed from its limit up)
        // needs no probe; anything else is the handler's (it checks the range).
        const std::uint64_t size = x[9], sp = x[31];
        return size <= sp && sp <= ctx.guest_stack_base && sp - size >= ctx.guest_stack_limit;
    } else if constexpr (kind == kLeafSchedYield) {
        std::this_thread::yield();
        x[0] = 0;
        return true;
    } else if constexpr (kind == kLeafJitWriteProtect) {
        fx::guest_jit_write_window(x[0] == 0);
        return true;
    } else if constexpr (kind == kLeafJitWriteProtectSupported) {
        x[0] = 1;
        return true;
    } else if constexpr (kind == kLeafIcacheInvalidate) {
        fx::flush_guest_code(x[0], x[1]);
        x[0] = 0;
        return true;
    } else if constexpr (kind == kLeafClearCache) {
        if (x[1] > x[0]) fx::flush_guest_code(x[0], x[1] - x[0]);
        x[0] = 0;
        return true;
    } else if constexpr (kind == kLeafDcacheFlush) {
        x[0] = 0;
        return true;
    } else {
        if constexpr (kind == kLeafMemcpy) {
            if (x[2] && !guarded_move(host(x[0]), host(x[1]), x[2])) return false;
        } else if constexpr (kind == kLeafBcopy) {
            if (x[2] && !guarded_move(host(x[1]), host(x[0]), x[2])) return false;
        } else if constexpr (kind == kLeafMemset) {
            if (x[2] && !guarded_fill(host(x[0]), static_cast<std::uint8_t>(x[1]), x[2])) return false;
        } else if constexpr (kind == kLeafBzero) {
            if (x[1] && !guarded_fill(host(x[0]), 0, x[1])) return false;
        } else if constexpr (kind == kLeafMemcmp) {
            // In place: up to the first difference (its 8-byte chunk), as a native memcmp reads.
            long long result = 0;
            if (x[2] && !guarded_compare(host(x[0]), host(x[1]), x[2], result)) return false;
            x[0] = static_cast<std::uint64_t>(result);
        } else if constexpr (kind == kLeafStrlen) {
            const auto length = guarded_length(static_cast<const std::uint8_t*>(host(x[0])), 1, kLeafStringLimit);
            if (length < 0 || static_cast<std::size_t>(length) >= kLeafStringLimit) return false;
            x[0] = static_cast<std::uint64_t>(length);
        }
        x[1] = 0;
        return true;
    }
}

FX_GENERATED_ABI bool jit_write_protect_leaf(fx::GuestContext& ctx, void* data) {
    const auto* shared = static_cast<const FxEngine::Shared*>(data);
    // First call must run FxEngine::jit_write_window to register existing MAP_JIT ranges.
    if (!shared->explicit_flush_active.load(std::memory_order_acquire)) return false;
    fx::guest_jit_write_window(ctx.x[0] == 0);
    return true;
}

FX_GENERATED_ABI bool custom_leaf_call(fx::GuestContext& ctx, void* data) {
    const auto& custom = *static_cast<const FxEngine::Shared::CustomLeaf*>(data);
    return custom.leaf(ctx.x, custom.data);
}
} // namespace

void FxEngine::set_guest_call_custom_leaf(std::uint64_t address, bool (*leaf)(std::uint64_t* x, void* data), void* data) {
    if (address < kGuestCallBase || address >= kGuestCallEnd || !leaf) return;
    std::unique_lock lock(shared_->call_lock);
    shared_->custom_leaves.insert_or_assign(address, Shared::CustomLeaf{leaf, data});
    shared_->leaf[(address - kGuestCallBase) / kGuestCallStride].store(kLeafCustom, std::memory_order_relaxed);
}

void FxEngine::set_guest_call_leaf(std::uint64_t address, std::string_view symbol) {
    if (address < kGuestCallBase || address >= kGuestCallEnd) return;
    Leaf kind = kLeafNone;
    if (symbol == "_memcpy" || symbol == "_memmove") kind = kLeafMemcpy;
    else if (symbol == "_bcopy") kind = kLeafBcopy;
    else if (symbol == "_memset") kind = kLeafMemset;
    else if (symbol == "_bzero") kind = kLeafBzero;
    else if (symbol == "_memcmp") kind = kLeafMemcmp;
    else if (symbol == "_strlen") kind = kLeafStrlen;
    else if (symbol == "___chkstk_darwin" && stack_probe_leaf()) kind = kLeafStackProbe;
    else if (symbol == "_sched_yield" || symbol == "_pthread_yield_np") kind = kLeafSchedYield;
    else if (symbol == "_pthread_jit_write_protect_np") kind = kLeafJitWriteProtect;
    else if (symbol == "_pthread_jit_write_protect_supported_np") kind = kLeafJitWriteProtectSupported;
    else if (symbol == "_sys_icache_invalidate") kind = kLeafIcacheInvalidate;
    else if (symbol == "___clear_cache") kind = kLeafClearCache;
    else if (symbol == "_sys_dcache_flush") kind = kLeafDcacheFlush;
    else if (math_leaf()) {
        if (symbol == "___sincosf_stret") kind = kLeafSincosfStret;
        else if (symbol == "___sincos_stret") kind = kLeafSincosStret;
        else if (symbol == "_sinf") kind = kLeafSinf;
        else if (symbol == "_sin" || symbol == "_sinl") kind = kLeafSin;
        else if (symbol == "_cosf") kind = kLeafCosf;
        else if (symbol == "_cos" || symbol == "_cosl") kind = kLeafCos;
        else if (symbol == "_tanf") kind = kLeafTanf;
        else if (symbol == "_tan" || symbol == "_tanl") kind = kLeafTan;
        else if (symbol == "_asinf") kind = kLeafAsinf;
        else if (symbol == "_asin" || symbol == "_asinl") kind = kLeafAsin;
        else if (symbol == "_acosf") kind = kLeafAcosf;
        else if (symbol == "_acos" || symbol == "_acosl") kind = kLeafAcos;
        else if (symbol == "_atanf") kind = kLeafAtanf;
        else if (symbol == "_atan" || symbol == "_atanl") kind = kLeafAtan;
        else if (symbol == "_expf") kind = kLeafExpf;
        else if (symbol == "_exp" || symbol == "_expl") kind = kLeafExp;
        else if (symbol == "_exp2f") kind = kLeafExp2f;
        else if (symbol == "_exp2" || symbol == "_exp2l") kind = kLeafExp2;
        else if (symbol == "_logf") kind = kLeafLogf;
        else if (symbol == "_log" || symbol == "_logl") kind = kLeafLog;
        else if (symbol == "_log2f") kind = kLeafLog2f;
        else if (symbol == "_log2" || symbol == "_log2l") kind = kLeafLog2;
        else if (symbol == "_log10f") kind = kLeafLog10f;
        else if (symbol == "_log10" || symbol == "_log10l") kind = kLeafLog10;
        else if (symbol == "_sqrtf") kind = kLeafSqrtf;
        else if (symbol == "_sqrt" || symbol == "_sqrtl") kind = kLeafSqrt;
        else if (symbol == "_floorf") kind = kLeafFloorf;
        else if (symbol == "_floor" || symbol == "_floorl") kind = kLeafFloor;
        else if (symbol == "_ceilf") kind = kLeafCeilf;
        else if (symbol == "_ceil" || symbol == "_ceill") kind = kLeafCeil;
        else if (symbol == "_truncf") kind = kLeafTruncf;
        else if (symbol == "_trunc" || symbol == "_truncl") kind = kLeafTrunc;
        else if (symbol == "_roundf") kind = kLeafRoundf;
        else if (symbol == "_round" || symbol == "_roundl") kind = kLeafRound;
        else if (symbol == "_fabsf") kind = kLeafFabsf;
        else if (symbol == "_fabs" || symbol == "_fabsl") kind = kLeafFabs;
        else if (symbol == "_atan2f") kind = kLeafAtan2f;
        else if (symbol == "_atan2" || symbol == "_atan2l") kind = kLeafAtan2;
        else if (symbol == "_powf") kind = kLeafPowf;
        else if (symbol == "_pow" || symbol == "_powl") kind = kLeafPow;
        else if (symbol == "_fmodf") kind = kLeafFmodf;
        else if (symbol == "_fmod" || symbol == "_fmodl") kind = kLeafFmod;
        else if (symbol == "_hypotf") kind = kLeafHypotf;
        else if (symbol == "_hypot" || symbol == "_hypotl") kind = kLeafHypot;
        else if (symbol == "_copysignf") kind = kLeafCopysignf;
        else if (symbol == "_copysign" || symbol == "_copysignl") kind = kLeafCopysign;
    }
    shared_->leaf[(address - kGuestCallBase) / kGuestCallStride].store(kind, std::memory_order_relaxed);
}

void FxEngine::install_native_entry(std::uint64_t pc) {
    if (!native_synthetic_calls() || pc < kGuestCallBase || pc >= kGuestCallEnd) return;
    const auto index = (pc - kGuestCallBase) / kGuestCallStride;
    if (shared_->native_entry[index].load(std::memory_order_acquire)) return;
    std::unique_lock lock(shared_->call_lock);
    // Only registered calls: the two reserved top slots stay on the SVC path
    // (the rethrow must leave through the dispatcher).
    if (index >= shared_->next_call || !shared_->call_table[index].load(std::memory_order_relaxed) ||
        shared_->native_entry[index].load(std::memory_order_relaxed))
        return;
    // Leaf fast paths skip the perf frame: with ALCHEMY_PERF every call is counted by its handler.
    fx::HostLeaf leaf = nullptr;
    bool fp_leaf = false;
    if (!alchemy::perf::enabled()) {
        const auto kind = shared_->leaf[index].load(std::memory_order_relaxed);
        if (kind == kLeafCustom) {
            if (const auto found = shared_->custom_leaves.find(pc); found != shared_->custom_leaves.end())
                fx::register_host_leaf(pc, &custom_leaf_call, &found->second, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
            else fx::register_host_callback(pc, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
            shared_->native_entry[index].store(1, std::memory_order_release);
            shared_->native_entries.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (kind == kLeafStackProbe) {
            // The inline FX probe takes a 32-bit size. Darwin LP64 needs all of
            // X9 and the adapter that publishes SP before entering this leaf.
            fx::register_host_leaf(pc, &leaf_call<kLeafStackProbe>, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
            shared_->native_entry[index].store(1, std::memory_order_release);
            shared_->native_entries.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        if (kind == kLeafJitWriteProtect) {
            fx::register_host_leaf(pc, &jit_write_protect_leaf, shared_.get(), &FxEngine::host_callback,
                                   reinterpret_cast<void*>(pc));
            shared_->native_entry[index].store(1, std::memory_order_release);
            shared_->native_entries.fetch_add(1, std::memory_order_relaxed);
            return;
        }
        // None of the built-in memory/string/cache/math leaves read x[31] (sp),
        // so use the no-sp leaf adapter to skip an unnecessary stack-pointer store.
        fp_leaf = kind >= kLeafMemcpy;
        switch (kind) {
        case kLeafMemcpy: leaf = &leaf_call<kLeafMemcpy>; break;
        case kLeafBcopy: leaf = &leaf_call<kLeafBcopy>; break;
        case kLeafMemset: leaf = &leaf_call<kLeafMemset>; break;
        case kLeafBzero: leaf = &leaf_call<kLeafBzero>; break;
        case kLeafMemcmp: leaf = &leaf_call<kLeafMemcmp>; break;
        case kLeafStrlen: leaf = &leaf_call<kLeafStrlen>; break;
        case kLeafSchedYield: leaf = &leaf_call<kLeafSchedYield>; break;
        case kLeafJitWriteProtect: leaf = &leaf_call<kLeafJitWriteProtect>; break;
        case kLeafJitWriteProtectSupported: leaf = &leaf_call<kLeafJitWriteProtectSupported>; break;
        case kLeafIcacheInvalidate: leaf = &leaf_call<kLeafIcacheInvalidate>; break;
        case kLeafClearCache: leaf = &leaf_call<kLeafClearCache>; break;
        case kLeafDcacheFlush: leaf = &leaf_call<kLeafDcacheFlush>; break;
        case kLeafSincosfStret: leaf = &leaf_sincos_stret<float>; break;
        case kLeafSincosStret: leaf = &leaf_sincos_stret<double>; break;
        case kLeafSinf: leaf = &leaf_trig<float, std::sin>; break;
        case kLeafSin: leaf = &leaf_trig<double, std::sin>; break;
        case kLeafCosf: leaf = &leaf_trig<float, std::cos>; break;
        case kLeafCos: leaf = &leaf_trig<double, std::cos>; break;
        case kLeafTanf: leaf = &leaf_trig<float, std::tan>; break;
        case kLeafTan: leaf = &leaf_trig<double, std::tan>; break;
        case kLeafAsinf: leaf = &leaf_asin<float>; break;
        case kLeafAsin: leaf = &leaf_asin<double>; break;
        case kLeafAcosf: leaf = &leaf_acos<float>; break;
        case kLeafAcos: leaf = &leaf_acos<double>; break;
        case kLeafAtanf: leaf = &leaf_trig<float, std::atan>; break;
        case kLeafAtan: leaf = &leaf_trig<double, std::atan>; break;
        case kLeafExpf: leaf = &leaf_exp<float>; break;
        case kLeafExp: leaf = &leaf_exp<double>; break;
        case kLeafExp2f: leaf = &leaf_exp2<float>; break;
        case kLeafExp2: leaf = &leaf_exp2<double>; break;
        case kLeafLogf: leaf = &leaf_log<float, std::log>; break;
        case kLeafLog: leaf = &leaf_log<double, std::log>; break;
        case kLeafLog2f: leaf = &leaf_log<float, std::log2>; break;
        case kLeafLog2: leaf = &leaf_log<double, std::log2>; break;
        case kLeafLog10f: leaf = &leaf_log<float, std::log10>; break;
        case kLeafLog10: leaf = &leaf_log<double, std::log10>; break;
        case kLeafSqrtf: leaf = &leaf_sqrt<float>; break;
        case kLeafSqrt: leaf = &leaf_sqrt<double>; break;
        case kLeafFloorf: leaf = &leaf_finite_unary<float, std::floor>; break;
        case kLeafFloor: leaf = &leaf_finite_unary<double, std::floor>; break;
        case kLeafCeilf: leaf = &leaf_finite_unary<float, std::ceil>; break;
        case kLeafCeil: leaf = &leaf_finite_unary<double, std::ceil>; break;
        case kLeafTruncf: leaf = &leaf_finite_unary<float, std::trunc>; break;
        case kLeafTrunc: leaf = &leaf_finite_unary<double, std::trunc>; break;
        case kLeafRoundf: leaf = &leaf_finite_unary<float, std::round>; break;
        case kLeafRound: leaf = &leaf_finite_unary<double, std::round>; break;
        case kLeafFabsf: leaf = &leaf_finite_unary<float, std::fabs>; break;
        case kLeafFabs: leaf = &leaf_finite_unary<double, std::fabs>; break;
        case kLeafAtan2f: leaf = &leaf_atan2<float>; break;
        case kLeafAtan2: leaf = &leaf_atan2<double>; break;
        case kLeafPowf: leaf = &leaf_pow<float>; break;
        case kLeafPow: leaf = &leaf_pow<double>; break;
        case kLeafFmodf: leaf = &leaf_fmod<float>; break;
        case kLeafFmod: leaf = &leaf_fmod<double>; break;
        case kLeafHypotf: leaf = &leaf_hypot<float>; break;
        case kLeafHypot: leaf = &leaf_hypot<double>; break;
        case kLeafCopysignf: leaf = &leaf_copysign<float>; break;
        case kLeafCopysign: leaf = &leaf_copysign<double>; break;
        default: break;
        }
    }
    if (leaf && fp_leaf) fx::register_host_fp_leaf(pc, leaf, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
    else if (leaf) fx::register_host_leaf(pc, leaf, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
    else fx::register_host_callback(pc, &FxEngine::host_callback, reinterpret_cast<void*>(pc));
    shared_->native_entry[index].store(1, std::memory_order_release);
    shared_->native_entries.fetch_add(1, std::memory_order_relaxed);
}

// Native host-callback entry of a synthetic call: called from translated code
// on the guest thread, without a dispatcher exit.
FX_GENERATED_ABI void FxEngine::host_callback(fx::GuestContext& ctx, void* user) {
    const auto pc = reinterpret_cast<std::uint64_t>(user);
    bool failed = false;
    {
        try {
            auto* engine = t_current;
            if (!engine) throw std::runtime_error("alchemy-fx: synthetic call on a thread without an engine");
            engine->invoke_synthetic(&ctx, pc);
        } catch (...) {
            t_callback_error = std::current_exception();
            t_callback_pc = pc;
            failed = true;
        }
    }
    if (failed) {
        // Every local is destroyed; leave translated code and rethrow from the
        // dispatcher, where exceptions propagate to run()/invoke_callback.
        ctx.pc = g_rethrow_call;
        fx::exit_to_dispatcher(ctx, fx::ExitReason::redispatch, 0);
    }
}

void FxEngine::unregister_guest_call(std::uint64_t address) {
    std::unique_lock lock(shared_->call_lock);
    const auto index = (address - kGuestCallBase) / kGuestCallStride;
    if (address < kGuestCallBase || address >= kGuestCallEnd || !shared_->call_table[index].load(std::memory_order_relaxed))
        throw std::runtime_error("unknown synthetic guest call address");
    shared_->call_table[index].store(nullptr, std::memory_order_release);
    if (shared_->native_entry[index].exchange(0, std::memory_order_acq_rel)) fx::unregister_host_entry(address);
}

void FxEngine::invoke_synthetic(void* guest_context, std::uint64_t pc) {
    auto& ctx = *static_cast<fx::GuestContext*>(guest_context);
    const auto perf_frame = alchemy::perf::slot_enter(static_cast<std::uint32_t>((pc - kGuestCallBase) / kGuestCallStride));
    struct PerfLeave {
        const alchemy::perf::SlotFrame& frame;
        ~PerfLeave() { alchemy::perf::slot_leave(frame); }
    } perf_leave{perf_frame};
    const auto index = (pc - kGuestCallBase) / kGuestCallStride;
    const bool vectors = !shared_->integer_only[index].load(std::memory_order_relaxed);
    load_state(state_, ctx, vectors);
    state_.pc = pc;
    const auto* handler = shared_->call_table[index].load(std::memory_order_acquire);
    if (!handler) {
        std::ostringstream message;
        message << "unknown synthetic guest call address 0x" << std::hex << pc;
        throw std::runtime_error(message.str());
    }
    try {
        (*handler)(state_, *this);
    } catch (const alchemy::GuestSignalTermination& termination) {
        // Keeps its type; the first one on any thread stops the process.
        record_termination(termination.signal(), termination.status(), termination.what());
        throw;
    } catch (const std::exception& error) {
        std::ostringstream message;
        message << error.what() << " during synthetic guest call 0x" << std::hex << pc;
        if (const auto name = alchemy::perf::address_name(pc); !name.empty()) message << " (" << name << ')';
        throw std::runtime_error(message.str());
    }
    if (!std::exchange(alchemy::resume_at_pc(), false)) state_.pc = state_.x[30];
    store_state(state_, ctx, vectors);
    ctx.pc = state_.pc;
}

void FxEngine::set_guest_call_integer_only(std::uint64_t address) {
    if (address < kGuestCallBase || address >= kGuestCallEnd) return;
    shared_->integer_only[(address - kGuestCallBase) / kGuestCallStride].store(1, std::memory_order_relaxed);
}

void FxEngine::handle_svc(void* guest_context, std::uint32_t immediate) {
    auto& ctx = *static_cast<fx::GuestContext*>(guest_context);
    const auto pc = ctx.pc - 4;
    if (immediate == kGuestCallImmediate && pc == g_rethrow_call && t_callback_error) {
        auto error = std::exchange(t_callback_error, nullptr);
        state_.pc = std::exchange(t_callback_pc, 0);
        std::rethrow_exception(error);
    }
    if (immediate == kGuestCallImmediate && pc >= kGuestCallBase && pc < kGuestCallEnd) {
        install_native_entry(pc);   // later calls skip the dispatcher
        invoke_synthetic(guest_context, pc);
        return;
    }
    load_state(state_, ctx);
    state_.pc = pc;
    if (!shared_->supervisor) throw std::runtime_error("guest supervisor call has no handler");
    std::optional<std::uint32_t> exit;
    try {
        exit = shared_->supervisor(SupervisorCall{pc, static_cast<std::uint16_t>(immediate)}, state_, *this);
    } catch (const alchemy::GuestSignalTermination& termination) {
        record_termination(termination.signal(), termination.status(), termination.what());
        throw;
    } catch (const std::exception& error) {
        std::ostringstream message;
        message << error.what() << " during supervisor call #0x" << std::hex << immediate
                << " at guest address 0x" << pc;
        throw std::runtime_error(message.str());
    }
    state_.pc = pc + 4;
    store_state(state_, ctx);
    ctx.pc = state_.pc;
    if (exit) throw GuestExit{*exit};
}

// ============================================================================
// memory
// ============================================================================

void FxEngine::map_memory(std::uint64_t base, std::size_t size) {
    if (size == 0) throw std::runtime_error("cannot map an empty guest region");
    std::unique_lock lock(shared_->memory_lock);
    if (shared_->overlaps(base, size)) throw std::runtime_error("guest mapping overlaps an existing region");
    const auto begin = align_down(base, kPage);
    const auto end = align_up(base + size, kPage);
    shared_->reserve_granules(begin, end);
    if (!shared_->make_private(begin, end) || !commit(begin, end)) {
        std::ostringstream message;
        message << "alchemy-fx: cannot commit guest range 0x" << std::hex << base << "+0x" << size
                << " (error " << std::dec << fx::host::last_error() << ')';
        // What the host has there, piece by piece (its state, kind and allocation).
        for (auto address = begin; address < end;) {
            vm::RegionInfo info;
            if (!vm::query(host(address), info)) break;
            message << std::hex << "; 0x" << info.base << "+0x" << info.size << " state " << std::dec
                    << static_cast<int>(info.state) << " type " << static_cast<int>(info.type) << " allocation 0x"
                    << std::hex << info.allocation_base;
            if (info.size == 0) break;
            address = info.base + info.size;
        }
        throw std::runtime_error(message.str());
    }
    // A partially shared first/last page may hold stale bytes from an earlier region.
    std::memset(host(base), 0, size);
    Region region;
    region.base = base;
    region.size = size;
    shared_->regions[base] = region;
}

void FxEngine::reserve_memory(std::uint64_t base, std::uint64_t size) {
    std::unique_lock lock(shared_->memory_lock);
    if (shared_->overlaps(base, size)) throw std::runtime_error("guest reservation overlaps an existing region");
    if (base + size > kLowLimit) shared_->reserve_granules(std::max(base, kLowLimit), base + size);
    Region region;
    region.base = base;
    region.size = size;
    region.readable = region.writable = false;
    region.mapped = false;
    shared_->regions[base] = region;
}

void FxEngine::map_shared_memory(std::uint64_t base, std::uint64_t size, std::uint64_t granule) {
    if (size == 0 || base % kPage || size % kPage || (granule && (granule % kPage || size % granule)))
        throw std::invalid_argument("alchemy-fx: shared guest memory must be page aligned");
    const auto unit = granule ? granule : size;
    std::unique_lock lock(shared_->memory_lock);
    if (shared_->overlaps(base, size)) throw std::runtime_error("guest mapping overlaps an existing region");
    load_range::release_if_overlaps(base, size);
    fx::map_shared_guest_memory(base, size, unit, vm::kReadWrite);   // zero-filled
    for (auto at = base; at < base + size; at += unit) {
        Region region;
        region.base = at;
        region.size = unit;
        region.shared = true;
        shared_->regions[at] = region;
    }
}

bool FxEngine::is_shared_memory(std::uint64_t base, std::uint64_t size) const {
    std::shared_lock lock(shared_->memory_lock);
    for (auto at = base; at < base + size;) {
        const auto* region = shared_->find(at);
        if (!region || !region->shared || region->copy_on_write) return false;
        at = region->base + region->size;
    }
    return size != 0;
}

void FxEngine::alias_memory(std::uint64_t destination, std::uint64_t source, std::uint64_t size, bool readable,
                            bool writable, bool executable) {
    std::unique_lock lock(shared_->memory_lock);
    // Source: shared regions; the destination's regions follow their boundaries.
    std::vector<std::pair<std::uint64_t, std::uint64_t>> pieces;   // destination base, size
    for (auto at = source; at < source + size;) {
        const auto* region = shared_->find(at);
        if (!region || !region->shared || region->copy_on_write)
            throw std::runtime_error("alchemy-fx: alias source is not shared guest memory");
        const auto end = std::min(source + size, region->base + region->size);
        pieces.emplace_back(destination + (at - source), end - at);
        at = end;
    }
    // Destination: free, whole shared regions it replaces (VM_FLAGS_OVERWRITE),
    // or pages of guest space (a Darwin mmap reservation, e.g. V8's sandbox)
    // that it takes out of their regions, as munmap would.
    const auto end = destination + size;
    const bool space = shared_->in_guest_space(destination, end);
    bool carve = false;
    std::vector<std::uint64_t> replaced;
    for (auto it = shared_->regions.lower_bound(destination); it != shared_->regions.end() && it->first < end; ++it) {
        const auto& region = it->second;
        if (region.shared && !region.copy_on_write && it->first + region.size <= end) {
            // Only mmap's replacement path retires a file view's pending
            // timestamps and backing identity. Do not leave a write trap
            // attached to the unrelated memory supplied by vm_remap.
            if (shared_->file_watches.contains(it->first))
                throw std::runtime_error("alchemy-fx: cannot replace a tracked file view with an alias");
            replaced.push_back(it->first);
            continue;
        }
        if (space && region.lazy && !region.shared) {
            carve = true;
            continue;
        }
        throw std::runtime_error("alchemy-fx: alias destination overlaps private guest memory");
    }
    if (const auto* before = shared_->find(destination); before && before->base < destination) {
        if (!space || !before->lazy || before->shared)
            throw std::runtime_error("alchemy-fx: alias destination splits a guest region");
        carve = true;
    }
    if (carve) {
        // Code, pending commits, committed pages and region records of the
        // range go (shared views there are cut too), then fx takes the range
        // back as placeholder for the alias. A reservation left without regions
        // is released by unmap_range; the alias then gets fresh address space.
        shared_->unmap_range(destination, end);
        replaced.clear();
        if (shared_->ours(destination)) {
            std::unique_lock commit_guard(shared_->commit_lock);
            if (!fx::reclaim_guest_space(destination, end))
                throw std::runtime_error("alchemy-fx: alias destination keeps committed guest pages");
        }
    }
    fx::alias_guest_memory(destination, source, size, protection(readable, writable));
    for (const auto base : replaced) {
        if (shared_->regions[base].executable) fx::unregister_guest_code_memory(base, shared_->regions[base].size);
        shared_->regions.erase(base);
    }
    for (const auto& [base, length] : pieces) {
        Region region;
        region.base = base;
        region.size = length;
        region.readable = readable;
        region.writable = writable;
        region.executable = executable;
        region.shared = true;
        shared_->regions[base] = region;
    }
    if (executable) fx::register_guest_code_memory(destination, size);
}

std::uint64_t FxEngine::map_section(std::uint64_t base, std::uint64_t size, void* section, std::uint64_t offset,
                                    std::uint64_t view_size, bool writable_section, bool readable, bool writable,
                                    bool track_writes) {
    if (size == 0 || base % kPage || size % kPage || view_size > size || view_size > UINT64_MAX - (kDarwinPage - 1))
        throw std::invalid_argument("alchemy-fx: a section mapping must be page aligned");
    std::unique_lock lock(shared_->memory_lock);
    if (base && shared_->overlaps(base, size)) throw std::runtime_error("guest mapping overlaps an existing region");
    load_range::release_if_overlaps(base, size);
    const auto extent = std::min(size, align_up(view_size, kDarwinPage));
    auto watch = Shared::prepare_watch(track_writes && writable_section ? extent : 0, writable);
    const auto mapped = fx::map_section_guest_memory(base, size, section, offset, view_size, writable_section,
                                                     protection(readable || writable, writable && !watch), extent);
    if (!base && shared_->overlaps(mapped, size)) {
        // Host-chosen space inside a bookkeeping-only guest range (__PAGEZERO).
        fx::unmap_shared_guest_memory(mapped, size);
        throw std::runtime_error("alchemy-fx: the host placed a section view inside a reserved guest range");
    }
    Region region;
    region.base = mapped;
    region.size = size;
    region.readable = readable;
    region.writable = writable;
    region.shared = true;
    shared_->regions[mapped] = region;
    shared_->attach_watch(std::move(watch), mapped);
    return mapped;
}

bool FxEngine::replace_section(std::uint64_t base, std::uint64_t size, void* section, std::uint64_t offset,
                               bool writable_section, bool readable, bool writable, bool track_writes) {
    if (!size || base < kLowLimit || base % kDarwinPage || size % kDarwinPage || base > UINT64_MAX - size) return false;
    std::unique_lock lock(shared_->memory_lock);
    const auto found = shared_->regions.find(base);
    if (found == shared_->regions.end()) return false;
    auto& region = found->second;
    if (region.size != size || !region.mapped || !region.shared || region.stack ||
        region.executable || region.copy_on_write) return false;
    auto watch = Shared::prepare_watch(track_writes && writable_section ? size : 0, writable);
    auto previous = shared_->detach_watch(base, base + size);
    try {
        if (!fx::replace_section_guest_memory(base, size, section, offset, writable_section,
                                              protection(readable || writable, writable && !watch))) {
            shared_->attach_watch(std::move(previous));
            return false;
        }
    } catch (...) {
        shared_->attach_watch(std::move(previous));
        throw;
    }
    shared_->attach_watch(std::move(watch), base);
    region.readable = readable;
    region.writable = writable;
    return true;
}

bool FxEngine::take_section_writes(std::uint64_t base, std::uint64_t size) {
    if (!size || base > UINT64_MAX - size) return false;
    std::shared_lock lock(shared_->memory_lock);
    auto it = shared_->file_watches.upper_bound(base);
    if (it == shared_->file_watches.begin() || (--it)->second.end <= base) return false;
    const auto last = std::min(base + size, it->second.end);
    auto& pages = *it->second.pages;
    bool dirty = false;
    std::unique_lock guard(shared_->commit_lock);
    // Rearm contiguous runs before clearing any flags. A failed protection
    // change leaves all prior stores pending for the next sync.
    const auto first = align_down(base, kPage);
    for (auto page = first; page < last;) {
        const auto flags = pages.at(page);
        if (flags & Shared::written) dirty = true;
        if (flags != (Shared::write_allowed | Shared::written)) { page += kPage; continue; }
        const auto start = page;
        do { page += kPage; } while (page < last && pages.at(page) == flags);
        if (!protect(start, page, vm::kReadOnly)) throw std::runtime_error("alchemy-fx: cannot rearm mapped file writes");
    }
    if (dirty)
        for (auto page = first; page < last; page += kPage) pages.at(page) &= Shared::write_allowed;
    return dirty;
}

void FxEngine::map_file_copy(std::uint64_t base, std::uint64_t size, void* section, std::uint64_t offset,
                             std::uint64_t file_bytes) {
    if (size == 0 || base % kPage || size % kPage)
        throw std::invalid_argument("alchemy-fx: a file mapping must be page aligned");
    std::unique_lock lock(shared_->memory_lock);
    if (shared_->overlaps(base, size)) throw std::runtime_error("guest mapping overlaps an existing region");
    load_range::release_if_overlaps(base, size);
    fx::map_file_copy_guest_memory(base, size, section, offset, file_bytes);
    Region region;
    region.base = base;
    region.size = size;
    region.shared = true;
    region.copy_on_write = true;
    shared_->regions[base] = region;
}

void FxEngine::map_section_pages(std::uint64_t base, std::uint64_t size, void* section, std::uint64_t offset,
                                 std::uint64_t granule, bool writable_section, bool readable, bool writable) {
    if (!base || size == 0 || base % kPage || size % kPage || !granule || size % granule)
        throw std::invalid_argument("alchemy-fx: section pages must be page aligned");
    std::unique_lock lock(shared_->memory_lock);
    if (shared_->overlaps(base, size)) throw std::runtime_error("guest mapping overlaps an existing region");
    load_range::release_if_overlaps(base, size);
    fx::map_section_guest_pages(base, size, section, offset, granule, writable_section, protection(readable, writable));
    for (auto at = base; at < base + size; at += granule) {
        Region region;
        region.base = at;
        region.size = granule;
        region.readable = readable;
        region.writable = writable;
        region.shared = true;
        shared_->regions[at] = region;
    }
}

void* FxEngine::duplicate_section(std::uint64_t address, std::uint64_t& offset, std::uint64_t& size,
                                  bool& writable) const {
    return fx::duplicate_shared_guest_section(address, &offset, &size, &writable);
}

void FxEngine::map_external_memory(std::uint64_t, std::uint8_t*, std::size_t, bool) {
    throw std::runtime_error("alchemy-fx: external guest mappings are not supported");
}

void FxEngine::unmap_memory(std::uint64_t base) {
    std::unique_lock lock(shared_->memory_lock);
    const auto found = shared_->regions.find(base);
    if (found == shared_->regions.end()) throw std::runtime_error("unmap of an unknown guest region");
    const Region region = found->second;
    shared_->forget_unloadable_images(base, base + region.size);
    shared_->regions.erase(found);
    if (region.stack) return;
    if (region.executable) {
        fx::unregister_explicit_flush_code_memory(region.base, region.size);
        fx::unregister_guest_code_memory(region.base, region.size);
        fx::invalidate_guest_code(region.base, region.size);
    }
    if (region.shared) {
        // One fx view (or several whole ones); other aliases keep the pages.
        auto watch = shared_->detach_watch(region.base, region.base + region.size);
        try { fx::unmap_shared_guest_memory(region.base, region.size); }
        catch (...) {
            shared_->regions.emplace(region.base, region);
            shared_->attach_watch(std::move(watch));
            throw;
        }
        return;
    }
    if (!region.mapped) return;
    auto begin = align_down(region.base, kPage);
    auto end = align_up(region.base + region.size, kPage);
    // A reservation's pages may have become code through protect_range,
    // which the region record does not show.
    if (region.lazy) {
        fx::unregister_explicit_flush_code_memory(begin, end - begin);
        unregister_code(begin, end);
        shared_->unregister_pending_code(begin, end);
        shared_->forget_pending(begin, end);
    }
    if (shared_->page_shared(begin, base)) begin += kPage;
    if (end > begin && shared_->page_shared(end - kPage, base)) end -= kPage;
    if (end > begin) decommit(begin, end);
    if (region.lazy) shared_->release_empty(region.base, region.base + region.size);
}

void FxEngine::hold_load_range(std::optional<std::uint64_t> load_base) noexcept {
    if (load_range::held.load(std::memory_order_acquire)) return;
    const auto base = align_down(load_base.value_or(kLowLimit), kGranule);
    if (base < kLowLimit || base > (std::uint64_t{1} << 47) - load_range::kSize) return;
    // A base inside the engine's executable window [4 GiB, 8 GiB) holds the
    // window from its start too, as the engine's own placeholder does.
    const auto begin = base < kLowLimit + load_range::kSize ? kLowLimit : base;
    const auto end = base + load_range::kSize;
    // Diagnostic (tests): ALCHEMY_FX_TEST_OCCUPY_BEFORE_HOLD=<address> takes
    // 64 KiB there first, as an allocation made before main would.
    char text[32]{};
    if (const auto length = fx::host::get_env("ALCHEMY_FX_TEST_OCCUPY_BEFORE_HOLD", text, sizeof(text)); length && length < sizeof(text))
        static_cast<void>(vm::reserve(host(align_down(std::strtoull(text, nullptr, 0), kGranule)), static_cast<std::size_t>(kGranule),
                                      vm::kNoAccess));
    // Every free part of the range: allocations made before main (loader
    // threads, the first heap segments) may already sit in it.
    std::size_t count = 0;
    for (auto address = begin; address < end && count < load_range::kMaxPieces;) {
        vm::RegionInfo info;
        if (!vm::query(host(address), info)) break;
        const auto region_end = std::min(info.base + info.size, end);
        if (info.state == vm::State::free) {
            const auto piece_begin = align_up(address, kGranule), piece_end = align_down(region_end, kGranule);
            if (piece_end > piece_begin) {
                void* piece = vm::reserve(host(piece_begin), static_cast<std::size_t>(piece_end - piece_begin), vm::kNoAccess);
                if (reinterpret_cast<std::uint64_t>(piece) == piece_begin) {
                    load_range::pieces[count] = piece;
                    load_range::piece_sizes[count++] = piece_end - piece_begin;
                } else if (piece) {
                    vm::release(piece);
                }
            }
        }
        address = region_end;
    }
    if (!count) return;
    load_range::piece_count = count;
    load_range::begin = begin;
    load_range::end = end;
    load_range::held.store(true, std::memory_order_release);
}

std::optional<std::uint64_t> FxEngine::slide_main_image(std::uint64_t preferred, std::uint64_t size) noexcept {
    if (!load_range::held.load(std::memory_order_acquire) || size == 0) return std::nullopt;
    for (std::size_t index = 0; index < load_range::piece_count; ++index) {
        const auto piece = reinterpret_cast<std::uint64_t>(load_range::pieces[index]);
        if (preferred >= piece && preferred + size <= piece + load_range::piece_sizes[index]) return std::nullopt;
    }
    // Something placed before main sits in the image's range (hold_load_range
    // could only hold the rest): named on stderr, then the lowest held part
    // that fits the image.
    for (auto address = preferred; address < preferred + size;) {
        vm::RegionInfo info;
        if (!vm::query(host(address), info) || info.size == 0) break;
        if (info.state != vm::State::free) {
            bool held = false;
            for (std::size_t index = 0; index < load_range::piece_count; ++index)
                held = held || info.allocation_base == reinterpret_cast<std::uint64_t>(load_range::pieces[index]);
            if (!held) {
                std::fprintf(stderr, "alchemy-fx: host memory at 0x%llx (+0x%llx, allocation 0x%llx, %s, protect 0x%x) "
                             "sits in the executable's range\n", static_cast<unsigned long long>(info.base),
                             static_cast<unsigned long long>(info.size), static_cast<unsigned long long>(info.allocation_base),
                             info.committed() ? "committed" : "reserved", static_cast<unsigned>(info.protect));
                break;
            }
        }
        address = info.base + info.size;
    }
    const auto extent = align_up(size, kGranule);
    for (std::size_t index = 0; index < load_range::piece_count; ++index)
        if (load_range::piece_sizes[index] >= extent) return reinterpret_cast<std::uint64_t>(load_range::pieces[index]);
    return std::nullopt;
}

bool FxEngine::is_range_available(std::uint64_t base, std::uint64_t size) const {
    if (size == 0 || base + size < base) return false;
    std::shared_lock lock(shared_->memory_lock);
    return !shared_->overlaps(base, size) && shared_->host_free(base, size);
}

// Only an unrelated host reservation can change with a fresh process. Reject
// invalid ranges, already restored guest state and inconclusive VM queries.
bool FxEngine::fork_host_conflict(std::uint64_t base, std::uint64_t size) const {
    if (base < kLowLimit || !size || size > UINT64_MAX - base || base + size > UINT64_MAX - (kGranule - 1))
        return false;
    // Adjacent subranges can share one FX placeholder. Its occupied
    // granule is part of the restored image too.
    const auto first = align_down(base, kGranule);
    const auto end = align_up(base + size, kGranule);
    std::shared_lock lock(shared_->memory_lock);
    if (shared_->overlaps(first, end - first)) return false;
    std::shared_lock heap(shared_->heap_lock);
    const auto next = shared_->heap_segments.lower_bound(first);
    if (shared_->heap_segment(first) || (next != shared_->heap_segments.end() && next->first < end))
        return false;
    bool occupied = false;
    shared_->host_free(base, size, &occupied);
    return occupied;
}

bool FxEngine::is_shared_range_available(std::uint64_t base, std::uint64_t size) const {
    if (size == 0 || base + size < base) return false;
    std::shared_lock lock(shared_->memory_lock);
    return !shared_->overlaps(base, size) && shared_->host_free_for_shared(base, size);
}

std::optional<GuestMemory::RegionInfo> FxEngine::query_region(std::uint64_t address) const {
    std::shared_lock lock(shared_->memory_lock);
    const auto* region = shared_->find(address);
    if (!region) {
        // A guest heap block (heap_allocate): the heap reservation is
        // read/write guest memory. Uncommitted heap pages inside it are never
        // handed to the guest, so the whole reservation is reported.
        std::shared_lock heap(shared_->heap_lock);
        if (const auto* segment = shared_->heap_segment(address))
            return RegionInfo{segment->first, segment->second, true, true, false, false, false};
        return std::nullopt;
    }
    if (region->lazy) {
        // Report the page's actual state: parts commit through protect_range.
        vm::RegionInfo info;
        bool readable = false, writable = false;
        if (vm::query(host(address), info) && info.committed()) {
            // A page fx write-protected for SMC is still writable to the guest.
            const auto saved = fx::guest_page_protection(address);
            const auto page = (saved ? saved : info.protect) & 0xff;
            writable = page == vm::kReadWrite;
            readable = writable || page == vm::kReadOnly;
        } else if (const auto* entry = shared_->pending_at(address)) {
            // Accessible, committed on first touch.
            writable = entry->second.protection == vm::kReadWrite;
            readable = true;
        }
        return RegionInfo{region->base, region->size, readable, writable, region->executable, false, true};
    }
    return RegionInfo{region->base, region->size, region->readable, region->writable,
                      region->executable, false, region->mapped};
}

void FxEngine::set_memory_access(std::uint64_t base, bool readable, bool writable, bool executable) {
    std::unique_lock lock(shared_->memory_lock);
    auto* found = const_cast<Region*>(shared_->find(base));
    if (!found || !found->mapped) throw std::runtime_error("access change for an unknown guest region");
    Region& region = *found;
    const auto begin = align_down(region.base, kPage);
    const auto end = align_up(region.base + region.size, kPage);
    if (region.shared) {
        // Section views only: the inaccessible tail of a file mapping stays a placeholder.
        const bool changed = for_each_allocation_piece(begin, end, [&](std::uint64_t address, std::uint64_t size) {
            vm::RegionInfo info;
            if (!vm::query(host(address), info)) return false;
            if (!info.committed()) return true;
            return shared_->protect_views(address, address + size, protection(readable, writable));
        });
        if (!changed) throw std::runtime_error("alchemy-fx: VirtualProtect failed");
    } else if (!protect(begin, end, protection(readable, writable)))
        throw std::runtime_error("alchemy-fx: VirtualProtect failed");
    if (!writable) fx::guest_protection_lowered(region.base, region.size);   // as in protect_range
    if (executable && !region.executable) fx::register_guest_code_memory(region.base, region.size);
    if (!executable && region.executable) fx::unregister_guest_code_memory(region.base, region.size);
    // fx write-protects translated pages; a writable code region must drop them.
    if (region.executable && (writable || !executable)) fx::invalidate_guest_code(region.base, region.size);
    region.readable = readable;
    region.writable = writable;
    region.executable = executable;
}

std::uint64_t FxEngine::reserve_anywhere(std::uint64_t size, std::uint64_t alignment, bool readable,
                                         bool writable) {
    if (!size || alignment > kGranule) throw std::runtime_error("invalid guest reservation");
    const auto extent = align_up(size, kGranule);
    std::unique_lock lock(shared_->memory_lock);
    // Above __PAGEZERO: Darwin never hands out the low 4 GiB, and Swift uses
    // pointers below it as enum payloads.
    const bool space = shared_->guest_space_for(extent);
    void* reserved = space ? host(fx::reserve_guest_space_above(kLowLimit, extent))
                           : vm::reserve_above(kLowLimit, static_cast<std::size_t>(extent));
    if (!reserved) throw std::bad_alloc();
    const auto base = reinterpret_cast<std::uint64_t>(reserved);
    shared_->allocations[base] = Shared::Allocation{extent, true, space};
    shared_->granules.insert(base / kGranule, (base + extent) / kGranule);
    if (readable || writable) {
        const auto end = base + align_up(size, kPage);
        try {
            shared_->provide(base, end, protection(readable, writable),
                             shared_->lazy_commit && end - base >= kLazyCommitMinimum);
        } catch (const std::bad_alloc&) {
            shared_->release_empty(base, base + extent);
            throw;
        }
    }
    Region region;
    region.base = base;
    region.size = size;
    region.readable = readable;
    region.writable = writable;
    region.lazy = true;
    shared_->regions[base] = region;
    return base;
}

void FxEngine::register_image(std::uint64_t header, std::uint64_t begin, std::uint64_t end, std::uint64_t text_begin,
                              std::uint64_t text_end, const std::string& path, bool unloadable) {
    if (end <= begin) return;
    {
        std::unique_lock lock(shared_->memory_lock);
        shared_->forget_unloadable_images(begin, end);
        if (unloadable) {
            // External module registration itself queues a cache task that
            // probes the mapped headers, even with no UUID. Unregistering
            // can't drain that task or an already-running AOT job. Leave
            // these bundles to the JIT via set_memory_access's code ranges.
            if (header == begin && shared_->regions.contains(begin))
                shared_->unloadable_images.emplace(begin, end);
            return;
        }
    }
    // Identity: LC_UUID (the linker's hash of the image contents). Without one
    // the module is named but not cached.
    std::uint64_t identity = 0;
    try {
        const auto commands = read32(header + 16);
        auto command = header + 32;
        for (std::uint32_t index = 0; index < commands && index < 4096; ++index) {
            const auto kind = read32(command), size = read32(command + 4);
            if (size < 8) break;
            if (kind == 0x1b && size >= 24) {
                std::uint64_t hash = 0xcbf29ce484222325ULL;
                for (unsigned i = 0; i < 16; ++i) {
                    hash ^= read8(command + 8 + i);
                    hash *= 0x100000001b3ULL;
                }
                identity = hash ? hash : 1;
                break;
            }
            command += size;
        }
    } catch (const std::exception&) {
        identity = 0;
    }
    fx::GuestCodeModule module;
    module.base = begin;
    module.size = end - begin;
    if (text_begin >= begin && text_end <= end && text_begin < text_end) {
        module.text_begin = text_begin;
        module.text_end = text_end;
    }
    module.image_hash = identity;
    module.path = fx::host::from_utf8(path);
    const auto slash = module.path.find_last_of(L"\\/");
    module.name = slash == std::wstring::npos ? module.path : module.path.substr(slash + 1);
    try {
        fx::register_external_module(module);
    } catch (const std::invalid_argument&) {
        // Overlap with an earlier registration (e.g. a failed load's leftover):
        // the image still runs, only unnamed and uncached.
        return;
    }
    // Background translation into the persistent cache (fx's external-module
    // AOT): function starts (LC_FUNCTION_STARTS) for region bounds and the
    // static phase, initializers and the entry point as the first roots.
    // fx does nothing for images that already have a main cache file.
    if (identity == 0) return;
    fx::ExternalAotRequest request;
    request.base = module.base;
    request.size = module.size;
    request.text_begin = module.text_begin;
    request.text_end = module.text_end;
    try {
        std::uint64_t slide = 0, linkedit_address = 0, linkedit_offset = 0, starts_offset = 0, starts_size = 0;
        bool have_text = false, have_linkedit = false;
        std::vector<std::pair<std::uint64_t, std::uint64_t>> pointer_arrays, offset_arrays;   // address, bytes
        const auto commands = read32(header + 16);
        auto command = header + 32;
        for (std::uint32_t index = 0; index < commands && index < 4096; ++index) {
            const auto kind = read32(command), size = read32(command + 4);
            if (size < 8) break;
            if (kind == 0x19 && size >= 72) {   // LC_SEGMENT_64
                char name[17]{};
                for (unsigned i = 0; i < 16; ++i) name[i] = static_cast<char>(read8(command + 8 + i));
                const auto vmaddr = read64(command + 24), fileoff = read64(command + 40);
                if (std::strcmp(name, "__TEXT") == 0 && fileoff == 0) {
                    slide = header - vmaddr;
                    have_text = true;
                } else if (std::strcmp(name, "__LINKEDIT") == 0) {
                    linkedit_address = vmaddr;
                    linkedit_offset = fileoff;
                    have_linkedit = true;
                }
                const auto sections = read32(command + 64);
                for (std::uint32_t s = 0; s < sections && 72 + (s + 1) * 80ULL <= size; ++s) {
                    const auto section = command + 72 + s * 80ULL;
                    const auto type = read32(section + 64) & 0xff;
                    if (type == 0x9) pointer_arrays.emplace_back(read64(section + 32), read64(section + 40));
                    if (type == 0x16) offset_arrays.emplace_back(read64(section + 32), read64(section + 40));
                }
            } else if (kind == 0x26 && size >= 16) {   // LC_FUNCTION_STARTS
                starts_offset = read32(command + 8);
                starts_size = read32(command + 12);
            } else if (kind == 0x80000028 && size >= 24) {   // LC_MAIN
                request.roots.push_back(header + read64(command + 8));
            }
            command += size;
        }
        if (have_text) {
            // Initializers run first (in this order), right after the image is published.
            std::vector<std::uint64_t> initializers;
            for (const auto& [address, bytes] : pointer_arrays)
                for (std::uint64_t at = 0; at + 8 <= bytes && at < 65536 * 8; at += 8)
                    initializers.push_back(read64(address + slide + at));
            for (const auto& [address, bytes] : offset_arrays)
                for (std::uint64_t at = 0; at + 4 <= bytes && at < 65536 * 4; at += 4)
                    initializers.push_back(header + read32(address + slide + at));
            request.roots.insert(request.roots.begin(), initializers.begin(), initializers.end());
        }
        if (have_text && have_linkedit && starts_size && starts_offset >= linkedit_offset) {
            std::vector<std::uint8_t> data(static_cast<std::size_t>(starts_size));
            read_bytes(linkedit_address + slide + (starts_offset - linkedit_offset), data);
            std::uint64_t address = header;   // deltas start at the __TEXT segment
            std::size_t at = 0;
            while (at < data.size()) {
                std::uint64_t delta = 0;
                unsigned shift = 0;
                std::uint8_t byte = 0;
                do {
                    byte = data[at++];
                    if (shift < 64) delta |= static_cast<std::uint64_t>(byte & 0x7f) << shift;
                    shift += 7;
                } while ((byte & 0x80) && at < data.size());
                if (delta == 0) break;
                address += delta;
                request.function_starts.push_back(address);
            }
        }
    } catch (const std::exception&) {
        // Unreadable metadata: translate from the JIT's flow only.
    }
    fx::aot_external_module(request);
}

bool FxEngine::can_unregister_image_locked(std::uint64_t begin) const {
    const auto found = shared_->unloadable_images.find(begin);
    if (found == shared_->unloadable_images.end() || shared_->stopping || shared_->pause_id) return false;
    const auto end = found->second;
    if (!shared_->running.empty()) {
        const auto& [ctx, entry] = *shared_->running.begin();
        if (shared_->running.size() != 1 || t_current != this || entry.engine != this ||
            entry.count != 1 || fx::current_context() != ctx || depth_ != 1 || ctx->nesting != 1) return false;
        const auto inside = [begin, end](std::uint64_t address) { return begin <= address && address < end; };
        if (inside(state_.pc) || inside(state_.x[30])) return false;
    }
    // A previous load may have left an external registration behind. It
    // can still own background readers even after guest execution stopped.
    for (const auto* module : fx::guest_modules())
        if (module->base < end && begin < module->base + module->size) return false;
    return true;
}

bool FxEngine::can_unregister_image(std::uint64_t begin) const {
    std::scoped_lock lock(shared_->stop_lock, shared_->memory_lock);
    return can_unregister_image_locked(begin);
}

bool FxEngine::unregister_image(std::uint64_t begin) {
    std::scoped_lock lock(shared_->stop_lock, shared_->memory_lock);
    if (!can_unregister_image_locked(begin)) return false;
    const auto found = shared_->unloadable_images.find(begin);
    // Also cover any data read during translation. Segment unmap removes
    // each executable range from FX's guest code registry separately.
    fx::invalidate_guest_code(begin, found->second - begin);
    shared_->unloadable_images.erase(found);
    return true;
}

std::optional<std::uint64_t> FxEngine::heap_allocate(std::uint64_t size, std::uint64_t alignment) {
    // The Windows x64 heap returns 16-byte aligned blocks; larger alignments
    // and large requests keep their own mapped regions.
    if (alignment > 16 || size >= 256 * 1024) return std::nullopt;
    const vm::Heap heap = guest_heap();
    if (!heap) return std::nullopt;
    void* block = vm::heap_allocate(heap, static_cast<std::size_t>(size));
    if (!block) throw std::bad_alloc();
    const auto address = reinterpret_cast<std::uint64_t>(block);
    {
        std::shared_lock lock(shared_->heap_lock);
        if (shared_->heap_segment(address) && shared_->heap_segment(address + std::max<std::uint64_t>(size, 1) - 1))
            return address;
    }
    // First block in a new heap reservation: record the reservation's extent.
    vm::RegionInfo info;
    if (!vm::query(block, info)) throw std::runtime_error("alchemy-fx: cannot query a guest heap block");
    const auto base = info.allocation_base;
    auto end = base;
    while (vm::query(host(end), info) && info.allocation_base == base) end = info.base + info.size;
    if (end <= address) throw std::runtime_error("alchemy-fx: guest heap block outside its reservation");
    std::unique_lock lock(shared_->heap_lock);
    shared_->heap_segments[base] = end - base;
    return address;
}

void FxEngine::heap_release(std::uint64_t address) {
    if (!vm::heap_free(guest_heap(), host(address))) throw std::runtime_error("alchemy-fx: invalid guest heap block");
}

void FxEngine::flush_translations() {
    fx::runtime_prepare_exit();
    fx::cache_flush();
}

void FxEngine::invalidate_code(std::uint64_t address, std::uint64_t size) { fx::flush_guest_code(address, size); }

void FxEngine::jit_write_window(bool open) {
    if (!shared_->explicit_flush_active.load(std::memory_order_acquire)) {
        std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
        {
            std::lock_guard lock(shared_->explicit_flush_lock);
            if (!shared_->explicit_flush_active.load(std::memory_order_relaxed)) {
                ranges = shared_->map_jit_ranges;
                shared_->explicit_flush_active.store(true, std::memory_order_release);
            }
        }
        for (const auto& [begin, end] : ranges)
            if (end > begin) fx::register_explicit_flush_code_memory(begin, end - begin);
    }
    fx::guest_jit_write_window(open);
}

void FxEngine::code_copy(std::uint64_t copy, std::uint64_t source, std::uint64_t size) {
    fx::register_guest_code_copy(copy, source, size);
}

void FxEngine::protect_range(std::uint64_t address, std::uint64_t size, bool readable, bool writable,
                             bool executable) {
    std::unique_lock lock(shared_->memory_lock);
    const auto begin = align_down(address, kPage);
    const auto end = align_up(address + size, kPage);
    bool reservations = true;   // only Darwin reservations (reserve_at / reserve_anywhere) commit on demand
    for (auto cursor = begin; cursor < end;) {
        const auto* region = shared_->find(cursor);
        if (!region || !region->mapped) {
            std::ostringstream message;
            message << "partial protection outside mapped guest memory at 0x" << std::hex << cursor << " (range 0x"
                    << address << "+0x" << size << ')';
            throw std::runtime_error(message.str());
        }
        reservations = reservations && region->lazy && !region->shared;
        cursor = std::max(cursor + kPage, align_up(region->base + region->size, kPage));
    }
    if (readable || writable) {
        // Darwin commits on first touch: a large range made accessible (V8's
        // code range) or any part of one that is pending already stays
        // uncommitted until touched.
        const bool lazy = shared_->lazy_commit && reservations &&
                          (end - begin >= kLazyCommitMinimum || shared_->pending_overlaps(begin, end));
        shared_->provide(begin, end, protection(readable, writable), lazy);
    } else {
        shared_->forget_pending(begin, end);
        if (!shared_->protect_views(begin, end, vm::kNoAccess)) throw std::runtime_error("alchemy-fx: VirtualProtect failed");
    }
    // fx saved the guest's writable protection of pages it write-protected
    // (SMC): forget it, so neither an SMC fault nor the invalidation below
    // puts it back over the guest's new non-writable protection.
    if (!writable) fx::guest_protection_lowered(begin, end - begin);
    if (executable) fx::register_guest_code_memory(begin, end - begin);
    else unregister_code(begin, end);   // no longer guest code; drops its translations
    if (writable && executable) fx::invalidate_guest_code(begin, end - begin);
}

bool FxEngine::reserve_at(std::uint64_t base, std::uint64_t size, bool readable, bool writable) {
    std::unique_lock lock(shared_->memory_lock);
    return shared_->reserve_at(base, size, readable, writable);
}

void FxEngine::unmap_range(std::uint64_t address, std::uint64_t size) {
    if (!size || address % kPage || address + size < address)
        throw std::invalid_argument("alchemy-fx: a partial unmap must be page aligned");
    std::unique_lock lock(shared_->memory_lock);
    shared_->unmap_range(address, align_up(address + size, kPage));
}

void FxEngine::replace_range(std::uint64_t address, std::uint64_t size, bool readable, bool writable,
                             bool executable) {
    if (!size || address % kPage || address + size < address)
        throw std::invalid_argument("alchemy-fx: a replaced range must be page aligned");
    std::unique_lock lock(shared_->memory_lock);
    const auto end = align_up(address + size, kPage);
    // MAP_FIXED often replaces an entire PROT_NONE reservation. A host
    // allocation can take the address between release and reserve even
    // while memory_lock excludes every other guest mapping operation.
    shared_->remove_mappings(address, end);
    try {
        if (!shared_->reserve_at(address, end - address, readable, writable)) {
            std::ostringstream message;
            message << "alchemy-fx: cannot map the replaced range 0x" << std::hex << address << "+0x" << size;
            throw std::runtime_error(message.str());
        }
    } catch (...) {
        shared_->release_empty(address, end);
        throw;
    }
    if (executable) fx::register_guest_code_memory(address, end - address);
}

void FxEngine::discard_range(std::uint64_t address, std::uint64_t size) {
    std::unique_lock lock(shared_->memory_lock);
    const auto begin = align_down(address, kPage), end = align_up(address + size, kPage);
    for_each_committed_piece(begin, end, [this](std::uint64_t piece, std::uint64_t length) {
        vm::RegionInfo info;
        if (!vm::query(host(piece), info) || info.type != vm::Type::private_memory ||
            !shared_->ours(piece))
            return;
        // Pages of translated code would come back as zeros under their translations.
        fx::invalidate_guest_code(piece, length);
        // Pending ranges give the commit back: their pages read as zeros on
        // the next touch, which commits them again. Elsewhere the host may drop
        // the contents but keeps the commit.
        const auto piece_end = piece + length;
        for (auto at = piece; at < piece_end;) {
            if (const auto* entry = shared_->pending_at(at)) {
                const auto run_end = std::min(piece_end, entry->second.end);
                std::unique_lock commit_guard(shared_->commit_lock);
                vm::decommit(host(at), static_cast<std::size_t>(run_end - at));
                at = run_end;
            } else {
                const auto run_end = shared_->next_pending(at, piece_end);
                vm::discard(host(at), static_cast<std::size_t>(run_end - at));
                at = run_end;
            }
        }
    });
}

namespace {
// The guest's view of one host page run: what Darwin's map entry would say.
struct GuestView {
    bool readable{}, writable{}, executable{};
    bool operator==(const GuestView&) const = default;
};
// Host state of the vm::query run at `page`, as the guest sees it: fx's
// SMC write protection of translated pages (host read-only) is the guest's
// own protection; code registration supplies execute. `uniform` is false
// when pages of the run may differ (read-only runs may hold SMC-protected
// pages; code registration may start inside), so the caller steps per page.
// `pending`: the protection of an uncommitted page committed on first touch
// (FxEngine::Shared::pending), else 0.
GuestView guest_view(const vm::RegionInfo& info, std::uint64_t page, bool region_executable,
                     vm::Protection pending = 0) {
    auto protect = info.committed() ? (info.protect & 0xff) : pending ? pending : vm::kNoAccess;
    if (protect == vm::kReadOnly && info.committed())
        if (const auto saved = fx::guest_page_protection(page)) protect = saved & 0xff;
    GuestView view;
    view.writable = protect == vm::kReadWrite || protect == vm::kWriteCopy || protect == vm::kExecuteReadWrite;
    view.readable = view.writable || protect == vm::kReadOnly || protect == vm::kExecuteRead;
    view.executable = region_executable || ((info.committed() || pending) && fx::is_guest_code(page));
    return view;
}
struct ViewRun { GuestView view; std::uint64_t begin{}, end{}; };
// The run of pages around `page` (inside [low, high)) with one guest view:
// whole vm::query runs where they are uniform, single pages otherwise.
// Uncommitted runs split where pending ranges begin and end.
std::optional<ViewRun> view_run(const FxEngine::Shared& shared, std::uint64_t page, std::uint64_t low,
                                std::uint64_t high, bool region_executable) {
    vm::RegionInfo info;
    if (!vm::query(host(page), info)) return std::nullopt;
    auto run_begin = std::max(low, info.base);
    auto run_end = std::min(high, info.base + info.size);
    vm::Protection pending = 0;
    if (!info.committed()) {
        if (const auto* entry = shared.pending_at(page)) {
            pending = entry->second.protection;
            run_begin = std::max(run_begin, entry->first);
            run_end = std::min(run_end, entry->second.end);
        } else {
            // Between the pending ranges around `page` (they are disjoint and sorted).
            run_end = shared.next_pending(page, run_end);
            if (auto it = shared.pending.upper_bound(page); it != shared.pending.begin())
                run_begin = std::max(run_begin, std::prev(it)->second.end);
        }
    }
    auto view = guest_view(info, page, region_executable, pending);
    if (info.committed() && (info.protect & 0xff) == vm::kReadOnly && shared.visible_file_write(page))
        view.writable = true;
    const bool coded = info.committed() || pending;
    const bool uniform = (!info.committed() || (info.protect & 0xff) != vm::kReadOnly) &&
                         (region_executable || !coded ||
                          fx::is_guest_code(run_begin) == fx::is_guest_code(run_end - 1));
    if (uniform || run_end - run_begin > (64ULL << 20)) return ViewRun{view, run_begin, run_end};
    return ViewRun{view, page, std::min(high, page + kPage)};
}
} // namespace

std::optional<GuestMemory::RegionInfo> FxEngine::region_from(std::uint64_t address) const {
    std::shared_lock lock(shared_->memory_lock);
    // The guest region containing `address`, else the lowest one above it.
    const Region* found = nullptr;
    auto it = shared_->regions.upper_bound(address);
    if (it != shared_->regions.begin()) {
        const auto& before = std::prev(it)->second;
        if (address - before.base < std::max<std::uint64_t>(before.size, 1)) found = &before;
    }
    if (!found && it != shared_->regions.end()) found = &it->second;
    std::optional<RegionInfo> result;
    if (found) {
        result = RegionInfo{found->base, found->size, found->readable, found->writable, found->executable, false,
                            found->mapped};
        if (found->mapped && !found->stack && found->size >= kPage) {
            // Darwin splits map entries where protection changes (mprotect of
            // part of a mapping, of image data, fx-protected code pages): the
            // run of pages with the guest view of `address`.
            const auto low = align_down(found->base, kPage), high = align_up(found->base + found->size, kPage);
            const auto at = align_down(std::max(address, found->base), kPage);
            if (const auto run = view_run(*shared_, at, low, high, found->executable)) {
                auto begin = run->begin, end = run->end;
                while (begin > low) {
                    const auto previous = view_run(*shared_, begin - kPage, low, high, found->executable);
                    if (!previous || !(previous->view == run->view)) break;
                    begin = previous->begin;
                }
                while (end < high) {
                    const auto next = view_run(*shared_, end, low, high, found->executable);
                    if (!next || !(next->view == run->view)) break;
                    end = next->end;
                }
                begin = std::max(begin, found->base);
                end = std::min(end, found->base + found->size);
                result = RegionInfo{begin, end - begin, run->view.readable, run->view.writable, run->view.executable,
                                    false, true};
            }
        }
    }
    // Guest malloc heap reservations are guest memory too.
    std::shared_lock heap(shared_->heap_lock);
    auto segment = shared_->heap_segments.upper_bound(address);
    if (segment != shared_->heap_segments.begin() && address - std::prev(segment)->first < std::prev(segment)->second)
        --segment;
    if (segment != shared_->heap_segments.end() && (!result || segment->first < result->base) &&
        segment->first + segment->second > address)
        result = RegionInfo{segment->first, segment->second, true, true, false, false, false};
    return result;
}

std::uint64_t FxEngine::resident_bytes(std::uint64_t address, std::uint64_t size) const {
    std::shared_lock lock(shared_->memory_lock);
    std::uint64_t bytes = 0;
    for_each_committed_piece(align_down(address, kPage), align_up(address + size, kPage),
                             [&bytes](std::uint64_t, std::uint64_t length) { bytes += length; });
    return bytes;
}

std::uint8_t FxEngine::read8(std::uint64_t address) const {
    std::uint8_t value = 0;
    if (!guarded_move(&value, host(address), 1)) memory_fault("read", address);
    return value;
}

void FxEngine::write8(std::uint64_t address, std::uint8_t value) {
    if (!guarded_move(host(address), &value, 1)) memory_fault("write", address);
}

std::uint32_t FxEngine::read32(std::uint64_t address) const {
    std::uint32_t value = 0;
    if (!guarded_move(&value, host(address), 4)) memory_fault("read", address);
    return value;
}

std::uint64_t FxEngine::read64(std::uint64_t address) const {
    std::uint64_t value = 0;
    if (!guarded_move(&value, host(address), 8)) memory_fault("read", address);
    return value;
}

void FxEngine::write32(std::uint64_t address, std::uint32_t value) {
    if (!guarded_move(host(address), &value, 4)) memory_fault("write", address);
}

void FxEngine::write64(std::uint64_t address, std::uint64_t value) {
    if (!guarded_move(host(address), &value, 8)) memory_fault("write", address);
}

void FxEngine::read_bytes(std::uint64_t address, std::span<std::uint8_t> bytes) const {
    if (!bytes.empty() && !guarded_move(bytes.data(), host(address), bytes.size())) memory_fault("read", address);
}

void FxEngine::write_bytes(std::uint64_t address, std::span<const std::uint8_t> bytes) {
    if (!bytes.empty() && !guarded_move(host(address), bytes.data(), bytes.size())) memory_fault("write", address);
}

void FxEngine::fill_bytes(std::uint64_t address, std::uint8_t value, std::uint64_t count) {
    if (count && !guarded_fill(host(address), value, static_cast<std::size_t>(count))) memory_fault("write", address);
}

void FxEngine::copy_bytes(std::uint64_t destination, std::uint64_t source, std::uint64_t count, bool) {
    if (count && !guarded_move(host(destination), host(source), static_cast<std::size_t>(count)))
        memory_fault("copy", source);
}

std::size_t FxEngine::string_length(std::uint64_t address, unsigned character_bytes,
                                    std::size_t maximum_characters, bool* terminated) const {
    if (character_bytes != 1 && character_bytes != 2) throw std::runtime_error("invalid string character width");
    const auto length = guarded_length(static_cast<const std::uint8_t*>(host(address)), character_bytes,
                                       maximum_characters);
    if (length < 0) memory_fault("read", address);
    if (terminated) *terminated = static_cast<std::size_t>(length) < maximum_characters;
    return static_cast<std::size_t>(length);
}

std::vector<std::uint8_t> FxEngine::read_string(std::uint64_t address, unsigned character_bytes,
                                                std::size_t maximum_characters, bool* terminated) const {
    const auto length = string_length(address, character_bytes, maximum_characters, terminated);
    std::vector<std::uint8_t> bytes(length * character_bytes);
    read_bytes(address, bytes);
    return bytes;
}

} // namespace transmute
