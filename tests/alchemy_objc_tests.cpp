#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/objc_runtime.hpp"
#include "transmute/jit.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <exception>
#include <iostream>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using Address = std::uint64_t;
void require(bool condition, std::string_view message) { if (!condition) throw std::runtime_error(std::string(message)); }
struct Option {
    std::string_view key;
    std::optional<std::string> saved = alchemy::host::process::environment(key);
    void set(std::string_view value) const {
        require(static_cast<bool>(alchemy::host::process::set_environment(key, value)), "cannot set Objective-C option");
    }
    ~Option() { static_cast<void>(alchemy::host::process::set_environment(key, saved)); }
};
struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process;
    alchemy::ObjcRuntime runtime;
    static alchemy::ProcessContext& configure_isa(alchemy::ProcessContext& context, bool disabled) {
        context.environment.emplace_back(disabled ? "OBJC_DISABLE_NONPOINTER_ISA=YES" : "OBJC_DISABLE_NONPOINTER_ISA=NO");
        return context;
    }
    explicit Fixture(std::string* diagnostics = nullptr,
                     alchemy::ObjcRuntime::IsaMode mode = alchemy::ObjcRuntime::IsaMode::raw, bool disable_isa = false)
        : process(engine, [diagnostics](unsigned descriptor, auto bytes) -> alchemy::OutputResult {
            if (diagnostics && descriptor == 2) diagnostics->append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            return {bytes.size(), 0};
        }), runtime(configure_isa(process, disable_isa), mode) {}
    Address call(std::string_view name, std::initializer_list<Address> args) {
        const auto symbol = process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing Objective-C export");
        return engine.invoke_callback(symbol->address, std::span(args.begin(), args.size()));
    }
    Address string(std::string_view value) { const auto result = process.allocate_guest(value.size() + 1);
        engine.write_bytes(result, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()}); return result; }
};
void test_dispatch(bool jit) {
    Fixture f; f.engine.set_jit_enabled(jit); f.engine.set_jit_profiling(jit);
    const auto base = f.runtime.register_native_class("TestBase", f.runtime.find_class("NSObject"));
    const auto derived = f.runtime.register_native_class("TestDerived", base);
    static_cast<void>(f.runtime.add_native_method(base, "answer:", [](auto& s, auto&) { s.x[0] = s.x[2] + 7; }));
    static_cast<void>(f.runtime.add_native_method(derived, "answer:", [](auto& s, auto&) { s.x[0] = s.x[2] + 20; }));
    const auto object = f.runtime.allocate(derived), sel = f.runtime.selector("answer:");
    require(f.call("_objc_msgSend", {object, sel, 7}) == 27, "overridden dispatch failed");
    const auto super = f.process.allocate_guest(16);
    f.engine.write64(super, object); f.engine.write64(super + 8, derived);
    require(f.call("_objc_msgSendSuper2", {super, sel, 7}) == 14, "super dispatch failed");
    require(f.call("_objc_msgSend", {0, sel, 7}) == 0, "nil integer dispatch failed");
    const auto noarg = f.process.resolve(alchemy::objc_library, "_objc_msgSend_noarg");
    require(noarg && noarg->kind == alchemy::ExportKind::function &&
            noarg->address == f.process.resolve(alchemy::objc_library, "_objc_msgSend")->address,
            "arm64 noarg should share the full messenger return ABI");
    const auto self = f.runtime.selector("self");
    require(f.call("_objc_msgSend_noarg", {object, self}) == object &&
            f.call("_objc_msgSend_noarg", {derived, self}) == derived &&
            !f.call("_objc_msgSend_noarg", {0, self}), "noarg instance, class or nil dispatch");
    const auto vector_sel = f.runtime.selector("preserve:");
    const auto output = f.process.allocate_guest(32);
    const auto sp = (f.engine.state().sp - 256) & ~15ULL;
    f.engine.write64(sp, 89);
    f.engine.set_initial_register(8, output);
    for (unsigned i = 0; i < 8; ++i) f.engine.set_initial_vector(i, {0x100 + i, 0x200 + i});
    static_cast<void>(f.runtime.add_native_method(derived, "preserve:", [output](auto& s, auto& m) {
        require(s.x[2] == 27 && s.x[7] == 42 && s.x[8] == output, "dispatch corrupted integer/indirect registers");
        for (unsigned i = 0; i < 8; ++i) require(s.v[i][0] == 0x100 + i && s.v[i][1] == 0x200 + i, "dispatch corrupted SIMD registers");
        require(m.read64(s.sp) == 89, "dispatch moved stack arguments");
        m.write64(s.x[8], 1234); s.x[0] = 42;
    }));
    require(f.call("_objc_msgSend", {object, vector_sel, 27, 0, 0, 0, 0, 42}) == 42 && f.engine.read64(output) == 1234,
        "dispatch did not preserve return ABI");
    f.call("_objc_release", {object});
    if (jit) require(f.engine.jit_stats().native_guest_instructions != 0, "Objective-C dispatcher did not execute translated code");
}
void test_dispatch_isa() {
    Fixture f;
    const auto send = f.process.resolve(alchemy::objc_library, "_objc_msgSend");
    const auto lookup = f.process.resolve(alchemy::objc_library, "___alchemy_objc_lookup");
    require(send && lookup, "missing dispatcher or lookup helper");
    const auto object = f.process.allocate_guest(8), sel = f.runtime.selector("isaProbe");
    // Two cache fixtures share the class bits. The high raw pointer even
    // contains the magic, but its low bit is clear.
    constexpr Address magic = 26ULL << 36, low = 0xf00000008ULL, high = low | magic;
    for (const auto cls : {low, high}) {
        f.engine.map_memory(cls - 8, 4096);
        const auto buckets = cls + 64, slot = buckets + 16 * (((sel >> 3) ^ (sel >> 13)) & 7);
        f.engine.write64(cls + 16, (7ULL << 48) | buckets);
        f.engine.write64(cls + 24, cls);
        f.engine.write64(slot, sel);
        f.engine.write64(slot + 8, cls + 256);
    }
    // Stop at the branch target. Running the lookup helper could conceal a
    // broken fast path by resolving the same method again on the host.
    const auto target = [&](Address isa) {
        f.engine.write64(object, isa);
        auto state = f.engine.state();
        state.pc = send->address;
        state.x[0] = object;
        state.x[1] = sel;
        for (unsigned step = 0; step < 64; ++step) {
            if (state.pc == low + 256 || state.pc == high + 256 || state.pc == lookup->address) return state.pc;
            require(!f.engine.step_external(state, f.engine.read32(state.pc)), "dispatcher exited before lookup");
        }
        throw std::runtime_error("dispatcher did not reach a cache hit or lookup");
    };
    constexpr Address packed = low | magic | 7 | (1ULL << 42) | (1ULL << 63);
    require(target(high) == high + 256 && target(packed) == low + 256, "raw and packed isa cache hits");
    for (unsigned bit = 36; bit <= 41; ++bit)
        require(target(packed ^ (1ULL << bit)) == lookup->address, "bad isa magic reached the cache");
    require(target(0) == lookup->address && target(magic | 1) == lookup->address, "null isa reached the cache");
    f.engine.write64(low + 24, high);
    require(target(packed) == lookup->address, "packed isa bypassed the cache check word");
}
void test_native_registration() {
    Fixture f;
    const auto cls = f.runtime.register_native_class("Registration", f.runtime.find_class("NSObject"));
    // Cross the initial native-handler table's growth boundary. Methods with
    // common signatures still have independently replaceable implementations.
    for (unsigned i = 0; i < 140; ++i) {
        static_cast<void>(f.runtime.add_native_method(cls, "registeredMethod" + std::to_string(i),
            [i](auto& s, auto&) { s.x[0] = i + 1; }, false, "Q16@0:8"));
    }
    constexpr std::string_view sliced = "registeredMethod0.trailing";
    const auto first = f.runtime.selector(sliced.substr(0, sliced.find('.')));
    const auto last = f.runtime.selector("registeredMethod139");
    const auto a = f.call("_class_getInstanceMethod", {cls, first});
    const auto b = f.call("_class_getInstanceMethod", {cls, last});
    require(a && b && a != b && f.call("_method_getName", {a}) == first &&
            f.call("_method_getName", {b}) == last, "native Method identity lost across growth");
    const auto types = f.call("_method_getTypeEncoding", {a});
    require(types && f.call("_method_getTypeEncoding", {b}) == types, "method encodings were not interned");
    const auto bytes = f.engine.read_string(types, 1, 16);
    require(std::string(bytes.begin(), bytes.end()) == "Q16@0:8", "incorrect native Method encoding");
    const auto object = f.runtime.allocate(cls);
    require(f.call("_objc_msgSend", {object, first}) == 1 && f.call("_objc_msgSend", {object, last}) == 140,
            "native registration lost a handler");
    f.call("_method_exchangeImplementations", {a, b});
    require(f.call("_objc_msgSend", {object, first}) == 140 && f.call("_objc_msgSend", {object, last}) == 1,
            "interned types changed Method exchange");
    f.call("_objc_release", {object});
}
void test_debugger_data() {
    Fixture f;
    const auto read = [&](const char* name) {
        const auto symbol = f.process.resolve(alchemy::objc_library, name);
        require(symbol && symbol->address && symbol->address % alignof(Address) == 0 &&
                symbol->kind == alchemy::ExportKind::data, "missing or misaligned Objective-C debugger data");
        return f.engine.read64(symbol->address);
    };
    require(read("_gdb_objc_realized_classes") && !read("_objc_debug_headerInfoRWs"),
            "individually mapped classes should have a class map and no shared-cache header table");
    const auto mask = read("_objc_debug_isa_class_mask");
    require(mask == UINT64_MAX && !read("_objc_debug_isa_magic_mask") && !read("_objc_debug_isa_magic_value"),
            "isa debugger exported non-pointer bits");
    for (const auto* name : {"_objc_debug_indexed_isa_magic_mask", "_objc_debug_indexed_isa_magic_value",
                            "_objc_debug_indexed_isa_index_mask", "_objc_debug_indexed_isa_index_shift",
                            "_objc_indexed_classes_count", "_objc_indexed_classes"})
        require(!read(name), "raw isa exposed nonempty indexed data");
    for (const auto* name : {"_objc_absolute_packed_isa_class_mask", "_objc_absolute_indexed_isa_magic_mask",
                            "_objc_absolute_indexed_isa_magic_value", "_objc_absolute_indexed_isa_index_mask",
                            "_objc_absolute_indexed_isa_index_shift"})
        require(!f.process.resolve(alchemy::objc_library, name), "raw isa advertised a packed or indexed format");
    const auto cls = f.runtime.find_class("NSObject"), object = f.runtime.allocate(cls);
    const auto before = f.engine.read64(object);
    f.call("_objc_retain", {object});
    require((before & mask) == cls && f.engine.read64(object) == before &&
            f.call("__objc_rootRetainCount", {object}) == 2, "retain modified the raw class pointer");
    f.call("_objc_release", {object});
    require(f.engine.read64(object) == before, "release modified the raw class pointer");
    f.call("_objc_release", {object});
}
void test_arm64_instance_layout(alchemy::ObjcRuntime::IsaMode mode, bool disabled = false) {
    Fixture f(nullptr, mode, disabled);
    const auto symbol = f.process.resolve(alchemy::objc_library, "_objc_absolute_packed_isa_class_mask");
    constexpr Address mask = 0x0000000ffffffff8ULL, magic = 0x000001a000000001ULL, one = 1ULL << 45;
    require(symbol && symbol->address == mask, "packed isa mask is not absolute");
    const auto debug = [&](const char* name) {
        const auto data = f.process.resolve(alchemy::objc_library, name);
        require(data && data->kind == alchemy::ExportKind::data, "missing isa debugger data");
        return f.engine.read64(data->address);
    };
    require(debug("_objc_debug_isa_class_mask") == mask && debug("_objc_debug_isa_magic_value") == magic &&
            debug("_objc_debug_isa_magic_mask") == 0x000003f000000001ULL, "arm64 debugger masks");
    const auto root = f.runtime.find_class("NSObject");
    const auto object = f.runtime.allocate(root);
    const auto initial = f.engine.read64(object);
    if (disabled || mode != alchemy::ObjcRuntime::IsaMode::packed) {
        f.call("_objc_retain", {object});
        require(initial == root && f.engine.read64(object) == root, "raw executable acquired packed objects");
        f.call("_objc_release", {object});
        f.call("_objc_release", {object});
        return;
    }
    require(initial == (root | magic | one) && f.call("_object_getClass", {object}) == root &&
            !(f.engine.read64(root) & 1), "ordinary instance or class isa");
    const auto retain = f.runtime.selector("retain"), release = f.runtime.selector("release");
    f.call("_objc_msgSend", {object, retain});
    f.call("_objc_retain", {object});
    require(f.engine.read64(object) == initial + 2 * one && f.call("__objc_rootRetainCount", {object}) == 3,
            "message and ARC paths did not share the packed count");
    f.call("_objc_msgSend", {object, release});
    f.call("_objc_release", {object});
    const auto weak = f.process.allocate_guest(8);
    require(f.call("_objc_initWeak", {weak, object}) == object && f.engine.read64(object) == (initial | (1ULL << 42)),
            "packed weak reference lost the class or the count");
    const auto copy = f.call("_object_copy", {object, 0});
    require(copy && f.engine.read64(copy) == initial, "copied the source weak state");
    f.call("_objc_release", {copy});
    f.call("_objc_release", {object});
    require(!f.engine.read64(weak), "packed deallocation left a weak reference");

    const auto raw = f.runtime.register_native_class("OS_object", root);
    const auto sub = f.runtime.register_native_class("PackedChild", root);
    const auto buf = f.process.allocate_guest(64);
    require(!f.call("_object_setClass", {buf, root}) && f.engine.read64(buf) == initial,
            "could not initialize a borrowed instance");
    f.call("__objc_rootRetain", {buf});
    require(f.call("_object_setClass", {buf, sub}) == root && f.engine.read64(buf) == (sub | magic | (2 * one)),
            "packed class change lost a retain");
    require(f.call("_object_setClass", {buf, raw}) == sub && f.engine.read64(buf) == raw &&
            f.call("__objc_rootRetainCount", {buf}) == 2, "raw conversion lost a retain");
    require(f.call("_object_setClass", {buf, root}) == raw && f.engine.read64(buf) == root,
            "nonzero raw storage was repacked");
    f.call("__objc_rootRelease", {buf});
    f.engine.write64(buf, 0);
    require(!f.call("_object_setClass", {buf, root}) && f.engine.read64(buf) == initial, "zeroed isa was not restored");
    f.call("_object_dispose", {buf});
    f.engine.write64(buf, 42);
    require(f.call("_class_setSuperclass", {sub, raw}) == root, "reparenting a packed class");
    const auto child = f.runtime.allocate(sub);
    require(f.engine.read64(child) == sub, "OS_object subclass used a packed isa after reparenting");
    f.call("_objc_release", {child});
}
void test_tagged_pointers() {
    Fixture f;
    const auto symbol = [&f](const char* name) {
        const auto data = f.process.resolve(alchemy::objc_library, name);
        require(data && data->kind == alchemy::ExportKind::data, "missing tagged-pointer data");
        return data->address;
    };
    const auto mask = f.engine.read64(symbol("_objc_debug_taggedpointer_mask"));
    require(mask == (1ULL << 63), "invalid split tag marker");
    const auto key = f.engine.read64(symbol("_objc_debug_taggedpointer_obfuscator"));
    require(!(key & 0xc000000000000007ULL), "tag obfuscator changes marker or slot bits");
    const auto permutation = f.engine.read64(symbol("_objc_debug_tag60_permutations"));
    const auto classes = symbol("_objc_debug_taggedpointer_classes");
    const auto extended = symbol("_objc_debug_taggedpointer_ext_classes");
    const auto base = f.runtime.register_native_class("TagBase", f.runtime.find_class("NSObject"));
    const auto derived = f.runtime.register_native_class("TagDerived", base);
    static_cast<void>(f.runtime.add_native_method(base, "echoTag", [](auto&, auto&) {}));
    static_cast<void>(f.runtime.add_native_method(base, "self", [](auto& s, auto&) { s.x[0] = 0; }));
    const auto echo = f.runtime.selector("echoTag"), weak = f.process.allocate_guest(8);
    const auto superclass = f.process.allocate_guest(16);
    f.engine.write64(superclass + 8, derived);
    const auto pool = f.call("_objc_autoreleasePoolPush", {});
    for (Address tag : {0, 1, 6, 8, 135, 136, 263}) {
        const auto cls = tag < 7 ? base : derived;
        f.call("__objc_registerTaggedPointerClass", {tag, cls});
        require(f.call("__objc_getClassForTag", {tag}) == cls, "logical tag class lookup");
        const Address payload = 0x7abcd0123456ULL << 3;
        const Address encoded = tag < 7 ? mask | (payload ^ key) | ((permutation >> (8 * tag)) & 255) :
            (mask | ((tag - 8) << 55) | payload | 7) ^ (tag < 136 ? key : 0);
        const auto slot = tag < 7 ? classes + 8 * (encoded & 7) : extended + 8 * ((encoded >> 55) & 255);
        require(f.engine.read64(slot) == cls && f.call("_object_getClass", {encoded}) == cls, "encoded tag class lookup");
        require(!f.call("_object_isClass", {encoded}) && f.call("_objc_msgSend", {encoded, echo}) == encoded, "tagged message");
        require(!f.call("_objc_msgSend", {encoded, f.runtime.selector("self")}) &&
                f.call("_objc_opt_self", {encoded}) == encoded, "optimized tagged self sent a message");
        if (cls == derived) {
            f.engine.write64(superclass, encoded);
            require(f.call("_objc_msgSendSuper2", {superclass, echo}) == encoded, "tagged super dispatch");
        }
        require(f.call("_objc_storeWeak", {weak, encoded}) == encoded &&
            f.call("_objc_loadWeakRetained", {weak}) == encoded, "tagged weak reference");
        require(f.call("_objc_retainAutorelease", {encoded}) == encoded, "tagged ownership");
        f.call("_objc_release", {encoded});
        require(f.call("__objc_rootRetainCount", {encoded}) == UINT64_MAX, "tagged retain count");
        f.call("__objc_registerTaggedPointerClass", {tag, 0});
        require(!f.engine.read64(slot) && !f.call("__objc_getClassForTag", {tag}), "tag registration removal");
    }
    f.call("_objc_destroyWeak", {weak});
    f.call("_objc_autoreleasePoolPop", {pool});
    require(f.process.objects().live_count() == 0, "tagged pointers created heap records");

    // A duplicated Class shares its metaclass. Disposing either class
    // must not retire the tag while the other one still owns it.
    const auto owner = f.call("_objc_allocateClassPair", {base, f.string("TagOwner"), 0});
    f.call("_objc_registerClassPair", {owner});
    const auto meta = f.engine.read64(owner);
    const auto copy = f.call("_objc_duplicateClass", {owner, f.string("TagCopy"), 0});
    require(copy && f.engine.read64(copy) == meta, "tag metaclass fixture");
    const auto slot = classes + 8 * ((permutation >> 8) & 255);
    f.call("__objc_registerTaggedPointerClass", {1, meta});
    f.call("__objc_registerTaggedPointerClass", {1, meta});
    f.call("_objc_disposeClassPair", {owner});
    require(f.engine.read64(slot) == meta && f.call("__objc_getClassForTag", {1}) == meta,
            "shared tag disappeared with the original class");
    f.call("_objc_disposeClassPair", {copy});
    require(!f.engine.read64(slot) && !f.call("__objc_getClassForTag", {1}), "retired metaclass remained tagged");
    bool rejected = false;
    try { f.call("__objc_registerTaggedPointerClass", {1, meta}); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected && !f.engine.read64(slot), "accepted a retired metaclass as a tag");
}
void test_exchange_cache() {
    Fixture f;
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); }));
    const auto count = f.process.allocate_guest(4);
    const auto cached = [&](Address cls, Address selector) -> Address {
        const auto entries = f.call("_class_copyImpCache", {cls, count});
        Address imp{};
        for (auto i = 0u; i < f.engine.read32(count); ++i) {
            const auto entry = entries + 16 * i;
            if (f.engine.read64(entry) == selector) imp = f.engine.read64(entry + 8);
        }
        if (entries) f.process.release_guest(entries);
        return imp;
    };
    const auto base = f.runtime.register_native_class("ExchangeBase", f.runtime.find_class("NSObject"));
    const auto child = f.runtime.register_native_class("ExchangeChild", base);
    const auto independent = f.runtime.register_native_class("ExchangeOverride", base);
    const auto first = f.runtime.selector("first"), second = f.runtime.selector("second");
    const auto one = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 1; });
    const auto two = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 2; });
    const auto types = f.string("Q@:");
    require(f.call("_class_addMethod", {base, first, one, types}) &&
        f.call("_class_addMethod", {base, second, two, types}) &&
        f.call("_class_addMethod", {independent, first, one, types}), "cache fixture methods");
    const auto a = f.runtime.allocate(base), b = f.runtime.allocate(child), c = f.runtime.allocate(independent);
    for (const auto obj : {a, b, c}) require(f.call("_objc_msgSend", {obj, first}) == 1, "cache fixture dispatch");
    const auto expected = f.engine.read64(base + 16) ? one : 0;
    require(cached(base, first) == expected && cached(child, first) == expected && cached(independent, first) == expected,
        "cache copy omitted inherited or overridden methods");
    const auto first_method = f.call("_class_getInstanceMethod", {base, first});
    const auto second_method = f.call("_class_getInstanceMethod", {base, second});
    // The guest-facing cache word can be cleared independently. The runtime
    // still owns this table and must invalidate the inherited old IMP.
    f.engine.write64(child + 16, 0);
    f.call("_method_exchangeImplementations", {first_method, second_method});
    require(!cached(base, first) && !cached(child, first) && cached(independent, first) == expected,
        "exchange must keep an unrelated override even if it originally shared the same IMP");
    require(f.call("_objc_msgSend", {b, first}) == 2 && f.call("_objc_msgSend", {a, second}) == 1 &&
        f.call("_objc_msgSend", {c, first}) == 1, "cache refill after exchanging implementations");
    if (expected) {
        const auto packed = f.engine.read64(independent + 16);
        const auto buckets = packed & ((1ULL << 48) - 1);
        for (Address i = 0; i <= (packed >> 48); ++i) f.engine.write64(buckets + i * 16, first);
        require(f.runtime.send(c, second).x0 == 1 && !f.engine.read64(independent + 16),
            "a full guest table must fall back to method lookup and stop publishing the corrupt cache");
    }
    for (const auto obj : {a, b, c}) f.call("_objc_release", {obj});
}
void test_weak_destination_reuse() {
    Fixture f;
    const auto cls = f.runtime.find_class("NSObject");
    const auto old = f.runtime.allocate(cls), current = f.runtime.allocate(cls);
    const auto slot = f.process.allocate_guest(32), copied = slot + 8, moved = slot + 16, source = slot + 24;
    for (const auto dest : {slot, copied, moved}) {
        f.call("_objc_initWeak", {dest, old});
        // Reused storage has an arbitrary bit pattern until initialized.
        f.engine.write64(dest, 0x100);
    }
    f.call("_objc_initWeakOrNil", {slot, current});
    f.call("_objc_copyWeak", {copied, slot});
    f.call("_objc_initWeak", {source, current});
    f.call("_objc_moveWeak", {moved, source});
    // A failed destination write must leave both registrations intact.
    constexpr Address protected_slot = 0x300000000ULL;
    f.engine.map_memory(protected_slot, 8);
    f.call("_objc_initWeak", {protected_slot, old});
    f.engine.set_memory_access(protected_slot, true, false, false);
    bool failed{};
    try { f.call("_objc_moveWeak", {protected_slot, moved}); }
    catch (const std::runtime_error&) { failed = true; }
    f.engine.set_memory_access(protected_slot, true, true, false);
    require(failed && f.engine.read64(protected_slot) == old && f.engine.read64(moved) == current,
            "weak move modified storage on a destination write fault");
    f.call("_objc_release", {old});
    require(!f.engine.read64(protected_slot) && f.engine.read64(slot) == current && f.engine.read64(copied) == current &&
            f.engine.read64(moved) == current && !f.engine.read64(source),
            "retiring a former weak target disturbed reused destinations");
    f.call("_objc_release", {current});
    require(!f.engine.read64(slot) && !f.engine.read64(copied) && !f.engine.read64(moved),
            "weak initialization, copy or move lost a reused destination");
    f.engine.unmap_memory(protected_slot);
}
void test_weak_store_callbacks(bool rename) {
    Fixture f;
    const auto base = f.runtime.register_native_class("WeakBase", f.runtime.find_class("NSObject"));
    const auto child = f.runtime.register_native_class("WeakChild", base);
    bool allow = true;
    unsigned checks{}, notifications{};
    static_cast<void>(f.runtime.add_native_method(base, "allowsWeakReference", [&](auto& s, auto&) {
        ++checks;
        s.x[0] = allow;
    }, false, "B@:"));
    const auto object = f.runtime.allocate(child), slot = f.process.allocate_guest(8);
    const auto notify = f.runtime.selector("_setWeaklyReferenced"), types = f.string("v@:");
    const auto imp = f.engine.register_guest_call([&](auto& s, auto& m) {
        require(s.x[0] == object && s.x[1] == notify && m.read64(slot) == object, "weak callback before publication");
        const auto loaded = f.call("_objc_loadWeakRetained", {slot});
        require(loaded == object, "weak callback could not load its slot");
        f.call("_objc_release", {loaded});
        ++notifications;
    });
    Address descriptor{};
    if (rename) {
        const auto pending = f.runtime.selector("pendingWeakNotification");
        require(f.call("_class_addMethod", {base, pending, imp, types}), "add writable weak callback method");
        descriptor = f.call("_class_getInstanceMethod", {base, pending});
        require(descriptor, "missing weak callback descriptor");
    }
    require(f.call("_objc_initWeak", {slot, object}) == object && f.call("_objc_storeWeak", {slot, object}) == object &&
            checks == 2 && !notifications, "unchanged weak store skipped eligibility check");
    // Both an API addition and an in-place selector edit on the superclass
    // must be visible after the subclass missed the notification method.
    if (rename) f.engine.write64(descriptor, notify);
    else require(f.call("_class_addMethod", {base, notify, imp, types}), "install weak callback after initial misses");
    require(f.call("_objc_storeWeak", {slot, object}) == object && f.call("_objc_storeWeakOrNil", {slot, object}) == object &&
            checks == 4 && notifications == 2, "unchanged weak stores missed an inherited callback");
    allow = false;
    require(!f.call("_objc_storeWeakOrNil", {slot, object}) && !f.engine.read64(slot) &&
            checks == 5 && notifications == 2, "rejected weak store retained or notified its prior target");
    allow = true;
    require(f.call("_objc_storeWeak", {slot, object}) == object && checks == 6 && notifications == 3,
            "weak store after rejection failed");
    f.call("_objc_release", {object});
    require(!f.engine.read64(slot), "weak callback leaked the target or lost the registration");
}
void test_weak_method_cache(bool enabled) {
    const Option cache{"ALCHEMY_OBJC_CACHE"};
    cache.set(enabled ? "1" : "0");
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("WeakMethodBase", root);
    const auto child = f.runtime.register_native_class("WeakMethodChild", base);
    const auto object = f.runtime.allocate(child), slot = f.process.allocate_guest(8);
    const auto allows = f.runtime.selector("allowsWeakReference"), dying = f.runtime.selector("_isDeallocating");
    const auto retain = f.runtime.selector("retainWeakReference"), attempt = f.runtime.selector("_tryRetain");
    const auto other = f.runtime.selector("rejectWeak"), types = f.string("B@:");
    Address active{};
    unsigned calls{};
    const auto reject = f.engine.register_guest_call([&](auto& s, auto&) {
        require(s.x[0] == object && s.x[1] == active, "weak override received the wrong receiver or selector");
        ++calls;
        s.x[0] = active == dying;
    });
    require(f.call("_class_addMethod", {base, other, reject, types}), "add weak exchange method");
    const auto alternate = f.call("_class_getInstanceMethod", {base, other});
    const auto check = [&](bool rejected) {
        calls = 0;
        const auto stored = f.call("_objc_storeWeakOrNil", {slot, object});
        require(stored == (rejected && (active == allows || active == dying) ? 0 : object) &&
                f.engine.read64(slot) == stored, "wrong weak store after method change");
        const auto loaded = f.call("_objc_loadWeakRetained", {slot});
        require(loaded == (rejected ? 0 : object) && calls == static_cast<unsigned>(rejected),
                "wrong weak hook or load result");
        if (loaded) f.call("_objc_release", {loaded});
        require(f.process.objects().require(object)->references == 1, "weak lookup leaked its pin");
    };
    const auto warm = [&] { check(false); check(false); };
    for (const auto sel : {allows, dying, retain, attempt}) {
        active = sel;
        const auto original = f.call("_method_getImplementation", {f.call("_class_getInstanceMethod", {root, sel})});
        warm();
        require(f.call("_class_addMethod", {base, sel, reject, types}), "override inherited weak hook");
        check(true);
        const auto method = f.call("_class_getInstanceMethod", {base, sel});
        require(f.call("_method_setImplementation", {method, original}) == reject, "restore NSObject weak hook");
        warm();
        f.call("_method_exchangeImplementations", {method, alternate});
        check(true);
        f.call("_method_exchangeImplementations", {method, alternate});
        warm();
        // Raw writes preserve existing cached dispatch, until the guest
        // clears its own class cache header or the runtime flushes it.
        const bool published = f.engine.read64(child + 16) != 0;
        require(!published || enabled, "disabled weak cache populated a method table");
        require(f.call("__method_setImplementationRawUnsafe", {method, reject}) == original, "raw weak replacement");
        check(!published);
        if (published) f.engine.write64(child + 16, 0);
        check(true);
        f.call("__objc_flush_caches", {0});
        check(true);
        f.call("_method_setImplementation", {method, original});
    }
    f.call("_objc_release", {object});
    require(!f.engine.read64(slot), "weak hook changes lost the final registration");
}
void test_weak_referrers() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.runtime.register_native_class("WeakListOwner", root);
    const auto other = f.runtime.allocate(root), storage = f.process.allocate_guest(13 * sizeof(Address));
    f.engine.fill_bytes(storage, 0, 13 * sizeof(Address));
    const auto slot = [storage](unsigned i) { return storage + i * sizeof(Address); };
    unsigned notifications{};
    static_cast<void>(f.runtime.add_native_method(cls, "allowsWeakReference", [](auto& s, auto&) {
        s.x[0] = 1;
    }, false, "B@:"));
    static_cast<void>(f.runtime.add_native_method(cls, "_setWeaklyReferenced", [&](auto& s, auto& memory) {
        if (++notifications == 3) {
            require(memory.read64(slot(2)) == s.x[0], "weak notification ran before publication");
            // Grow this object's list and reassign an earlier slot before
            // returning to the outer store. The next store repeats slot 3.
            f.call("_objc_initWeak", {slot(3), s.x[0]});
            f.call("_objc_storeWeak", {slot(1), other});
        }
    }, false, "v@:"));
    const auto object = f.runtime.allocate(cls);
    for (unsigned i = 0; i < 12; ++i) f.call("_objc_storeWeak", {slot(i), object});
    f.call("_objc_storeWeak", {slot(0), object});
    f.call("_objc_destroyWeak", {slot(0)});
    f.call("_objc_storeWeak", {slot(6), 0});
    f.call("_objc_moveWeak", {slot(2), slot(11)});
    f.call("_objc_copyWeak", {slot(12), slot(9)});
    const auto pin = f.call("_objc_loadWeakRetained", {slot(12)});
    require(notifications == 15 && pin == object && f.process.objects().require(object)->references == 2,
            "weak registration growth changed callback or pin counts");
    f.call("_objc_release", {object});
    require(f.engine.read64(slot(2)) == pin && !f.engine.read64(slot(6)) && !f.engine.read64(slot(11)),
            "weak move, removal or pin lost across registration growth");
    f.call("_objc_release", {pin});
    require(f.engine.read64(slot(0)) == object && f.engine.read64(slot(1)) == other,
            "weak teardown cleared a destroyed or reassigned slot");
    for (unsigned i = 2; i < 13; ++i)
        require(!f.engine.read64(slot(i)), "weak teardown missed a registration");
    f.call("_objc_release", {other});
    require(!f.engine.read64(slot(1)), "reentrant weak store lost its new registration");

    // Alternate spilled and inline lists. Each round first gives every
    // slot an independent owner, then retires all of those owners while
    // their former slots still reference one shared object.
    std::array<Address, 13> owners{};
    for (const unsigned width : {13U, 2U, 13U, 1U}) {
        const auto shared = f.runtime.allocate(cls);
        const auto before = notifications;
        for (unsigned i = 0; i < width; ++i) {
            owners[i] = f.runtime.allocate(root);
            f.call("_objc_initWeak", {slot(i), owners[i]});
        }
        for (unsigned i = 0; i < width; ++i) {
            f.call("_objc_storeWeak", {slot(i), shared});
            f.call("_objc_release", {owners[i]});
            require(f.engine.read64(slot(i)) == shared, "retired weak owner cleared a rebound slot");
        }
        require(notifications == before + width, "reused weak registration skipped its notification");
        f.call("_objc_destroyWeak", {slot(0)});
        f.call("_objc_release", {shared});
        require(f.engine.read64(slot(0)) == shared, "destroyed weak slot retained a registration");
        for (unsigned i = 1; i < width; ++i)
            require(!f.engine.read64(slot(i)), "reused weak registration missed zeroing");
    }

    // A failed initialization must not leave either side table referring
    // to the slot. A plain write of the same address stays unregistered.
    constexpr Address protected_slot = 0x300000000ULL;
    f.engine.map_memory(protected_slot, 8);
    f.engine.set_memory_access(protected_slot, true, false, false);
    const auto value = f.runtime.allocate(root);
    bool failed{};
    try { f.call("_objc_initWeak", {protected_slot, value}); }
    catch (const std::runtime_error&) { failed = true; }
    f.engine.set_memory_access(protected_slot, true, true, false);
    f.engine.write64(protected_slot, value);
    f.call("_objc_release", {value});
    require(failed && f.engine.read64(protected_slot) == value, "failed weak init left a live registration");
    f.engine.unmap_memory(protected_slot);
}
void test_ownership_and_pools() {
    Fixture f; unsigned destroyed{};
    const auto cls = f.runtime.register_native_class("Ownership", f.runtime.find_class("NSObject"));
    static_cast<void>(f.runtime.add_native_method(cls, "dealloc", [&destroyed](auto&, auto&) { ++destroyed; }));
    const auto first = f.runtime.allocate(cls), second = f.runtime.allocate(cls);
    const auto slot = f.process.allocate_guest(8);
    f.call("_objc_storeStrong", {slot, first}); f.call("_objc_release", {first});
    f.call("_objc_storeStrong", {slot, second}); require(destroyed == 1, "strong replacement did not release old object");
    f.call("_objc_release", {second}); f.call("_objc_storeStrong", {slot, 0}); require(destroyed == 2, "strong clear leaked object");
    const auto outer = f.call("_objc_autoreleasePoolPush", {});
    f.call("_objc_autorelease", {f.runtime.allocate(cls)});
    const auto inner = f.call("_objc_autoreleasePoolPush", {});
    f.call("_objc_autorelease", {f.runtime.allocate(cls)});
    f.call("_objc_autoreleasePoolPop", {inner}); require(destroyed == 3, "nested pool did not drain independently");
    f.call("_objc_autoreleasePoolPop", {outer}); require(destroyed == 4, "outer pool did not drain");
    // objc4's SPI names of the pool calls, and _objc_empty_vtable (an absolute symbol of value 0).
    const auto push = f.process.resolve(alchemy::objc_library, "__objc_autoreleasePoolPush"),
               pop = f.process.resolve(alchemy::objc_library, "__objc_autoreleasePoolPop"),
               vtable = f.process.resolve(alchemy::objc_library, "__objc_empty_vtable");
    require(push && push->address == f.process.resolve(alchemy::objc_library, "_objc_autoreleasePoolPush")->address &&
            pop && pop->address == f.process.resolve(alchemy::objc_library, "_objc_autoreleasePoolPop")->address &&
            vtable && vtable->address == 0, "_objc_autoreleasePoolPush/Pop and _objc_empty_vtable");
    bool rejected{}; try { f.call("_objc_autoreleasePoolPop", {outer}); } catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "stale autorelease pool token accepted");
    f.call("_objc_autorelease", {f.runtime.allocate(cls)});
    f.runtime.cleanup_thread(*f.process.thread(f.engine)); require(destroyed == 5, "thread cleanup leaked unpooled object");
    require(f.process.objects().live_count() == 0, "owned objects survived cleanup");
    const auto property_class = f.runtime.register_native_class("PropertyOwner", f.runtime.find_class("NSObject"), 24);
    const auto owner = f.runtime.allocate(property_class), value = f.runtime.allocate(cls);
    f.call("_objc_setProperty_atomic", {owner, 0, value, 8}); f.call("_objc_release", {value});
    require(f.call("_objc_getProperty", {owner, 0, 8, 0}) == value, "property helper argument convention failed");
    f.call("_objc_setProperty_nonatomic", {owner, 0, 0, 8}); require(destroyed == 6, "property replacement leaked retained object");
    f.call("_objc_setProperty_atomic", {owner, 0, cls, 8});
    require(f.call("_objc_getProperty", {owner, 0, 8, 1}) == cls, "atomic getter rejected immortal class property");
    f.call("_objc_setProperty_nonatomic", {owner, 0, 0, 8});
    f.call("_objc_release", {owner});
    unsigned reentrant_destroyed{};
    const auto cleanup_class = f.runtime.register_native_class("CleanupReentrant", f.runtime.find_class("NSObject"));
    static_cast<void>(f.runtime.add_native_method(cleanup_class, "dealloc", [&](auto&, auto&) {
        ++reentrant_destroyed;
        if (reentrant_destroyed == 1) f.call("_objc_autorelease", {f.runtime.allocate(cleanup_class)});
    }, false, "v@:"));
    f.call("_objc_autorelease", {f.runtime.allocate(cleanup_class)});
    f.runtime.cleanup_thread(*f.process.thread(f.engine));
    require(reentrant_destroyed == 2 && f.process.objects().live_count() == 0, "cleanup leaked destructor-created autoreleased object");
}
void test_registration_pool() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    Address temporary{};
    const auto registration = [&] {
        temporary = f.runtime.allocate(root);
        f.call("_objc_autorelease", {temporary});
    };
    f.runtime.with_registration_pool(registration);
    require(temporary && !f.process.objects().peek(temporary), "provider startup leaked a temporary");
    const auto pool = f.call("_objc_autoreleasePoolPush", {});
    require(pool == 1, "provider registration consumed the guest's first empty pool");
    const auto outer = f.runtime.allocate(root);
    f.call("_objc_autorelease", {outer});
    bool failed{};
    try {
        f.runtime.with_registration_pool([&] {
            registration();
            throw std::logic_error("failed provider");
        });
    } catch (const std::logic_error&) { failed = true; }
    const auto thread = f.process.current_thread();
    require(failed && !f.process.objects().peek(temporary) && f.process.objects().peek(outer) &&
            thread->autorelease_pools.size() == 1 && thread->autorelease_pools.front().token == pool &&
            thread->autorelease_pools.front().objects == std::vector<Address>{outer},
            "failed registration changed the guest's pending releases");
    f.call("_objc_autoreleasePoolPop", {pool});
    require(!f.process.objects().peek(outer), "outer pool lost an autorelease");
}
void test_autorelease_lifetime() {
    Fixture f;
    const auto empty = f.call("_objc_autoreleasePoolPush", {});
    require(empty == 1, "fresh thread did not use an empty pool placeholder");
    f.call("_objc_autoreleasePoolPop", {empty});
    const auto pool = f.call("_objc_autoreleasePoolPush", {});
    require(pool == 1, "empty pop materialized a pool");
    const auto root = f.runtime.find_class("NSObject");
    const auto cls = f.runtime.register_native_class("SelfDuringDealloc", root);
    const auto other = f.runtime.allocate(root);
    unsigned initiated{}, destroyed{};
    static_cast<void>(f.runtime.add_native_method(cls, "_objc_initiateDealloc", [&](auto& s, auto&) {
        ++initiated;
        static_cast<void>(f.runtime.send(s.x[0], "dealloc"));
    }, false, "v@:"));
    static_cast<void>(f.runtime.add_native_method(cls, "dealloc", [&](auto& s, auto&) {
        ++destroyed;
        const auto self = s.x[0];
        require(f.call("__objc_rootIsDeallocating", {self}) && !f.call("__objc_rootRetainCount", {self}),
            "dealloc did not see the final release");
        require(f.call("__objc_rootAutorelease", {self}) == self && f.runtime.send(self, "autorelease").x0 == self,
            "autorelease of a deallocating instance lost self");
        f.call("_objc_autorelease", {other});
        f.call("__objc_rootDealloc", {self});
    }, false, "v@:"));
    f.call("__class_setCustomDeallocInitiation", {cls});
    f.call("_objc_release", {f.runtime.allocate(cls)});
    require(initiated == 1 && destroyed == 1 && f.process.objects().find(other),
        "deallocation did not preserve the unrelated autorelease until pop");
    f.call("_objc_autoreleasePoolPop", {pool});
    require(!f.process.objects().live_count() && destroyed == 1, "pool released a dying object or leaked its peer");

    const auto large = f.call("_objc_autoreleasePoolPush", {});
    require(large != 1, "materialized storage reverted to a placeholder");
    const auto object = f.runtime.allocate(root);
    f.call("_objc_autorelease", {object});
    auto& entries = f.process.current_thread()->autorelease_pools.back().objects;
    for (unsigned i = 0; i < 65536; ++i) entries.push_back(f.process.objects().retain(object));
    f.call("_objc_autoreleasePoolPop", {large});
    require(!f.process.objects().find(object), "finite pool hit the reentrant cleanup limit");
}
void test_in_place_construction() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("PlacementBase", root, 16);
    const auto middle = f.runtime.register_native_class("PlacementMiddle", base, 24);
    const auto leaf = f.runtime.register_native_class("PlacementLeaf", middle, 32);
    const auto weak = f.process.allocate_guest(8);
    enum class Failure { none, nil_result, constructor, destructor, disposal };
    auto failure = Failure::none;
    unsigned initialized{};
    std::string calls;
    static_cast<void>(f.runtime.add_native_method(leaf, "initialize", [&](auto&, auto&) { ++initialized; }, true, "v@:"));
    static_cast<void>(f.runtime.add_native_method(base, ".cxx_construct", [&](auto& s, auto& m) {
        require(f.runtime.object_class(s.x[0]) == leaf, "constructor could not inspect self");
        m.write64(s.x[0] + 8, 42);
        calls += 'A';
    }));
    static_cast<void>(f.runtime.add_native_method(leaf, ".cxx_construct", [&](auto& s, auto& m) {
        require(m.read64(s.x[0] + 8) == 42, "subclass ran before superclass construction");
        calls += 'B';
        if (failure != Failure::none) f.call("_objc_initWeak", {weak, s.x[0]});
        if (failure == Failure::nil_result) s.x[0] = 0;
        if (failure == Failure::constructor) throw std::runtime_error("constructor failed");
    }));
    static_cast<void>(f.runtime.add_native_method(leaf, ".cxx_destruct", [&](auto&, auto&) {
        calls += 'b';
        if (failure == Failure::destructor || failure == Failure::disposal) throw std::runtime_error("destructor failed");
    }, false, "v@:"));
    static_cast<void>(f.runtime.add_native_method(middle, ".cxx_destruct", [&](auto&, auto&) { calls += 'm'; }, false, "v@:"));
    static_cast<void>(f.runtime.add_native_method(base, ".cxx_destruct", [&](auto&, auto&) { calls += 'a'; }, false, "v@:"));

    constexpr Address buffer = 0x300000000ULL;
    f.engine.map_memory(buffer, 64);
    const auto construct = [&] {
        calls.clear();
        f.engine.fill_bytes(buffer, 0, 32);
        return f.call("_objc_constructInstance", {leaf, buffer});
    };
    require(!f.call("_objc_constructInstance", {0, buffer}) && !f.call("_objc_constructInstance", {leaf, 0}) &&
            !f.call("_objc_constructInstance", {leaf, buffer + 1}) &&
            !f.call("_objc_constructInstance", {leaf, buffer + 40}), "accepted invalid instance storage");
    f.engine.set_memory_access(buffer, true, false, false);
    require(!f.call("_objc_constructInstance", {leaf, buffer}), "accepted read-only instance storage");
    f.engine.set_memory_access(buffer, true, true, false);
    require(construct() == buffer && calls == "AB" && !initialized, "in-place construction sent +initialize or lost a constructor");
    require(!f.call("_objc_constructInstance", {base, buffer}) && f.engine.read64(buffer) == leaf,
            "duplicate construction replaced a live object");
    require(f.call("_objc_msgSend", {buffer, f.runtime.selector("class")}) == leaf && initialized == 1,
            "in-place NSObject did not initialize on first message");
    require(f.call("_objc_initWeak", {weak, buffer}) == buffer && f.call("_objc_retain", {buffer}) == buffer,
            "in-place object could not be retained or observed");
    f.call("_objc_release", {buffer});
    require(f.call("_objc_destructInstance", {buffer}) == buffer && calls == "ABbma" &&
            !f.process.objects().find(buffer) && !f.engine.read64(weak) && f.engine.read64(buffer + 8) == 42,
            "in-place destruction lost caller memory, weak cleanup or destructor order");
    f.call("_objc_destroyWeak", {weak});

    failure = Failure::nil_result;
    require(!construct() && calls == "ABma" && !f.process.objects().find(buffer) && !f.engine.read64(weak),
            "failed construction did not unwind just the constructed superclass portion");
    for (const auto phase : {Failure::constructor, Failure::destructor, Failure::disposal}) {
        failure = phase;
        bool threw{};
        try {
            if (construct()) f.call(phase == Failure::disposal ? "_object_dispose" : "_objc_destructInstance", {buffer});
        } catch (const std::runtime_error& error) {
            threw = std::string_view(error.what()).starts_with(phase == Failure::constructor ? "constructor failed" : "destructor failed");
        }
        require(threw && !f.process.objects().find(buffer) && !f.engine.read64(weak),
                "exception lost its cause or stranded caller storage");
    }
    f.call("_objc_destroyWeak", {weak});
    failure = Failure::none;
    require(construct() == buffer, "could not reuse caller storage");
    f.call("_objc_release", {buffer});
    require(calls == "ABbma" && !f.process.objects().find(buffer) && f.engine.read64(buffer + 8) == 42,
            "final release mishandled caller storage");
    f.engine.unmap_memory(buffer);
}
void test_raw_ownership() {
    Fixture f;
    // A guest class with 24 bytes of instance storage and ordinary NSObject ownership.
    constexpr Address data = 0x300000000ULL, cls = data + 64, meta = data + 128, ro = data + 256, meta_ro = data + 384;
    f.engine.map_memory(data, 4096);
    const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    constexpr Address name = data + 1024;
    constexpr char class_name[] = "RawOwnership";
    f.engine.write_bytes(name, {reinterpret_cast<const std::uint8_t*>(class_name), sizeof(class_name)});
    f.engine.write64(data, cls);
    f.engine.write64(cls, meta); f.engine.write64(cls + 8, root); f.engine.write64(cls + 32, ro);
    f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, root_meta); f.engine.write64(meta + 32, meta_ro);
    f.engine.write32(ro + 4, 8); f.engine.write32(ro + 8, 24); f.engine.write64(ro + 24, name);
    f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
    f.engine.write64(meta_ro + 24, name);
    alchemy::ImageRuntimeInfo image; image.module_id = 42; image.begin = data; image.end = data + 4096;
    image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
    f.runtime.prepare_images(std::span(&image, 1));
    const auto size = f.call("_class_getInstanceSize", {cls});
    require(size == 24, "raw instance fixture has the wrong layout");
    Address live{};
    unsigned frees{}, destroyed{};
    const auto small = f.process.allocate_guest(8);
    static_cast<void>(f.process.install_function("_malloc_size", [&](auto& s, auto&) {
        s.x[0] = live && s.x[0] == live ? size : s.x[0] == small ? 8 : 0;
    }));
    static_cast<void>(f.process.install_function("_free", [&](auto& s, auto& m) {
        require(live && s.x[0] == live && !m.read64(live) && !f.process.objects().find(live),
            "raw storage freed before retirement or through the wrong allocator");
        ++frees;
        f.process.release_guest(live);
        live = 0;
    }));
    static_cast<void>(f.runtime.add_native_method(cls, "dealloc", [&](auto& s, auto&) {
        ++destroyed;
        const auto self = s.x[0];
        require(f.runtime.send(self, "_isDeallocating").x0 == 1, "raw object missing dealloc state");
        f.call("__objc_rootAutorelease", {self});
        f.call("__objc_rootDealloc", {self});
    }, false, "v@:"));
    const auto pool = f.call("_objc_autoreleasePoolPush", {});
    live = f.process.allocate_guest(size);
    f.engine.write64(live, cls);
    for (const auto invalid : {small, live + 8}) {
        f.engine.write64(invalid, cls);
        bool rejected{};
        try { f.call("__objc_rootRelease", {invalid}); } catch (const std::runtime_error&) { rejected = true; }
        require(rejected && !f.process.objects().find(invalid), "accepted an undersized block or interior isa");
    }
    f.call("_objc_retain_x3", {0, 0, 0, live});
    require(f.runtime.send(live, "retainCount").x0 == 2, "raw instance did not start at +1");
    f.call("_objc_release_x3", {0, 0, 0, live});
    require(f.call("__objc_rootRetainCount", {live}) == 1, "outlined release lost raw ownership");
    f.call("_objc_release", {live});
    require(!live && frees == 1 && destroyed == 1, "raw instance did not deallocate exactly once");

    // A class change can itself be the first observation of raw storage.
    live = f.process.allocate_guest(size);
    f.engine.write64(live, cls);
    require(f.call("_object_setClass", {live, root}) == cls && f.process.objects().require(live)->class_address == root &&
            f.call("_object_getClass", {live}) == root, "first class change left the adopted record stale");
    f.call("_objc_release", {live});
    require(!live && frees == 2 && destroyed == 1, "adopted instance retained its old deallocator");

    // Explicit destruction returns the storage to the caller, which can
    // initialize another instance at the very same address.
    live = f.process.allocate_guest(size);
    f.engine.write64(live, cls);
    require(f.call("__objc_rootRetainCount", {live}) == 1, "raw retainCount before destruction");
    const auto storage = live;
    const auto frees_before_destruct = frees;
    require(f.call("_objc_destructInstance", {storage}) == storage && live == storage &&
            !f.process.objects().find(storage) && frees == frees_before_destruct,
            "destructInstance kept or freed caller storage");

    // A custom release can reach the root before any earlier root retain.
    unsigned overrides{}, initiated{};
    static_cast<void>(f.runtime.add_native_method(cls, "_objc_initiateDealloc", [&](auto& s, auto&) {
        ++initiated;
        static_cast<void>(f.runtime.send(s.x[0], "dealloc"));
    }, false, "v@:"));
    f.call("__class_setCustomDeallocInitiation", {cls});
    static_cast<void>(f.runtime.add_native_method(cls, "release", [&](auto& s, auto&) {
        ++overrides;
        static_cast<void>(f.runtime.send_super(s.x[0], cls, f.runtime.selector("release")));
    }, false, "v@:"));
    f.engine.write64(live, cls);
    f.call("_objc_release_x3", {0, 0, 0, live});
    f.call("_objc_autoreleasePoolPop", {pool});
    require(!live && overrides == 1 && initiated == 1 && frees == 3 && destroyed == 2, "raw [super release] lost its owner");

    // Explicit construction in a malloc block hands storage back unchanged
    // on destruction, while object_dispose still uses the original allocator.
    live = f.process.allocate_guest(size);
    const auto block = live;
    require(f.call("_objc_constructInstance", {cls, block}) == block &&
            f.call("_objc_destructInstance", {block}) == block && live == block && !f.process.objects().find(block) && frees == 3,
            "in-place destruction freed a malloc block");
    f.engine.fill_bytes(live, 0, size);
    require(f.call("_objc_constructInstance", {cls, live}) == live, "in-place malloc reuse failed");
    f.call("_object_dispose", {live});
    require(!live && frees == 4, "in-place disposal did not return malloc storage exactly once");
}
void test_main_queue_dealloc() {
    Fixture f;
    alchemy::install_darwin_dispatch(f.process);
    const auto dispatch_symbol = [&](const char* name) {
        const auto symbol = f.process.resolve("/usr/lib/libSystem.B.dylib", name);
        require(symbol.has_value(), "missing dispatch export");
        return symbol->address;
    };
    const auto queue = dispatch_symbol("__dispatch_main_q"), submit = dispatch_symbol("_dispatch_async_f");
    const auto barrier = dispatch_symbol("_dispatch_barrier_async_f"), drain = dispatch_symbol("__dispatch_main_queue_callback_4CF");
    const auto helper = f.process.resolve(alchemy::objc_library, "__objc_deallocOnMainThreadHelper");
    require(helper && helper->kind == alchemy::ExportKind::function, "missing main-thread dealloc helper");
    f.call("__objc_deallocOnMainThreadHelper", {0});
    const auto schedule = [&](Address function, Address object) {
        const std::array<Address, 3> args{queue, object, helper->address};
        static_cast<void>(f.process.calling_engine().invoke_callback(function, args));
    };
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("DeferredOwner", root);
    const auto child = f.runtime.register_native_class("DeferredChild", base);
    const auto manual = f.runtime.register_native_class("InlineOwner", root);
    const auto main_thread = std::this_thread::get_id();
    unsigned initiated{}, releases{}, destroyed{};
    static_cast<void>(f.runtime.add_native_method(base, "_objc_initiateDealloc", [&](auto& s, auto&) {
        require(std::this_thread::get_id() != main_thread && !initiated, "unexpected dealloc initiation");
        ++initiated;
        schedule(submit, s.x[0]);
    }, false, "v@:"));
    f.call("__class_setCustomDeallocInitiation", {base});
    // A class that keeps its own count queues the helper from -release
    // without entering NSObject's final-release path at all.
    static_cast<void>(f.runtime.add_native_method(manual, "release", [&](auto& s, auto&) {
        require(!releases, "helper called custom release again");
        ++releases;
        schedule(barrier, s.x[0]);
    }, false, "v@:"));
    const auto object = f.runtime.allocate(child), counted = f.runtime.allocate(manual);
    for (const auto cls : {child, manual}) {
        static_cast<void>(f.runtime.add_native_method(cls, "dealloc", [&, cls](auto& s, auto&) {
            require(std::this_thread::get_id() == main_thread && s.x[0] == (destroyed ? counted : object),
                    "dealloc received the wrong context, thread or order");
            ++destroyed;
            static_cast<void>(f.runtime.send_super(s.x[0], cls, f.runtime.selector("dealloc")));
        }, false, "v@:"));
    }
    const auto weak = f.process.allocate_guest(16);
    f.call("_objc_initWeak", {weak, object});
    const auto release = f.process.resolve(alchemy::objc_library, "_objc_release")->address;
    auto worker = f.engine.fork_thread(release, 0);
    std::exception_ptr error;
    std::thread background([&] {
        try {
            const std::array<Address, 1> args{object};
            static_cast<void>(worker->invoke_callback(release, args));
        } catch (...) { error = std::current_exception(); }
    });
    background.join();
    f.process.release_thread(*worker);
    if (error) std::rethrow_exception(error);
    require(initiated == 1 && !destroyed && f.engine.read64(object) == child &&
            f.call("__objc_rootIsDeallocating", {object}) && !f.call("__objc_rootRetainCount", {object}) &&
            !f.call("_objc_loadWeakRetained", {weak}) && !f.call("_objc_initWeakOrNil", {weak + 8, object}),
            "queued object was reclaimed or weakly retained before main dispatch");
    f.call("_objc_retain", {object}); f.call("_objc_release", {object});
    f.call("_objc_release", {counted});
    require(!destroyed && !f.call("__objc_rootRetainCount", {object}) &&
            alchemy::dispatch_main_queue_length(f.process) == 2, "dealloc was revived, repeated or run inline");
    static_cast<void>(f.engine.invoke_callback(drain, std::span<const Address>{}));
    require(destroyed == 2 && releases == 1 && initiated == 1 && !f.engine.read64(weak) &&
            !f.process.objects().find(object) && !f.process.objects().find(counted) &&
            !alchemy::dispatch_main_queue_length(f.process), "main dispatch did not finish both lifetimes once");
    f.call("_objc_destroyWeak", {weak}); f.call("_objc_destroyWeak", {weak + 8});

    // A custom initiator can also keep destructed storage for explicit disposal.
    const auto kept = f.runtime.register_native_class("DeferredStorage", root);
    static_cast<void>(f.runtime.add_native_method(kept, "_objc_initiateDealloc", [](auto&, auto&) {}, false, "v@:"));
    f.call("__class_setCustomDeallocInitiation", {kept});
    const auto storage = f.runtime.allocate(kept);
    f.call("_objc_release", {storage});
    f.call("_objc_destructInstance", {storage});
    require(f.process.objects().destructed(storage), "deferred destruction lost caller-owned storage");
    f.call("_object_dispose", {storage});
    require(!f.process.objects().find(storage), "deferred disposal left an object record");
}
void test_initializing_thread_data() {
    Fixture f;
    const auto thread = f.process.current_thread();
    thread->pthread_storage = f.process.allocate_guest(alchemy::ThreadContext::pthread_storage_size, 16);
    const auto key = thread->pthread_storage + 40 * 8;
    const auto root = f.runtime.find_class("NSObject");
    require(!f.call("_objc_sync_enter", {root}) && !f.call("_objc_sync_enter", {root}) &&
            !f.call("_objc_sync_exit", {root}) && !f.call("_objc_sync_exit", {root}) &&
            !f.engine.read64(key), "recursive synchronization published Objective-C thread data");

    // Even an opaque tag in a pre-existing TSD slot is owned by its caller.
    f.engine.write64(key, 0x1234);
    const auto touch = f.runtime.selector("touch");
    const auto make = [&](std::string name) {
        const auto cls = f.runtime.register_native_class(std::move(name), root);
        static_cast<void>(f.runtime.add_native_method(cls, "touch", [](auto& s, auto&) { s.x[0] = 27; }, true));
        return cls;
    };
    const auto foreign = make("ForeignThreadData");
    require(f.call("_objc_msgSend", {foreign, touch}) == 27 && f.engine.read64(key) == 0x1234, "foreign TSD replaced");
    f.engine.write64(key, 0);

    std::array<Address, 6> classes{}, metas{};
    Address temporary{};
    unsigned visits{};
    bool caught{};
    for (std::size_t i = 0; i < classes.size(); ++i) {
        classes[i] = make("NestedInitializer" + std::to_string(i));
        metas[i] = f.call("_object_getClass", {classes[i]});
        static_cast<void>(f.runtime.add_native_method(classes[i], "initialize", [&, i](auto&, auto& m) {
            ++visits;
            const auto data = m.read64(key), list = m.read64(data), entries = m.read64(list + 8);
            require(m.read32(list) > i, "missing initialization stack capacity");
            for (std::size_t j = 0; j <= i; ++j)
                require(m.read64(entries + 8 * j) == metas[j], "incorrect nested metaclass order");
            if (i + 1 == classes.size()) {
                temporary = entries;
                throw std::runtime_error("throwing initializer");
            }
            try {
                require(f.call("_objc_msgSend", {classes[i + 1], touch}) == 27, "nested message failed");
            } catch (const std::runtime_error& error) {
                // Each engine callback boundary may append its guest call site.
                const std::string_view message(error.what());
                if (i != 3 || (message != "throwing initializer" &&
                               !message.starts_with("throwing initializer during synthetic guest call "))) throw;
                caught = true;
            }
            require(m.read64(key) == data && m.read64(list + 8) == entries && m.read64(entries + i * 8) == metas[i],
                    "nested initialization lost the parent");
        }, true));
    }
    require(f.call("_objc_msgSend", {classes.front(), touch}) == 27 && visits == classes.size() && caught,
            "nested +initialize must propagate the inner exception");
    const auto list = f.engine.read64(f.engine.read64(key)), entries = f.engine.read64(list + 8);
    require(f.engine.read32(list) == 4 && temporary && f.engine.is_range_available(temporary, 64),
            "exception leaked temporary metaclass storage");
    for (unsigned i = 0; i < 4; ++i) require(!f.engine.read64(entries + i * 8), "stale active metaclass");
    f.process.release_guest(thread->pthread_storage);
    thread->pthread_storage = 0;
}
void test_initialization_observers() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto active = f.runtime.register_native_class("ObservedDuringInit", root);
    const auto next = f.runtime.register_native_class("ObservedAfterInit", root);
    std::vector<Address> current, future;
    Address observer{};
    observer = f.engine.register_guest_call([&](auto& s, auto&) {
        const auto context = s.x[0], cls = s.x[1];
        if (cls == next) future.push_back(context);
        if (cls != active) return;
        current.push_back(context);
        // A replay can register another observer without waiting on itself.
        if (context == 2) f.call("__objc_addWillInitializeClassFunc", {observer, 3});
    });
    static_cast<void>(f.runtime.add_native_method(active, "initialize", [&](auto&, auto&) {
        require(current == std::vector<Address>{1}, "observer did not precede +initialize");
        f.call("__objc_addWillInitializeClassFunc", {observer, 2});
        require(current == std::vector<Address>{1, 2, 3} && future.empty(),
                "registration must immediately replay the initializing class and skip fresh classes");
    }, true, "v@:"));
    f.call("__objc_addWillInitializeClassFunc", {observer, 1});
    require(f.runtime.send(active, "class").x0 == active && f.runtime.send(next, "class").x0 == next &&
            current == std::vector<Address>{1, 2, 3} && future == current,
            "reentrant registration lost or duplicated a class notification");
}
void test_concurrent_initialization(bool nested) {
    Fixture f; std::atomic<unsigned> count{};
    const auto cls = f.runtime.register_native_class("Initialized", f.runtime.find_class("NSObject"));
    const auto target = nested ? f.runtime.register_native_class("InitializedChild", cls) : cls;
    const auto sel = f.runtime.selector("answer");
    const auto target_meta = f.engine.read64(target);
    std::atomic<unsigned> observed{};
    const auto observer = f.engine.register_guest_call([&](auto& s, auto&) {
        if (s.x[0] == 0x77 && s.x[1] == target) ++observed;
    });
    std::atomic<unsigned> child_count{};
    Address recursive{}, repeated{}, early_cache{};
    if (nested) {
        static_cast<void>(f.runtime.add_native_method(target, "initialize", [&](auto&, auto&) {
            ++child_count;
            recursive = f.runtime.send(target, sel).x0;
        }, true, "v@:"));
    }
    std::int32_t initial{}, donated{};
    std::atomic<bool> ready{}, returned{};
    const auto signal = [&] { ready.store(true); ready.notify_one(); };
    static_cast<void>(f.runtime.add_native_method(cls, "initialize", [&](auto&, auto& memory) {
        const auto thread = f.process.current_thread();
        initial = thread->effective_priority();
        ++count;
        if (nested) {
            // The owner can use the subclass after its callback returns.
            // A cached IMP would allow a second thread to enter too soon.
            static_cast<void>(f.runtime.send(target, sel));
            repeated = f.runtime.send(target, sel).x0;
            early_cache = memory.read64(target_meta + 16);
        }
        signal();
        // Check the donation while the higher-priority caller is actually
        // blocked. A broken implementation must not hang the test.
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while ((donated = thread->effective_priority()) == initial && !returned && std::chrono::steady_clock::now() < deadline)
            std::this_thread::yield();
    }, true));
    static_cast<void>(f.runtime.add_native_method(cls, "answer", [](auto& s, auto&) { s.x[0] = 27; }, true));
    const auto send = f.process.resolve(alchemy::objc_library, "_objc_msgSend")->address;
    auto first = f.engine.fork_thread(send, 0), second = f.engine.fork_thread(send, 0);
    auto background = f.process.thread(*first);
    background->requested_qos = 0x09;
    f.process.thread(*second)->requested_qos = 0x19;
    {
        alchemy::ThreadContext::PriorityScope outer(*background);
        outer.donate(20);
        {
            alchemy::ThreadContext::PriorityScope inner(*background);
            inner.donate(31);
            inner.donate(4);
            require(background->effective_priority() == 31, "weaker waiter lowered the priority floor");
            outer.donate(37);
            require(background->effective_priority() == 37, "nested work lost an outer donation");
        }
        require(background->effective_priority() == 37, "nested scope cleared the outer donation");
    }
    std::array<Address, 2> results{};
    std::array<std::exception_ptr, 2> failures{};
    std::thread a([&] {
        const std::array<Address, 2> args{cls, sel};
        try { results[0] = first->invoke_callback(send, args); }
        catch (...) { failures[0] = std::current_exception(); }
        signal(); // also unblock the test if +initialize was incorrectly skipped
    });
    ready.wait(false);
    std::exception_ptr registration_error;
    try { f.call("__objc_addWillInitializeClassFunc", {observer, 0x77}); }
    catch (...) { registration_error = std::current_exception(); }
    const auto immediate = observed.load();
    std::thread b([&] {
        const std::array<Address, 2> args{target, sel};
        try { results[1] = second->invoke_callback(send, args); }
        catch (...) { failures[1] = std::current_exception(); }
        returned = true;
    });
    a.join(); b.join();
    for (const auto& error : failures) if (error) std::rethrow_exception(error);
    if (registration_error) std::rethrow_exception(registration_error);
    require(immediate == 1 && observed == 1, "concurrent registration missed or repeated the active initializer");
    require(results[0] == 27 && results[1] == 27 && count == 1, "concurrent class initialization ran twice");
    require(initial == 4 && donated == 37 && background->effective_priority() == 4,
            "initializer did not temporarily inherit the blocked caller's priority");
    if (nested) {
        require(child_count == 1 && recursive == 27 && repeated == 27, "owner recursion repeated or lost a subclass initializer");
        require(!early_cache && (!f.engine.read64(f.engine.read64(cls) + 16) || f.engine.read64(target_meta + 16)),
                "nested subclass dispatch cache published out of order");
    }
    f.process.release_thread(*first); f.process.release_thread(*second);
}
void test_nested_initializer_failure(bool guest_exception) {
    Fixture f;
    const auto parent = f.runtime.register_native_class("ThrowingParent", f.runtime.find_class("NSObject"));
    const auto child = f.runtime.register_native_class("PendingChild", parent);
    const auto leaf = f.runtime.register_native_class("PendingLeaf", child);
    const auto sibling = f.runtime.register_native_class("PendingSibling", parent);
    const auto initialize = f.runtime.selector("initialize"), message = f.runtime.selector("class");
    unsigned outer{}, inner{}, resumed{};
    for (const auto cls : {child, sibling}) {
        static_cast<void>(f.runtime.add_native_method(cls, "initialize", [&](auto& s, auto&) {
            ++inner;
            if (s.x[0] == child) require(f.runtime.send(leaf, message).x0 == leaf, "nested leaf send");
        }, true, "v@:"));
    }
    const auto imp = f.engine.register_guest_call([&](auto& s, auto&) {
        ++outer;
        require(s.x[0] == parent && s.x[1] == initialize, "initializer ABI");
        for (const auto cls : {child, sibling})
            require(f.runtime.send(cls, message).x0 == cls, "recursive send from parent initializer");
        if (!guest_exception) throw std::runtime_error("host initializer failed");
    });
    require(f.call("_class_addMethod", {f.engine.read64(parent), initialize, imp, f.string("v@:")}),
            "install guest initializer");
    const auto primary = f.process.allocate_guest(8);
    if (guest_exception) {
        // Model the guest exception boundary's non-null primary result and
        // resume entry. The provider must only redirect the triggering send.
        constexpr auto library = "/usr/lib/libc++abi.dylib";
        alchemy::ImageRuntimeInfo image;
        image.name = library;
        image.header = image.begin = primary;
        image.end = primary + 8;
        f.process.publish_image(std::move(image));
        static_cast<void>(f.process.install_function("___alchemy_objc_run_initializer", [&](auto& s, auto&) {
            require(s.x[0] == imp, "unexpected guarded initializer");
            const std::array<Address, 2> args{s.x[1], s.x[2]};
            static_cast<void>(f.engine.invoke_callback(imp, args));
            s.x[0] = primary;
        }, library));
        static_cast<void>(f.process.install_function("___alchemy_objc_resume_initializer", [&](auto& s, auto&) {
            require(s.x[0] == primary, "lost primary during initializer unwind");
            ++resumed;
        }, library));
        require(f.call("_objc_msgSend", {parent, message}) == primary && resumed == 1, "guest exception did not resume");
    }
    for (const auto cls : {parent, child, leaf, sibling}) {
        if (guest_exception) {
            require(f.call("_objc_msgSend", {cls, message}) == cls, "guest throw left an initializer unfinished");
        } else {
            bool failed{};
            try { f.call("_objc_msgSend", {cls, message}); }
            catch (const std::runtime_error& e) {
                failed = std::string_view(e.what()).find("host initializer failed") != std::string_view::npos;
            }
            require(failed, "host failure permitted an initialized subclass");
        }
    }
    require(outer == 1 && inner == 3 && resumed == (guest_exception ? 1u : 0u), "initializer failure replayed callbacks");
}
void test_class_pair_lifetime_and_imp_lookup() {
    std::string log;
    Fixture f(&log);
    const auto root = f.runtime.find_class("NSObject");
    const auto provider = f.runtime.register_native_class("ProviderClass", root, 16);
    const auto sel = f.runtime.selector("probeMethod");
    const auto imp = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 123; });
    const auto pending = f.call("_objc_allocateClassPair", {provider, f.string("PendingClass"), 0});
    require(pending && f.call("_class_addMethod", {pending, sel, imp, f.string("Q@:")}),
            "could not install method while constructing a class pair");
    const auto object = f.runtime.allocate(root);
    f.engine.write64(object, pending);
    require(f.call("_object_getMethodImplementation", {object, sel}) == imp,
            "IMP lookup must accept a known class under construction");
    bool rejected{};
    try { static_cast<void>(f.runtime.object_class(object)); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "reflection allowed an incompatible class to own the receiver");
    f.engine.write64(object, root);
    f.call("_objc_release", {object});
    f.call("_objc_disposeClassPair", {pending});
    f.call("_objc_disposeClassPair", {provider});
    require(f.runtime.find_class("ProviderClass") == provider, "guest disposal retired a provider class");
    const auto duplicate = f.call("_objc_duplicateClass", {provider, f.string("ProviderCopy"), 0});
    require(duplicate && duplicate != provider, "could not duplicate a provider class");
    f.call("_objc_disposeClassPair", {duplicate});
    require(!f.runtime.find_class("ProviderCopy") && f.runtime.find_class("ProviderClass") == provider,
            "disposing a duplicate changed the original class");
    const auto unknown = f.process.allocate_guest(40);
    bool refused{};
    try { f.call("_class_getInstanceMethod", {unknown, sel}); }
    catch (const std::runtime_error&) { refused = true; }
    require(refused && log.find("Attempt to use unknown class") != std::string::npos,
            "guest reflection did not diagnose an unknown class");
}
void test_inherited_properties() {
    Fixture f;
    const auto parent = f.runtime.register_native_class("PropertyBase", f.runtime.find_class("NSObject"), 16);
    const auto child = f.call("_objc_allocateClassPair", {parent, f.string("PropertyChild"), 0});
    const auto name = f.string("answer"), attribute = f.string("T"), attrs = f.process.allocate_guest(16);
    f.engine.write64(attrs, attribute); f.engine.write64(attrs + 8, f.string("i"));
    require(f.call("_class_addProperty", {parent, name, attrs, 1}) &&
            !f.call("_class_addProperty", {child, name, attrs, 1}), "inherited property shadowed during construction");
    const auto property = f.call("_class_getProperty", {parent, name});
    const auto block = f.string("callback");
    require(f.call("_class_addIvar", {child, block, 8, 3, f.string("@?")}) == 1, "block ivar rejected");
    f.call("_objc_registerClassPair", {child});
    const auto ivar = f.call("_class_getInstanceVariable", {child, block});
    require(ivar && f.call("_ivar_getOffset", {ivar}) == 16 &&
            f.call("_class_getInstanceSize", {child}) == 24, "block ivar must follow the inherited instance");
    require(f.engine.read_string(f.call("_ivar_getTypeEncoding", {ivar}), 1, 8) == std::vector<std::uint8_t>{'@', '?'},
            "block ivar lost its encoding");
    require(property && !f.call("_class_addProperty", {child, name, attrs, 1}) &&
            f.call("_class_getProperty", {child, name}) == property, "registered subclass shadowed inherited property");
    f.engine.write64(attrs + 8, f.string("q"));
    f.call("_class_replaceProperty", {child, name, attrs, 1});
    f.engine.fill_bytes(attrs, 0, 16);
    require(f.call("_class_getProperty", {parent, name}) == property &&
            f.call("_class_getProperty", {child, name}) == property &&
            f.engine.read_string(f.call("_property_getAttributes", {property}), 1, 8) == std::vector<std::uint8_t>{'T', 'q'},
            "inherited property replacement lost descriptor identity or attributes");
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); }));
    const auto copied = f.call("_property_copyAttributeValue", {property, attribute});
    require(copied && f.engine.read_string(copied, 1, 8) == std::vector<std::uint8_t>{'q'},
            "copied attribute returned the original value");
    f.process.release_guest(copied);
    const auto count = f.process.allocate_guest(4);
    require(!f.call("_class_copyPropertyList", {child, count}) && !f.engine.read32(count),
            "inherited property appeared in the local list");
    f.call("_objc_disposeClassPair", {child});
    require(f.call("_class_getProperty", {parent, name}) == property, "subclass disposal removed a parent declaration");
}
void test_method_reflection() {
    Fixture f;
    const auto base = f.runtime.register_native_class("ReflectionRoot", 0, 8);
    const auto child = f.runtime.register_native_class("ReflectionChild", base, 8);
    const auto meta = f.engine.read64(child);
    const auto inherited = f.runtime.selector("inherited"), local = f.runtime.selector("local");
    const auto imp = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 73; });
    const auto types = f.string("Q@:");
    unsigned initialized{}, resolutions{};
    static_cast<void>(f.runtime.add_native_method(child, "initialize", [&](auto&, auto&) { ++initialized; }, true, "v@:"));
    require(f.call("_class_addMethod", {base, inherited, imp, types}) &&
            f.call("_class_addMethod", {meta, local, imp, types}), "reflection fixture methods");
    const auto instance = f.call("_class_getInstanceMethod", {base, inherited});
    const auto class_method = f.call("_class_getClassMethod", {child, local});
    require(instance && class_method && f.call("_class_getInstanceMethod", {child, inherited}) == instance &&
            f.call("_class_getClassMethod", {meta, local}) == class_method &&
            f.call("_class_getInstanceMethod", {meta, local}) == class_method &&
            f.call("_class_respondsToSelector", {child, inherited}) &&
            !f.call("_class_getInstanceMethod", {child, f.runtime.selector("unavailable")}) && !initialized,
            "reflection lost an inherited method, followed the metaclass isa, or forced initialization");

    const auto resolve_class = f.runtime.selector("resolveClassMethod:");
    const auto absent = f.runtime.selector("absent"), unsupported = f.runtime.selector("unsupported");
    const auto resolve = [&](auto& s, auto&) {
        require(s.x[0] == child, "resolver received the wrong class");
        ++resolutions;
        if (s.x[2] == absent || s.x[2] == unsupported) { s.x[0] = 1; return; }
        const auto owner = s.x[1] == resolve_class ? meta : child;
        require(f.call("_class_addMethod", {owner, s.x[2], imp, types}), "resolver added a method twice");
        s.x[0] = 0; // The method was installed despite the negative answer.
    };
    for (const auto* name : {"resolveInstanceMethod:", "resolveClassMethod:"})
        static_cast<void>(f.runtime.add_native_method(child, name, resolve, true, "B@::"));
    for (const auto* api : {"_class_getInstanceMethod", "_class_getClassMethod", "_class_respondsToSelector", "_class_respondsToMethod"})
        require(!f.call(api, {0, local}) && !f.call(api, {child, 0}) && !resolutions && !initialized,
                "nil reflection argument invoked a resolver");
    const auto a = f.runtime.selector("installedInstance"), b = f.runtime.selector("installedClass");
    const auto first = f.call("_class_getInstanceMethod", {child, a}), second = f.call("_class_getClassMethod", {meta, b});
    require(first && second && f.call("_method_getImplementation", {first}) == imp &&
            f.call("_method_getName", {second}) == b && f.call("_class_getClassMethod", {child, b}) == second &&
            f.call("_class_getInstanceMethod", {child, a}) == first && resolutions == 2,
            "reflected methods did not resolve exactly once");
    require(f.call("_class_respondsToSelector", {child, f.runtime.selector("providedInstance")}) &&
            f.call("_class_respondsToMethod", {meta, f.runtime.selector("providedClass")}) && resolutions == 4,
            "response queries skipped dynamic resolution");
    require(!f.call("_class_getInstanceMethod", {child, absent}) &&
            !f.call("_class_respondsToSelector", {child, unsupported}) && resolutions == 6,
            "a positive resolver answer fabricated an uninstalled method");
}
void test_method_implementation_hooks() {
    Fixture f;
    const auto counter = f.process.resolve(alchemy::objc_library, "_objc_debug_methodSetImplementationCallCount");
    require(counter && counter->kind == alchemy::ExportKind::data, "missing method change debugger word");
    const auto total = [&] { return f.engine.read64(counter->address); };
    const auto cls = f.runtime.register_native_class("HookOwner", f.runtime.find_class("NSObject"));
    const auto a = f.runtime.selector("alpha"), b = f.runtime.selector("beta");
    const auto c = f.runtime.selector("gamma"), d = f.runtime.selector("delta");
    const auto one = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 1; });
    const auto two = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 2; });
    const auto three = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 3; });
    const auto types = f.string("Q@:");
    require(f.call("_class_addMethod", {cls, a, one, types}) &&
            f.call("_class_addMethod", {cls, b, two, types}) && !total(), "initial additions counted as replacements");
    const auto first = f.call("_class_getInstanceMethod", {cls, a}), second = f.call("_class_getInstanceMethod", {cls, b});
    f.call("__method_setImplementationRawUnsafe", {first, two});
    require(!total() && f.call("_method_setImplementation", {first, one}) == two && total() == 1,
            "counter depended on a hook or included raw writes");

    // The guest chains its predecessor. Capture the six hook arguments and
    // the debugger word as seen during each notification.
    using Event = std::array<Address, 7>;
    std::vector<Event> events;
    const auto previous = f.process.allocate_guest(16);
    const auto names = f.process.allocate_guest(16), imps = f.process.allocate_guest(16);
    f.engine.write64(previous, UINT64_MAX);
    const auto record = f.engine.register_guest_call([&](auto& s, auto& m) {
        require(s.x[2] == 1 || s.x[2] == 2, "wrong method hook array size");
        if (s.x[5] == 4) require(s.x[3] == names && s.x[4] == imps, "bulk hook lost the caller's arrays");
        for (Address i = 0; i < s.x[2]; ++i) {
            const auto sel = m.read64(s.x[3] + 8 * i), imp = m.read64(s.x[4] + 8 * i);
            const auto method = s.x[1] ? s.x[1] : f.call("_class_getInstanceMethod", {s.x[0], sel});
            require(method && (!imp || f.call("_method_getImplementation", {method}) == imp),
                    "hook could not observe a committed replacement");
            events.push_back({s.x[0], s.x[1], s.x[2], sel, imp, s.x[5], total()});
        }
    });
    f.call("__objc_setHook_methodSetImplementation", {record, previous});
    require(!f.engine.read64(previous), "first method hook had a predecessor");
    unsigned calls{};
    const auto head = f.engine.register_guest_call([&](auto& s, auto& m) {
        ++calls;
        const std::array<Address, 6> args{s.x[0], s.x[1], s.x[2], s.x[3], s.x[4], s.x[5]};
        static_cast<void>(f.engine.invoke_callback(m.read64(previous + 8), args));
    });
    f.call("__objc_setHook_methodSetImplementation", {head, previous + 8});
    require(f.engine.read64(previous + 8) == record, "method hook did not receive its predecessor");
    require(f.call("_method_setImplementation", {first, three}) == one, "hook changed the old IMP result");
    f.call("_method_exchangeImplementations", {first, second});
    require(f.call("_class_replaceMethod", {cls, a, one, 0}) == two &&
            !f.call("_class_replaceMethod", {cls, c, two, types}), "wrong previous IMP after exchange");
    f.engine.write64(names, b); f.engine.write64(names + 8, d);
    f.engine.write64(imps, one); f.engine.write64(imps + 8, three);
    f.call("_class_replaceMethodsBulk", {cls, names, imps, 0, 2});
    f.call("_class_replaceMethodsBulk", {cls, names, imps, 0, 0});
    f.call("_method_exchangeImplementations", {first, 0});
    f.call("_method_setImplementation", {0, two});
    f.call("__method_setImplementationRawUnsafe", {first, three});
    require(!f.call("_method_setImplementation", {first, 0}) && f.call("_method_getImplementation", {first}) == three,
            "null IMP must leave dispatch unchanged");
    require(calls == 6 && total() == 8 && events == std::vector<Event>{
        {0, first, 1, a, three, 1, 2}, {0, first, 1, a, two, 2, 3}, {0, second, 1, b, three, 2, 4},
        {cls, 0, 1, a, one, 3, 5}, {cls, 0, 2, b, one, 4, 7}, {cls, 0, 2, d, three, 4, 7},
        {0, first, 1, a, 0, 1, 8}}, "wrong method change notifications, order or counter");
}
void test_dynamic_registration() {
    Fixture f; const auto name = f.string("Dynamic"), root = f.runtime.find_class("NSObject");
    require(f.call("_class_getInstanceSize", {f.call("_object_getClass", {root})}) == 40,
        "native metaclass size differs from guest class record");
    const auto cls = f.call("_objc_allocateClassPair", {root, name, 0});
    require(cls && f.call("_objc_getClass", {name}) == 0, "unregistered class was visible");
    const auto ivar_name = f.string("value"), types = f.string("q");
    require(f.call("_class_addIvar", {cls, ivar_name, 8, 3, types}) == 1, "dynamic ivar registration failed");
    const auto sel = f.runtime.selector("answer"), encoding = f.string("q@:");
    const auto first = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 27; });
    const auto second = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 42; });
    require(f.call("_class_addMethod", {cls, sel, first, encoding}) == 1 &&
        f.call("_class_addMethod", {cls, sel, second, encoding}) == 0, "duplicate dynamic method accepted");
    f.call("_objc_registerClassPair", {cls}); require(f.call("_objc_getClass", {name}) == cls, "registered class remained hidden");
    require(f.call("_objc_opt_class", {cls}) == cls, "optimized class query returned a metaclass for a class receiver");
    const auto root_class_method = f.call("_class_getClassMethod", {root, f.runtime.selector("class")});
    require(static_cast<const transmute::GuestMemory&>(f.engine).read8(f.call("_method_getTypeEncoding", {root_class_method})) == '#', "native class method has incorrect type encoding");
    const auto ivar = f.call("_class_getInstanceVariable", {cls, ivar_name});
    require(ivar && f.call("_ivar_getOffset", {ivar}) == 8 && f.call("_class_getInstanceSize", {cls}) == 16, "dynamic ivar layout failed");
    const auto object = f.call("_class_createInstance", {cls, 0});
    require(f.call("_objc_msgSend", {object, sel}) == 27, "dynamic method did not execute");
    const auto method = f.call("_class_getInstanceMethod", {cls, sel});
    require(f.call("_class_replaceMethod", {cls, sel, second, 0}) == first &&
        f.call("_objc_msgSend", {object, sel}) == 42, "method replacement failed");
    require(f.call("_class_getInstanceMethod", {cls, sel}) == method && f.call("_method_getTypeEncoding", {method}) != 0,
        "replacement changed existing Method identity or lost its type encoding");
    require(f.call("_method_getImplementation", {method}) == second &&
        f.call("_method_setImplementation", {method, first}) == second && f.call("_objc_msgSend", {object, sel}) == 27,
        "method inspection/replacement failed");
    // objc4's method_* functions answer nil for a NULL Method (a class_getInstanceMethod miss).
    require(f.call("_method_getImplementation", {0}) == 0 && f.call("_method_getName", {0}) == 0 &&
        f.call("_method_getTypeEncoding", {0}) == 0 && f.call("_method_getNumberOfArguments", {0}) == 0 &&
        f.call("_method_copyReturnType", {0}) == 0 && f.call("_method_getDescription", {0}) == 0 &&
        f.call("_method_setImplementation", {0, first}) == 0, "a NULL Method was not nil");
    require(f.call("_method_setImplementation", {method, 0}) == 0 && f.call("_objc_msgSend", {object, sel}) == 27,
        "a NULL IMP changed the method (objc4 answers nil)");
    static_cast<void>(f.call("_method_exchangeImplementations", {method, 0}));
    require(f.call("_objc_msgSend", {object, sel}) == 27, "exchanging with a NULL Method changed the method");
    // objc4 SPI: class_replaceMethodsBulk, object_getMethodImplementation, _method_setImplementationRawUnsafe,
    // objc_loadClassref, gdb_class_getClass, _objc_flush_caches, _objc_addWillInitializeClassFunc, _objc_load_image.
    {
        const auto names = f.process.allocate_guest(8), imps = f.process.allocate_guest(8), kinds = f.process.allocate_guest(8);
        f.engine.write64(names, sel); f.engine.write64(imps, second); f.engine.write64(kinds, encoding);
        static_cast<void>(f.call("_class_replaceMethodsBulk", {cls, names, imps, kinds, 1}));
        require(f.call("_objc_msgSend", {object, sel}) == 42 && f.call("_object_getMethodImplementation", {object, sel}) == second,
                "class_replaceMethodsBulk / object_getMethodImplementation");
        // objc4/cache-sel-hash exercises this SPI specifically because it
        // changes the method descriptor without invalidating cached sends.
        require(f.call("__method_setImplementationRawUnsafe", {method, first}) == second &&
                f.call("_method_getImplementation", {method}) == first, "raw replacement did not update the method");
        require(f.call("_objc_msgSend", {object, sel}) == 42, "raw replacement evicted the cached implementation");
        const auto reference = f.process.allocate_guest(8);
        f.engine.write64(reference, cls);
        require(f.call("_objc_loadClassref", {reference}) == cls && f.call("_gdb_class_getClass", {cls}) == cls, "objc_loadClassref / gdb_class_getClass");
        static_cast<void>(f.call("__objc_flush_caches", {0}));
        require(f.call("_objc_msgSend", {object, sel}) == 27, "a message after _objc_flush_caches");
        std::vector<std::uint64_t> seen;
        const auto observer = f.engine.register_guest_call([&seen](auto& s, auto&) { seen.push_back(s.x[1]); });
        static_cast<void>(f.call("__objc_addWillInitializeClassFunc", {observer, 0x77}));
        require(std::find(seen.begin(), seen.end(), cls) != seen.end(), "_objc_addWillInitializeClassFunc misses an initialized class");
        bool refused = false;
        try { static_cast<void>(f.call("__objc_load_image", {0, 0x1234000})); } catch (const std::exception&) { refused = true; }
        require(refused, "_objc_load_image of an image the loader did not map");
    }
    const auto inherited = f.runtime.selector("hash");
    const auto inherited_method = f.call("_class_getInstanceMethod", {cls, inherited});
    require(f.call("_class_replaceMethod", {cls, inherited, second, encoding}) == 0 &&
        f.call("_class_getInstanceMethod", {cls, inherited}) != inherited_method &&
        f.call("_objc_msgSend", {object, inherited}) == 42, "inherited method replacement did not add an independent own method");
    // class_copyMethodList: the class's own methods only (answer and the hash override), not NSObject's.
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); }));
    const auto method_count = f.process.allocate_guest(4);
    const auto methods = f.call("_class_copyMethodList", {cls, method_count});
    require(f.engine.read32(method_count) == 2 && f.engine.read64(methods + 16) == 0, "class_copyMethodList count or terminator");
    std::set<Address> listed{f.engine.read64(methods), f.engine.read64(methods + 8)};
    require(listed.contains(method) && listed.contains(f.call("_class_getInstanceMethod", {cls, inherited})), "class_copyMethodList entries");
    // _objc_msgForward is an IMP whose call stops with the selector.
    bool forwarded{}; try { f.call("__objc_msgForward", {object, sel}); } catch (const std::runtime_error& error) {
        forwarded = std::string_view(error.what()).find("_objc_msgForward) of answer") != std::string_view::npos;
    }
    require(forwarded, "_objc_msgForward did not stop with the selector");
    // A caller can edit the selector word of a dynamically added Method.
    // Lookups after a cache miss must agree with reflection and swizzling.
    const auto original = f.runtime.selector("dynamicOriginal"), renamed = f.runtime.selector("dynamicRenamed");
    require(f.call("_class_addMethod", {cls, original, first, encoding}), "add method before selector edit");
    const auto descriptor = f.call("_class_getInstanceMethod", {cls, original});
    f.engine.write64(descriptor, renamed);
    require(f.call("_class_getInstanceMethod", {cls, renamed}) == descriptor &&
            !f.call("_class_getInstanceMethod", {cls, original}) &&
            f.call("_objc_msgSend", {object, renamed}) == 27, "dispatch ignored the guest method selector");
    require(f.call("_method_setImplementation", {descriptor, second}) == first &&
            f.call("_objc_msgSend", {object, renamed}) == 42, "swizzling after selector edit");
    f.call("_objc_release", {object});
    // Weak references: loads retain, deallocation clears every referrer.
    const auto weak = f.process.allocate_guest(16), target = f.call("_class_createInstance", {cls, 0});
    require(f.call("_objc_initWeak", {weak, target}) == target && f.engine.read64(weak) == target, "objc_initWeak failed");
    f.call("_objc_copyWeak", {weak + 8, weak});
    const auto loaded = f.call("_objc_loadWeakRetained", {weak + 8});
    require(loaded == target && f.process.objects().require(target)->references == 2, "objc_loadWeakRetained did not retain");
    f.call("_objc_release", {loaded}); f.call("_objc_release", {target});
    require(f.engine.read64(weak) == 0 && f.engine.read64(weak + 8) == 0 && f.call("_objc_loadWeakRetained", {weak}) == 0,
        "deallocation did not clear weak references");
    f.call("_objc_destroyWeak", {weak}); f.call("_objc_destroyWeak", {weak + 8});
    const auto prior_target = f.runtime.allocate(cls), new_target = f.runtime.allocate(cls);
    f.call("_objc_initWeak", {weak, prior_target});
    f.engine.write64(weak, new_target);
    f.call("_objc_release", {prior_target});
    require(f.engine.read64(weak) == new_target, "dealloc clobbered an overwritten weak slot");
    f.call("_objc_initWeak", {weak, new_target});
    f.call("_objc_destroyWeak", {weak});
    f.call("_objc_release", {new_target});
    require(f.engine.read64(weak) == new_target, "destroying a weak registration wrote to its storage");
    bool unsupported{}; try { f.call("_objc_exception_throw", {0}); } catch (const std::runtime_error& error) {
        unsupported = std::string_view(error.what()).find("Objective-C exceptions need libc++abi") != std::string_view::npos;
    }
    require(unsupported, "an Objective-C throw without the LLVM runtime did not produce a specific diagnostic");
}
void test_protected_transaction_rollback() {
    Fixture f; constexpr Address data = 0x300000000ULL;
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); }));
    f.engine.map_memory(data, 4096);
    const auto cls = f.runtime.register_native_class("CategoryTarget", f.runtime.find_class("NSObject"));
    static_cast<void>(f.runtime.add_native_method(cls, "answer", [](auto& s, auto&) { s.x[0] = 27; }));
    const auto bytes = [&](Address offset, std::string_view value) {
        f.engine.write_bytes(data + offset, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    };
    bytes(256, "Category"); bytes(288, "answer"); bytes(320, "q@:");
    f.engine.write64(data, data + 64); f.engine.write64(data + 8, data + 288);
    f.engine.write64(data + 64, data + 256); f.engine.write64(data + 72, cls); f.engine.write64(data + 80, data + 128);
    f.engine.write32(data + 128, 24); f.engine.write32(data + 132, 1);
    f.engine.write64(data + 136, data + 288); f.engine.write64(data + 144, data + 320); f.engine.write64(data + 152, data + 2048);
    f.engine.write32(data + 2048, 0xd2800540); f.engine.write32(data + 2052, 0xd65f03c0);
    alchemy::ImageRuntimeInfo image; image.module_id = 17; image.begin = data; image.end = data + 4096;
    image.sections = {{"__DATA", "__objc_catlist", data, 8, 0}, {"__DATA", "__objc_selrefs", data + 8, 8, 0}};
    image.code_ranges = {{data + 2048, data + 2056}};
    f.runtime.prepare_images(std::span(&image, 1)); const auto sel = f.runtime.selector("answer");
    require(f.engine.read64(data + 8) == sel, "selector reference was not interned");
    f.engine.set_memory_access(data, true, false, true);
    const auto object = f.runtime.allocate(cls), category_method = f.call("_class_getInstanceMethod", {cls, sel});
    require(f.call("_objc_msgSend", {object, sel}) == 42, "category method was not registered");
    const auto count = f.process.allocate_guest(4);
    const auto methods = f.call("_class_copyMethodList", {cls, count});
    require(f.engine.read32(count) == 2 && f.engine.read64(methods) == category_method &&
            f.call("_method_invoke", {object, f.engine.read64(methods + 8)}) == 27,
            "reflection must keep the original method behind its category replacement");
    const auto clone = f.call("_objc_duplicateClass", {cls, f.string("CategoryTargetCopy"), 0});
    const auto copy = f.call("_class_copyMethodList", {clone, count});
    require(f.engine.read32(count) == 2 && f.engine.read64(copy) != category_method &&
            f.engine.read64(copy + 8) != f.engine.read64(methods + 8) &&
            f.call("_method_invoke", {object, f.engine.read64(copy + 8)}) == 27,
            "a class copy must have independent descriptors for both category and base methods");
    f.call("_objc_disposeClassPair", {clone});
    const std::array<Address, 1> ids{17}; f.runtime.rollback_images(ids);
    const auto restored = f.call("_class_copyMethodList", {cls, count});
    require(f.engine.read32(count) == 1 && f.engine.read64(restored) == f.engine.read64(methods + 8),
            "category method remained visible after rollback");
    require(f.engine.read64(data + 8) == data + 288 && !f.engine.query_region(data)->writable, "rollback failed to restore protected selector and permissions");
    require(f.call("_objc_msgSend", {object, sel}) == 27, "rollback failed to restore category target method");
    bool invalid{}; try { f.call("_method_getImplementation", {category_method}); } catch (const std::runtime_error&) { invalid = true; }
    require(invalid, "rolled-back category method remained registered");
    invalid = false;
    try { f.call("_method_getImplementation", {f.engine.read64(copy + 8)}); } catch (const std::runtime_error&) { invalid = true; }
    require(invalid, "disposed class left its hidden method registered");
    // Hide NSObject's -class with a category, then mutate the original
    // Method through a saved descriptor while the category is active.
    const auto root = f.runtime.find_class("NSObject"), class_sel = f.runtime.selector("class");
    const auto original = f.call("_class_getInstanceMethod", {root, class_sel});
    for (const bool raw : {true, false}) {
        f.engine.set_memory_access(data, true, true, false);
        f.engine.write64(data + 72, root);
        bytes(288, std::string_view("class\0", 6)); bytes(320, "#@:");
        f.runtime.prepare_images(std::span(&image, 1));
        f.engine.set_memory_access(data, true, false, true);
        const auto replacement = f.engine.register_guest_call([root](auto& s, auto&) { s.x[0] = root; });
        f.call(raw ? "__method_setImplementationRawUnsafe" : "_method_setImplementation", {original, replacement});
        f.runtime.rollback_images(ids);
        require(f.call("_objc_msgSend", {object, class_sel}) == root &&
                f.call("_objc_opt_class", {object}) == (raw ? cls : root), "hidden swizzle lost its Core state on rollback");
    }
    image.bundle = true;
    f.engine.set_memory_access(data, true, true, false);
    f.engine.write64(data + 72, cls);
    bytes(288, std::string_view("answer\0", 7)); bytes(320, "q@:");
    const auto base = f.call("_class_getInstanceMethod", {cls, sel});
    f.runtime.prepare_images(std::span(&image, 1));
    f.runtime.initialize_image(image.module_id);
    f.engine.set_memory_access(data, true, false, true);
    require(f.call("_objc_msgSend", {object, sel}) == 42 && f.process.can_unload_bundle(image.module_id),
            "a detachable category should not pin its target");
    const auto saved = f.call("_method_setImplementation", {base, data + 2048});
    require(!f.process.can_unload_bundle(image.module_id), "a hidden method would restore a dangling IMP");
    f.call("_method_setImplementation", {base, saved});
    const auto duplicate = f.call("_objc_duplicateClass", {cls, f.string("CopiedCategory"), 0});
    require(duplicate && !f.process.can_unload_bundle(image.module_id), "copied category IMP did not pin the bundle");
    f.call("_objc_disposeClassPair", {duplicate});
    f.process.unload_bundle(image.module_id);
    f.engine.unmap_memory(data);
    require(f.call("_objc_msgSend", {object, sel}) == 27, "unload retained a cached category IMP");
    f.call("_objc_release", {object});
}
void test_bundle_unload() {
    Fixture f;
    constexpr Address data = 0x300000000ULL, cls = data + 64, meta = cls + 40, ro = data + 160, meta_ro = ro + 80;
    constexpr Address proto = data + 336, methods = data + 448, properties = data + 496;
    const auto root = f.runtime.find_class("NSObject");
    alchemy::ImageRuntimeInfo image;
    image.bundle = true; image.module_id = 101; image.header = image.begin = data; image.end = data + 4096;
    image.name = "Runtime.bundle";
    image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}, {"__DATA", "__objc_protolist", data + 8, 8, 0},
        {"__DATA", "__objc_protorefs", data + 16, 8, 0}, {"__DATA", "__objc_selrefs", data + 24, 8, 0}};
    const auto map = [&](std::string_view name) {
        f.engine.map_memory(data, 4096);
        const auto string = [&](Address offset, std::string_view value) {
            f.engine.write_bytes(data + offset, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
            return data + offset;
        };
        f.engine.write64(data, cls); f.engine.write64(data + 8, proto); f.engine.write64(data + 16, proto);
        f.engine.write64(data + 24, string(640, "bundleMessage"));
        f.engine.write64(cls, meta); f.engine.write64(cls + 8, root); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, f.engine.read64(root)); f.engine.write64(meta + 8, f.engine.read64(root)); f.engine.write64(meta + 32, meta_ro);
        f.engine.write32(ro + 4, 16); f.engine.write32(ro + 8, 16); f.engine.write64(ro + 24, string(576, "BundleClass"));
        f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
        f.engine.write64(meta_ro + 24, data + 576);
        f.engine.write64(proto + 8, string(608, name)); f.engine.write32(proto + 64, 96);
        f.engine.write64(proto + 24, methods); f.engine.write32(methods, 24); f.engine.write32(methods + 4, 1);
        f.engine.write64(methods + 8, data + 640); f.engine.write64(methods + 16, string(672, "q@:"));
        f.engine.write64(proto + 56, properties); f.engine.write32(properties, 16); f.engine.write32(properties + 4, 1);
        f.engine.write64(properties + 8, string(704, "number")); f.engine.write64(properties + 16, string(736, "Tq,N"));
    };
    const auto prepare = [&] { f.runtime.prepare_images(std::span(&image, 1)); };
    const auto load = [&] { prepare(); f.process.publish_image(image); f.runtime.initialize_image(image.module_id); };
    const auto can_unload = [&] { return f.process.can_unload_bundle(image.module_id); };
    const auto unload = [&] {
        f.process.unload_bundle(image.module_id);
        f.process.retire_bundle(image.module_id);
        f.engine.unmap_memory(data);
    };
    const auto protocol_name = f.string("BundleProtocol");
    map("BundleProtocol");
    prepare();
    require(!can_unload() && f.call("_objc_getProtocol", {protocol_name}), "uninitialized bundle became unloadable");
    f.runtime.rollback_images(std::span(&image.module_id, 1));
    require(!f.call("_objc_getProtocol", {protocol_name}) && !f.runtime.find_class("BundleClass") &&
            f.engine.read64(data + 16) == proto, "a failed load promoted its protocol");
    load();
    const auto canonical = f.call("_objc_getProtocol", {protocol_name});
    const auto sel = f.engine.read64(data + 24), late = f.runtime.selector("lateBinding");
    const auto property = f.call("_protocol_getProperty", {canonical, f.string("number"), 1, 1});
    require(canonical && canonical != proto && f.engine.read64(data + 16) == canonical &&
            f.call("_protocol_isEqual", {canonical, proto}) && property && f.runtime.find_class("BundleClass") == cls &&
            can_unload(), "bundle protocol or class registration");
    f.engine.write64(methods + 8, late);
    const auto object = f.runtime.allocate(cls);
    require(object && !can_unload(), "live bundle instance did not pin the image");
    f.call("_objc_release", {object});
    const auto other = f.runtime.allocate(root);
    f.engine.write64(other, cls);
    require(!can_unload(), "an unreported isa change escaped unload checks");
    f.engine.write64(other, root);
    f.call("_objc_initWeak", {data + 768, other});
    require(!can_unload(), "a registered weak slot in the image was overlooked");
    f.call("_objc_destroyWeak", {data + 768});
    f.call("_objc_release", {other});
    const auto weak_class = f.process.allocate_guest(8);
    f.call("_objc_initWeak", {weak_class, cls});
    require(!can_unload(), "surviving weak class reference did not pin the bundle");
    f.call("_objc_destroyWeak", {weak_class});
    const auto subclass = f.call("_objc_allocateClassPair", {cls, f.string("ExternalChild"), 0});
    f.call("_objc_registerClassPair", {subclass});
    require(subclass && !can_unload(), "surviving subclass lost its superclass");
    f.call("_objc_disposeClassPair", {subclass});
    f.call("_objc_setForwardHandler", {data + 2048, 0});
    require(!can_unload(), "guest forwarding callback did not pin the bundle");
    f.call("_objc_setForwardHandler", {0, 0});
    require(!f.call("_objc_sync_enter", {cls}) && !can_unload() && !f.call("_objc_sync_exit", {cls}) && can_unload(),
            "a class monitor should pin the image only while held");
    unload();
    const auto read = [&](Address address) {
        const auto bytes = static_cast<const transmute::GuestMemory&>(f.engine).read_string(address, 1, 64);
        return std::string(bytes.begin(), bytes.end());
    };
    require(!f.runtime.find_class("BundleClass") && !can_unload() && sel == f.runtime.selector("bundleMessage") &&
            read(f.call("_sel_getName", {sel})) == "bundleMessage", "class or selector lifetime after unmap");
    require(f.call("_objc_getProtocol", {protocol_name}) == canonical && f.engine.read64(canonical) == f.runtime.find_class("Protocol") &&
            read(f.call("_protocol_getName", {canonical})) == "BundleProtocol" &&
            f.call("_protocol_getMethodDescription", {canonical, late, 1, 1}) == late &&
            read(f.call("_property_getName", {property})) == "number" && read(f.call("_property_getAttributes", {property})) == "Tq,N",
            "protocol reflection retained image-backed metadata");
    for (const auto* name : {"BundleProtocol", "OtherProtocol"}) {
        ++image.module_id;
        map(name); load();
        const auto next = f.engine.read64(data + 16);
        require(next == f.call("_objc_getProtocol", {f.string(name)}) && f.call("_protocol_isEqual", {proto, next}) &&
                ((next == canonical) == (std::string_view(name) == "BundleProtocol")), "reused bundle address aliased the wrong protocol");
        unload();
    }
}

void test_bundle_blocks() {
    Fixture f;
    alchemy::DarwinServices services(f.process);
    constexpr Address data = 0x300000000ULL;
    f.engine.map_memory(data, 4096);
    alchemy::ImageRuntimeInfo image;
    image.bundle = true; image.module_id = 102; image.header = image.begin = data; image.end = data + 4096;
    f.runtime.prepare_images(std::span(&image, 1)); f.process.publish_image(image); f.runtime.initialize_image(image.module_id);
    const auto can_unload = [&] { return f.process.can_unload_bundle(image.module_id); };
    const auto block_call = [&](std::string_view name, Address address) {
        return f.engine.invoke_callback(f.process.resolve("/usr/lib/libSystem.B.dylib", name)->address, address);
    };
    const auto source = f.process.allocate_guest(32);
    f.engine.write64(source + 16, data + 2048); f.engine.write64(source + 24, data + 64); f.engine.write64(data + 72, 32);
    const auto copied = block_call("__Block_copy", source);
    require(copied && copied != source && !can_unload(), "promoted block did not retain its bundle metadata");
    block_call("__Block_release", copied);
    const auto outside = f.process.allocate_guest(32);
    f.engine.write32(outside + 8, 1U << 28);
    require(block_call("__Block_copy", outside) == outside && can_unload(), "unrelated global block pinned a bundle");
    f.engine.write32(data + 8, 1U << 28);
    require(block_call("__Block_copy", data) == data && !can_unload(), "global block storage escaped unload checks");
}

void test_protocols() {
    Fixture f; constexpr Address first = 0x300000000ULL, second = first + 4096;
    const auto building = f.call("_objc_allocateProtocol", {f.string("UnderConstruction")});
    const auto parent = f.call("_objc_allocateProtocol", {f.string("PendingParent")});
    require(building && parent, "dynamic protocol allocation failed");
    f.call("_protocol_addProtocol", {building, parent});
    f.call("_objc_registerProtocol", {parent});
    require(!f.call("_protocol_conformsToProtocol", {building, parent}), "adopted an unfinished protocol");
    f.call("_protocol_addProtocol", {building, parent});
    f.call("_objc_registerProtocol", {building});
    require(f.call("_protocol_conformsToProtocol", {building, parent}), "registered parent was not adopted");
    f.engine.map_memory(first, 8192);
    const auto root = f.runtime.find_class("NSObject");
    const auto adopter = f.runtime.register_native_class("Adopter", root), child = f.runtime.register_native_class("AdopterChild", adopter);
    const auto bytes = [&](Address at, std::string_view value) {
        f.engine.write_bytes(at, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    };
    const auto protocol = [&](Address at, Address name, Address parents) {
        f.engine.write64(at + 8, name); f.engine.write64(at + 16, parents); f.engine.write32(at + 64, 96);
    };
    bytes(first + 512, "Shared"); bytes(first + 528, "answer"); bytes(first + 544, "q16@0:8");
    f.engine.write64(first, first + 64); protocol(first + 64, first + 512, 0);
    f.engine.write64(first + 64 + 24, first + 256); f.engine.write32(first + 256, 24); f.engine.write32(first + 260, 1);
    f.engine.write64(first + 264, first + 528); f.engine.write64(first + 272, first + 544);
    // Its extendedMethodTypes: one entry for the one method.
    bytes(first + 656, "@\"NSString\"16@0:8"); f.engine.write64(first + 640, first + 656); f.engine.write64(first + 64 + 72, first + 640);
    // This image owns a subclass. A separate image adds a category to its superclass.
    constexpr Address image_cls = first + 1024, image_meta = image_cls + 40, ro = first + 1152, meta_ro = first + 1232;
    bytes(first + 1376, "AdopterImageChild");
    f.engine.write64(first + 8, image_cls);
    f.engine.write64(image_cls, image_meta); f.engine.write64(image_cls + 8, adopter); f.engine.write64(image_cls + 32, ro);
    f.engine.write64(image_meta, f.engine.read64(root)); f.engine.write64(image_meta + 8, f.engine.read64(adopter));
    f.engine.write64(image_meta + 32, meta_ro);
    f.engine.write32(ro + 4, 16); f.engine.write32(ro + 8, 16); f.engine.write64(ro + 24, first + 1376);
    f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
    f.engine.write64(meta_ro + 24, first + 1376);
    bytes(second + 512, "Shared"); bytes(second + 528, "Child"); bytes(second + 544, "Adopt");
    f.engine.write64(second, second + 64); f.engine.write64(second + 8, second + 192);
    f.engine.write64(second + 16, second + 64); f.engine.write64(second + 24, second + 320);
    protocol(second + 64, second + 512, 0);
    protocol(second + 192, second + 528, second + 400); f.engine.write64(second + 400, 1); f.engine.write64(second + 408, second + 64);
    f.engine.write64(second + 320, second + 544); f.engine.write64(second + 328, adopter); f.engine.write64(second + 352, second + 432);
    f.engine.write64(second + 432, 1); f.engine.write64(second + 440, second + 192);
    std::array<alchemy::ImageRuntimeInfo, 2> images;
    images[0].module_id = 31; images[0].header = first; images[0].begin = first; images[0].end = first + 4096;
    images[0].sections = {{"__DATA", "__objc_protolist", first, 8, 0}, {"__DATA", "__objc_classlist", first + 8, 8, 0}};
    images[1].module_id = 32; images[1].begin = second; images[1].end = second + 4096;
    images[1].sections = {{"__DATA", "__objc_protolist", second, 16, 0}, {"__DATA", "__objc_protorefs", second + 16, 8, 0},
        {"__DATA", "__objc_catlist", second + 24, 8, 0}};
    f.runtime.prepare_images(std::span(images).first(1));
    // Later images see earlier ones through the published image list.
    f.process.publish_image(images[0]);
    f.runtime.prepare_images(std::span(images).subspan(1));
    const auto shared = first + 64, derived = second + 192, protocol_class = f.call("_objc_getClass", {f.string("Protocol")});
    require(f.call("_objc_getProtocol", {f.string("Shared")}) == shared && f.call("_objc_getProtocol", {f.string("Child")}) == derived &&
        f.call("_objc_getProtocol", {f.string("Missing")}) == 0, "protocol lookup is not canonical by name");
    require(f.engine.read64(second + 16) == shared && f.engine.read64(second + 408) == shared && f.engine.read64(second + 440) == derived,
        "protocol references were not rewritten to the canonical object");
    require(protocol_class && f.engine.read64(shared) == protocol_class && f.engine.read64(derived) == protocol_class &&
        f.call("_object_getClass", {shared}) == protocol_class, "protocol objects lack the Protocol class");
    require(f.call("_protocol_conformsToProtocol", {derived, shared}) == 1 && f.call("_protocol_conformsToProtocol", {shared, derived}) == 0 &&
        f.call("_protocol_isEqual", {second + 64, shared}) == 1, "protocol inheritance or duplicate identity failed");
    require(f.call("_class_conformsToProtocol", {adopter, second + 64}) == 1 && f.call("_class_conformsToProtocol", {child, shared}) == 0,
        "category protocol adoption or own-list semantics failed");
    unsigned initialized{};
    static_cast<void>(f.runtime.add_native_method(adopter, "initialize", [&](auto&, auto&) { ++initialized; }, true, "v@:"));
    const auto runtime_cls = f.call("_objc_allocateClassPair", {adopter, f.string("AdopterDynamic"), 0});
    std::vector<Address> visited;
    const auto block = f.process.allocate_guest(32);
    f.engine.write64(block + 16, f.engine.register_guest_call([&](auto& s, auto&) { visited.push_back(s.x[1]); }));
    const auto enumerate = [&](Address image, Address proto, Address superclass) {
        visited.clear();
        f.call("_objc_enumerateClasses", {image, f.string("Adopter"), proto, superclass, block});
        return visited;
    };
    require(runtime_cls && enumerate(~0ULL, 0, 0).empty(), "enumerated a provider class or unfinished class pair");
    f.call("_objc_registerClassPair", {runtime_cls});
    const auto token = f.process.allocate_guest(8);
    static_cast<void>(f.process.install_function("__dyld_get_dlopen_image_header", [token](auto& s, auto&) {
        s.x[0] = s.x[0] == token ? first : 0;
    }));
    require(enumerate(first, second + 64, adopter) == std::vector<Address>{image_cls} &&
            enumerate(token, derived, root) == std::vector<Address>{image_cls} &&
            enumerate(~0ULL, derived, root) == std::vector<Address>{runtime_cls} &&
            !f.call("_class_conformsToProtocol", {image_cls, shared}) && !initialized,
            "enumeration lost inherited category protocols, crossed images, or initialized classes");
    const auto conforms = f.runtime.selector("conformsToProtocol:");
    const auto object = f.runtime.allocate(child);
    require(f.call("_objc_msgSend", {child, conforms, derived}) == 1 && f.call("_objc_msgSend", {object, conforms, shared}) == 1 &&
        f.call("_objc_msgSend", {root, conforms, shared}) == 0, "conformsToProtocol: did not walk superclasses");
    const auto name = f.call("_protocol_getName", {derived});
    const auto name_bytes = static_cast<const transmute::GuestMemory&>(f.engine).read_string(name, 1, 16);
    require(std::string(name_bytes.begin(), name_bytes.end()) == "Child" &&
        f.call("_objc_msgSend", {derived, f.runtime.selector("name")}) == name, "protocol name mismatch");
    require(f.call("_objc_retain", {derived}) == derived && f.call("_objc_msgSend", {derived, f.runtime.selector("conformsTo:"), shared}) == 1,
        "protocol objects are not immortal message receivers");
    f.call("_objc_release", {derived});
    require(f.call("_protocol_getMethodDescription", {derived, f.runtime.selector("answer"), 1, 1}) == f.runtime.selector("answer") &&
        f.call("_protocol_getMethodDescription", {derived, f.runtime.selector("answer"), 0, 1}) == 0,
        "inherited protocol method description lookup failed");
    const auto encoding = f.call("__protocol_getMethodTypeEncoding", {derived, f.runtime.selector("answer"), 1, 1});
    const auto encoding_bytes = static_cast<const transmute::GuestMemory&>(f.engine).read_string(encoding, 1, 64);
    require(encoding && std::string(encoding_bytes.begin(), encoding_bytes.end()) == "@\"NSString\"16@0:8" &&
        f.call("__protocol_getMethodTypeEncoding", {derived, f.runtime.selector("answer"), 0, 1}) == 0,
        "_protocol_getMethodTypeEncoding: the extended types, through an incorporated protocol");
    const auto count = f.process.allocate_guest(4);
    bool unavailable{}; try { f.call("_class_copyProtocolList", {adopter, count}); } catch (const std::runtime_error& error) {
        unavailable = std::string_view(error.what()).find("libSystem allocator") != std::string_view::npos; }
    require(unavailable, "protocol list copy without an allocator was not explicit");
    static_cast<void>(f.process.install_function("_malloc", [&f](auto& s, auto&) { s.x[0] = f.process.allocate_guest(s.x[0]); }));
    const auto list = f.call("_class_copyProtocolList", {adopter, count});
    require(f.engine.read32(count) == 1 && f.engine.read64(list) == derived && f.engine.read64(list + 8) == 0 &&
        f.call("_class_copyProtocolList", {child, count}) == 0 && f.engine.read32(count) == 0, "class protocol list copy failed");
    require(f.call("_class_addProtocol", {child, shared}) == 1 && f.call("_class_addProtocol", {child, shared}) == 0 &&
        f.call("_class_conformsToProtocol", {child, shared}) == 1, "dynamic protocol adoption failed");
    const std::array<Address, 1> ids{32}; f.runtime.rollback_images(ids);
    require(f.call("_objc_getProtocol", {f.string("Child")}) == 0 && f.call("_class_conformsToProtocol", {adopter, shared}) == 0 &&
        f.engine.read64(second + 16) == second + 64 && f.engine.read64(second + 440) == second + 192 && f.engine.read64(derived) == 0,
        "protocol rollback did not restore metadata");
    require(f.call("_objc_getProtocol", {f.string("Shared")}) == shared, "rollback removed an earlier image's protocol");
    require(enumerate(first, shared, adopter).empty() && enumerate(~0ULL, shared, adopter).empty(),
            "unloaded category still contributed to protocol enumeration");
    f.call("_objc_disposeClassPair", {runtime_cls});
    bool mutated{}; try { f.call("_objc_enumerationMutation", {object}); } catch (const std::runtime_error& error) {
        mutated = std::string_view(error.what()).find("AdopterChild was mutated while being enumerated") != std::string_view::npos; }
    require(mutated, "enumeration mutation was not reported");
    Address seen{}; const auto handler = f.engine.register_guest_call([&seen](auto& s, auto&) { seen = s.x[0]; });
    f.call("_objc_setEnumerationMutationHandler", {handler}); f.call("_objc_enumerationMutation", {object});
    require(seen == object, "enumeration mutation handler was not called");
    f.call("_objc_release", {object});
}
void test_future_class() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    const auto name = f.string("PendingBase"), count = f.call("_objc_getClassList", {0, 0});
    bool reenter = true;
    Address nested{};
    unsigned allocations{}, discarded{};
    static_cast<void>(f.process.install_function("_malloc", [&](auto& s, auto&) {
        ++allocations;
        const auto block = f.process.allocate_guest(s.x[0]);
        if (std::exchange(reenter, false)) nested = f.call("_objc_getFutureClass", {name});
        s.x[0] = block;
    }));
    static_cast<void>(f.process.install_function("_free", [&](auto& s, auto&) {
        ++discarded;
        f.process.release_guest(s.x[0]);
    }));
    require(f.call("_objc_getFutureClass", {f.string("NSObject")}) == root &&
            !f.call("__class_isFutureClass", {root}) && !allocations, "future lookup replaced an existing class");
    const auto future = f.call("_objc_getFutureClass", {name});
    require(future && future == nested && allocations == 2 && discarded == 1, "reentrant reservation leaked or changed identity");
    const auto pending = [&] {
        const auto bytes = f.engine.read_string(f.call("_class_getName", {future}), 1, 32);
        require(std::string(bytes.begin(), bytes.end()) == "PendingBase" && f.call("__class_isFutureClass", {future}) &&
                !f.call("_object_getClass", {future}) && !f.call("_class_getSuperclass", {future}) &&
                !f.engine.read64(future + 16) && !f.engine.read64(future + 24), "invalid unresolved class storage");
        require(f.call("_objc_getFutureClass", {f.string("PendingBase")}) == future &&
                !f.call("_objc_getClass", {name}) && !f.call("_objc_lookUpClass", {name}) &&
                !f.call("_objc_getMetaClass", {name}) && f.call("_objc_getClassList", {0, 0}) == count,
                "reservation became public before its definition");
    };
    pending();

    constexpr Address data = 0x320000000ULL, code = data + 4096, ref = code + 16, later = data + 8192;
    constexpr Address base = data + 128, child = data + 512, methods = data + 1024;
    f.engine.map_memory(data, 4096);
    f.engine.map_memory(code, 16);
    f.engine.map_memory(ref, 8);
    const auto text = [&](Address where, std::string_view value) {
        f.engine.write_bytes(where, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    };
    const auto pair = [&](Address cls, Address parent, std::string_view title) {
        const auto meta = cls + 64, ro = cls + 128, mro = cls + 208;
        text(cls + 288, title);
        f.engine.write64(cls, meta); f.engine.write64(cls + 8, parent); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, f.engine.read64(parent)); f.engine.write64(meta + 32, mro);
        f.engine.write32(ro + 4, 16); f.engine.write32(ro + 8, 16); f.engine.write64(ro + 24, cls + 288);
        f.engine.write32(mro, 1); f.engine.write32(mro + 4, 40); f.engine.write32(mro + 8, 40);
        f.engine.write64(mro + 24, cls + 288);
    };
    pair(base, root, "PendingBase"); pair(child, base, "PendingChild");
    f.engine.write64(data, child); f.engine.write64(data + 8, base); // child decoded first
    f.engine.write64(ref, base); f.engine.write64(data + 16, base); f.engine.write64(data + 24, base + 64);
    f.engine.write64(data + 32, base);
    f.engine.write64(base + 208 + 32, methods);
    text(methods + 80, "reference"); text(methods + 96, "#@:"); text(methods + 112, "answer"); text(methods + 128, "Q@:");
    f.engine.write32(methods, 24); f.engine.write32(methods + 4, 2);
    f.engine.write64(methods + 8, methods + 80); f.engine.write64(methods + 16, methods + 96); f.engine.write64(methods + 24, code);
    f.engine.write64(methods + 32, methods + 112); f.engine.write64(methods + 40, methods + 128); f.engine.write64(methods + 48, code + 8);
    f.engine.write32(code, 0x58000080); f.engine.write32(code + 4, 0xd65f03c0); // ldr x0, ref; ret
    f.engine.write32(code + 8, 0xd2800540); f.engine.write32(code + 12, 0xd65f03c0); // mov x0, #42; ret
    f.engine.set_memory_access(code, true, false, true);
    alchemy::ImageRuntimeInfo image;
    image.module_id = 43; image.header = image.begin = data; image.end = ref + 8; image.code_ranges = {{code, code + 16}};
    image.sections = {{"__DATA", "__objc_classlist", data, 16, 0}, {"__DATA", "__objc_classrefs", ref, 8, 0},
                      {"__DATA", "__objc_superrefs", data + 16, 16, 0}, {"__DATA", "__objc_nlclslist", data + 32, 8, 0}};
    const auto prepare = [&] { f.runtime.prepare_images(std::span(&image, 1)); };
    const auto restored = [&] {
        pending();
        require(f.engine.read64(ref) == base && f.engine.read64(data + 16) == base && f.engine.read64(child + 8) == base &&
                !f.runtime.find_class("PendingChild"), "rollback left a redirected class reference or superclass");
    };
    const auto rejected = [&](std::string_view reason) {
        try { prepare(); }
        catch (const std::runtime_error& error) { return std::string_view(error.what()).find(reason) != std::string_view::npos; }
        return false;
    };
    const auto flags = f.engine.read64(future + 32);
    require((flags >> 63) == 1, "future class lacks the runtime data tag");
    f.engine.write64(future + 32, 0);
    require(rejected("future class storage"), "completion accepted a damaged reservation");
    f.engine.write64(future + 32, flags);
    f.engine.write64(base + 32, (base + 128) | 2);
    require(rejected("Swift metadata"), "completion truncated a Swift class to the reserved size");
    f.engine.write64(base + 32, base + 128);
    restored();
    f.engine.write64(child + 64 + 8, root_meta); // invalid metaclass ancestry after redirection
    require(rejected("metaclass inheritance"), "future class completion bypassed metaclass validation");
    restored();
    f.engine.write64(child + 64 + 8, base + 64);
    prepare();
    require(f.call("_objc_getClass", {name}) == future && f.call("_objc_getFutureClass", {name}) == future &&
            !f.call("__class_isFutureClass", {future}) && f.call("_object_getClass", {future}) == base + 64 &&
            f.call("_class_getSuperclass", {child}) == future && f.engine.read64(child + 8) == future &&
            f.engine.read64(data + 16) == future && f.engine.read64(data + 24) == base + 64 &&
            f.call("_objc_getClassList", {0, 0}) == count + 2, "class completion changed identity or topology");
    require(f.call("_objc_msgSend", {future, f.runtime.selector("reference")}) == future &&
            f.call("_objc_msgSend", {child, f.runtime.selector("answer")}) == 42, "class reference or inherited dispatch missed the reservation");
    const auto instance = f.runtime.allocate(future);
    require(f.call("_objc_msgSend", {instance, f.runtime.selector("class")}) == future, "instance returned the static class address");
    f.call("_objc_release", {instance});

    // A subsequently loaded image still imports the static symbol address.
    f.engine.map_memory(later, 4096);
    f.engine.write64(later, base); f.engine.write64(later + 8, later + 32);
    f.engine.write64(later + 32, later + 96); f.engine.write64(later + 40, base); text(later + 96, "Later");
    alchemy::ImageRuntimeInfo consumer;
    consumer.module_id = 44; consumer.header = consumer.begin = later; consumer.end = later + 4096;
    consumer.sections = {{"__DATA", "__objc_classrefs", later, 8, 0}, {"__DATA", "__objc_catlist", later + 8, 8, 0}};
    f.runtime.prepare_images(std::span(&consumer, 1));
    require(f.engine.read64(later) == future, "later image retained a static class reference");
    const std::array<Address, 2> ids{43, 44};
    f.runtime.rollback_images(ids);
    require(f.engine.read64(later) == base, "later image rollback lost its binding");
    restored();
    prepare();
    require(f.runtime.find_class("PendingBase") == future, "reload lost the reserved class identity");
}
void test_patch_class_root() {
    Fixture f;
    constexpr Address local = 0x330000000ULL, remote = local + 0x10000, last_cell = local + 0x2000;
    for (const auto page : {local, remote, last_cell}) f.engine.map_memory(page, 4096);
    const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    const auto text = [&](Address where, std::string_view value) {
        f.engine.write_bytes(where, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size() + 1});
    };
    const auto make = [&](Address image, unsigned index, std::string_view name, Address parent,
                          std::uint32_t start, std::uint32_t size, std::string_view field, Address cell = 0) {
        const auto cls = image + 256 + index * 640, meta = cls + 64, ro = cls + 128, mro = cls + 208;
        const auto ivars = cls + 304;
        if (!cell) cell = cls + 560;
        text(cls + 400, name); text(cls + 456, field); text(cls + 520, "q");
        f.engine.write64(image + 64 + index * 8, cls);
        f.engine.write64(cls, meta); f.engine.write64(cls + 8, parent); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, f.engine.read64(parent)); f.engine.write64(meta + 32, mro);
        f.engine.write32(ro + 4, start); f.engine.write32(ro + 8, size); f.engine.write64(ro + 24, cls + 400);
        f.engine.write64(ro + 48, ivars);
        f.engine.write32(mro, 1); f.engine.write32(mro + 4, 40); f.engine.write32(mro + 8, 40);
        f.engine.write64(mro + 24, cls + 400);
        f.engine.write32(ivars, 32); f.engine.write32(ivars + 4, 1); f.engine.write64(ivars + 8, cell);
        f.engine.write64(ivars + 16, cls + 456); f.engine.write64(ivars + 24, cls + 520);
        f.engine.write32(ivars + 32, 3); f.engine.write32(ivars + 36, 8); f.engine.write32(cell, start);
        return cls;
    };
    const auto base = make(local, 0, "PatchBase", root, 8, 16, "oldField");
    const auto peer = make(local, 1, "PatchPeer", root, 8, 24, "peerField");
    const auto child = make(local, 2, "PatchChild", base, 16, 24, "childField");
    const auto leaf = make(local, 3, "PatchLeaf", child, 24, 32, "leafField", last_cell);
    const auto replacement = make(remote, 0, "PatchOther", root, 8, 40, "otherField");
    std::array<alchemy::ImageRuntimeInfo, 2> images{};
    images[0].module_id = 61; images[0].header = images[0].begin = local; images[0].end = last_cell + 4096;
    images[0].sections = {{"__DATA", "__objc_classlist", local + 64, 32, 0}};
    images[1].module_id = 62; images[1].header = images[1].begin = remote; images[1].end = remote + 4096;
    images[1].sections = {{"__DATA", "__objc_classlist", remote + 64, 8, 0}};
    f.runtime.prepare_images(images);
    const auto marker = [&](Address cls, Address number) {
        static_cast<void>(f.runtime.add_native_method(cls, "marker", [number](auto& s, auto&) { s.x[0] = number; }, false, "Q@:"));
        static_cast<void>(f.runtime.add_native_method(cls, "marker", [number](auto& s, auto&) { s.x[0] = number + 10; }, true, "Q@:"));
    };
    marker(base, 1); marker(peer, 2); marker(replacement, 3);
    const auto legacy = f.runtime.selector("legacy");
    static_cast<void>(f.runtime.add_native_method(base, "legacy", [](auto&, auto&) {}));
    unsigned retained{};
    static_cast<void>(f.runtime.add_native_method(peer, "retain", [&](auto& s, auto&) {
        ++retained;
        s.x[0] = f.process.objects().retain(s.x[0]);
    }));
    const auto ivar = [&](std::string_view name) { return f.call("_class_getInstanceVariable", {leaf, f.string(name)}); };
    const auto field = ivar("leafField"), child_field = ivar("childField");
    const auto old = f.runtime.allocate(leaf);
    require(f.runtime.send(old, "marker").x0 == 1 && f.runtime.send(leaf, "marker").x0 == 11 &&
            f.runtime.responds(old, legacy) && ivar("oldField"), "could not prime original superclass dispatch");
    f.call("_objc_retain", {old}); f.call("_objc_release", {old});
    const auto rejected = [&](Address header, Address target) {
        bool failed{};
        try { f.call("__objc_patch_root_of_class", {local, base, header, target}); }
        catch (const std::runtime_error&) { failed = true; }
        require(failed && f.engine.read64(child + 8) == base && f.call("_class_getSuperclass", {child}) == base &&
                f.engine.read32(child + 560) == 16 && f.call("_ivar_getOffset", {field}) == 24,
                "rejected root patch changed a superclass or ivar");
    };
    rejected(local, peer); // live instance
    f.call("_objc_release", {old});
    rejected(remote, peer); rejected(local, leaf); rejected(local, f.engine.read64(peer));
    f.engine.set_memory_access(last_cell, true, false, false);
    rejected(local, peer); // the last ivar cell cannot be changed
    f.engine.set_memory_access(last_cell, true, true, false);
    const auto child_meta = f.engine.read64(child), base_meta = f.engine.read64(base), peer_meta = f.engine.read64(peer);
    f.call("__objc_patch_root_of_class", {local, base, local, peer});
    require(f.engine.read64(child + 8) == peer && f.runtime.send(child, "superclass").x0 == peer &&
            f.engine.read64(child_meta + 8) == base_meta && f.runtime.send(leaf, "marker").x0 == 11,
            "instance patch changed the metaclass chain");
    require(!ivar("oldField") && ivar("peerField") && f.call("_ivar_getOffset", {child_field}) == 24 &&
            f.call("_ivar_getOffset", {field}) == 32 && f.engine.read32(last_cell) == 32 &&
            f.call("_class_getInstanceSize", {leaf}) == 40, "descendant layouts did not move together");
    const auto small = f.runtime.allocate(base);
    bool too_small{};
    try { f.call("_object_setClass", {small, leaf}); } catch (const std::runtime_error&) { too_small = true; }
    require(too_small && f.engine.read64(small) == base, "expanded layout accepted an undersized existing instance");
    f.call("_objc_release", {small});
    const auto object = f.runtime.allocate(leaf);
    require(f.runtime.send(object, "marker").x0 == 2 && !f.runtime.responds(object, legacy) &&
            f.runtime.send_super(object, child, f.runtime.selector("marker")).x0 == 2 &&
            f.call("_class_getInstanceMethod", {leaf, f.runtime.selector("marker")}) ==
                f.call("_class_getInstanceMethod", {peer, f.runtime.selector("marker")}),
            "root patch retained an old IMP or copied the defining Method");
    f.call("_objc_retain", {object});
    require(retained == 1, "root patch left optimized ownership cached");
    f.call("__objc_patch_root_of_class", {local, base_meta, local, peer_meta});
    require(f.engine.read64(child_meta + 8) == peer_meta && f.runtime.send(leaf, "marker").x0 == 12,
            "metaclass patch left a stale class method");
    f.call("_objc_release", {object}); f.call("_objc_release", {object});
    f.call("__objc_patch_root_of_class", {local, peer, remote, replacement});
    require(f.engine.read64(child + 8) == replacement && ivar("otherField"), "cross-image patch did not resolve");
    const std::array<Address, 1> remote_id{62}, local_id{61};
    f.runtime.rollback_images(remote_id);
    require(f.engine.read64(child + 8) == peer && f.call("_class_getSuperclass", {child}) == peer &&
            ivar("peerField") && !ivar("otherField"), "unload left a dangling superclass");
    f.runtime.rollback_images(local_id);
    require(f.engine.read64(child + 8) == base && f.engine.read64(child_meta + 8) == base_meta &&
            f.engine.read32(last_cell) == 24, "unload did not restore class metadata");
}
// Non-fragile ivars: a guest class compiled against an 8-byte superclass whose
// real instance size is 64 has its ivar slid past the superclass.
void test_ivar_sliding() {
    std::string log;
    Fixture f(&log); constexpr Address data = 0x300000000ULL;
    f.engine.map_memory(data, 4096);
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("SlideBase", root, 64);
    const auto base_meta = f.engine.read64(base), root_meta = f.engine.read64(base_meta);
    const auto bytes = [&](Address at, std::string_view value) {
        f.engine.write_bytes(at, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size() + 1});
    };
    bytes(data + 1024, "SlideChild"); bytes(data + 1056, "value"); bytes(data + 1072, "q");
    // The final uint32_t in the mapping has no readable or writable upper word.
    const Address cls = data + 64, meta = data + 128, ro = data + 256, meta_ro = data + 384, ivars = data + 512, offset = data + 4092;
    f.engine.write64(data, cls);                                                   // __objc_classlist
    f.engine.write64(cls, meta); f.engine.write64(cls + 8, base); f.engine.write64(cls + 32, ro);
    f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, base_meta); f.engine.write64(meta + 32, meta_ro);
    f.engine.write32(ro + 4, 8); f.engine.write32(ro + 8, 16); f.engine.write64(ro + 24, data + 1024); f.engine.write64(ro + 48, ivars);
    f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40); f.engine.write64(meta_ro + 24, data + 1024);
    f.engine.write32(ivars, 32); f.engine.write32(ivars + 4, 1);
    f.engine.write64(ivars + 8, offset); f.engine.write64(ivars + 16, data + 1056); f.engine.write64(ivars + 24, data + 1072);
    f.engine.write32(ivars + 32, 3); f.engine.write32(ivars + 36, 8);
    f.engine.write32(offset, 8);
    alchemy::ImageRuntimeInfo image; image.module_id = 41; image.begin = data; image.end = data + 4096;
    image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
    f.runtime.prepare_images(std::span(&image, 1));
    // Raw image symbols can reach the SPI before a class receives its
    // first message. Registration must preserve the metaclass verbatim.
    constexpr Address tag = 171, immediate = (1ULL << 63) | ((tag - 8) << 55) | 7;
    f.call("__objc_registerTaggedPointerClass", {tag, meta});
    require(f.call("__objc_getClassForTag", {tag}) == meta && f.call("_object_getClass", {immediate}) == meta &&
            f.engine.read64(cls + 32) == ro && f.engine.read64(meta + 32) == meta_ro,
            "tagging an image metaclass rewrote or substituted its metadata");
    // A published layout is immutable. Diagnose a rejected setter even
    // for a null layout, without dereferencing any replacement bytes.
    log.clear();
    f.call("_class_setIvarLayout", {cls, 1});
    f.call("_class_setWeakIvarLayout", {cls, 0});
    f.call("_class_setWeakIvarLayout", {meta, 0});
    require(std::count(log.begin(), log.end(), '\n') == 3 &&
            log.find("Can't set ivar layout for already-registered class 'SlideChild'") != log.npos &&
            log.find("Can't set weak ivar layout for already-registered class 'SlideChild'") != log.npos &&
            !f.call("_class_getIvarLayout", {cls}) && !f.call("_class_getWeakIvarLayout", {cls}),
            "registered class layout changed or lacked its diagnostic");
    require(f.engine.read32(offset) == 64, "ivar offset was not slid past the superclass");
    require(f.call("_class_getInstanceSize", {cls}) == 72, "slid instance size mismatch");
    const auto ivar = f.call("_class_getInstanceVariable", {cls, f.string("value")});
    require(ivar && f.call("_ivar_getOffset", {ivar}) == 64, "ivar_getOffset after sliding");
    const auto larger = f.runtime.register_native_class("SlideLarger", root, 96);
    require(f.call("_class_setSuperclass", {cls, larger}) == base, "class_setSuperclass lost previous superclass");
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        require(f.call("_objc_readClassPair", {cls, 0}) == cls, "class pair reread failed");
        require(f.engine.read32(offset) == 96 && f.call("_ivar_getOffset", {ivar}) == 96 &&
                f.call("_class_getInstanceSize", {cls}) == 104, "class pair reread did not reconcile an existing Ivar exactly once");
    }
    const std::array<Address, 1> ids{41}; f.runtime.rollback_images(ids);
    require(!f.call("__objc_getClassForTag", {tag}), "image rollback left a stale metaclass tag");
    require(f.engine.read32(offset) == 8, "rollback did not restore the ivar offset");
    // The Swift version of this class has a placeholder field offset at
    // image load. Only the initializer can publish its completed layout.
    const auto code = data + 4096;
    f.engine.map_memory(code, 4096);
    f.engine.write32(code, 0xd65f03c0U); // ret
    f.engine.set_memory_access(code, true, false, true);
    image.header = data; image.end = code + 4096; image.code_ranges = {{code, code + 4096}};
    f.engine.write64(cls + 8, base); f.engine.write64(meta + 8, base_meta);
    f.engine.write64(cls + 32, ro | 2);
    f.engine.write32(ro, 0x40); f.engine.write64(ro + 72, code);
    f.engine.write32(offset, UINT32_MAX);
    f.runtime.prepare_images(std::span(&image, 1));
    f.process.publish_image(image);
    f.engine.write32(ro + 4, 64); f.engine.write32(ro + 8, 72); f.engine.write32(offset, 64);
    require(f.call("__objc_realizeClassFromSwift", {cls, cls}) == cls, "Swift layout publication failed");
    const auto field = f.call("_class_getInstanceVariable", {cls, f.string("value")});
    require(field && f.call("_ivar_getOffset", {field}) == 64 &&
            f.call("_class_getInstanceSize", {cls}) == 72, "Swift field missing from completed class");
    const auto published = f.engine.read64(cls + 32) & ~7ULL;
    require((f.engine.read32(published) & 0x80000000U) && f.engine.read32(ro) == 0x40,
            "Swift realization modified a shared metadata template");
    f.runtime.rollback_images(ids);
    require(f.engine.read64(cls + 32) == (ro | 2), "Swift realization rollback lost class data");
    f.engine.write64(cls + 32, ro); f.engine.write32(ro, 0);
    // Runtime-supplied class metadata can describe the size contributed
    // by the subclass while storing its final, absolute ivar offset.
    f.engine.write64(cls + 8, base); f.engine.write64(meta + 8, base_meta);
    f.engine.write32(ro + 4, 0); f.engine.write32(ro + 8, 8);
    f.engine.write32(offset, 64);
    require(f.call("_objc_readClassPair", {cls, 0}) == cls && f.engine.read32(offset) == 64 &&
            f.call("_class_getInstanceSize", {cls}) == 72, "absolute runtime ivar offset slid twice");
    const auto duplicate = data + 768;
    f.engine.copy_bytes(duplicate, cls, 40);
    require(f.call("_objc_readClassPair", {duplicate, 0}) == duplicate && f.runtime.find_class("SlideChild") == cls &&
            f.call("_object_getClass", {duplicate}) == meta && f.call("_class_getSuperclass", {duplicate}) == base,
            "duplicate class pair replaced its original class or metaclass");
    f.call("_objc_disposeClassPair", {cls});
    require(f.runtime.find_class("SlideChild") == duplicate &&
            f.call("_objc_getMetaClass", {f.string("SlideChild")}) == meta &&
            f.call("_class_isMetaClass", {meta}), "disposal invalidated the surviving class's metaclass");
    f.call("_objc_disposeClassPair", {duplicate});
    require(!f.runtime.find_class("SlideChild"), "disposed duplicate remained registered");
}
void test_swift_class_copies(Address kind) {
    Fixture f;
    alchemy::DarwinServices services(f.process);
    const auto size_of = f.process.resolve("/usr/lib/libSystem.B.dylib", "_malloc_size")->address;
    const auto storage_size = [&](Address record) { return f.engine.invoke_callback(size_of, record - 16); };
    constexpr Address data = 0x360000000ULL, code = data + 4096;
    constexpr Address parent = data + 128, meta = data + 256, ro = data + 384, meta_ro = data + 512;
    const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    f.engine.map_memory(data, 4096);
    f.engine.write64(data, parent);
    f.engine.write64(parent, meta); f.engine.write64(parent + 8, root); f.engine.write64(parent + 32, ro | kind);
    f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, root_meta); f.engine.write64(meta + 32, meta_ro);
    f.engine.write32(ro + 4, 8); f.engine.write32(ro + 8, 16);
    f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
    f.engine.write64(ro + 24, data + 640); f.engine.write64(meta_ro + 24, data + 640);
    constexpr char name[] = "SwiftParent";
    f.engine.write_bytes(data + 640, {reinterpret_cast<const std::uint8_t*>(name), sizeof(name)});
    // The address point is 16 bytes into the Swift allocation. Preserve a
    // prefix word and a suffix word but clear the nominal type descriptor.
    f.engine.write64(parent - 8, 0x1234); f.engine.write64(parent + 72, 0x5678);
    f.engine.write32(parent + 56, 112); f.engine.write32(parent + 60, 16); f.engine.write64(parent + 64, 0x99);
    alchemy::ImageRuntimeInfo image;
    image.module_id = 71; image.begin = data; image.end = code;
    image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
    f.runtime.prepare_images(std::span(&image, 1));
    const auto allocate = [&](Address base, const char* title) {
        return f.call("_objc_allocateClassPair", {base, f.string(title), 16});
    };
    // Fail the second allocation to exercise rollback of an unpublished pair.
    const auto allocator = f.process.allocate_runtime_block;
    Address abandoned{};
    f.process.allocate_runtime_block = [&](Address bytes) -> alchemy::ProcessContext::RuntimeStorage {
        if (abandoned) return {};
        auto block = allocator(bytes);
        abandoned = block->base;
        return block;
    };
    require(!allocate(parent, "SwiftChild") && abandoned && !f.engine.invoke_callback(size_of, abandoned),
            "partial Swift pair survived a metaclass allocation failure");
    f.process.allocate_runtime_block = allocator;
    const auto child = allocate(parent, "SwiftChild");
    const auto child_meta = f.engine.read64(child);
    require(storage_size(child) == 128 && storage_size(child_meta) == 128 && !f.engine.invoke_callback(size_of, child),
            "Swift metadata should be allocated at its prefix, including the indexed bytes");
    require(child && !f.engine.read64(child + 64) && f.engine.read64(child - 8) == 0x1234 &&
            f.engine.read64(child + 72) == 0x5678 && (f.engine.read64(child + 32) & 3) == kind,
            "Swift metadata was not inherited without a handler");
    require(f.call("__class_isSwift", {parent}) == (kind == 2) && f.call("__class_isSwift", {child}) == (kind == 2) &&
            !f.call("__class_isFutureClass", {child}), "stable and legacy Swift class flags were confused");
    require(!allocate(child, "Premature"), "used an unregistered superclass");
    f.call("_objc_registerClassPair", {child});
    // The first handler belongs to a separately unloadable image. It writes
    // the old class into the new class's Swift suffix for the next handler.
    f.engine.map_memory(code, 4096);
    f.engine.write32(code, 0xf9002820U); // str x0, [x1, #80]
    f.engine.write32(code + 4, 0xd65f03c0U); // ret
    f.engine.set_memory_access(code, true, false, true);
    alchemy::ImageRuntimeInfo plugin;
    plugin.module_id = 72; plugin.header = code; plugin.begin = code; plugin.end = code + 4096;
    plugin.code_ranges = {{code, code + 8}};
    f.runtime.prepare_images(std::span(&plugin, 1)); f.process.publish_image(plugin);
    f.call("__objc_setClassCopyFixupHandler", {code});
    std::vector<Address> seen;
    Address expected = child;
    const auto hook = f.engine.register_guest_call([&](auto& s, auto& m) {
        const auto copy = s.x[1];
        require(s.x[0] == expected && !m.read64(copy) && !m.read64(copy + 32) &&
                m.read64(copy + 80) == child && m.read64(copy - 8) == 0x1234,
                "wrong fixup order, source or unpublished class layout");
        require(f.call("_class_getSuperclass", {expected}) != 0, "could not reenter class lookup");
        seen.push_back(copy);
    });
    f.call("__objc_setClassCopyFixupHandler", {hook});
    const auto ordinary = allocate(root, "Ordinary");
    require(ordinary && seen.empty(), "ordinary Objective-C class invoked Swift handlers");
    const auto leaf = allocate(child, "SwiftLeaf"), leaf_meta = f.engine.read64(leaf);
    require(seen == std::vector<Address>{leaf, leaf_meta}, "fixups missed or reordered a class pair");
    for (const auto record : {leaf, leaf_meta}) {
        const auto indexed = f.call("_object_getIndexedIvars", {record});
        require(indexed == record + 96 && !f.engine.read64(indexed) && !f.engine.read64(indexed + 8),
                "indexed bytes overlap the Swift suffix");
    }
    f.call("_objc_registerClassPair", {leaf});
    f.runtime.rollback_images(std::span(&plugin.module_id, 1));
    f.engine.unmap_memory(code);
    expected = leaf;
    const auto duplicate = f.call("_objc_duplicateClass", {leaf, f.string("SwiftMirror"), 16});
    require(duplicate && seen == std::vector<Address>{leaf, leaf_meta, duplicate} &&
            f.engine.read64(duplicate) == leaf_meta && f.call("_object_getIndexedIvars", {duplicate}) == duplicate + 96,
            "duplicate must copy only the class and share its metaclass");
    f.engine.write32(leaf + 56, 64);
    bool malformed = false;
    try { static_cast<void>(allocate(leaf, "InvalidCopy")); }
    catch (const std::runtime_error&) { malformed = true; }
    require(malformed && seen.size() == 3 && !f.runtime.find_class("InvalidCopy"), "invalid Swift extent was copied");
    f.engine.write32(leaf + 56, 112);
    require(storage_size(duplicate) == 128, "duplicated Swift class has no malloc allocation");
    f.call("_objc_disposeClassPair", {duplicate});
    require(!storage_size(duplicate) && storage_size(leaf_meta) == 128, "duplicate disposed its shared metaclass");
    const auto dispose = f.engine.register_guest_call([&](auto& s, auto&) {
        f.call("_objc_disposeClassPair", {s.x[0]});
        require(storage_size(leaf) == 128, "reentrant fixup lost its source allocation");
    });
    f.call("__objc_setClassCopyFixupHandler", {dispose});
    require(!allocate(leaf, "Interrupted") && !f.runtime.find_class("Interrupted") &&
            !f.runtime.find_class("SwiftLeaf"), "fixup published a subclass after losing its parent");
    require(!storage_size(leaf) && !storage_size(leaf_meta) && !storage_size(seen.back()),
            "interrupted Swift fixup leaked the source or unpublished pair");
    f.call("_objc_disposeClassPair", {child});
    require(!storage_size(child) && !storage_size(child_meta), "disposed Swift metadata still belongs to malloc");
}
void test_sync_diagnostics() {
    const Option errors{"OBJC_DEBUG_SYNC_ERRORS"}, nil_sync{"OBJC_DEBUG_NIL_SYNC"}, halt{"OBJC_DEBUG_DONT_CRASH"};
    errors.set("Fault");
    nil_sync.set("wArN");
    halt.set("ON");
    std::string log;
    {
        Fixture f(&log);
        static_cast<void>(f.process.install_function("_getpid", [](auto& s, auto&) { s.x[0] = 123; }));
        // Settings are read when this runtime starts. Later environment
        // changes must only affect subsequent guests.
        errors.set("hAlT");
        nil_sync.set("off");
        for (int i = 0; i != 10; ++i)
            require(f.call("_objc_sync_exit", {0x1234}) == UINT64_MAX, "sync error was hidden");
        require(log.starts_with("objc[123]: objc_sync_exit(0x1234) returned error -1\n") &&
                std::count(log.begin(), log.end(), '\n') == 10, "missing or duplicated sync diagnostics");
        log.clear();
        require(f.call("_objc_sync_enter", {0}) == 0 && f.call("_objc_sync_try_enter", {0}) == 1 &&
                f.call("_objc_sync_exit", {0}) == 0 && std::count(log.begin(), log.end(), '\n') == 2 &&
                log.find("NIL SYNC DEBUG") != log.npos, "nil synchronization diagnostics");
    }
    log.clear();
    Fixture f(&log);
    static_cast<void>(f.process.install_function("_getpid", [](auto& s, auto&) { s.x[0] = 321; }));
    require(f.call("_objc_sync_enter", {0}) == 0 && log.empty(), "disabled nil synchronization warning");
    bool stopped = false;
    try { static_cast<void>(f.call("_objc_sync_exit", {0x4321})); }
    catch (const std::runtime_error& error) {
        stopped = std::string_view(error.what()).find("objc_sync_exit") != std::string_view::npos;
    }
    require(stopped && log == "objc[321]: objc_sync_exit(0x4321) returned error -1\nobjc[321]: HALTED\n",
            "fatal synchronization must halt only the guest");
}

void test_custom_method_diagnostics() {
    const Option rr{"OBJC_PRINT_CUSTOM_RR"}, awz{"OBJC_PRINT_CUSTOM_AWZ"}, core{"OBJC_PRINT_CUSTOM_CORE"};
    rr.set("YES"); awz.set("YES"); core.set("YES");
    {
        std::string log;
        Fixture f(&log);
        static_cast<void>(f.process.install_function("_getpid", [](auto& s, auto&) { s.x[0] = 123; }));
        const auto root = f.runtime.find_class("NSObject");
        const auto replacement = f.engine.register_guest_call([](auto&, auto&) {});
        const auto replace = [&](bool meta, const char* name) {
            const auto m = f.call(meta ? "_class_getClassMethod" : "_class_getInstanceMethod", {root, f.runtime.selector(name)});
            require(f.call("_method_setImplementation", {m, replacement}), "missing root method for diagnostic");
        };
        replace(true, "allocWithZone:");
        replace(false, "release");
        replace(true, "new");
        replace(true, "self");
        replace(false, "self");
        require(log.empty(), "custom methods reported before initialization");
        f.call("_objc_msgSend", {root, f.runtime.selector("class")});
        require(log.find("objc[123]: CUSTOM AWZ: NSObject (meta)\n") != log.npos &&
                log.find("objc[123]: CUSTOM RR: NSObject\n") != log.npos &&
                log.find("objc[123]: CUSTOM Core: NSObject\n") != log.npos &&
                log.find("objc[123]: CUSTOM Core: NSObject (meta)\n") != log.npos &&
                std::count(log.begin(), log.end(), '\n') == 4, "expected one record per custom method group and owner");
        log.clear();
        replace(true, "self");
        f.call("__objc_flush_caches", {root});
        require(log.empty(), "repeated swizzle or cache flush repeated the transition");
        const auto child = f.runtime.register_native_class("LateChild", root);
        f.call("_objc_msgSend", {child, f.runtime.selector("class")});
        require(log.find("CUSTOM AWZ: LateChild (meta) (inherited)\n") != log.npos &&
                log.find("CUSTOM RR: LateChild (inherited)\n") != log.npos &&
                std::count(log.begin(), log.end(), '\n') == 4, "late subclass did not report inherited groups");
    }

    rr.set("NO"); awz.set("NO"); core.set("on");
    {
        std::string log;
        Fixture f(&log);
        const auto root = f.runtime.find_class("NSObject");
        const auto base = f.runtime.register_native_class("EarlyBase", root);
        const auto child = f.runtime.register_native_class("EarlyChild", base);
        for (const auto* name : {"allowsWeakReference", "retainWeakReference", "isKindOfClass:"}) {
            const auto sel = f.runtime.selector(name);
            const auto instance = f.call("_class_getInstanceMethod", {root, sel});
            const auto meta = f.call("_class_getClassMethod", {root, sel});
            require(instance && meta && instance != meta, "class method fell through to the root instance method");
        }
        unsigned calls{};
        const auto counter = f.engine.register_guest_call([&](auto&, auto&) { ++calls; });
        const auto raw = [&](bool meta, const char* name) {
            const auto method = f.call(meta ? "_class_getClassMethod" : "_class_getInstanceMethod", {root, f.runtime.selector(name)});
            require(f.call("__method_setImplementationRawUnsafe", {method, counter}), "raw method write failed");
        };
        raw(false, "self"); raw(true, "new"); raw(false, "retain");
        raw(false, "isKindOfClass:"); raw(false, "respondsToSelector:");
        const auto object = f.runtime.allocate(child);
        f.call("__objc_flush_caches", {root});
        f.call("_objc_opt_self", {object});
        const auto fresh = f.call("_objc_opt_new", {child});
        require(f.call("_objc_opt_isKindOfClass", {object, base}) == 1 &&
                !f.call("_objc_opt_isKindOfClass", {object, f.engine.read64(base)}) &&
                f.call("_objc_opt_respondsToSelector", {object, f.runtime.selector("class")}) == 1 &&
                !f.call("_objc_opt_respondsToSelector", {object, 0}), "raw writes bypassed default Core queries");
        require(f.call("_objc_msgSend", {child, f.runtime.selector("allowsWeakReference")}) == 1 &&
                f.call("_objc_msgSend", {child, f.runtime.selector("retainWeakReference")}) == 1,
                "class objects rejected weak references");
        require(fresh && fresh != child && !calls && log.empty(), "raw writes changed Core state");
        f.call("_objc_release", {fresh});
        const auto replacement = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 1; });
        const auto add = [&](Address target, const char* name, const char* types) {
            require(f.call("_class_addMethod", {target, f.runtime.selector(name), replacement, f.string(types)}), "failed to add override");
        };
        add(base, "_tryRetain", "B@:");
        f.call("_objc_retain", {object});
        require(calls == 1 && log.empty(), "weak override failed to affect RR dispatch or ignored the print switch");
        add(base, "respondsToSelector:", "B@::");
        add(f.engine.read64(base), "respondsToSelector:", "B@::");
        f.call("_objc_opt_self", {object});
        f.call("_objc_opt_new", {child});
        f.call("_objc_opt_isKindOfClass", {object, base});
        require(f.call("_objc_opt_respondsToSelector", {object, 0}) == 1 &&
                calls == 4 && log.find("CUSTOM Core: EarlyBase\n") != log.npos &&
                log.find("CUSTOM Core: EarlyChild (meta) (inherited)\n") != log.npos &&
                std::count(log.begin(), log.end(), '\n') == 4, "Core overrides did not reach initialized subclasses");
        f.call("_objc_release", {object});
    }
}
void test_optimized_class_lookup() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto base = f.runtime.register_native_class("CoreBase", root);
    const auto child = f.runtime.register_native_class("CoreChild", base);
    const auto object = f.runtime.allocate(child), sel = f.runtime.selector("class");
    const auto class_method = f.call("_class_getClassMethod", {root, sel});
    const auto instance_method = f.call("_class_getInstanceMethod", {root, sel});
    const auto meta = f.engine.read64(child);
    require(!f.call("_objc_opt_class", {0}) && f.call("_objc_opt_class", {child}) == child &&
            f.call("_objc_opt_class", {object}) == child, "default class lookup failed");
    const auto supplied = f.runtime.selector("dynamicallySupplied");
    const auto answer = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 17; });
    const auto types = f.string("Q@:");
    unsigned resolutions{};
    static_cast<void>(f.runtime.add_native_method(child, "resolveInstanceMethod:", [&](auto& s, auto&) {
        require(s.x[0] == child && s.x[2] == supplied, "Core query used the wrong resolver");
        ++resolutions;
        s.x[0] = f.call("_class_addMethod", {child, supplied, answer, types});
    }, true, "B@::"));
    require(f.call("_objc_opt_respondsToSelector", {object, supplied}) &&
            f.call("_objc_msgSend", {object, supplied}) == 17 && resolutions == 1, "Core query skipped resolution");
    unsigned calls{};
    const auto replacement = f.engine.register_guest_call([&](auto& s, auto&) {
        ++calls;
        s.x[0] = root;
    });
    f.call("__method_setImplementationRawUnsafe", {class_method, replacement});
    f.call("__method_setImplementationRawUnsafe", {instance_method, replacement});
    f.call("__objc_flush_caches", {root});
    require(f.call("_class_getMethodImplementation", {meta, sel}) == replacement &&
            f.call("_objc_msgSend", {child, sel}) == root && f.call("_objc_msgSend", {object, sel}) == root &&
            calls == 2, "explicit messages missed a raw class replacement");
    require(f.call("_objc_opt_class", {child}) == child && f.call("_objc_opt_class", {object}) == child &&
            calls == 2, "raw method writes disabled default Core behavior");
    const auto fresh = f.runtime.register_native_class("CoreFresh", root);
    require(f.call("_objc_opt_class", {fresh}) == root && f.call("_objc_opt_class", {fresh}) == fresh &&
            calls == 3, "the first class query skipped initialization and dispatch");

    // A real override of another Core method on the superclass changes
    // instance dispatch without changing the metaclass's default behavior.
    require(f.call("_class_addMethod", {base, f.runtime.selector("self"), replacement, f.string("@@:")}) &&
            f.call("_objc_opt_class", {object}) == root && f.call("_objc_opt_class", {child}) == child &&
            calls == 4, "inherited Core override did not invalidate the correct cache");
    const auto custom = f.engine.register_guest_call([base](auto& s, auto&) { s.x[0] = base; });
    require(f.call("_method_setImplementation", {class_method, custom}) == replacement &&
            f.call("_objc_opt_class", {child}) == base, "normal class replacement bypassed");
    require(f.call("_class_addMethod", {child, sel, custom, f.string("#@:")}) &&
            f.call("_objc_opt_class", {object}) == base, "app override of -class bypassed");
    const auto only_here = f.runtime.selector("onlyHere");
    require(f.call("_class_addMethod", {child, only_here, custom, f.string("@@:")}) &&
            !f.call("_objc_opt_respondsToSelector", {object, only_here}) &&
            !f.call("_objc_opt_isKindOfClass", {object, child}) && f.call("_objc_opt_isKindOfClass", {object, base}) &&
            f.call("_objc_opt_isKindOfClass", {child, meta}), "Core queries ignored the class or metaclass dispatch origin");
    f.call("_objc_release", {object});
}
void test_fork_class_state() {
    unsigned initialized{};
    const auto setup = [&](Fixture& f) {
        f.process.objc_runtime_only = true;
        const auto cls = f.runtime.register_native_class("ForkFixture", f.runtime.find_class("NSObject"));
        static_cast<void>(f.runtime.add_native_method(cls, "initialize", [&](auto&, auto&) { ++initialized; }, true, "v@:"));
        f.runtime.prepare_process_fork();
        return cls;
    };
    alchemy::ObjcRuntime::ForkState state;
    {
        Fixture f;
        const auto cls = setup(f);
        require(f.runtime.send(cls, "class").x0 == cls && initialized == 1, "parent did not initialize the class");
        require(f.runtime.capture_process_fork(state) && !state.classes.empty(), "class state was not captured");
        f.call("__objc_flush_caches", {0});
        require(f.runtime.capture_process_fork(state) && f.runtime.send(cls, "class").x0 == cls && initialized == 1,
                "pure cache invalidation changed the fork layout");
        alchemy::ObjcRuntime::ForkState invalid;
        std::string refusal;
        const auto object = f.call("_class_createInstance", {cls, 0});
        require(object && !f.runtime.capture_process_fork(invalid, &refusal) &&
                refusal.starts_with("live object count changed from "), "live object not diagnosed at fork");
        f.call("_objc_release", {object});
        static_cast<void>(f.runtime.selector("addedAfterBinding"));
        require(!f.runtime.capture_process_fork(invalid, &refusal) &&
                refusal.starts_with("selector count changed from "), "new selector not diagnosed at fork");
    }
    // These operations don't change the number of classes, protocols
    // or selectors. They still change what
    // the same guest code would see in a freshly bound child.
    const auto rejects_change = [](auto change, const char* message) {
        Fixture f;
        const auto root = f.runtime.find_class("NSObject");
        f.process.objc_runtime_only = true;
        f.runtime.prepare_process_fork();
        alchemy::ObjcRuntime::ForkState snapshot;
        require(f.runtime.capture_process_fork(snapshot), "unmodified runtime refused class snapshot");
        change(f, root);
        require(!f.runtime.capture_process_fork(snapshot), message);
    };
    rejects_change([](Fixture& guest, Address root) {
        guest.call("_class_setVersion", {root, 87});
        require(guest.call("_class_getVersion", {root}) == 87, "class version not set");
    }, "class version lost across fork");
    rejects_change([](Fixture& guest, Address root) {
        const auto method = guest.call("_class_getClassMethod", {root, guest.runtime.selector("class")});
        const auto other = guest.call("_class_getClassMethod", {root, guest.runtime.selector("alloc")});
        const auto imp = guest.call("_method_getImplementation", {other});
        require(method && imp && guest.call("__method_setImplementationRawUnsafe", {method, imp}) != imp,
                "expected distinct raw IMPs");
    }, "raw method change lost across fork");
    rejects_change([](Fixture& guest, Address root) {
        const auto method = guest.call("_class_getClassMethod", {root, guest.runtime.selector("class")});
        const auto other = guest.call("_class_getClassMethod", {root, guest.runtime.selector("alloc")});
        const auto imp = guest.call("_method_getImplementation", {other});
        require(method && imp && guest.call("_method_setImplementation", {method, imp}) != imp,
                "expected distinct replacement IMPs");
        guest.call("__objc_flush_caches", {root});
    }, "cache flush hid a method change across fork");
    rejects_change([](Fixture& guest, Address root) {
        guest.call("__objc_registerTaggedPointerClass", {135, root});
        require(guest.call("__objc_getClassForTag", {135}) == root, "tag not registered");
    }, "tag class lost across fork");
    Fixture f;
    const auto cls = setup(f);
    // Model a provider taking a recursive monitor in the child before
    // restore. Even the surviving thread starts with fresh monitors.
    require(!f.call("_objc_sync_enter", {cls}) && !f.call("_objc_sync_enter", {cls}),
            "could not prepare a recursive monitor before restore");
    auto invalid = state;
    invalid.layout ^= 1;
    bool rejected{};
    try { f.runtime.restore_process_fork(invalid); } catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "mismatched Objective-C layout accepted at fork");
    require(!f.call("_objc_sync_exit", {cls}), "invalid fork layout changed monitor ownership");
    f.runtime.restore_process_fork(state);
    require(f.call("_objc_sync_exit", {cls}) == UINT64_MAX && f.call("_objc_sync_try_enter", {cls}) &&
            !f.call("_objc_sync_exit", {cls}), "child retained synchronization state after restore");
    require(f.runtime.send(cls, "class").x0 == cls && initialized == 1, "child repeated +initialize");
}
void test_fork_added_methods() {
    using Snapshot = alchemy::ObjcRuntime::ForkState;
    constexpr Address data = 0x300000000ULL, code = data + 4096;
    constexpr Address cls = data + 64, meta = data + 128, ro = data + 256, meta_ro = data + 384;
    const auto setup = [](Fixture& f) {
        const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
        f.engine.map_memory(data, 4096);
        f.engine.map_memory(code, 4096);
        f.engine.write32(code, 0x52800540); f.engine.write32(code + 4, 0xd65f03c0); // mov w0, #42; ret
        f.engine.write32(code + 8, 0x528004a0); f.engine.write32(code + 12, 0xd65f03c0); // mov w0, #37; ret
        f.engine.set_memory_access(code, true, false, true);
        constexpr char name[] = "ForkMethods";
        f.engine.write_bytes(data + 512, {reinterpret_cast<const std::uint8_t*>(name), sizeof(name)});
        f.engine.write64(data, cls);
        f.engine.write64(cls, meta); f.engine.write64(cls + 8, root); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, root_meta); f.engine.write64(meta + 32, meta_ro);
        f.engine.write32(ro + 4, 16); f.engine.write32(ro + 8, 16); f.engine.write64(ro + 24, data + 512);
        f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
        f.engine.write64(meta_ro + 24, data + 512);
        alchemy::ImageRuntimeInfo image;
        image.name = "ForkMethods"; image.module_id = 1; image.header = image.begin = data; image.end = code + 4096;
        image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
        image.code_ranges = {{code, code + 16}};
        f.runtime.prepare_images(std::span(&image, 1));
        f.process.publish_image(image);
        static_cast<void>(f.runtime.selector("forkAnswer"));
        f.process.objc_runtime_only = true;
        f.runtime.prepare_process_fork();
    };
    Snapshot first, second;
    Address answer{}, descriptor{}, types{};
    {
        Fixture f; setup(f); f.runtime.initialize_image(1);
        answer = f.runtime.selector("forkAnswer");
        const auto empty = f.string("");
        require(f.call("_class_addMethod", {cls, answer, code, empty}) &&
                !f.call("_class_addMethod", {cls, answer, code + 8, empty}), "duplicate method changed the registration");
        descriptor = f.call("_class_getInstanceMethod", {cls, answer});
        types = f.call("_method_getTypeEncoding", {descriptor});
        transmute::GuestMemory& memory = f.engine;
        require(types && types != empty && !memory.read8(types), "empty encoding was not interned");
        require(f.call("_class_addMethod", {meta, answer, code + 8, empty}) &&
                f.call("_objc_msgSend", {cls, answer}) == 37, "static metaclass method not callable");
        require(f.runtime.capture_process_fork(first) && first.methods.size() == 2, "static method additions refused");
        std::string refusal;
        f.engine.set_memory_access(code, true, true, true);
        require(!f.runtime.capture_process_fork(second, &refusal) && refusal.starts_with("added method no longer targets"),
                "writable code not diagnosed at fork");
        f.engine.set_memory_access(code, true, false, true);
        require(f.runtime.capture_process_fork(second, &refusal) && refusal.empty(),
                "successful fork capture retained a stale refusal");
        for (const auto offset : {0, 8, 16}) {
            const auto saved = f.engine.read64(descriptor + offset);
            f.engine.write64(descriptor + offset, 0);
            require(!f.runtime.capture_process_fork(second, &refusal) && refusal == "added method descriptor changed",
                    "direct Method edit not diagnosed at fork");
            f.engine.write64(descriptor + offset, saved);
        }
        memory.write8(types, 'x');
        require(!f.runtime.capture_process_fork(second, &refusal) && refusal == "added method encoding changed",
                "changed encoding not diagnosed at fork");
    }
    {
        Fixture f; setup(f);
        const auto reject = [&](auto change) {
            auto invalid = first;
            change(invalid.methods.back());
            bool refused{};
            try { f.runtime.restore_process_fork(invalid); } catch (const std::runtime_error&) { refused = true; }
            require(refused, "invalid static method snapshot accepted");
        };
        reject([](auto& method) { method.descriptor += 8; });
        reject([](auto& method) { method.types = 0; });
        reject([](auto& method) { method.selector = 0; });
        reject([](auto& method) { ++method.implementation; });
        reject([](auto& method) { method.implementation = code + 16; }); // mapped but outside image code
        reject([&](auto& method) { method.owner = f.runtime.find_class("NSObject"); });
        reject([&](auto& method) { method = first.methods.front(); });
        reject([](auto& method) { method.encoding.resize(Snapshot::max_encoding + 1, 'x'); });
        f.runtime.restore_process_fork(first);
        require(f.call("_class_getInstanceMethod", {cls, answer}) == descriptor &&
                f.call("_method_getTypeEncoding", {descriptor}) == types &&
                f.call("_method_getImplementation", {descriptor}) == code &&
                f.call("_objc_msgSend", {cls, answer}) == 37, "child lost a Method, its type or its IMP");
        const auto hash = f.runtime.selector("hash");
        require(f.call("_class_addMethod", {cls, hash, code + 8, f.string("Q@:")}) &&
                f.runtime.capture_process_fork(second) && second.methods.size() == 3,
                "child could not extend and re-snapshot the method table");
        require(f.call("_method_setImplementation", {descriptor, code + 8}) == code &&
                !f.runtime.capture_process_fork(first), "later swizzle escaped the fork guard");
    }
    {
        Fixture f; setup(f); f.runtime.restore_process_fork(second);
        const auto instance = f.runtime.allocate(cls);
        require(f.call("_objc_msgSend", {instance, answer}) == 42 &&
                f.call("_objc_msgSend", {instance, f.runtime.selector("hash")}) == 37,
                "grandchild lost an added or inherited method override");
        f.call("_objc_release", {instance});
    }
    {
        Fixture f; setup(f); f.runtime.initialize_image(1);
        const auto callback = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 77; });
        require(f.call("_class_addMethod", {cls, answer, callback, 0}) && !f.runtime.capture_process_fork(first),
                "host callback was accepted as an image IMP");
    }
}
void test_fork_inside_initializer(bool link_unwinder) {
    using Snapshot = alchemy::ObjcRuntime::ForkState;
    using Thread = alchemy::ThreadContext;
    constexpr Address data = 0x300000000ULL, code = data + 4096;
    constexpr Address cls = data + 64, meta = data + 128, ro = data + 192, meta_ro = data + 272, methods = data + 352;
    Snapshot snapshot, before_initialization;
    Address saved_sp{}, saved_pc{};
    std::vector<std::uint8_t> stack;
    unsigned calls{};
    const auto setup = [&](Fixture& f, bool extra_metadata = false) {
        const auto thread = f.process.current_thread();
        thread->pthread_storage = f.process.allocate_guest(Thread::pthread_storage_size);
        const auto checkpoint = f.engine.register_guest_call([&, extra_metadata](auto& s, auto& memory) {
            ++calls;
            require(s.x[0] == cls && s.x[1] == f.runtime.selector("initialize"), "initializer received the pending message");
            if (extra_metadata) {
                Snapshot invalid;
                std::string refusal;
                require(!f.runtime.capture_process_fork(invalid, &refusal) &&
                        refusal.starts_with("unresumable initialization of class "),
                        "accepted a second Objective-C image during initialization");
                return;
            }
            require(f.runtime.capture_process_fork(snapshot) && snapshot.initializer, "guest initializer was not resumable");
            const auto frame = snapshot.initializer->frame;
            saved_sp = s.sp;
            saved_pc = s.x[30];
            stack.resize(frame + 224 + 16 - saved_sp); // original caller, dispatcher and the initializer
            memory.read_bytes(saved_sp, stack);
            const auto resume = memory.read64(frame + 216);
            memory.write64(frame + 216, 0);
            Snapshot invalid;
            std::string refusal;
            require(!f.runtime.capture_process_fork(invalid, &refusal) && refusal == "invalid guest initializer continuation",
                    "modified initializer return address not diagnosed at fork");
            memory.write64(frame + 216, resume);
            const auto current = f.process.current_thread();
            const std::array<std::uint64_t, 1> wrong_roster{current->identity + 1};
            require(!f.runtime.capture_process_fork(invalid, &refusal, wrong_roster) &&
                    refusal == "initializer outside the parked pthread roster", "unregistered initializer crossed fork");
            Thread::PriorityScope nested(*current);
            require(!f.runtime.capture_process_fork(invalid, &refusal) && refusal == "initializer owner or nesting changed",
                    "nested host priority scope crossed an initializer fork");
        });
        f.engine.map_memory(data, 4096);
        f.engine.map_memory(code, 4096);
        // A guest caller passes its argument in x2 and objc_msgSend in x3.
        // +initialize calls the checkpoint, then returns to the guest stub.
        const std::array<std::uint32_t, 16> words{
            0xa9bf7bfd, 0xd63f0060, 0xa8c17bfd, 0xd65f03c0, // save FP/LR, blr x3, restore, ret
            0xa9bf7bfd, 0x580000b0, 0xd63f0200, 0xa8c17bfd, // save FP/LR, ldr x16, blr x16, restore
            0xd65f03c0, 0xd503201f, 0, 0,                   // ret, nop, checkpoint literal
            0x91000440, 0xd65f03c0,                         // +answer: returns x2 + 1
            0x9100001f, 0xd61f0020                          // resume with saved SP and PC
        };
        for (std::size_t i = 0; i < words.size(); ++i) f.engine.write32(code + 4 * i, words[i]);
        f.engine.write64(code + 40, checkpoint);
        f.engine.set_memory_access(code, true, false, true);
        const auto string = [&](Address offset, std::string_view value) {
            f.engine.write_bytes(data + offset, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
            return data + offset;
        };
        f.engine.write64(data, cls);
        f.engine.write64(cls, meta); f.engine.write64(cls + 32, ro);
        f.engine.write64(meta, meta); f.engine.write64(meta + 8, cls); f.engine.write64(meta + 32, meta_ro);
        f.engine.write32(ro, 2); f.engine.write32(ro + 8, 8); f.engine.write64(ro + 24, string(512, "ForkRoot"));
        f.engine.write32(meta_ro, 3); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
        f.engine.write64(meta_ro + 24, data + 512); f.engine.write64(meta_ro + 32, methods);
        f.engine.write32(methods, 24); f.engine.write32(methods + 4, 2);
        f.engine.write64(methods + 8, string(544, "initialize")); f.engine.write64(methods + 16, string(560, "v@:"));
        f.engine.write64(methods + 24, code + 16);
        f.engine.write64(methods + 32, string(576, "answer:")); f.engine.write64(methods + 40, string(592, "Q@:Q"));
        f.engine.write64(methods + 48, code + 48);
        alchemy::ImageRuntimeInfo image;
        image.name = "ForkRoot"; image.module_id = 1; image.header = image.begin = data; image.end = code + 4096;
        image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
        image.code_ranges = {{code, code + 64}};
        if (link_unwinder) {
            // libSystem loads libunwind before the main executable is
            // prepared. The public image list still starts with main.
            constexpr Address library = code + 4096;
            f.engine.map_memory(library, 4096);
            alchemy::ImageRuntimeInfo unwind;
            unwind.name = "/usr/lib/libunwind.dylib"; unwind.module_id = 2;
            unwind.header = unwind.begin = library; unwind.end = library + 4096;
            if (extra_metadata) unwind.sections = {{"__DATA", "__objc_imageinfo", library, 8, 0}};
            const std::array batch{unwind, image};
            f.runtime.prepare_images(batch);
            f.process.publish_image(image);
            f.process.publish_image(unwind);
        } else {
            f.runtime.prepare_images(std::span(&image, 1));
            f.process.publish_image(image);
        }
        f.process.objc_runtime_only = true;
        f.runtime.prepare_process_fork();
        return thread;
    };
    const auto complete = [&](Fixture& f, Thread& thread) {
        require(!thread.priority_scope && !thread.objc_guest_initializer &&
                !thread.objc_initializing_depth && !thread.objc_initializing_array &&
                thread.autorelease_pools.empty(), "initializer leaked a priority scope, pthread entry or pool");
        require(f.call("_objc_msgSend", {cls, f.runtime.selector("answer:"), 6}) == 7 && calls == 1,
                "initializer was repeated after completion");
    };
    {
        Fixture f; const auto thread = setup(f);
        if (link_unwinder) f.runtime.initialize_image(2);
        f.runtime.initialize_image(1);
        require(f.runtime.capture_process_fork(before_initialization), "could not capture an uninitialized root class");
        const std::array<Address, 4> args{cls, f.runtime.selector("answer:"), 41,
            f.process.resolve(alchemy::objc_library, "_objc_msgSend")->address};
        require(f.engine.invoke_callback(code, args) == 42, "initializer lost the pending message");
        complete(f, *thread);
    }
    {
        Fixture child; const auto thread = setup(child);
        child.runtime.restore_process_fork(before_initialization, true);
        require(child.call("_objc_msgSend", {cls, child.runtime.selector("answer:"), 13}) == 14 && calls == 1,
                "multithreaded fork child ran a fresh root initializer");
        complete(child, *thread);
    }
    for (const bool abandon : {false, true}) {
        Fixture child; const auto thread = setup(child);
        child.engine.write_bytes(saved_sp, stack);
        thread->bind_objc_storage(child.engine);
        thread->autorelease_pools.push_back({snapshot.initializer->pool, {}});
        bool rejected{};
        try { child.runtime.restore_process_fork(snapshot); } catch (const std::runtime_error&) { rejected = true; }
        require(rejected && !thread->priority_scope, "missing inline initializer record accepted");
        const auto entries = thread->pthread_storage + Thread::objc_offset + Thread::objc_entries_offset;
        child.engine.write64(entries, meta);
        child.runtime.restore_process_fork(snapshot);
        require(thread->priority_scope && thread->objc_initializing_depth == 1, "child lost initializer ownership");
        if (abandon) {
            thread->autorelease_pools.back().objects.push_back(cls);
            child.runtime.abandon_initializer();
            child.runtime.abandon_initializer();
            require(!thread->priority_scope && !thread->objc_initializing_depth && !child.engine.read64(entries) &&
                    thread->autorelease_pools.size() == 1 && thread->autorelease_pools.back().objects.size() == 1,
                    "abandoning an initializer ran a release or stranded its owner");
            bool failed{};
            try { child.call("_objc_msgSend", {cls, child.runtime.selector("answer:"), 6}); }
            catch (const std::runtime_error& error) {
                failed = std::string_view(error.what()).find("guest exited during") != std::string_view::npos;
            }
            require(failed && calls == 1, "abandoned initializer was repeated or reported as successful");
        } else {
            const std::array<Address, 2> resume{saved_sp, saved_pc};
            require(child.engine.invoke_callback(code + 56, resume) == 42, "child did not finish the original message");
            complete(child, *thread);
        }
    }
    if (link_unwinder) {
        Fixture f; setup(f, true);
        f.runtime.initialize_image(2);
        f.runtime.initialize_image(1);
        const std::array<Address, 4> args{cls, f.runtime.selector("answer:"), 41,
            f.process.resolve(alchemy::objc_library, "_objc_msgSend")->address};
        require(f.engine.invoke_callback(code, args) == 42 && calls == 2,
                "unsupported initializer did not take the ordinary callback path");
    }
}
void test_swift_class_lookup() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto allocate = [&](std::string_view name) {
        const auto cls = f.call("_objc_allocateClassPair", {root, f.string(name), 0});
        require(cls != 0, "could not allocate class for Swift lookup");
        return cls;
    };
    const auto literal = allocate("Orbit.Pane");
    f.call("_objc_registerClassPair", {literal});
    const auto encoded = allocate("_TtC5Orbit4Pane");
    f.call("_objc_registerClassPair", {encoded});
    const auto dotted = f.string("Orbit.Pane");
    require(f.call("_objc_getClass", {dotted}) == literal && f.runtime.find_class("Orbit.Pane") == literal &&
            f.call("_objc_getClass", {f.string("_TtC5Orbit4Pane")}) == encoded, "literal class name lost priority");
    f.call("_objc_disposeClassPair", {literal});
    require(f.runtime.find_class("Orbit.Pane") == encoded &&
            f.call("_objc_getMetaClass", {dotted}) == f.engine.read64(encoded), "Swift class or metaclass fallback failed");
    const auto standard = allocate("_TtCs5Frame");
    const auto swift = f.string("Swift.Frame");
    require(!f.call("_objc_getClass", {swift}) && !f.runtime.find_class("Swift.Frame"), "pending Swift name leaked");
    f.call("_objc_registerClassPair", {standard});
    const auto utf8 = allocate("_TtC5Caf\xc3\xa9" "4Pane");
    f.call("_objc_registerClassPair", {utf8});
    require(f.runtime.find_class("Caf\xc3\xa9.Pane") == utf8, "module length must count UTF-8 bytes");
    const auto nested = allocate("_TtC5Orbit8Pane.Sub");
    f.call("_objc_registerClassPair", {nested});
    require(!f.call("_objc_getClass", {f.string("Orbit.Pane.Sub")}), "nested Swift type was guessed");
    unsigned attempts{};
    Address line{}, plane{};
    f.process.load_swift_core = [&] {
        ++attempts;
        if (attempts == 1) line = f.runtime.register_native_class("_TtCs4Line", root);
        if (attempts == 2) plane = f.runtime.register_native_class("_TtCs5Plane", root);
        return true;
    };
    require(!f.call("_objc_getClass", {f.string("Unrelated")}) &&
            !f.call("_objc_getClass", {f.string("Other.Line")}) &&
            f.call("_objc_getClass", {swift}) == standard && !attempts,
            "ordinary or already registered class lookup loaded Swift Core");
    const auto resolved_line = f.call("_objc_lookUpClass", {f.string("Swift.Line")});
    const auto resolved_plane = f.call("_objc_getClass", {f.string("_TtCs5Plane")});
    require(attempts == 2 && line && plane && resolved_line == line && resolved_plane == plane,
            "class lookup did not retry after Swift Core published classes");
    require(!f.call("_objc_getClass", {f.string("Swift.Absent")}) && attempts == 3,
            "an unknown Swift class must stay absent after a single retry");
    f.process.load_swift_core = {};
    const auto missing = f.string("Orbit.Missing");
    unsigned calls{};
    const auto hook = f.engine.register_guest_call([&](auto& s, auto& m) {
        require(s.x[0] == missing, "Swift hook ran before registered-name lookup or received a rewritten name");
        ++calls;
        m.write64(s.x[1], root);
        s.x[0] = 1;
    });
    f.call("_objc_setHook_getClass", {hook, 0});
    for (const auto* getter : {"_objc_getClass", "_objc_lookUpClass", "_objc_getRequiredClass"})
        require(f.call(getter, {dotted}) == encoded && f.call(getter, {swift}) == standard, "Swift dotted class lookup failed");
    require(f.call("_objc_getClass", {missing}) == root && calls == 1, "missing dotted class did not reach the Swift hook");
    f.call("_objc_setHook_getClass", {0, 0});
    f.call("_objc_disposeClassPair", {encoded});
    require(!f.call("_objc_getClass", {dotted}) && !f.runtime.find_class("Orbit.Pane"), "stale Swift name after disposal");
}
void test_lazy_class_name() {
    Fixture f; constexpr Address data = 0x340000000ULL;
    f.engine.map_memory(data, 4096);
    const auto root = f.runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    const Address cls = data + 64, meta = data + 128, ro = data + 256, meta_ro = data + 384;
    f.engine.write64(data, cls);
    f.engine.write64(cls, meta); f.engine.write64(cls + 8, root); f.engine.write64(cls + 32, ro);
    f.engine.write64(meta, root_meta); f.engine.write64(meta + 8, root_meta); f.engine.write64(meta + 32, meta_ro);
    f.engine.write32(ro + 4, 8); f.engine.write32(ro + 8, 8);
    f.engine.write32(meta_ro, 1); f.engine.write32(meta_ro + 4, 40); f.engine.write32(meta_ro + 8, 40);
    alchemy::ImageRuntimeInfo image; image.module_id = 67; image.begin = data; image.end = data + 4096;
    image.sections = {{"__DATA", "__objc_classlist", data, 8, 0}};
    bool rejected{};
    try { f.runtime.prepare_images(std::span(&image, 1)); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "unnamed non-Swift class accepted");
    f.engine.write64(cls + 32, ro | 2);
    f.runtime.prepare_images(std::span(&image, 1));
    require(!f.runtime.find_class("") && !f.call("_class_getName", {cls}), "unnamed Swift class published early");
    const auto name = f.string("LazyNamed");
    unsigned calls{};
    const auto hook = f.engine.register_guest_call([&](auto& s, auto&) {
        require(s.x[0] == cls && !f.call("_class_getName", {cls}), "lazy class name lookup recursed or used metaclass");
        ++calls; s.x[0] = name;
    });
    f.call("_objc_setHook_lazyClassNamer", {hook, 0});
    require(f.call("__class_isSwift", {cls}) && !f.call("__class_isSwift", {meta}) &&
            !f.call("__class_isFutureClass", {cls}) && !f.call("__class_isFutureClass", {meta}) && !calls,
            "class flag queries invoked the lazy namer or mixed class and metaclass metadata");
    const auto resolved = f.call("_class_getName", {meta});
    require(resolved && f.call("_class_getName", {cls}) == resolved && f.call("_object_getClassName", {cls}) == resolved &&
            calls == 1 && f.runtime.find_class("LazyNamed") == cls, "lazy class name not cached across class and metaclass");
    const std::array<Address, 1> ids{67}; f.runtime.rollback_images(ids);
    require(!f.runtime.find_class("LazyNamed"), "unloading image leaked a lazy class name");
    // Future class storage can precede both image registration and a valid isa.
    constexpr Address future = data + 1024, rw = data + 1088;
    f.engine.write64(future + 32, rw | (1ULL << 63));
    f.engine.write32(rw, 1U << 30);
    require(f.call("__class_isFutureClass", {future}) && !f.call("__class_isFutureClass", {0}) &&
            !f.call("__class_isSwift", {0}), "future class flag missing on unregistered metadata");
    f.engine.write32(rw, 1U << 31);
    require(!f.call("__class_isFutureClass", {future}), "realized class still reported as a future class");
}
void test_swift_classrefs() {
    Fixture f;
    constexpr Address data = 0x350000000ULL, code = data + 4096, stub = data + 64, ref = data + 128;
    f.engine.map_memory(data, 4096);
    f.engine.map_memory(code, 4096);
    const auto target = f.runtime.register_native_class("StubResult", f.runtime.find_class("NSObject"));
    // Stub initializer increments a call counter and returns a class.
    f.engine.write32(code, 0xf9400c02U);      // ldr x2, [x0, #24]
    f.engine.write32(code + 4, 0x91000442U);  // add x2, x2, #1
    f.engine.write32(code + 8, 0xf9000c02U);  // str x2, [x0, #24]
    f.engine.write32(code + 12, 0xf9400800U); // ldr x0, [x0, #16]
    f.engine.write32(code + 16, 0xd65f03c0U); // ret
    f.engine.set_memory_access(code, true, false, true);
    f.engine.write64(data, stub);
    f.engine.write64(stub, 1);
    f.engine.write64(stub + 8, data); // invalid callback in non-code data
    f.engine.write64(stub + 16, target);
    f.engine.write64(ref, stub | 1);
    f.engine.write64(ref + 8, stub | 1);
    alchemy::ImageRuntimeInfo image;
    image.module_id = 68; image.begin = data; image.end = code + 4096;
    image.sections = {{"__DATA", "__objc_stublist", data, 8, 0}};
    image.code_ranges = {{code, code + 4096}};
    bool rejected{};
    try { f.runtime.prepare_images(std::span(&image, 1)); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected, "Swift stub in non-executable data accepted");
    f.engine.write64(stub + 8, code);
    f.runtime.prepare_images(std::span(&image, 1));
    f.engine.write64(stub + 32, 0x1002); // Not a class data word on a stub.
    require(!f.call("__class_isFutureClass", {stub}) && !f.call("__class_isSwift", {stub}),
            "treated a short Swift stub as a class record");
    require(!f.engine.read64(stub + 24), "Swift stub ran during image preparation");
    require(f.call("_objc_getClassList", {0, 0}) && f.call("_objc_getClassList", {0, 0}) &&
            f.engine.read64(stub + 24) == 1, "class enumeration did not resolve each stub once");
    require(f.call("_objc_loadClassref", {ref}) == target && f.engine.read64(ref) == target &&
            f.call("_objc_loadClassref", {ref}) == target && f.engine.read64(stub + 24) == 2,
            "Swift class reference did not cache the returned class");
    require(f.call("_objc_loadClassref", {ref + 8}) == target && f.engine.read64(stub + 24) == 3,
            "Swift class reference was cached across distinct cells");
    const std::array<Address, 1> ids{68};
    f.runtime.rollback_images(ids);
    f.engine.write64(ref, stub | 1);
    rejected = false;
    try { f.call("_objc_loadClassref", {ref}); }
    catch (const std::runtime_error&) { rejected = true; }
    require(rejected && f.engine.read64(stub + 24) == 3, "unloaded Swift stub remained callable");
}
void test_missing_root_dependencies() {
    // Both the ordinary and non-lazy lists go through the same image decoder.
    // A poisoned superclass takes priority over an unfinished metaclass.
    for (const bool category : {true, false}) {
        std::string diagnostics;
        Fixture f(&diagnostics);
        constexpr Address data = 0x300000000ULL, entry = data + 64, ro = data + 144, name = data + 256;
        f.engine.map_memory(data, 4096);
        constexpr char label[] = "RasterLayer";
        f.engine.write_bytes(name, {reinterpret_cast<const std::uint8_t*>(label), sizeof(label)});
        f.engine.write64(data, entry);
        f.engine.write64(entry, category ? name : data + 512);
        f.engine.write64(entry + 8, category ? 0xbad4007ULL : 0x004000000bad4007ULL);
        if (!category) {
            f.engine.write64(entry + 32, ro);
            f.engine.write64(ro + 24, name);
        }
        alchemy::ImageRuntimeInfo image;
        image.name = "/plugins/Drawing.dylib";
        image.module_id = 71; image.begin = data; image.end = data + 4096;
        image.sections = {{"__DATA", category ? "__objc_nlcatlist" : "__objc_classlist", data, 8, 0}};
        const auto expected = std::string(category ? "Class of category " : "Superclass of ") +
            "RasterLayer at 0x300000040 in /plugins/Drawing.dylib is set to " +
            (category ? "0xbad4007" : "0x4000000bad4007") + ", indicating it is missing from an installed root";
        bool rejected = false;
        try { f.runtime.prepare_images(std::span(&image, 1)); }
        catch (const std::runtime_error& error) { rejected = error.what() == expected; }
        require(rejected && diagnostics.starts_with("objc[") && diagnostics.find("]: " + expected + "\n") != std::string::npos,
                "missing-root diagnostic lacks the dependency, source image or original reference");
        require(!f.runtime.find_class(label), "published a class with a missing root dependency");
    }
}
void test_default_forwarding() {
    // ARM64 uses the same messenger for direct and indirect returns.
    for (const bool class_message : {false, true}) {
        std::string diagnostics;
        Fixture f(&diagnostics);
        f.process.executable = "Drawing";
        f.process.objc_runtime_only = true;
        const auto cls = f.runtime.register_native_class("Canvas", f.runtime.find_class("NSObject"));
        const auto receiver = class_message ? cls : f.runtime.allocate(cls);
        const auto sel = f.runtime.selector("missingExtent:");
        const auto out = f.process.allocate_guest(32);
        f.engine.write64(out, 0x11223344);
        f.runtime.set_foundation_forward_handler(f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = 77; }));
        if (class_message) f.engine.set_initial_register(8, out);
        std::ostringstream reason;
        reason << (class_message ? '+' : '-') << "[Canvas missingExtent:]: unrecognized selector sent to instance 0x"
               << std::hex << receiver << " (no message forward handler is installed)";
        bool rejected = false;
        try { f.call("_objc_msgSend", {receiver, sel, 12}); }
        // The reference engine appends the synthetic call site to the exception.
        catch (const std::runtime_error& error) { rejected = std::string_view(error.what()).starts_with(reason.str()); }
        require(rejected && diagnostics.starts_with("objc[") && diagnostics.find("]: " + reason.str() + "\n") != std::string::npos,
                "libobjc-only message did not report the actual receiver and selector");
        require(f.engine.read64(out) == 0x11223344, "failed forwarding wrote to the indirect return buffer");
    }

    Fixture f;
    const auto cls = f.runtime.find_class("NSObject"), sel = f.runtime.selector("drawLayer:");
    const auto foundation = f.engine.register_guest_call([](auto& s, auto&) { s.x[0] = s.x[2] + 1; });
    const auto custom = f.engine.register_guest_call([cls, sel](auto& s, auto&) {
        require(s.x[0] == cls && s.x[1] == sel, "custom forward lost receiver or selector");
        s.x[0] = s.x[2] + 2;
    });
    f.runtime.set_foundation_forward_handler(foundation);
    require(f.call("_objc_msgSend", {cls, sel, 40}) == 41, "Foundation forwarding inactive for a framework client");
    f.process.objc_runtime_only = true;
    f.call("_objc_setForwardHandler", {custom, 0});
    require(f.call("_objc_msgSend", {cls, sel, 40}) == 42, "guest forwarding inactive in libobjc-only process");
    f.process.objc_runtime_only = false;
    f.runtime.set_foundation_forward_handler(foundation);
    require(f.call("_objc_msgSend", {cls, sel, 40}) == 42, "late Foundation registration superseded guest handler");
    f.call("_objc_setForwardHandler", {0, 0});
    bool cleared = false;
    try { f.call("_objc_msgSend", {cls, sel, 40}); }
    catch (const std::runtime_error& error) {
        cleared = std::string_view(error.what()).find("no message forward handler is installed") != std::string_view::npos;
    }
    require(cleared, "clearing the handler silently reinstated Foundation");
}
// Diagnostics: ALCHEMY_PROBE_MISSING=zero's message probe and the class dump.
void test_probe_messages() {
    Fixture f;
    const auto cls = f.runtime.register_native_class("ProbeTarget", f.runtime.find_class("NSObject"));
    static_cast<void>(f.runtime.add_native_method(cls, "answer", [](auto& s, auto&) { s.x[0] = 27; }));
    const auto object = f.runtime.allocate(cls), missing = f.runtime.selector("probeMissing:");
    const auto unsupported = [&](Address receiver) {
        try { f.call("_objc_msgSend", {receiver, missing, 5}); } catch (const std::runtime_error& error) {
            return std::string_view(error.what()).find("unsupported Objective-C message") != std::string_view::npos;
        }
        return false;
    };
    require(unsupported(object), "strict mode did not reject a missing message");
    f.runtime.set_probe_messages(true);
    require(f.call("_objc_msgSend", {object, missing, 5}) == 0 && f.call("_objc_msgSend", {object, missing, 6}) == 0 &&
        f.call("_objc_msgSend", {cls, missing, 7}) == 0, "probed message did not return zero");
    require(f.call("_objc_msgSend", {object, f.runtime.selector("answer")}) == 27, "probe mode changed implemented dispatch");
    const auto probed = f.runtime.probed_messages();
    require(probed.size() == 2 && probed[0] == "-[ProbeTarget probeMissing:]" && probed[1] == "+[ProbeTarget probeMissing:]",
        "probe did not log each missing message once in first-seen order");
    const auto dump = f.runtime.dump_json();
    require(dump.find("{\"name\":\"ProbeTarget\",\"super\":\"NSObject\",\"native\":true,\"instance\":[\"answer\"]") !=
        std::string::npos, "class dump lacks the native class and its selector");
    f.runtime.set_probe_messages(false);
    require(unsupported(object), "strict mode did not return after the probe");
    f.call("_objc_release", {object});
}
void test_objc4_conformance_fixes() {
    Fixture f;
    const auto root = f.runtime.find_class("NSObject");
    const auto root_meta = f.call("_object_getClass", {root});

    // 1. Metaclass version defaults to 7 (OBJC_META_VERSION); class defaults to 0.
    require(f.call("_class_getVersion", {root}) == 0, "NSObject version must default to 0");
    require(f.call("_class_getVersion", {root_meta}) == 7, "metaclass version must default to 7");

    // 2. NULL string/class guards return 0 instead of throwing.
    require(f.call("_class_getInstanceVariable", {root, 0}) == 0 &&
            f.call("_class_getInstanceVariable", {0, f.string("isa")}) == 0, "class_getInstanceVariable NULL guard");
    require(f.call("_class_addMethod", {root, 0, 0, 0}) == 0 &&
            f.call("_class_replaceMethod", {root, 0, 0, 0}) == 0, "class_addMethod/replaceMethod NULL guard");
    require(f.call("_objc_getClass", {0}) == 0 && f.call("_sel_registerName", {0}) == 0, "getClass/sel_registerName NULL guard");

    // 3. _class_getImageName invokes registered image_name_hook.
    const auto hook_name = f.string("/Custom/Image.dylib");
    const auto img_hook = f.engine.register_guest_call([hook_name](auto& s, auto& m) {
        m.write64(s.x[1], hook_name);
        s.x[0] = 1;
    });
    const auto prev_slot = f.process.allocate_guest(8);
    f.call("_objc_setHook_getImageName", {img_hook, prev_slot});
    require(f.call("_class_getImageName", {root}) == hook_name, "class_getImageName did not invoke getImageName hook");
    f.call("_objc_setHook_getImageName", {0, prev_slot});

    // 4. Word-aligned class_getInstanceSize, shared metaclass on objc_duplicateClass, and disposing registered pairs.
    const auto gen_export = f.process.resolve(alchemy::objc_library, "__objc_debug_realized_class_generation_count");
    require(gen_export.has_value(), "_objc_debug_realized_class_generation_count missing");
    const auto debugger_count = f.process.resolve(alchemy::objc_library, "_objc_debug_realized_class_generation_count");
    require(debugger_count && debugger_count->address == gen_export->address, "debugger class generation symbol");
    const auto provided = f.runtime.register_native_class("GenerationProvider", root);
    const auto before_lookup = f.engine.read64(gen_export->address);
    require(f.call("_objc_getClass", {f.string("GenerationProvider")}) == provided &&
            f.engine.read64(gen_export->address) > before_lookup, "first provider lookup did not advance generation");
    const auto gen_before = f.engine.read64(gen_export->address);
    require(f.call("_objc_lookUpClass", {f.string("GenerationProvider")}) == provided &&
            f.engine.read64(gen_export->address) == gen_before, "repeated lookup advanced generation");
    const auto pair = f.call("_objc_allocateClassPair", {root, f.string("AlignedPair"), 0});
    require(pair && f.call("_class_addIvar", {pair, f.string("flag"), 1, 0, f.string("c")}) == 1, "add 1-byte ivar");
    const auto allocated_generation = f.engine.read64(gen_export->address);
    f.call("_objc_registerClassPair", {pair});
    require(f.engine.read64(gen_export->address) == allocated_generation, "registering an allocated class advanced generation");
    require(f.call("_class_getInstanceSize", {pair}) == 16, "class_getInstanceSize must word-align 9 -> 16");
    require(f.engine.read64(gen_export->address) > gen_before, "realized class generation did not increment");
    const auto dup = f.call("_objc_duplicateClass", {pair, f.string("AlignedDup"), 0});
    require(dup && f.call("_object_getClass", {dup}) == f.call("_object_getClass", {pair}),
            "objc_duplicateClass must share original's metaclass");
    f.call("_objc_disposeClassPair", {dup});
    require(f.call("_objc_getClass", {f.string("AlignedDup")}) == 0 && f.call("_objc_getClass", {f.string("AlignedPair")}) == pair,
            "disposing duplicate class must not disturb original or its metaclass");
    f.call("_objc_disposeClassPair", {pair});
    require(f.call("_objc_getClass", {f.string("AlignedPair")}) == 0, "disposing registered class pair failed");

    // 5. NSObject adopts <NSObject>, implements debugDescription and _isDeallocating.
    const auto nsobject_proto = f.call("_objc_getProtocol", {f.string("NSObject")});
    require(nsobject_proto != 0 && f.call("_class_conformsToProtocol", {root, nsobject_proto}) == 1,
            "NSObject must adopt <NSObject> protocol");
    require(f.call("_class_respondsToSelector", {root_meta, f.runtime.selector("debugDescription")}) == 1 &&
            f.call("_class_respondsToSelector", {root, f.runtime.selector("_isDeallocating")}) == 1,
            "NSObject missing +debugDescription or -_isDeallocating");
    const auto inst = f.runtime.allocate(root);
    require(f.call("_objc_msgSend", {inst, f.runtime.selector("_isDeallocating")}) == 0, "-_isDeallocating on live object");
    f.call("_objc_release", {inst});

    // 6. +initialize wraps execution in an autorelease pool.
    std::atomic<int> temp_deallocs{0};
    const auto temp_cls = f.runtime.register_native_class("InitTemp", root);
    static_cast<void>(f.runtime.add_native_method(temp_cls, "dealloc", [&f, &temp_deallocs](auto& s, auto&) {
        ++temp_deallocs;
        f.process.objects().dispose(s.x[0]);
    }, false, "v@:"));
    const auto init_cls = f.runtime.register_native_class("InitPoolHost", root);
    static_cast<void>(f.runtime.add_native_method(init_cls, "initialize", [&f, temp_cls](auto&, auto&) {
        const auto tmp = f.runtime.allocate(temp_cls);
        f.call("_objc_autorelease", {tmp});
    }, true, "v@:"));
    static_cast<void>(f.runtime.add_native_method(init_cls, "ping", [](auto& s, auto&) { s.x[0] = 9; }, true));
    require(f.call("_objc_msgSend", {init_cls, f.runtime.selector("ping")}) == 9 && temp_deallocs.load() == 1,
            "+initialize did not drain its autorelease pool");

    // 7. Zero-ivar root class + weak-missing category + duplicate class name across images.
    constexpr Address data = 0x310000000ULL;
    f.engine.map_memory(data, 4096);
    const auto write_str = [&](Address at, std::string_view v) {
        f.engine.write_bytes(at, {reinterpret_cast<const std::uint8_t*>(v.data()), v.size() + 1});
    };
    write_str(data + 1024, "ZeroRoot"); write_str(data + 1056, "WeakCat");
    const Address zcls = data + 64, zmeta = data + 128, zro = data + 192, zmro = data + 288, zcat = data + 384;
    f.engine.write64(data, zcls);
    f.engine.write64(zcls, zmeta); f.engine.write64(zcls + 8, 0); f.engine.write64(zcls + 32, zro);
    f.engine.write64(zmeta, zmeta); f.engine.write64(zmeta + 8, zcls); f.engine.write64(zmeta + 32, zmro);
    f.engine.write32(zro, 2); f.engine.write32(zro + 4, 0); f.engine.write32(zro + 8, 0); f.engine.write64(zro + 24, data + 1024);
    f.engine.write32(zmro, 3); f.engine.write32(zmro + 4, 40); f.engine.write32(zmro + 8, 40); f.engine.write64(zmro + 24, data + 1024);
    const Address sub = data + 512, sub_meta = data + 576, sub_ro = data + 640, sub_meta_ro = data + 736;
    write_str(data + 1088, "ZeroChild");
    f.engine.write64(data + 8, sub);
    f.engine.write64(sub, sub_meta); f.engine.write64(sub + 8, zcls); f.engine.write64(sub + 32, sub_ro);
    f.engine.write64(sub_meta, zmeta); f.engine.write64(sub_meta + 8, zmeta); f.engine.write64(sub_meta + 32, sub_meta_ro);
    f.engine.write64(sub_ro + 24, data + 1088);
    f.engine.write32(sub_meta_ro, 1); f.engine.write32(sub_meta_ro + 4, 40); f.engine.write32(sub_meta_ro + 8, 40);
    f.engine.write64(sub_meta_ro + 24, data + 1088);
    f.engine.write64(data + 16, zcat);
    f.engine.write64(zcat, data + 1056); f.engine.write64(zcat + 8, 0);
    alchemy::ImageRuntimeInfo img1; img1.module_id = 91; img1.begin = data; img1.end = data + 4096;
    img1.sections = {{"__DATA", "__objc_classlist", data, 16, 0}, {"__DATA", "__objc_catlist", data + 16, 8, 0}};
    f.runtime.prepare_images(std::span(&img1, 1));
    require(f.call("_objc_getClass", {f.string("ZeroRoot")}) == zcls && f.call("_class_getInstanceSize", {zcls}) == 0,
            "zero-ivar root class failed to realize");
    const auto zobj = f.runtime.allocate(zcls);
    require(zobj != 0, "zero-ivar root class allocation failed");
    require(f.call("_class_getSuperclass", {sub}) == zcls && !f.call("_class_getInstanceSize", {sub}),
            "zero-ivar descendant gained phantom storage");
    f.engine.write64(zobj, sub);
    require(f.call("_object_getClass", {zobj}) == sub && f.call("_object_setClass", {zobj, zcls}) == sub,
            "raw isa replacement did not preserve the previous class");
    f.engine.write64(zobj, 0);
    require(!f.call("_object_setClass", {zobj, zcls}) && f.engine.read64(zobj) == zcls, "cleared isa restoration");
    f.process.objects().dispose(zobj);

    // Second image defining duplicate class name "ZeroRoot" keeps first in objc_getClass.
    constexpr Address data2 = 0x320000000ULL;
    f.engine.map_memory(data2, 4096);
    write_str(data2 + 1024, "ZeroRoot");
    const Address dcls = data2 + 64, dmeta = data2 + 128, dro = data2 + 192, dmro = data2 + 288;
    f.engine.write64(data2, dcls);
    f.engine.write64(dcls, dmeta); f.engine.write64(dcls + 8, 0); f.engine.write64(dcls + 32, dro);
    f.engine.write64(dmeta, dmeta); f.engine.write64(dmeta + 8, dcls); f.engine.write64(dmeta + 32, dmro);
    f.engine.write32(dro, 2); f.engine.write32(dro + 4, 0); f.engine.write32(dro + 8, 0); f.engine.write64(dro + 24, data2 + 1024);
    f.engine.write32(dmro, 3); f.engine.write32(dmro + 4, 40); f.engine.write32(dmro + 8, 40); f.engine.write64(dmro + 24, data2 + 1024);
    alchemy::ImageRuntimeInfo img2; img2.module_id = 92; img2.begin = data2; img2.end = data2 + 4096;
    img2.sections = {{"__DATA", "__objc_classlist", data2, 8, 0}};
    f.runtime.prepare_images(std::span(&img2, 1));
    require(f.call("_objc_getClass", {f.string("ZeroRoot")}) == zcls, "duplicate class must keep first definition");
    const std::array<Address, 1> id2{92}; f.runtime.rollback_images(id2);
    require(f.call("_objc_getClass", {f.string("ZeroRoot")}) == zcls, "rolling back duplicate image must not erase first class");
}
}
int main() {
    try {
        test_dispatch(false);
        test_dispatch(true);
        test_dispatch_isa();
        test_native_registration();
        test_debugger_data();
        test_arm64_instance_layout(alchemy::ObjcRuntime::IsaMode::packed);
        test_arm64_instance_layout(alchemy::ObjcRuntime::IsaMode::packed, true);
        test_arm64_instance_layout(alchemy::ObjcRuntime::IsaMode::raw_section);
        test_arm64_instance_layout(alchemy::ObjcRuntime::IsaMode::legacy_sdk);
        test_tagged_pointers();
        test_exchange_cache();
        test_weak_destination_reuse();
        test_weak_store_callbacks(false);
        test_weak_store_callbacks(true);
        test_weak_method_cache(true);
        test_weak_method_cache(false);
        test_weak_referrers();
        test_ownership_and_pools();
        test_registration_pool();
        test_autorelease_lifetime();
        test_in_place_construction();
        test_raw_ownership();
        test_main_queue_dealloc();
        test_initializing_thread_data();
        test_initialization_observers();
        test_concurrent_initialization(false);
        test_concurrent_initialization(true);
        test_nested_initializer_failure(false);
        test_nested_initializer_failure(true);
        test_class_pair_lifetime_and_imp_lookup();
        test_inherited_properties(); test_method_reflection(); test_method_implementation_hooks(); test_dynamic_registration();
        test_protected_transaction_rollback();
        test_bundle_unload();
        test_bundle_blocks();
        test_protocols();
        test_future_class();
        test_patch_class_root();
        test_ivar_sliding();
        test_swift_class_copies(1); test_swift_class_copies(2);
        test_sync_diagnostics();
        test_custom_method_diagnostics();
        test_optimized_class_lookup();
        test_fork_class_state();
        test_fork_added_methods();
        test_fork_inside_initializer(false);
        test_fork_inside_initializer(true);
        test_swift_class_lookup();
        test_lazy_class_name();
        test_swift_classrefs();
        test_missing_root_dependencies();
        test_default_forwarding();
        test_probe_messages();
        test_objc4_conformance_fixes();
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
    std::cout << "Alchemy Objective-C tests passed\n";
}
