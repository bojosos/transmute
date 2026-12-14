#include "alchemy/gui/value_kit_installers.hpp"
#include "alchemy/darwin/corefoundation/cf_guest_set.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <tuple>
#include <vector>

// CoreFoundation, Foundation, CFNetwork and libobjc gaps of Chrome:
// - CFDictionaryApplyFunction, CFStringAppend (mutable strings),
//   CFStringCreateArrayWithFindResults and
//   CFStringGetRangeOfCharacterClusterAtIndex are real. Clusters follow
//   surrogate pairs, combining marks, variation selectors, emoji modifiers,
//   zero-width joiner sequences and regional-indicator pairs (not the full
//   UAX #29 rules).
// - CFPreferencesAppValueIsForced: no managed preferences exist (false).
// - _CFURLCopyPropertyListRepresentation / _CFURLCreateFromPropertyListRepresentation:
//   a dictionary {"_CFURLString": absolute string, "_CFURLStringType": 15}
//   that round-trips (the layout follows CoreFoundation's; unverified).
// - Foundation: NSURLQueryItem and NSUserActivity are real value classes
//   (there is no Handoff, so becoming current publishes nothing).
//   (NSURLProtocol is the network provider's: darwin/network/loading.cpp.)
// - CFNetwork: the URL loading classes of the network provider are also
//   published under CFNetwork, where GoogleUpdater binds them.
// - libobjc: imp_implementationWithBlock builds a real trampoline (guest code
//   that moves self into the block's first argument and jumps to its invoke);
//   objc_copyCppObjectAtomic copies under a lock. (objc_setExceptionPreprocessor
//   is the Objective-C runtime's, objc_runtime.cpp.)
namespace alchemy::gui::values {
namespace {

using fill::core_foundation;
using fill::foundation;
using fill::libobjc;

// A page of immutable ARM64 entries and a separate table of block pointers.
// Each IMP keeps its address for the process lifetime, including after removal.
// The host tracks ownership independently of the guest-writable pointer table.
class BlockImps {
    static constexpr std::uint32_t page_size = 16384, stride = 24;
    static constexpr std::uint32_t trap = page_size - 16, literal = page_size - 8, slots = trap / stride;
    struct Page {
        Address code{}, table{};
        std::uint32_t used{};
        std::array<Address, slots> blocks{};
    };
    std::mutex mutex_;
    std::map<Address, Page> pages_;
    Page* current_{};

    Page& new_page(ProcessContext& process, GuestMemory& memory) {
        // Change only self and the implicit block argument. The tail branch
        // preserves the guest caller's LR, stack arguments, x8 and SIMD ABI.
        static const auto instructions = [] {
            std::array<std::uint32_t, literal / 4> words{};
            for (std::uint32_t i = 0; i < slots; ++i) {
                const auto pc = i * stride;
                words[pc / 4]     = 0xaa0003e1; // mov x1, x0
                words[pc / 4 + 1] = 0x58000010 | ((literal - pc - 4) / 4 << 5); // ldr x16, table
                words[pc / 4 + 2] = 0xf9400200 | (i << 10); // ldr x0, [x16, #i*8]
                words[pc / 4 + 3] = 0xb4000000 | ((trap - pc - 12) / 4 << 5); // cbz x0, retired
                words[pc / 4 + 4] = 0xf9400810; // ldr x16, [x0, #16] (Block_layout.invoke)
                words[pc / 4 + 5] = 0xd61f0200; // br x16
            }
            words[trap / 4] = 0xd4200000; // brk #0: removed or unpublished IMP
            return words;
        }();
        const auto code = process.allocate_guest(page_size, page_size);
        Address table{};
        try {
            table = process.allocate_guest(slots * 8, 8);
            memory.fill_bytes(table, 0, slots * 8);
            memory.write_bytes(code, std::span(reinterpret_cast<const std::uint8_t*>(instructions.data()), literal));
            memory.write64(code + literal, table);
            memory.set_memory_access(code, true, false, true);
            auto& page = pages_.try_emplace(code).first->second;
            page.code = code;
            page.table = table;
            return page;
        } catch (...) {
            if (table) process.release_guest(table);
            process.release_guest(code);
            throw;
        }
    }

public:
    Address publish(ProcessContext& process, GuestMemory& memory, Address block) {
        std::lock_guard lock(mutex_);
        if (!current_ || current_->used == slots) current_ = &new_page(process, memory);
        const auto index = current_->used;
        memory.write64(current_->table + index * 8, block);
        current_->blocks[index] = block;
        ++current_->used;
        return current_->code + index * stride;
    }

    // imp_getBlock borrows its result. Callers must quiesce in-flight calls
    // and uses of that result before imp_removeBlock releases the copy. A
    // cleared slot stops later dispatches, including cached method pointers.
    Address lookup(Address imp, GuestMemory* revoke = nullptr) {
        std::lock_guard lock(mutex_);
        const auto offset = imp % page_size;
        const auto page = pages_.find(imp - offset);
        if (page == pages_.end() || offset % stride || offset / stride >= page->second.used) return 0;
        const auto index = static_cast<std::size_t>(offset / stride);
        const auto block = page->second.blocks[index];
        if (block && revoke) {
            revoke->write64(page->second.table + index * 8, 0);
            page->second.blocks[index] = 0;
        }
        return block;
    }
};

// Grapheme cluster continuation (an approximation of UAX #29).
bool extends_cluster(std::uint32_t c) {
    return (c >= 0x0300 && c <= 0x036f) || (c >= 0x0483 && c <= 0x0489) || (c >= 0x0591 && c <= 0x05bd) ||
        (c >= 0x0610 && c <= 0x061a) || (c >= 0x064b && c <= 0x065f) || (c >= 0x0900 && c <= 0x0903) ||
        (c >= 0x093a && c <= 0x094f) || (c >= 0x1ab0 && c <= 0x1aff) || (c >= 0x1dc0 && c <= 0x1dff) ||
        (c >= 0x20d0 && c <= 0x20ff) || (c >= 0xfe00 && c <= 0xfe0f) || (c >= 0xfe20 && c <= 0xfe2f) ||
        (c >= 0x1f3fb && c <= 0x1f3ff) || (c >= 0xe0020 && c <= 0xe007f) || (c >= 0xe0100 && c <= 0xe01ef) || c == 0x200c;
}
bool regional_indicator(std::uint32_t c) { return c >= 0x1f1e6 && c <= 0x1f1ff; }

// The code point at `index` and its length in UTF-16 units.
std::pair<std::uint32_t, std::size_t> code_point(const std::vector<std::uint16_t>& units, std::size_t index) {
    const auto unit = units[index];
    if (unit >= 0xd800 && unit <= 0xdbff && index + 1 < units.size() && units[index + 1] >= 0xdc00 && units[index + 1] <= 0xdfff)
        return {0x10000 + ((unit - 0xd800u) << 10) + (units[index + 1] - 0xdc00u), 2};
    return {unit, 1};
}

// Cluster boundaries of `units` (start offsets, plus units.size()).
std::vector<std::size_t> cluster_starts(const std::vector<std::uint16_t>& units, bool composed_only) {
    std::vector<std::size_t> starts;
    std::size_t index = 0;
    while (index < units.size()) {
        starts.push_back(index);
        auto [c, length] = code_point(units, index);
        index += length;
        bool joined = false;
        unsigned regional = regional_indicator(c) ? 1 : 0;
        while (index < units.size()) {
            const auto [next, next_length] = code_point(units, index);
            if (extends_cluster(next)) { index += next_length; continue; }
            if (composed_only) break;
            if (next == 0x200d) { index += next_length; joined = true; continue; }
            if (joined) { index += next_length; joined = false; continue; }
            if (regional == 1 && regional_indicator(next)) { index += next_length; regional = 2; continue; }
            break;
        }
    }
    starts.push_back(units.size());
    return starts;
}


} // namespace

void KitProvider::install_foundation() {
    // ---------------------------------------------------------------- Blocks in CF collections
    // Blocks are Objective-C objects (NSBlock subclasses). CF meets them as
    // collection values: a heap block joins the object store as a forwarding
    // record (retain = _Block_copy, release = _Block_release; the record goes
    // with the block's last reference); stack and global blocks are not
    // reference counted, as on Darwin. Hash and equality are pointer identity.
    {
        std::vector<Address> block_classes;
        for (const auto* name : {"__NSConcreteMallocBlock", "__NSConcreteStackBlock", "__NSConcreteGlobalBlock", "__NSConcreteAutoBlock",
                                 "__NSConcreteFinalizingBlock"})
            if (const auto found = process.resolve(fill::libsystem, name)) block_classes.push_back(found->address);
        constexpr std::uint32_t block_needs_free = 1U << 24, block_refcount_mask = 0xfffe;
        cf.add_foreign_adopter([this, block_classes](std::uint64_t address) {
            auto& m = memory();
            const auto isa = m.read64(address);
            if (std::find(block_classes.begin(), block_classes.end(), isa) == block_classes.end()) return false;
            if (!(m.read32(address + 8) & block_needs_free)) {
                process.objects().adopt(address, 32, isa, ObjectKind::instance, nullptr, true);
                return true;
            }
            process.objects().adopt_forwarding(address, 32, isa,
                [this](std::uint64_t block) { static_cast<void>(call(fill::libsystem, "__Block_copy", {block})); },
                [this](std::uint64_t block) {
                    const auto references = (memory().read32(block + 8) & block_refcount_mask) >> 1;
                    static_cast<void>(call(fill::libsystem, "__Block_release", {block}));
                    return references <= 1;   // that release freed the block
                });
            return true;
        });
    }

    // Strings, arrays, dictionaries and sets implemented by guest code: instances of guest classes that inherit
    // from NSString, NSArray, NSDictionary or NSSet. Swift's bridged strings and collections are such objects, and CF meets
    // them as arguments (a dictionary key, a notification name, registered defaults). Each joins the object
    // store as a forwarding record (CoreFoundation::adopt_guest_string/_array/_dictionary): retain and release
    // are the object's own -retain/-release, and its contents are read through the class cluster's primitive
    // methods (-length/-getCharacters:range:, -count/-objectAtIndex:, -count/-keyEnumerator/-objectForKey:),
    // again at every lookup; CF's single-element collection accessors send -count, -objectAtIndex: and
    // -objectForKey: to the object instead. CFSet uses -count, -member: and -objectEnumerator directly.
    // A class with a guest mutation primitive (its own, or inherited
    // from a guest subclass of the mutable class) can't be followed by CF, so it stops.
    {
        enum class Cluster { string, array, dictionary, set };
        struct Base { Cluster cluster; Address cls, mutable_cls, mutation; const char* noun; };
        std::vector<Base> bases;
        for (const auto& [cluster, name, mutable_name, mutation, noun] : {
                 std::tuple{Cluster::string, "NSString", "NSMutableString", "replaceCharactersInRange:withString:", "string"},
                 std::tuple{Cluster::array, "NSArray", "NSMutableArray", "replaceObjectAtIndex:withObject:", "array"},
                 std::tuple{Cluster::dictionary, "NSDictionary", "NSMutableDictionary", "setObject:forKey:", "dictionary"},
                 std::tuple{Cluster::set, "NSSet", "NSMutableSet", "addObject:", "set"}})
            if (const auto cls = objc.find_class(name)) bases.push_back({cluster, cls, objc.find_class(mutable_name), objc.selector(mutation), noun});
        const auto retain = objc.selector("retain"), release = objc.selector("release"), retain_count = objc.selector("retainCount");
        const auto note_associated = objc.selector("_noteAssociatedObjects");
        const auto length = objc.selector("length"), get_characters = objc.selector("getCharacters:range:");
        const auto count = objc.selector("count"), object_at = objc.selector("objectAtIndex:");
        const auto key_enumerator = objc.selector("keyEnumerator"), next_object = objc.selector("nextObject");
        const auto object_for_key = objc.selector("objectForKey:");
        const auto class_name = [this](Address cls) {
            std::string name;
            const auto text = call(libobjc, "_class_getName", {cls});
            for (Address at = text; at && name.size() < 256; ++at) {
                const auto c = memory().read8(at);
                if (!c) break;
                name.push_back(static_cast<char>(c));
            }
            return name;
        };
        const auto element_count = [this, count](Address object, const char* noun) {
            const auto n = objc.send(object, count).x0;
            if (n > (1ULL << 28)) throw std::runtime_error(std::string("Alchemy CoreFoundation: a guest ") + noun + " reported an impossible count");
            return n;
        };
        const auto read_string = [this, length, get_characters](Address object) {
            const auto n = objc.send(object, length).x0;
            std::vector<std::uint16_t> units(static_cast<std::size_t>(n));
            if (n == 0) return units;
            if (n > (1ULL << 30)) throw std::runtime_error("Alchemy CoreFoundation: a guest string reported an impossible length");
            const auto buffer = process.allocate_guest(n * 2, 8);
            CallRegs registers{};
            registers.x[2] = buffer;
            registers.x[3] = 0;
            registers.x[4] = n;
            try { static_cast<void>(objc.send(object, get_characters, registers)); }
            catch (...) { process.release_guest(buffer); throw; }
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(n * 2));
            memory().read_bytes(buffer, bytes);
            process.release_guest(buffer);
            for (std::size_t at = 0; at < units.size(); ++at) units[at] = static_cast<std::uint16_t>(bytes[at * 2] | bytes[at * 2 + 1] << 8);
            return units;
        };
        // The elements as the collection answers them (Swift bridges each lazily and keeps it with the collection).
        const auto read_array = [this, element_count, object_at](Address object) {
            std::vector<Address> values(static_cast<std::size_t>(element_count(object, "array")));
            for (std::size_t at = 0; at < values.size(); ++at) {
                CallRegs registers{};
                registers.x[2] = at;
                values[at] = objc.send(object, object_at, registers).x0;
            }
            return values;
        };
        const auto read_dictionary = [this, element_count, key_enumerator, next_object, object_for_key](Address object) {
            const auto n = element_count(object, "dictionary");
            std::vector<std::pair<Address, Address>> entries;
            entries.reserve(static_cast<std::size_t>(n));
            const auto keys = objc.send(object, key_enumerator).x0;
            while (const auto key = keys ? objc.send(keys, next_object).x0 : 0) {
                if (entries.size() == n) throw std::runtime_error("Alchemy CoreFoundation: a guest dictionary enumerated more keys than its count");
                CallRegs registers{};
                registers.x[2] = key;
                entries.emplace_back(key, objc.send(object, object_for_key, registers).x0);
            }
            if (entries.size() != n) throw std::runtime_error("Alchemy CoreFoundation: a guest dictionary enumerated fewer keys than its count");
            return entries;
        };
        // CF's single-element accessors ask the collection itself, as CF does for an Objective-C collection.
        const auto array_count = [element_count](Address object) { return element_count(object, "array"); };
        const auto dictionary_count = [element_count](Address object) { return element_count(object, "dictionary"); };
        const auto element_at = [this, object_at](Address object, Address index) {
            CallRegs registers{};
            registers.x[2] = index;
            return objc.send(object, object_at, registers).x0;
        };
        const auto value_for_key = [this, object_for_key](Address object, Address key) {
            CallRegs registers{};
            registers.x[2] = key;
            return objc.send(object, object_for_key, registers).x0;
        };
        cf.add_foreign_adopter([this, bases, retain, release, retain_count, note_associated, class_name, read_string, read_array,
                                read_dictionary, array_count, dictionary_count, element_at, value_for_key](Address address) {
            Address isa{};
            try { isa = memory().read64(address); } catch (const std::exception&) { return false; }
            if (!isa || !(call(libobjc, "_object_isClass", {isa}) & 0xff)) return false;
            const Base* base = nullptr;
            bool mutable_subclass = false;
            for (auto cls = isa; cls && !base; cls = call(libobjc, "_class_getSuperclass", {cls}))
                for (const auto& candidate : bases) {
                    if (cls == candidate.mutable_cls) mutable_subclass = true;
                    if (cls == candidate.cls) base = &candidate;
                }
            if (!base) return false;
            const auto own = [&](Address sel) {
                return call(libobjc, "_class_getMethodImplementation", {isa, sel}) != call(libobjc, "_class_getMethodImplementation", {base->cls, sel});
            };
            if (mutable_subclass || own(base->mutation))
                throw std::runtime_error("Alchemy CoreFoundation: " + class_name(isa) + " is a mutable " + base->noun +
                    " implemented by guest code; CoreFoundation can't follow its changes");
            // Its reference count must be its own: the class cluster's -retain would come back to this record.
            if (!own(retain) || !own(release) || !own(retain_count)) return false;
            // Inherited NSSet primitives would try to read the provider's native SetState.
            if (base->cluster == Cluster::set && (!own(objc.selector("count")) || !own(objc.selector("member:")) ||
                                                !own(objc.selector("objectEnumerator")))) return false;
            // The record is runtime state attached to the object, as an associated object is: Swift's objects
            // answer -_noteAssociatedObjects (objc4 sends it for associated objects) by running
            // objc_destructInstance when they are freed, which retires the record (ObjectStore::note_destructed).
            // An object that can't be told so isn't adopted.
            if (!objc.responds(address, note_associated)) return false;
            static_cast<void>(objc.send(address, note_associated));
            auto forward_retain = [this, retain](Address object) { static_cast<void>(objc.send(object, retain)); };
            // -retainCount before -release says whether this release ends the object. Another thread of the runtime
            // that owns it can race that; the record also leaves the store when the object is destructed (see
            // -_noteAssociatedObjects above) or its address holds another object.
            auto forward_release = [this, release, retain_count](Address object) {
                const auto references = objc.send(object, retain_count).x0;
                static_cast<void>(objc.send(object, release));
                return references <= 1;
            };
            switch (base->cluster) {
            case Cluster::string: cf.adopt_guest_string(address, isa, read_string, forward_retain, forward_release); break;
            case Cluster::array: cf.adopt_guest_array(address, isa, read_array, forward_retain, forward_release, array_count, element_at); break;
            case Cluster::dictionary:
                cf.adopt_guest_dictionary(address, isa, read_dictionary, forward_retain, forward_release, dictionary_count, value_for_key);
                break;
            case Cluster::set: {
                auto payload = std::make_shared<GuestSetPayload>();
                payload->type_id = static_cast<Address>(fill::TypeId::cf_set);
                payload->retain_count = [this, retain_count](Address object) { return objc.send(object, retain_count).x0; };
                process.objects().adopt_forwarding(address, 16, isa, std::move(forward_retain), std::move(forward_release),
                                                   ObjectKind::instance, std::move(payload));
                break;
            }
            }
            return true;
        });
    }

    // ---------------------------------------------------------------- CoreFoundation
    // void CFDictionaryApplyFunction(dict, CFDictionaryApplierFunction applier, void *context)
    raw(core_foundation, "_CFDictionaryApplyFunction", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0] || !s.x[1]) return;
        const auto applier = s.x[1], context = s.x[2];
        for (const auto& [key, value] : cf.dictionary_entries(s.x[0])) {
            const std::array<Address, 3> arguments{key, value, context};
            static_cast<void>(bridge->call_address(applier, arguments));
        }
    });
    // CFPreferencesAppValueIsForced: cf_preferences.cpp (managed preferences).
    // void CFStringAppend(CFMutableStringRef, CFStringRef)
    raw(core_foundation, "_CFStringAppend", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0] || !s.x[1]) return;
        if (objc.responds(s.x[0], objc.selector("appendString:"))) {
            CallRegs registers{};
            registers.x[2] = s.x[1];
            static_cast<void>(objc.send(s.x[0], "appendString:", registers));
            return;
        }
        if (!cf.is_mutable(s.x[0])) throw std::runtime_error("Alchemy: CFStringAppend on an immutable string");
        auto units = cf.units(s.x[0]);
        const auto more = cf.units(s.x[1]);
        units.insert(units.end(), more.begin(), more.end());
        cf.replace_string_units(s.x[0], std::move(units));
    });
    // CFArrayRef CFStringCreateArrayWithFindResults(alloc, string, find, CFRange (x3, x4), options):
    // an array of CFRange pointers (NULL when nothing is found). The ranges live
    // in one guest block owned by the array's lifetime (never reused).
    raw(core_foundation, "_CFStringCreateArrayWithFindResults", [this](CpuState& s, GuestMemory& m) {
        const auto string = s.x[1], find = s.x[2];
        auto location = s.x[3];
        const auto end = s.x[3] + s.x[4];
        const auto options = s.x[5];
        if (!string || !find) { s.x[0] = 0; return; }
        const auto result = process.allocate_guest(16);
        std::vector<std::pair<std::uint64_t, std::uint64_t>> found;
        while (location < end) {
            if (!(call(core_foundation, "_CFStringFindWithOptions", {string, find, location, end - location, options & ~std::uint64_t{4}, result}) & 0xff))
                break;
            const auto at = m.read64(result), length = m.read64(result + 8);
            found.emplace_back(at, length);
            location = at + std::max<std::uint64_t>(length, 1);
        }
        process.release_guest(result);
        if (found.empty()) { s.x[0] = 0; return; }
        if (options & 4) std::reverse(found.begin(), found.end());   // kCFCompareBackwards
        const auto block = process.allocate_guest(found.size() * 16);
        std::vector<Address> values;
        for (std::size_t i = 0; i < found.size(); ++i) {
            m.write64(block + i * 16, found[i].first);
            m.write64(block + i * 16 + 8, found[i].second);
            values.push_back(block + i * 16);
        }
        const auto pointers = process.allocate_guest(values.size() * 8);
        for (std::size_t i = 0; i < values.size(); ++i) m.write64(pointers + i * 8, values[i]);
        s.x[0] = call(core_foundation, "_CFArrayCreate", {s.x[0], pointers, values.size(), 0});
        process.release_guest(pointers);
    });
    // CFRange CFStringGetRangeOfCharacterClusterAtIndex(string, index, type) (x0, x1).
    // kCFStringComposedCharacterCluster (2) groups only combining sequences.
    raw(core_foundation, "_CFStringGetRangeOfCharacterClusterAtIndex", [this](CpuState& s, GuestMemory&) {
        const auto units = s.x[0] ? cf.units(s.x[0]) : std::vector<std::uint16_t>{};
        const auto index = s.x[1];
        if (index >= units.size()) { s.x[0] = index; s.x[1] = 0; return; }
        const auto starts = cluster_starts(units, s.x[2] == 2);
        for (std::size_t i = 0; i + 1 < starts.size(); ++i)
            if (index >= starts[i] && index < starts[i + 1]) { s.x[0] = starts[i]; s.x[1] = starts[i + 1] - starts[i]; return; }
        s.x[0] = index;
        s.x[1] = 1;
    });
    string(core_foundation, "_NSURLHasHiddenExtensionKey", "NSURLHasHiddenExtensionKey");
    string(core_foundation, "_NSURLIsExcludedFromBackupKey", "NSURLIsExcludedFromBackupKey");
    string(core_foundation, "__kCFBundleNumericVersionKey", "CFBundleNumericVersion");
    raw(core_foundation, "__CFURLCopyPropertyListRepresentation", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        const auto text = call(core_foundation, "_CFURLGetString", {s.x[0]});
        const auto absolute = call(core_foundation, "_CFURLCopyAbsoluteURL", {s.x[0]});
        const auto absolute_text = absolute ? call(core_foundation, "_CFURLGetString", {absolute}) : text;
        const auto key = cf.string("_CFURLString"), type_key = cf.string("_CFURLStringType"), type = cf.integer(15);
        const std::array<std::pair<std::uint64_t, std::uint64_t>, 2> entries{{{key, absolute_text}, {type_key, type}}};
        s.x[0] = cf.dictionary(entries);
        release(type);
        release(type_key);
        release(key);
        release(absolute);
    });
    raw(core_foundation, "__CFURLCreateFromPropertyListRepresentation", [this](CpuState& s, GuestMemory&) {
        const auto plist = s.x[1];
        if (!plist || !bridge->is_dictionary(plist)) { s.x[0] = 0; return; }
        const auto key = cf.string("_CFURLString");
        const auto text = cf.dictionary_value(plist, key);
        release(key);
        s.x[0] = text && bridge->is_string(text) ? call(core_foundation, "_CFURLCreateWithString", {s.x[0], text, 0}) : 0;
    });

    // ---------------------------------------------------------------- Foundation
    string(foundation, "_NSProgressFileOperationKindDownloading", "NSProgressFileOperationKindDownloading");
    string(foundation, "_NSUserActivityTypeBrowsingWeb", "NSUserActivityTypeBrowsingWeb");
    const auto query_item = cls(foundation, "NSURLQueryItem", "NSObject");
    object_properties(query_item, {"name", "value"});
    method(query_item, "initWithName:value:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "name", s.x[2]);
        store(s.x[0], "value", s.x[3]);
    });
    method(query_item, "queryItemWithName:value:", [this](CpuState& s, GuestMemory&) {
        const auto object = create(s.x[0]);
        store(object, "name", s.x[2]);
        store(object, "value", s.x[3]);
        s.x[0] = bridge->autorelease(object);
    }, true);
    method(query_item, "copyWithZone:", [this](CpuState& s, GuestMemory&) { s.x[0] = retain(s.x[0]); });   // immutable
    const auto activity = cls(foundation, "NSUserActivity", "NSObject");
    object_properties(activity, {"activityType", "title", "userInfo", "webpageURL", "referrerURL", "keywords",
                                 "requiredUserInfoKeys", "expirationDate", "persistentIdentifier", "targetContentIdentifier"});
    integer_properties(activity, {"needsSave", "eligibleForHandoff", "eligibleForSearch", "eligibleForPublicIndexing",
                                  "supportsContinuationStreams"});
    weak_properties(activity, {"delegate"});
    method(activity, "initWithActivityType:", [this](CpuState& s, GuestMemory&) {
        store(s.x[0], "activityType", s.x[2]);
        store_integer(s.x[0], "eligibleForHandoff", 1);
    });
    // No Handoff: an activity becomes current without being published anywhere.
    for (const auto* selector : {"becomeCurrent", "resignCurrent", "invalidate"})
        method(activity, selector, [](CpuState&, GuestMemory&) {}, false, "v@:");
    method(activity, "addUserInfoEntriesFromDictionary:", [this](CpuState& s, GuestMemory&) {
        const auto current = stored(s.x[0], "userInfo");
        const auto merged = current ? cf.mutable_copy(current)
                                    : call(core_foundation, "_CFDictionaryCreateMutable", {0, 0,
                                          symbol(core_foundation, "_kCFTypeDictionaryKeyCallBacks"),
                                          symbol(core_foundation, "_kCFTypeDictionaryValueCallBacks")});
        if (s.x[2]) for (const auto& [key, value] : cf.dictionary_entries(s.x[2]))
            static_cast<void>(call(core_foundation, "_CFDictionarySetValue", {merged, key, value}));
        store(s.x[0], "userInfo", merged);
        release(merged);
    }, false, "v@:@");
    // ---------------------------------------------------------------- CFNetwork
    // Foundation classes that newer SDKs link from the framework that now
    // holds them: URL loading from CFNetwork, NSMethodSignature from
    // CoreFoundation, NSUserActivity from CoreServices.
    for (const auto& [library, name] : std::initializer_list<std::pair<std::string_view, const char*>>{
             {cf_network, "NSURLRequest"}, {cf_network, "NSMutableURLRequest"}, {cf_network, "NSHTTPURLResponse"},
             {cf_network, "NSURLSession"}, {cf_network, "NSURLSessionConfiguration"}, {cf_network, "NSURLProtocol"},
             {fill::core_foundation, "NSMethodSignature"}, {fill::core_services, "NSUserActivity"}})
        if (const auto existing = objc.find_class(name); existing && !has(library, std::string("_OBJC_CLASS_$_") + name)) {
            process.install_export(std::string(library), std::string("_OBJC_CLASS_$_") + name, {existing, ExportKind::data});
            process.install_export(std::string(library), std::string("_OBJC_METACLASS_$_") + name,
                                   {process.main_engine().read64(existing), ExportKind::data});
        }
    // NSURLConnection (deprecated since macOS 10.11): the class exists, so
    // images that reference it load (Squirrel, ReactiveObjC); loading through
    // it stops. URL loading is NSURLSession's (darwin/network/loading.cpp).
    const auto connection = cls(cf_network, "NSURLConnection", "NSObject");
    for (const auto& [selector, class_method] : std::initializer_list<std::pair<const char*, bool>>{
             {"sendSynchronousRequest:returningResponse:error:", true}, {"sendAsynchronousRequest:queue:completionHandler:", true},
             {"connectionWithRequest:delegate:", true}, {"canHandleRequest:", true}, {"initWithRequest:delegate:", false},
             {"initWithRequest:delegate:startImmediately:", false}, {"start", false}})
        method(connection, selector, [selector, class_method](CpuState&, GuestMemory&) {
            throw std::runtime_error(std::string("Alchemy: ") + (class_method ? "+" : "-") + "[NSURLConnection " + selector +
                                     "] is unsupported (URL loading is NSURLSession's)");
        }, class_method);
    float_constant(cf_network, "_NSURLSessionTaskPriorityDefault", 0.5f);
    float_constant(cf_network, "_NSURLSessionTaskPriorityLow", 0.25f);
    float_constant(cf_network, "_NSURLSessionTaskPriorityHigh", 0.75f);

    // ---------------------------------------------------------------- libobjc
    // Block copy/dispose helpers can reenter libobjc. Run both outside the
    // table lock, including the release on a failed publication.
    auto trampolines = std::make_shared<BlockImps>();
    raw(libobjc, "_imp_implementationWithBlock", [this, trampolines](CpuState& s, GuestMemory& m) {
        const auto block = bridge->block_copy(s.x[0]);
        if (!block) { s.x[0] = 0; return; }
        try { s.x[0] = trampolines->publish(process, m, block); }
        catch (...) { bridge->block_release(block); throw; }
    });
    raw(libobjc, "_imp_getBlock", [trampolines](CpuState& s, GuestMemory&) {
        s.x[0] = trampolines->lookup(s.x[0]);
    });
    raw(libobjc, "_imp_removeBlock", [this, trampolines](CpuState& s, GuestMemory& m) {
        const auto block = trampolines->lookup(s.x[0], &m);
        if (!block) { s.x[0] = 0; return; }
        bridge->block_release(block);
        s.x[0] = 1;
    });
    // void objc_copyCppObjectAtomic(void *dest, const void *src, void (*copyHelper)(void *dest, const void *source))
    auto stripes = std::make_shared<std::array<std::mutex, 16>>();
    raw(libobjc, "_objc_copyCppObjectAtomic", [this, stripes](CpuState& s, GuestMemory&) {
        const auto dest = s.x[0], source = s.x[1], helper = s.x[2];
        auto& first = (*stripes)[(dest >> 4) & 15];
        auto& second = (*stripes)[(source >> 4) & 15];
        std::unique_lock lock_first(first, std::defer_lock), lock_second(second, std::defer_lock);
        if (&first == &second) lock_first.lock();
        else std::lock(lock_first, lock_second);
        const std::array<Address, 2> arguments{dest, source};
        static_cast<void>(bridge->call_address(helper, arguments));
    });
}

} // namespace alchemy::gui::values
