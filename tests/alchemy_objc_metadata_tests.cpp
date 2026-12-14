#include "alchemy/objc_metadata.hpp"
#include "alchemy/objc_runtime.hpp"

#include <array>
#include <functional>
#include <iostream>
#include <stdexcept>

namespace {
constexpr std::uint64_t base = 0x100000000ULL;
constexpr std::uint64_t code = base + 0x10000;
void require(bool condition, std::string_view message) {
    if (!condition) throw std::runtime_error(std::string(message));
}
void rejects(const std::function<void()>& operation, std::string_view expected) {
    try { operation(); }
    catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find(expected) == std::string_view::npos)
            throw std::runtime_error("expected " + std::string(expected) + ", got " + error.what());
        return;
    }
    throw std::runtime_error("malformed Objective-C metadata was accepted, expected " + std::string(expected));
}
struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{code}};
    alchemy::ProcessContext process{engine, [](auto, auto bytes) -> alchemy::OutputResult { return {bytes.size(), 0}; }};
    alchemy::ImageRuntimeInfo image;
    Fixture() {
        engine.map_memory(base, 4096);
        engine.map_memory(code, 4096);
        engine.write32(code, 0xd65f03c0);
        engine.set_memory_access(code, true, false, true);
        image.module_id = 1;
        image.begin = base; image.end = code + 4096;
        image.code_ranges.push_back({code, code + 4096});
        image.sections.push_back({"__DATA", "__objc_classlist", base, 8, 0});
        image.sections.push_back({"__DATA", "__objc_selrefs", base + 8, 8, 0});
        image.sections.push_back({"__DATA", "__objc_imageinfo", base + 16, 8, 0});
        engine.write64(base, base + 64); engine.write64(base + 8, base + 512);
        engine.write64(base + 64, base + 104); engine.write64(base + 96, base + 160);
        engine.write64(base + 104, base + 104); engine.write64(base + 112, base + 64);
        engine.write64(base + 136, base + 240);
        ro(base + 160, 2, 8, 16); ro(base + 240, 3, 40, 40);
        text(base + 512, "value"); text(base + 528, "Q16@0:8"); text(base + 560, "Fixture");
        engine.write64(base + 192, base + 1024);
        engine.write32(base + 1024, 24); engine.write32(base + 1028, 1);
        engine.write64(base + 1032, base + 512); engine.write64(base + 1040, base + 528);
        engine.write64(base + 1048, code);
    }
    void text(std::uint64_t address, std::string_view text) {
        engine.write_bytes(address, {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()});
        engine.fill_bytes(address + text.size(), 0, 1);
    }
    void ro(std::uint64_t address, std::uint32_t flags, std::uint32_t start, std::uint32_t size) {
        engine.write32(address, flags); engine.write32(address + 4, start); engine.write32(address + 8, size);
        engine.write64(address + 24, base + 560);
    }
    std::vector<alchemy::ObjcImageInfo> parse() {
        const std::array images{image};
        return alchemy::parse_objc_images(process, engine, images);
    }
    void relative(std::uint64_t field, std::uint64_t target) {
        engine.write32(field, static_cast<std::uint32_t>(target - field));
    }
};
void ordinary_and_small_methods() {
    Fixture f;
    auto decoded = f.parse();
    require(decoded.size() == 1 && decoded[0].classes.size() == 2, "class and metaclass were not decoded");
    const auto& cls = decoded[0].classes[0];
    require(cls.name == "Fixture" && cls.instance_size == 16 && cls.methods.size() == 1 &&
        cls.methods[0].selector == "value" && cls.methods[0].implementation == code, "ordinary method layout mismatch");
    require(decoded[0].selectors[0].slot == base + 8 && f.engine.read64(base + 8) == base + 512,
        "metadata parsing modified a selector reference");
    f.engine.write32(base + 1024, 0xc000000c);
    f.relative(base + 1032, base + 512); f.relative(base + 1036, base + 528); f.relative(base + 1040, code);
    decoded = f.parse();
    require(decoded[0].classes[0].methods[0].selector == "value", "direct small method selector mismatch");
    f.engine.write32(base + 1024, 0x8000000c);
    f.relative(base + 1032, base + 8);
    require(f.parse()[0].classes[0].methods[0].implementation == code, "indirect small method mismatch");
}
void nullable_method_types() {
    Fixture f;
    f.engine.write32(base + 1024, 0x8000000c);
    f.relative(base + 1032, base + 8); f.relative(base + 1040, code);
    f.relative(base + 1036, base + 600);
    rejects([&] { static_cast<void>(f.parse()); }, "empty name or type string");
    f.engine.write32(base + 1036, 0);
    alchemy::ObjcRuntime runtime(f.process);
    runtime.prepare_images(std::span(&f.image, 1));
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        const auto symbol = f.process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing method reflection API");
        return f.engine.invoke_callback(symbol->address, std::span(arguments.begin(), arguments.size()));
    };
    const auto cls = runtime.find_class("Fixture"), sel = runtime.selector("value");
    f.text(base + 600, "Mirror");
    const auto copy = call("_objc_duplicateClass", {cls, base + 600, 0});
    const auto original = call("_class_getInstanceMethod", {cls, sel});
    const auto duplicate = call("_class_getInstanceMethod", {copy, sel});
    require(original && duplicate && original != duplicate, "duplicate did not get its own method");
    for (const auto method : {original, duplicate}) {
        const auto description = call("_method_getDescription", {method});
        require(call("_method_getName", {method}) == sel && call("_method_getImplementation", {method}) == code &&
                !call("_method_getTypeEncoding", {method}) && !call("_method_getNumberOfArguments", {method}) &&
                description && !f.engine.read64(description + 8), "NULL encoding lost during method realization");
    }
    require(call("_method_setImplementation", {original, code + 4}) == code &&
            call("_method_getImplementation", {duplicate}) == code, "replacement mutated another class's method");
}
void supplied_class_lists() {
    Fixture f;
    alchemy::ObjcRuntime runtime(f.process);
    // The executable owns the class records and code, but its original image
    // didn't list the class. A guest supplies a header pointing back to it.
    f.image.sections.clear();
    f.image.header = base + 2048;
    runtime.prepare_images(std::span(&f.image, 1));
    f.process.publish_image(f.image);
    const auto headers = f.process.allocate_guest(512);
    f.engine.fill_bytes(headers, 0, 512);
    const auto first = headers + 32, second = headers + 256;
    for (const auto header : {first, second}) {
        f.engine.write32(header, 0xfeedfacf);
        f.engine.write32(header + 16, 1);
        f.engine.write32(header + 20, 152);
        const auto segment = header + 32;
        f.engine.write32(segment, 0x19);
        f.engine.write32(segment + 4, 152);
        f.text(segment + 8, "__DATA");
        f.engine.write32(segment + 64, 1);
        const auto section = segment + 72;
        f.text(section, "__objc_classlist");
        f.text(section + 16, "__DATA");
        f.engine.write64(section + 32, base - header);
        f.engine.write64(section + 40, 8);
    }
    f.engine.write64(headers, first);
    f.engine.write64(headers + 8, second);
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        const auto symbol = f.process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing image registration API");
        return f.engine.invoke_callback(symbol->address, std::span(arguments.begin(), arguments.size()));
    };
    const auto map = [&](std::uint64_t count) { call("__objc_map_images", {count, 0, headers}); };
    const auto load = [&] { call("__objc_load_image", {0, first}); };
    unsigned notifications = 0;
    const auto callback = f.process.install_function("__test_objc_image", [&](auto& state, auto& memory) {
        require(state.x[0] == first && state.x[1] && memory.read64(state.x[1] + 8) == 1 &&
                memory.read64(state.x[1] + 16) == base && memory.read64(state.x[1] + 24) == 8,
                "in-memory load notification lost its class section");
        ++notifications;
    });
    call("_objc_addLoadImageFunc2", {callback});
    rejects(load, "unknown image header");
    rejects([&] { call("_NXMapGet", {headers, base + 560}); }, "unsupported Objective-C NXMapTable");
    rejects([&] { call("__objc_map_images", {1, base + 8, headers}); }, "named image");
    f.engine.write32(second + 36, 0);
    rejects([&] { map(2); }, "metadata-only");
    f.engine.write32(second + 36, 152);
    f.text(second + 104, "__objc_catlist");
    rejects([&] { map(2); }, "unsupported in-memory section");
    f.text(second + 104, "__objc_classlist");
    f.text(second + 120, "__DATA");
    f.engine.write64(base, headers);
    rejects([&] { map(1); }, "class outside its loaded image");
    f.engine.write64(base, base + 64);
    f.engine.write64(base + 1048, base + 32);
    rejects([&] { map(1); }, "outside executable image code");
    f.engine.write64(base + 1048, code);
    // Each header is valid individually. The duplicate in the second image
    // must roll back the first registration and its pending load notification.
    rejects([&] { map(2); }, "duplicate Objective-C class");
    require(!runtime.find_class("Fixture"), "partial in-memory class registration");
    rejects(load, "unknown image header");
    map(1);
    rejects([&] { map(1); }, "already awaiting load");
    require(notifications == 0, "mapping ran a load notification");
    load();
    load();
    require(notifications == 1, "in-memory load notification did not run exactly once");
    const auto cls = runtime.find_class("Fixture");
    require(cls == base + 64, "in-memory class was not registered");
    call("_objc_addLoadImageFunc2", {callback});
    require(notifications == 2, "late callback missed a loaded in-memory class list");
    unsigned enumerated = 0;
    const auto visit = f.process.install_function("__test_objc_visit", [&](auto& state, auto&) {
        require(state.x[1] == cls, "wrong class enumerated for supplied image");
        ++enumerated;
    });
    const auto block = f.process.allocate_guest(32);
    f.engine.write64(block + 16, visit);
    call("_objc_enumerateClasses", {first, 0, 0, 0, block});
    require(enumerated == 1, "supplied image lost its registered class");
    const auto method = call("_class_getInstanceMethod", {cls, runtime.selector("value")});
    require(method && call("_method_getImplementation", {method}) == code, "in-memory method lost its IMP");
    f.text(base + 608, "BorrowedMeta");
    const auto copy = call("_objc_duplicateClass", {cls, base + 608, 0});
    require(copy && call("_object_getClass", {copy}) == base + 104, "duplicate did not share the metaclass");
    runtime.rollback_images(std::span(&f.image.module_id, 1));
    require(!runtime.find_class("Fixture"), "in-memory class survived unloading its owner");
    require(!runtime.find_class("BorrowedMeta"), "class retained an unloaded metaclass");
    call("_objc_addLoadImageFunc2", {callback});
    call("_objc_enumerateClasses", {first, 0, 0, 0, block});
    require(notifications == 2 && enumerated == 1, "rolled-back header remained visible");
    rejects(load, "unknown image header");
}
void duplicate_class_lifetimes() {
    Fixture f;
    alchemy::ObjcRuntime runtime(f.process);
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        const auto symbol = f.process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing class API");
        return f.engine.invoke_callback(symbol->address, std::span(arguments.begin(), arguments.size()));
    };
    const auto slot = f.process.resolve(alchemy::objc_library, "_gdb_objc_realized_classes");
    require(slot.has_value(), "missing debugger map");
    const auto map = f.engine.read64(slot->address);
    const auto initial = call("_NXCountMapTable", {map});
    const auto check = [&](std::uint64_t expected) {
        require(call("_objc_getClass", {base + 560}) == expected, "class lookup lost the surviving definition");
        require(call("_NXMapGet", {map, base + 560}) == expected, "debugger map lost the surviving definition");
        require(call("_NXCountMapTable", {map}) == initial + (expected != 0), "duplicate changed debugger count");
    };
    const auto dynamic = call("_objc_allocateClassPair", {0, base + 560, 0});
    require(dynamic != 0, "could not allocate primary class");
    call("_objc_registerClassPair", {dynamic});
    runtime.prepare_images(std::span(&f.image, 1));
    auto other = f.image;
    other.module_id = 2;
    other.sections = {{"__DATA", "__objc_classlist", base + 2048, 8, 0}};
    constexpr auto cls = base + 2064, meta = cls + 40;
    f.engine.write64(base + 2048, cls);
    f.engine.write64(cls, meta); f.engine.write64(cls + 32, base + 2200);
    f.engine.write64(meta, meta); f.engine.write64(meta + 8, cls); f.engine.write64(meta + 32, base + 2280);
    f.ro(base + 2200, 2, 8, 16); f.ro(base + 2280, 3, 40, 40);
    runtime.prepare_images(std::span(&other, 1));
    check(dynamic);
    call("_objc_disposeClassPair", {dynamic});
    check(base + 64);
    runtime.rollback_images(std::span(&f.image.module_id, 1));
    check(cls);
    call("_class_setVersion", {cls, 42});
    require(call("_class_getVersion", {cls}) == 42, "failed to set class version");
    runtime.rollback_images(std::span(&other.module_id, 1));
    check(0);
    runtime.prepare_images(std::span(&other, 1));
    check(cls);
    require(!call("_class_getVersion", {cls}), "version leaked through address reuse");
}
void ivars_categories_and_nonlazy_lists() {
    Fixture f;
    f.engine.write64(base + 208, base + 1200);
    f.engine.write32(base + 1200, 32); f.engine.write32(base + 1204, 1);
    f.engine.write64(base + 1208, base + 1400); f.engine.write32(base + 1400, 8);
    f.engine.write64(base + 1216, base + 580); f.text(base + 580, "count");
    f.engine.write64(base + 1224, base + 596); f.text(base + 596, "Q");
    f.engine.write32(base + 1232, 3); f.engine.write32(base + 1236, 8);
    f.image.sections.push_back({"__DATA", "__objc_catlist", base + 32, 8, 0});
    f.image.sections.push_back({"__DATA", "__objc_nlclslist", base + 40, 8, 0});
    f.image.sections.push_back({"__DATA", "__objc_nlcatlist", base + 48, 8, 0});
    f.engine.write64(base + 32, base + 1440); f.engine.write64(base + 40, base + 64);
    f.engine.write64(base + 48, base + 1440); f.engine.write64(base + 1440, base + 608);
    f.text(base + 608, "Extra"); f.engine.write64(base + 1448, base + 64);
    f.engine.write64(base + 1456, base + 1024);
    auto decoded = f.parse();
    require(decoded[0].classes[0].ivars[0].offset == 8 && decoded[0].classes[0].ivars[0].alignment == 8,
        "ivar offset or alignment mismatch");
    require(decoded[0].categories[0].name == "Extra" && decoded[0].nonlazy_classes.size() == 1 &&
        decoded[0].nonlazy_categories.size() == 1, "category/nonlazy metadata mismatch");
    f.engine.write32(base + 1400, 15);
    rejects([&] { static_cast<void>(f.parse()); }, "ivar outside");
    // Size 0 at offset 0: rejected for an Objective-C class; skipped for a Swift class (an
    // instantiated generic class's field, which its metadata lays out).
    f.engine.write32(base + 1400, 0); f.engine.write32(base + 1236, 0);
    rejects([&] { static_cast<void>(f.parse()); }, "ivar outside");
    f.engine.write64(base + 96, (base + 160) | 2);   // FAST_IS_SWIFT_STABLE
    decoded = f.parse();
    // Kept (unchecked), so the ivar list matches the Swift fields by index (reflection reads it so).
    require(decoded[0].classes[0].swift && decoded[0].classes[0].ivars.size() == 1 && decoded[0].classes[0].ivars[0].size == 0 &&
            decoded[0].classes[0].ivars[0].offset == 0, "a Swift ivar of size 0 is kept at its index");
}
void malformed_metadata_is_transactional() {
    Fixture f;
    f.engine.write32(base + 1028, UINT32_MAX);
    rejects([&] { static_cast<void>(f.parse()); }, "count exceeds");
    f.engine.write32(base + 1028, 1); f.engine.write64(base + 1048, base + 560);
    rejects([&] { static_cast<void>(f.parse()); }, "outside executable");
    f.engine.write64(base + 1048, code); f.engine.write64(base + 1032, 0x600000000ULL);
    rejects([&] { static_cast<void>(f.parse()); }, "outside loaded image");
    f.engine.write64(base + 1032, base + 512); f.engine.write32(base + 20, 0x1);
    rejects([&] { static_cast<void>(f.parse()); }, "unsupported image-info flags");
    // Swift images record their Swift ABI (bits 8-15) and language (16-31) versions.
    f.engine.write32(base + 20, 0x06020700);
    require(f.parse().size() == 1, "Swift image-info version bits rejected");
    // Both layouts are later read by reflective accessors and object_copy.
    f.engine.write32(base + 20, 0); f.engine.write64(base + 216, base + 608);
    require(f.parse().size() == 1, "weak ivar layout rejected");
    f.engine.write64(base + 216, base + 4095);
    f.engine.write_bytes(base + 4095, std::array<std::uint8_t, 1>{1});
    rejects([&] { static_cast<void>(f.parse()); }, "unreadable memory");
    f.engine.write64(base + 216, 0); f.engine.write32(base + 1024, 16);
    rejects([&] { static_cast<void>(f.parse()); }, "entry size");
    f.engine.write32(base + 1024, 24);
    auto invalid = f.image; invalid.module_id = 2; invalid.sections[0].size = 7;
    const std::array batch{f.image, invalid};
    rejects([&] { static_cast<void>(alchemy::parse_objc_images(f.process, f.engine, batch)); }, "pointer aligned");
    require(f.engine.read64(base + 8) == base + 512 && f.process.images().empty(),
        "failed metadata batch mutated guest pointers or published an image");
    invalid.sections[0] = {"__DATA", "__objc_classlist", UINT64_MAX - 3, 8, 0};
    const std::array overflow{invalid};
    rejects([&] { static_cast<void>(alchemy::parse_objc_images(f.process, f.engine, overflow)); }, "overflow");
}
void weak_class_lifetimes() {
    Fixture f;
    alchemy::ObjcRuntime runtime(f.process);
    const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> arguments) {
        const auto symbol = f.process.resolve(alchemy::objc_library, name);
        require(symbol.has_value(), "missing class registration API");
        return f.engine.invoke_callback(symbol->address, std::span(arguments.begin(), arguments.size()));
    };
    // Both the weak-linked superclass and its metaclass resolved to nil.
    // A non-lazy subclass still points to the local, unusable class.
    constexpr auto parent = base + 64, parent_meta = base + 104;
    constexpr auto child = base + 1440, child_meta = child + 40;
    constexpr auto ro = base + 1536, meta_ro = base + 1616;
    f.engine.write32(base + 160, 0); f.engine.write32(base + 240, 1);
    f.engine.write64(base + 192, 0);
    f.engine.write64(parent_meta, 0); f.engine.write64(parent_meta + 8, 0);
    f.ro(ro, 0, 16, 24); f.ro(meta_ro, 1, 40, 40);
    f.text(base + 1720, "OptionalLeaf");
    f.engine.write64(ro + 24, base + 1720); f.engine.write64(meta_ro + 24, base + 1720);
    f.engine.write64(child, child_meta); f.engine.write64(child + 8, parent); f.engine.write64(child + 32, ro);
    f.engine.write64(child_meta + 8, parent_meta); f.engine.write64(child_meta + 32, meta_ro);
    f.image.sections.push_back({"__DATA", "__objc_nlclslist", base + 24, 8, 0});
    f.image.sections.push_back({"__DATA", "__objc_classrefs", base + 32, 16, 0});
    f.image.sections.push_back({"__DATA", "__objc_superrefs", base + 48, 8, 0});
    f.engine.write64(base + 24, child); f.engine.write64(base + 32, parent);
    f.engine.write64(base + 40, child); f.engine.write64(base + 48, parent_meta);
    require(!call("_objc_readClassPair", {parent, 0}) && !call("__objc_realizeClassFromSwift", {parent, 0}),
            "registered a non-root class with no superclass");
    runtime.prepare_images(std::span(&f.image, 1));
    require(!call("_class_getSuperclass", {child}) && !f.engine.read64(child + 8) && !f.engine.read64(base + 32) &&
            !f.engine.read64(base + 40) && !f.engine.read64(base + 48), "missing weak dependency left dangling links");
    // Completing a raw pair while the image remains mapped cannot revive it.
    const auto root = runtime.find_class("NSObject"), root_meta = f.engine.read64(root);
    f.engine.write64(parent + 8, root); f.engine.write64(parent_meta, root_meta);
    f.engine.write64(parent_meta + 8, root_meta); f.engine.write64(child_meta, root_meta);
    require(!call("_objc_readClassPair", {child, 0}) && !call("__objc_realizeClassFromSwift", {parent, 0}) &&
            !runtime.find_class("Fixture") && !runtime.find_class("OptionalLeaf"), "revived a skipped weak class");
    runtime.rollback_images(std::span(&f.image.module_id, 1));
    require(f.engine.read64(child + 8) == parent && f.engine.read64(base + 32) == parent &&
            f.engine.read64(base + 40) == child && f.engine.read64(base + 48) == parent_meta,
            "rollback lost weak class links");
    // A real reload of the same metadata with its dependency present succeeds.
    runtime.prepare_images(std::span(&f.image, 1));
    require(runtime.find_class("Fixture") == parent && runtime.find_class("OptionalLeaf") == child &&
            call("_class_getSuperclass", {child}) == parent, "reloading retained a stale weak class exclusion");
}
void absent_category_payload() {
    Fixture f;
    constexpr auto category = base + 1536, list = base + 1616, protocol = base + 1648;
    f.image.sections.push_back({"__DATA", "__objc_catlist", base + 24, 8, 0});
    f.engine.write64(base + 24, category);
    f.text(base + 1800, "OptionalCategory"); f.engine.write64(category, base + 1800);
    f.engine.write64(category + 32, list); f.engine.write64(list, 1);
    // A missing target makes this category dormant, including its protocol list.
    const auto dormant = f.parse();
    require(dormant[0].categories.size() == 1 && dormant[0].categories[0].protocols.empty(),
            "traversed a category on a missing weak class");
    f.engine.write64(category + 8, base + 64);
    rejects([&] { static_cast<void>(f.parse()); }, "invalid protocol reference");
    f.engine.write64(list + 8, protocol); f.engine.write32(protocol + 64, 96);
    f.text(base + 1832, "ConditionalProtocol"); f.engine.write64(protocol + 8, base + 1832);
    require(f.parse()[0].protocols.size() == 1, "live category lost its protocol");
    f.engine.write64(category + 8, 0);
    require(f.parse()[0].protocols.empty(), "missing category target still contributed a protocol");
    f.image.sections.push_back({"__DATA", "__objc_protolist", base + 32, 8, 0});
    f.engine.write64(base + 32, protocol);
    require(f.parse()[0].protocols.size() == 1, "independently listed protocol was dropped");
}
void static_classes_cannot_impersonate_realized_classes() {
    Fixture f;
    constexpr auto parent = base + 2048, data = base + 2112;
    f.engine.write64(base + 72, parent);
    f.engine.write64(parent + 32, data | (1ULL << 63));
    f.engine.write32(data, 1U << 31);
    rejects([&] { static_cast<void>(f.parse()); }, "realized class 0x100000800 has corrupt data pointer");
    f.engine.write32(data, 0);
    rejects([&] { static_cast<void>(f.parse()); }, "static class has a runtime data pointer");
    f.engine.write64(parent + 32, 0x8000000600000000ULL);
    rejects([&] { static_cast<void>(f.parse()); }, "outside loaded image");
    f.engine.write64(base + 72, 0);
    f.engine.write64(base + 96, data | (1ULL << 63));
    f.engine.write32(data, 1U << 31);
    rejects([&] { static_cast<void>(f.parse()); }, "realized class 0x100000040 has corrupt data pointer");
}
void protocols_and_references() {
    Fixture f;
    constexpr auto first = base + 2048, second = base + 2160;
    f.image.sections.push_back({"__DATA", "__objc_protolist", base + 56, 8, 0});
    f.image.sections.push_back({"__DATA", "__objc_protorefs", base + 2000, 8, 0});
    f.engine.write64(base + 56, second); f.engine.write64(base + 2000, first);
    f.text(base + 2400, "Base"); f.text(base + 2408, "Derived"); f.text(base + 2420, "Q16@0:8");
    f.engine.write64(first + 8, base + 2400); f.engine.write32(first + 64, 96);
    f.engine.write64(second + 8, base + 2408); f.engine.write32(second + 64, 96);
    f.engine.write64(second + 16, base + 2272); f.engine.write64(base + 2272, 1); f.engine.write64(base + 2280, first);
    f.engine.write64(second + 24, base + 2304);
    f.engine.write32(base + 2304, 24); f.engine.write32(base + 2308, 1);
    f.engine.write64(base + 2312, base + 512); f.engine.write64(base + 2320, base + 528);
    f.engine.write64(second + 72, base + 2344); f.engine.write64(base + 2344, base + 2420);
    f.engine.write64(base + 200, base + 2360); f.engine.write64(base + 2360, 1); f.engine.write64(base + 2368, second);
    auto decoded = f.parse();
    const auto& image = decoded[0];
    require(image.protocols.size() == 2 && image.protocols[0].address == second && image.protocols[0].listed &&
        image.protocols[1].address == first && !image.protocols[1].listed, "listed and referenced protocols were not decoded");
    const auto& derived = image.protocols[0];
    require(derived.name == "Derived" && derived.size == 96 && derived.protocols.size() == 1 &&
        derived.protocols[0].slot == base + 2280 && derived.protocols[0].protocol == first, "protocol inheritance mismatch");
    require(derived.instance_methods.size() == 1 && derived.instance_methods[0].selector == "value" &&
        !derived.instance_methods[0].implementation && derived.extended_types.size() == 1 &&
        derived.extended_types[0] == "Q16@0:8", "protocol method descriptions mismatch");
    require(image.classes[0].protocols.size() == 1 && image.classes[0].protocols[0].slot == base + 2368 &&
        image.protocol_references.size() == 1 && image.protocol_references[0].slot == base + 2000,
        "class protocol list or protocol reference mismatch");
    require(f.engine.read64(base + 2000) == first && !f.engine.read64(first), "protocol parsing mutated guest metadata");
    {
        // The linker can list a protocol twice (mpv): it is taken once.
        const auto original = f.image.sections[3];
        f.image.sections[3] = {"__DATA", "__objc_protolist", base + 2496, 16, 0};
        f.engine.write64(base + 2496, second); f.engine.write64(base + 2504, second);
        const auto repeated = f.parse();
        require(repeated[0].protocols.size() == 2 && repeated[0].protocols[0].address == second, "a repeated protocol-list entry was not taken once");
        f.image.sections[3] = original;
    }
    // A failure names the image it is in.
    f.image.name = "/usr/lib/libfixture.dylib";
    f.engine.write64(first + 16, base + 2288); f.engine.write64(base + 2288, 1); f.engine.write64(base + 2296, second);
    rejects([&] { static_cast<void>(f.parse()); }, "(in /usr/lib/libfixture.dylib)");
    f.engine.write64(first + 16, base + 2288); f.engine.write64(base + 2288, 1); f.engine.write64(base + 2296, second);
    rejects([&] { static_cast<void>(f.parse()); }, "cyclic protocol inheritance");
    f.engine.write64(first + 16, 0); f.engine.write32(first + 68, 1U << 31);
    rejects([&] { static_cast<void>(f.parse()); }, "unsupported protocol flags");
    f.engine.write32(first + 68, 0); f.engine.write32(first + 64, 64);
    rejects([&] { static_cast<void>(f.parse()); }, "protocol structure size");
    f.engine.write32(first + 64, 96); f.engine.write64(base + 2368, base + 2401);
    rejects([&] { static_cast<void>(f.parse()); }, "invalid protocol reference");
    f.engine.write64(base + 2368, second);
    // __objc_catlist2 (Swift stub / weak categories) is accepted with the same category_t layout,
    // and categories with a missing weak target class (target_class == 0) decode cleanly.
    f.text(base + 2600, "StubCat");
    f.engine.write64(base + 2520, base + 2600); f.engine.write64(base + 2528, 0);
    f.engine.write64(base + 32, base + 2520);
    f.image.sections.push_back({"__DATA", "__objc_catlist2", base + 32, 8, 0});
    const auto with_cat2 = f.parse();
    require(with_cat2[0].categories.size() == 1 && with_cat2[0].categories[0].name == "StubCat" &&
            with_cat2[0].categories[0].target_class == 0, "__objc_catlist2 weak-target category failed");
}
} // namespace
// RO_FORBIDS_ASSOCIATED_OBJECTS (0x400, on Swift actor classes) is accepted and recorded; other unknown bits are not.
void forbids_associated_objects() {
    Fixture f;
    require(!f.parse().at(0).classes.at(0).forbids_associated_objects, "an ordinary class allows associated objects");
    f.engine.write32(base + 160, 2 | 0x400);
    const auto parsed = f.parse();
    require(parsed.at(0).classes.at(0).forbids_associated_objects, "RO_FORBIDS_ASSOCIATED_OBJECTS recorded");
    require(parsed.at(0).classes.at(0).flags_address == base + 160, "class flags address");
    f.engine.write32(base + 160, 2 | 0x800);
    rejects([&] { static_cast<void>(f.parse()); }, "unsupported class flags");
}

int main() {
    try {
        ordinary_and_small_methods(); nullable_method_types(); supplied_class_lists(); duplicate_class_lifetimes();
        ivars_categories_and_nonlazy_lists(); malformed_metadata_is_transactional();
        weak_class_lifetimes(); absent_category_payload();
        static_classes_cannot_impersonate_realized_classes(); protocols_and_references(); forbids_associated_objects();
        std::cout << "Objective-C metadata tests passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
