#include "alchemy/object_store.hpp"
#include "alchemy/objc_isa.hpp"
#include "alchemy/process_context.hpp"

#include <array>
#include <atomic>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <thread>

namespace {
void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
void test_lifetime() {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext context(engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; });
    auto& objects = context.objects();
    unsigned destroyed = 0;
    const auto child = objects.create(16, 123);
    const auto parent = objects.create(16, 456, alchemy::ObjectKind::instance, {}, [&](auto address) {
        ++destroyed;
        check(objects.require(address)->destroying.load(), "destruction state was not published");
        check(objects.retain_if_present(address) && objects.release_if_present(address) && !objects.try_retain(address),
              "destruction lost root ownership or permitted a weak retain");
        check(engine.read64(address) == 456, "object memory vanished during destructor");
        objects.dispose(address); // NSObject's base deallocator must be harmless here.
        objects.release(child); // Reentrant destruction must not hold the registry lock.
    });
    check(objects.retain(parent) == parent, "retain changed object identity");
    objects.release(parent);
    check(destroyed == 0, "object destroyed while retained");
    objects.release(parent);
    check(destroyed == 1 && objects.live_count() == 0, "object destruction did not release children");
    check(!engine.query_region(parent) && !engine.query_region(child), "destroyed object storage remained mapped");
    check(!objects.retain_if_present(parent) && !objects.release_if_present(parent), "retired record was still registered");
    bool rejected = false;
    try { objects.release(parent); } catch (const std::runtime_error&) { rejected = true; }
    check(rejected, "destroyed pointer was accepted");
    const auto failing = objects.create(16, 0, alchemy::ObjectKind::instance, {}, [](auto) { throw std::runtime_error("fixture destructor"); });
    rejected = false;
    try { objects.release(failing); } catch (const std::runtime_error&) { rejected = true; }
    check(rejected && !objects.find(failing) && !engine.query_region(failing), "failed destructor leaked object storage");
    const auto foreign = context.allocate_guest(16);
    unsigned references = 1;
    objects.adopt_forwarding(foreign, 16, 123, [&](auto) { ++references; }, [&](auto address) {
        check(objects.peek(address).has_value(), "forwarded release lost its record");
        return --references == 0;
    });
    check(objects.retain_if_present(foreign) && references == 2 && !objects.try_retain(foreign), "forwarded retain");
    check(objects.release_if_present(foreign) && references == 1, "forwarded nonfinal release reported a miss");
    check(objects.release_if_present(foreign) && !objects.find(foreign) && references == 0, "forwarded final release");
    context.release_guest(foreign);
}
void test_constants_and_concurrency() {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext context(engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; });
    auto& objects = context.objects();
    constexpr auto constant = 0x200000000ULL;
    engine.map_memory(constant, 32);
    engine.write64(constant, 11);
    engine.set_memory_access(constant, true, false, false);
    objects.adopt(constant, 32, 11, alchemy::ObjectKind::string, {});
    objects.set_class(alchemy::ObjectKind::string, 22);
    check(engine.read64(constant) == 11 && objects.require(constant)->class_address.load() == 22,
          "adopted constant storage was mutated");
    objects.release(constant);
    check(objects.live_count() == 0 && objects.live_count(true) == 1, "immortal object lifetime changed");
    std::atomic<unsigned> destroyed{0};
    const auto object = objects.create(16, 0, alchemy::ObjectKind::instance, {}, [&](auto) { ++destroyed; });
    std::array<std::thread, 4> workers;
    for (auto& worker : workers) worker = std::thread([&] {
        for (unsigned iteration = 0; iteration < 1000; ++iteration) {
            static_cast<void>(objects.retain(object));
            objects.release(object);
        }
    });
    for (auto& worker : workers) worker.join();
    check(destroyed == 0 && objects.require(object)->references.load() == 1, "concurrent ownership corrupted retain count");
    objects.release(object);
    check(destroyed == 1, "last ownership release did not destroy exactly once");
}
void test_packed_ownership() {
    namespace isa = alchemy::objc_isa;
    constexpr auto first = 0x6'0000'0100ULL, second = first + 8;
    constexpr auto high = 0x10'0000'0000ULL;
    static_assert(isa::can_encode(first) && !isa::can_encode(0) && !isa::can_encode(first + 1));
    static_assert(!isa::can_encode(high) && isa::decode(high + 1) == high + 1);
    // At 2^19 owners half the count spills. Releasing the last inline
    // owner leaves zero inline, then the next release borrows the spill.
    constexpr auto base = first | 0x000001a000000001ULL;
    constexpr auto spilled = isa::with_count(base, 1ULL << 19);
    static_assert(spilled == (base | (1ULL << 44) | (1ULL << 63)));
    static_assert(isa::with_count(spilled, 1ULL << 18, 1ULL << 18) == (base | (1ULL << 44)));
    static_assert(isa::with_count(spilled, (1ULL << 18) - 1, 1ULL << 18) == base + (1ULL << 63) - (1ULL << 45));

    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext context(engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; });
    auto& objects = context.objects();
    const auto flags = (1ULL << 42) | 2;
    unsigned destroyed{};
    const auto object = objects.create(16, first, alchemy::ObjectKind::instance, {}, [&](auto address) {
        ++destroyed;
        const auto word = objects.load_isa(address);
        check(word == (second | isa::magic_value | flags) && !objects.require(address)->references,
              "final release did not publish zero inline before dealloc");
        check(!objects.try_retain(address) && objects.retain_if_present(address) &&
              objects.release_if_present(address) && objects.load_isa(address) == word, "dealloc revived a packed object");
    }, false, true, true);
    constexpr auto initial = base | (1ULL << 45) | 4;
    check(engine.read64(object) == initial && isa::decode(initial) == first, "packed class, destructor and initial +1");
    check(objects.retain(object) == object && objects.try_retain(object) &&
          engine.read64(object) == initial + (2ULL << 45), "packed root and weak retain");
    check(objects.mark_weakly_referenced(object), "packed weak reference");
    objects.mark_associated(object);
    objects.release(object);
    check((engine.read64(object) ^ (initial + (1ULL << 45))) == flags, "weak or association bit corrupted the count");
    check(objects.change_class(objects.require(object), second, true) == first &&
          engine.read64(object) == (second | isa::magic_value | flags | (2ULL << 45)), "packed class change lost state");
    const auto record = objects.require(object);
    std::latch start(2);
    std::thread writer([&] {
        start.arrive_and_wait();
        for (unsigned index = 0; index < 64; ++index)
            static_cast<void>(objects.change_class(record, index % 2 ? second : first, true));
    });
    bool coherent = true;
    start.arrive_and_wait();
    for (unsigned index = 0; index < 64; ++index) {
        std::uint64_t word{};
        const auto view = objects.peek(object, &word);
        if (!view || word != (view->class_address | isa::magic_value | flags | (2ULL << 45))) coherent = false;
    }
    writer.join();
    check(coherent, "class and packed isa came from different observations");
    objects.release(object);
    objects.release(object);
    check(destroyed == 1 && !objects.find(object), "packed destruction did not retire once");
}
void test_packed_in_place() {
    namespace isa = alchemy::objc_isa;
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext context(engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; });
    auto& objects = context.objects();
    const auto storage = context.allocate_guest(32);
    constexpr auto first = 0x1000ULL, second = 0x2000ULL, high = 0x10'0000'0000ULL;
    const auto record = objects.begin_in_place(storage, 32, first, 0, [](auto) {}, true);
    const auto initial = objects.load_isa(storage);
    check(record && isa::is_packed(initial) && !objects.begin_in_place(storage, 32, second, 0, [](auto) {}) &&
          objects.load_isa(storage) == initial, "in-place construction overwrote a live isa");
    engine.set_memory_access(storage, true, false, false);
    bool rejected = false;
    try { static_cast<void>(objects.retain(storage)); } catch (const std::runtime_error&) { rejected = true; }
    check(rejected && record->references == 1 && objects.load_isa(storage) == initial, "failed packed publication took a retain");
    engine.set_memory_access(storage, true, true, false);
    check(objects.retain(storage) == storage && objects.change_class(record, high, true) == first &&
          objects.load_isa(storage) == high && record->references == 2, "large class address truncated or lost retain");
    objects.release(storage);
    check(objects.change_class(record, second, true) == high && objects.load_isa(storage) == second,
          "nonzero raw isa became packed");
    engine.write64(storage, 0);
    check(!objects.change_class(record, first, true) && objects.load_isa(storage) == initial,
          "cleared in-place isa did not restart packed");
    engine.write64(storage, second);
    check(objects.try_retain(storage) && objects.mark_weakly_referenced(storage), "raw replacement lost ownership");
    objects.mark_associated(storage);
    objects.release(storage);
    check(engine.read64(storage) == second && objects.change_class(record, first, true) == second &&
          engine.read64(storage) == first, "ownership update clobbered the guest's raw class");
    objects.cancel_in_place(record);
    const auto next = objects.begin_in_place(storage, 32, second, 0, [](auto) {});
    rejected = false;
    try { static_cast<void>(objects.change_class(record, first, true)); } catch (const std::runtime_error&) { rejected = true; }
    check(rejected && next && objects.load_isa(storage) == second, "retired record changed a newer lifetime");
    objects.cancel_in_place(next);
    context.release_guest(storage);
}
void test_last_release_publication() {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext context(engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; });
    auto& objects = context.objects();
    std::array<std::atomic<bool>, 3> written{};
    std::atomic<unsigned> observed{}, destroyed{};
    const auto object = objects.create(16, 0, alchemy::ObjectKind::instance, {}, [&](auto) {
        unsigned seen = 0;
        for (auto& marker : written) if (marker.load(std::memory_order_relaxed)) ++seen;
        observed = seen;
        ++destroyed;
    });
    check(objects.retain_if_present(object) && objects.retain(object) == object, "independent owners were not retained");
    // The gate precedes all writes. Read the relaxed markers in the final
    // owner's destructor so the test cannot rely on the joins for visibility.
    std::latch start(3);
    std::array<bool, 3> released{};
    const auto owner = [&](std::size_t index) {
        start.arrive_and_wait();
        written[index].store(true, std::memory_order_relaxed);
        released[index] = objects.release_if_present(object);
    };
    std::thread first(owner, 0U), second(owner, 1U);
    owner(2);
    first.join();
    second.join();
    check(released[0] && released[1] && released[2] && destroyed == 1 && observed == 3 && !objects.find(object),
          "last release failed to observe every owner's write or retire the object once");
}
}
int main() {
    try {
        test_lifetime();
        test_constants_and_concurrency();
        test_packed_ownership();
        test_packed_in_place();
        test_last_release_publication();
        std::cout << "Alchemy object ownership tests passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
