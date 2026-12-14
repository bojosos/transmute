// Objective-C runtime on the fx engine (owner: A1): the guest method cache
// gives the same results as the uncached dispatcher (ALCHEMY_OBJC_CACHE=0)
// and is flushed by every method change; host->guest sends carry FP, stack
// and HFA results; messages are resolved and forwarded as in objc4; the
// runtime API beyond dispatch; a micro-benchmark reports messages/sec and
// allocations/sec.
//
// Guest code is hand-assembled ARM64 (encodings from clang
// --target=arm64-apple-macos11, listed next to each routine).
#include "alchemy/objc_runtime.hpp"
#include "alchemy/engine_adapter.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <initializer_list>
#include <iterator>
#include <thread>
#include <vector>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

namespace {
using Address = std::uint64_t;
void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}
void set_cache(bool enabled) {
#ifdef _WIN32
    _putenv_s("ALCHEMY_OBJC_CACHE", enabled ? "1" : "0");
#else
    setenv("ALCHEMY_OBJC_CACHE", enabled ? "1" : "0", 1);
#endif
}

// mov x0, #27 ; ret
constexpr std::array<std::uint32_t, 2> return_27{0xd2800360, 0xd65f03c0};
// mov x0, #42 ; ret
constexpr std::array<std::uint32_t, 2> return_42{0xd2800540, 0xd65f03c0};
// objc_msgLookup in x3, original receiver and arguments in x0..x2.
// stp fp, lr, [sp, #-16]! ; blr x3 ; ldp fp, lr, [sp], #16 ; br x17
constexpr std::array<std::uint32_t, 4> dispatch_lookup{0xa9bf7bfd, 0xd63f0060, 0xa8c17bfd, 0xd61f0220};
// -(NSRect)offset:(NSRect)r by:(double)d -> {x + d, y + d, w * 2, h * 2}
constexpr std::array<std::uint32_t, 5> offset_rect{0x1e642800, 0x1e642821, 0x1e622842, 0x1e632863, 0xd65f03c0};
// -(long)sum:a:b:c:d:e:f:g -> x2 + ... + x7 + [sp] + [sp, #8]
constexpr std::array<std::uint32_t, 10> sum_eight{0x8b030040, 0x8b040000, 0x8b050000, 0x8b060000, 0x8b070000,
    0xf94003e9, 0x8b090000, 0xf94007e9, 0x8b090000, 0xd65f03c0};
// -(struct {long a, b, c;})large -> {25, 26, 27} through x8
constexpr std::array<std::uint32_t, 7> store_large{0xd2800329, 0xf9000109, 0xd2800349, 0xf9000509, 0xd2800369,
    0xf9000909, 0xd65f03c0};
// send_loop(receiver, sel, count, objc_msgSend): count x [receiver sel]
constexpr std::array<std::uint32_t, 16> send_loop{0xa9bd7bfd, 0xa90153f3, 0xa9025bf5, 0xaa0003f3, 0xaa0103f4,
    0xaa0203f5, 0xaa0303f6, 0xaa1303e0, 0xaa1403e1, 0xd63f02c0, 0xf10006b5, 0x54ffff81, 0xa9425bf5, 0xa94153f3,
    0xa8c37bfd, 0xd65f03c0};
// alloc_loop(cls, objc_alloc_init, count, objc_release): count x objc_release(objc_alloc_init(cls))
constexpr std::array<std::uint32_t, 16> alloc_loop{0xa9bd7bfd, 0xa90153f3, 0xa9025bf5, 0xaa0003f3, 0xaa0103f4,
    0xaa0203f5, 0xaa0303f6, 0xaa1303e0, 0xd63f0280, 0xd63f02c0, 0xf10006b5, 0x54ffff81, 0xa9425bf5, 0xa94153f3,
    0xa8c37bfd, 0xd65f03c0};

struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process{engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; }};
    alchemy::ObjcRuntime runtime{process};
    Address export_address(std::string_view name) {
        const auto symbol = process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing Objective-C export");
        return symbol->address;
    }
    Address call(std::string_view name, std::initializer_list<Address> args) {
        return engine.invoke_callback(export_address(name), std::span(args.begin(), args.size()));
    }
    Address call_at(Address entry, std::initializer_list<Address> args) {
        return engine.invoke_callback(entry, std::span(args.begin(), args.size()));
    }
    template <std::size_t N>
    Address code(const std::array<std::uint32_t, N>& words) {
        const auto result = process.allocate_guest(N * 4);
        for (std::size_t i = 0; i < N; ++i) engine.write32(result + 4 * i, words[i]);
        engine.set_memory_access(result, true, false, true);
        return result;
    }
    Address string(std::string_view value) {
        const auto result = process.allocate_guest(value.size() + 1);
        engine.write_bytes(result, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        return result;
    }
    // class_addMethod with a guest IMP; returns whether it was added.
    bool add_guest_method(Address cls, std::string_view name, Address imp, std::string_view types = "q@:") {
        return call("_class_addMethod", {cls, runtime.selector(name), imp, string(types)}) != 0;
    }
};

// One dispatch scenario; every result must match between cached and uncached runs.
void test_dispatch_and_flush(bool cached) {
    set_cache(cached);
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("CacheBase", root, 8);
    const auto derived = f.runtime.register_native_class("CacheDerived", base, 8);
    const auto r27 = f.code(return_27), r42 = f.code(return_42);
    require(f.add_guest_method(base, "answer", r27), "class_addMethod failed");
    const auto object = f.runtime.allocate(derived), sel = f.runtime.selector("answer");
    for (int i = 0; i < 4; ++i) require(f.call("_objc_msgSend", {object, sel}) == 27, "inherited guest method");
    const bool filled = f.engine.read64(derived + 16) != 0 && f.engine.read64(derived + 24) == derived;
    require(filled == cached, cached ? "method cache was not filled" : "ALCHEMY_OBJC_CACHE=0 filled a cache");
    // A subclass method added after the inherited IMP was cached wins.
    require(f.add_guest_method(derived, "answer", r42), "subclass class_addMethod failed");
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSend", {object, sel}) == 42, "class_addMethod did not flush");
    // [super answer] from CacheDerived reaches CacheBase through its cache.
    const auto super = f.process.allocate_guest(16);
    f.engine.write64(super, object);
    f.engine.write64(super + 8, derived);
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSendSuper2", {super, sel}) == 27, "super2 dispatch");
    f.engine.write64(super + 8, base);
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSendSuper", {super, sel}) == 27, "super dispatch");
    // class_replaceMethod and method_setImplementation flush cached IMPs.
    require(f.call("_class_replaceMethod", {base, sel, r42, 0}) == r27, "class_replaceMethod result");
    f.engine.write64(super + 8, derived);
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSendSuper2", {super, sel}) == 42, "class_replaceMethod did not flush");
    const auto method = f.call("_class_getInstanceMethod", {derived, sel});
    require(f.call("_method_setImplementation", {method, r27}) == r42, "method_setImplementation result");
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSend", {object, sel}) == 27, "method_setImplementation did not flush");
    // A native method replacing a cached guest one (add_native_method) flushes too.
    static_cast<void>(f.runtime.add_native_method(derived, "answer", [](auto& s, auto&) { s.x[0] = 99; }, false, "q@:"));
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSend", {object, sel}) == 99, "add_native_method did not flush");
    // Class messages use the metaclass cache.
    static_cast<void>(f.runtime.add_native_method(base, "classAnswer", [](auto& s, auto&) { s.x[0] = s.x[2] + 1; }, true, "q@:q"));
    const auto class_sel = f.runtime.selector("classAnswer");
    for (Address i = 0; i < 4; ++i) require(f.call("_objc_msgSend", {derived, class_sel, i}) == i + 1, "class message");
    // nil receivers return zero, with and without a cache.
    require(f.call("_objc_msgSend", {0, sel}) == 0, "nil message");
    // Many selectors grow the cache past its first bucket array.
    for (int i = 0; i < 40; ++i) {
        const auto name = "grow" + std::to_string(i);
        static_cast<void>(f.runtime.add_native_method(base, name, [i](auto& s, auto&) { s.x[0] = static_cast<Address>(i); }, false, "q@:"));
    }
    for (int round = 0; round < 2; ++round) for (int i = 0; i < 40; ++i)
        require(f.call("_objc_msgSend", {object, f.runtime.selector("grow" + std::to_string(i))}) == static_cast<Address>(i),
            "grown cache returned a wrong IMP");
    require(f.call("_objc_msgSend", {object, sel}) == 99, "grown cache lost an entry");
    // respondsToSelector: and instancesRespondToSelector: see host and guest methods.
    const auto responds = f.runtime.selector("respondsToSelector:"), instances = f.runtime.selector("instancesRespondToSelector:");
    require(f.call("_objc_msgSend", {object, responds, sel}) == 1, "respondsToSelector: missed a method");
    require(f.call("_objc_msgSend", {object, responds, f.runtime.selector("missing")}) == 0, "respondsToSelector: invented a method");
    require(f.call("_objc_msgSend", {derived, instances, sel}) == 1, "instancesRespondToSelector: missed a method");
    require(f.call("_objc_msgSend", {derived, instances, class_sel}) == 0, "instancesRespondToSelector: saw a class method");
    require(f.call("_objc_msgSend", {derived, responds, class_sel}) == 1, "+respondsToSelector: missed a class method");
    require(f.runtime.responds(object, sel) && !f.runtime.responds(object, f.runtime.selector("missing")), "ObjcRuntime::responds");
    // libobjc's NSObject helpers.
    const auto perform = f.runtime.selector("performSelector:"), with = f.runtime.selector("performSelector:withObject:");
    require(f.call("_objc_msgSend", {object, perform, sel}) == 99, "performSelector:");
    require(f.call("_objc_msgSend", {derived, with, class_sel, 41}) == 42, "+performSelector:withObject:");
    require(f.call("_objc_msgSend", {object, f.runtime.selector("isMemberOfClass:"), derived}) == 1 &&
        f.call("_objc_msgSend", {object, f.runtime.selector("isMemberOfClass:"), base}) == 0, "isMemberOfClass:");
    require(f.call("_objc_msgSend", {derived, f.runtime.selector("isSubclassOfClass:"), root}) == 1 &&
        f.call("_objc_msgSend", {base, f.runtime.selector("isSubclassOfClass:"), derived}) == 0, "isSubclassOfClass:");
    const auto native_imp = f.call("_objc_msgSend", {object, f.runtime.selector("methodForSelector:"), sel});
    require(native_imp && native_imp == f.call("_objc_msgSend", {derived, f.runtime.selector("instanceMethodForSelector:"), sel}) &&
        f.call_at(native_imp, {object, sel}) == 99, "methodForSelector:/instanceMethodForSelector:");
    require(f.call("_objc_msgSend", {object, f.runtime.selector("superclass")}) == base, "-superclass");
    require(f.call("_objc_msgSend", {derived, f.runtime.selector("copy")}) == derived, "+copy");
    // An unknown selector fails explicitly, cached or not.
    bool rejected{};
    try { static_cast<void>(f.call("_objc_msgSend", {object, f.runtime.selector("missing")})); }
    catch (const std::runtime_error& error) { rejected = std::string(error.what()).find("-[CacheDerived missing]") != std::string::npos; }
    require(rejected, "missing method did not fail explicitly");
    // The lookup ABI returns an IMP, so the call site can branch with the
    // original argument registers. Exercise it across a cache invalidation.
    const auto lookup = f.export_address("_objc_msgLookup"), send_lookup = f.code(dispatch_lookup);
    const auto echo = f.runtime.selector("echoOffset:");
    static_cast<void>(f.runtime.add_native_method(derived, "echoOffset:", [object, echo](auto& s, auto&) {
        require(s.x[0] == object && s.x[1] == echo, "objc_msgLookup lost self or _cmd");
        s.x[0] = s.x[2] + 1;
    }, false, "q@:q"));
    require(f.call_at(send_lookup, {object, echo, 40, lookup}) == 41 &&
        f.call_at(send_lookup, {0, echo, 40, lookup}) == 0, "objc_msgLookup branch ABI");
    const auto before = f.call("_class_getInstanceMethod", {derived, echo});
    const auto current = f.call("_class_getInstanceMethod", {derived, sel});
    f.call("_method_exchangeImplementations", {current, before});
    require(f.call_at(send_lookup, {object, echo, 40, lookup}) == 99 &&
        f.call("_objc_msgSend", {object, echo, 40}) == 99, "lookup and send disagree after method exchange");
    f.call("_objc_release", {object});
}

// Host -> guest sends: FP arguments and an NSRect (HFA) result in d0-d3,
// stack arguments, guest overrides of host methods, and send_super.
void test_send(bool cached) {
    set_cache(cached);
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto host = f.runtime.register_native_class("SendHost", root, 8);
    const auto guest = f.runtime.register_native_class("SendGuest", host, 8);
    static_cast<void>(f.runtime.add_native_method(host, "scale:", [](auto& s, auto&) {
        s.v[0] = {std::bit_cast<std::uint64_t>(std::bit_cast<double>(s.v[0][0]) * 3.0), 0}; }, false, "d@:d"));
    require(f.add_guest_method(guest, "offset:by:", f.code(offset_rect), "{CGRect={CGPoint=dd}{CGSize=dd}}@:{CGRect={CGPoint=dd}{CGSize=dd}}d"),
        "NSRect method registration");
    require(f.add_guest_method(guest, "sum:b:c:d:e:f:g:h:", f.code(sum_eight), "q@:qqqqqqqq"), "stack method registration");
    const auto object = f.runtime.allocate(guest);
    for (int round = 0; round < 3; ++round) {
        alchemy::CallRegs rect;
        rect.set_d(0, 1.0); rect.set_d(1, 2.0); rect.set_d(2, 3.0); rect.set_d(3, 4.0); rect.set_d(4, 0.5);
        const auto result = f.runtime.send(object, "offset:by:", rect);
        require(result.complete && result.d(0) == 1.5 && result.d(1) == 2.5 && result.d(2) == 6.0 && result.d(3) == 8.0,
            "NSRect result did not come back in d0-d3");
        alchemy::CallRegs sum;
        for (unsigned i = 2; i < 8; ++i) sum.x[i] = i;
        sum.push_stack(std::uint64_t{100});
        sum.push_stack(std::uint64_t{1000});
        require(f.runtime.send(object, "sum:b:c:d:e:f:g:h:", sum).x0 == 2 + 3 + 4 + 5 + 6 + 7 + 1100, "stack arguments");
        alchemy::CallRegs scale;
        scale.set_d(0, 2.0);
        require(f.runtime.send(object, "scale:", scale).d(0) == 6.0, "host method through send");
    }
    // A guest override of the host method wins; send_super reaches the host IMP.
    const auto doubled = f.code(std::array<std::uint32_t, 2>{0x1e602800, 0xd65f03c0}); // fadd d0, d0, d0 ; ret
    require(f.add_guest_method(guest, "scale:", doubled, "d@:d"), "override registration");
    alchemy::CallRegs scale;
    scale.set_d(0, 2.0);
    require(f.runtime.send(object, "scale:", scale).d(0) == 4.0, "guest override was not used");
    require(f.runtime.send_super(object, guest, f.runtime.selector("scale:"), scale).d(0) == 6.0, "send_super");
    require(f.runtime.lookup_imp(object, f.runtime.selector("scale:")) == doubled, "lookup_imp");
    require(!f.runtime.send_if_responds(object, f.runtime.selector("absent"), {}).has_value(), "send_if_responds");
    // A 24-byte result goes through the indirect-result register x8.
    require(f.add_guest_method(guest, "large", f.code(store_large), "{Large=qqq}@:"), "indirect result method registration");
    const auto large = f.process.allocate_guest(24);
    alchemy::CallRegs indirect;
    indirect.indirect_result = large;
    static_cast<void>(f.runtime.send(object, "large", indirect));
    require(f.engine.read64(large) == 25 && f.engine.read64(large + 8) == 26 && f.engine.read64(large + 16) == 27,
        "indirect result was not written through x8");
    require(f.runtime.send(0, "scale:", scale).d(0) == 0.0, "nil send");
    f.call("_objc_release", {object});
}

// Guest threads dispatch through caches while the main thread keeps adding
// methods (each a flush) and growing caches with new selectors.
void test_concurrent_flush() {
    set_cache(true);
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.runtime.register_native_class("ConcurrentCache", root, 8);
    require(f.add_guest_method(cls, "answer", f.code(return_27)), "concurrent method");
    const auto object = f.runtime.allocate(cls), sel = f.runtime.selector("answer");
    const auto loop = f.code(send_loop), send = f.export_address("_objc_msgSend");
    std::vector<std::unique_ptr<transmute::ReferenceEngine>> engines;
    for (int i = 0; i < 4; ++i) engines.push_back(f.engine.fork_thread(loop, 0));
    std::atomic<bool> failed{};
    std::vector<std::thread> threads;
    for (auto& engine : engines) threads.emplace_back([&, worker = engine.get()] {
        try {
            const std::array<Address, 4> args{object, sel, 200'000, send};
            static_cast<void>(worker->invoke_callback(loop, args));
            const std::array<Address, 2> once{object, sel};
            if (worker->invoke_callback(send, once) != 27) failed = true;
        } catch (...) { failed = true; }
    });
    for (int i = 0; i < 200; ++i) {
        const auto name = "flush" + std::to_string(i);
        static_cast<void>(f.runtime.add_native_method(cls, name, [i](auto& s, auto&) { s.x[0] = static_cast<Address>(i); }, false, "q@:"));
        require(f.call("_objc_msgSend", {object, f.runtime.selector(name)}) == static_cast<Address>(i), "message during flushes");
    }
    for (auto& thread : threads) thread.join();
    require(!failed, "a guest thread failed while caches were flushed");
    for (auto& engine : engines) f.process.release_thread(*engine);
    f.call("_objc_release", {object});
}

double rate(std::uint64_t count, std::chrono::steady_clock::duration elapsed) {
    return static_cast<double>(count) / std::chrono::duration<double>(elapsed).count();
}

void benchmark(bool cached) {
    set_cache(cached);
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.runtime.register_native_class("BenchObject", root, 16);
    require(f.add_guest_method(cls, "answer", f.code(return_27)), "benchmark method");
    static_cast<void>(f.runtime.add_native_method(cls, "nativeAnswer", [](auto& s, auto&) { s.x[0] = 42; }, false, "q@:"));
    const auto object = f.runtime.allocate(cls);
    const auto loop = f.code(send_loop), allocs = f.code(alloc_loop);
    const auto send = f.export_address("_objc_msgSend");
    constexpr std::uint64_t messages = 400'000, allocations = 100'000;
    static_cast<void>(f.call_at(loop, {object, f.runtime.selector("answer"), 1000, send}));
    auto start = std::chrono::steady_clock::now();
    static_cast<void>(f.call_at(loop, {object, f.runtime.selector("answer"), messages, send}));
    const auto guest_rate = rate(messages, std::chrono::steady_clock::now() - start);
    start = std::chrono::steady_clock::now();
    static_cast<void>(f.call_at(loop, {object, f.runtime.selector("nativeAnswer"), messages, send}));
    const auto native_rate = rate(messages, std::chrono::steady_clock::now() - start);
    const auto alloc_init = f.export_address("_objc_alloc_init"), release = f.export_address("_objc_release");
    static_cast<void>(f.call_at(allocs, {cls, alloc_init, 1000, release}));
    start = std::chrono::steady_clock::now();
    static_cast<void>(f.call_at(allocs, {cls, alloc_init, allocations, release}));
    const auto alloc_rate = rate(allocations, std::chrono::steady_clock::now() - start);
    require(f.process.objects().live_count() == 1, "benchmark leaked objects");
    std::cout << "objc benchmark (cache " << (cached ? "on" : "off") << "): "
              << static_cast<std::uint64_t>(guest_rate) << " guest-IMP msgs/s, "
              << static_cast<std::uint64_t>(native_rate) << " host-IMP msgs/s, "
              << static_cast<std::uint64_t>(alloc_rate) << " alloc+release/s\n";
    f.call("_objc_release", {object});
}
// The dispatcher the runtime installs is exactly runtime/objc/dispatch.S as
// assembled by clang (an arm64 MH_OBJECT): its __text up to the lookup literal.
void test_dispatch_encoding(const char* object_path) {
    std::ifstream file(object_path, std::ios::binary);
    require(file.good(), "cannot open the assembled dispatcher object");
    const std::vector<std::uint8_t> bytes{std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
    const auto read32 = [&](std::size_t offset) {
        require(offset + 4 <= bytes.size(), "truncated dispatcher object");
        std::uint32_t value{}; std::memcpy(&value, bytes.data() + offset, 4); return value;
    };
    require(read32(0) == 0xfeedfacf, "dispatcher object is not a 64-bit Mach-O");
    std::size_t text_offset{}, text_size{};
    for (std::size_t command = 32, index = 0; index < read32(16); ++index, command += read32(command + 4)) {
        if (read32(command) != 0x19) continue; // LC_SEGMENT_64; sections follow its 72-byte header
        for (std::uint32_t section = 0; section < read32(command + 64); ++section) {
            const auto header = command + 72 + section * 80ULL;
            if (std::string_view(reinterpret_cast<const char*>(bytes.data() + header), 6) != "__text") continue;
            std::uint64_t size{}; std::memcpy(&size, bytes.data() + header + 40, 8);
            text_offset = read32(header + 48); text_size = static_cast<std::size_t>(size);
        }
    }
    constexpr std::size_t literal = 0x138;
    require(text_size >= literal + 8, "dispatcher object has no __text");
    Fixture f;
    const auto installed = f.export_address("_objc_msgSend");
    for (std::size_t offset = 0; offset < literal; offset += 4)
        require(f.engine.read32(installed + offset) == read32(text_offset + offset),
            "objc_runtime.cpp's dispatcher encoding differs from runtime/objc/dispatch.S at +" + std::to_string(offset));
    require(f.export_address("_objc_msgSendSuper2") == installed + 0x98 && f.export_address("_objc_msgSendSuper") == installed + 0xb0,
        "dispatcher entry offsets differ from dispatch.S");
    require(f.engine.read64(installed + literal) == f.export_address("___alchemy_objc_lookup"),
        "dispatcher lookup literal does not point to the slow helper");
}
// Resolve a selector on demand, then send the same selector to super from
// the newly installed IMP. The second resolution belongs to the parent.
void test_super_resolution(bool cached) {
    set_cache(cached);
    Fixture f;
    const auto root = f.runtime.register_native_class("ResolverRoot", 0, 8);
    const auto parent = f.runtime.register_native_class("ResolverParent", root, 8);
    const auto child = f.runtime.register_native_class("ResolverChild", parent, 8);
    const auto parent_meta = f.engine.read64(parent), child_meta = f.engine.read64(child);
    const auto object = f.runtime.allocate(child), super = f.process.allocate_guest(16);
    const auto instance_sel = f.runtime.selector("dynamicValue:"), class_sel = f.runtime.selector("dynamicKind:");
    const auto fallback = f.runtime.selector("dynamicFallback:"), types = f.string("Q@:Q");
    const auto parent_imp = f.engine.register_guest_call([&](auto& s, auto&) {
        require(s.x[0] == (s.x[1] == instance_sel ? object : child) && s.x[2] == 17,
                "super resolution changed the original receiver or argument");
        s.x[0] = 27;
    });
    const auto child_imp = f.engine.register_guest_call([&](auto& s, auto& m) {
        m.write64(super, s.x[0]);
        m.write64(super + 8, s.x[1] == instance_sel ? child : child_meta);
        s.x[0] = f.call("_objc_msgSendSuper2", {super, s.x[1], s.x[2]}) + 1;
    });
    std::vector<Address> owners;
    const auto resolve_class = f.runtime.selector("resolveClassMethod:");
    const auto resolve = [&](auto& s, auto& m) {
        const auto owner = s.x[0];
        owners.push_back(owner);
        if (s.x[2] == fallback && s.x[1] == resolve_class) { s.x[0] = 0; return; }
        const auto destination = s.x[1] == resolve_class ? m.read64(owner) : owner;
        s.x[0] = f.call("_class_addMethod", {destination, s.x[2], owner == child ? child_imp : parent_imp, types});
    };
    for (const auto* name : {"resolveInstanceMethod:", "resolveClassMethod:"})
        static_cast<void>(f.runtime.add_native_method(root, name, resolve, true, "B@::"));
    for (int i = 0; i < 3; ++i)
        require(f.call("_objc_msgSend", {object, instance_sel, 17}) == 28 &&
                f.call("_objc_msgSend", {child, class_sel, 17}) == 28, "dynamic super dispatch");
    require(owners == std::vector<Address>{child, parent, child, parent},
            "super resolution repeated or used the receiver's class");
    // objc_msgSendSuper specifies the lookup start directly. The ordinary
    // class can decline and let its metaclass resolve the instance method.
    owners.clear();
    f.engine.write64(super, child); f.engine.write64(super + 8, parent_meta);
    require(f.call("_objc_msgSendSuper", {super, fallback, 17}) == 27 &&
            owners == std::vector<Address>{parent, parent_meta}, "metaclass resolver fallback");
    f.call("_object_dispose", {object});
}
// Message forwarding: +resolveInstanceMethod: adds a method, -forwardingTargetForSelector:
// redirects through objc_msgSend, the host send path and performSelector:, the forward
// handler receives the original registers, and _objc_msgForward always forwards.
void test_forwarding(bool cached) {
    set_cache(cached);
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto target_class = f.runtime.register_native_class("ForwardTarget", root, 8);
    require(f.add_guest_method(target_class, "answer", f.code(return_27)), "target method");
    const auto target = f.runtime.allocate(target_class);
    // +resolveInstanceMethod: adds -dynamic the first time it is asked.
    const auto resolving = f.runtime.register_native_class("ResolvingHost", root, 8);
    static int resolved{};
    resolved = 0;   // runs once per cache mode
    static_cast<void>(f.runtime.add_native_method(resolving, "resolveInstanceMethod:", [&f, resolving](auto& s, auto&) {
        s.x[0] = 0;
        if (s.x[2] != f.runtime.selector("dynamic")) return;
        ++resolved;
        static_cast<void>(f.runtime.add_native_method(resolving, "dynamic", [](auto& inner, auto&) { inner.x[0] = 42; }, false, "q@:"));
        s.x[0] = 1;
    }, true, "B@::"));
    const auto resolver_object = f.runtime.allocate(resolving);
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSend", {resolver_object, f.runtime.selector("dynamic")}) == 42, "resolved method");
    require(resolved == 1, "+resolveInstanceMethod: is asked once, then the method exists");
    // -forwardingTargetForSelector: names the target for -answer.
    const auto proxy_class = f.runtime.register_native_class("ForwardingProxy", root, 8);
    static_cast<void>(f.runtime.add_native_method(proxy_class, "forwardingTargetForSelector:", [&f, target](auto& s, auto&) {
        s.x[0] = s.x[2] == f.runtime.selector("answer") ? target : 0;
    }, false, "@@::"));
    const auto proxy = f.runtime.allocate(proxy_class);
    for (int i = 0; i < 3; ++i) require(f.call("_objc_msgSend", {proxy, f.runtime.selector("answer")}) == 27, "objc_msgSend forwards to the target");
    require(f.runtime.send(proxy, "answer", {}).x0 == 27, "the host send path forwards");
    require(f.call("_objc_msgSend", {proxy, f.runtime.selector("performSelector:"), f.runtime.selector("answer")}) == 27, "performSelector: forwards");
    // Nothing forwards -unknown: the explicit stop.
    bool stopped{};
    try { static_cast<void>(f.call("_objc_msgSend", {proxy, f.runtime.selector("unknown:")})); }
    catch (const std::runtime_error& error) { stopped = std::string(error.what()).find("-[ForwardingProxy unknown:]") != std::string::npos; }
    require(stopped, "an unforwarded message stops explicitly");
    // The forward handler sees the original receiver, selector and arguments.
    static Address seen_receiver{}, seen_sel{};
    const auto handler = f.process.install_function("__objc_test_forward_handler", [](auto& s, auto&) {
        seen_receiver = s.x[0]; seen_sel = s.x[1]; s.x[0] = s.x[2] + 1000;
    }, std::string(alchemy::objc_library));
    static_cast<void>(f.call("_objc_setForwardHandler", {handler, 0}));
    require(f.call("_objc_msgSend", {proxy, f.runtime.selector("unknown:"), 5}) == 1005 && seen_receiver == proxy &&
            seen_sel == f.runtime.selector("unknown:"), "the forward handler gets the message");
    // class_getMethodImplementation of a missing method is _objc_msgForward, which forwards
    // even when called with a selector the receiver implements.
    const auto message_forward = f.export_address("__objc_msgForward");
    require(f.call("_class_getMethodImplementation", {proxy_class, f.runtime.selector("unknown:")}) == message_forward, "_objc_msgForward IMP");
    require(f.call("_class_getMethodImplementation", {target_class, f.runtime.selector("answer")}) != message_forward, "an existing IMP");
    require(f.call_at(message_forward, {target, f.runtime.selector("answer"), 7}) == 1007, "_objc_msgForward forwards an implemented message too");
    require(f.call_at(message_forward, {proxy, f.runtime.selector("unknown:"), 8}) == 1008, "_objc_msgForward reaches the forward handler");
    static_cast<void>(f.call("_objc_setForwardHandler", {0, 0}));
    for (const auto object : {target, proxy, resolver_object}) f.call("_objc_release", {object});
}

void test_ownership_dispatch() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("OwnershipBase", root);
    const auto child = f.runtime.register_native_class("OwnershipChild", base);
    const auto retain = f.runtime.selector("retain");
    const auto object = f.runtime.allocate(child);
    const auto instance_method = f.call("_class_getInstanceMethod", {root, retain});
    const auto class_method = f.call("_class_getClassMethod", {root, retain});
    require(instance_method && class_method && class_method != instance_method, "class and instance ownership methods alias");
    unsigned instance_calls{}, class_calls{}, initiated{}, deallocated{};
    const auto replacement = f.process.install_function("_test_retain_instance", [&](auto&, auto&) { ++instance_calls; });
    const auto class_replacement = f.process.install_function("_test_retain_class", [&](auto&, auto&) { ++class_calls; });
    f.call("__method_setImplementationRawUnsafe", {instance_method, replacement});
    f.call("__objc_flush_caches", {root});
    f.call("_objc_msgSend", {object, retain});
    require(instance_calls == 1, "raw method write did not affect explicit messages");
    f.call("_objc_retain", {object});
    f.call("_objc_release", {object});
    require(instance_calls == 1, "raw method write changed optimized ownership");
    const auto fresh = f.runtime.register_native_class("UninitializedOwnershipChild", base);
    f.call("__method_setImplementationRawUnsafe", {class_method, class_replacement});
    f.call("_objc_retain", {fresh});
    f.call("_objc_retain", {fresh});
    require(class_calls == 1, "the first class retain must dispatch before ownership optimizations apply");
    class_calls = 0;
    f.call("_method_setImplementation", {class_method, class_replacement});
    f.call("_objc_retain", {child});
    require(class_calls == 1 && instance_calls == 1, "optimized class retain missed the metaclass override");
    const auto count_method = f.call("_class_getInstanceMethod", {root, f.runtime.selector("retainCount")});
    f.call("_method_exchangeImplementations", {count_method, count_method});
    f.call("_objc_retain", {object});
    require(instance_calls == 2, "retainCount swizzle did not invalidate inherited ownership fast paths");

    static_cast<void>(f.runtime.add_native_method(base, "dealloc", [&](auto&, auto&) { ++deallocated; }));
    static_cast<void>(f.runtime.add_native_method(base, "_objc_initiateDealloc", [&](auto&, auto&) { ++initiated; }));
    f.call("_objc_release", {object});
    require(deallocated == 1 && !initiated, "dealloc initiation ran without opt-in");
    const auto existing = f.runtime.allocate(child);
    f.call("__class_setCustomDeallocInitiation", {base});
    const auto newer = f.runtime.register_native_class("OwnershipNewChild", base);
    f.call("_objc_release", {existing});
    f.call("_objc_release", {f.runtime.allocate(newer)});
    require(deallocated == 1 && initiated == 2, "custom dealloc initiation was not inherited");
}

void test_protocol_selector_binding() {
    Fixture f;
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); },
        "/usr/lib/libSystem.B.dylib"));
    // Two 72-byte protocol records. The derived protocol adopts the one
    // with an absolute required instance-method description.
    const auto data = f.process.allocate_guest(384);
    f.engine.fill_bytes(data, 0, 384);
    const auto base = data + 16, child = data + 88, parents = data + 160, methods = data + 176;
    const auto put = [&f](Address at, std::string_view value) {
        f.engine.write_bytes(at, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        return at;
    };
    f.engine.write64(data, base);
    f.engine.write64(data + 8, child);
    f.engine.write64(base + 8, put(data + 224, "BindingBase"));
    f.engine.write64(base + 24, methods);
    f.engine.write32(base + 64, 72);
    f.engine.write64(child + 8, put(data + 248, "BindingChild"));
    f.engine.write64(child + 16, parents);
    f.engine.write32(child + 64, 72);
    f.engine.write64(parents, 1);
    f.engine.write64(parents + 8, base);
    f.engine.write32(methods, 24);
    f.engine.write32(methods + 4, 1);
    f.engine.write64(methods + 8, put(data + 272, "initialName"));
    f.engine.write64(methods + 16, put(data + 304, "q@:"));
    alchemy::ImageRuntimeInfo image{};
    image.module_id = 81;
    image.begin = data;
    image.end = data + 384;
    image.sections = {{"__DATA", "__objc_protolist", data, 16, 0}};
    f.runtime.prepare_images(std::span(&image, 1));

    const auto initial = f.runtime.selector("initialName"), bound = f.runtime.selector("boundName");
    require(f.call("_protocol_getMethodDescription", {child, initial, 1, 1}) == initial, "initial protocol description");
    f.engine.write64(methods + 8, bound);
    require(f.call("_protocol_getMethodDescription", {child, bound, 1, 1}) == bound &&
            !f.call("_protocol_getMethodDescription", {base, initial, 1, 1}) &&
            !f.call("_protocol_getMethodDescription", {base, bound, 0, 1}), "inherited late-bound protocol selector");
    const auto types = f.call("__protocol_getMethodTypeEncoding", {child, bound, 1, 1});
    require(types && f.engine.read32(types) == ('q' | '@' << 8 | ':' << 16) &&
            !f.call("__protocol_getMethodTypeEncoding", {child, initial, 1, 1}),
            "protocol encoding did not follow the updated selector");
    const auto count = f.process.allocate_guest(4);
    const auto list = f.call("_protocol_copyMethodDescriptionList", {base, 1, 1, count});
    require(list && f.engine.read32(count) == 1 && f.engine.read64(list) == bound &&
            f.engine.read64(list + 8) == types && !f.engine.read64(list + 16) && !f.engine.read64(list + 24),
            "protocol description copy did not match lookup");
    f.engine.write64(methods + 8, UINT64_MAX);
    require(f.call("_protocol_getMethodDescription", {base, initial, 1, 1}) == initial &&
            !f.call("_protocol_getMethodDescription", {base, bound, 1, 1}), "only registered selectors can override image names");
}

void test_zone_copy_and_weak_cleanup() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto weak = f.process.allocate_guest(8);
    f.engine.write64(weak, 0);
    const auto zoned = f.call("_class_createInstanceFromZone", {root, 8, 0x1234});
    const auto tail = f.call("_object_getIndexedIvars", {zoned});
    f.engine.write64(tail, 0x0123456789abcdefULL);
    const auto duplicate = f.call("_object_copyFromZone", {zoned, 8, 0x1234});
    require(duplicate && duplicate != zoned &&
            f.engine.read64(f.call("_object_getIndexedIvars", {duplicate})) == 0x0123456789abcdefULL &&
            !f.call("_object_copy", {zoned, 9}), "zone compatibility and bounded indexed byte copy");
    require(f.call("_objc_storeWeak", {weak, zoned}) == zoned, "register weak reference before clearing");
    static_cast<void>(f.call("_objc_clear_deallocating", {zoned}));
    require(!f.engine.read64(weak) && f.call("_object_getClass", {zoned}) == root &&
            f.call("_objc_storeWeak", {weak, duplicate}) == duplicate, "weak clearing preserves storage and permits reuse");
    static_cast<void>(f.call("_objc_release", {zoned}));
    require(f.engine.read64(weak) == duplicate, "old weak referent cleared a reused slot");
    static_cast<void>(f.call("_objc_release", {duplicate}));
    require(!f.engine.read64(weak), "new weak referent must clear the slot");
}

void test_weak_load_during_association_cleanup() {
    Fixture f;
    auto& objects = f.process.objects();
    // A provider-owned instance can reach final cleanup without sending
    // NSObject's -dealloc. Dropping its associations can reenter libobjc.
    const auto object = objects.create(8, f.runtime.find_class("NSObject"));
    const auto slots = f.process.allocate_guest(16);
    require(f.call("_objc_initWeak", {slots, object}) == object, "register provider weak reference");
    f.call("_objc_moveWeak", {slots + 8, slots});
    unsigned cleared = 0;
    objects.set_association_clearer([&](Address owner) {
        ++cleared;
        require(owner == object && f.engine.read64(slots + 8) == owner, "weak slot missing during cleanup");
        require(!f.call("_objc_loadWeakRetained", {slots + 8}), "weak load revived a retired instance");
    });
    objects.require(object)->has_associations = true;
    objects.release(object);
    objects.set_association_clearer({});
    require(cleared == 1 && !f.engine.read64(slots) && !f.engine.read64(slots + 8),
            "association or moved weak slot survived cleanup");
}

// The runtime API beyond dispatch: versions, method type queries, ivars by Ivar and by name,
// indexed ivars, object_copy, run-time properties, sel_isMapped, outlined ARC calls.
void test_runtime_api() {
    Fixture f;
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0] ? s.x[0] : 1); },
        "/usr/lib/libSystem.B.dylib"));
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.call("_objc_allocateClassPair", {root, f.string("ApiProbe"), 0});
    require(cls != 0, "objc_allocateClassPair");
    require(f.call("_class_addIvar", {cls, f.string("_value"), 8, 3, f.string("q")}) == 1 &&
            f.call("_class_addIvar", {cls, f.string("_object"), 8, 3, f.string("@")}) == 1, "class_addIvar");
    static_cast<void>(f.call("_objc_registerClassPair", {cls}));
    require(f.call("_class_getVersion", {cls}) == 0, "class_getVersion before a set");
    static_cast<void>(f.call("_class_setVersion", {cls, 7}));
    require(f.call("_class_getVersion", {cls}) == 7, "class_setVersion");
    // Method type encodings, with and without offsets.
    require(f.add_guest_method(cls, "sum:with:", f.code(return_42), "q32@0:8q16q24"), "typed method");
    const auto method = f.call("_class_getInstanceMethod", {cls, f.runtime.selector("sum:with:")});
    require(f.call("_method_getNumberOfArguments", {method}) == 4, "method_getNumberOfArguments");
    const auto read = [&f](Address address) { const auto bytes = f.engine.read_string(address, 1, 64); return std::string(bytes.begin(), bytes.end()); };
    const auto fresh_name = f.string("lookupOnly:");
    require(read(f.call("_sel_getName", {0})) == "<null selector>" &&
            !f.call("_sel_lookUpByName", {0}) && !f.call("_sel_lookUpByName", {fresh_name}), "null and unregistered selectors");
    const auto fresh_sel = f.call("_sel_registerName", {fresh_name});
    require(fresh_sel && f.call("_sel_lookUpByName", {fresh_name}) == fresh_sel, "lookup finds a registered selector");
    const auto bare_root = f.runtime.register_native_class("BareRoot", 0, 8);
    const auto forward = f.export_address("__objc_msgForward");
    require(f.call("_class_getMethodImplementation", {bare_root, fresh_sel}) == forward,
            "missing method on a root class without a resolver");
    const auto child = f.runtime.register_native_class("ApiChild", cls, 8);
    const auto inherited = f.runtime.selector("sum:with:");
    require(f.call("_class_addMethod", {child, inherited, 0, 0}) &&
            f.call("_class_getMethodImplementation", {child, inherited}) == forward, "nil IMP masks an inherited method");
    const auto selectors = f.process.allocate_guest(24), implementations = f.process.allocate_guest(24);
    const auto failures = f.process.allocate_guest(4), imp = f.code(return_27);
    f.engine.write64(selectors, inherited);
    f.engine.write64(selectors + 8, fresh_sel);
    f.engine.write64(selectors + 16, inherited);
    for (unsigned i = 0; i < 3; ++i) f.engine.write64(implementations + 8 * i, imp);
    const auto rejected = f.call("_class_addMethodsBulk", {child, selectors, implementations, 0, 3, failures});
    require(rejected && f.engine.read32(failures) == 2 && f.engine.read64(rejected) == inherited &&
            f.engine.read64(rejected + 8) == inherited && !f.engine.read64(rejected + 16) &&
            f.call("_class_getMethodImplementation", {child, fresh_sel}) == imp &&
            f.call("_class_getMethodImplementation", {child, inherited}) == forward, "bulk addition reports only conflicts");
    static_cast<void>(f.call("_class_replaceMethodsBulk", {child, selectors, implementations, 0, 1}));
    require(f.call("_class_getMethodImplementation", {child, inherited}) == imp, "bulk replacement overrides forwarding");
    require(read(f.call("_method_copyReturnType", {method})) == "q" && read(f.call("_method_copyArgumentType", {method, 1})) == ":" &&
            f.call("_method_copyArgumentType", {method, 4}) == 0, "method_copyReturnType/ArgumentType");
    const auto buffer = f.process.allocate_guest(16);
    static_cast<void>(f.call("_method_getArgumentType", {method, 0, buffer, 16}));
    require(read(buffer) == "@", "method_getArgumentType");
    static_cast<void>(f.call("_method_getArgumentType", {method, UINT32_MAX, buffer, 16}));
    require(!f.call("_method_copyArgumentType", {method, UINT32_MAX}) && !f.engine.read64(buffer),
            "an out-of-range unsigned argument index must not wrap to the return type");
    require(f.add_guest_method(cls, "frame:", f.code(return_42), "{CGRect={CGPoint=dd}{CGSize=dd}}40@0:8^{CGRect={CGPoint=dd}{CGSize=dd}}16@\"NSString\"24@?32"),
            "struct method");
    const auto struct_method = f.call("_class_getInstanceMethod", {cls, f.runtime.selector("frame:")});
    require(f.call("_method_getNumberOfArguments", {struct_method}) == 5 &&
            read(f.call("_method_copyArgumentType", {struct_method, 3})) == "@\"NSString\"", "nested and quoted types");
    // Instance variables.
    const auto object = f.call("_class_createInstance", {cls, 32});
    const auto value_ivar = f.call("_class_getInstanceVariable", {cls, f.string("_value")});
    static_cast<void>(f.call("_object_setIvar", {object, value_ivar, 1234}));
    require(f.call("_object_getIvar", {object, value_ivar}) == 1234, "object_setIvar/object_getIvar");
    const auto out = f.process.allocate_guest(8);
    require(f.call("_object_getInstanceVariable", {object, f.string("_value"), out}) == value_ivar && f.engine.read64(out) == 1234,
            "object_getInstanceVariable");
    const auto other = f.runtime.allocate(root);
    require(f.call("_object_setInstanceVariableWithStrongDefault", {object, f.string("_object"), other}) != 0 &&
            f.call("_objc_msgSend", {other, f.runtime.selector("retainCount")}) == 2, "a strong ivar retains");
    const auto indexed = f.call("_object_getIndexedIvars", {object});
    require(indexed > object && indexed - object == f.call("_class_getInstanceSize", {cls}), "object_getIndexedIvars");
    const auto copy = f.call("_object_copy", {object, 0});
    require(copy && copy != object && f.call("_object_getIvar", {copy, value_ivar}) == 1234, "object_copy");
    // Properties added at run time.
    const auto attributes = f.process.allocate_guest(32);
    f.engine.write64(attributes, f.string("T")); f.engine.write64(attributes + 8, f.string("@\"NSString\""));
    f.engine.write64(attributes + 16, f.string("N")); f.engine.write64(attributes + 24, f.string(""));
    require(f.call("_class_addProperty", {cls, f.string("title"), attributes, 2}) == 1 &&
            f.call("_class_addProperty", {cls, f.string("title"), attributes, 2}) == 0, "class_addProperty once");
    const auto property = f.call("_class_getProperty", {cls, f.string("title")});
    require(property && read(f.call("_property_getAttributes", {property})) == "T@\"NSString\",N", "property attributes");
    require(read(f.call("_property_copyAttributeValue", {property, f.string("T")})) == "@\"NSString\"" &&
            f.call("_property_copyAttributeValue", {property, f.string("R")}) == 0, "property_copyAttributeValue");
    const auto count = f.process.allocate_guest(4);
    f.engine.write32(count, 7);
    require(!f.call("_property_copyAttributeList", {0, count}) && !f.engine.read32(count), "null property");
    const auto list = f.call("_property_copyAttributeList", {property, count});
    require(list && f.engine.read32(count) == 2 && read(f.engine.read64(list)) == "T" && read(f.engine.read64(list + 24)) == "", "property_copyAttributeList");
    require(f.call("_class_replaceProperty", {cls, f.string("title"), attributes, 1}) == 1 &&
            read(f.call("_property_getAttributes", {f.call("_class_getProperty", {cls, f.string("title")})})) == "T@\"NSString\"", "class_replaceProperty");
    const auto external_property = f.process.allocate_guest(16);
    f.engine.write64(external_property, f.string("custom"));
    f.engine.write64(external_property + 8, f.string("Sfoo\",\"longName\"bar,,N"));
    require(read(f.call("_property_copyAttributeValue", {external_property, f.string("longName")})) == "bar" &&
            !f.call("_property_copyAttributeValue", {external_property, 0}), "caller-owned property and quoted attribute name");
    const auto custom_attributes = f.process.allocate_guest(32);
    f.engine.write64(custom_attributes, f.string("skip")); f.engine.write64(custom_attributes + 8, 0);
    f.engine.write64(custom_attributes + 16, f.string("longName")); f.engine.write64(custom_attributes + 24, f.string(""));
    require(f.call("_class_addProperty", {cls, f.string("custom"), custom_attributes, 2}) &&
            read(f.call("_property_getAttributes", {f.call("_class_getProperty", {cls, f.string("custom")})})) == "\"longName\"",
            "skip a null value and preserve an empty value");
    // +allocWithZone: ignores the zone (any zone, as Apple's runtime).
    const auto zoned = f.call("_objc_msgSend", {root, f.runtime.selector("allocWithZone:"), 0x1234});
    require(zoned != 0 && f.call("_object_getClass", {zoned}) == root, "allocWithZone: with a zone");
    static_cast<void>(f.call("_objc_release", {zoned}));
    // method_invoke: the IMP with the method's selector.
    require(f.call("_method_invoke", {object, method}) == 42, "method_invoke calls the IMP");
    // The root class's own implementations.
    const auto probe = f.call("__objc_rootAlloc", {root});
    require(probe != 0 && f.call("__objc_rootRetain", {probe}) == probe && f.call("__objc_rootRetainCount", {probe}) == 2, "_objc_rootRetain");
    static_cast<void>(f.call("__objc_rootRelease", {probe}));
    require(f.call("__objc_rootTryRetain", {probe}) == 1 && f.call("__objc_rootIsDeallocating", {probe}) == 0 &&
            f.call("__objc_rootHash", {probe}) == probe, "_objc_rootTryRetain / IsDeallocating / Hash");
    static_cast<void>(f.call("__objc_rootRelease", {probe}));
    static_cast<void>(f.call("__objc_rootDealloc", {probe}));
    require(!f.process.objects().peek(probe).has_value(), "_objc_rootDealloc frees the object");
    // objc_retain_autorelease: one more reference until the pool pops.
    const auto references = [&f](Address target) { return f.call("_objc_msgSend", {target, f.runtime.selector("retainCount")}); };
    const auto before = references(other);
    const auto pool = f.call("_objc_autoreleasePoolPush", {});
    require(f.call("_objc_retain_autorelease", {other}) == other && references(other) == before + 1, "objc_retain_autorelease");
    static_cast<void>(f.call("_objc_autoreleasePoolPop", {pool}));
    require(references(other) == before, "the pool releases it");
    // objc_enumerateClasses over the classes made at run time (OBJC_DYNAMIC_CLASSES).
    const auto first = f.call("_objc_allocateClassPair", {root, f.string("AlchemyEnumA"), 0});
    static_cast<void>(f.call("_objc_registerClassPair", {first}));
    const auto second = f.call("_objc_allocateClassPair", {first, f.string("AlchemyEnumB"), 0});
    static_cast<void>(f.call("_objc_registerClassPair", {second}));
    // Extra class bytes: zeroed, after the class and the metaclass (object_getIndexedIvars); a name in
    // use gives Nil.
    const auto extra = f.call("_objc_allocateClassPair", {root, f.string("AlchemyExtraBytes"), 24});
    require(extra != 0 && f.call("_objc_allocateClassPair", {root, f.string("AlchemyEnumA"), 0}) == 0, "objc_allocateClassPair with extra bytes");
    static_cast<void>(f.call("_objc_registerClassPair", {extra}));
    const auto extra_meta = f.call("_object_getClass", {extra});
    const auto class_bytes = f.call("_object_getIndexedIvars", {extra}), meta_bytes = f.call("_object_getIndexedIvars", {extra_meta});
    require(class_bytes == extra + 40 && meta_bytes == extra_meta + 40 && f.engine.read64(class_bytes + 16) == 0 && f.engine.read64(meta_bytes + 16) == 0,
            "the extra bytes follow the class and the metaclass");
    f.engine.write64(class_bytes + 16, 0x5a5a);
    f.engine.write64(meta_bytes, 0xa5a5);
    require(f.call("_class_getSuperclass", {extra}) == root && f.engine.read64(class_bytes + 16) == 0x5a5a && f.call("_class_getSuperclass", {extra_meta}) != 0,
            "writing the extra bytes leaves the class intact");
    // objc_duplicateClass: same superclass and methods, each its own Method; Nil for a taken name.
    const auto original = f.call("_objc_allocateClassPair", {root, f.string("AlchemyDupOriginal"), 0});
    require(f.add_guest_method(original, "answer", f.code(return_27)), "a method to duplicate");
    const auto ivar_name = f.string("_number");
    require(f.call("_class_addIvar", {original, ivar_name, 8, 3, f.string("q")}), "an ivar to duplicate");
    static_cast<void>(f.call("_class_setVersion", {original, 19}));
    static_cast<void>(f.call("_objc_registerClassPair", {original}));
    const auto duplicate = f.call("_objc_duplicateClass", {original, f.string("AlchemyDupCopy"), 0});
    const auto original_ivar = f.call("_class_getInstanceVariable", {original, ivar_name});
    require(original_ivar && f.call("_class_getInstanceVariable", {duplicate, ivar_name}) == original_ivar &&
            f.call("_class_getVersion", {duplicate}) == 19, "duplicate preserves ivar identity and class version");
    const auto answer = f.runtime.selector("answer");
    require(duplicate != 0 && duplicate != original && f.call("_class_getSuperclass", {duplicate}) == root &&
            f.call("_objc_getClass", {f.string("AlchemyDupCopy")}) == duplicate, "objc_duplicateClass registers the copy");
    const auto copied = f.call("_class_getInstanceMethod", {duplicate, answer}), own = f.call("_class_getInstanceMethod", {original, answer});
    require(copied != 0 && copied != own && f.call("_method_getImplementation", {copied}) == f.call("_method_getImplementation", {own}),
            "the copy has its own Method with the same IMP");
    static_cast<void>(f.call("_method_setImplementation", {copied, f.code(return_42)}));
    const auto copy_object = f.call("_class_createInstance", {duplicate, 0}), original_object = f.call("_class_createInstance", {original, 0});
    require(f.call("_objc_msgSend", {copy_object, answer}) == 42 && f.call("_objc_msgSend", {original_object, answer}) == 27,
            "changing the copy's method leaves the original");
    require(f.call("_objc_duplicateClass", {original, f.string("AlchemyDupCopy"), 0}) == 0, "objc_duplicateClass with a name in use");
    static_cast<void>(f.call("_objc_release", {copy_object}));
    static_cast<void>(f.call("_objc_release", {original_object}));
    const auto extra_object = f.call("_class_createInstance", {extra, 0});
    require(extra_object != 0 && f.call("_object_getClass", {extra_object}) == extra, "an instance of a class with extra bytes");
    static_cast<void>(f.call("_objc_release", {extra_object}));
    static std::vector<Address> enumerated;
    static bool stop_early = false;
    const auto visit = f.process.install_function("_objc_test_enumerate", [](transmute::CpuState& s, transmute::GuestMemory& m) {
        enumerated.push_back(s.x[1]);
        if (stop_early) m.write8(s.x[2], 1);
    });
    const auto block = f.process.allocate_guest(32);
    f.engine.fill_bytes(block, 0, 32);
    f.engine.write64(block + 16, visit);
    const auto enumerate = [&](Address image, Address subclassing) {
        enumerated.clear();
        static_cast<void>(f.call("_objc_enumerateClasses", {image, f.string("AlchemyEnum"), 0, subclassing, block}));
        return enumerated;
    };
    require(enumerate(~0ULL, 0).size() == 2, "both classes made at run time");
    require(enumerate(~0ULL, second).empty(), "a class is not its own subclass");
    require(enumerate(~0ULL, first) == std::vector<Address>{second}, "only the subclass of AlchemyEnumA");
    stop_early = true;
    require(enumerate(~0ULL, 0).size() == 1, "*stop ends the enumeration");
    stop_early = false;
    require(enumerate(0x1234, 0).empty(), "an unknown image has no classes");
    // objc_addLoadImageFunc: called for the images already initialized (none in this fixture).
    static int images_seen = 0;
    const auto loader = f.process.install_function("_objc_test_load_image", [](transmute::CpuState&, transmute::GuestMemory&) { ++images_seen; });
    static_cast<void>(f.call("_objc_addLoadImageFunc", {loader}));
    require(images_seen == 0, "no image is initialized here");
    // Protocols made at run time.
    const auto proto = f.call("_objc_allocateProtocol", {f.string("AlchemyRuntimeProtocol")});
    require(proto != 0 && f.call("_objc_allocateProtocol", {f.string("AlchemyRuntimeProtocol")}) == 0, "objc_allocateProtocol once per name");
    require(f.call("_objc_getProtocol", {f.string("AlchemyRuntimeProtocol")}) == 0, "not visible before objc_registerProtocol");
    f.call("_protocol_addMethodDescription", {proto, f.runtime.selector("ping:"), f.string("v@:@"), 1, 1});
    f.call("_protocol_addProperty", {proto, f.string("title"), attributes, 2, 1, 1});
    f.call("_objc_registerProtocol", {proto});
    require(f.call("_objc_getProtocol", {f.string("AlchemyRuntimeProtocol")}) == proto, "objc_registerProtocol");
    f.call("_protocol_addMethodDescription", {proto, f.runtime.selector("late"), f.string("v@:"), 1, 1});
    require(f.call("_protocol_getMethodDescription", {proto, f.runtime.selector("ping:"), 1, 1}) == f.runtime.selector("ping:") &&
            f.call("_protocol_getMethodDescription", {proto, f.runtime.selector("late"), 1, 1}) == 0, "a registered protocol is immutable");
    // No extended types recorded: _protocol_getMethodTypeEncoding gives the plain types.
    require(read(f.call("__protocol_getMethodTypeEncoding", {proto, f.runtime.selector("ping:"), 1, 1})) == "v@:@" &&
            f.call("__protocol_getMethodTypeEncoding", {proto, f.runtime.selector("ping:"), 0, 1}) == 0,
            "_protocol_getMethodTypeEncoding of a run-time protocol");
    const auto property_count = f.process.allocate_guest(4);
    const auto properties = f.call("_protocol_copyPropertyList", {proto, property_count});
    require(properties && f.engine.read32(property_count) == 1 && read(f.call("_property_getName", {f.engine.read64(properties)})) == "title",
            "protocol_copyPropertyList");
    require(f.call("_protocol_getProperty", {proto, f.string("title"), 1, 1}) == f.engine.read64(properties) &&
            f.call("_protocol_copyPropertyList2", {proto, property_count, 0, 1}) == 0, "protocol_getProperty; no optional properties");
    require(f.call("_class_addProtocol", {cls, proto}) == 1 && f.call("_class_conformsToProtocol", {cls, proto}) == 1, "a class adopts it");
    require(f.call("_class_respondsToMethod", {cls, f.runtime.selector("class")}) == f.call("_class_respondsToSelector", {cls, f.runtime.selector("class")}),
            "class_respondsToMethod");
    const auto weak = f.process.allocate_guest(8);
    require(f.call("_objc_initWeakOrNil", {weak, other}) == other && f.call("_objc_storeWeakOrNil", {weak, 0}) == 0, "the OrNil weak forms");
    // Selectors, class lists, outlined ARC calls.
    require(f.call("_sel_isMapped", {f.runtime.selector("sum:with:")}) == 1 && f.call("_sel_isMapped", {0x12345}) == 0, "sel_isMapped");
    const auto classes = f.call("_objc_copyClassList", {count});
    require(classes && f.engine.read32(count) > 1, "objc_copyClassList");
    require(f.call("_objc_retain_x1", {0, other}) == other && f.call("_objc_msgSend", {other, f.runtime.selector("retainCount")}) == 3, "objc_retain_x1");
    static_cast<void>(f.call("_objc_release_x1", {0, other}));
    require(f.call("_objc_msgSend", {other, f.runtime.selector("retainCount")}) == 2, "objc_release_x1");
    require(f.call("_objc_unretainedObject", {other}) == other, "objc_unretainedObject is the identity");
    // objc_sync_try_enter: recursive for the owner, NO for another thread while held, nil succeeds.
    require(f.call("_objc_sync_try_enter", {other}) == 1 && f.call("_objc_sync_try_enter", {other}) == 1 &&
            f.call("_objc_sync_try_enter", {0}) == 1, "objc_sync_try_enter takes the monitor");
    const auto try_entry = f.export_address("_objc_sync_try_enter");
    auto worker = f.engine.fork_thread(0, 0);
    const auto elsewhere = [&] {
        return std::async(std::launch::async, [&] { return worker->invoke_callback(try_entry, std::array<Address, 1>{other}); }).get();
    };
    require(elsewhere() == 0, "another thread cannot take a held monitor");
    require(f.call("_objc_sync_exit", {other}) == 0 && f.call("_objc_sync_exit", {other}) == 0, "objc_sync_exit twice");
    require(elsewhere() == 1, "another thread takes the released monitor");
    // An ordinary class allows associated objects (RO_FORBIDS_ASSOCIATED_OBJECTS: tests/alchemy_objc_metadata_tests.cpp).
    require(f.call("___alchemy_objc_forbids_associated_objects", {other}) == 0 &&
            f.call("___alchemy_objc_forbids_associated_objects", {0}) == 0, "associated objects allowed");
    // objc_retain_autoreleaseReturnValue, objc_copyImageHeaders (as many as objc_copyImageNames), objc_autoreleasePoolPrint.
    const auto print_pool = f.call("_objc_autoreleasePoolPush", {});
    require(f.call("_objc_retain_autoreleaseReturnValue", {other}) == other &&
            f.call("_objc_msgSend", {other, f.runtime.selector("retainCount")}) == 3, "objc_retain_autoreleaseReturnValue retains");
    static_cast<void>(f.call("_objc_autoreleasePoolPrint", {}));
    static_cast<void>(f.call("_objc_autoreleasePoolPop", {print_pool}));
    require(f.call("_objc_msgSend", {other, f.runtime.selector("retainCount")}) == 2, "and the pool releases it");
    const auto header_count = f.process.allocate_guest(4);
    static_cast<void>(f.call("_objc_copyImageHeaders", {header_count}));
    static_cast<void>(f.call("_objc_copyImageNames", {count}));
    require(f.engine.read32(header_count) == f.engine.read32(count), "objc_copyImageHeaders");
}

} // namespace

void test_host_state_probes() {
    struct State final : alchemy::ObjectPayload {};
    Fixture f;
    const auto foreign = f.process.allocate_guest(32);
    require(!f.runtime.find_host_state<State>(0) && !f.runtime.find_host_state<State>(foreign) &&
            !f.process.objects().peek(foreign), "a guest pointer probe must not require or adopt an object");
    bool rejected = false;
    try { static_cast<void>(f.runtime.host_state<State>(foreign)); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "creating state still requires an object store record");
    const auto object = f.runtime.allocate(f.runtime.find_class("NSObject"));
    require(!f.runtime.find_host_state<State>(object), "probe of a fresh object must not create state");
    const auto state = f.runtime.host_state<State>(object);
    require(f.runtime.find_host_state<State>(object) == state, "probe must return the attached state");
    static_cast<void>(f.call("_objc_release", {object}));
    require(!f.runtime.find_host_state<State>(object), "a released object has no attached state");
}

// A dealloc that destructs the object and keeps its memory, as Chrome's Objective-C zombies do
// (objc_destructInstance, then object_dispose much later): until object_dispose no new object
// takes the address, and object_dispose then frees it.
void test_destructed_memory_kept() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto keeper = f.runtime.register_native_class("ZombieKeeper", root, 16);
    // The keeping dealloc is guest code (as Chrome's replacement -[NSObject dealloc] is):
    // x0 = self; objc_destructInstance(self); return.
    const auto destruct = f.export_address("_objc_destructInstance");
    std::array<std::uint32_t, 10> keeping{
        0xa9bf7bfd,   // stp x29, x30, [sp, #-16]!
        0x910003fd,   // mov x29, sp
        0x58000090,   // ldr x16, #16 (the literal below)
        0xd63f0200,   // blr x16
        0xa8c17bfd,   // ldp x29, x30, [sp], #16
        0xd65f03c0,   // ret
        static_cast<std::uint32_t>(destruct), static_cast<std::uint32_t>(destruct >> 32), 0, 0};
    require(f.add_guest_method(keeper, "dealloc", f.code(keeping), "v@:"), "class_addMethod dealloc");
    const auto object = f.runtime.allocate(keeper);
    static_cast<void>(f.call("_objc_release", {object}));
    require(f.process.objects().peek(object).has_value(), "a destructed, kept object is still allocated");
    std::vector<Address> fresh;
    for (int i = 0; i < 256; ++i) {
        fresh.push_back(f.runtime.allocate(keeper));
        require(fresh.back() != object, "a new object took the address of a destructed, kept one");
    }
    // Chrome turns a kept object into a zombie of its own class before freeing it much later.
    const auto zombie = f.runtime.register_native_class("KeptZombie", root, 16);
    static_cast<void>(f.call("_object_setClass", {object, zombie}));
    static_cast<void>(f.call("_object_dispose", {object}));
    require(!f.process.objects().peek(object).has_value(), "object_dispose freed the kept object");
    // An ordinary object (NSObject's dealloc) is freed at its last release, as before.
    const auto plain = f.runtime.register_native_class("PlainObject", root, 16);
    const auto gone = f.runtime.allocate(plain);
    static_cast<void>(f.call("_objc_release", {gone}));
    require(!f.process.objects().peek(gone).has_value(), "an ordinary object is freed at its last release");
    // A dealloc that ends with object_dispose instead of [super dealloc] (Foundation's host
    // deallocs) is freed after it, as before.
    const auto host = f.runtime.register_native_class("HostDisposing", root, 16);
    static_cast<void>(f.runtime.add_native_method(host, "dealloc", [&f](auto& s, auto&) {
        static_cast<void>(f.call("_object_dispose", {s.x[0]}));
    }, false, "v@:"));
    const auto hosted = f.runtime.allocate(host);
    static_cast<void>(f.call("_objc_release", {hosted}));
    require(!f.process.objects().peek(hosted).has_value(), "a dealloc ending in object_dispose frees the object");
    // A dealloc that reaches the root -[NSObject dealloc] from a subclass's (a host class's
    // dealloc sending [super dealloc]) is freed as well.
    const auto derived = f.runtime.register_native_class("SuperCalling", root, 16);
    static_cast<void>(f.runtime.add_native_method(derived, "dealloc", [&f, derived](auto& s, auto&) {
        static_cast<void>(f.runtime.send_super(s.x[0], derived, f.runtime.selector("dealloc")));
    }, false, "v@:"));
    const auto through = f.runtime.allocate(derived);
    static_cast<void>(f.call("_objc_release", {through}));
    require(!f.process.objects().peek(through).has_value(), "a dealloc reaching NSObject's is freed");
}

// A dealloc may retain and release its own object (Swift's -dealloc thunk retains self before its deinit
// consumes it): as with objc4, retain answers the object without counting it, release does nothing, and
// try_retain (weak loads) fails; the object is still freed when its dealloc ends.
void test_retain_during_dealloc() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.runtime.register_native_class("RetainingDealloc", root, 16);
    bool weak_loaded = true;
    static_cast<void>(f.runtime.add_native_method(cls, "dealloc", [&f, cls, &weak_loaded](auto& s, auto&) {
        const auto self = s.x[0];
        require(f.call("_objc_retain", {self}) == self, "a retain during dealloc did not answer the object");
        weak_loaded = f.process.objects().try_retain(self);
        static_cast<void>(f.call("_objc_release", {self}));
        static_cast<void>(f.runtime.send_super(self, cls, f.runtime.selector("dealloc")));
    }, false, "v@:"));
    const auto object = f.runtime.allocate(cls);
    static_cast<void>(f.call("_objc_release", {object}));
    require(!weak_loaded, "a weak load succeeded during dealloc");
    require(!f.process.objects().peek(object).has_value(), "an object retained and released by its dealloc was not freed");
}

// The Swift runtime installs its hooks with objc_setHook_* and calls the previous hook unconditionally when its
// own lookup fails, so each setter hands back a callable hook that finds nothing (NO or NULL), and afterwards the
// hook it replaced.
void test_hook_chains() {
    Fixture f;
    const auto installed = f.code(return_27);
    for (const auto* setter : {"_objc_setHook_getClass", "_objc_setHook_getImageName", "_objc_setHook_lazyClassNamer"}) {
        const auto previous = f.process.allocate_guest(8), out = f.process.allocate_guest(8);
        f.engine.write64(previous, 0);
        f.call(setter, {installed, previous});
        const auto default_hook = f.engine.read64(previous);
        require(default_hook != 0, "a hook setter handed back no previous hook");
        f.engine.write64(out, 0x55);
        require(f.call_at(default_hook, {f.string("NoSuchClass"), out}) == 0, "the default previous hook did not answer NO/NULL");
        f.call(setter, {default_hook, previous});
        require(f.engine.read64(previous) == installed, "a hook setter did not hand back the hook it replaced");
    }
}

// The Swift runtime lays out a class with an Objective-C superclass from the class's static InstanceStart (0 when
// the compiler doesn't know the superclass's size) and leaves sliding the ivars past the superclass to the runtime:
// _objc_realizeClassFromSwift and objc_readClassPair slide them, updating the offsets the ivar entries point at
// (here 64-bit field offset cells, as in Swift metadata) and the class's extent.
void test_runtime_class_ivar_sliding() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("SlideBase", root, 16);
    const auto base_meta = f.engine.read64(base), root_meta = f.engine.read64(base_meta);
    const auto pair = [&](std::string_view name, std::uint32_t start, bool read_only_ro = false) {
        const auto data = f.process.allocate_guest(1024), label = f.string(name);
        for (Address at = data; at < data + 1024; at += 8) f.engine.write64(at, 0);
        const Address cls = data, meta = data + 64, meta_ro = data + 256, ivars = data + 384, cell = data + 512;
        const Address ro = read_only_ro ? f.process.allocate_guest(4096) : data + 128;
        for (Address at = ro; at < ro + 72; at += 8) f.engine.write64(at, 0);
        f.engine.write64(cls, meta); f.engine.write64(cls + 8, base); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, base_meta); f.engine.write64(meta + 32, meta_ro);
        f.engine.write32(ro, 0); f.engine.write32(ro + 4, start); f.engine.write32(ro + 8, start + 8);
        f.engine.write64(ro + 24, label); f.engine.write64(ro + 48, ivars);
        f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40); f.engine.write64(meta_ro + 24, label);
        f.engine.write32(ivars, 32); f.engine.write32(ivars + 4, 1);
        f.engine.write64(ivars + 8, cell); f.engine.write64(ivars + 16, f.string("value")); f.engine.write64(ivars + 24, f.string("q"));
        f.engine.write32(ivars + 32, 3); f.engine.write32(ivars + 36, 8);
        f.engine.write64(cell, start);
        if (read_only_ro) f.engine.set_memory_access(ro, true, false, false);
        return std::pair{cls, cell};
    };
    for (const auto* entry : {"__objc_realizeClassFromSwift", "_objc_readClassPair"}) {
        const auto [cls, cell] = pair(std::string("Slid") + (entry[1] == '_' ? "Swift" : "Pair"), 0);
        require(f.call(entry, {cls, cls}) == cls, "a runtime class pair was not registered");
        require(f.engine.read64(cell) == 16, "a runtime class's ivar was not slid past its superclass");
        require(f.call("_class_getInstanceSize", {cls}) == 24, "a runtime class's slid instance size");
        const auto ivar = f.call("_class_getInstanceVariable", {cls, f.string("value")});
        require(ivar && f.call("_ivar_getOffset", {ivar}) == 16, "ivar_getOffset after sliding a runtime class");
    }
    const auto [placed, cell] = pair("PlacedPair", 16);
    require(f.call("_objc_readClassPair", {placed, 0}) == placed && f.engine.read64(cell) == 16 &&
            f.call("_class_getInstanceSize", {placed}) == 24, "a class laid out past its superclass was moved");
    // A class_ro_t in read-only memory is copied before it is slid, as objc4's make_ro_writeable copies it.
    const auto [sealed, sealed_cell] = pair("SealedPair", 0, true);
    const auto sealed_ro = f.engine.read64(sealed + 32);
    require(f.call("_objc_readClassPair", {sealed, 0}) == sealed && f.engine.read64(sealed_cell) == 16 &&
            f.call("_class_getInstanceSize", {sealed}) == 24, "a class with a read-only class_ro_t was not slid");
    require(f.engine.read64(sealed + 32) != sealed_ro && f.engine.read32(sealed_ro + 4) == 0,
            "a read-only class_ro_t was not copied before sliding");
    // A runtime can publish the actor restriction after the class is mapped.
    // Duplicates retain this restriction independently of the original class.
    f.engine.write32(f.engine.read64(sealed + 32), 0x400);
    const auto copy = f.call("_objc_duplicateClass", {sealed, f.string("RestrictedCopy"), 0});
    const auto subclass = f.call("_objc_allocateClassPair", {sealed, f.string("RestrictedChild"), 0});
    f.call("_objc_registerClassPair", {subclass});
    for (const auto cls : {sealed, copy, subclass}) {
        const auto object = f.call("_class_createInstance", {cls, 0});
        require(f.call("___alchemy_objc_forbids_associated_objects", {object}) == 1, "association restriction lost");
        f.call("_objc_release", {object});
    }
}

int main(int argc, char** argv) {
    try {
        if (argc > 2 && std::string_view(argv[1]) == "--encoding") {
            test_dispatch_encoding(argv[2]);
            std::cout << "Alchemy objc dispatcher encoding matches dispatch.S\n";
            return 0;
        }
        const bool bench_only = argc > 1 && std::string_view(argv[1]) == "--bench-only";
        if (!bench_only) for (const bool cached : {true, false}) {
            test_dispatch_and_flush(cached);
            test_send(cached);
            test_super_resolution(cached);
            test_forwarding(cached);
        }
        if (!bench_only) test_runtime_api();
        if (!bench_only) test_zone_copy_and_weak_cleanup();
        if (!bench_only) test_weak_load_during_association_cleanup();
        if (!bench_only) test_ownership_dispatch();
        if (!bench_only) test_protocol_selector_binding();
        if (!bench_only) test_concurrent_flush();
        if (!bench_only) test_host_state_probes();
        if (!bench_only) test_destructed_memory_kept();
        if (!bench_only) test_hook_chains();
        if (!bench_only) test_retain_during_dealloc();
        if (!bench_only) test_runtime_class_ivar_sliding();
        for (const bool cached : {true, false}) benchmark(cached);
        std::cout << "Alchemy GUI objc runtime tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
