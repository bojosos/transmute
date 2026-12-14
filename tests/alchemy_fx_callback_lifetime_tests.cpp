#include "alchemy/fx/fx_engine.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <future>
#include <memory>
#include <stdexcept>
#include <string_view>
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
} // namespace

int main(int argc, char** argv) {
    try {
        FxEngine engine(transmute::ExecutionStart{0});
        native_leaf(engine, argc == 1 || std::string_view(argv[1]) != "--svc");
        self_unregister(engine);
        repeated_callbacks(engine);
        concurrent_unregister(engine);
        stop_in_nested_callback(engine);
        std::puts("Alchemy fx callback lifetime passed");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
