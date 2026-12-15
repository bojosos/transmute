// libdispatch beyond queues, groups and sources (dispatch.cpp, dispatch_objects.cpp): dispatch
// blocks, queue assertions, attributes, target-queue hierarchies, finalizers, QoS, workloops,
// signal sources and the I/O conveniences.
#include "alchemy/darwin/kit/completion/runtime/tests/runtime_test_kit.hpp"
#include "alchemy/darwin/dispatch/install.hpp"
#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/path.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr Address forever = UINT64_MAX;
constexpr std::string_view sys = "/usr/lib/libSystem.B.dylib";

// Waits (polling, up to five seconds) until `done` holds.
template <class Condition> void eventually(Condition done, std::string_view what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) throw std::runtime_error("timed out: " + std::string(what));
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
}
// A libSystem call from a host body running on a guest worker thread: through that thread's
// engine (Fixture::libsystem calls on the main engine, as the main thread).
Address here(Fixture& f, std::string_view name, std::initializer_list<Address> arguments) {
    return alchemy::EngineAdapter(f.process.calling_engine()).call(f.symbol(sys, name), std::span(arguments.begin(), arguments.size()));
}
template <class Operation> bool stops(Operation operation) {
    try { operation(); } catch (const std::exception&) { return true; }
    return false;
}

void test_fork_state(Fixture& f) {
    const auto blocked = [&] { return alchemy::dispatch_has_fork_state(f.process); };
    const auto empty = f.libsystem("_dispatch_data_create", {0, 0, 0, 0});
    require(empty == f.symbol(sys, "__dispatch_data_empty") && !blocked(), "immortal dispatch data blocked fork");
    const auto data = f.libsystem("_dispatch_data_create", {f.c_string("abc"), 3, 0, 0});
    require(data && blocked(), "live dispatch data allowed fork");
    const auto map = f.libsystem("_dispatch_data_create_map", {data, 0, 0});
    f.libsystem("_dispatch_release", {data});
    require(f.libsystem("_dispatch_data_get_size", {map}) == 3 && blocked(), "live map lost its fork guard");
    f.call(alchemy::objc_library, "_objc_release", {map});
    require(!blocked(), "Objective-C release left a dispatch data fork guard");

    // Use the immortal main queue so that only the channel holds state.
    const auto main_queue = f.symbol(sys, "__dispatch_main_q");
    const auto channel = f.libsystem("_dispatch_io_create", {0, 1, main_queue, 0});
    require(channel && blocked(), "idle dispatch I/O channel allowed fork");
    f.libsystem("_dispatch_io_close", {channel, 0});
    require(blocked(), "a closed but retained channel allowed fork");
    f.libsystem("_dispatch_release", {channel});
    require(!blocked(), "last channel release left a fork guard");

    const auto cleanup = f.process.install_function("_dispatch_api_fork_cleanup", [](CpuState& s, GuestMemory&) {
        require(!s.x[1], "unexpected I/O cleanup error");
    });
    const auto pending = f.libsystem("_dispatch_io_create", {0, 1, main_queue, f.block(cleanup)});
    f.libsystem("_dispatch_release", {pending});
    require(blocked(), "pending dispatch I/O cleanup allowed fork");
    f.libsystem("__dispatch_main_queue_callback_4CF");
    require(!blocked(), "drained dispatch I/O cleanup left a fork guard");
}

void test_io_unwind(Fixture& f) {
    // Keep callbacks on the main thread. The actual I/O workers wait for
    // progress callbacks and must release their stream slots on an unwind.
    const auto queue = f.libsystem("_dispatch_queue_create_with_target$V2", {0, 0, f.symbol(sys, "__dispatch_main_q")});
    struct CallbackUnwind { Address block, first, second, third; };
    const auto fail = f.process.install_function("_dispatch_api_io_unwind", [](CpuState& s, GuestMemory&) {
        throw CallbackUnwind{s.x[0], s.x[1], s.x[2], s.x[3]};
    });
    const auto stack = f.block(fail);
    f.engine.write64(stack, f.symbol(sys, "__NSConcreteStackBlock"));
    f.engine.write32(stack + 8, 0);
    const auto block = f.libsystem("__Block_copy", {stack});
    require(block != stack && f.libsystem("_malloc_size", {block}) == 32, "I/O test needs an owned block");
    const auto drain = [&] {
        eventually([&] { return alchemy::dispatch_main_queue_length(f.process) != 0; }, "I/O delivery to main");
        f.libsystem("__dispatch_main_queue_callback_4CF");
    };
    const auto unwind = [&] {
        try { drain(); }
        catch (const CallbackUnwind& event) {
            require(event.block == block, "I/O replaced the handler during delivery");
            return event;
        }
        throw std::runtime_error("I/O lost the callback exception");
    };
    static unsigned barriers{};
    const auto barrier = f.block(f.process.install_function("_dispatch_api_io_unwind_barrier",
        [](CpuState&, GuestMemory&) { ++barriers; }));
    const auto ends = f.process.allocate_guest(8);
    require(!f.libsystem("_pipe", {ends}), "I/O failure pipe");
    const Address input = f.engine.read32(ends), output = f.engine.read32(ends + 4);
    const auto bytes = f.c_string("ab");
    const auto data = f.libsystem("_dispatch_data_create", {bytes, 2, 0, 0});
    require(stops([&] { f.libsystem("_dispatch_io_write", {0, 0, data, queue, block}); }),
            "I/O accepted an unknown channel");

    for (bool writing : {true, false}) {
        if (!writing) require(f.libsystem("_write", {output, bytes, 2}) == 2, "seed read after failed write");
        const auto channel = f.libsystem("_dispatch_io_create", {0, writing ? output : input, queue, 0});
        f.libsystem("_dispatch_io_set_high_water", {channel, 1});
        f.libsystem("_dispatch_io_set_low_water", {channel, 1});
        if (writing) f.libsystem("_dispatch_io_write", {channel, 0, data, queue, block});
        else f.libsystem("_dispatch_io_read", {channel, 0, 2, queue, block});
        f.libsystem("_dispatch_io_barrier", {channel, barrier});
        f.libsystem("_dispatch_io_close", {channel, 0});
        f.libsystem("_dispatch_release", {channel});
        const auto progress = unwind();
        require(!progress.first && progress.second && !progress.third, "expected nonterminal data before unwind");
        drain();
        require(barriers == (writing ? 1U : 2U), "failed I/O stranded a barrier");
    }

    f.libsystem("_dispatch_read", {input, 1, queue, block});
    const auto result = unwind();
    require(result.first && !result.second, "one-shot read did not deliver data");

    const auto channel = f.libsystem("_dispatch_io_create", {0, output, queue, block});
    f.libsystem("_dispatch_io_barrier", {channel, block});
    f.libsystem("_dispatch_io_barrier", {channel, barrier});
    f.libsystem("_dispatch_io_close", {channel, 1});
    f.libsystem("_dispatch_io_write", {channel, 0, data, queue, block});
    f.libsystem("_dispatch_release", {channel});
    unwind(); // failing barrier
    const auto canceled = unwind();
    require(canceled.first && canceled.second == data && canceled.third == 89, "closed write lost its cancellation");
    require(!unwind().first && barriers == 3, "barrier unwind stranded later work or cleanup");

    f.libsystem("_close", {input});
    f.libsystem("_close", {output});
    f.process.release_guest(ends);
    f.process.release_guest(bytes);
    f.libsystem("_dispatch_release", {data});
    f.libsystem("_dispatch_release", {queue});
    f.libsystem("__Block_release", {block});
    require(!f.libsystem("_malloc_size", {block}), "failed I/O leaked a copied block");
    eventually([&] { return !alchemy::dispatch_has_fork_state(f.process); }, "failed I/O retained data, queue or channel");
}

void test_blocks(Fixture& f) {
    static std::atomic<int> runs{0}, notified{0};
    const auto body = f.process.install_function("_dispatch_api_body", [](CpuState& s, GuestMemory&) { ++runs; s.x[0] = 0; });
    const auto note = f.process.install_function("_dispatch_api_note", [](CpuState& s, GuestMemory&) { ++notified; s.x[0] = 0; });
    const auto noop = f.process.install_function("_dispatch_api_noop", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.blocks"), 0});
    const auto block = f.libsystem("_dispatch_block_create", {0, f.block(body)});
    require(block && f.libsystem("_malloc_size", {block}) == 32, "dispatch_block_create heap ownership");
    require(f.libsystem("_dispatch_block_wait", {block, 0}) != 0, "a block not yet run has not finished");
    f.libsystem("_dispatch_block_notify", {block, queue, f.block(note)});
    f.libsystem("_dispatch_async", {queue, block});
    require(f.libsystem("_dispatch_block_wait", {block, forever}) == 0 && runs == 1, "dispatch_block_wait returns once the block ran");
    f.libsystem("_dispatch_sync_f", {queue, 0, noop});
    eventually([] { return notified == 1; }, "dispatch_block_notify submits its block");
    // A notification added after the block finished is submitted at once.
    f.libsystem("_dispatch_block_notify", {block, queue, f.block(note)});
    eventually([] { return notified == 2; }, "dispatch_block_notify after completion");
    // A cancelled block returns at once when invoked, and counts as finished.
    const auto cancelled = f.libsystem("_dispatch_block_create", {0, f.block(body)});
    require(f.libsystem("_dispatch_block_testcancel", {cancelled}) == 0, "not cancelled yet");
    f.libsystem("_dispatch_block_cancel", {cancelled});
    require(f.libsystem("_dispatch_block_testcancel", {cancelled}) == 1, "dispatch_block_testcancel");
    f.libsystem("_dispatch_sync", {queue, cancelled});
    require(runs == 1 && f.libsystem("_dispatch_block_wait", {cancelled, 0}) == 0, "a cancelled block does not run");
    f.libsystem("_dispatch_block_perform", {0, f.block(body)});
    require(runs == 2, "dispatch_block_perform runs the block");
    require(f.libsystem("_dispatch_block_create", {0x400, f.block(body)}) == 0, "unknown flags make no block");
    const auto qos = f.libsystem("_dispatch_block_create_with_qos_class", {0, 0x19, 0, f.block(body)});
    require(qos != 0, "dispatch_block_create_with_qos_class");
    for (const auto made : {block, cancelled, qos}) {
        f.libsystem("__Block_release", {made});
        require(!f.libsystem("_malloc_size", {made}), "released dispatch block retained its heap allocation");
    }
    f.libsystem("_dispatch_release", {queue});
}

void test_queue_admission(Fixture& f) {
    // Each activation becomes one main-queue item. Count reservations before
    // allowing a drainer to run, independently of host CPU count and timing.
    const auto main_queue = f.symbol(sys, "__dispatch_main_q");
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    const auto queue = f.libsystem("_dispatch_queue_create_with_target$V2", {0, concurrent, main_queue});
    const auto pending = [&] { return alchemy::dispatch_main_queue_length(f.process); };
    f.libsystem("_dispatch_queue_set_width", {queue, 2});
    f.libsystem("_dispatch_suspend", {queue});
    static Address order{};
    const auto append = f.process.install_function("_dispatch_api_admit", [&f, queue](CpuState& s, GuestMemory&) {
        if (s.x[0] == 6) here(f, "_dispatch_assert_queue_barrier", {queue});
        order = order * 10 + s.x[0]; s.x[0] = 0;
    });
    const auto pause = f.process.install_function("_dispatch_api_pause", [&f, queue, append](CpuState& s, GuestMemory&) {
        here(f, "_dispatch_assert_queue_barrier", {queue});
        here(f, "_dispatch_suspend", {queue});
        here(f, "_dispatch_async_f", {queue, 7, append});
        order = order * 10 + 2; s.x[0] = 0;
    });
    const auto flagged = f.libsystem("_dispatch_block_create", {1, f.block(pause)});
    f.libsystem("_dispatch_async_f", {queue, 1, append});
    f.libsystem("_dispatch_async", {queue, flagged});
    f.libsystem("__Block_release", {flagged});
    for (Address n = 3; n <= 5; ++n) f.libsystem("_dispatch_async_f", {queue, n, append});
    f.libsystem("_dispatch_barrier_async_f", {queue, 6, append});
    require(pending() == 0, "a suspended queue scheduled work");
    f.libsystem("_dispatch_resume", {queue});
    require(pending() == 1, "admitted work past a pending block barrier");
    f.libsystem("__dispatch_main_queue_callback_4CF");
    require(order == 12 && pending() == 0, "reentrant suspension lost its barrier or ran later work");
    f.libsystem("_dispatch_resume", {queue});
    require(pending() == 2, "resume did not reserve the available queue width");
    f.libsystem("_dispatch_async_f", {queue, 8, append});
    require(pending() == 2, "a saturated queue reserved an extra drainer");
    f.libsystem("__dispatch_main_queue_callback_4CF");
    require(order == 12345678 && pending() == 0, "queue lost or reordered work across barriers");
    f.libsystem("_dispatch_release", {queue});
}

void test_failed_work(Fixture& f) {
    // The main queue gives us explicit control of both drains. The serial
    // target must restart too, before the concurrent queue can run again.
    const auto main_queue = f.symbol(sys, "__dispatch_main_q");
    const auto serial = f.libsystem("_dispatch_queue_create_with_target$V2", {0, 0, main_queue});
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    const auto queue = f.libsystem("_dispatch_queue_create_with_target$V2", {0, concurrent, serial});
    f.libsystem("_dispatch_queue_set_width", {queue, 2});
    static int notes{};
    static Address order{};
    const auto fail = f.process.install_function("_dispatch_api_fail", [](CpuState&, GuestMemory&) {
        throw std::runtime_error("dispatch callback failed");
    });
    const auto note = f.process.install_function("_dispatch_api_failed_note", [](CpuState& s, GuestMemory&) {
        ++notes; s.x[0] = 0;
    });
    const auto append = f.process.install_function("_dispatch_api_append", [](CpuState& s, GuestMemory&) {
        order = order * 10 + s.x[0]; s.x[0] = 0;
    });
    const auto group = f.libsystem("_dispatch_group_create");
    const auto block = f.libsystem("_dispatch_block_create", {1, f.block(fail)});
    f.libsystem("_dispatch_block_notify", {block, main_queue, f.block(note)});
    f.libsystem("_dispatch_group_async", {group, queue, block});
    f.libsystem("_dispatch_group_notify_f", {group, main_queue, 0, note});
    f.libsystem("_dispatch_async_f", {queue, 1, append});
    f.libsystem("_dispatch_async_f", {queue, 2, append});
    f.libsystem("_dispatch_barrier_async_f", {queue, 3, append});
    const auto failed_drain = [&] {
        const auto error = failure_of([&] { f.libsystem("__dispatch_main_queue_callback_4CF"); });
        require(error.find("dispatch callback failed") != std::string::npos, "lost the original callback error");
    };
    failed_drain();
    require(!order && !notes, "work ran past an unwinding barrier");
    require(!f.libsystem("_dispatch_group_wait", {group, 0}) && !f.libsystem("_dispatch_block_wait", {block, 0}),
            "failed work left a group or block waiter pending");
    f.libsystem("__Block_release", {block});
    require(!f.libsystem("_malloc_size", {block}), "failed work leaked the queue's block reference");
    f.libsystem("__dispatch_main_queue_callback_4CF");
    require(order == 123 && notes == 2, "pending work or notifications stranded after a failed barrier");
    f.libsystem("_dispatch_async_f", {queue, 4, append});
    f.libsystem("__dispatch_main_queue_callback_4CF");
    require(order == 1234, "failed barrier left a phantom drainer");

    // A caller waiting for work run by a different thread must observe the
    // error too. Exercise the main queue directly and through a target.
    static std::atomic<int> result{};
    const auto waiter = f.process.install_function("_dispatch_api_failed_waiter", [&f, fail](CpuState& s, GuestMemory&) {
        const auto error = failure_of([&] { here(f, "_dispatch_sync_f", {s.x[0], 0, fail}); });
        result = error.find("dispatch callback failed") != std::string::npos ? 1 : -1;
        s.x[0] = 0;
    });
    const auto worker = f.libsystem("_dispatch_queue_create", {0, 0});
    for (const auto target : {main_queue, queue}) {
        result = 0;
        f.libsystem("_dispatch_async_f", {worker, target, waiter});
        eventually([&] { return alchemy::dispatch_main_queue_length(f.process) != 0; }, "sync submitted to main");
        failed_drain();
        eventually([] { return result.load() != 0; }, "failed sync wakes its caller");
        require(result == 1, "failed dispatch_sync reported success");
    }
    for (const auto object : {worker, group, queue, serial}) f.libsystem("_dispatch_release", {object});
}

void test_assertions(Fixture& f) {
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.assert"), 0});
    require(stops([&] { f.libsystem("_dispatch_assert_queue", {queue}); }), "dispatch_assert_queue off the queue stops");
    f.libsystem("_dispatch_assert_queue_not", {queue});
    f.libsystem("_dispatch_assert_queue", {f.symbol(sys, "__dispatch_main_q")});   // the main thread runs the main queue
    static Fixture* fixture;
    static Address probed;
    static bool inside_ok, not_stopped;
    fixture = &f; probed = queue;
    const auto probe = f.process.install_function("_dispatch_api_assert_probe", [](CpuState& s, GuestMemory&) {
        fixture->libsystem("_dispatch_assert_queue", {probed});
        fixture->libsystem("_dispatch_assert_queue_barrier", {probed});
        inside_ok = true;
        not_stopped = stops([] { fixture->libsystem("_dispatch_assert_queue_not", {probed}); });
        s.x[0] = 0;
    });
    f.libsystem("_dispatch_sync_f", {queue, 0, probe});
    require(inside_ok && not_stopped, "the assertions hold inside the queue's work");
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    probed = f.libsystem("_dispatch_queue_create", {f.c_string("api.barrier"), concurrent});
    const auto check_barrier = f.process.install_function("_dispatch_api_barrier_probe", [](CpuState& s, GuestMemory&) {
        inside_ok = !stops([] { fixture->libsystem("_dispatch_assert_queue_barrier", {probed}); });
        s.x[0] = 0;
    });
    f.libsystem("_dispatch_sync_f", {probed, 0, check_barrier});
    require(!inside_ok, "a lone ordinary concurrent item is not a barrier");
    f.libsystem("_dispatch_barrier_sync_f", {probed, 0, check_barrier});
    require(inside_ok, "a concurrent queue barrier passes dispatch_assert_queue_barrier");
    const auto flagged = f.libsystem("_dispatch_block_create", {1, f.block(check_barrier)});
    f.libsystem("_dispatch_sync", {probed, flagged});
    require(inside_ok, "DISPATCH_BLOCK_BARRIER survives dispatch_sync");
    f.libsystem("__Block_release", {flagged});
    f.libsystem("_dispatch_release", {probed});
    require(f.libsystem("_dispatch_get_current_queue") == f.symbol(sys, "__dispatch_main_q"), "dispatch_get_current_queue on the main thread");
    f.libsystem("_dispatch_release", {queue});
}

void test_attributes(Fixture& f) {
    static std::atomic<int> runs{0};
    const auto body = f.process.install_function("_dispatch_api_attr_body", [](CpuState& s, GuestMemory&) { ++runs; s.x[0] = 0; });
    const auto noop = f.process.install_function("_dispatch_api_attr_noop", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    const auto inactive = f.libsystem("_dispatch_queue_attr_make_initially_inactive", {0});
    require(inactive != 0, "dispatch_queue_attr_make_initially_inactive");
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.inactive"), inactive});
    f.libsystem("_dispatch_suspend", {queue});
    f.libsystem("_dispatch_resume", {queue});
    require(stops([&] { f.libsystem("_dispatch_resume", {queue}); }), "an inactive queue still needs activation");
    f.libsystem("_dispatch_async_f", {queue, 0, body});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(runs == 0, "an inactive queue holds its work");
    f.libsystem("_dispatch_activate", {queue});
    f.libsystem("_dispatch_sync_f", {queue, 0, noop});
    require(runs == 1, "dispatch_activate starts the queue");
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    const auto qos = f.libsystem("_dispatch_queue_attr_make_with_qos_class", {concurrent, 0x19, 0});
    const auto typed = f.libsystem("_dispatch_queue_create", {f.c_string("api.qos"), qos});
    const auto relative = f.process.allocate_guest(4);
    require(f.libsystem("_dispatch_queue_get_qos_class", {typed, relative}) == 0x19 &&
            f.libsystem("_dispatch_queue_get_qos_class", {f.symbol(sys, "__dispatch_main_q"), relative}) == 0x21, "dispatch_queue_get_qos_class");
    require(f.objc.object_class(typed) == f.cls("OS_dispatch_queue_concurrent"), "a QoS attribute keeps the queue concurrent");
    require(f.libsystem("_dispatch_queue_attr_make_with_autorelease_frequency", {0, 1}) != 0, "dispatch_queue_attr_make_with_autorelease_frequency");
    f.libsystem("_dispatch_set_qos_class_floor", {typed, 0x11, 0});
    // Workloops run their work in order, one item at a time.
    const auto workloop = f.libsystem("_dispatch_workloop_create", {f.c_string("api.workloop")});
    f.libsystem("_dispatch_async_f", {workloop, 0, body});
    f.libsystem("_dispatch_async_and_wait_f", {workloop, 0, body});
    require(runs == 3, "a workloop and dispatch_async_and_wait_f");
    for (const auto object : {queue, typed, workloop}) f.libsystem("_dispatch_release", {object});
}

void test_queue_priority(Fixture& f) {
    static Fixture* fixture = &f;
    static Address typed, probe;
    static std::atomic<int> matched{};
    const auto background = f.libsystem("_dispatch_get_global_queue", {0x09, 0});
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    const auto attr = f.libsystem("_dispatch_queue_attr_make_with_qos_class", {concurrent, 0x19, static_cast<Address>(-5)});
    typed = f.libsystem("_dispatch_queue_create", {f.c_string("api.priority"), attr});
    const auto child = f.libsystem("_dispatch_queue_create_with_target$V2", {f.c_string("api.inherit"), 0, typed});
    const auto inherited = f.libsystem("_dispatch_queue_create_with_target$V2", {f.c_string("api.background"), 0, background});
    require(f.libsystem("_dispatch_queue_get_qos_class", {inherited, 0}) == 0, "a global target does not set a declared QoS");
    probe = f.process.install_function("_dispatch_api_priority_probe", [](CpuState& s, GuestMemory&) {
        const auto thread = fixture->process.current_thread();
        if (thread->dispatch_qos == s.x[0] && thread->dispatch_relative == (s.x[0] == 0x19 ? -5 : 0)) ++matched;
        s.x[0] = 0;
    });
    const auto nested = f.process.install_function("_dispatch_api_priority_nested", [](CpuState& s, GuestMemory&) {
        const auto thread = fixture->process.current_thread();
        const auto initial = thread->effective_priority();
        const bool lower = initial < static_cast<std::int32_t>(s.x[0]);
        here(*fixture, "_dispatch_sync_f", {typed, 0x09, probe});
        here(*fixture, "_dispatch_async_and_wait_f", {typed, 0x19, probe});
        if (lower && thread->dispatch_qos == 0x09 && thread->dispatch_relative == 0 && thread->effective_priority() == initial) ++matched;
        s.x[0] = 0;
    });
    const auto caller = f.process.current_thread();
    const auto original = caller->effective_priority();
    const auto group = f.libsystem("_dispatch_group_create");
    static std::atomic<bool> ordinary_global{};
    const auto global_probe = f.process.install_function("_dispatch_api_global_block", [background](CpuState& s, GuestMemory&) {
        here(*fixture, "_dispatch_assert_queue", {background});
        ordinary_global = fixture->process.current_thread()->dispatch_qos == 0x09 &&
            stops([&] { here(*fixture, "_dispatch_assert_queue_barrier", {background}); });
        s.x[0] = 0;
    });
    const auto flagged = f.libsystem("_dispatch_block_create", {1, f.block(global_probe)});
    f.libsystem("_dispatch_group_async", {group, background, flagged});
    f.libsystem("__Block_release", {flagged});
    f.libsystem("_dispatch_group_async_f", {group, background, static_cast<Address>(original), nested});
    f.libsystem("_dispatch_group_async_f", {group, child, 0x19, probe});
    f.libsystem("_dispatch_group_async_f", {group, inherited, 0x09, probe});
    const auto deadline = f.libsystem("_dispatch_time", {0, 5'000'000'000ULL});
    require(f.libsystem("_dispatch_group_wait", {group, deadline}) == 0 && matched.exchange(0) == 5,
            "background work preserves caller priority across sync, adopts async-and-wait QoS and inherits private targets");
    require(ordinary_global, "global queues must ignore the block barrier flag and retain their QoS");
    f.libsystem("_dispatch_apply_f", {1, 0, caller->requested_qos, probe});
    require(matched.exchange(0) == 1, "DISPATCH_APPLY_AUTO follows the caller's QoS");
    f.libsystem("_dispatch_apply_f", {4, typed, 0x19, probe});
    require(matched == 4 && caller->dispatch_qos == 0 && caller->dispatch_relative == 0 && caller->effective_priority() == original,
            "dispatch_apply supplies queue QoS to every iteration and restores the caller");
    static bool invoked{};
    const auto fail = f.process.install_function("_dispatch_api_priority_failure", [](CpuState&, GuestMemory&) {
        invoked = fixture->process.current_thread()->dispatch_relative == -5;
        throw std::runtime_error("priority scope unwind");
    });
    require(stops([&] { f.libsystem("_dispatch_barrier_async_and_wait_f", {typed, 0, fail}); }) && invoked &&
            caller->dispatch_qos == 0 && caller->dispatch_relative == 0 && caller->effective_priority() == original,
            "failed work restores both priority fields");
    for (const auto object : {group, inherited, child, typed}) f.libsystem("_dispatch_release", {object});
}

void test_targets(Fixture& f) {
    static std::atomic<int> inside{0}, widest{0}, done{0};
    static Address seen{}, key{};
    static Fixture* fixture;
    fixture = &f;
    const auto body = f.process.install_function("_dispatch_api_target_body", [](CpuState& s, GuestMemory&) {
        const auto now = ++inside;
        for (int expected = widest; now > expected && !widest.compare_exchange_weak(expected, now);) {}
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        seen = here(*fixture, "_dispatch_get_specific", {key});
        --inside; ++done;
        s.x[0] = 0;
    });
    const auto noop = f.process.install_function("_dispatch_api_target_noop", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    const auto target = f.libsystem("_dispatch_queue_create", {f.c_string("api.target"), 0});
    const auto concurrent = f.symbol(sys, "__dispatch_queue_attr_concurrent");
    const auto first = f.libsystem("_dispatch_queue_create", {f.c_string("api.first"), concurrent});
    const auto second = f.libsystem("_dispatch_queue_create", {f.c_string("api.second"), 0});
    const auto fixed = f.libsystem("_dispatch_queue_create_with_target$V2", {f.c_string("api.fixed"), 0, target});
    require(stops([&] { f.libsystem("_dispatch_set_target_queue", {fixed, second}); }), "an active queue with a fixed target rejects retargeting");
    f.libsystem("_dispatch_release", {fixed});
    f.libsystem("_dispatch_set_target_queue", {first, target});
    f.libsystem("_dispatch_set_target_queue", {second, target});
    key = f.c_string("api.key");
    f.libsystem("_dispatch_queue_set_specific", {target, key, 0x4242, 0});
    for (int index = 0; index < 12; ++index) f.libsystem("_dispatch_async_f", {index % 2 ? first : second, 0, body});
    f.libsystem("_dispatch_sync_f", {first, 0, noop});
    f.libsystem("_dispatch_sync_f", {second, 0, noop});
    eventually([] { return done == 12; }, "work through a target queue");
    require(widest == 1, "a serial target runs its queues' work one item at a time");
    require(seen == 0x4242, "dispatch_get_specific finds the target's value");
    require(stops([&] { f.libsystem("_dispatch_set_target_queue", {target, first}); }), "a cycle of targets is refused");
    for (const auto object : {first, second, target}) f.libsystem("_dispatch_release", {object});
}

void test_finalizers(Fixture& f) {
    static std::atomic<Address> finalized{};
    const auto finalizer = f.process.install_function("_dispatch_api_finalizer", [](CpuState& s, GuestMemory&) { finalized = s.x[0]; s.x[0] = 0; });
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.finalizer"), 0});
    f.libsystem("_dispatch_set_context", {queue, 0x77});
    f.libsystem("_dispatch_set_finalizer_f", {queue, finalizer});
    f.libsystem("_dispatch_release", {queue});
    eventually([] { return finalized == 0x77; }, "the finalizer runs with the queue's context");
}

void test_signal_sources(Fixture& f) {
    static std::atomic<int> events{0};
    static std::atomic<Address> data{0};
    static Fixture* fixture;
    static Address source;
    fixture = &f;
    constexpr Address usr1 = 30;
    f.libsystem("_signal", {usr1, 1});   // SIG_IGN: the source still sees the signal
    const auto handler = f.process.install_function("_dispatch_api_signal_handler", [](CpuState& s, GuestMemory&) {
        data += here(*fixture, "_dispatch_source_get_data", {source});
        ++events;
        s.x[0] = 0;
    });
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.signal"), 0});
    source = f.libsystem("_dispatch_source_create", {f.symbol(sys, "__dispatch_source_type_signal"), usr1, 0, queue});
    require(source != 0, "DISPATCH_SOURCE_TYPE_SIGNAL");
    require(f.libsystem("_dispatch_source_create", {f.symbol(sys, "__dispatch_source_type_signal"), 40, 0, queue}) == 0, "an invalid signal number");
    // DISPATCH_SOURCE_TYPE_VM: only DISPATCH_VM_PRESSURE; dispatch_debug writes the object and the message.
    const auto vm = f.libsystem("_dispatch_source_create", {f.symbol(sys, "__dispatch_source_type_vm"), 0, 0x80000000ULL, queue});
    require(vm != 0 && f.libsystem("_dispatch_source_create", {f.symbol(sys, "__dispatch_source_type_vm"), 0, 1, queue}) == 0,
            "DISPATCH_SOURCE_TYPE_VM masks");
    static_cast<void>(f.libsystem("_dispatch_activate", {vm}));   // a source starts inactive; releasing it so is a crash
    static_cast<void>(f.libsystem("_dispatch_source_cancel", {vm}));
    static_cast<void>(f.libsystem("_dispatch_release", {vm}));
    const auto arguments = f.process.allocate_guest(8);
    f.engine.write64(arguments, 7);
    static_cast<void>(f.libsystem("_dispatch_debugv", {queue, f.c_string("debug %d"), arguments}));
    f.libsystem("_dispatch_source_set_event_handler_f", {source, handler});
    f.libsystem("_dispatch_activate", {source});
    f.libsystem("_raise", {usr1});
    f.libsystem("_raise", {usr1});
    eventually([] { return data == 2; }, "two deliveries reach the source");
    const auto extended = f.process.allocate_guest(32);
    f.process.calling_engine().fill_bytes(extended, 0xff, 32);
    require(f.libsystem("_dispatch_source_get_extended_data", {source, extended, 32}) == 16 &&
            f.process.calling_engine().read64(extended + 8) == 0 && f.process.calling_engine().read64(extended + 16) == ~0ULL,
            "dispatch_source_get_extended_data: {data, status}, 16 bytes");
    f.libsystem("_dispatch_source_cancel", {source});
    f.libsystem("_dispatch_release", {source});
    f.libsystem("_dispatch_release", {queue});
}

void test_io(Fixture& f) {
    const auto directory = std::filesystem::temp_directory_path() / "alchemy-dispatch-api";
    std::error_code ignored;
    std::filesystem::remove_all(directory, ignored);
    std::filesystem::create_directories(directory);
    const auto path = directory / "input.txt";
    { std::ofstream file(path, std::ios::binary); file << "hello dispatch io"; }
    static std::mutex mutex;
    static std::vector<Address> sizes;
    static std::atomic<bool> finished{false}, barrier_ran{false}, cleaned{false}, read_done{false}, written{false};
    static std::atomic<Address> read_size{0};
    static Fixture* fixture;
    fixture = &f;
    const auto handler = f.process.install_function("_dispatch_api_io_handler", [](CpuState& s, GuestMemory&) {
        // ^(bool done, dispatch_data_t data, int error)
        if (s.x[2]) { std::lock_guard lock(mutex); if (const auto size = here(*fixture, "_dispatch_data_get_size", {s.x[2]})) sizes.push_back(size); }
        if (s.x[1] & 1) finished = static_cast<std::uint32_t>(s.x[3]) == 0;
        s.x[0] = 0;
    });
    const auto barrier = f.process.install_function("_dispatch_api_io_barrier", [](CpuState& s, GuestMemory&) { barrier_ran = finished.load(); s.x[0] = 0; });
    const auto cleanup = f.process.install_function("_dispatch_api_io_cleanup", [](CpuState& s, GuestMemory&) { cleaned = s.x[1] == 0; s.x[0] = 0; });
    const auto queue = f.libsystem("_dispatch_queue_create", {f.c_string("api.io"), 0});
    const auto channel = f.libsystem("_dispatch_io_create_with_path", {0, f.c_string(alchemy::guest_path_string(path)), 0, 0, queue, f.block(cleanup)});
    require(channel != 0, "dispatch_io_create_with_path");
    f.libsystem("_dispatch_io_set_high_water", {channel, 4});
    f.libsystem("_dispatch_io_read", {channel, 0, UINT64_MAX, queue, f.block(handler)});
    f.libsystem("_dispatch_io_barrier", {channel, f.block(barrier)});
    eventually([] { return finished.load() && barrier_ran.load(); }, "a path channel reads, then its barrier runs");
    {
        std::lock_guard lock(mutex);
        Address total{};
        for (const auto size : sizes) { require(size <= 4, "the high-water mark caps each delivery"); total += size; }
        require(total == 17, "the whole file was delivered");
    }
    f.libsystem("_dispatch_io_close", {channel, 0});
    f.libsystem("_dispatch_release", {channel});
    eventually([] { return cleaned.load(); }, "the cleanup handler runs after close");
    require(f.libsystem("_dispatch_io_create_with_path", {0, f.c_string("relative.txt"), 0, 0, queue, 0}) == 0, "a relative path makes no channel");
    // dispatch_read / dispatch_write: one handler call with all the data.
    const auto read_handler = f.process.install_function("_dispatch_api_read_handler", [](CpuState& s, GuestMemory&) {
        // ^(dispatch_data_t data, int error)
        read_size = s.x[1] ? here(*fixture, "_dispatch_data_get_size", {s.x[1]}) : 0;
        read_done = static_cast<std::uint32_t>(s.x[2]) == 0;
        s.x[0] = 0;
    });
    const auto descriptor = f.libsystem("_open", {f.c_string(alchemy::guest_path_string(path)), 0, 0});
    f.libsystem("_dispatch_read", {descriptor, UINT64_MAX, queue, f.block(read_handler)});
    eventually([] { return read_done.load(); }, "dispatch_read");
    require(read_size == 17, "dispatch_read delivers the whole file at once");
    f.libsystem("_close", {descriptor});
    const auto write_handler = f.process.install_function("_dispatch_api_write_handler", [](CpuState& s, GuestMemory&) {
        written = s.x[1] == 0 && static_cast<std::uint32_t>(s.x[2]) == 0;   // nothing left over
        s.x[0] = 0;
    });
    const auto output = directory / "output.txt";
    const auto out = f.libsystem("_open", {f.c_string(alchemy::guest_path_string(output)), 0x601, 0644});   // O_WRONLY | O_CREAT | O_TRUNC
    const auto payload = f.c_string("written");
    const auto data = f.libsystem("_dispatch_data_create", {payload, 7, 0, 0});
    f.libsystem("_dispatch_write", {out, data, queue, f.block(write_handler)});
    eventually([] { return written.load(); }, "dispatch_write");
    f.libsystem("_close", {out});
    f.libsystem("_dispatch_release", {data});
    require(std::filesystem::file_size(output) == 7, "dispatch_write wrote the data");
    f.libsystem("_dispatch_release", {queue});
    std::filesystem::remove_all(directory, ignored);
}

} // namespace

int main() {
    try {
        Fixture fixture;
        {   // dispatch_data_t, which dispatch_read and the I/O channels hand to their handlers
            alchemy::gui::InstallContext context{fixture.process, fixture.objc, fixture.cf};
            alchemy::dispatch::install_dispatch_data(context);
        }
        const auto stage = [](std::string_view name) { std::cout << "[stage] " << name << std::endl; };
        stage("fork state"); test_fork_state(fixture);
        stage("io unwind"); test_io_unwind(fixture);
        stage("blocks"); test_blocks(fixture);
        stage("queue admission"); test_queue_admission(fixture);
        stage("callback failures"); test_failed_work(fixture);
        stage("assertions"); test_assertions(fixture);
        stage("attributes"); test_attributes(fixture);
        stage("queue priority"); test_queue_priority(fixture);
        stage("targets"); test_targets(fixture);
        stage("finalizers"); test_finalizers(fixture);
        stage("signal sources"); test_signal_sources(fixture);
        stage("io"); test_io(fixture);
        std::cout << "Alchemy dispatch API tests passed\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    return 0;
}
