#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/time.hpp"

#include <atomic>
#include <mutex>
#include <thread>

#include <algorithm>
#include <array>
#include <chrono>
#include <future>
#include <exception>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
constexpr auto forever = UINT64_MAX;
void require(bool value, std::string_view message) {
    if (!value) throw std::runtime_error(std::string(message));
}
struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process{engine, [](auto, auto bytes) -> alchemy::OutputResult {
        return {bytes.size(), 0};
    }};
    Fixture() { alchemy::install_darwin_dispatch(process); }
    std::uint64_t symbol(std::string_view name) {
        const auto value = process.resolve("/usr/lib/libSystem.B.dylib", name);
        require(value.has_value(), "missing dispatch function"); return value->address;
    }
    std::uint64_t call(std::string_view name, std::initializer_list<std::uint64_t> arguments = {}) {
        return engine.invoke_callback(symbol(name), std::span(arguments.begin(), arguments.size()));
    }
    template<class Operation> void rejected(Operation operation, std::string_view reason) {
        bool caught{};
        try { operation(); } catch (const std::runtime_error&) { caught = true; }
        require(caught, reason);
    }
};

void test_counting_and_ownership() {
    Fixture f;
    require(f.call("_dispatch_semaphore_create", {UINT64_MAX}) == 0, "negative semaphore count accepted");
    const auto semaphore = f.call("_dispatch_semaphore_create", {2});
    require(semaphore && f.engine.query_region(semaphore), "semaphore lacks guest storage");
    const auto alias = f.process.resolve("/usr/lib/system/libdispatch.dylib", "_dispatch_semaphore_wait");
    require(alias && alias->address == f.symbol("_dispatch_semaphore_wait"), "libdispatch identity does not share implementation");
    require(f.call("_dispatch_semaphore_wait", {semaphore, 0}) == 0 &&
        f.call("_dispatch_semaphore_wait", {semaphore, 0}) == 0 &&
        f.call("_dispatch_semaphore_wait", {semaphore, 0}) != 0, "semaphore permit accounting");
    require(f.call("_dispatch_semaphore_signal", {semaphore}) == 0 &&
        f.call("_dispatch_semaphore_wait", {semaphore, 0}) == 0, "nonblocking signal/wait");
    static_cast<void>(f.call("_dispatch_retain", {semaphore}));
    static_cast<void>(f.call("_dispatch_release", {semaphore}));
    require(f.call("_dispatch_semaphore_signal", {semaphore}) == 0, "retain did not keep semaphore alive");
    static_cast<void>(f.call("_dispatch_release", {semaphore}));
    require(!f.engine.query_region(semaphore), "last release retained guest object storage");
    f.rejected([&] { static_cast<void>(f.call("_dispatch_release", {semaphore})); }, "released handle survived");
    f.rejected([&] { static_cast<void>(f.call("_dispatch_semaphore_wait", {0, 0})); }, "null handle accepted");
    const auto full = f.call("_dispatch_semaphore_create", {INT64_MAX});
    f.rejected([&] { static_cast<void>(f.call("_dispatch_semaphore_signal", {full})); }, "semaphore count overflow accepted");
    static_cast<void>(f.call("_dispatch_release", {full}));
}

void test_deadlines() {
    Fixture f;
    require(f.call("_dispatch_time", {forever, 27}) == forever, "forever changed with delta");
    require(f.call("_dispatch_time", {1, 1ULL << 63}) == 1, "negative deadline underflow");
    require(f.call("_dispatch_time", {(1ULL << 63) - 4, 27}) == forever, "deadline overflow");
    const auto semaphore = f.call("_dispatch_semaphore_create", {0});
    const auto expired = f.call("_dispatch_time", {0, static_cast<std::uint64_t>(-1'000'000'000LL)});
    require(f.call("_dispatch_semaphore_wait", {semaphore, expired}) != 0, "expired deadline blocked");
    const auto finite = f.call("_dispatch_time", {0, 2'000'000});
    const auto start = std::chrono::steady_clock::now();
    require(f.call("_dispatch_semaphore_wait", {semaphore, finite}) != 0, "finite deadline succeeded without signal");
    require(std::chrono::steady_clock::now() - start < std::chrono::seconds(1), "finite deadline did not expire");
    const auto storage = f.process.allocate_guest(16);
    f.engine.write64(storage, 0); f.engine.write64(storage + 8, 0);
    const auto wall = f.call("_dispatch_walltime", {storage, 0});
    require(f.call("_dispatch_semaphore_wait", {semaphore, wall}) != 0, "past wall deadline blocked");
    f.engine.write64(storage + 8, 1'000'000'000);
    f.rejected([&] { static_cast<void>(f.call("_dispatch_walltime", {storage, 0})); }, "invalid timespec accepted");
    f.rejected([&] { static_cast<void>(f.call("_dispatch_walltime", {UINT64_MAX - 4, 0})); }, "overflowing timespec address accepted");
    require(f.call("_dispatch_semaphore_signal", {semaphore}) == 0 &&
        f.call("_dispatch_semaphore_wait", {semaphore, wall}) == 0, "timeout consumed a future permit or rejected an available one");
    // Darwin's encoding: wall times set bits 63 and 62; bit 63 alone is a continuous-clock deadline (as the Swift
    // concurrency runtime builds them), which waits on that clock and keeps it through dispatch_time.
    require((f.call("_dispatch_time", {forever - 1, 0}) >> 62) == 3 && (f.call("_dispatch_walltime", {0, 0}) >> 62) == 3,
            "wall times set bits 63 and 62");
    require((f.call("_dispatch_time", {0, 0}) >> 63) == 0, "DISPATCH_TIME_NOW is an uptime value");
    const auto continuous = (1ULL << 63) | (alchemy::host::time::continuous_ns() + 30'000'000);
    require(f.call("_dispatch_time", {continuous, 5}) == continuous + 5, "dispatch_time keeps the continuous clock");
    const auto begin = std::chrono::steady_clock::now();
    require(f.call("_dispatch_semaphore_wait", {semaphore, continuous}) != 0 &&
            std::chrono::steady_clock::now() - begin >= std::chrono::milliseconds(20), "a continuous-clock deadline waits on that clock");
    static_cast<void>(f.call("_dispatch_release", {semaphore}));
}

void test_concurrent_waiters() {
    Fixture f;
    const auto semaphore = f.call("_dispatch_semaphore_create", {0});
    const auto wait = f.symbol("_dispatch_semaphore_wait");
    std::vector<std::unique_ptr<transmute::ReferenceEngine>> workers;
    std::vector<std::future<std::uint64_t>> results;
    struct StopOnFailure {
        alchemy::ProcessContext& process;
        int exceptions{std::uncaught_exceptions()};
        ~StopOnFailure() { if (std::uncaught_exceptions() > exceptions) process.request_exit(1); }
    } cleanup{f.process};
    for (unsigned index = 0; index < 4; ++index) {
        workers.push_back(f.engine.fork_thread(0, 0));
        auto* engine = workers.back().get();
        results.push_back(std::async(std::launch::async, [=] {
            const std::array arguments{semaphore, forever};
            return engine->invoke_callback(wait, arguments);
        }));
    }
    // Give launched engines an opportunity to enter their waits. The assertions
    // accept either scheduling order; both stored permits and queued wakes count.
    for (auto& result : results)
        require(result.wait_for(std::chrono::milliseconds(2)) == std::future_status::timeout,
            "unsignaled concurrent wait completed");
    // Signals can precede waiter entry; either ordering must deliver one permit.
    for (unsigned index = 0; index < 4; ++index)
        require(f.call("_dispatch_semaphore_signal", {semaphore}) <= 1, "invalid signal result");
    for (auto& result : results) {
        if (result.wait_for(std::chrono::seconds(2)) != std::future_status::ready) {
            f.process.request_exit(1);
            throw std::runtime_error("dispatch lost a wakeup");
        }
        require(result.get() == 0, "concurrent wait failed");
    }
    require(f.call("_dispatch_semaphore_wait", {semaphore, 0}) != 0, "concurrent waits consumed too few permits");
    static_cast<void>(f.call("_dispatch_release", {semaphore}));
}

void test_worker_start_failure() {
    Fixture f;
    // Fail worker creation deterministically, then retry the same queue on
    // the main target. No real pthread or timing dependency is needed.
    unsigned attempts{}, calls{};
    static_cast<void>(f.process.install_function("_pthread_create", [&](auto& s, auto&) {
        ++attempts; s.x[0] = 35; // Darwin EAGAIN
    }));
    const auto body = f.process.install_function("test_dispatch_retry", [&](auto& s, auto&) {
        ++calls; s.x[0] = 0;
    });
    const auto queue = f.call("_dispatch_queue_create", {0, f.symbol("__dispatch_queue_attr_concurrent")});
    const auto group = f.call("_dispatch_group_create");
    f.call("_dispatch_queue_set_width", {queue, 2});
    const auto submit = [&] { f.call("_dispatch_group_async_f", {group, queue, 0, body}); };
    f.rejected(submit, "worker creation failure was swallowed");
    require(attempts == 1 && f.call("_dispatch_group_wait", {group, 0}) != 0,
            "group was left while work was still queued");
    f.call("_dispatch_suspend", {queue});
    submit();
    f.rejected([&] { f.call("_dispatch_resume", {queue}); }, "batch worker creation failure was swallowed");
    f.rejected([&] { f.call("_dispatch_barrier_sync_f", {queue, 0, body}); },
               "inline barrier gate survived failed worker creation");
    f.call("_dispatch_suspend", {queue});
    f.call("_dispatch_set_target_queue", {queue, f.symbol("__dispatch_main_q")});
    f.call("_dispatch_resume", {queue});
    require(attempts == 3 && alchemy::dispatch_main_queue_length(f.process) == 2,
            "a failed worker batch retained a drainer reservation");
    f.call("__dispatch_main_queue_callback_4CF");
    require(calls == 2 && f.call("_dispatch_group_wait", {group, 0}) == 0,
            "worker retry lost or duplicated group work");
    f.call("_dispatch_barrier_async_f", {queue, 0, body});
    f.call("__dispatch_main_queue_callback_4CF");
    require(calls == 3, "an abandoned inline gate held the queue's barrier slot");
    f.call("_dispatch_release", {group});
    f.call("_dispatch_release", {queue});

    // The target holds a drainer after its launch failed. Retrying it must
    // never run the failed submitter's now-expired synchronous context.
    const auto target = f.call("_dispatch_queue_create", {0, 0});
    const auto child = f.call("_dispatch_queue_create_with_target$V2",
                              {0, f.symbol("__dispatch_queue_attr_concurrent"), target});
    unsigned stale{};
    const auto borrowed = f.process.install_function("test_expired_context", [&](auto&, auto&) { ++stale; });
    f.rejected([&] { f.call("_dispatch_barrier_async_and_wait_f", {child, 0x1234, borrowed}); },
               "target worker creation failure was swallowed");
    require(attempts == 4, "failed target submission did not reach worker startup");
    f.call("_dispatch_suspend", {target});
    f.call("_dispatch_set_target_queue", {target, f.symbol("__dispatch_main_q")});
    f.call("_dispatch_async_f", {child, 0, body});
    f.call("_dispatch_resume", {target});
    f.call("__dispatch_main_queue_callback_4CF");
    require(!stale && calls == 4, "target retry replayed a failed synchronous call or dropped subsequent work");
    f.call("_dispatch_release", {child});
    f.call("_dispatch_release", {target});
}

void test_timer_start_failure() {
    Fixture f;
    const auto queue = f.call("_dispatch_queue_create", {0, 0});
    const auto refs = [&] { return alchemy::dispatch_object_info(f.process, queue).value().references; };
    unsigned copies{}, releases{}, calls{};
    const auto body = f.process.install_function("test_delayed_block", [&](auto& s, auto&) {
        ++calls; s.x[0] = 0;
    });
    const auto block = f.process.allocate_guest(32);
    f.engine.write64(block + 16, body);
    static_cast<void>(f.process.install_function("__Block_copy", [&](auto&, auto&) { ++copies; }));
    static_cast<void>(f.process.install_function("__Block_release", [&](auto& s, auto&) {
        require(s.x[0] == block && refs() != 0, "timer released the wrong block or lost its queue");
        ++releases; s.x[0] = 0;
    }));
    // Capture successful starts and enter them explicitly. A late thread from
    // a failed detach must not service a subsequent launch.
    bool allow_start{}, fail_detach{}, reentered{};
    std::uint64_t entry{}, argument{};
    static_cast<void>(f.process.install_function("_pthread_create", [&](auto& s, auto& memory) {
        if (!allow_start) { s.x[0] = 35; return; } // Darwin EAGAIN
        allow_start = false;
        if (!reentered) {
            // A pthread introspection hook can call dispatch before create returns.
            f.rejected([&] { f.call("_dispatch_after_f", {0, queue, 0, body}); }, "nested timer start succeeded");
            reentered = true;
        }
        entry = s.x[2]; argument = s.x[3];
        memory.write64(s.x[0], 42); s.x[0] = 0;
    }));
    static_cast<void>(f.process.install_function("_pthread_detach", [&](auto& s, auto&) {
        if (fail_detach) throw std::runtime_error("test detach failure");
        s.x[0] = 0;
    }));
    const auto submit = [&] { f.call("_dispatch_after", {0, queue, block}); };
    f.rejected(submit, "timer creation failure was swallowed");
    require(copies == 1 && releases == 1 && refs() == 1, "failed timer retained block or queue");
    const auto pressure = f.symbol("__dispatch_source_type_memorypressure");
    for (unsigned i = 0; i < 2; ++i) {
        f.rejected([&] { f.call("_dispatch_source_create", {pressure, 0, 1, queue}); },
                   "failed poll timer prevented a fresh launch");
        require(refs() == 1, "failed poll timer retained its source target");
    }

    allow_start = fail_detach = true;
    f.rejected(submit, "timer detach failure was swallowed");
    const auto stale = argument;
    allow_start = true; fail_detach = false;
    submit();
    static_cast<void>(f.engine.invoke_callback(entry, stale));
    require(reentered && copies == 3 && releases == 2 && refs() == 2, "stale timer claimed the retry");
    // Both ready deliveries belong to the same batch. The unrelated main
    // queue must get its work, and the future timer must be cancelled.
    f.call("_dispatch_after_f", {0, f.symbol("__dispatch_main_q"), 0, body});
    f.call("_dispatch_after", {f.call("_dispatch_time", {0, 60'000'000'000}), queue, block});
    // The timer hands the block to the queue. Worker startup fails, so the
    // queue must keep the block while the timer gives up its queue reference.
    f.rejected([&] { static_cast<void>(f.engine.invoke_callback(entry, argument)); }, "expected worker failure");
    require(refs() == 1 && copies == 4 && releases == 3 && !calls, "timer handoff lost block ownership");
    f.call("__dispatch_main_queue_callback_4CF");
    require(calls == 1, "failed timer skipped unrelated due work");
    f.call("_dispatch_suspend", {queue});
    f.call("_dispatch_set_target_queue", {queue, f.symbol("__dispatch_main_q")});
    f.call("_dispatch_resume", {queue});
    f.call("__dispatch_main_queue_callback_4CF");
    require(calls == 2 && releases == 4, "timer retry lost or duplicated work");

    f.process.request_exit(0);
    f.process.request_exit(2);
    require(f.process.requested_exit() == 0, "a later request replaced a successful process exit");
    submit(); // EAGAIN during shutdown drops the work without throwing.
    require(copies == 5 && releases == 5 && refs() == 1, "exiting timer leaked pending work");
    f.call("_dispatch_release", {queue});
    f.process.release_guest(block);
    require(!alchemy::dispatch_has_fork_state(f.process), "rejected timer left dispatch state behind");
}

void test_item_pools() {
    Fixture f;
    const auto main_queue = f.symbol("__dispatch_main_q");
    const auto per_item = f.call("_dispatch_queue_attr_make_with_autorelease_frequency", {0, 1});
    const auto never = f.call("_dispatch_queue_attr_make_with_autorelease_frequency", {0, 2});
    const auto target = f.call("_dispatch_queue_create_with_target$V2", {0, per_item, main_queue});
    const auto child = f.call("_dispatch_queue_create_with_target$V2", {0, 0, target});
    const auto manual = f.call("_dispatch_queue_create_with_target$V2", {0, never, target});
    const auto loop = f.call("_dispatch_workloop_create", {0});
    const auto group = f.call("_dispatch_group_create");
    std::string events;
    const auto body = f.process.install_function("test_item_body", [&](auto&, auto&) { events += 'B'; });
    f.call("_dispatch_async_and_wait_f", {loop, 0, body});
    require(events == "B", "workloop in a C-only process required libobjc");
    f.rejected([&] { f.call("_dispatch_workloop_set_autorelease_frequency", {loop, 2}); },
               "activated workloop changed frequency");

    constexpr auto objc = "/usr/lib/libobjc.A.dylib";
    bool fail_push{}, fail_pop{};
    static_cast<void>(f.process.install_function("_objc_autoreleasePoolPush", [&](auto& s, auto&) {
        events += '[';
        if (fail_push) throw std::runtime_error("pool push failure");
        s.x[0] = 0x1234;
    }, objc));
    static_cast<void>(f.process.install_function("_objc_autoreleasePoolPop", [&](auto& s, auto&) {
        require(s.x[0] == 0x1234, "pool popped with another token");
        events += ']';
        if (fail_pop) throw std::runtime_error("secondary pool failure");
    }, objc));
    events.clear();
    f.call("_dispatch_async_f", {manual, 0, body});
    f.call("_dispatch_async_f", {child, 0, body});
    f.call("_dispatch_async_f", {child, 0, body});
    f.call("__dispatch_main_queue_callback_4CF");
    require(events == "B[B][B]", "drainer pooled a NEVER child or combined distinct items");

    const auto block = f.process.allocate_guest(32);
    f.engine.write64(block + 16, f.process.install_function("test_pool_failure", [&](auto&, auto&) {
        events += 'F';
        throw std::runtime_error("original callback failure");
    }));
    static_cast<void>(f.process.install_function("__Block_copy", [&](auto&, auto&) { events += 'C'; }));
    static_cast<void>(f.process.install_function("__Block_release", [&](auto&, auto&) { events += 'R'; }));
    events.clear();
    fail_pop = true;
    f.call("_dispatch_group_async", {group, child, block});
    std::string failure;
    try { f.call("__dispatch_main_queue_callback_4CF"); }
    catch (const std::runtime_error& error) { failure = error.what(); }
    require(failure.find("original callback failure") != std::string::npos && events == "C[FR]",
            "pool cleanup skipped block disposal or masked the callback failure");
    require(!f.call("_dispatch_group_wait", {group, 0}), "pool failure stranded a group waiter");

    // Both failure paths must yield the source's delivery slot. An event
    // merged during registration and a subsequent cancel still have work.
    const auto source = f.call("_dispatch_source_create", {f.symbol("__dispatch_source_type_data_add"), 0, 0, child});
    f.call("_dispatch_source_set_registration_handler_f", {source, body});
    f.call("_dispatch_source_set_event_handler", {source, block});
    f.call("_dispatch_source_set_cancel_handler_f", {source, body});
    events.clear();
    fail_push = true;
    fail_pop = false;
    f.call("_dispatch_activate", {source});
    f.call("_dispatch_source_merge_data", {source, 1});
    f.rejected([&] { f.call("__dispatch_main_queue_callback_4CF"); }, "source ignored pool push failure");
    require(events == "[", "source ran without its pool or popped an unacquired token");
    fail_push = false;
    f.rejected([&] { f.call("__dispatch_main_queue_callback_4CF"); }, "source lost the pending event");
    require(events == "[[F]", "source callback failure leaked a pool");
    f.call("_dispatch_source_cancel", {source});
    f.call("_dispatch_release", {source});
    f.call("__dispatch_main_queue_callback_4CF");
    require(events == "[[F][BR]" && !f.engine.query_region(source),
            "failed source stranded cancellation, its handler block or storage");
    f.process.release_guest(block);
    for (const auto object : {group, manual, child, target}) f.call("_dispatch_release", {object});

    events.clear();
    const auto quit = f.process.install_function("test_pool_exit", [&](auto&, auto&) {
        events += 'Q';
        f.call("_dispatch_release", {loop});
        f.process.request_exit(0);
    });
    f.call("_dispatch_async_and_wait_f", {loop, 0, quit});
    require(events == "[Q", "dispatch entered the guest again after exit");
}

void test_pending_teardown() {
    std::weak_ptr<unsigned> lifetime;
    unsigned calls{};
    {
        Fixture f;
        // Only the provider's registered handler retains this token.
        auto token = std::make_shared<unsigned>();
        lifetime = token;
        alchemy::add_dispatch_reference_handler(f.process, [token](std::uint64_t, bool) {
            ++*token;
            return false;
        }, [] { return false; });
        token.reset();
        const auto body = f.process.install_function("test_pending_dispatch", [&](auto& s, auto&) {
            ++calls;
            s.x[0] = 0;
        });
        const auto main_queue = f.symbol("__dispatch_main_q");
        const auto queue = f.call("_dispatch_queue_create_with_target$V2", {0, 0, main_queue});
        f.call("_dispatch_async_f", {queue, 0, body});
        f.call("__dispatch_main_queue_callback_4CF");
        require(calls == 1 && !lifetime.expired(), "target callback lost its provider");

        // Neither the private drainer nor the source delivery will run.
        f.call("_dispatch_async_f", {queue, 0, body});
        const auto source = f.call("_dispatch_source_create", {f.symbol("__dispatch_source_type_data_add"), 0, 0, main_queue});
        f.call("_dispatch_source_set_event_handler_f", {source, body});
        f.call("_dispatch_activate", {source});
        f.call("_dispatch_source_merge_data", {source, 1});
        require(alchemy::dispatch_main_queue_length(f.process) == 2, "expected two undrained main queue items");
    }
    require(calls == 1 && lifetime.expired(), "pending work ran at teardown or retained the dispatch provider");
}

void test_shutdown() {
    Fixture f;
    require(!f.process.requested_exit(), "new process already reported an exit");
    const auto semaphore = f.call("_dispatch_semaphore_create", {0});
    auto worker = f.engine.fork_thread(0, 0);
    const auto wait = f.symbol("_dispatch_semaphore_wait");
    std::atomic<unsigned> published{};
    auto result = std::async(std::launch::async, [&] {
        const std::array arguments{semaphore, forever};
        // Workers unwind with GuestThreadStop; their pthread wrapper ends them without an error.
        try { static_cast<void>(worker->invoke_callback(wait, arguments)); }
        catch (const alchemy::GuestThreadStop&) {
            return f.process.requested_exit() == 1 && published.load(std::memory_order_relaxed) == 42;
        }
        catch (...) { return false; }
        return false;
    });
    published.store(42, std::memory_order_relaxed);
    f.process.request_exit(1);
    f.process.request_exit(2);
    require(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready && result.get(),
        "dispatch worker did not observe the first published shutdown");
    static_cast<void>(f.call("_dispatch_release", {semaphore}));
}

struct QueueFixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process{engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; }};
    alchemy::DarwinServices services{process};
    alchemy::DarwinThreads threads{process};
    QueueFixture() { alchemy::install_darwin_dispatch(process); }
    std::uint64_t call(std::string_view name, std::initializer_list<std::uint64_t> arguments = {}) {
        const auto value = process.resolve("/usr/lib/libSystem.B.dylib", name);
        require(value.has_value(), "missing dispatch function");
        return engine.invoke_callback(value->address, std::span(arguments.begin(), arguments.size()));
    }
    std::uint64_t string(std::string_view value) {
        const auto address = process.allocate_guest(value.size() + 1);
        engine.write_bytes(address, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        static_cast<transmute::GuestMemory&>(engine).write8(address + value.size(), 0);
        return address;
    }
};

void test_queues() {
    QueueFixture f;
    std::mutex gate;
    std::vector<std::uint64_t> order;
    std::vector<std::uint64_t> threads;
    const auto work = f.process.install_function("test_dispatch_work", [&](auto& s, auto&) {
        std::lock_guard lock(gate); order.push_back(s.x[0]); threads.push_back(f.process.current_thread()->identity); s.x[0] = 0;
    });
    const auto wait_for = [&](std::size_t count) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        for (;;) {
            { std::lock_guard lock(gate); if (order.size() >= count) return; }
            require(std::chrono::steady_clock::now() < until, "dispatch work did not run");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    };
    const auto serial = f.call("_dispatch_queue_create", {f.string("test.serial"), 0});
    require(serial != 0, "serial queue");
    const auto label = f.call("_dispatch_queue_get_label", {serial});
    const auto bytes = f.engine.read_string(label, 1, 64);
    require(std::string(bytes.begin(), bytes.end()) == "test.serial", "queue label");
    for (std::uint64_t index = 0; index < 8; ++index) static_cast<void>(f.call("_dispatch_async_f", {serial, index, work}));
    wait_for(8);
    { std::lock_guard lock(gate);
      for (std::uint64_t index = 0; index < 8; ++index) require(order[index] == index, "serial queue reordered work");
      require(threads[0] != f.process.current_thread()->identity, "async work ran on the caller"); }
    static_cast<void>(f.call("_dispatch_sync_f", {serial, 100, work}));
    { std::lock_guard lock(gate); require(order.back() == 100 && threads.back() == f.process.current_thread()->identity, "dispatch_sync runs inline after queued work"); }
    const auto global = f.call("_dispatch_get_global_queue", {0, 0});
    require(global && f.call("_dispatch_get_global_queue", {0, 1}) == 0, "global queue flags");
    // DISPATCH_QUEUE_COOPERATIVE (0x4, the Swift concurrency runtime's flag): the same global queues.
    require(f.call("_dispatch_get_global_queue", {0x19, 4}) == f.call("_dispatch_get_global_queue", {0x19, 0}) &&
            f.call("_dispatch_get_global_queue", {0x19, 4}) != 0, "the cooperative global queues");
    const auto overcommit = f.call("_dispatch_get_global_queue", {2, 2});
    require(overcommit && overcommit == f.call("_dispatch_get_global_queue", {0x19, 2}) &&
            overcommit != f.call("_dispatch_get_global_queue", {2, 0}) &&
            f.call("_dispatch_queue_get_qos_class", {overcommit, 0}) == 0x19, "high priority overcommit queue");
    require(!f.call("_dispatch_get_global_queue", {0, 6}), "overcommit and cooperative flags conflict");
    const auto interactive = f.call("_dispatch_get_global_queue", {0x21, 0});
    require(interactive && f.call("_dispatch_queue_get_qos_class", {interactive, 0}) == 0x21, "interactive queue QoS");
    const auto minimum = f.call("_dispatch_queue_attr_make_with_qos_class", {0, 0x11, 0xfffffff1u});
    require(minimum && minimum != f.call("_dispatch_queue_attr_make_with_qos_class", {0, 0x11, 0}),
            "queue attribute identity includes the signed relative priority");
    require(!f.call("_dispatch_queue_attr_make_with_qos_class", {0, 0x11, 0xfffffff0u}) &&
            !f.call("_dispatch_queue_attr_make_with_qos_class", {0, 0x11, 1}) &&
            !f.call("_dispatch_queue_attr_make_with_qos_class", {0, 0x22, 0}), "invalid queue QoS attributes");
    const auto utility = f.call("_dispatch_queue_create", {0, minimum});
    const auto priority = f.process.allocate_guest(4);
    require(f.call("_dispatch_queue_get_qos_class", {utility, priority}) == 0x11 &&
            f.engine.read32(priority) == 0xfffffff1u, "queue QoS relative priority round trip");
    f.process.release_guest(priority);
    static_cast<void>(f.call("_dispatch_release", {utility}));
    // dispatch_queue_set_width: a concurrent queue limited to one item at a time.
    {
        static std::atomic<int> running{0}, most{0}, done{0};
        const auto measured = f.process.install_function("test_dispatch_width_work", [](auto& s, auto&) {
            const auto now = ++running;
            for (auto seen = most.load(); now > seen && !most.compare_exchange_weak(seen, now);) {}
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
            --running; ++done; s.x[0] = 0;
        });
        const auto attribute = f.process.resolve("/usr/lib/libSystem.B.dylib", "__dispatch_queue_attr_concurrent")->address;
        const auto narrow = f.call("_dispatch_queue_create", {f.string("test.width"), attribute});
        static_cast<void>(f.call("_dispatch_queue_set_width", {narrow, 1}));
        for (std::uint64_t index = 0; index < 6; ++index) static_cast<void>(f.call("_dispatch_async_f", {narrow, index, measured}));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (done < 6) {
            require(std::chrono::steady_clock::now() < until, "width-limited work did not run");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        require(most == 1, "a width-1 concurrent queue ran two items at once");
        static_cast<void>(f.call("_dispatch_queue_set_width", {narrow, static_cast<std::uint64_t>(-3)}));   // MAX_LOGICAL_CPUS
        static_cast<void>(f.call("_dispatch_release", {narrow}));
    }
    for (std::uint64_t index = 0; index < 16; ++index) static_cast<void>(f.call("_dispatch_async_f", {global, 1000 + index, work}));
    wait_for(25);
    const auto start = std::chrono::steady_clock::now();
    const auto when = f.call("_dispatch_time", {0, 20'000'000});
    static_cast<void>(f.call("_dispatch_after_f", {when, serial, 200, work}));
    wait_for(26);
    require(std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(19), "dispatch_after fired early");
    // A global (compiler-emitted) block: Block_copy keeps it, its invoke receives the block.
    const auto block = f.process.allocate_guest(32), descriptor = f.process.allocate_guest(16);
    f.engine.write64(descriptor, 0); f.engine.write64(descriptor + 8, 32);
    f.engine.write64(block, f.process.resolve("/usr/lib/libSystem.B.dylib", "__NSConcreteGlobalBlock")->address);
    f.engine.write32(block + 8, 1U << 28); f.engine.write32(block + 12, 0); f.engine.write64(block + 16, work); f.engine.write64(block + 24, descriptor);
    static_cast<void>(f.call("_dispatch_async", {serial, block}));
    wait_for(27);
    { std::lock_guard lock(gate); require(order.back() == block, "block invoke did not receive the block"); }
    // The main queue runs only when the main thread drains it.
    const auto main_queue = f.process.resolve("/usr/lib/libSystem.B.dylib", "__dispatch_main_q")->address;
    static_cast<void>(f.call("_dispatch_async_f", {main_queue, 300, work}));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    { std::lock_guard lock(gate); require(order.back() != 300, "main queue work ran without a drain"); }
    static_cast<void>(f.call("__dispatch_main_queue_callback_4CF", {0}));
    { std::lock_guard lock(gate); require(order.back() == 300 && threads.back() == f.process.current_thread()->identity, "main queue drain"); }
    static_cast<void>(f.call("_dispatch_release", {serial}));
    f.threads.join_workers();
}

// libdispatch's object.c: every object has a context, NULL until set, except the
// global and main queues; dispatch_resume ignores objects that are not queues or
// sources; a finalizer runs only when the context is non-NULL.
void test_object_semantics() {
    QueueFixture f;
    std::mutex gate;
    std::vector<std::uint64_t> finalized;
    const auto finalizer = f.process.install_function("test_dispatch_finalizer", [&](auto& s, auto&) {
        std::lock_guard lock(gate); finalized.push_back(s.x[0]); s.x[0] = 0;
    });
    const auto queue = f.call("_dispatch_queue_create", {f.string("test.context"), 0});
    const auto group = f.call("_dispatch_group_create");
    const auto semaphore = f.call("_dispatch_semaphore_create", {0});
    for (const auto object : {queue, group, semaphore})
        require(f.call("_dispatch_get_context", {object}) == 0, "a fresh object's context is not NULL");
    static_cast<void>(f.call("_dispatch_set_context", {semaphore, 0x5150}));
    require(f.call("_dispatch_get_context", {semaphore}) == 0x5150, "semaphore context");
    const auto global = f.call("_dispatch_get_global_queue", {0, 0});
    static_cast<void>(f.call("_dispatch_set_context", {global, 0x77}));
    require(f.call("_dispatch_get_context", {global}) == 0, "a global queue kept a context");
    static_cast<void>(f.call("_dispatch_resume", {group}));    // ignored, not an error
    static_cast<void>(f.call("_dispatch_suspend", {semaphore}));
    // The queue's context stays NULL: its finalizer must not run; the semaphore's and
    // the group's run with their contexts.
    static_cast<void>(f.call("_dispatch_set_context", {group, 0x6160}));
    for (const auto object : {queue, group, semaphore}) static_cast<void>(f.call("_dispatch_set_finalizer_f", {object, finalizer}));
    for (const auto object : {queue, group, semaphore}) static_cast<void>(f.call("_dispatch_release", {object}));
    std::lock_guard lock(gate);
    require(finalized.size() == 2 && std::find(finalized.begin(), finalized.end(), 0x5150) != finalized.end() &&
            std::find(finalized.begin(), finalized.end(), 0x6160) != finalized.end(), "finalizers by context");

    // 4 distinct global priority queues: HIGH(2), DEFAULT(0), LOW(-2), BACKGROUND(INT16_MIN).
    const auto q_high = f.call("_dispatch_get_global_queue", {2, 0});
    const auto q_def = f.call("_dispatch_get_global_queue", {0, 0});
    const auto q_low = f.call("_dispatch_get_global_queue", {static_cast<std::uint64_t>(-2), 0});
    const auto q_bg = f.call("_dispatch_get_global_queue", {static_cast<std::uint64_t>(static_cast<std::int64_t>(INT16_MIN)), 0});
    require(q_high && q_def && q_low && q_bg, "missing global priority queue");
    require(q_high != q_def && q_def != q_low && q_low != q_bg, "global priority queues must be distinct");
    require(f.call("_dispatch_get_global_queue", {0x09, 0}) == q_bg, "QOS_CLASS_BACKGROUND did not map to background global queue");
    require(f.call("_dispatch_queue_get_qos_class", {q_bg, 0}) == 0x09, "background queue QoS mismatch");
}
} // namespace

int main() {
    try {
        test_counting_and_ownership(); test_deadlines(); test_concurrent_waiters(); test_queues(); test_object_semantics();
        test_worker_start_failure(); test_timer_start_failure(); test_item_pools(); test_pending_teardown(); test_shutdown();
        std::cout << "Alchemy dispatch tests passed\n"; return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
