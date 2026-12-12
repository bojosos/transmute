#include "alchemy/fx/fx_engine.hpp"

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
        concurrent_unregister(engine);
        std::puts("Alchemy fx callback lifetime passed");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
