#include "alchemy/fx/fx_engine.hpp"
#include "transmute/fx/process.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
using transmute::CpuState;
using transmute::FxEngine;
using transmute::GuestMemory;

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<typename F>
void expect_unregistered(F operation) {
    try {
        operation();
    } catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find("unknown synthetic guest call address") != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("unregistered callback remained callable");
}

void fork_stack_conflict(FxEngine& engine) {
    constexpr std::uint64_t granule = 0x10000;
    const auto occupied = engine.reserve_anywhere(granule, granule, true, true);
    engine.write32(occupied, 0x12345678);
    require(!engine.fork_host_conflict(occupied, granule), "guest overlap was treated as retryable");
    const auto foreign = transmute::fx::reserve_guest_space_above(0x100000000ULL, granule);
    require(foreign != 0, "could not place foreign reservation");
    require(!engine.is_range_available(foreign, granule) && engine.fork_host_conflict(foreign + 16, 8),
            "foreign host placement was not detected for a small private allocation");
    require(!engine.fork_host_conflict(foreign, 0) && !engine.fork_host_conflict(foreign, UINT64_MAX),
            "malformed private allocation was treated as retryable");
    require(transmute::fx::release_guest_space(foreign, granule), "could not remove foreign reservation");
    require(!engine.fork_host_conflict(foreign, granule), "released host reservation still forced a retry");
    // The blocker covers the guard below the first requested stack and
    // the usable bytes of the second. Neither attempt may replace it.
    require(!engine.prepare_fork_stack(occupied + granule, occupied + 2 * granule),
            "a fixed fork stack ignored its occupied guard");
    require(!engine.prepare_fork_stack(occupied, occupied + granule),
            "a fixed fork stack replaced an existing mapping");
    require(!engine.materialized_stack_bounds().first && engine.read32(occupied) == 0x12345678,
            "failed stack placement changed guest state");
    bool invalid = false;
    try { static_cast<void>(engine.prepare_fork_stack(occupied + 1, occupied + granule)); }
    catch (const std::invalid_argument&) { invalid = true; }
    require(invalid, "malformed fixed stack was treated as retryable");
    engine.unmap_memory(occupied);
}

void self_unregister(FxEngine& engine) {
    const auto nested = engine.register_guest_call([](CpuState& state, GuestMemory&) { ++state.x[0]; });
    std::uint64_t outer{};
    outer = engine.register_guest_call([&engine, &outer, nested, extra = std::make_shared<int>(1)](CpuState& state, GuestMemory&) {
        if (state.x[0] == 0) return; // Warm the native entry before unregistering from it.
        engine.unregister_guest_call(outer);
        state.x[0] = engine.invoke_callback(nested, state.x[0]) + *extra;
    });
    require(engine.invoke_callback(outer, 0) == 0, "could not warm callback");
    require(engine.invoke_callback(outer, 40) == 42, "nested callback failed after self-unregister");
    expect_unregistered([&] { engine.unregister_guest_call(outer); });
    expect_unregistered([&] { engine.invoke_callback(outer, 0); });
    engine.unregister_guest_call(nested);
}

void repeated_callbacks(FxEngine& engine) {
    unsigned calls = 0;
    const auto nested = engine.register_guest_call([](CpuState& s, GuestMemory&) { ++s.x[0]; });
    require(engine.repeated_callback(nested)(std::array<std::uint64_t, 1>{6}) == 7, "host callback fallback failed");
    const auto target = engine.register_guest_call([&](CpuState& s, GuestMemory&) {
        ++calls;
        const auto value = engine.invoke_callback(nested, s.x[0]);
        s.x[19] = 123;
        s.v[6][0] = 456;
        if (!s.x[1]) throw std::runtime_error("repeated callback failure");
        if (s.x[1] == 3) FxEngine::unwind_current_thread(false);
        s.x[0] = value + s.x[1];
    });
    const auto outer = engine.register_guest_call([&](CpuState& s, GuestMemory&) {
        const auto before = s;
        const auto restored = [&] {
            require(s.x == before.x && s.sp == before.sp && s.pc == before.pc && s.v == before.v &&
                    s.nzcv == before.nzcv && s.fpcr == before.fpcr && s.fpsr == before.fpsr,
                    "repeated callback changed caller state");
        };
        const auto callback = engine.repeated_callback(target);
        require(callback(std::array<std::uint64_t, 2>{40, 1}) == 42, "nested repeated callback failed");
        restored();
        bool propagated = false;
        try {
            callback(std::array<std::uint64_t, 2>{40, 0});
        } catch (const std::runtime_error& error) {
            propagated = std::string_view(error.what()).find("repeated callback failure") != std::string_view::npos;
        }
        require(propagated, "repeated callback lost exception");
        restored();
        try {
            callback(std::array<std::uint64_t, 2>{40, 3});
            throw std::runtime_error("repeated callback swallowed thread unwind");
        } catch (const FxEngine::ThreadUnwind&) {
            restored();
        }
        require(callback(std::array<std::uint64_t, 2>{12, 2}) == 15, "repeated callback did not recover");
        restored();
        engine.unregister_guest_call(target);
        expect_unregistered([&] { callback(std::array<std::uint64_t, 2>{12, 2}); });
        restored();
        s.x[0] = calls;
    });
    require(engine.invoke_callback(outer, 0) == 4, "incorrect repeated callback count");
    engine.unregister_guest_call(outer);
    engine.unregister_guest_call(nested);
}

void stop_in_nested_callback(FxEngine& engine) {
    bool entered{}, ran_after_stop{};
    const auto forbidden = engine.register_guest_call([&](CpuState&, GuestMemory&) { ran_after_stop = true; });
    const auto stop = engine.register_guest_call([&](CpuState& s, GuestMemory&) {
        require(s.x[0] == 41 && !engine.can_snapshot_fork(), "invalid nested callback frame");
        entered = true;
        engine.request_stop(57);
        engine.invoke_callback(forbidden, 0);
        throw std::runtime_error("nested callback did not unwind after stop");
    });
    const auto outer = engine.register_guest_call([&](CpuState& s, GuestMemory&) {
        alchemy::CallRegs args;
        args.x[0] = s.x[0] + 1;
        static_cast<void>(engine.invoke_callback_regs(stop, args));
        throw std::runtime_error("register callback swallowed thread unwind");
    });
    require(engine.invoke_callback(outer, 40) == 0 && entered && engine.stop_requested(),
            "nested process stop failed to reach the outer frame");
    require(engine.invoke_callback(forbidden, 1) == 0 && !ran_after_stop,
            "a stopped engine entered a new callback");
    engine.unregister_guest_call(outer);
    engine.unregister_guest_call(stop);
    engine.unregister_guest_call(forbidden);
}

void native_leaf(FxEngine& engine, bool expect_native) {
    unsigned hits = 0;
    const auto target = engine.register_guest_call([](CpuState& state, GuestMemory&) { ++state.x[0]; });
    engine.set_guest_call_custom_leaf(target, [](std::uint64_t* x, void* data) {
        ++*static_cast<unsigned*>(data);
        ++x[0];
        return true;
    }, &hits);
    require(engine.invoke_callback(target, 40) == 41, "initial leaf dispatch failed");
    require(engine.invoke_callback(target, 41) == 42, "warmed leaf dispatch failed");
    require((hits != 0) == expect_native, "unexpected callback dispatch mode");
    engine.unregister_guest_call(target);
    expect_unregistered([&] { engine.invoke_callback(target, 0); });
}

void concurrent_unregister(FxEngine& engine) {
    std::promise<void> entered, resume;
    auto ready = entered.get_future();
    auto proceed = resume.get_future();
    const auto target = engine.register_guest_call([&entered, &proceed, extra = std::make_shared<int>(2)](CpuState& state, GuestMemory&) {
        if (!state.x[0]) return;
        entered.set_value();
        require(proceed.wait_for(10s) == std::future_status::ready, "worker not resumed");
        state.x[0] += *extra;
    });
    engine.invoke_callback(target, 0);
    auto result = std::async(std::launch::async, [&engine, target] {
        auto worker = engine.fork_thread(target, 0);
        return worker->invoke_callback(target, 40);
    });
    require(ready.wait_for(10s) == std::future_status::ready, "worker failed to enter callback");
    engine.unregister_guest_call(target);
    // Cross multiple block boundaries while the original slot is executing.
    std::vector<std::uint64_t> later;
    for (unsigned i = 0; i < 600; ++i)
        later.push_back(engine.register_guest_call([i](CpuState& state, GuestMemory&) { state.x[0] = i; }));
    resume.set_value();
    require(result.get() == 42, "callback storage changed under worker");
    expect_unregistered([&] { engine.invoke_callback(target, 0); });
    for (std::size_t i = 0; i < later.size(); ++i) {
        require(later[i] > target, "retired address reused");
        if (i % 127 == 0) require(engine.invoke_callback(later[i], 0) == i, "incorrect callback across blocks");
        engine.unregister_guest_call(later[i]);
    }
}

// The worker acknowledges 2 by writing 1, spins entirely in translated
// guest code on 1, and returns 42 on 0. No provider polls the pause flag.
std::uint64_t map_loop(FxEngine& engine) {
    constexpr std::uint32_t words[] = {
        0xd2800021, // mov x1, #1
        0xc89ffc01, // stlr x1, [x0]
        0xc8dffc01, // ldar x1, [x0]
        0xb4000081, // cbz x1, return
        0xd1000421, // sub x1, x1, #1
        0xb4ffffa1, // cbz x1, ldar
        0x17fffffa, // b mov
        0xd2800540, // return: mov x0, #42
        0xd65f03c0, // ret
    };
    const auto code = engine.reserve_anywhere(0x10000, 0x10000, true, true);
    auto address = code;
    for (auto word : words) {
        engine.write32(address, word);
        address += 4;
    }
    engine.set_memory_access(code, true, false, true);
    return code;
}

struct LoopWorker {
    std::atomic<std::uint64_t> control{};
    std::unique_ptr<FxEngine> engine;
    std::future<transmute::RunResult> result;

    LoopWorker(FxEngine& parent, std::uint64_t entry, std::uint64_t initial = 0)
        : control(initial), engine(parent.fork_thread(entry, reinterpret_cast<std::uint64_t>(&control))),
          result(std::async(std::launch::async, [this] { return engine->run(); })) {}

    ~LoopWorker() {
        if (!result.valid()) return;
        control = 0;
        if (result.wait_for(1s) != std::future_status::ready) engine->request_stop(99);
        result.wait();
    }

    void await_ack() const {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (control != 1 && std::chrono::steady_clock::now() < deadline) std::this_thread::yield();
        require(control == 1, "translated loop did not acknowledge");
    }

    std::uint32_t exit_code() {
        require(result.wait_for(5s) == std::future_status::ready, "worker did not exit after release");
        return result.get().exit_code;
    }
};

void unloadable_image(FxEngine& engine) {
    constexpr std::uint64_t size = 0x10000;
    const auto base = engine.reserve_anywhere(size, size, true, true);
    const auto pc = base + 0x100;
    engine.write32(base, 0xfeedfacf);    // mach_header_64
    engine.write32(base + 12, 8);       // MH_BUNDLE
    engine.write32(base + 16, 1);
    engine.write32(base + 20, 24);
    engine.write32(base + 32, 0x1b);    // LC_UUID makes a resident image cacheable
    engine.write32(base + 36, 24);
    engine.write32(pc, 0xd2800540);     // mov x0, #42
    engine.write32(pc + 4, 0xd65f03c0); // ret
    // A real guest caller trying to close its own image.
    engine.write32(pc + 8, 0xa9bf7bfd);  // stp x29, x30, [sp, #-16]!
    engine.write32(pc + 12, 0xd63f0000); // blr x0
    engine.write32(pc + 16, 0xa8c17bfd); // ldp x29, x30, [sp], #16
    engine.write32(pc + 20, 0xd65f03c0); // ret
    engine.set_memory_access(base, true, false, true);
    const auto refused = [&] { return !engine.can_unregister_image(base) && !engine.unregister_image(base); };
    require(refused(), "unregistered an unknown image");
    engine.register_image(base, base, base + size, pc, pc + 24, "leaf.bundle", true);
    require(!transmute::fx::find_guest_module(pc) && transmute::fx::is_guest_code(pc),
            "an unloadable image must be JIT code without asynchronous module registration");
    require(engine.invoke_callback(pc, 0) == 42, "could not run the unloadable image");

    const auto loop = map_loop(engine);
    LoopWorker worker(engine, loop);
    worker.await_ack();
    require(refused(), "unregistered an image with another active guest");
    worker.control = 0;
    require(worker.exit_code() == 42, "worker did not exit after refused unload");
    engine.unmap_memory(loop);

    const auto check = engine.register_guest_call([&](CpuState& state, GuestMemory&) {
        state.x[0] = refused();
    });
    require(engine.invoke_callback(pc + 8, check) == 1, "unregistered an image before returning into it");
    const auto unload = engine.register_guest_call([&](CpuState&, GuestMemory&) {
        require(engine.can_unregister_image(base), "single-threaded unload preflight failed");
        require(engine.invoke_callback(check, 0) == 1, "unregistered an image in a nested callback");
        require(engine.unregister_image(base) && refused(), "image removal was not one-shot");
        engine.unmap_memory(base);
    });
    engine.invoke_callback(unload, 0);
    require(!engine.query_region(base) && !transmute::fx::is_guest_code(pc), "unloaded bundle remained executable");
    engine.unregister_guest_call(unload);
    engine.unregister_guest_call(check);
}

void reject_unsafe_workers(FxEngine& parent, std::uint64_t loop) {
    std::mutex provider_lock;
    const auto nested = parent.register_guest_call([&](CpuState& state, GuestMemory& memory) {
        if (!state.x[0]) return;
        std::lock_guard lock(provider_lock);
        auto& worker = static_cast<FxEngine&>(memory);
        state.x[0] = worker.repeated_callback(loop)(std::array<std::uint64_t, 1>{state.x[0]});
    });
    parent.invoke_callback(nested, 0);
    LoopWorker callback(parent, nested);
    callback.await_ack();
    require(!parent.try_pause_for_fork(std::array{callback.engine.get()}, 2s), "parked a nested host callback");
    callback.control = 0;
    require(callback.exit_code() == 42, "failed pause unwound nested callback");
    parent.unregister_guest_call(nested);

    std::promise<void> entered, resume;
    auto ready = entered.get_future();
    auto proceed = resume.get_future();
    const auto blocked = parent.register_guest_call([&](CpuState& state, GuestMemory&) {
        if (!state.x[0]) return;
        entered.set_value();
        require(proceed.wait_for(5s) == std::future_status::ready, "blocked provider was not released");
        state.x[0] = 42;
    });
    parent.invoke_callback(blocked, 0);
    auto provider = parent.fork_thread(blocked, 1);
    auto result = std::async(std::launch::async, [&] { return provider->run(); });
    require(ready.wait_for(5s) == std::future_status::ready, "provider never started");
    LoopWorker sibling(parent, loop);
    sibling.await_ack();
    const std::array pair{provider.get(), sibling.engine.get()};
    require(!parent.try_pause_for_fork(pair, 50ms), "parked a provider still running on a host stack");
    sibling.control = 2;
    sibling.await_ack();
    resume.set_value();
    require(result.get().exit_code == 42, "expired interrupt changed provider result");
    parent.unregister_guest_call(blocked);
}

// Simulate a single long, unlocked sleep. It must service repeated forks
// without returning to the dispatcher. The very same wait reached via a
// nested callback still has a host caller beneath it and cannot park.
void pause_provider_wait(FxEngine& parent) {
    const auto wait = parent.register_guest_call([](CpuState& state, GuestMemory& memory) {
        auto& worker = static_cast<FxEngine&>(memory);
        auto& control = *reinterpret_cast<std::atomic<std::uint64_t>*>(state.x[0]);
        while (control) {
            worker.fork_wait_checkpoint();
            std::uint64_t expected = 2;
            control.compare_exchange_strong(expected, 1);
            std::this_thread::yield();
        }
        state.x[0] = 42;
    });
    const auto nested = parent.register_guest_call([wait](CpuState& state, GuestMemory& memory) {
        state.x[0] = static_cast<FxEngine&>(memory).invoke_callback(wait, state.x[0]);
    });
    LoopWorker worker(parent, wait, 2);
    worker.await_ack();
    for (int round = 0; round < 4; ++round) {
        auto pause = parent.try_pause_for_fork(std::array{worker.engine.get()}, 5s);
        require(static_cast<bool>(pause), "could not park an unlocked wait");
        worker.control = 2;
        std::this_thread::yield();
        require(worker.control == 2, "worker left its wait checkpoint during capture");
        require(pause.release(), "lost an unlocked wait during capture");
        worker.await_ack();
    }
    worker.control = 0;
    require(worker.exit_code() == 42, "wait returned the wrong result after repeated pauses");
    LoopWorker callback(parent, nested, 2);
    callback.await_ack();
    require(!parent.try_pause_for_fork(std::array{callback.engine.get()}, 2s), "parked a nested wait");
    callback.control = 0;
    require(callback.exit_code() == 42, "refused pause changed the nested wait's result");
    parent.unregister_guest_call(nested);
    parent.unregister_guest_call(wait);
}

// Short provider calls in a guest loop must make progress between pauses.
// Only the provider can acknowledge a command. No host code polls for a
// pause, and no worker may acknowledge while the snapshot is held.
void pause_provider_loops(FxEngine& parent) {
    const auto provider = parent.register_guest_call([](CpuState& state, GuestMemory&) {
        if (!state.x[0]) return;
        auto& control = *reinterpret_cast<std::atomic<std::uint64_t>*>(state.x[0]);
        std::uint64_t expected = 2;
        if (!control.compare_exchange_strong(expected, 1) && !expected) state.x[0] = 0;
    });
    parent.invoke_callback(provider, 0); // warm the native callback entry
    constexpr std::array<std::uint32_t, 7> words{
        0xa9bf7bfd, // stp x29, x30, [sp, #-16]!
        0x580000f0, // loop: ldr x16, literal at +32
        0xd63f0200, // blr x16
        0xb5ffffc0, // cbnz x0, loop
        0xd2800540, // mov x0, #42
        0xa8c17bfd, // ldp x29, x30, [sp], #16
        0xd65f03c0, // ret
    };
    const auto code = parent.reserve_anywhere(0x10000, 0x10000, true, true);
    for (std::size_t i = 0; i < words.size(); ++i) parent.write32(code + i * 4, words[i]);
    parent.write64(code + 32, provider);
    parent.set_memory_access(code, true, false, true);
    std::array<LoopWorker, 4> workers{{
        {parent, code, 2}, {parent, code, 2}, {parent, code, 2}, {parent, code, 2}
    }};
    std::array<FxEngine*, 4> roster{};
    for (std::size_t i = 0; i < workers.size(); ++i) {
        workers[i].await_ack();
        roster[i] = workers[i].engine.get();
    }
    for (int round = 0; round < 8; ++round) {
        auto pause = parent.try_pause_for_fork(roster, 5s);
        require(static_cast<bool>(pause), "could not park workers making short provider calls");
        for (auto& worker : workers) worker.control = 2;
        std::this_thread::yield();
        for (const auto& worker : workers) require(worker.control == 2, "provider ran during a held pause");
        require(pause.release(), "lost a provider worker during capture");
        for (const auto& worker : workers) worker.await_ack();
    }
    for (auto& worker : workers) worker.control = 0;
    for (auto& worker : workers) require(worker.exit_code() == 42, "provider worker failed to resume");
    parent.unmap_memory(code);
    parent.unregister_guest_call(provider);
}

void fork_pause(FxEngine& host) {
    const auto loop = map_loop(host);
    const auto unrelated = host.register_guest_call([](CpuState&, GuestMemory&) {
        throw std::runtime_error("unrelated guest callback ran");
    });
    bool complete = false;
    const auto entry = host.register_guest_call([&](CpuState&, GuestMemory& memory) {
        auto& parent = static_cast<FxEngine&>(memory);
        auto inactive = parent.fork_thread(loop, 0);
        require(!inactive->materialized_stack_bounds().first, "stack query allocated a suspended stack");
        // A scheduled worker that never shows up must consume the registration
        // deadline, not fail the instant the caller inspects the active list.
        const auto deadline = std::chrono::steady_clock::now() + 20ms;
        require(!parent.try_pause_for_fork(std::array{inactive.get()}, 20ms), "paused an inactive pthread");
        require(std::chrono::steady_clock::now() >= deadline, "did not wait for expected worker registration");
        require(parent.try_pause_for_fork({}, 1s).release(), "empty pause failed");
        reject_unsafe_workers(parent, loop);
        pause_provider_wait(parent);
        pause_provider_loops(parent);

        LoopWorker spinner(parent, loop);
        spinner.await_ack();
        const std::array workers{spinner.engine.get()};
        require(!parent.try_pause_for_fork({}, 1s), "omitted a running guest thread");
        require(!parent.try_pause_for_fork(std::array{inactive.get()}, 1s), "accepted the wrong worker");
        {
            // As with pthread_create immediately followed by fork, either
            // thread may win the race to register. Both must end up parked.
            LoopWorker starting(parent, loop);
            auto pause = parent.try_pause_for_fork(std::array{spinner.engine.get(), starting.engine.get()}, 5s);
            require(pause && starting.engine->materialized_stack_bounds().first, "missed a starting worker");
            spinner.control = 2;
            require(pause.release(), "lost a worker while collecting the starting pthread");
            spinner.await_ack();
            starting.await_ack();
            starting.control = 0;
            require(starting.exit_code() == 42, "starting worker did not resume after release");
        }
        struct CaptureFailure {};
        try {
            auto pause = parent.try_pause_for_fork(workers, 5s);
            require(pause && spinner.engine->materialized_stack_bounds().first, "failed to park a guest loop");
            spinner.control = 2;
            bool rejected = false;
            try {
                inactive->invoke_callback(unrelated, 0);
            } catch (const std::runtime_error& error) {
                rejected = std::string_view(error.what()).find("guest entry during fork") != std::string_view::npos;
            }
            require(rejected && !pause && !inactive->materialized_stack_bounds().first,
                    "new guest entry mutated a held snapshot");
            require(spinner.control == 2, "invalidated snapshot resumed a writer early");
            throw CaptureFailure{};
        } catch (const CaptureFailure&) {
            spinner.await_ack();
        }
        auto pause = parent.try_pause_for_fork(workers, 5s);
        require(pause && pause.release() && !pause.release(), "pause did not release exactly once");
        pause = parent.try_pause_for_fork(workers, 5s);
        require(static_cast<bool>(pause), "could not reacquire pause");
        parent.request_stop(57);
        require(!pause && spinner.result.wait_for(10ms) == std::future_status::timeout,
                "stop resumed a writer before capture ended");
        require(!pause.release(), "accepted a snapshot invalidated by stop");
        require(spinner.exit_code() == 57, "stop did not unwind released worker");
        complete = true;
    });
    FxEngine process(transmute::ExecutionStart{entry});
    require(!process.try_pause_for_fork({}, 1s), "pause succeeded outside the main run");
    process.run();
    require(complete, "fork pause handler did not finish");
    host.unregister_guest_call(entry);
    host.unregister_guest_call(unrelated);
    host.unmap_memory(loop);
}
} // namespace

int main(int argc, char** argv) {
    try {
        FxEngine engine(transmute::ExecutionStart{0});
        fork_stack_conflict(engine);
        native_leaf(engine, argc == 1 || std::string_view(argv[1]) != "--svc");
        self_unregister(engine);
        repeated_callbacks(engine);
        concurrent_unregister(engine);
        unloadable_image(engine);
        stop_in_nested_callback(engine);
        fork_pause(engine);
        std::puts("Alchemy fx callback lifetime passed");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
