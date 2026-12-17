#include "alchemy/objc_runtime.hpp"
#include "alchemy/objc_isa.hpp"
#include "alchemy/objc_metadata.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/hash_map.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/registration_audit.hpp"
#include "objc/exception_handlers.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <exception>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <functional>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <shared_mutex>
#include <span>
#include <sstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>

namespace alchemy {
void install_objc_hash_tables(ProcessContext&);
namespace {
using Address = std::uint64_t;
constexpr Address class_rw_tag = 1ULL << 63;
constexpr Address class_data_pointer_mask = ~(class_rw_tag | 7ULL); // class_data_bits_t flags and the rw pointer tag
// Legacy Swift Objective-C protocol names contain two byte-counted
// identifiers, or the Swift standard library substitution for the module.
// Leave unsupported and malformed names available under their original spelling.
std::string swift_protocol_name(std::string_view name) {
    if (!name.starts_with("_TtP") || !name.ends_with('_')) return {};
    name.remove_prefix(4);
    name.remove_suffix(1);
    const auto identifier = [&name]() -> std::string_view {
        if (name.empty() || name.front() == '0') return {};
        std::size_t length{};
        const auto end = name.data() + name.size();
        const auto [start, error] = std::from_chars(name.data(), end, length);
        if (error != std::errc{} || !length || length > static_cast<std::size_t>(end - start)) return {};
        name.remove_prefix(static_cast<std::size_t>(start - name.data()) + length);
        return {start, length};
    };
    std::string_view module;
    if (name.starts_with('s')) {
        module = "Swift";
        name.remove_prefix(1);
    } else module = identifier();
    const auto type = identifier();
    if (module.empty() || type.empty() || !name.empty()) return {};
    return std::string(module) + "." + std::string(type);
}
std::string text(const transmute::GuestMemory& memory, Address address) {
    if (!address) throw std::runtime_error("Objective-C requires a nonnull string");
    bool terminated{};
    const auto bytes = memory.read_string(address, 1, 65536, &terminated);
    if (!terminated) throw std::runtime_error("Objective-C string exceeds 65536 bytes");
    return {bytes.begin(), bytes.end()};
}
// Encoded from the independently authored runtime/objc/dispatch.S: objc_msgSend
// at offset 0, objc_msgSendSuper2 and objc_msgSendSuper at the offsets below,
// then the lookup helper's address as a literal.
constexpr std::array<std::uint32_t, 76> dispatcher{
    0xd280000f, 0xf100001f, 0x5400034d, 0xaa0003ee, 0xf940000d, 0x3600004d, 0x927dadad, 0xb40004ed,
    0xa9412daa, 0xeb0d017f, 0x54000481, 0xd370fd4b, 0xf240bd4a, 0x54000420, 0xd343fc2c, 0xca41358c,
    0x8a0b018c, 0x8b0c1149, 0xf9400131, 0xeb01023f, 0x540000a1, 0xf9400530, 0xb4000310, 0xaa0e03e0,
    0xd61f0200, 0xb40002b1, 0x9100058c, 0x17fffff5, 0x5400024b, 0xd2800001, 0x4f00e400, 0x4f00e401,
    0x4f00e402, 0x4f00e403, 0xd65f03c0, 0xd280002f, 0xa940340e, 0xb400012e, 0xf94005ad, 0xb40000ed,
    0x17ffffe0, 0xd280004f, 0xa940340e, 0xb400006e, 0xb400004d, 0x17ffffdb, 0xd10383ff, 0xa90007e0,
    0xa9010fe2, 0xa90217e4, 0xa9031fe6, 0xa9047be8, 0xad0287e0, 0xad038fe2, 0xad0497e4, 0xad059fe6,
    0xf9006bef, 0xaa0f03e2, 0x58000250, 0xd63f0200, 0xaa0003f0, 0xf9406bef, 0xad4287e0, 0xad438fe2,
    0xad4497e4, 0xad459fe6, 0xa94007e0, 0xa9410fe2, 0xa94217e4, 0xa9431fe6, 0xa9447be8, 0x910383ff,
    0xb400004f, 0xf9400000, 0xd61f0200, 0xd503201f};
constexpr std::uint64_t dispatcher_super2 = 0x8c, dispatcher_super = 0xa4, dispatcher_literal = 0x130;
constexpr std::size_t dispatcher_slow = 46;
static_assert(dispatcher.size() * 4 == dispatcher_literal && dispatcher_literal % 8 == 0);
static_assert(dispatcher[dispatcher_super2 / 4] == 0xd280002f && dispatcher[dispatcher_super / 4] == 0xd280004f);
constexpr std::array<std::uint32_t, 7> nil_code{
    0xd2800000, 0xd2800001, 0x4f00e400, 0x4f00e401, 0x4f00e402, 0x4f00e403, 0xd65f03c0};
// The dispatcher's frame: stp x8, x30, [sp, #64] stores the caller's LR here,
// relative to the SP its lookup helper sees.
constexpr std::uint64_t dispatcher_saved_lr = 72;
// In the slow dispatcher, x30 points to the instruction just after the
// lookup call. Its 224-byte guest frame has one unused word after x15.
constexpr std::size_t dispatcher_resume = 60 * 4;
static_assert(dispatcher[dispatcher_resume / 4 - 1] == 0xd63f0200 && dispatcher[dispatcher_resume / 4] == 0xaa0003f0);
constexpr std::array<std::uint32_t, 10> initializer_stub{
    0xf9006ffe, // str x30, [sp, #216]
    0xd63f0040, // blr x2                     (+initialize IMP)
    0x58000110, // ldr x16, finish
    0xd63f0200, // blr x16
    0xa94007e0, // ldp x0, x1, [sp]           (original receiver and selector)
    0xf9406be2, // ldr x2, [sp, #208]         (normal dispatch)
    0xf9406ffe, // ldr x30, [sp, #216]
    0x580000b0, // ldr x16, lookup
    0xd61f0200, // br x16                     (retry with the original frame)
    0xd503201f  // nop                        (two aligned literals follow)
};

// Per-class method cache, shared with dispatch.S: class + 16 holds
// (mask << 48) | buckets, class + 24 the class's own address once it has had
// a cache. Buckets are {SEL, IMP}; selectors probe linearly from
// ((sel >> 3) ^ (sel >> 13)) & mask.
constexpr std::uint64_t cache_word = 16, cache_check = 24;
constexpr std::uint64_t cache_buckets_mask = (1ULL << 48) - 1;
constexpr std::uint32_t cache_initial = 8, cache_maximum = 4096;
constexpr std::uint64_t cache_index(Address sel) noexcept { return (sel >> 3) ^ (sel >> 13); }

// Clang Blocks ABI flag word (block + 8).
constexpr std::uint32_t block_needs_free = 1U << 24, block_refcount_mask = 0xfffe;
constexpr auto system_library = "/usr/lib/libSystem.B.dylib";

std::string host_environment(const char* name) {
    std::string value;
#ifdef _MSC_VER
    char* buffer = nullptr;
    std::size_t length = 0;
    if (_dupenv_s(&buffer, &length, name) == 0 && buffer) {
        value = buffer;
        std::free(buffer);
    }
#else
    if (const char* buffer = std::getenv(name)) value = buffer;
#endif
    return value;
}

enum class DiagnosticMode { off, report, fatal };

DiagnosticMode parse_option(std::string value) {
    for (auto& ch : value) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (value == "fatal" || value == "halt") return DiagnosticMode::fatal;
    // Darwin's fault modes still log the diagnostic. Alchemy does not
    // submit host crash reports for guest runtime errors.
    if (value == "yes" || value == "true" || value == "on" || value == "warn" ||
        value == "1" || value == "y" || value == "fault" ||
        value == "stochastic-fault" || value == "stochasticfault") return DiagnosticMode::report;
    return DiagnosticMode::off;
}

DiagnosticMode debug_option(const ProcessContext& process, std::string_view name,
                            DiagnosticMode fallback = DiagnosticMode::off) {
    for (const auto& entry : process.environment)
        if (entry.size() > name.size() && entry[name.size()] == '=' && entry.starts_with(name))
            return parse_option(entry.substr(name.size() + 1));
    if (!process.child_launch) {
        if (const auto value = host::process::environment(name)) return parse_option(*value);
    }
    return fallback;
}

bool enabled_option(const ProcessContext& process, std::string_view name) {
    return debug_option(process, name) != DiagnosticMode::off;
}

// ALCHEMY_TRACE_OBJC=<comma-separated class-name prefixes>, "*" for all.
struct TraceFilter {
    bool enabled{};
    std::vector<std::string> prefixes;
    bool matches(std::string_view name) const {
        for (const auto& prefix : prefixes) if (prefix == "*" || name.starts_with(prefix)) return true;
        return false;
    }
};
const TraceFilter& trace_filter() {
    static const TraceFilter filter = [] {
        const auto value = host_environment("ALCHEMY_TRACE_OBJC");
        TraceFilter result;
        std::size_t start = 0;
        while (start <= value.size()) {
            const auto end = std::min(value.find(',', start), value.size());
            auto item = value.substr(start, end - start);
            while (!item.empty() && item.front() == ' ') item.erase(item.begin());
            while (!item.empty() && item.back() == ' ') item.pop_back();
            if (!item.empty()) result.prefixes.push_back(std::move(item));
            start = end + 1;
        }
        result.enabled = !result.prefixes.empty();
        return result;
    }();
    return filter;
}

// Address -> host pointer map read without locks by the dispatch path (object
// classification, native IMP lookup). Writers hold the runtime lock. Open
// addressing; an erased key keeps its slot with a null value, and replaced
// tables stay alive because readers may still be probing them.
template <class T>
class AddressMap {
public:
    AddressMap() { rebuild(256); }
    [[nodiscard]] T* find(Address key) const noexcept {
        if (!key) return nullptr;
        const auto* table = current_.load(std::memory_order_acquire);
        for (auto index = slot_of(key, table->mask);; index = (index + 1) & table->mask) {
            const auto& slot = table->slots[index];
            const auto stored = slot.key.load(std::memory_order_acquire);
            if (stored == key) return slot.value.load(std::memory_order_acquire);
            if (!stored) return nullptr;
        }
    }
    void insert(Address key, T* value) {
        if (!key || !value) throw std::logic_error("invalid Objective-C runtime map entry");
        auto* table = current_.load(std::memory_order_relaxed);
        auto* slot = locate(*table, key);
        if (slot->key.load(std::memory_order_relaxed) == key) {
            slot->value.store(value, std::memory_order_release);
            return;
        }
        if ((used_ + 1) * 2 > table->mask + 1) {
            table = rebuild((table->mask + 1) * 2);
            slot = locate(*table, key);
        }
        slot->value.store(value, std::memory_order_relaxed);
        slot->key.store(key, std::memory_order_release);
        ++used_;
    }
    void erase(Address key) {
        auto* slot = locate(*current_.load(std::memory_order_relaxed), key);
        if (slot->key.load(std::memory_order_relaxed) == key) slot->value.store(nullptr, std::memory_order_release);
    }
private:
    struct Slot { std::atomic<Address> key{0}; std::atomic<T*> value{nullptr}; };
    struct Table { std::size_t mask{}; std::unique_ptr<Slot[]> slots; };
    static std::size_t slot_of(Address key, std::size_t mask) noexcept {
        return static_cast<std::size_t>((key * 0x9e3779b97f4a7c15ULL) >> 32) & mask;
    }
    // The key's slot, or the empty slot where it belongs.
    static Slot* locate(Table& table, Address key) noexcept {
        for (auto index = slot_of(key, table.mask);; index = (index + 1) & table.mask) {
            auto& slot = table.slots[index];
            const auto stored = slot.key.load(std::memory_order_relaxed);
            if (stored == key || !stored) return &slot;
        }
    }
    Table* rebuild(std::size_t capacity) {
        auto table = std::make_unique<Table>();
        table->mask = capacity - 1;
        table->slots = std::make_unique<Slot[]>(capacity);
        used_ = 0;
        if (const auto* old = current_.load(std::memory_order_relaxed)) for (std::size_t i = 0; i <= old->mask; ++i) {
            const auto key = old->slots[i].key.load(std::memory_order_relaxed);
            auto* value = old->slots[i].value.load(std::memory_order_relaxed);
            if (!key || !value) continue;
            auto* slot = locate(*table, key);
            slot->value.store(value, std::memory_order_relaxed);
            slot->key.store(key, std::memory_order_relaxed);
            ++used_;
        }
        auto* result = table.get();
        tables_.push_back(std::move(table));
        current_.store(result, std::memory_order_release);
        return result;
    }
    std::atomic<Table*> current_{nullptr};
    std::vector<std::unique_ptr<Table>> tables_;
    std::size_t used_{};
};
}

struct ObjcRuntime::Impl {
    // The guest owns the return path. Neither this priority donation
    // scope nor a pointer into a host stack is sent to the child.
    struct ActiveInitializer {
        ForkState::Initializer saved;
        std::shared_ptr<ThreadContext> thread;
        std::thread::id host = std::this_thread::get_id();
        ThreadContext::PriorityScope priority;
        bool finishing{};
        ActiveInitializer(ForkState::Initializer state, std::shared_ptr<ThreadContext> owner) noexcept
            : saved(state), thread(std::move(owner)), priority(*thread) {}
    };
    struct Method {
        Address descriptor{}, selector{}, implementation{}, types{};
        // A raw IMP write changes message dispatch without notifying optimized
        // runtime entry points. A normal method replacement clears this flag.
        bool root_default{};
        bool dynamic{};
    };
    struct Class {
        Address address{}, meta{}, name_address{}, module{};
        ProcessContext::RuntimeStorage storage;
        std::atomic<Address> super{};
        std::string name;
        std::atomic<std::uint32_t> size{16};
        std::uint32_t instance_start{};
        // A root patch must not slide ivars between reading the size and
        // publishing the new object. No guest callbacks under this lock.
        mutable std::shared_mutex allocation_mutex;
        bool root_expanded{}; // protected by allocation_mutex
        bool metaclass{};
        bool shared_meta{};     // objc_duplicateClass shares the original's metaclass
        std::atomic<bool> registered{true};
        bool protocol_marker{}; // The shared class-map entry of protocol objects; not a class.
        bool block{};           // A Blocks isa class: its objects live outside the object store.
        bool native{};          // Registered by a host provider (native_class).
        bool constructed{};     // Created with objc_allocateClassPair.
        bool disposable{};      // A guest-owned runtime pair, including a duplicate.
        bool generation_pending{}; // A provider can preinstall a class long before guest realization.
        // Swift class metadata (class_t data bits FAST_IS_SWIFT_*). A class
        // with a Swift metadata initializer has no layout until that
        // initializer publishes it through _objc_realizeClassFromSwift.
        bool swift{};
        Address swift_initializer{};
        std::atomic<bool> swift_pending{false};
        std::thread::id swift_owner;
        bool forbids_associated_objects{};   // RO_FORBIDS_ASSOCIATED_OBJECTS (subclasses inherit it)
        bool custom_dealloc_initiation{};    // Inherited at final release, including by existing subclasses.
        std::atomic<Address> flags_address{};
        std::map<Address, Method> methods;
        bool has_dynamic_methods{};
        // A category can hide a method from dispatch while its Method remains
        // visible to reflection. Keep descriptors in order of replacement.
        std::vector<Address> shadowed_methods;
        std::vector<ObjcIvarInfo> ivars;
        // Declared properties (a metaclass's are the class properties):
        // category properties first, then baseProperties, as objc4's attachLists.
        std::vector<ObjcPropertyInfo> properties;
        std::vector<Address> protocols; // Canonical protocols adopted by this class itself.
        std::vector<std::string> native_protocols; // add_native_protocol names, matched when queried.
        std::mutex initialize_mutex;
        std::condition_variable initialize_changed;
        enum class State { fresh, running, waiting_super, complete, failed } state{State::fresh};
        bool initializing() const { return state == State::running || state == State::waiting_super; }
        std::thread::id owner;
        ThreadContext::PriorityScope* initializer_priority{}; // protected by initialize_mutex
        std::unique_ptr<ActiveInitializer> guest_initializer;
        std::exception_ptr initialize_error;
        // Only the initializer's owner links and drains pending subclasses.
        // Class records remain stable even on disposal (retired_classes).
        Class* pending_children{};
        Class* pending_sibling{};
        std::atomic<bool> initialized{}; // This class and its superclasses are ready for cached dispatch.
        // Method cache published at address + 16 (runtime lock).
        Address cache_buckets{};
        std::uint32_t cache_mask{}, cache_occupied{};
        bool cache_disabled{};
        // (generation << 2) | 1 for the root implementations, | 2 for overrides.
        std::atomic<std::uint64_t> default_rr{0}, default_alloc{0}, default_core{0};
        std::atomic<std::uint64_t> missing_weak_notification{0};
        // Published method-cache words in which both weak IMPs were NSObject's.
        std::atomic<Address> root_weak_store_cache{}, root_weak_load_cache{};
        void forget_weak_methods() {
            root_weak_store_cache.store(0, std::memory_order_release);
            root_weak_load_cache.store(0, std::memory_order_release);
        }
        unsigned reported_custom{}; // Last observed custom method groups, under mutex.
        // .cxx_construct IMPs root first and .cxx_destruct IMPs leaf first,
        // valid while hooks_generation matches (runtime lock).
        struct Constructor { Address implementation, superclass; };
        std::vector<Constructor> constructors;
        std::vector<Address> destructors;
        bool permits_packing{}; // cached along with the class hierarchy
        std::uint64_t hooks_generation{};
    };
    // Canonical protocol_t: first definition by name across images wins.
    struct ProtocolMethod {
        Address selector{}, selector_slot{};
        std::string types, extended_types;
    };
    struct Protocol {
        Address address{}, name_address{}, module{};
        std::string name, display_name;
        std::vector<Address> protocols;
        // Required instance, required class, optional instance, optional class.
        std::array<std::vector<ProtocolMethod>, 4> methods;
        // Declared (required) properties: instance, class.
        std::array<std::vector<ObjcPropertyInfo>, 2> properties;
    };
    // A runtime can describe additional Objective-C metadata using an
    // in-memory Mach header. The classes still belong to a real loaded image.
    struct SuppliedImage {
        Address owner_module{};
        ImageRuntimeInfo info;
    };
    struct Image {
        Address header{}, begin{}, end{};
        bool bundle{};
        // A replacement in another image can disappear before a subclass
        // whose original parent belongs to the subclass's own image.
        struct Redirect { Class* owner; Address previous, replacement; };
        std::vector<Redirect> redirects;
        struct Stub { Address initializer{}, target{}; };
        struct DeferredCategory { ObjcCategoryInfo category; std::vector<Address> protocols; };
        std::map<Address, Stub> stubs;
        std::vector<DeferredCategory> deferred_categories;
        std::vector<Address> classes;
        std::vector<Address> future_sources; // static classes redirected to reserved guest addresses
        // Guest pointers and 32-bit ivar offsets rewritten during preparation.
        struct Patch { Address slot, original; std::uint64_t width{8}; };
        std::vector<Patch> slots;
        std::vector<Address> protocols, protocol_aliases;
        std::vector<std::pair<Address, Address>> adopted; // Category protocols: class, protocol.
        std::vector<std::pair<Address, Address>> attached_properties; // Category properties: class, property_t.
        struct Replacement { Address owner, selector; std::optional<Method> previous; Address descriptor; };
        std::vector<Replacement> replaced;
        std::vector<std::pair<Address, Address>> loads;
        std::vector<Address> ignored;   // classes with a missing weak-linked superclass
        Address section_locations{};
        std::shared_ptr<SuppliedImage> supplied;
        bool initialized{}, initializing{};
        std::thread::id owner;
        std::exception_ptr error;
    };
    // objc_sync_enter/objc_sync_exit: one recursive monitor per object.
    struct Monitor {
        std::mutex mutex;
        std::condition_variable changed;
        std::thread::id owner;
        std::uint64_t depth{};
    };
    ProcessContext& process;
    const bool packed_capable, packed_instances;
    std::recursive_mutex mutex;
    std::condition_variable_any image_changed;
    std::map<Address, std::thread::id> resolving_classrefs;
    // Selector names are looked up on every sel_registerName/@selector fixup;
    // `names` stays ordered (objc_copyClassList enumerates it).
    string_hash_map<Address> selectors;
    std::map<std::string, Address, std::less<>> names;
    // Future class storage belongs to this process even when its defining
    // image unloads. Only a completed class enters names or the class table.
    static constexpr std::uint32_t rw_future = 1U << 30;
    struct FutureClass { Address address, data, name_address; };
    std::map<std::string, FutureClass, std::less<>> future_classes;
    std::map<Address, Address> future_remaps; // static address -> realized class, owned by the image
    // Only names defined more than once need a queue. Image identifiers
    // and class addresses need not follow registration order.
    std::map<std::string, std::vector<Address>, std::less<>> duplicate_names;
    std::map<Address, std::set<Address>> metaclass_borrowers;
    // Classes (and their metaclasses) ignored because their superclass is a
    // missing weak-linked class, as objc4's missingWeakSuperclass: they are
    // never realized and every class reference to them reads nil.
    std::set<Address> ignored_classes;
    hash_set<Address, address_hash> selector_addresses;
    std::map<Address, std::shared_ptr<Class>> classes;
    std::map<Address, Image> images;
    // Recorded after image binding, before +load or C constructors. The
    // baseline describes the metadata the fresh child can rebuild itself.
    struct ForkLayout {
        std::uint64_t identity{};
        std::size_t classes{}, selectors{}, protocols{}, images{}, objects{};
        // Keep writable Method and type pointers stable even when the
        // parent allocated unrelated caches between additions.
        Address module{}, method_base{}, next_method{}, initializer_stub_address{};
        std::vector<ImageRuntimeInfo::CodeRange> code;
        std::vector<ForkState::AddedMethod> methods;
    };
    std::optional<ForkLayout> fork_layout;
    // Capture runs with the runtime locked and peer threads parked. Return
    // a diagnostic to the caller rather than writing to a stream here.
    struct ForkRefusal {
        std::string* output;
        bool operator()(std::string_view reason) const {
            if (output) *output = reason;
            return false;
        }
        bool matches(const char* kind, std::size_t before, std::size_t now) const {
            if (before == now) return true;
            if (output) *output = std::string(kind) + " count changed from " + std::to_string(before) +
                                  " to " + std::to_string(now);
            return false;
        }
    };
    Class* main_initializer{}; // main thread only, including after run() unwinds
    bool multithreaded_child{}; // set before the restored process starts guest code
    // Some guest changes, notably raw IMP writes, deliberately leave the
    // method cache generation alone. A fresh runtime cannot replay them.
    std::atomic<bool> fork_runtime_changed{};
    void note_fork_mutation() {
        if (fork_layout) fork_runtime_changed = true;
    }
    Address next_supplied_module{UINT64_MAX};
    // A +load method may dlopen another image. Its C constructors run as
    // usual, but the nested +load methods wait for the caller to return.
    std::map<std::thread::id, std::vector<Address>> load_queues;
    hash_map<Address, Address, address_hash> method_owners;
    std::map<Address, ObjcIvarInfo> ivar_records;
    std::map<Address, std::size_t> extra_ivar_owners;
    // objc_duplicateClass shares property_t records with its source. Retiring
    // either class must leave the other class's descriptors usable.
    std::unordered_map<Address, std::size_t> property_records;
    // Keep an objc_property_t stable even when its original property_t lives
    // in read-only image data or is shared by a duplicate class.
    std::unordered_map<Address, Address> replaced_attributes;
    std::map<Address, std::shared_ptr<Protocol>> protocols;
    std::map<std::string, Address, std::less<>> protocol_names;
    std::set<Address> constructing_protocols;   // objc_allocateProtocol'd, not yet registered
    struct ImageCallback { Address function; bool with_sections; };
    std::vector<ImageCallback> load_image_functions; // both APIs in registration order
    string_hash_map<Address> type_strings;
    std::map<Address, Address> protocol_aliases; // Every known protocol_t, canonical ones included.
    Address protocol_class{}, mutation_handler{};
    Address send{}, send_super{}, send_super2{}, nil{}, cleanup{};
    std::atomic<bool> has_custom_dealloc_initiation{};
    Address root_allows_weak{}, root_retain_weak{}, root_is_deallocating{}, root_try_retain{};
    const bool debug_pool_allocation = enabled_option(process, "OBJC_DEBUG_POOL_ALLOCATION");
    const DiagnosticMode debug_sync = debug_option(process, "OBJC_DEBUG_SYNC_ERRORS");
    const DiagnosticMode debug_nil_sync = debug_option(process, "OBJC_DEBUG_NIL_SYNC");
    const DiagnosticMode debug_weak = debug_option(process, "OBJC_DEBUG_WEAK_ERRORS", DiagnosticMode::report);
    const DiagnosticMode debug_duplicates = debug_option(process, "OBJC_DEBUG_DUPLICATE_CLASSES", DiagnosticMode::report);
    const bool debug_halt = enabled_option(process, "OBJC_DEBUG_DONT_CRASH");
    static constexpr unsigned custom_awz = 1U, custom_rr = 2U, custom_core = 4U;
    const unsigned print_custom = (enabled_option(process, "OBJC_PRINT_CUSTOM_AWZ") ? custom_awz : 0U) |
        (enabled_option(process, "OBJC_PRINT_CUSTOM_RR") ? custom_rr : 0U) |
        (enabled_option(process, "OBJC_PRINT_CUSTOM_CORE") ? custom_core : 0U);
    // Lock-free views for the dispatch path: classes (and protocol objects,
    // through protocol_marker) and the host handlers of native IMPs.
    AddressMap<Class> class_table;
    AddressMap<const transmute::GuestCallHandler> handler_table;
    std::vector<std::shared_ptr<const transmute::GuestCallHandler>> handlers;
    std::vector<std::shared_ptr<Class>> retired_classes; // Removed classes stay alive for lock-free readers.
    std::shared_ptr<Class> protocol_marker = std::make_shared<Class>();
    // Classes with a published cache, and replaced bucket arrays. Bucket
    // arrays are never freed or reused: a dispatcher may still be probing one.
    std::vector<Class*> cached_classes;
    std::vector<Address> retired_buckets;
    // Bumped by every method change; validates default_rr and the hooks.
    std::atomic<std::uint64_t> generation{1};
    const bool cache_enabled;
    // Small immutable runtime records (selector and type strings, Method and
    // class records) packed into shared guest pages.
    struct Arena { std::mutex mutex; Address cursor{}, end{}; } arena;
    static constexpr std::uint64_t arena_chunk = 64 * 1024;
    // Serialize registration with the start of +initialize. Acquire this
    // mutex before a class's initialize_mutex, never across a callback or wait.
    std::mutex will_initialize_mutex;
    std::vector<std::pair<Address, Address>> will_initialize;
    Address sel_retain{}, sel_release{}, sel_autorelease{}, sel_retain_count{}, sel_dealloc{}, sel_initiate_dealloc{},
        sel_initialize{}, sel_alloc{}, sel_alloc_zone{}, sel_init{},
        sel_class{}, sel_self{}, sel_new{}, sel_is_kind{}, sel_responds{},
        sel_construct{}, sel_destruct{}, sel_resolve_instance{}, sel_resolve_class{}, sel_forwarding_target{},
        sel_set_weakly_referenced{}, sel_allows_weak{}, sel_retain_weak{}, sel_is_deallocating{}, sel_try_retain{};
    std::optional<Address> forward_handler;   // objc_setForwardHandler, including an explicit nil
    Address foundation_forward_handler{};
    Address message_forward{};   // _objc_msgForward: the dispatcher's slow path in mode 3
    std::mutex payload_mutex; // host_state creation
    // Weak references: location -> object and object -> locations (weak_mutex).
    std::recursive_mutex weak_mutex;
    std::mutex struct_copy_mutex;   // objc_copyStruct's atomic copies
    struct WeakTarget {
        Address object;
        Address external_retain;  // retainWeakReference for guest-managed storage
        bool block;               // uses the Blocks runtime's reference count
    };
    // Most objects have only a few weak slots. Keep them in the map node
    // until the first spill, then reuse the vector until the last removal.
    struct WeakReferrers {
        struct Inline { std::array<Address, 3> slots; std::size_t count; };
        std::variant<Inline, std::vector<Address>> storage{Inline{}};

        void add(Address location) {
            if (auto* local = std::get_if<Inline>(&storage)) {
                if (local->count < local->slots.size()) {
                    local->slots[local->count++] = location;
                    return;
                }
                std::vector<Address> grown;
                grown.reserve(local->count * 2);
                grown.assign(local->slots.begin(), local->slots.end());
                storage = std::move(grown);
            }
            std::get<std::vector<Address>>(storage).push_back(location);
        }
        bool remove_and_test_empty(Address location) {
            if (auto* local = std::get_if<Inline>(&storage)) {
                auto* first = local->slots.data();
                local->count = static_cast<std::size_t>(std::remove(first, first + local->count, location) - first);
                return !local->count;
            }
            auto& grown = std::get<std::vector<Address>>(storage);
            std::erase(grown, location);
            return grown.empty();
        }
        std::span<const Address> locations() const {
            if (const auto* local = std::get_if<Inline>(&storage)) return {local->slots.data(), local->count};
            return std::get<std::vector<Address>>(storage);
        }
    };
    std::unordered_map<Address, WeakTarget> weak_targets;
    std::unordered_map<Address, WeakReferrers> weak_referrers;
    // Weak stores frequently alternate between a few slots and nil.
    // Recycle a bounded number of detached nodes under weak_mutex. Only
    // the maps contain live registrations, including for fork and unload.
    template<class Map>
    struct WeakNodes {
        std::array<typename Map::node_type, 8> spare{};
        std::size_t count{};

        auto insert(Map& map, Address key) {
            if (!count) return map.try_emplace(key).first;
            // A rehash can throw. The local handle then frees this node.
            auto node = std::move(spare[--count]);
            node.key() = key;
            return map.insert(std::move(node)).position;
        }
        void erase(Map& map, typename Map::iterator entry) {
            if (count == spare.size()) {
                map.erase(entry);
                return;
            }
            auto node = map.extract(entry);
            node.key() = 0;
            node.mapped() = typename Map::mapped_type{}; // release any spilled referrer vector now
            spare[count++] = std::move(node);
        }
    };
    WeakNodes<decltype(weak_targets)> target_nodes;
    WeakNodes<decltype(weak_referrers)> referrer_nodes;
    std::mutex monitor_mutex;
    std::unordered_map<Address, std::shared_ptr<Monitor>> monitors;
    // Hooks the Swift runtime installs (objc_setHook_*); guest functions.
    std::atomic<Address> get_class_hook{0}, image_name_hook{0}, lazy_namer_hook{0};
    // Both hook publication and updates to the guest debugger word use mutex.
    Address method_change_hook{}, method_change_counter{};
    struct CopyFixup { Address function, module; };
    std::vector<CopyFixup> copy_fixups;
    // _objc_debug_realized_class_generation_count (guest uint64 data symbol).
    Address realized_class_generation_slot{};
    std::atomic<std::uint64_t> realized_class_generation{0};
    // The debugger's read-only NXMapTable. Both the table and its buckets
    // contain guest pointers. Live entries are maintained under mutex.
    struct DebuggerClasses {
        Address table{}, buckets{};
        std::vector<Class*> slots;
        std::uint32_t count{};
    } debugger;
    // Darwin arm64 split tags use bit 63 and the bottom three bits. A low
    // slot of seven selects an 8-bit extended slot in bits 55..62. The
    // debugger tables are guest-visible mirrors of the encoded slots.
    struct TaggedPointers : ProcessContext::ObjcTags {
        static constexpr Address marker = 1ULL << 63;
        Address guest_slots{};
        std::array<std::atomic<Address>, 8 + 256> slots{};
        // Host decoders use the same permuted slots as guest dispatch.
        // The atomic class check also observes guest removal/replacement.
        struct Provider { Address cls{}; ObjectKind kind{}; TaggedDecoder decode{}; };
        std::array<Provider, 7> providers{};
        std::optional<ObjectStore::View> immediate(Address object, std::shared_ptr<ObjectPayload>* payload) const {
            const auto slot = object & 7;
            if (slot >= providers.size()) return std::nullopt;
            const auto& provider = providers[slot];
            if (!provider.cls || slots[slot].load(std::memory_order_acquire) != provider.cls ||
                !provider.decode(((object ^ obfuscator) & ~marker) >> 3, payload)) return std::nullopt;
            return ObjectStore::View{provider.cls, provider.kind, true, false};
        }
        static std::size_t encoded_slot(Address object) {
            const auto low = object & 7;
            return low < 7 ? low : 8 + ((object >> 55) & 255);
        }
        std::size_t slot_for_tag(std::uint32_t tag) const {
            if (tag < 7) return permutation[tag];
            // The upper half of the extended table carries raw pointers
            // (including constant strings) and is never obfuscated.
            if (tag >= 136) return tag;
            return 8 + ((tag - 8) ^ (obfuscator >> 55));
        }
    } tags;
    // Diagnostics: the message probe (ALCHEMY_PROBE_MISSING=zero) and the
    // class dump (ALCHEMY_DUMP_OBJC=<file>).
    std::atomic<bool> probe_messages{ProcessContext::probe_mode() == ProcessContext::ProbeMode::zero};
    std::set<std::string, std::less<>> probed_set; // runtime lock
    std::vector<std::string> probed_order;          // runtime lock
    const std::string dump_path = host_environment("ALCHEMY_DUMP_OBJC");
    std::atomic<bool> dumped_first{false};
    std::size_t dumped_native{};                     // runtime lock

    static bool cache_setting() {
        if (trace_filter().enabled) return false; // Every message must reach the tracer.
        // On Windows the CRT's environment can lag process-level changes.
        return host::process::environment("ALCHEMY_OBJC_CACHE") != "0";
    }
    Impl(ProcessContext& context, IsaMode isa)
        : process(context), packed_capable(isa != IsaMode::raw),
          packed_instances(isa == IsaMode::packed && !enabled_option(context, "OBJC_DISABLE_NONPOINTER_ISA")),
          cache_enabled(cache_setting()) {
        install();
        if (packed_capable && !packed_instances && enabled_option(context, "OBJC_PRINT_RAW_ISA")) {
            if (isa == IsaMode::raw_section)
                diagnostic("RAW ISA: disabling non-pointer isa because the app has a __DATA,__objc_rawisa section");
            else if (isa == IsaMode::legacy_sdk)
                diagnostic("RAW ISA: disabling non-pointer isa because the app is too old.");
            else diagnostic("RAW ISA: disabling non-pointer isa by request");
        }
    }
    Address arena_allocate(std::uint64_t size, std::uint64_t alignment = 8) {
        if (size > arena_chunk / 16) return process.allocate_guest(size, std::max<std::uint64_t>(alignment, 16));
        std::lock_guard lock(arena.mutex);
        auto cursor = (arena.cursor + alignment - 1) & ~(alignment - 1);
        if (!arena.cursor || cursor + size > arena.end) {
            cursor = process.allocate_guest(arena_chunk);
            arena.end = cursor + arena_chunk;
        }
        arena.cursor = cursor + size;
        return cursor;
    }
    Address string(const std::string& value) {
        const auto result = arena_allocate(value.size() + 1);
        process.main_engine().write_bytes(result, {reinterpret_cast<const std::uint8_t*>(value.c_str()), value.size() + 1});
        return result;
    }
    Address selector(std::string_view name) {
        if (name.empty() || name.size() > 65535) throw std::runtime_error("invalid Objective-C selector");
        std::lock_guard lock(mutex);
        if (const auto found = selectors.find(name); found != selectors.end()) return found->second;
        std::string owned(name);
        const auto result = string(owned);
        selectors.emplace(std::move(owned), result);
        selector_addresses.insert(result);
        return result;
    }
    struct UnknownClass : std::runtime_error { using std::runtime_error::runtime_error; };
    [[noreturn]] static void unknown_class(Address address) {
        std::ostringstream reason;
        reason << "Attempt to use unknown class 0x" << std::hex << address << ".";
        throw UnknownClass(reason.str());
    }
    std::shared_ptr<Class> cls(Address address) const {
        const auto found = classes.find(address);
        if (found == classes.end()) unknown_class(address);
        return found->second;
    }
    // Swift can publish a previously absent name after the class itself.
    // Diagnostics on otherwise lock-free paths need a synchronized copy.
    std::string diagnostic_name(const Class& value) {
        std::lock_guard lock(mutex);
        return value.name;
    }
    // The class record of a class or metaclass address, without the runtime lock.
    Class& class_record(Address address) const {
        auto* value = class_table.find(address);
        if (!value || value->protocol_marker) unknown_class(address);
        return *value;
    }
    bool is_class(Address address) const {
        const auto* value = class_table.find(address);
        return value && !value->protocol_marker;
    }
    void forget_property(Address address) {
        const auto it = property_records.find(address);
        if (it != property_records.end() && --it->second == 0) {
            replaced_attributes.erase(address);
            property_records.erase(it);
        }
    }
    // Caller holds the runtime mutex. Property mutation and lookup use the
    // same inherited descriptor, including a category ahead of the base list.
    Address find_property(Address address, std::string_view name) const {
        for (auto remaining = classes.size(); address && remaining; --remaining) {
            const auto value = cls(address);
            for (const auto& property : value->properties)
                if (property.name == name) return property.address;
            address = value->super;
        }
        return 0;
    }
    Address property_attributes(const transmute::GuestMemory& memory, Address address, bool check = false) {
        if (!address) return 0;
        std::lock_guard lock(mutex);
        if (check && !property_records.contains(address)) throw std::runtime_error("invalid Objective-C property");
        if (const auto it = replaced_attributes.find(address); it != replaced_attributes.end()) return it->second;
        return memory.read64(address + 8);
    }
    void advance_class_generation() {
        if (!realized_class_generation_slot) return;
        const auto next = realized_class_generation.fetch_add(1, std::memory_order_acq_rel) + 1;
        process.main_engine().write64(realized_class_generation_slot, next);
    }
    static bool realized(const Class& value) {
        return !value.metaclass && !value.generation_pending && !value.swift_pending;
    }
    static std::uint32_t debugger_hash(std::string_view key) {
        std::uint32_t hash = 2166136261U;
        for (const char c : key) hash = (hash ^ static_cast<unsigned char>(c)) * 16777619U;
        return hash;
    }
    std::size_t debugger_slot(std::string_view key) const {
        const auto mask = debugger.slots.size() - 1;
        auto index = debugger_hash(key) & mask;
        while (debugger.slots[index] && debugger.slots[index]->name != key) index = (index + 1) & mask;
        return index;
    }
    void debugger_write(std::size_t index, Class* entry) {
        debugger.slots[index] = entry;
        const auto bucket = debugger.buckets + index * 16;
        process.main_engine().write64(bucket, entry ? entry->name_address : UINT64_MAX);
        process.main_engine().write64(bucket + 8, entry ? entry->address : 0);
    }
    void grow_debugger_table() {
        // Keep old storage live for debuggers inspecting a previous generation.
        const auto size = std::max<std::size_t>(16, debugger.slots.size() * 2);
        const auto buckets = arena_allocate(size * 16);
        auto& memory = process.main_engine();
        memory.fill_bytes(buckets, 0xff, size * 16); // NX_MAPNOTAKEY
        auto old = std::move(debugger.slots);
        debugger.slots.assign(size, nullptr);
        debugger.buckets = buckets;
        for (auto* entry : old) if (entry) debugger_write(debugger_slot(entry->name), entry);
        memory.write64(debugger.table + 16, buckets);
        memory.write32(debugger.table + 12, static_cast<std::uint32_t>(size - 1));
    }
    void publish_debugger_name(Class& value) {
        if (!realized(value) || !debugger.table || !value.registered || value.name.empty() || !value.name_address) return;
        // A later definition cannot displace the class objc_getClass returns.
        if (const auto primary = names.find(value.name); primary != names.end() && primary->second != value.address) return;
        if (debugger.count * 2 >= debugger.slots.size()) grow_debugger_table();
        const auto index = debugger_slot(value.name);
        if (!debugger.slots[index]) {
            debugger_write(index, &value);
            process.main_engine().write32(debugger.table + 8, ++debugger.count);
        }
    }
    void publish_realized(Class& value) {
        if (!realized(value)) return;
        // objc_allocateClassPair realizes the pair. Registration exposes its
        // name later, without counting the same class a second time.
        publish_debugger_name(value);
        advance_class_generation();
    }
    Address index_name(const Class& value) {
        const auto [it, inserted] = names.emplace(value.name, value.address);
        if (inserted) return 0;
        duplicate_names[value.name].push_back(value.address);
        return it->second;
    }
    // Called with mutex held. Look up the literal spelling before trying
    // Swift's legacy encoding for Module.Class. Do not publish a second
    // name: the original class entry controls visibility and unloading.
    auto class_name_entry(std::string_view name) const {
        const auto exact = names.find(name);
        if (exact != names.end()) return exact;
        const auto dot = name.find('.');
        if (!dot || dot == name.npos || dot + 1 == name.size() || name.find('.', dot + 1) != name.npos) return exact;
        const auto module = name.substr(0, dot), type = name.substr(dot + 1);
        std::string encoded = "_TtC";
        if (module == "Swift") encoded += 's';
        else encoded.append(std::to_string(module.size())).append(module);
        encoded.append(std::to_string(type.size())).append(type);
        const auto fallback = names.find(encoded);
        return fallback != names.end() && cls(fallback->second)->registered ? fallback : names.end();
    }
    Address future_class(const std::string& name) {
        if (name.empty()) return 0;
        const auto existing = [&]() -> Address {
            if (const auto current = class_name_entry(name); current != names.end()) {
                const auto value = cls(current->second);
                if (value->registered) { observe_class(*value); return value->address; }
            }
            const auto future = future_classes.find(name);
            return future != future_classes.end() ? future->second.address : 0;
        };
        {
            std::lock_guard lock(mutex);
            if (const auto address = existing()) return address;
        }
        // Guest malloc can reenter libobjc. Recheck after allocation and
        // give back a losing allocation outside the class lock.
        auto& memory = process.calling_engine();
        const auto address = malloc_block(40);
        const auto discard = [&] {
            if (const auto release = process.resolve(system_library, "_free"))
                static_cast<void>(memory.invoke_callback(release->address, address));
        };
        Address winner{};
        try {
            std::lock_guard lock(mutex);
            winner = existing();
            if (!winner) {
                const auto data = arena_allocate(8);
                memory.fill_bytes(address, 0, 40);
                memory.write32(data, rw_future);
                memory.write64(address + 32, data | class_rw_tag);
                future_classes.emplace(name, FutureClass{address, data, string(name)});
                return address;
            }
        } catch (...) { discard(); throw; }
        discard();
        return winner;
    }
    void retire_name(const Class& value) {
        if (value.metaclass || value.name.empty()) return;
        const auto primary = names.find(value.name);
        if (primary == names.end()) return;
        const auto others = duplicate_names.find(value.name);
        if (others == duplicate_names.end()) {
            if (primary->second == value.address) names.erase(primary);
            return;
        }
        auto& remaining = others->second;
        if (primary->second == value.address) {
            primary->second = remaining.front();
            remaining.erase(remaining.begin());
            publish_debugger_name(*cls(primary->second));
        } else {
            std::erase(remaining, value.address);
        }
        if (remaining.empty()) duplicate_names.erase(others);
    }
    void retire_realized(Class& value) {
        if (!realized(value) || !debugger.table) return;
        auto index = debugger_slot(value.name);
        if (debugger.slots[index] == &value) {
            debugger_write(index, nullptr);
            // Close the hole in the linear probe chain after a disposal or unload.
            const auto mask = debugger.slots.size() - 1;
            while (auto* next = debugger.slots[index = (index + 1) & mask]) {
                debugger_write(index, nullptr);
                debugger_write(debugger_slot(next->name), next);
            }
            process.main_engine().write32(debugger.table + 8, --debugger.count);
        }
        advance_class_generation();
    }
    void publish_class(const std::shared_ptr<Class>& value) {
        if (value->metaclass) value->initialized = true;
        if (value->shared_meta) metaclass_borrowers[value->meta].insert(value->address);
        for (const auto& property : value->properties) ++property_records[property.address];
        classes.emplace(value->address, value);
        class_table.insert(value->address, value.get());
        publish_realized(*value);
    }
    void observe_class(Class& value) {
        if (value.generation_pending) {
            value.generation_pending = false;
            publish_realized(value);
        }
    }
    // A runtime-created metaclass can outlive its first class. An image's
    // metaclass, in contrast, is valid only while its image is loaded.
    bool transfer_metaclass(const Class& owner) {
        const auto borrowers = metaclass_borrowers.find(owner.meta);
        if (borrowers == metaclass_borrowers.end()) return false;
        const auto successor = *borrowers->second.begin();
        cls(successor)->shared_meta = false;
        auto& meta = *cls(owner.meta);
        if (meta.super == owner.address) meta.super = successor;
        borrowers->second.erase(successor);
        if (borrowers->second.empty()) metaclass_borrowers.erase(borrowers);
        return true;
    }
    ProcessContext::RuntimeStorage retire_class(Address address) {
        const auto found = classes.find(address);
        if (found == classes.end()) return {};
        const auto& value = *found->second;
        if (value.shared_meta) {
            const auto borrowers = metaclass_borrowers.find(value.meta);
            if (borrowers != metaclass_borrowers.end()) {
                borrowers->second.erase(address);
                if (borrowers->second.empty()) metaclass_borrowers.erase(borrowers);
            }
        }
        for (const auto& entry : value.methods) method_owners.erase(entry.second.descriptor);
        for (const auto descriptor : value.shadowed_methods) method_owners.erase(descriptor);
        class_versions.erase(address);
        for (const bool weak : {false, true}) ivar_layouts.erase({address, weak});
        auto it = ivar_descriptors.lower_bound({address, {}});
        while (it != ivar_descriptors.end() && it->first.first == address) {
            const auto extra = extra_ivar_owners.find(it->second);
            if (extra == extra_ivar_owners.end()) ivar_records.erase(it->second);
            else if (!--extra->second) extra_ivar_owners.erase(extra);
            it = ivar_descriptors.erase(it);
        }
        if (tags.enabled) {
            for (std::size_t slot = 0; slot < tags.slots.size(); ++slot)
                if (tags.slots[slot].load() == address) publish_tagged_class(slot, 0);
        }
        class_table.erase(address);
        retire_realized(*found->second);
        retire_name(*found->second);
        for (const auto& property : found->second->properties) forget_property(property.address);
        retired_classes.push_back(found->second);
        auto storage = std::move(found->second->storage);
        classes.erase(found);
        return storage;
    }
    void add_protocol_alias(Address address, Address canonical) {
        protocol_aliases.emplace(address, canonical);
        class_table.insert(address, protocol_marker.get());
    }
    void remove_protocol_alias(Address address) {
        protocol_aliases.erase(address);
        class_table.erase(address);
    }
    bool tagged(Address object) const { return (object & TaggedPointers::marker) && tags.enabled; }
    // Immediate values, classes and protocols never acquire heap records.
    bool immortal(Address object) const { return tagged(object) || class_table.find(object) != nullptr; }
    Address canonical_protocol(Address value) const {
        const auto found = protocol_aliases.find(value);
        if (found == protocol_aliases.end()) throw std::runtime_error("unknown Objective-C protocol address");
        return found->second;
    }
    std::shared_ptr<Protocol> protocol(Address value) const { return protocols.at(canonical_protocol(value)); }
    void publish_protocol_name(const Protocol& value) {
        protocol_names.emplace(value.name, value.address);
        if (!value.display_name.empty()) protocol_names.emplace(value.display_name, value.address);
    }
    // Dynamic protocols and protocols first defined by an unloadable bundle
    // share the same process-owned protocol_t. Reflection lists live in the
    // runtime and must never return a pointer into an unmapped image.
    void own_protocol(Protocol& value) {
        auto& memory = process.main_engine();
        const auto address = arena_allocate(104, 8);
        memory.fill_bytes(address, 0, 104);
        memory.write64(address, protocol_class);
        memory.write64(address + 8, value.display_name.empty() ? value.name_address : string(value.name));
        memory.write32(address + 64, 104);
        value.address = address;
        for (auto& list : value.properties) for (auto& property : list) {
            property.address = arena_allocate(16);
            memory.write64(property.address, string(property.name));
            memory.write64(property.address + 8, string(property.attributes));
        }
    }
    Address protocol_selector(const ProtocolMethod& entry, const transmute::GuestMemory& memory) const {
        // A guest may bind an absolute method-name field after preparation.
        // Only accept an interned selector, never follow an arbitrary pointer.
        if (entry.selector_slot) {
            const auto bound = memory.read64(entry.selector_slot);
            if (selector_addresses.contains(bound)) return bound;
        }
        return entry.selector;
    }
    bool protocol_conforms(Address self, Address other) const {
        if (self == other) return true;
        // Metadata validation rejects cyclic inheritance; the bound guards runtime additions.
        std::vector<Address> pending{self}; std::set<Address> visited;
        while (!pending.empty()) {
            const auto current = pending.back(); pending.pop_back();
            if (current == other) return true;
            if (!visited.insert(current).second) continue;
            for (const auto parent : protocols.at(current)->protocols) pending.push_back(parent);
        }
        return false;
    }
    // class_conformsToProtocol semantics: the class's own list, not its superclasses.
    bool class_conforms(Address address, Address proto) const {
        const auto value = cls(address);
        for (const auto adopted : value->protocols) if (protocol_conforms(adopted, proto)) return true;
        // Host classes name their protocols; guest images may define them later.
        for (const auto& name : value->native_protocols) {
            if (protocols.at(proto)->name == name) return true;
            if (const auto found = protocol_names.find(name); found != protocol_names.end() && protocol_conforms(found->second, proto))
                return true;
        }
        return false;
    }
    // Enumeration and NSObject's conformsToProtocol: include protocols
    // adopted by superclasses. No messages or class realization during lookup.
    bool hierarchy_conforms(Address address, Address target) const {
        auto remaining = classes.size();
        for (; address; address = cls(address)->super) {
            if (!remaining) throw std::runtime_error("cyclic Objective-C inheritance");
            --remaining;
            if (class_conforms(address, target)) return true;
        }
        return false;
    }
    bool conforms(Address address, Address proto) {
        if (!proto) return false;
        std::lock_guard lock(mutex);
        return hierarchy_conforms(address, canonical_protocol(proto));
    }
    Address type_string(const std::string& value) {
        if (const auto found = type_strings.find(value); found != type_strings.end()) return found->second;
        note_fork_mutation();
        return type_strings.emplace(value, string(value)).first->second;
    }
    // Returns a malloc-owned array the guest releases with free(), as libobjc does.
    Address copy_words(const std::vector<Address>& values, Address count_out, transmute::GuestMemory& memory) {
        if (values.size() > UINT32_MAX) throw std::runtime_error("Objective-C copied list exceeds count limit");
        if (count_out) memory.write32(count_out, static_cast<std::uint32_t>(values.size()));
        if (values.empty()) return 0;
        const auto allocator = process.resolve("/usr/lib/libSystem.B.dylib", "_malloc");
        if (!allocator) throw std::runtime_error("Objective-C list copy requires the libSystem allocator");
        const std::array<Address, 1> size{values.size() * 8 + 8};
        const auto result = process.calling_engine().invoke_callback(allocator->address, size);
        if (!result) throw std::runtime_error("Objective-C list copy allocation failed");
        for (std::size_t index = 0; index < values.size(); ++index) memory.write64(result + 8 * index, values[index]);
        memory.write64(result + 8 * values.size(), 0); // Copied lists are also null terminated.
        return result;
    }
    // Rewrite one guest pointer cell, recording the original for rollback.
    void patch(Image& image, Address slot, Address value) {
        auto& memory = process.main_engine();
        const auto previous = memory.read64(slot);
        if (previous == value) return;
        image.slots.push_back({slot, previous});
        memory.write64(slot, value);
    }
    // Choose all replacements before rewriting references. A subclass or
    // category can precede its target in this batch or arrive in a later one.
    void claim_future_classes(const ObjcImageInfo& image, Image& transaction, std::set<Address>& claimed) {
        const auto& memory = process.main_engine();
        for (const auto& info : image.classes) {
            if (ignored_classes.contains(info.address)) continue;
            if (future_remaps.contains(info.address))
                throw std::runtime_error("duplicate Objective-C class " + info.name);
            if (info.is_metaclass || names.contains(info.name)) continue;
            const auto found = future_classes.find(info.name);
            if (found == future_classes.end()) continue;
            const auto& future = found->second;
            if (!claimed.insert(future.address).second) continue; // first definition wins
            // A Swift metadata prefix or suffix cannot fit a Class reservation.
            if (info.swift) throw std::runtime_error("cannot complete a future class with Swift metadata: " + info.name);
            if (classes.contains(info.address) || info.address == future.address || classes.contains(future.address) ||
                memory.read64(future.address) || memory.read64(future.address + 8) ||
                memory.read64(future.address + 16) || memory.read64(future.address + 24) ||
                memory.read64(future.address + 32) != (future.data | class_rw_tag) || memory.read32(future.data) != rw_future)
                throw std::runtime_error("invalid Objective-C future class storage for " + info.name);
            transaction.future_sources.push_back(info.address);
            future_remaps.emplace(info.address, future.address);
        }
    }
    Address remap_class(Address address) const {
        const auto found = future_remaps.find(address);
        return found == future_remaps.end() ? address : found->second;
    }
    void complete_future_classes(ObjcImageInfo& image, Image& transaction) {
        auto& memory = process.main_engine();
        for (auto& info : image.classes) {
            if (ignored_classes.contains(info.address)) continue;
            const auto source = info.address;
            const auto parent = remap_class(info.superclass);
            if (info.superclass != parent) {
                patch(transaction, source + 8, parent);
                info.superclass = parent;
            }
            info.address = remap_class(source);
            if (info.address == source) continue;
            // Reuse the reserved Class, with the original metaclass and
            // validated data pointer. Start with an empty method cache.
            // Save all five words, including the cache fields dispatch can
            // mutate later, so rollback leaves a usable reservation.
            for (Address offset = 0; offset < 40; offset += 8)
                transaction.slots.push_back({info.address + offset, memory.read64(info.address + offset)});
            memory.write64(info.address + 32, memory.read64(source + 32));
            memory.write64(info.address + 8, parent);
            memory.write64(info.address, info.metaclass);
        }
        for (auto& category : image.categories) category.target_class = remap_class(category.target_class);
        for (auto& target : image.nonlazy_classes) target = remap_class(target);
    }
    // object_getClass. Lock-free for classes, protocols and Blocks; one object
    // store shard lookup for instances.
    enum class IsaUse { receiver, method_lookup };
    Address object_class(Address object, IsaUse use = IsaUse::receiver) {
        if (!object) return 0;
        if (object & TaggedPointers::marker) {
            if (!tags.enabled) throw std::runtime_error("Objective-C tagged pointers are disabled");
            const auto address = tags.slots[TaggedPointers::encoded_slot(object)].load(std::memory_order_acquire);
            if (!address) throw std::runtime_error("Objective-C tagged pointer has no registered class");
            return address;
        }
        if (const auto* known = class_table.find(object)) return known->meta; // Protocol objects: Protocol.
        // Take the word and record from the same observation. A concurrent
        // object_setClass may legitimately change both between two probes.
        Address word{};
        auto view = process.objects().peek(object, &word);
        if (!view) {
            // A class in a loaded image that no class list names (Swift's
            // prespecialized generic class metadata) is realized on first use,
            // as objc4 realizes any class in an image's data.
            last_registration_failure.clear();
            if (register_image_class(object)) return class_record(object).meta;
            // Blocks keep the Blocks runtime's isa and never enter the object store.
            const auto isa = process.objects().load_isa(object);
            static_cast<void>(register_image_class(isa));
            if (const auto* value = class_table.find(isa); value && value->block) return isa;
            // Swift-allocated instances (swift_allocObject) of classes that
            // implement their own retain/release (SwiftObject and the
            // __SwiftNative* bases) manage their memory themselves.
            if (auto* value = class_table.find(isa); value && !value->protocol_marker && !value->metaclass && !default_rr(*value))
                return isa;
            if (adopt_raw_instance(object, isa)) return isa;
            if (process.adopt_object) static_cast<void>(process.adopt_object(object));
            view = process.objects().peek(object, &word);
            if (!view) {
                std::ostringstream detail;
                detail << "invalid or destroyed compatibility object 0x" << std::hex << object << " (isa 0x" << isa;
                if (const auto* value = class_table.find(isa); value && !value->protocol_marker) detail << ", class " << diagnostic_name(*value);
                else detail << ", not a registered class" << (last_registration_failure.empty() ? "" : ": " + last_registration_failure);
                detail << ")";
                throw std::runtime_error(detail.str());
            }
        }
        if (view->kind != ObjectKind::instance) {
            if (!is_class(view->class_address)) throw std::runtime_error("CoreFoundation object has no Objective-C bridge class");
            return view->class_address;
        }
        const auto actual = objc_isa::decode(word);
        // Looking up an IMP does not dispatch it on this object. The caller
        // can inspect a known class under construction without assigning
        // ownership of the receiver's storage or payload to that class.
        if (use == IsaUse::method_lookup) {
            if (actual && !is_class(actual)) unknown_class(actual);
            return actual;
        }
        // Guest code can replace a raw isa without calling object_setClass.
        // Only accept a known guest class that fits the original allocation.
        // Host classes may carry a type-specific payload in the object store.
        if (actual != view->class_address) {
            const auto* original = class_table.find(view->class_address);
            const auto* replacement = class_table.find(actual);
            if (original && !original->native && !original->swift && replacement && replacement->registered &&
                !replacement->metaclass && !replacement->protocol_marker && !replacement->native && !replacement->swift) {
                if (const auto record = process.objects().find(object); record && record->size >= replacement->size)
                    return actual;
            }
        }
        if (actual != view->class_address || !is_class(actual)) {
            std::ostringstream detail;
            detail << "Objective-C object has invalid isa: 0x" << std::hex << object << " holds isa 0x" << actual << ", its record class 0x"
                   << view->class_address;
            if (const auto* value = class_table.find(view->class_address); value && !value->protocol_marker) detail << " (" << diagnostic_name(*value) << ")";
            throw std::runtime_error(detail.str());
        }
        return actual;
    }
    Address set_object_class(transmute::GuestMemory& memory, Address object, Address replacement) {
        if (!object) return 0;
        if (!replacement || !is_class(replacement)) throw std::runtime_error("object_setClass with an unknown class");
        if (tagged(object)) throw std::runtime_error("object_setClass on an immediate value");
        auto& objects = process.objects();
        auto record = objects.find(object);
        const auto cleared = !objects.load_isa(object);
        // A caller can put an isa into zeroed storage without invoking
        // constructors. Stack storage is borrowed, never freed by the store.
        if (cleared && !record && !immortal(object)) {
            if (!construct_in_place(replacement, object, memory, false))
                throw std::runtime_error("object_setClass requires writable instance storage");
            return 0;
        }
        // Validate an existing isa before allowing the storage to change
        // class. A recycled instance may have been cleared by the guest.
        const auto previous = record && record->kind == ObjectKind::instance && cleared ? 0 : object_class(object);
        // Inspecting a raw guest instance can register a malloc-backed
        // object for the first time. Change that record along with its word.
        if (!record) record = objects.find(object);
        auto& target = class_record(replacement);
        const auto layout = instance_isa(target);
        std::shared_lock allocation(target.allocation_mutex, std::defer_lock);
        if (target.module) allocation.lock();
        if (target.root_expanded && (!record || record->size < target.size))
            throw std::runtime_error("object_setClass storage cannot hold expanded Objective-C layout");
        if (record && record->kind == ObjectKind::instance)
            return objects.change_class(record, replacement, layout.packed, layout.has_dtor);
        memory.write64(object, replacement);
        if (record) record->class_address = replacement;
        return previous;
    }
    // class_addMethod publishes a writable, full-size Method in guest memory.
    // An uncached lookup must see a changed selector word. Repair the index
    // under the runtime lock without moving the descriptor or changing its IMP.
    auto find_method(Class& owner, Address sel) {
        auto& table = owner.methods;
        auto found = table.find(sel);
        if (!owner.has_dynamic_methods || (found != table.end() && !found->second.dynamic)) return found;
        const auto& memory = static_cast<const transmute::GuestMemory&>(process.calling_engine());
        if (found != table.end()) {
            const auto current = memory.read64(found->second.descriptor);
            if (current == sel) return found;
            if (selector_addresses.contains(current) && !table.contains(current)) {
                auto node = table.extract(found);
                node.key() = node.mapped().selector = current;
                table.insert(std::move(node));
            } else return table.end();
        }
        if (!selector_addresses.contains(sel)) return table.end();
        for (auto it = table.begin(); it != table.end(); ++it) {
            if (!it->second.dynamic || memory.read64(it->second.descriptor) != sel) continue;
            auto node = table.extract(it);
            node.key() = node.mapped().selector = sel;
            return table.insert(std::move(node)).position;
        }
        return table.end();
    }
    // The guest can alter its own class records after the loader has
    // validated them. A cached host superclass must not mask a self-cycle.
    void check_superclass(const Class& value) {
        if (value.module && !value.metaclass && process.main_engine().read64(value.address + 8) == value.address)
            fatal_error("Memory corruption in class list.");
    }
    std::optional<Method> method(Address start, Address sel, bool own = false,
                                 std::atomic<std::uint64_t>* missing = nullptr) {
        std::lock_guard lock(mutex);
        // Metadata validation rejects cyclic superclass chains; the bound guards runtime additions.
        for (std::uint32_t depth = 0; start; ++depth) {
            if (depth > 4096) throw std::runtime_error("cyclic Objective-C inheritance");
            const auto value = cls(start);
            if (!own) check_superclass(*value);
            if (const auto found = find_method(*value, sel); found != value->methods.end()) return found->second;
            // Guest edits to a writable Method's selector can introduce a
            // match without a runtime mutation or a generation change.
            if (value->has_dynamic_methods) missing = nullptr;
            if (own) break;
            start = value->super;
        }
        if (missing) missing->store(generation.load(std::memory_order_relaxed), std::memory_order_release);
        return {};
    }
    // ---- method cache ---------------------------------------------------------
    // Readers (dispatch.S and cache_probe) never lock; writers hold `mutex`.
    static Address probe_buckets(const transmute::GuestMemory& memory, Address buckets, Address mask, Address sel) {
        // Guest-visible cache storage can be stale or damaged. Never wait
        // indefinitely for the empty bucket a healthy table always has.
        if (!buckets || mask < cache_initial - 1 || mask >= cache_maximum || (mask & (mask + 1))) return 0;
        auto index = cache_index(sel) & mask;
        for (Address n = 0; n <= mask; ++n, index = (index + 1) & mask) {
            const auto stored = memory.read64(buckets + index * 16);
            if (!stored) return 0;
            if (stored == sel) return memory.read64(buckets + index * 16 + 8);
        }
        return 0;
    }
    static Address published_cache(const transmute::GuestMemory& memory, Address address) {
        if (memory.read64(address + cache_check) != address) return 0;
        return memory.read64(address + cache_word);
    }
    Address cache_probe(Address address, Address sel) const {
        if (!cache_enabled) return 0;
        const auto& memory = process.calling_engine();
        const auto packed = published_cache(memory, address);
        return probe_buckets(memory, packed & cache_buckets_mask, packed >> 48, sel);
    }
    Address bucket_allocate(std::uint32_t entries) {
        const auto bytes = std::uint64_t{entries} * 16;
        if (const auto heap = engine_heap_allocate(process.main_engine(), bytes, 16)) return *heap;
        return arena_allocate(bytes, 16);
    }
    // The IMP is stored before the SEL, so a reader that sees the SEL sees the IMP.
    bool cache_insert(Address buckets, std::uint32_t mask, Address sel, Address imp) {
        auto& memory = process.main_engine();
        auto index = cache_index(sel) & mask;
        for (Address n = 0; n <= mask; ++n, index = (index + 1) & mask) {
            const auto entry = buckets + index * 16;
            const auto stored = memory.read64(entry);
            if (stored == sel) return false;
            if (stored) continue;
            memory.write64(entry + 8, imp);
            memory.write64(entry, sel);
            return true;
        }
        throw std::runtime_error("Objective-C method cache has no empty bucket");
    }
    void cache_fill(Class& value, Address sel, Address imp) {
        if (!cache_enabled || value.cache_disabled || value.protocol_marker) return;
        auto& memory = process.main_engine();
        try {
            if (!value.cache_buckets || (value.cache_occupied + 1) * 4 > (value.cache_mask + 1) * 3) {
                const auto old = value.cache_buckets;
                const auto old_capacity = old ? value.cache_mask + 1 : 0;
                auto capacity = old ? old_capacity * 2 : cache_initial;
                const bool rehash = capacity <= cache_maximum;
                if (!rehash) capacity = old_capacity; // A full maximal cache starts over.
                const auto buckets = bucket_allocate(capacity);
                const auto mask = capacity - 1;
                std::uint32_t occupied{};
                if (old && rehash) for (std::uint32_t index = 0; index < old_capacity; ++index) {
                    const auto stored = memory.read64(old + index * 16ULL);
                    if (stored && cache_insert(buckets, mask, stored, memory.read64(old + index * 16ULL + 8))) ++occupied;
                }
                // The check word first: a class whose storage is read-only stays uncached.
                if (!old) memory.write64(value.address + cache_check, value.address);
                memory.write64(value.address + cache_word, (Address{mask} << 48) | buckets);
                if (old) retired_buckets.push_back(old);
                else cached_classes.push_back(&value);
                value.cache_buckets = buckets; value.cache_mask = mask; value.cache_occupied = occupied;
            }
            if (cache_insert(value.cache_buckets, value.cache_mask, sel, imp)) ++value.cache_occupied;
        } catch (const std::exception&) {
            value.cache_disabled = true;
            value.forget_weak_methods();
            if (value.cache_buckets) {
                try { memory.write64(value.address + cache_word, 0); } catch (const std::exception&) {}
            }
        }
    }
    // Every method change (add_native, class_addMethod, class_replaceMethod,
    // method_setImplementation, categories, rollback, disposeClassPair).
    void flush_caches(std::initializer_list<std::pair<Address, Address>> exchanged = {}) {
        std::lock_guard lock(mutex);
        note_fork_mutation();
        invalidate_caches_locked(exchanged);
    }
    // Dropping derived lookup results alone is safe across process fork.
    // Missing-method and weak-reference lookups still need a new generation.
    void invalidate_caches_locked(std::initializer_list<std::pair<Address, Address>> exchanged) {
        generation.fetch_add(1, std::memory_order_acq_rel);
        auto& memory = process.main_engine();
        std::erase_if(cached_classes, [&](Class* value) {
            // An exchange changes only the two Method records. A subclass
            // overriding that selector has a distinct Method, even when its
            // old implementation happens to be the very same function.
            if (exchanged.size()) {
                bool affected = false;
                for (const auto& [sel, descriptor] : exchanged) {
                    if (!probe_buckets(memory, value->cache_buckets, value->cache_mask, sel)) continue;
                    const auto entry = method(value->address, sel);
                    if (entry && entry->descriptor == descriptor) { affected = true; break; }
                }
                if (!affected) return false;
            }
            value->forget_weak_methods();
            try { memory.write64(value->address + cache_word, 0); } catch (const std::exception&) {}
            retired_buckets.push_back(value->cache_buckets);
            value->cache_buckets = 0; value->cache_mask = 0; value->cache_occupied = 0;
            return true;
        });
    }
    // The IMP for instances of `address` (lookup from that class), cached
    // once the class is initialized; 0 when there is no method.
    Address class_imp(Address address, Address sel, std::atomic<std::uint64_t>* missing = nullptr) {
        if (missing && missing->load(std::memory_order_acquire) == generation.load(std::memory_order_acquire)) return 0;
        if (const auto imp = cache_probe(address, sel)) return imp;
        std::lock_guard lock(mutex);
        const auto entry = method(address, sel, false, cache_enabled ? missing : nullptr);
        if (!entry) return 0;
        auto& value = class_record(address);
        if (!value.metaclass && value.initialized.load(std::memory_order_acquire)) cache_fill(value, sel, entry->implementation);
        return entry->implementation;
    }
    bool class_responds(Address address, Address sel) {
        if (!address || !sel) return false;
        if (cache_probe(address, sel)) return true;
        return method(address, sel).has_value();
    }
    bool uses_root_methods(Class& value, std::atomic<std::uint64_t>& cache, std::initializer_list<Address> methods,
                           bool allow_absent = false, Address required = 0) {
        const auto known = cache.load(std::memory_order_acquire);
        if ((known >> 2) == generation.load(std::memory_order_acquire)) return (known & 3) == 1;
        std::lock_guard lock(mutex);
        bool plain = true;
        for (const auto sel : methods) {
            const auto entry = method(value.address, sel);
            if (entry ? !entry->root_default : (!allow_absent || (required && sel == required))) { plain = false; break; }
        }
        cache.store((generation.load(std::memory_order_relaxed) << 2) | (plain ? 1U : 2U), std::memory_order_release);
        return plain;
    }
    bool default_rr(Class& value) {
        return uses_root_methods(value, value.default_rr,
            {sel_retain, sel_release, sel_autorelease, sel_retain_count,
             sel_try_retain, sel_is_deallocating, sel_allows_weak, sel_retain_weak}, true);
    }
    bool default_alloc(Address address) {
        auto& value = class_record(address);
        return value.initialized.load(std::memory_order_acquire) &&
            uses_root_methods(class_record(value.meta), value.default_alloc, {sel_alloc, sel_alloc_zone});
    }
    bool default_core(Class& value) {
        // An override of any Core selector disables the shortcut. Some
        // selectors (e.g. -new) can be absent, but class itself must exist.
        return uses_root_methods(value, value.default_core,
            {sel_class, sel_self, sel_new, sel_is_kind, sel_responds}, true, sel_class);
    }
    // A first message still enters dispatch so +initialize can run. For a
    // class receiver the initialization state is on the ordinary class.
    Address default_core_class(Address receiver) {
        if (!receiver) return 0;
        const auto actual = object_class(receiver);
        auto& target = class_record(actual);
        const auto& owner = target.metaclass ? class_record(receiver) : target;
        return owner.initialized.load(std::memory_order_acquire) && default_core(target) ? actual : 0;
    }
    bool inherits_from(Address address, Address target) const {
        for (std::uint32_t depth = 0; address && depth <= 4096; ++depth) {
            if (address == target) return true;
            address = class_record(address).super;
        }
        return false;
    }
    // Sample the same decisions as the optimized entry points. A raw IMP
    // write preserves the method's default bit, even after a cache flush.
    unsigned custom_groups(Class& owner, bool meta) {
        auto& target = meta ? class_record(owner.meta) : owner;
        unsigned groups{};
        if ((print_custom & custom_awz) && meta && !default_alloc(owner.address)) groups |= custom_awz;
        if ((print_custom & custom_rr) && !default_rr(target)) groups |= custom_rr;
        if ((print_custom & custom_core) && !default_core(target)) groups |= custom_core;
        return groups;
    }
    void report_custom_methods(Class* initialized = nullptr) {
        if (!print_custom) return;
        std::vector<std::string> messages;
        {
            std::lock_guard lock(mutex);
            const auto observe = [&](Class& owner) {
                if (owner.metaclass || !owner.registered || !owner.initialized.load(std::memory_order_acquire)) return;
                for (const bool meta : {false, true}) {
                    if (meta && owner.shared_meta) continue;
                    auto& target = meta ? class_record(owner.meta) : owner;
                    const auto active = custom_groups(owner, meta);
                    const auto added = active & ~std::exchange(target.reported_custom, active);
                    if (!added) continue;
                    const auto inherited = owner.super ? custom_groups(class_record(owner.super), meta) : 0U;
                    const auto record = [&](unsigned bit, const char* group) {
                        if (!(added & bit)) return;
                        messages.push_back(std::string("CUSTOM ") + group + ": " + owner.name +
                            (meta ? " (meta)" : "") + ((inherited & bit) ? " (inherited)" : ""));
                    };
                    record(custom_awz, "AWZ");
                    record(custom_rr, "RR");
                    record(custom_core, "Core");
                }
            };
            if (initialized) {
                if (class_table.find(initialized->address) == initialized) observe(*initialized);
            } else {
                // A method change can also affect already initialized subclasses.
                for (const auto& entry : classes) observe(*entry.second);
            }
        }
        // diagnostic() can enter the guest for getpid and must run unlocked.
        for (const auto& message : messages) diagnostic(message);
    }
    // .cxx_construct (construct) or .cxx_destruct IMPs of a class.
    void refresh_hooks(Class& value) {
        const auto now = generation.load(std::memory_order_relaxed);
        if (value.hooks_generation != now) {
            std::vector<Address> ancestors;
            value.permits_packing = objc_isa::can_encode(value.address);
            for (auto current = value.address; current; current = cls(current)->super) {
                if (ancestors.size() > 4096) throw std::runtime_error("cyclic Objective-C inheritance");
                const auto ancestor = cls(current);
                // Swift, Blocks, and libdispatch have independent ownership
                // layouts, including when a class acquires a new superclass.
                if (ancestor->swift || ancestor->block || ancestor->metaclass || ancestor->name == "OS_object" ||
                    ancestor->name == "_TtCs12_SwiftObject" || ancestor->name == "SwiftObject")
                    value.permits_packing = false;
                ancestors.push_back(current);
            }
            value.constructors.clear(); value.destructors.clear();
            for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it)
                if (const auto entry = method(*it, sel_construct, true))
                    value.constructors.push_back({entry->implementation, cls(*it)->super});
            for (const auto address : ancestors)
                if (const auto entry = method(address, sel_destruct, true)) value.destructors.push_back(entry->implementation);
            value.hooks_generation = now;
        }
    }
    struct InstanceIsa { bool packed{}, has_dtor{}; };
    InstanceIsa instance_isa(Class& value) {
        if (!packed_instances) return {};
        std::lock_guard lock(mutex);
        refresh_hooks(value);
        return {value.permits_packing, !value.destructors.empty()};
    }
    template<bool construct> auto hooks(Class& value) {
        std::lock_guard lock(mutex);
        refresh_hooks(value);
        if constexpr (construct) return value.constructors;
        else return value.destructors;
    }
    // Calls an IMP with integer arguments: a host native method's handler
    // directly on this thread, anything else through the guest.
    Address invoke_imp(Address imp, std::initializer_list<Address> args) {
        auto& engine = process.calling_engine();
        if (const auto* handler = handler_table.find(imp)) {
            perf::add(perf::objc_native_direct);
            auto state = engine.state();
            std::size_t index = 0;
            for (const auto value : args) state.x[index++] = value;
            (*handler)(state, engine);
            return state.x[0];
        }
        perf::add(perf::objc_send_guest);
        return engine.invoke_callback(imp, std::span(args.begin(), args.size()));
    }
    // Caller holds the runtime mutex. Encodings are immutable C strings, like
    // those returned by protocol reflection. Only the Method itself is mutable.
    void write_method(const Method& result) {
        auto& memory = process.main_engine();
        if constexpr (std::endian::native == std::endian::little) {
            const std::array<Address, 3> words{result.selector, result.types, result.implementation};
            memory.write_bytes(result.descriptor, {reinterpret_cast<const std::uint8_t*>(words.data()), sizeof(words)});
        } else {
            memory.write64(result.descriptor, result.selector);
            memory.write64(result.descriptor + 8, result.types);
            memory.write64(result.descriptor + 16, result.implementation);
        }
    }
    Method make_method(std::string_view name, Address implementation, Address types) {
        if (!implementation) throw std::runtime_error("Objective-C method has null implementation");
        Method result{arena_allocate(24), selector(name), implementation, types};
        write_method(result);
        return result;
    }
    bool fork_image_code(Address imp) const {
        if (!imp || (imp & 3) || handler_table.find(imp)) return false;
        if (std::none_of(fork_layout->code.begin(), fork_layout->code.end(), [imp](const auto& range) {
            return range.begin <= imp && imp < range.end && range.end - imp >= 4;
        })) return false;
        const auto code = process.main_engine().query_region(imp);
        // The reference engine stores owned image bytes in ordinary
        // regions. Its mapped flag describes external backing.
        return code && code->readable && code->executable && !code->writable &&
            code->size >= 4 && imp - code->base <= code->size - 4;
    }
    bool fork_method_target(const Class& owner, Address sel, Address imp) const {
        return fork_layout && fork_layout->method_base && owner.module == fork_layout->module &&
            !owner.native && !owner.swift && !owner.disposable && !owner.constructed && owner.registered &&
            selector_addresses.contains(sel) && fork_image_code(imp);
    }
    // Both sides derive all destinations locally. Never use a snapshot
    // address as an allocation request or as an unchecked write target.
    bool place_fork_method(ForkState::AddedMethod& entry, Address& cursor,
                           const string_hash_map<Address>& encodings) const {
        if (entry.encoding.size() > ForkState::max_encoding || entry.encoding.find('\0') != std::string::npos) return false;
        entry.descriptor = cursor;
        cursor += 24;
        if (const auto found = encodings.find(entry.encoding); found != encodings.end()) entry.types = found->second;
        else {
            entry.types = cursor;
            cursor += (entry.encoding.size() + 8) & ~Address{7};
        }
        return cursor <= fork_layout->method_base + arena_chunk;
    }
    void publish_fork_method(Class& owner, const ForkState::AddedMethod& entry) {
        if (type_strings.emplace(entry.encoding, entry.types).second) {
            process.main_engine().write_bytes(entry.types,
                {reinterpret_cast<const std::uint8_t*>(entry.encoding.c_str()), entry.encoding.size() + 1});
        }
        Method value{entry.descriptor, entry.selector, entry.implementation, entry.types, false, true};
        write_method(value);
        owner.methods.emplace(value.selector, value);
        owner.has_dynamic_methods = true;
        method_owners[value.descriptor] = owner.address;
        fork_layout->methods.push_back(entry);
    }
    bool capture_fork_methods(ForkState& state, ForkRefusal refuse) const {
        const transmute::GuestMemory& memory = process.main_engine();
        for (const auto& entry : fork_layout->methods) {
            const auto owner = classes.find(entry.owner);
            if (owner == classes.end() || !fork_method_target(*owner->second, entry.selector, entry.implementation))
                return refuse("added method no longer targets static guest code");
            const auto found = owner->second->methods.find(entry.selector);
            if (found == owner->second->methods.end() || !found->second.dynamic ||
                found->second.descriptor != entry.descriptor || found->second.implementation != entry.implementation ||
                found->second.types != entry.types) return refuse("added method registration changed");
            // Guest code can edit a published Method directly, bypassing
            // method_setImplementation and the mutation flag.
            if (memory.read64(entry.descriptor) != entry.selector || memory.read64(entry.descriptor + 8) != entry.types ||
                memory.read64(entry.descriptor + 16) != entry.implementation)
                return refuse("added method descriptor changed");
            if (memory.read8(entry.types + entry.encoding.size()) || text(memory, entry.types) != entry.encoding)
                return refuse("added method encoding changed");
        }
        state.methods = fork_layout->methods;
        return true;
    }
    void restore_fork_methods(const ForkState& state) {
        if (!fork_layout->methods.empty() || state.methods.size() > ForkState::max_methods)
            throw std::runtime_error("invalid Objective-C method count at fork");
        if (state.methods.empty()) return;
        // Validate the entire sequence before publishing even its first
        // Method. Several methods can share a new interned encoding.
        auto cursor = fork_layout->method_base;
        auto encodings = type_strings;
        std::set<std::pair<Address, Address>> seen;
        for (const auto& entry : state.methods) {
            const auto owner = classes.find(entry.owner);
            auto expected = entry;
            if (owner == classes.end() || !fork_method_target(*owner->second, entry.selector, entry.implementation) ||
                owner->second->methods.contains(entry.selector) || !seen.emplace(entry.owner, entry.selector).second ||
                !place_fork_method(expected, cursor, encodings) || expected.descriptor != entry.descriptor ||
                expected.types != entry.types)
                throw std::runtime_error("invalid Objective-C method at fork");
            encodings.emplace(entry.encoding, entry.types);
        }
        invalidate_caches_locked({});
        for (const auto& entry : state.methods) publish_fork_method(*classes.at(entry.owner), entry);
        fork_layout->next_method = cursor;
    }
    Method make_method(const ObjcMethodInfo& info, const ObjcClassInfo* owner = nullptr) {
        // The metadata decoder reserves an empty encoding for a NULL pointer.
        auto entry = make_method(info.selector, info.implementation, info.types.empty() ? 0 : type_string(info.types));
        // The native Swift root implements NSObject's Core contract. Only
        // its original method list gets this treatment. Its retain/release
        // and allocation methods belong to the guest Swift runtime.
        if (owner && owner->root && owner->name == "_TtCs12_SwiftObject" &&
            (owner->is_metaclass ? owner->metaclass == owner->address : !owner->superclass)) {
            const auto sel = entry.selector;
            entry.root_default = sel == sel_class || sel == sel_self || sel == sel_new ||
                                 sel == sel_is_kind || sel == sel_responds;
        }
        return entry;
    }
    // The guest descriptor has already been updated under mutex. Preserve
    // the same optimization state when a category hides this Method and
    // rollback later restores it. Only raw IMP writes keep the defaults.
    void update_implementation(Address owner, Address sel, Address descriptor, Address imp, bool raw) {
        auto& current = cls(owner)->methods.at(sel);
        if (current.descriptor == descriptor) {
            current.implementation = imp;
            if (!raw) current.root_default = false;
            return;
        }
        if (raw) return;
        for (auto& image : images) for (auto& change : image.second.replaced) {
            auto& previous = change.previous;
            if (previous && previous->descriptor == descriptor) {
                previous->root_default = false;
                return;
            }
        }
    }
    // Darwin LP64 Swift metadata may have a prefix before the objc_class
    // address point. classSize covers that prefix and the Swift suffix.
    struct SwiftExtent { Address base, size, offset; };
    static SwiftExtent swift_extent(const transmute::GuestMemory& memory, Address address) {
        const Address size = memory.read32(address + 56), offset = memory.read32(address + 60);
        if (offset > address || (offset & 7) || size > (1U << 26) || size < offset + 72)
            throw std::runtime_error("invalid Swift class metadata extent");
        return {address - offset, size, offset};
    }
    struct SwiftRecords {
        Address ordinary{}, meta{}, kind{};
        ProcessContext::RuntimeStorage ordinary_storage, meta_storage;
    };
    SwiftRecords copy_swift_records(std::unique_lock<std::recursive_mutex>& lock,
                                    const std::shared_ptr<Class>& source, Address extra, bool pair) {
        const auto live = [&] {
            const auto found = classes.find(source->address);
            return found != classes.end() && found->second == source;
        };
        // A fixup may dispose the source. Keep its guest allocation alive
        // until we can reacquire the class lock and check its identity.
        const auto source_storage = source->storage;
        if (source->swift_pending) {
            lock.unlock();
            realize_swift(*source);
            lock.lock();
            if (!live() || source->swift_pending) return {};
        }
        auto& memory = process.main_engine();
        const auto extent = swift_extent(memory, source->address);
        const auto kind = memory.read64(source->address + 32) & 3;
        const auto copy = [&](ProcessContext::RuntimeStorage& allocation) -> Address {
            const auto aligned = (extent.size + 7ULL) & ~7ULL;
            Address storage{};
            if (process.allocate_runtime_block) {
                allocation = process.allocate_runtime_block(aligned + extra);
                if (!allocation) return 0;
                storage = allocation->base;
            } else {
                // Standalone Objective-C providers can run without libSystem.
                storage = arena_allocate(aligned + extra, 16);
            }
            const auto record = storage + extent.offset;
            memory.copy_bytes(storage, extent.base, extent.size);
            memory.fill_bytes(record, 0, 40);   // isa, superclass, cache and Objective-C data
            memory.write64(record + 64, 0);    // Swift class description
            if (extra) memory.fill_bytes(storage + aligned, 0, extra);
            return record;
        };
        // Both records inherit the ordinary superclass's Swift fields.
        // Handlers can call into the runtime before this pair is published.
        SwiftRecords records;
        records.kind = kind;
        records.ordinary = copy(records.ordinary_storage);
        if (!records.ordinary) return {};
        if (pair) {
            records.meta = copy(records.meta_storage);
            if (!records.meta) return {};
        }
        const auto fixups = copy_fixups;
        for (const auto record : {records.ordinary, records.meta}) {
            if (!record) continue;
            for (const auto& handler : fixups) {
                if (handler.module && !images.contains(handler.module)) continue;
                lock.unlock();
                static_cast<void>(invoke_imp(handler.function, {source->address, record}));
                lock.lock();
                if (!live()) return {};
            }
        }
        return records;
    }
    void finish_swift_record(Class& value, Address kind) {
        auto& memory = process.main_engine();
        // Each class needs its own name and layout. The superclass's Swift
        // initializer has already run, so don't propagate its trailing slot.
        const auto ro = arena_allocate(72);
        if (const auto original = value.flags_address.load()) {
            memory.copy_bytes(ro, original, 72);
            value.flags_address = ro;
        } else memory.fill_bytes(ro, 0, 72);
        memory.write32(ro, (memory.read32(ro) & ~0x40U) | 0x80000000U | (value.metaclass ? 1U : 0U));
        memory.write32(ro + 4, value.metaclass ? 40U : value.instance_start);
        memory.write32(ro + 8, value.size.load());
        memory.write64(ro + 24, value.name_address);
        memory.write64(value.address + 32, ro | kind);
        value.swift = true;
    }
    // `storage` (at least 40 bytes) holds the class record when another
    // provider already exported its address (the Blocks isa symbols).
    // `extra` zeroed bytes follow the class and the metaclass structures (objc_allocateClassPair's
    // extraBytes: object_getIndexedIvars of the class or metaclass).
    Address native_class(std::string name, Address superclass, std::uint32_t size, bool publish = true, Address storage = 0,
                         std::uint64_t extra = 0) {
        std::unique_lock lock(mutex);
        const bool duplicate = names.contains(name);
        if (!publish && (name.empty() || duplicate)) return 0;
        if (duplicate || size < 8 || size > (1U << 26) || extra > (1U << 26) || (storage && extra))
            throw std::runtime_error("invalid or duplicate Objective-C class " + name);
        const auto parent = superclass ? cls(superclass) : nullptr;
        if (!publish && parent && (!parent->registered || parent->metaclass)) return 0;
        if (parent && parent->metaclass) throw std::runtime_error("metaclass cannot be an instance superclass");
        SwiftRecords records;
        if (!publish && parent && parent->swift) {
            records = copy_swift_records(lock, parent, extra, true);
            if (!records.ordinary || names.contains(name)) return 0;
        }
        if (parent) size = std::max(size, parent->size.load());
        auto value = std::make_shared<Class>();
        auto meta = std::make_shared<Class>();
        value->address = records.ordinary ? records.ordinary : storage ? storage : arena_allocate(40 + extra, 16);
        value->meta = records.meta ? records.meta : arena_allocate(40 + extra, 16);
        if (extra && !records.ordinary)
            for (const auto address : {value->address, value->meta}) process.main_engine().fill_bytes(address + 40, 0, extra);
        value->super = superclass; value->name = std::move(name); value->name_address = string(value->name); value->size = size;
        meta->address = value->meta; meta->name = value->name; meta->name_address = value->name_address; meta->metaclass = true;
        value->native = meta->native = true;
        value->constructed = !publish;
        value->disposable = !publish;
        value->registered = publish;
        if (!publish) value->instance_start = size;
        value->generation_pending = publish && superclass && realized_class_generation_slot;
        meta->size = 40;
        meta->meta = superclass ? cls(cls(superclass)->meta)->meta : meta->address;
        meta->super = superclass ? cls(superclass)->meta : value->address;
        if (records.ordinary) {
            value->storage = std::move(records.ordinary_storage);
            meta->storage = std::move(records.meta_storage);
            finish_swift_record(*value, records.kind);
            finish_swift_record(*meta, records.kind);
        }
        process.main_engine().write64(value->address, value->meta);
        process.main_engine().write64(value->address + 8, superclass);
        process.main_engine().write64(meta->address, meta->meta);
        process.main_engine().write64(meta->address + 8, meta->super);
        publish_class(value); publish_class(meta); names.emplace(value->name, value->address);
        if (publish) {
            process.install_export(objc_library, "_OBJC_CLASS_$_" + value->name, {value->address, ExportKind::data});
            process.install_export(objc_library, "_OBJC_METACLASS_$_" + value->name, {meta->address, ExportKind::data});
            process.install_export(foundation_library, "_OBJC_CLASS_$_" + value->name, {value->address, ExportKind::data});
            process.install_export(foundation_library, "_OBJC_METACLASS_$_" + value->name, {meta->address, ExportKind::data});
        }
        return value->address;
    }
    // The Ivar of `owner`'s instance variable: one descriptor per class and name, so lookups
    // compare equal. Caller holds mutex.
    std::map<std::pair<Address, std::string>, Address> ivar_descriptors;
    Address ivar_descriptor(Address owner, const ObjcIvarInfo& value) {
        auto& slot = ivar_descriptors[{owner, value.name}];
        if (slot) { ivar_records.insert_or_assign(slot, value); return slot; }
        const auto address = arena_allocate(32);
        auto& memory = process.main_engine();
        memory.write64(address, value.offset_address); memory.write64(address + 8, string(value.name));
        memory.write64(address + 16, string(value.types)); memory.write32(address + 24, value.alignment); memory.write32(address + 28, value.size);
        ivar_records.emplace(address, value);
        slot = address;
        return address;
    }
    // Darwin's objc_ivar_memory_management_t. Unknown is an MRC field for
    // which the caller chooses a default. ARC's unsafe_unretained is explicit.
    enum class IvarOwnership : unsigned { unknown, strong, weak, unretained };
    Address ivar_layout(const Class& owner, bool weak, const transmute::GuestMemory& memory) const {
        if (owner.metaclass) return 0;
        if (const auto ro = owner.flags_address.load()) return memory.read64(ro + (weak ? 56 : 16));
        const auto it = ivar_layouts.find({owner.address, weak});
        return it == ivar_layouts.end() ? 0 : it->second;
    }
    // Each byte skips the high nibble's pointer words, then describes the
    // low nibble's words. The origin is the first aligned word introduced by
    // this class, even after a larger superclass slides its ivar offsets.
    template<class Visitor>
    bool visit_ivar_layout(const Class& owner, const transmute::GuestMemory& memory, Visitor visit) const {
        const auto ro = owner.flags_address.load();
        const bool arc = ro && (memory.read32(ro) & 0x80U); // RO_IS_ARC
        for (const bool weak : {false, true}) {
            if (!weak && ro && !arc) continue;
            const auto layout = ivar_layout(owner, weak, memory);
            if (!layout) continue;
            Address cursor = (owner.instance_start + 7ULL) & ~7ULL;
            for (unsigned index = 0; ; ++index) {
                if (index >= 4096 || layout > UINT64_MAX - index)
                    throw std::runtime_error("invalid Objective-C ivar layout");
                const auto run = memory.read8(layout + index);
                if (!run) break;
                cursor += (run >> 4) * 8ULL;
                const auto end = cursor + (run & 15U) * 8ULL;
                if (cursor != end && (cursor < 8 || end > owner.size))
                    throw std::runtime_error("Objective-C ivar layout outside class instance");
                for (; cursor < end; cursor += 8)
                    visit(cursor, weak ? IvarOwnership::weak : IvarOwnership::strong);
            }
        }
        return arc;
    }
    struct IvarAccess { Address offset; IvarOwnership ownership; };
    IvarAccess ivar_access(Address owner, Address ivar, const transmute::GuestMemory& memory) {
        std::lock_guard lock(mutex);
        const auto found = ivar_records.find(ivar);
        if (found == ivar_records.end()) throw std::runtime_error("invalid Objective-C Ivar");
        const auto& field = found->second;
        for (; owner; owner = cls(owner)->super) {
            const auto descriptor = ivar_descriptors.find({owner, field.name});
            if (descriptor == ivar_descriptors.end() || descriptor->second != ivar) continue;
            auto kind = IvarOwnership::unknown;
            const bool arc = visit_ivar_layout(*cls(owner), memory, [&](Address offset, IvarOwnership ownership) {
                if (offset == field.offset) kind = ownership;
            });
            if (arc && kind == IvarOwnership::unknown) kind = IvarOwnership::unretained;
            return {field.offset, kind};
        }
        throw std::runtime_error("Objective-C Ivar not found in class hierarchy");
    }
    void store_strong(transmute::GuestMemory& memory, Address slot, Address value) {
        const auto old = memory.read64(slot);
        if (old == value) return;
        const auto replacement = retain(value);
        try { memory.write64(slot, replacement); } catch (...) { release(replacement); throw; }
        release(old);
    }
    void copy_weak(Address destination, Address source) {
        const auto object = load_weak_retained(source);
        try { static_cast<void>(store_weak(destination, object)); } catch (...) { release(object); throw; }
        release(object);
    }
    Address read_ivar(transmute::GuestMemory& memory, Address object, Address ivar, Address caller = 0) {
        if (!object || !ivar) return 0;
        const auto [offset, kind] = ivar_access(object_class(object), ivar, memory);
        if (kind == IvarOwnership::weak) return return_autoreleased(load_weak_retained(object + offset), caller, memory);
        return memory.read64(object + offset);
    }
    void write_ivar(transmute::GuestMemory& memory, Address object, Address ivar, Address value, bool strong_default) {
        if (!object || !ivar) return;
        const auto [offset, kind] = ivar_access(object_class(object), ivar, memory);
        if (kind == IvarOwnership::weak) store_weak(object + offset, value);
        else if (kind == IvarOwnership::strong || (kind == IvarOwnership::unknown && strong_default))
            store_strong(memory, object + offset, value);
        else memory.write64(object + offset, value);
    }
    enum class Allocation { ordinary, raw, copy };
    Address copy_instance(transmute::GuestMemory& memory, Address source, Address extra) {
        if (!source || tagged(source)) return source;
        const auto address = object_class(source);
        std::map<Address, IvarOwnership> managed;
        Address size{};
        {
            std::lock_guard lock(mutex);
            size = cls(address)->size;
            for (auto owner = address; owner; owner = cls(owner)->super) {
                visit_ivar_layout(*cls(owner), memory, [&](Address offset, IvarOwnership kind) {
                    if (offset + 8 > size || !managed.emplace(offset, kind).second)
                        throw std::runtime_error("invalid Objective-C ownership layout for object_copy");
                });
            }
        }
        // The extra bytes belong to the source too. Do not copy past its
        // allocation when the caller provides an inconsistent size.
        if (extra) {
            const auto record = process.objects().find(source);
            const auto indexed = std::max<Address>((size + 7ULL) & ~7ULL, 8ULL);
            if (!record || indexed > record->size || extra > record->size - indexed) return 0;
            size = indexed + extra;
        }
        // Never byte-copy an ARC slot. The copy needs its own retain and its
        // own weak registration, and the source's weak value may already be dying.
        const auto copy = allocate(address, extra, Allocation::copy);
        try {
            Address cursor = 8; // keep the new isa
            for (const auto& [offset, kind] : managed) {
                if (offset > cursor) memory.copy_bytes(copy + cursor, source + cursor, offset - cursor);
                if (kind == IvarOwnership::weak) copy_weak(copy + offset, source + offset);
                else store_strong(memory, copy + offset, memory.read64(source + offset));
                cursor = offset + 8;
            }
            if (size > cursor) memory.copy_bytes(copy + cursor, source + cursor, size - cursor);
        } catch (...) {
            for (const auto& [offset, kind] : managed) {
                if (kind == IvarOwnership::weak) destroy_weak(copy + offset);
                else release(memory.read64(copy + offset));
            }
            process.objects().dispose(copy);
            throw;
        }
        return copy;
    }
    Address add_native(Address address, std::string name, transmute::GuestCallHandler handler, bool class_method, std::string types = "@@:") {
        if (!handler) throw std::runtime_error("Objective-C native method has no handler");
        auto shared = std::make_shared<const transmute::GuestCallHandler>(std::move(handler));
        constexpr std::string_view prefix = "___alchemy_objc_method_";
        std::string symbol;
        symbol.reserve(prefix.size() + 21 + name.size()); // decimal uint64 + '_'
        symbol.append(prefix).append(std::to_string(address)).append(1, '_').append(name);
        const auto imp = process.install_function(std::move(symbol),
            [shared](transmute::CpuState& state, transmute::GuestMemory& memory) { (*shared)(state, memory); }, objc_library);
        std::unique_lock lock(mutex);
        const bool report = print_custom && class_record(address).initialized.load(std::memory_order_acquire);
        const auto record = make_method(name, imp, type_string(types));
        if (perf::enabled()) perf::name_address(imp, std::string(class_method ? "+[" : "-[") + cls(address)->name + " " + name + "]");
        handlers.push_back(shared);
        handler_table.insert(imp, shared.get());
        if (class_method) address = cls(address)->meta;
        cls(address)->methods[record.selector] = record;
        method_owners[record.descriptor] = address;
        flush_caches();
        lock.unlock();
        if (report) report_custom_methods();
        return imp;
    }
    Address push_pool(ThreadContext& thread) {
        return_slot() = {};
        Address token = 1;
        if (debug_pool_allocation || thread.autorelease_storage || !thread.autorelease_pools.empty()) {
            thread.autorelease_storage = true;
            token = process.allocate_pool_token();
        }
        thread.autorelease_pools.push_back({token, {}});
        return token;
    }
    template<class Callback>
    void with_autorelease_pool(Callback callback) {
        auto thread = process.current_thread();
        const auto token = push_pool(*thread);
        try {
            callback();
        } catch (...) {
            // Preserve the original guest exception, even if a deallocator fails.
            try { drain(*thread, token); } catch (...) {}
            throw;
        }
        drain(*thread, token);
    }
    // objc4's private thread record starts with an initializing-classes
    // descriptor (int capacity, Class *metaclasses). Keep the active stack
    // visible during observers, +initialize itself and pool draining. Use
    // host-owned bounds and addresses even if guest code edits the record.
    template<class Callback>
    void with_initializing_class(Address meta, Callback callback) {
        const auto thread = process.current_thread();
        if (!thread->pthread_storage || ProcessContext::fork_child_guard()) return callback();
        auto& memory = process.calling_engine();
        const auto data = thread->pthread_storage + ThreadContext::objc_offset;
        const auto key = memory.read64(thread->pthread_storage + ThreadContext::objc_key * 8);
        const auto index = thread->objc_initializing_depth;
        if (key != data) {
            if (key || index) return callback();
            thread->bind_objc_storage(memory);
        }
        if (index >= 65536) throw std::runtime_error("Objective-C class initialization nesting exceeds 65536");
        const auto list = data + ThreadContext::objc_list_offset;
        const auto previous = thread->objc_initializing_array;
        const bool grow = index >= ThreadContext::objc_inline_count && std::has_single_bit(index);
        const auto entries = grow ? process.allocate_guest(index * 16ULL, 8)
                                  : (index ? previous : data + ThreadContext::objc_entries_offset);
        const auto restore = [&] {
            thread->objc_initializing_array = previous;
            thread->objc_initializing_depth = index;
            if (grow) {
                process.release_guest(entries);
                memory.write64(list + 8, previous);
                memory.write32(list, index);
            } else {
                memory.write64(entries + index * 8ULL, 0);
            }
        };
        try {
            if (grow) {
                // The outer array remains live and unchanged until this
                // nested initializer returns, including on an exception.
                memory.copy_bytes(entries, previous, index * 8ULL);
                memory.fill_bytes(entries + index * 8ULL, 0, index * 8ULL);
                memory.write64(list + 8, entries);
                memory.write32(list, index * 2);
            }
            memory.write64(entries + index * 8ULL, meta);
            thread->objc_initializing_array = entries;
            thread->objc_initializing_depth = index + 1;
            callback();
        } catch (...) {
            try { restore(); } catch (...) {}
            throw;
        }
        restore();
    }
    // The guest runtime captures the primary exception before it would
    // unwind into invoke_callback's synthetic frame. Transfer it to the
    // nearest guest entry after unwinding the provider's own bookkeeping.
    struct GuestMethodException final : std::exception {
        Address primary, resume;
        GuestMethodException(Address value, Address target) : primary(value), resume(target) {}
        const char* what() const noexcept override { return "Objective-C method threw outside a guest call"; }
    };
    void invoke_runtime_method(Address implementation, Address receiver, Address sel, Address missing = 0) {
        // Keep host handlers and clients without an exception runtime on
        // the direct path. Never load a dylib just to guard a callback.
        if (!handler_table.find(implementation) && process.has_image_named("libc++abi.dylib")) {
            const auto run = cxx_runtime(missing ? "___alchemy_objc_run_resolver" : "___alchemy_objc_run_initializer");
            const auto resume = run ? cxx_runtime("___alchemy_objc_resume_initializer") : 0;
            if (resume) {
                const auto thread = process.current_thread();
                const auto& alternate = thread->objc_exception_handlers;
                const auto previous = alternate.empty() ? 0 : alternate.back().token;
                const auto primary = missing ? invoke_imp(run, {implementation, receiver, sel, missing})
                                             : invoke_imp(run, {implementation, receiver, sel});
                if (primary) {
                    // This boundary catches in C++, so no ObjC personality
                    // necessarily visited the escaping callback's frames.
                    try {
                        unwind_objc_handlers(*thread, [previous](const auto& entry) { return entry.token > previous; },
                            [this](Address fn, Address context) { static_cast<void>(invoke_imp(fn, {0, context})); });
                    } catch (...) {
                        if (const auto drop = cxx_runtime("___cxa_decrement_exception_refcount"))
                            static_cast<void>(invoke_imp(drop, {primary}));
                        throw;
                    }
                    throw GuestMethodException(primary, resume);
                }
                return;
            }
        }
        if (missing) static_cast<void>(invoke_imp(implementation, {receiver, sel, missing}));
        else static_cast<void>(invoke_imp(implementation, {receiver, sel}));
    }
    void finish_initialization(Class& value, Class* unfinished_super, std::exception_ptr failure = {}) {
        if (unfinished_super && !failure) {
            // The owner can message this subclass recursively. Other threads
            // must still pass through the unfinished ancestor and donate there.
            std::lock_guard lock(value.initialize_mutex);
            value.initializer_priority = nullptr; // this callback's scope is about to unwind
            value.state = Class::State::waiting_super;
            value.pending_sibling = std::exchange(unfinished_super->pending_children, &value);
            return;
        }
        const bool nested = value.pending_children != nullptr;
        // Flatten each sibling list onto the remaining work, superclass
        // first. Completion must not allocate or retain a child's stack frame.
        for (auto* current = &value; current;) {
            auto* next = std::exchange(current->pending_sibling, nullptr);
            for (auto* child = std::exchange(current->pending_children, nullptr); child;) {
                auto* sibling = child->pending_sibling;
                child->pending_sibling = next;
                next = child;
                child = sibling;
            }
            {
                std::lock_guard lock(current->initialize_mutex);
                current->initializer_priority = nullptr;
                current->owner = {};
                current->initialize_error = failure;
                current->state = failure ? Class::State::failed : Class::State::complete;
                if (!failure) current->initialized.store(true, std::memory_order_release);
            }
            current->initialize_changed.notify_all();
            current = next;
        }
        if (!failure && print_custom) report_custom_methods(nested ? nullptr : &value);
    }
    // A normal objc_msgSend already has an ABI-complete guest frame.
    // Keep an eligible first +initialize entirely above that frame so
    // fork can return to it without resurrecting an invoke_callback.
    Address install_initializer_stub() {
        auto& engine = process.main_engine();
        const auto finish = process.install_function("___alchemy_objc_finish_initializer", [this](auto& state, auto& memory) {
            finish_guest_initializer(state, memory);
        }, "alchemy.internal");
        const auto result = process.allocate_guest(sizeof(initializer_stub) + 16, 16);
        for (std::size_t i = 0; i < initializer_stub.size(); ++i)
            engine.write32(result + i * 4, initializer_stub[i]);
        engine.write64(result + sizeof(initializer_stub), finish);
        engine.write64(result + sizeof(initializer_stub) + 8, engine.read64(send + dispatcher_literal));
        engine.set_memory_access(result, true, false, true);
        return result;
    }
    bool initializer_frame(const transmute::ReferenceEngine& memory, Address frame, Address owner) const {
        const auto [low, high] = memory.stack_bounds();
        return !(frame & 15) && frame >= low && frame <= high && high - frame >= 224 &&
            memory.read64(frame) == owner && selector_addresses.contains(memory.read64(frame + 8)) &&
            !memory.read64(frame + 208) && fork_image_code(memory.read64(frame + dispatcher_saved_lr));
    }
    // Called with the runtime lock. Inherited initializers, Swift
    // realization and unfinished ancestors still use the ordinary path.
    Address initializer_imp(const Class& value) const {
        if (value.metaclass || (value.super && !class_record(value.super).initialized.load(std::memory_order_acquire))) return 0;
        const auto& meta = class_record(value.meta);
        const auto entry = meta.methods.find(sel_initialize);
        if (entry == meta.methods.end() || entry->second.dynamic) return 0;
        const auto& declared = entry->second;
        const auto& memory = process.main_engine();
        if (!fork_method_target(value, sel_initialize, declared.implementation) ||
            memory.read64(value.address) != value.meta || memory.read64(value.address + 8) != value.super ||
            memory.read64(declared.descriptor) != sel_initialize || memory.read64(declared.descriptor + 8) != declared.types ||
            memory.read64(declared.descriptor + 16) != declared.implementation) return 0;
        return declared.implementation;
    }
    static Address initializer_entries(const ThreadContext& thread) {
        return thread.pthread_storage + ThreadContext::objc_offset + ThreadContext::objc_entries_offset;
    }
    static bool initializer_storage(const ThreadContext& thread, const transmute::GuestMemory& memory, Address meta) {
        if (!thread.owns_objc_storage(memory)) return false;
        const auto data = thread.pthread_storage + ThreadContext::objc_offset;
        const auto list = data + ThreadContext::objc_list_offset;
        const auto entries = initializer_entries(thread);
        if (memory.read64(data) != list || memory.read32(list) != ThreadContext::objc_inline_count ||
            memory.read64(list + 8) != entries || memory.read64(entries) != meta) return false;
        for (unsigned i = 1; i < ThreadContext::objc_inline_count; ++i)
            if (memory.read64(entries + 8 * i)) return false;
        return true;
    }
    void activate_initializer(Class& value, const std::shared_ptr<ThreadContext>& thread,
                              ForkState::Initializer saved, bool restoring = false) {
        auto active = std::make_unique<ActiveInitializer>(saved, thread);
        if (!restoring) thread->engine->write64(initializer_entries(*thread), value.meta);
        if (thread->engine == &process.main_engine()) main_initializer = &value;
        thread->objc_guest_initializer = value.address;
        thread->objc_initializing_array = initializer_entries(*thread);
        thread->objc_initializing_depth = 1;
        value.initializer_priority = &active->priority;
        value.owner = active->host;
        value.guest_initializer = std::move(active);
        value.state = Class::State::running;
    }
    template<class Engine>
    bool outer_guest_run(Engine& engine) const {
        if constexpr (requires { engine.in_outer_guest_run(); }) return engine.in_outer_guest_run();
        // The reference interpreter has no process fork. It can execute
        // the guest dispatch path, but never export an engine continuation.
        return &engine == &process.main_engine();
    }
    bool begin_guest_initializer(transmute::CpuState& s, transmute::GuestMemory& memory) {
        if (multithreaded_child || s.x[30] != send + dispatcher_resume || !process.can_fork_static_objc() ||
            fork_runtime_changed || ProcessContext::fork_child_guard()) return false;
        const auto* target = class_table.find(s.x[0]);
        if (!target || target->initialized || target->metaclass || target->protocol_marker ||
            target->swift || target->native || target->disposable || target->constructed || !target->registered ||
            target->module != fork_layout->module) return false;
        const auto thread = process.current_thread();
        const auto eligible_thread = [&] {
            return thread->engine == &memory && outer_guest_run(*thread->engine) && thread->pthread_storage &&
                !thread->priority_scope && !thread->objc_initializing_depth && !thread->objc_guest_initializer &&
                thread->objc_exception_handlers.empty() && !thread->exiting_process;
        };
        if (!eligible_thread()) return false;
        // A first send to a subclass may still have to initialize its
        // ancestor. Complete that ordinary call before choosing a stub
        // for the original receiver, with no runtime or class lock held.
        if (const auto super = target->super.load(); super && initialize(super)) return false;
        std::scoped_lock lock(mutex, will_initialize_mutex);
        const auto found = classes.find(s.x[0]);
        if (found == classes.end() || found->second.get() != target || !will_initialize.empty() ||
            fork_runtime_changed || !process.can_fork_static_objc() || !eligible_thread()) return false;
        auto& value = *found->second;
        std::lock_guard guard(value.initialize_mutex);
        if (value.state != Class::State::fresh) return false;
        const auto imp = initializer_imp(value);
        if (!imp || !initializer_frame(*thread->engine, s.sp, value.address)) return false;
        if (!memory.read64(thread->pthread_storage + ThreadContext::objc_key * 8)) thread->bind_objc_storage(memory);
        if (!initializer_storage(*thread, memory, 0)) return false;
        const auto pool = push_pool(*thread);
        try { activate_initializer(value, thread, {value.address, imp, s.sp, pool}); }
        catch (...) { thread->autorelease_pools.pop_back(); throw; }
        s.x[1] = sel_initialize;
        s.x[2] = imp;
        redirect_to(s, fork_layout->initializer_stub_address);
        return true;
    }
    std::exception_ptr close_guest_initializer(Class& value, std::exception_ptr failure) {
        // Keep the donation target alive until finish_initialization
        // clears it under the class lock and wakes any waiting callers.
        auto active = std::move(value.guest_initializer);
        auto& thread = *active->thread;
        if (thread.engine == &process.main_engine()) main_initializer = nullptr;
        thread.objc_guest_initializer = 0;
        thread.objc_initializing_depth = 0;
        thread.objc_initializing_array = 0;
        try { if (thread.pthread_storage) thread.engine->write64(initializer_entries(thread), 0); }
        catch (...) { if (!failure) failure = std::current_exception(); }
        finish_initialization(value, nullptr, failure);
        return failure;
    }
    void finish_guest_initializer(const transmute::CpuState& s, transmute::GuestMemory& memory) {
        const auto thread = process.current_thread();
        auto* value = class_table.find(thread->objc_guest_initializer);
        auto* active = value ? value->guest_initializer.get() : nullptr;
        if (thread->engine != &memory || !thread->in_guest_initializer() || !active || active->thread != thread || active->finishing ||
            active->host != std::this_thread::get_id() || s.sp != active->saved.frame ||
            s.x[30] != fork_layout->initializer_stub_address + 16 || thread->priority_scope != &active->priority)
            throw std::runtime_error("invalid Objective-C initializer continuation");
        active->finishing = true;
        std::exception_ptr failure;
        try {
            if (memory.read64(s.sp + 216) != send + dispatcher_resume)
                throw std::runtime_error("invalid Objective-C initializer return address");
            drain(*thread, active->saved.pool);
        } catch (...) { failure = std::current_exception(); }
        if (const auto error = close_guest_initializer(*value, failure)) std::rethrow_exception(error);
    }
    void abandon_initializer(Class* value) noexcept {
        if (!value || !value->guest_initializer || value->guest_initializer->finishing) return;
        // Called only by the owner after unwinding. Leave the autorelease
        // pool for normal cleanup, never call a guest IMP here.
        try {
            throw std::runtime_error("guest exited during Objective-C +initialize");
        } catch (...) {
            try { static_cast<void>(close_guest_initializer(*value, std::current_exception())); }
            catch (...) {} // Teardown must preserve the original error.
        }
    }
    void abandon_initializer(ThreadContext& thread) noexcept {
        if (thread.in_guest_initializer()) abandon_initializer(class_table.find(thread.objc_guest_initializer));
    }
    bool valid_guest_initializer(const ForkState::Initializer& saved, const Class& value,
                                 const ThreadContext& thread) const {
        const auto& memory = *thread.engine;
        return fork_layout->initializer_stub_address && process.can_fork_static_objc() &&
            !thread.exiting_process && thread.objc_exception_handlers.empty() &&
            thread.unpooled_autoreleases.empty() && !thread.autorelease_pools.empty() &&
            thread.autorelease_pools.back().token == saved.pool && saved.pool &&
            std::all_of(thread.autorelease_pools.begin(), thread.autorelease_pools.end(),
                [](const auto& pool) { return pool.objects.empty(); }) &&
            !value.initialized && !value.pending_children && !value.pending_sibling &&
            saved.implementation && saved.implementation == initializer_imp(value) &&
            initializer_frame(memory, saved.frame, value.address) && memory.read64(saved.frame + 216) == send + dispatcher_resume &&
            initializer_storage(thread, memory, value.meta);
    }
    // Called with this class locked. A discarded peer must be a real,
    // parked member of the checked roster before inspecting its engine.
    bool capture_guest_initializer(const Class& value, ForkState& state, ForkRefusal refuse,
                                   std::span<const std::uint64_t> parked) const {
        const auto& active = *value.guest_initializer;
        const auto& thread = *active.thread;
        const bool caller = thread.engine == &process.main_engine();
        if (parked.empty() ? (!caller || process.threads_seen() != 1)
                           : !std::binary_search(parked.begin(), parked.end(), thread.identity))
            return refuse("initializer outside the parked pthread roster");
        if (!thread.engine || active.finishing || !outer_guest_run(*thread.engine))
            return refuse("initializer outside resumable guest execution");
        if (!thread.in_guest_initializer() || thread.priority_scope != &active.priority ||
            thread.objc_guest_initializer != value.address || active.saved.owner != value.address ||
            thread.objc_initializing_array != initializer_entries(thread) ||
            value.state != Class::State::running || value.owner != active.host ||
            caller != (active.host == std::this_thread::get_id()) || caller != (main_initializer == &value) ||
            value.initializer_priority != &active.priority) return refuse("initializer owner or nesting changed");
        if (!valid_guest_initializer(active.saved, value, thread)) return refuse("invalid guest initializer continuation");
        if (caller) state.initializer = active.saved;
        return true;
    }
    void restore_guest_initializer(const ForkState::Initializer& saved) {
        const auto thread = process.thread(process.main_engine());
        const auto owner = classes.find(saved.owner);
        if (owner == classes.end() || main_initializer || thread->priority_scope || thread->objc_guest_initializer ||
            process.threads_seen() != 1 || thread->objc_initializing_depth || thread->objc_initializing_array)
            throw std::runtime_error("invalid Objective-C initializer owner at fork");
        auto& value = *owner->second;
        std::lock_guard guard(value.initialize_mutex);
        if (value.state != Class::State::fresh || !valid_guest_initializer(saved, value, *thread))
            throw std::runtime_error("invalid Objective-C initializer frame at fork");
        activate_initializer(value, thread, saved, true);
    }
    // After a multithreaded fork no other thread can finish an initializer
    // or release its locks. Darwin treats root implementations (including
    // subclasses using that same IMP) as trivial. Do not execute even those
    // IMPs. A distinct implementation cannot safely be skipped or retried.
    void check_fork_child_initializer(Class& value) {
        if (!value.super) return;
        const auto entry = method(value.meta, sel_initialize);
        if (!entry) return;
        auto* root = &value;
        for (std::size_t depth = 0; root->super; ++depth) {
            if (depth > 4096) throw std::runtime_error("cyclic Objective-C inheritance");
            root = &class_record(root->super);
        }
        const auto inherited = method(root->meta, sel_initialize);
        if (inherited && inherited->implementation == entry->implementation) return;
        const auto reason = "+[" + diagnostic_name(value) +
            " initialize] may have been in progress in another thread when fork() was called.";
        diagnostic(reason);
        fatal_error(reason + " We cannot safely call it or ignore it in the fork() child process. "
                    "Crashing instead. Set a breakpoint on objc_initializeAfterForkError to debug.", true);
    }
    // Only recursive messages on the initializing thread can return with
    // an unfinished class. A subclass can then defer its publication to it.
    Class* initialize(Address address) {
        auto& value = class_record(address);
        if (value.metaclass || value.initialized.load(std::memory_order_acquire)) return nullptr;
        if (value.native) { std::lock_guard lock(mutex); observe_class(value); }
        // Swift initializes the requested metadata and publishes its ancestry.
        // Objective-C +initialize itself still runs superclass first.
        realize_swift(value);
        const auto superclass = value.super.load();
        auto* unfinished_super = superclass ? initialize(superclass) : nullptr;
        const auto thread = process.current_thread();
        ThreadContext::PriorityScope priority(*thread);
        decltype(will_initialize) observers;
        {
            std::unique_lock registration(will_initialize_mutex);
            std::unique_lock lock(value.initialize_mutex);
            if (value.state != Class::State::fresh) {
                registration.unlock();
                if (value.initializing()) {
                    if (value.owner == std::this_thread::get_id()) return &value;
                    // A higher-priority caller cannot make progress until this
                    // +initialize returns. Scope the donation to this class,
                    // including when its owner initializes another class inside.
                    if (value.initializer_priority) value.initializer_priority->donate(thread->effective_priority());
                    value.initialize_changed.wait(lock, [&] { return !value.initializing(); });
                }
                if (value.state == Class::State::failed) std::rethrow_exception(value.initialize_error);
                return nullptr;
            }
            // A later registration sees this class running and replays it
            // directly. Only earlier observers belong to this snapshot.
            observers = will_initialize;
            value.initializer_priority = &priority;
            value.state = Class::State::running; value.owner = std::this_thread::get_id();
        }
        try {
            if (multithreaded_child && value.module) check_fork_child_initializer(value);
            else with_initializing_class(value.meta, [&] {
                for (const auto& [function, context] : observers) static_cast<void>(invoke_imp(function, {context, address}));
                if (const auto entry = method(value.meta, sel_initialize)) {
                    with_autorelease_pool([&] { invoke_runtime_method(entry->implementation, address, sel_initialize); });
                }
            });
        } catch (const GuestMethodException&) {
            // A guest throw completes +initialize. Only the triggering
            // message sees it, and later sends can initialize subclasses.
            finish_initialization(value, unfinished_super);
            throw;
        } catch (...) {
            finish_initialization(value, unfinished_super, std::current_exception());
            throw;
        }
        finish_initialization(value, unfinished_super);
        return unfinished_super ? &value : nullptr;
    }
    // super_mode: 0 objc_msgSend, 1 objc_msgSendSuper2, 2 objc_msgSendSuper, 3 _objc_msgForward.
    Address lookup(Address receiver, Address sel, unsigned super_mode, const transmute::GuestMemory& memory, Address caller = 0,
                   Address* forwarded = nullptr) {
        if (super_mode == 3) {
            if (!receiver) return nil;
            return forward(receiver, object_class(receiver), 0, sel, memory, forwarded, true);
        }
        Address start{};
        if (super_mode) {
            const auto original = receiver;
            receiver = memory.read64(original);
            start = memory.read64(original + 8);
            const auto& value = class_record(start);
            if (super_mode == 1) {
                start = value.super;
                if (!start && receiver) throw std::runtime_error("Objective-C super message from a root class");
            }
        }
        return resolve(receiver, start, sel, memory, caller, super_mode ? nullptr : forwarded);
    }
    // objc_msgSend's method resolution: +initialize, then the method found
    // from `start` (0: the receiver's class) up the superclass chain. Fills
    // the start class's cache once the receiver's class is initialized.
    // `forwarded`, when the caller can replace the receiver (objc_msgSend's slow path and the
    // host send path), receives the -forwardingTargetForSelector: target the IMP belongs to.
    Address resolve(Address receiver, Address start, Address sel, const transmute::GuestMemory& memory, Address caller,
                    Address* forwarded = nullptr) {
        if (!receiver) return nil;
        const auto actual = object_class(receiver);
        auto* initialize_class = class_table.find(receiver);
        if (!initialize_class || initialize_class->protocol_marker) initialize_class = &class_record(actual);
        if (!initialize_class->initialized.load(std::memory_order_acquire)) initialize(initialize_class->address);
        const auto from = start ? start : actual;
        if (const auto imp = cache_probe(from, sel)) { perf::add(perf::objc_slow_cached); return imp; }
        std::unique_lock lock(mutex);
        const auto entry = method(from, sel);
        if (trace_filter().enabled) trace(receiver, actual, sel, entry, memory, caller);
        if (!entry) {
            lock.unlock();
            return forward(receiver, actual, start, sel, memory, forwarded, false);
        }
        // Immediates reach this lookup directly and have no isa word to read.
        if (cache_enabled && initialize_class->initialized.load(std::memory_order_acquire) &&
            (start || tagged(receiver) || objc_isa::decode(process.objects().load_isa(receiver)) == actual)) {
            cache_fill(class_record(from), sel, entry->implementation);
            perf::add(perf::objc_slow_filled);
        }
        return entry->implementation;
    }
    // Resolution starts at the class being searched. For a class method,
    // recover the ordinary class corresponding to the starting metaclass.
    // Walking the receiver's hierarchy also handles shared metaclasses.
    Address resolver_class(Address from, Address receiver = 0) {
        const auto& record = class_record(from);
        if (!record.metaclass) return from;
        if (record.meta == from) return record.super.load(); // root metaclass
        std::lock_guard lock(mutex);
        for (auto remaining = classes.size(); receiver && remaining; --remaining) {
            const auto found = classes.find(receiver);
            if (found == classes.end()) break;
            if (!found->second->metaclass && found->second->meta == from) return receiver;
            receiver = found->second->super;
        }
        const auto named = names.find(record.name);
        if (named != names.end() && cls(named->second)->meta == from) return named->second;
        // An unnamed Swift class or a duplicate can be absent from names.
        for (const auto& [address, value] : classes)
            if (!value->metaclass && !value->shared_meta && value->meta == from) return address;
        return 0;
    }
    Address resolve_missing_method(Address from, Address target, Address sel) {
        const auto attempt = [&](Address owner, Address resolver) -> Address {
            if (!owner || !class_responds(object_class(owner), resolver)) return 0;
            const auto imp = resolve(owner, 0, resolver, process.calling_engine(), 0);
            invoke_runtime_method(imp, owner, resolver, sel);
            // The installed method is authoritative, regardless of the BOOL.
            if (const auto entry = method(from, sel)) return entry->implementation;
            return 0;
        };
        // A missing class method can also be added as an instance method
        // of the metaclass if +resolveClassMethod: did not supply it.
        if (from != target)
            if (const auto imp = attempt(target, sel_resolve_class)) return imp;
        return attempt(from, sel_resolve_instance);
    }
    bool responds_to(Address from, Address sel, Address receiver = 0) {
        return from && sel && (class_responds(from, sel) || resolve_missing_method(from, resolver_class(from, receiver), sel));
    }
    // Message forwarding for a message no method answers, in objc4's order:
    // +resolveInstanceMethod: (+resolveClassMethod: for a class receiver) may add the method;
    // -forwardingTargetForSelector: may name another receiver (where the caller can replace
    // it, and not for super sends); then the explicit handler or Foundation's default
    // -forwardInvocation: path receives the original message registers. With
    // none of these, the message stops explicitly. `skip_resolve`: _objc_msgForward, which
    // forwards without resolving.
    Address forward(Address receiver, Address actual, Address start, Address sel, const transmute::GuestMemory& memory,
                    Address* forwarded, bool skip_resolve) {
        thread_local unsigned depth = 0;
        struct Depth { Depth() { ++depth; } ~Depth() { --depth; } } nested;
        if (depth > 32) throw std::runtime_error("Objective-C message forwarding does not end: " + message_name(receiver, actual, sel, memory));
        // A custom root class need not implement NSObject's optional resolution
        // or fast-forwarding hooks. Never forward a missing hook to itself.
        if (!skip_resolve && sel != sel_resolve_class && sel != sel_resolve_instance && sel != sel_forwarding_target) {
            const auto from = start ? start : actual;
            if (const auto imp = resolve_missing_method(from, resolver_class(from, receiver), sel)) return imp;
        }
        if (forwarded && !start && sel != sel_forwarding_target && sel != sel_resolve_class && sel != sel_resolve_instance &&
            class_responds(actual, sel_forwarding_target)) {
            CallRegs query{};
            query.x[2] = sel;
            const auto target = send_message(receiver, 0, sel_forwarding_target, query).x0;
            if (target && target != receiver) {
                *forwarded = target;
                return resolve(target, 0, sel, memory, 0, forwarded);
            }
        }
        Address handler{};
        {
            std::lock_guard lock(mutex);
            if (forward_handler) handler = *forward_handler;
            else if (!process.objc_runtime_only) handler = foundation_forward_handler;
        }
        if (handler) return handler;
        if (probe_messages.load(std::memory_order_relaxed)) return probe_missing(receiver, actual, sel, memory);
        std::ostringstream reason;
        reason << message_name(receiver, actual, sel, memory) << ": unrecognized selector sent to instance 0x"
               << std::hex << receiver << " (no message forward handler is installed)";
        if (!process.executable.empty()) fatal_error(reason.str(), true);
        // A standalone host lookup has no guest process to terminate.
        // Keep its catchable API error and the explicit forwarding context.
        diagnostic(reason.str());
        std::string context = "unsupported Objective-C message ";
        if (skip_resolve) context += "forwarding (_objc_msgForward) of " +
            (sel ? text(memory, sel) : std::string("a null selector")) + " to ";
        throw std::runtime_error(context + reason.str());
    }
    // class_getMethodImplementation's answer: the method's IMP after resolution, else
    // _objc_msgForward (which forwards when called).
    Address implementation_or_forward(Address cls_address, Address sel, bool dispatch = false) {
        if (!cls_address || !sel) return 0;
        // Looking up a callable IMP can run +initialize, including for a
        // metaclass lookup. Never invoke guest code under the class map lock.
        const auto target = resolver_class(cls_address);
        if (target) initialize(target);
        if (dispatch) {
            if (const auto imp = class_imp(cls_address, sel)) return imp;
        } else if (const auto entry = method(cls_address, sel)) return entry->implementation;
        if (const auto imp = resolve_missing_method(cls_address, target, sel)) return imp;
        return message_forward;
    }
    // Probe mode: log the missing message once and answer with the nil IMP
    // (zero x0/x1/v0-v3). Never cached, so a method added later still wins.
    Address probe_missing(Address receiver, Address actual, Address sel, const transmute::GuestMemory& memory) {
        auto name = message_name(receiver, actual, sel, memory);
        bool redump{};
        {
            std::lock_guard lock(mutex);
            if (!probed_set.insert(name).second) return nil;
            probed_order.push_back(name);
            if (!dump_path.empty()) {
                std::size_t count{};
                for (const auto& [address, value] : classes) count += value->native && !value->metaclass;
                redump = count != dumped_native;
            }
        }
        std::cerr << ("[alchemy probe] message " + name + "\n") << std::flush;
        if (redump) write_dump();
        return nil;
    }
    std::string dump_json() {
        std::lock_guard lock(mutex);
        const auto quote = [](std::string_view value) {
            std::string out = "\"";
            for (const char c : value) {
                if (c == '"' || c == '\\') { out += '\\'; out += c; }
                else if (static_cast<unsigned char>(c) < 0x20) {
                    char buffer[8];
                    std::snprintf(buffer, sizeof buffer, "\\u%04x", static_cast<unsigned>(static_cast<unsigned char>(c)));
                    out += buffer;
                } else out += c;
            }
            return out + "\"";
        };
        std::ostringstream out;
        out << "{\"classes\":[";
        bool first = true;
        std::size_t native_count{};
        for (const auto& [address, value] : classes) {
            if (value->metaclass || value->protocol_marker) continue;
            native_count += value->native;
            std::array<std::vector<std::string>, 4> lists; // instance, class, guest_instance, guest_class
            for (const bool meta : {false, true}) {
                const auto owner = classes.find(meta ? value->meta : address);
                if (owner == classes.end()) continue;
                for (const auto& [selector_address, method] : owner->second->methods) {
                    std::string selector_name;
                    try { selector_name = text(process.main_engine(), selector_address); } catch (const std::exception&) { continue; }
                    const bool host = handler_table.find(method.implementation) != nullptr;
                    lists[(host ? 0 : 2) + (meta ? 1 : 0)].push_back(std::move(selector_name));
                }
            }
            std::string super_name;
            if (value->super) if (const auto found = classes.find(value->super); found != classes.end()) super_name = found->second->name;
            out << (first ? "" : ",") << "\n{\"name\":" << quote(value->name) << ",\"super\":" << quote(super_name)
                << ",\"native\":" << (value->native ? "true" : "false");
            first = false;
            static constexpr std::array<const char*, 4> keys{"instance", "class", "guest_instance", "guest_class"};
            for (std::size_t i = 0; i < lists.size(); ++i) {
                std::sort(lists[i].begin(), lists[i].end());
                out << ",\"" << keys[i] << "\":[";
                for (std::size_t j = 0; j < lists[i].size(); ++j) out << (j ? "," : "") << quote(lists[i][j]);
                out << "]";
            }
            out << "}";
        }
        out << "\n]}\n";
        dumped_native = native_count;
        return out.str();
    }
    void write_dump() {
        if (dump_path.empty()) return;
        const auto json = dump_json();
        std::ofstream file(std::filesystem::path(dump_path), std::ios::binary | std::ios::trunc);
        file << json;
        if (!file) std::cerr << "alchemy: cannot write ALCHEMY_DUMP_OBJC file " << dump_path << '\n';
    }
    // "-[Class selector]" or "+[Class selector]" for diagnostics.
    std::string message_name(Address receiver, Address actual, Address sel, const transmute::GuestMemory& memory) {
        std::string name = "?";
        bool class_message{};
        { std::lock_guard lock(mutex); class_message = classes.contains(receiver);
          if (const auto found = classes.find(actual); found != classes.end()) name = found->second->name; }
        std::string selector_name = "?";
        try { selector_name = text(memory, sel); } catch (const std::exception&) {}
        return std::string(class_message ? "+[" : "-[") + name + " " + selector_name + "]";
    }
    void trace(Address receiver, Address actual, Address sel, const std::optional<Method>& entry,
               const transmute::GuestMemory& memory, Address caller) {
        std::string receiver_name, owner_name;
        {
            std::lock_guard lock(mutex);
            if (const auto found = classes.find(actual); found != classes.end()) receiver_name = found->second->name;
            if (entry) if (const auto owner = method_owners.find(entry->descriptor); owner != method_owners.end())
                if (const auto found = classes.find(owner->second); found != classes.end()) owner_name = found->second->name;
        }
        const auto& filter = trace_filter();
        if (!filter.matches(receiver_name) && (owner_name.empty() || !filter.matches(owner_name))) return;
        std::ostringstream line;
        line << "[objc] " << message_name(receiver, actual, sel, memory);
        if (!owner_name.empty() && owner_name != receiver_name) line << " (" << owner_name << ")";
        if (!entry) line << " MISSING";
        if (!caller) line << " from host";
        else {
            line << " from ";
            bool named{};
            for (const auto& image : process.images()) {
                if (caller < image.begin || caller >= image.end) continue;
                line << std::filesystem::path(image.name).filename().string() << "+0x" << std::hex << (caller - image.begin);
                named = true;
                break;
            }
            if (!named) line << "0x" << std::hex << caller;
        }
        line << '\n';
        std::cerr << line.str() << std::flush;
    }
    // Calls an IMP with a full register image. Host native methods run their
    // handler directly on this thread; everything else enters the guest.
    CallResult call_imp(Address imp, const CallRegs& registers) {
        const auto* handler = handler_table.find(imp);
        auto& engine = process.calling_engine();
        // Native handlers read stack arguments from guest memory at state.sp.
        if (!handler || !registers.stack.empty()) {
            perf::add(perf::objc_send_guest);
            return EngineAdapter(engine).call_regs(imp, registers);
        }
        perf::add(perf::objc_native_direct);
        auto state = engine.state();
        for (std::size_t index = 0; index < registers.x.size(); ++index) state.x[index] = registers.x[index];
        state.x[8] = registers.indirect_result;
        for (std::size_t index = 0; index < registers.v.size(); ++index) state.v[index] = registers.v[index];
        (*handler)(state, engine);
        CallResult result{state.x[0], state.x[1], {}, true};
        for (std::size_t index = 0; index < result.v.size(); ++index) result.v[index] = state.v[index];
        return result;
    }
    // "<name>: <reason>" of a thrown object (an NSException or anything with
    // -name/-reason), else its class name.
    std::string exception_text(Address object, const transmute::GuestMemory& memory) {
        if (!object) return "nil";
        const auto string_of = [&](std::string_view selector_text) -> std::string {
            const auto sel = selector(selector_text);
            try {
                if (!class_responds(object_class(object), sel)) return {};
                const auto value = send_message(object, 0, sel, {}).x0;
                if (!value || !class_responds(object_class(value), selector("UTF8String"))) return {};
                const auto utf8 = send_message(value, 0, selector("UTF8String"), {}).x0;
                return utf8 ? text(memory, utf8) : std::string{};
            } catch (const std::exception&) { return {}; }
        };
        auto name = string_of("name");
        const auto reason = string_of("reason");
        if (name.empty()) {
            try { std::lock_guard lock(mutex); name = cls(object_class(object))->name; } catch (const std::exception&) { name = "object"; }
        }
        return reason.empty() ? name : name + ": " + reason;
    }
    CallResult send_message(Address receiver, Address start, Address sel, CallRegs registers) {
        if (!receiver) { CallResult zero{}; zero.complete = true; return zero; }
        Address forwarded{};
        const auto imp = resolve(receiver, start, sel, process.calling_engine(), 0, start ? nullptr : &forwarded);
        registers.x[0] = forwarded ? forwarded : receiver; registers.x[1] = sel;
        return call_imp(imp, registers);
    }
    void deallocate(Address self) {
        // object_setClass may have changed the deallocator since allocation.
        const auto actual = object_class(self);
        auto sel = sel_dealloc;
        if (has_custom_dealloc_initiation.load(std::memory_order_acquire)) {
            std::lock_guard lock(mutex);
            auto current = actual;
            for (std::uint32_t depth = 0; current; ++depth) {
                if (depth > 4096) throw std::runtime_error("cyclic Objective-C inheritance");
                const auto owner = cls(current);
                if (owner->custom_dealloc_initiation) { sel = sel_initiate_dealloc; break; }
                current = owner->super;
            }
        }
        if (const auto imp = class_imp(actual, sel)) {
            // The hook can dispatch -dealloc to another thread. Transfer
            // responsibility before the callback can publish its context.
            if (sel == sel_initiate_dealloc) process.objects().require(self)->custom_deallocation = true;
            static_cast<void>(invoke_imp(imp, {self, sel}));
        } else if (sel == sel_initiate_dealloc) throw std::runtime_error("missing Objective-C _objc_initiateDealloc method");
    }
    // Guest code can calloc an instance and write its isa directly. Only
    // claim a live allocation base large enough for a realized guest layout.
    // Provider payloads, Swift and Blocks have their own storage contracts.
    bool adopt_raw_instance(Address object, Address isa) {
        const auto* value = class_table.find(isa);
        if (!value || !value->registered || value->metaclass || value->protocol_marker ||
            value->native || value->swift || value->block || (object & 7)) return false;
        const auto size = process.resolve(system_library, "_malloc_size");
        const auto free_block = process.resolve(system_library, "_free");
        if (!size || !free_block) return false;
        const std::array<Address, 1> args{object};
        const auto bytes = process.calling_engine().invoke_callback(size->address, args);
        std::shared_lock allocation(value->allocation_mutex);
        const auto required = (static_cast<Address>(value->size) + 7) & ~Address{7};
        if (bytes < 8 || bytes < required) return false;
        process.objects().adopt_malloc(object, bytes, isa, free_block->address,
            [this](Address self) { deallocate(self); });
        return true;
    }
    // A cached send or a custom -release calling [super release] can reach
    // NSObject without object_class having looked up this instance. Only
    // inspect the guest malloc allocation when the store has no record.
    Address root_retain(Address object) {
        if (!object || immortal(object) || process.objects().retain_if_present(object)) return object;
        static_cast<void>(adopt_raw_instance(object, process.objects().load_isa(object)));
        return process.objects().retain(object);
    }
    void root_release(Address object) {
        if (!object || immortal(object) || process.objects().release_if_present(object)) return;
        static_cast<void>(adopt_raw_instance(object, process.objects().load_isa(object)));
        process.objects().release(object);
    }
    Address root_retain_count(Address object) {
        if (!object || immortal(object)) return object ? UINT64_MAX : 0;
        auto record = process.objects().find(object);
        if (!record) {
            static_cast<void>(adopt_raw_instance(object, process.objects().load_isa(object)));
            record = process.objects().require(object);
        }
        return record->immortal ? UINT64_MAX : record->references.load();
    }
    // `extra`: class_createInstance's indexed bytes after the instance
    // (the Swift runtime tail-allocates boxed values and errors there).
    // class_createInstance is a raw allocation. The first message to the
    // instance, including an optimized ownership operation, initializes it.
    Address allocate(Address address, std::uint64_t extra = 0, Allocation mode = Allocation::ordinary) {
        auto& value = class_record(address);
        if (value.metaclass || !value.registered) throw std::runtime_error("cannot allocate an unregistered class or metaclass");
        if (extra > (1ULL << 30)) throw std::runtime_error("Objective-C extra instance bytes exceed limit");
        if (mode == Allocation::ordinary) initialize(address);
        const auto layout = instance_isa(value);
        Address object{};
        {
            std::shared_lock allocation(value.allocation_mutex, std::defer_lock);
            if (value.module) allocation.lock();
            const auto aligned_size = std::max<std::uint64_t>((static_cast<std::uint64_t>(value.size) + 7ULL) & ~7ULL, 8ULL);
            object = process.objects().create(aligned_size + extra, address, ObjectKind::instance, {},
                [this](Address self) { deallocate(self); }, false, layout.packed, layout.has_dtor);
        }
        // object_copy fills the storage itself, bypassing .cxx_construct.
        if (mode == Allocation::copy) return object;
        try {
            if (!construct(value, object)) throw std::runtime_error("Objective-C instance construction failed");
        } catch (...) { process.objects().dispose(object); throw; }
        return object;
    }
    void destruct(Address object, Address start = 0) {
        for (const auto imp : hooks<false>(class_record(start ? start : object_class(object))))
            static_cast<void>(invoke_imp(imp, {object, sel_destruct}));
    }
    void end_instance(Address object, bool dispose) {
        auto& objects = process.objects();
        const auto record = objects.find(object);
        try {
            // A destructed, kept object is only freed. Its isa may now
            // name a zombie class with entirely different destructors.
            if (!dispose || !objects.destructed(object)) destruct(object);
            if (dispose) objects.dispose(object);
            else objects.note_destructed(object);
        } catch (...) { objects.cancel_in_place(record); throw; }
    }
    bool construct(Class& value, Address object) {
        for (const auto& ctor : hooks<true>(value)) {
            if (invoke_imp(ctor.implementation, {object, sel_construct})) continue;
            // A nil result leaves only the superclass portion constructed.
            if (ctor.superclass) destruct(object, ctor.superclass);
            return false;
        }
        return true;
    }
    Address construct_in_place(Address address, Address bytes, transmute::GuestMemory& memory, bool run_constructors = true) {
        if (!address || !bytes || (bytes & 7)) return 0;
        auto& value = class_record(address);
        auto& objects = process.objects();
        if (!value.registered || value.metaclass || value.block || immortal(bytes) || objects.peek(bytes)) return 0;

        // A caller can use a stack buffer, static storage, or a malloc block.
        // Only the latter should ever go through free on normal disposal.
        // The size query can enter guest code, so do it before locking layout.
        Address extent{}, guest_free{};
        if (const auto size = process.resolve(system_library, "_malloc_size")) {
            const std::array<Address, 1> args{bytes};
            extent = process.calling_engine().invoke_callback(size->address, args);
            if (extent) {
                if (const auto release = process.resolve(system_library, "_free")) guest_free = release->address;
            }
        }
        const auto layout = instance_isa(value);
        std::shared_ptr<ObjectRecord> record;
        {
            std::shared_lock allocation(value.allocation_mutex, std::defer_lock);
            if (value.module) allocation.lock();
            const auto required = std::max<Address>((static_cast<Address>(value.size) + 7) & ~Address{7}, 8);
            const auto region = memory.query_region(bytes);
            if (!region || !region->readable || !region->writable || bytes < region->base ||
                required > region->size || bytes - region->base > region->size - required ||
                (extent && extent < required)) return 0;
            const auto capacity = extent ? std::min(extent, region->size - (bytes - region->base)) : required;
            record = objects.begin_in_place(bytes, capacity, address, guest_free,
                [this](Address self) { deallocate(self); }, layout.packed, layout.has_dtor);
        }
        if (!record) return 0;
        // Like class_createInstance, constructing storage does not send
        // +initialize. Constructors can already send messages to self.
        try {
            if (!run_constructors || construct(value, bytes)) return bytes;
        } catch (...) { objects.cancel_in_place(record); throw; }
        objects.cancel_in_place(record);
        return 0;
    }
    Class* ownership_class(Address object) {
        if (!object || tagged(object)) return nullptr;
        if (auto* value = class_table.find(object)) {
            if (value->protocol_marker) return nullptr;
            // The first ownership operation on a class takes the ordinary
            // message path through +initialize. A raw IMP replacement can
            // be visible here even when later optimized operations skip it.
            const bool ready = value->initialized.load(std::memory_order_acquire);
            if (!ready) initialize(object);
            auto& meta = class_record(value->meta);
            return ready && default_rr(meta) ? nullptr : &meta;
        }
        auto& value = class_record(object_class(object));
        if (!value.initialized.load(std::memory_order_acquire)) initialize(value.address);
        return &value;
    }
    Address retain(Address object) {
        auto* value = ownership_class(object);
        if (!value) return object;
        if (!value->metaclass && default_rr(*value)) return process.objects().retain(object);
        return invoke_imp(class_imp(value->address, sel_retain), {object, sel_retain});
    }
    void release(Address object) {
        auto* value = ownership_class(object);
        if (!value) return;
        if (!value->metaclass && default_rr(*value)) { process.objects().release(object); return; }
        static_cast<void>(invoke_imp(class_imp(value->address, sel_release), {object, sel_release}));
    }
    Address autorelease(Address object) {
        auto* value = ownership_class(object);
        if (!value) return object;
        if (!value->metaclass && default_rr(*value)) return queue_autorelease(object);
        return invoke_imp(class_imp(value->address, sel_autorelease), {object, sel_autorelease});
    }
    Address queue_autorelease(Address object) {
        if (!object || tagged(object)) return object;
        // A root autorelease of self from -dealloc must not outlive the
        // object. Other objects autoreleased there still join the active pool.
        if (const auto view = process.objects().peek(object); view && view->destroying) return object;
        const auto thread = process.current_thread();
        thread->autorelease_storage = true;
        if (thread->autorelease_pools.empty()) thread->unpooled_autoreleases.push_back(object);
        else thread->autorelease_pools.back().objects.push_back(object);
        return object;
    }
    // ARM64 ARC return handoff. Keep the pending release in the real pool so
    // an unclaimed return always drains normally. Only the matching caller
    // can remove the exact slot produced by this operation.
    struct ReturnSlot {
        std::weak_ptr<ThreadContext> thread;
        Address object{}, caller{}, pool{};
        std::size_t depth{};
        bool marked{};
    };
    static ReturnSlot& return_slot() {
        static thread_local ReturnSlot slot;
        return slot;
    }
    static std::vector<Address>& autoreleases(ThreadContext& thread) {
        return thread.autorelease_pools.empty() ? thread.unpooled_autoreleases : thread.autorelease_pools.back().objects;
    }
    static Address pool_token(const ThreadContext& thread) {
        return thread.autorelease_pools.empty() ? 0 : thread.autorelease_pools.back().token;
    }
    Address return_autoreleased(Address object, Address caller, const transmute::GuestMemory& memory) {
        return_slot() = {};
        if (!object || immortal(object) || !caller) return autorelease(object);
        const auto thread = process.current_thread();
        const auto token = pool_token(*thread);
        const auto depth = autoreleases(*thread).size();
        // mov x29, x29 is the caller's promise to accept a +1 return. For
        // unmarked calls, run the usual -autorelease override first. A claim
        // may undo its root autorelease only if it actually queued one.
        const auto region = memory.query_region(caller);
        const bool marked = region && region->readable && region->executable &&
                            region->size - (caller - region->base) >= 4 && memory.read32(caller) == 0xaa1d03fdU;
        const auto result = marked ? queue_autorelease(object) : autorelease(object);
        const auto& entries = autoreleases(*thread);
        if (result == object && token == pool_token(*thread) && entries.size() == depth + 1 && entries.back() == object)
            return_slot() = {thread, object, caller, token, depth + 1, marked};
        return result;
    }
    enum class Claim { retain, unsafe, immediate };
    Address claim_return(Address object, Address caller, Claim kind) {
        const auto slot = std::exchange(return_slot(), ReturnSlot{});
        if (slot.object && slot.object == object) {
            const auto thread = slot.thread.lock();
            if (thread && thread == process.current_thread() && slot.pool == pool_token(*thread)) {
                auto& entries = autoreleases(*thread);
                if (entries.size() == slot.depth && entries.back() == object) {
                    // BL advances the return PC another four bytes. A
                    // conventional claim leaves one instruction before BL,
                    // or an extra instruction after the explicit marker.
                    const auto distance = caller - slot.caller;
                    const bool matches = kind == Claim::immediate ? distance == 4 :
                        distance == 8 || (slot.marked && distance == 12);
                    if (matches) {
                        entries.pop_back();
                        if (kind == Claim::unsafe) release(object);
                        return object;
                    }
                    if (slot.marked) {
                        entries.pop_back();
                        static_cast<void>(autorelease(object));
                    }
                }
            }
        }
        return kind == Claim::unsafe ? object : retain(object);
    }
    // Existing entries are finite, even for very large pools. Allow bounded
    // additional work from deallocators that autorelease more objects.
    static std::uint64_t drain_budget(const ThreadContext& thread, std::size_t first) {
        std::uint64_t remaining = 65536;
        for (auto i = first; i < thread.autorelease_pools.size(); ++i)
            remaining += thread.autorelease_pools[i].objects.size();
        return remaining;
    }
    void drain(ThreadContext& thread, Address token, std::uint64_t* cleanup_budget = nullptr) {
        return_slot() = {};
        const auto found = std::find_if(thread.autorelease_pools.begin(), thread.autorelease_pools.end(),
            [token](const auto& pool) { return pool.token == token; });
        if (found == thread.autorelease_pools.end()) {
            std::ostringstream message;
            message << "Invalid or prematurely-freed autorelease pool 0x" << std::hex << token
                    << ". Set a breakpoint on objc_autoreleasePoolInvalid to debug.";
            diagnostic(message.str());
            fatal_error("Invalid autorelease pools are a fatal error");
        }
        const auto index = static_cast<std::size_t>(found - thread.autorelease_pools.begin());
        auto local_budget = cleanup_budget ? 0 : drain_budget(thread, index);
        auto& remaining = cleanup_budget ? *cleanup_budget : local_budget;
        while (thread.autorelease_pools.size() > index) {
            // A deallocator can autorelease more objects or push a nested
            // pool. Keep this pool active and reacquire it after each call.
            auto& objects = thread.autorelease_pools.back().objects;
            if (objects.empty()) {
                thread.autorelease_pools.pop_back();
                continue;
            }
            if (!remaining)
                throw std::runtime_error("Objective-C autorelease cleanup exceeds 65536 additional releases");
            --remaining;
            const auto object = objects.back();
            objects.pop_back();
            release(object);
        }
    }
    void cleanup_thread(ThreadContext& thread) {
        // A non-returning guest initializer never reaches the finish
        // provider. Release waiters before draining the thread's pools.
        abandon_initializer(thread);
        auto remaining = drain_budget(thread, 0) + thread.unpooled_autoreleases.size();
        while (!thread.autorelease_pools.empty() || !thread.unpooled_autoreleases.empty()) {
            if (!thread.autorelease_pools.empty()) drain(thread, thread.autorelease_pools.front().token, &remaining);
            if (thread.unpooled_autoreleases.size() > remaining)
                throw std::runtime_error("Objective-C thread cleanup exceeds 65536 additional releases");
            remaining -= thread.unpooled_autoreleases.size();
            auto pending = std::move(thread.unpooled_autoreleases); thread.unpooled_autoreleases.clear();
            for (auto it = pending.rbegin(); it != pending.rend(); ++it) release(*it);
        }
    }
    // ---- Blocks -------------------------------------------------------------------
    Address blocks_call(std::string_view name, Address block) {
        const auto function = process.resolve(system_library, name);
        if (!function) throw std::runtime_error("Objective-C Block messages require the libSystem Blocks runtime");
        const std::array<Address, 1> args{block};
        return process.calling_engine().invoke_callback(function->address, args);
    }
    bool heap_block(Address block) { return (process.calling_engine().read32(block + 8) & block_needs_free) != 0; }
    // ---- weak references ----------------------------------------------------------
    void remove_weak_referrer(Address object, Address location) {
        const auto found = weak_referrers.find(object);
        if (found != weak_referrers.end() && found->second.remove_and_test_empty(location))
            referrer_nodes.erase(weak_referrers, found);
    }
    // Called with weak_mutex held. Even an uninitialized destination can
    // reuse a registered address. Consult only the side tables for its old
    // target, never the bytes at the destination. Prepare both nodes before
    // writing the slot. A failed allocation or write keeps the old binding.
    void weak_set_target(Address location, WeakTarget target, std::optional<Address> value = std::nullopt) {
        auto found = weak_targets.find(location);
        const auto old = found == weak_targets.end() ? 0 : found->second.object;
        const bool adding = target.object && target.object != old;
        if (adding && !old) found = target_nodes.insert(weak_targets, location);
        try {
            if (adding) {
                auto refs = weak_referrers.find(target.object);
                if (refs == weak_referrers.end()) refs = referrer_nodes.insert(weak_referrers, target.object);
                refs->second.add(location);
            }
            if (value) process.calling_engine().write64(location, *value);
        } catch (...) {
            if (adding) {
                remove_weak_referrer(target.object, location);
                if (!old) target_nodes.erase(weak_targets, found);
            }
            throw;
        }
        if (old && old != target.object) remove_weak_referrer(old, location);
        // Even a same-object store refreshes the route after a class change.
        if (target.object) found->second = target;
        else if (old) target_nodes.erase(weak_targets, found);
    }
    bool is_block(Address object) { return object && !immortal(object) && class_record(object_class(object)).block; }
    struct WeakMethod { Address imp; bool direct; };
    WeakMethod weak_method(Class& value, bool load) {
        const auto sel = load ? sel_retain_weak : sel_allows_weak;
        const auto root_imp = load ? root_retain_weak : root_allows_weak;
        const auto delegate = load ? sel_try_retain : sel_is_deallocating;
        const auto root_delegate = load ? root_try_retain : root_is_deallocating;
        auto& cached = load ? value.root_weak_load_cache : value.root_weak_store_cache;
        // Buckets are never reused. A flush, replacement or guest clearing
        // the cache word ends the shortcut. Raw IMP writes alone do not.
        const auto known = cached.load(std::memory_order_acquire);
        if (known && published_cache(process.calling_engine(), value.address) == known) return {root_imp, true};
        const auto imp = class_imp(value.address, sel);
        if (!imp || imp != root_imp || class_imp(value.address, delegate) != root_delegate)
            return {imp, false};

        if (cache_enabled && value.initialized.load(std::memory_order_acquire) && !value.metaclass) {
            // A swizzle may have replaced the table between the two lookups.
            // Confirm both entries in one owned table before recording it.
            std::lock_guard lock(mutex);
            const auto& memory = process.calling_engine();
            const auto packed = (Address{value.cache_mask} << 48) | value.cache_buckets;
            if (!value.cache_disabled && value.cache_buckets && published_cache(memory, value.address) == packed &&
                probe_buckets(memory, value.cache_buckets, value.cache_mask, sel) == root_imp &&
                probe_buckets(memory, value.cache_buckets, value.cache_mask, delegate) == root_delegate)
                cached.store(packed, std::memory_order_release);
        }
        return {imp, true};
    }
    // Blocks keep their references in their flag word. For other objects the
    // store implements NSObject's default checks, unless the guest overrides
    // either the weak method or the lower-level method that it delegates to.
    Address store_weak(Address location, Address object, bool or_nil = false) {
        if (!location) throw std::runtime_error("Objective-C weak reference has a null location");
        const bool tracked = object && !immortal(object);
        const auto cls = tracked ? object_class(object) : 0;
        const bool block = cls && class_record(cls).block;
        const auto original = object;
        Address notify{}, external_retain{};
        if (cls && !block) {
            const auto [allows, direct] = weak_method(class_record(cls), false);
            if (allows && !direct && !(invoke_imp(allows, {object, sel_allows_weak}) & 0xff)) object = 0;
            if (object) {
                auto& value = class_record(cls);
                if (!default_rr(value))
                    notify = class_imp(cls, sel_set_weakly_referenced, &value.missing_weak_notification);
            }
            // swift_allocObject instances own their reference counts. They
            // may have no ObjectStore entry or just a forwarding CF bridge.
            // Swift's _setWeaklyReferenced opts in to objc_destructInstance,
            // which clears the registered locations before reclaiming memory.
            if (notify && allows && allows != root_allows_weak) {
                const auto record = process.objects().find(object);
                if (!record || record->forward_retain) {
                    const auto retain = class_imp(cls, sel_retain_weak);
                    if (retain && retain != root_retain_weak) external_retain = retain;
                }
            }
        }
        {
            std::lock_guard lock(weak_mutex);
            if (block) { if (!blocks_call("___alchemy_block_weak", object)) object = 0; }
            else if (tracked && object && !process.objects().mark_weakly_referenced(object) && !external_retain) object = 0;
            // Classes are normally immortal. A bundle can nevertheless take
            // their storage away while an external weak slot still names it.
            const bool image_object = !tracked && object && !tagged(object) && process.has_bundles;
            weak_set_target(location, {tracked || image_object ? object : 0, external_retain, block}, object);
        }
        if (tracked && !block && !object && !or_nil) {
            std::ostringstream error;
            error << "Cannot form weak reference to instance (0x" << std::hex << original << ") of class "
                  << diagnostic_name(class_record(cls)) << ". It is possible that this object was over-released, or is in the process of deallocation.";
            fatal_error(error.str());
        }
        // A custom reference-counting class may track weak stores itself.
        // Notify it only after publishing the slot and dropping the weak lock.
        if (notify && object) static_cast<void>(invoke_imp(notify, {object, sel_set_weakly_referenced}));
        return object;
    }
    Address load_weak_retained(Address location) {
        if (!location) return 0;
        Address object{};
        {
            std::lock_guard lock(weak_mutex);
            object = process.calling_engine().read64(location);
            if (!object || immortal(object)) return object;
            // Keep destruction from clearing the slot and freeing this
            // object until its own atomic try-retain completes. The callback
            // may reenter the weak API. Do not retain or release it twice.
            const auto target = weak_targets.find(location);
            const bool registered = target != weak_targets.end() && target->second.object == object;
            if (registered && target->second.external_retain)
                return (invoke_imp(target->second.external_retain, {object, sel_retain_weak}) & 0xff) ? object : 0;
            // Association cleanup can reenter here after the store has retired
            // an instance, but before zeroing its weak slots. Use the registered
            // ownership route so ordinary objects are pinned before any isa lookup.
            if (registered ? target->second.block : is_block(object))
                return blocks_call("__Block_tryRetain", object) ? object : 0;
            // A store reference pins the object until a custom retain has run.
            if (!process.objects().try_retain(object)) return 0;
        }
        Address result{};
        try {
            const auto address = object_class(object);
            const auto [retain_weak, direct] = weak_method(class_record(address), true);
            // The pin is already the requested retain for the default path.
            if (direct) return object;
            if (retain_weak) {
                if (invoke_imp(retain_weak, {object, sel_retain_weak}) & 0xff) result = object;
            } else if (default_rr(class_record(address))) return object;
            else result = invoke_imp(class_imp(address, sel_retain), {object, sel_retain});
        }
        catch (...) { process.objects().release(object); throw; }
        process.objects().release(object);
        return result;
    }
    void destroy_weak(Address location) {
        if (!location) return;
        std::lock_guard lock(weak_mutex);
        // Destruction unregisters the address without changing its storage.
        weak_set_target(location, {});
    }
    void move_weak(Address destination, Address source) {
        if (destination == source) return;
        std::lock_guard lock(weak_mutex);
        auto& memory = process.calling_engine();
        const auto object = memory.read64(source);
        const auto found = weak_targets.find(source);
        const auto target = found != weak_targets.end() ? found->second : WeakTarget{};
        weak_set_target(destination, target.object == object ? target : WeakTarget{}, object);
        weak_set_target(source, {}, 0);
    }
    std::string diagnostic_prefix() {
        Address pid{};
        if (const auto getpid = process.resolve(system_library, "_getpid"))
            pid = process.calling_engine().invoke_callback(getpid->address, std::span<const Address>{});
        return "objc[" + std::to_string(pid) + "]: ";
    }
    void diagnostic(const std::string& message) {
        const auto bytes = diagnostic_prefix() + message + "\n";
        static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size())));
    }
    [[noreturn]] void fatal_error(const std::string& reason, bool report = false) {
        // Darwin's debugging mode reports a fatal runtime error before
        // stopping the guest. Never raise a signal in the host process.
        if (debug_halt) {
            const auto prefix = diagnostic_prefix();
            const auto bytes = prefix + reason + "\n" + prefix + "HALTED\n";
            static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size())));
        } else if (report) diagnostic(reason);
        // A recoverable boundary such as dlopen can catch the exception
        // below and report an ordinary load failure. A fatal ObjC error
        // must still prevent the guest from resuming after that boundary.
        auto& engine = process.calling_engine();
        // A debug halt is an intentional guest exit. At a top-level run
        // the engine can end it without reporting a second host failure.
        if (request_engine_stop(engine, 1) && debug_halt && outer_guest_run(engine))
            EngineAdapter::stop_thread(engine, "Objective-C debug halt");
        throw std::runtime_error(reason);
    }
    // ObjectStore calls this at destruction, before reclaiming the object.
    void clear_weak(Address object) {
        std::unique_lock lock(weak_mutex);
        const auto found = weak_referrers.find(object);
        if (found == weak_referrers.end()) return;
        Address mismatch{}, actual{};
        for (const auto location : found->second.locations()) {
            const auto target = weak_targets.find(location);
            if (target == weak_targets.end() || target->second.object != object) continue;
            try {
                auto& memory = process.main_engine();
                const auto stored = memory.read64(location);
                if (stored == object) memory.write64(location, 0);
                else if (stored && !mismatch) { mismatch = location; actual = stored; }
            } catch (const std::exception&) {}
            target_nodes.erase(weak_targets, target);
        }
        referrer_nodes.erase(weak_referrers, found);
        lock.unlock();
        if (mismatch && debug_weak != DiagnosticMode::off) {
            std::ostringstream error;
            error << "__weak variable at 0x" << std::hex << mismatch << " holds 0x" << actual << " instead of 0x"
                  << object << ". This is probably incorrect use of objc_storeWeak() and objc_loadWeak().";
            if (debug_weak == DiagnosticMode::fatal) fatal_error(error.str(), true);
            diagnostic(error.str());
        }
    }
    bool forbids_associations(const Class& value, const transmute::GuestMemory& memory) const {
        // The guest may publish this restriction after mapping an image.
        // Consult only the address validated by the metadata decoder.
        const auto flags = value.flags_address.load(std::memory_order_acquire);
        return value.forbids_associated_objects || (flags && (memory.read32(flags) & 0x400U));
    }
    // ---- @synchronized ------------------------------------------------------------
    static constexpr Address sync_success = 0, sync_not_owning = static_cast<Address>(-1);
    std::shared_ptr<Monitor> monitor(Address object, bool create) {
        std::lock_guard lock(monitor_mutex);
        const auto found = monitors.find(object);
        if (found != monitors.end()) return found->second;
        if (!create) return nullptr;
        return monitors.emplace(object, std::make_shared<Monitor>()).first->second;
    }
    void nil_sync() {
        if (debug_nil_sync == DiagnosticMode::off) return;
        diagnostic("NIL SYNC DEBUG: @synchronized(nil); set a breakpoint on objc_sync_nil to debug");
        if (debug_nil_sync == DiagnosticMode::fatal) fatal_error("@synchronized(nil) is fatal", true);
    }
    Address sync_enter(Address object) {
        if (!object) { nil_sync(); return sync_success; }
        const auto value = monitor(object, true);
        const auto self = std::this_thread::get_id();
        std::unique_lock lock(value->mutex);
        if (value->depth && value->owner == self) { ++value->depth; return sync_success; }
        while (value->depth) {
            auto& engine = process.calling_engine();
            if (engine_stop_requested(engine)) { lock.unlock(); EngineAdapter::stop_thread(engine, "objc_sync_enter"); }
            value->changed.wait_for(lock, std::chrono::milliseconds(10));
        }
        value->owner = self; value->depth = 1;
        return sync_success;
    }
    // objc_sync_try_enter: the monitor when no other thread holds it (it is recursive); nil succeeds.
    bool sync_try_enter(Address object) {
        if (!object) { nil_sync(); return true; }
        const auto value = monitor(object, true);
        std::lock_guard lock(value->mutex);
        if (value->depth && value->owner != std::this_thread::get_id()) return false;
        if (value->depth) ++value->depth;
        else { value->owner = std::this_thread::get_id(); value->depth = 1; }
        return true;
    }
    Address sync_exit(Address object) {
        if (!object) return sync_success;
        const auto value = monitor(object, false);
        if (!value) return sync_not_owning;
        {
            std::lock_guard lock(value->mutex);
            if (!value->depth || value->owner != std::this_thread::get_id()) return sync_not_owning;
            if (--value->depth) return sync_success;
            value->owner = {};
        }
        value->changed.notify_one();
        return sync_success;
    }
    Address install_dispatcher(Address helper) {
        const auto result = process.allocate_guest(dispatcher_literal + 8);
        auto& memory = process.main_engine();
        for (std::size_t i = 0; i < dispatcher.size(); ++i) memory.write32(result + i * 4, dispatcher[i]);
        memory.write64(result + dispatcher_literal, helper);
        memory.set_memory_access(result, true, false, true);
        return result;
    }
    // ALCHEMY_PERF: objc_msgSend entries count every message (fast path
    // included) in a guest word before branching to the dispatcher:
    //   ldr x16, =counter; ldr x17, [x16]; add x17, x17, #1; str x17, [x16]
    //   ldr x16, =target;  br x16
    // x16/x17 are the intra-procedure-call scratch registers. Not atomic:
    // concurrent senders may lose increments (a statistic).
    Address counting_entry(Address target, Address counter) {
        static constexpr std::array<std::uint32_t, 6> code{
            0x580000d0, 0xf9400211, 0x91000631, 0xf9000211, 0x58000090, 0xd61f0200};
        const auto result = process.allocate_guest(40);
        auto& memory = process.main_engine();
        for (std::size_t i = 0; i < code.size(); ++i) memory.write32(result + i * 4, code[i]);
        memory.write64(result + 24, counter);
        memory.write64(result + 32, target);
        memory.set_memory_access(result, true, false, true);
        return result;
    }
    // ---- Swift interop --------------------------------------------------------------
    // Runs a class's Swift metadata initializer (the trailing initializer of
    // its class_ro_t, as objc4 realizes Swift classes) once, before first
    // use from Objective-C. The initializer computes the layout and calls
    // _objc_realizeClassFromSwift, which publishes it.
    void realize_swift(Class& value) {
        if (!value.swift_pending.load(std::memory_order_acquire)) return;
        {
            std::unique_lock lock(value.initialize_mutex);
            while (value.swift_owner != std::thread::id{}) {
                if (value.swift_owner == std::this_thread::get_id()) return;
                value.initialize_changed.wait(lock);
            }
            if (!value.swift_pending.load(std::memory_order_acquire)) return;
            value.swift_owner = std::this_thread::get_id();
        }
        struct Finish {
            Class& value;
            ~Finish() {
                std::lock_guard lock(value.initialize_mutex);
                value.swift_owner = {};
                value.initialize_changed.notify_all();
            }
        } finish{value};
        static_cast<void>(invoke_imp(value.swift_initializer, {value.address, 0}));
        if (value.swift_pending.load(std::memory_order_acquire)) publish_swift_layout(value.address);
    }
    static std::uint32_t layout_delta(const Class& value, std::uint32_t super_size) {
        if (value.instance_start >= super_size) return 0;
        std::uint64_t alignment = 1;
        for (const auto& ivar : value.ivars) alignment = std::max<std::uint64_t>(alignment, ivar.alignment);
        const auto diff = (super_size - value.instance_start + alignment - 1) & ~(alignment - 1);
        if (value.size + diff > (1U << 26))
            throw std::runtime_error("Objective-C instance of " + value.name + " exceeds limit after ivar sliding");
        return static_cast<std::uint32_t>(diff);
    }
    // Image metadata stays read-only. Track the effective layout separately
    // so a later objc_readClassPair can reconcile a changed superclass again.
    // Caller holds mutex and has already reconciled the superclass.
    void reconcile_layout(Class& value, Image& image) {
        if (!value.super || value.swift_pending) return;
        const auto diff = layout_delta(value, cls(value.super)->size);
        if (!diff) return;
        auto& memory = process.main_engine();
        for (auto& ivar : value.ivars) {
            const auto offset = static_cast<std::uint32_t>(ivar.offset + diff);
            if (ivar.offset_address) {
                image.slots.push_back({ivar.offset_address, memory.read32(ivar.offset_address), 4});
                memory.write32(ivar.offset_address, offset);
            }
            ivar.offset = offset;
            if (const auto it = ivar_descriptors.find({value.address, ivar.name}); it != ivar_descriptors.end())
                ivar_records.at(it->second).offset = offset;
        }
        value.size = static_cast<std::uint32_t>(value.size + diff);
        value.instance_start = static_cast<std::uint32_t>(value.instance_start + diff);
    }
    // Redirect one side of the hierarchy at a time. In particular, replacing
    // an instance superclass must leave class-method lookup alone. Method
    // descriptors, properties and ivars remain owned by their defining class.
    void patch_class_root(Address old_header, Address original, Address new_header, Address replacement) {
        std::lock_guard lock(mutex);
        const auto from = cls(original), to = cls(replacement);
        const auto eligible = [](const Class& value) {
            return value.module && value.registered && !value.native && !value.swift && !value.shared_meta;
        };
        if (!old_header || !new_header || !eligible(*from) || !eligible(*to) ||
            images.at(from->module).header != old_header || images.at(to->module).header != new_header ||
            from->metaclass != to->metaclass || (from->metaclass && from->meta != to->meta))
            throw std::runtime_error("invalid Objective-C class root or image");
        if (original == replacement) return;
        std::size_t depth{};
        for (auto current = replacement; current; current = cls(current)->super) {
            if (current == original || ++depth > classes.size())
                throw std::runtime_error("cyclic Objective-C class root patch");
        }

        auto& memory = process.main_engine();
        const auto writable = [&](Address slot, Address width) {
            const auto region = memory.query_region(slot);
            if (!region || !region->readable || !region->writable || slot < region->base ||
                width > region->size || slot - region->base > region->size - width)
                throw std::runtime_error("Objective-C class root patch needs writable metadata");
        };
        struct Write { Image* image; Image::Patch before; Address after; };
        std::vector<Write> writes;
        std::set<Address> words;
        std::map<Image*, std::size_t> counts;
        const auto stage = [&](Class& owner, Address slot, Address before, Address after, Address width) {
            writable(slot, width);
            if ((slot & 3) || !words.insert(slot).second || (width == 8 && !words.insert(slot + 4).second))
                throw std::runtime_error("overlapping Objective-C class root metadata");
            if ((width == 4 ? memory.read32(slot) : memory.read64(slot)) != before)
                throw std::runtime_error("Objective-C class root patch found inconsistent guest metadata");
            auto* image = &images.at(owner.module);
            writes.push_back({image, {slot, before, width}, after});
            ++counts[image];
        };

        // Plan the entire subtree, parent first, before writing even one
        // guest cell. A larger parent can move grandchildren's ivars too.
        std::map<Address, std::vector<Class*>> children;
        for (const auto& entry : classes) {
            auto& value = *entry.second;
            if (value.metaclass == from->metaclass) children[value.super.load()].push_back(&value);
        }
        struct Move { Class* owner; std::uint32_t delta; };
        std::vector<Move> moves;
        std::vector<std::pair<ObjcIvarInfo*, std::uint32_t>> offsets;
        std::vector<Image::Redirect> redirects;
        std::vector<Address> affected;
        const auto append_children = [&](Address parent, std::uint32_t size) {
            const auto found = children.find(parent);
            if (found == children.end()) return;
            for (auto* child : found->second) {
                if (!eligible(*child)) throw std::runtime_error("unsupported Objective-C class root descendant");
                moves.push_back({child, child->metaclass ? 0U : layout_delta(*child, size)});
            }
        };
        append_children(original, to->size);
        if (moves.empty()) return;
        for (std::size_t i = 0; i < moves.size(); ++i) {
            if (moves.size() > classes.size()) throw std::runtime_error("cyclic Objective-C class root descendants");
            const auto [owner, delta] = moves[i];
            affected.push_back(owner->address);
            if (owner->cache_buckets) writable(owner->address + cache_word, 8);
            if (owner->super == original) {
                stage(*owner, owner->address + 8, original, replacement, 8);
                if (from->module != to->module && owner->module != to->module) {
                    if (owner->module != from->module)
                        throw std::runtime_error("Objective-C class root patch has no stable parent on unload");
                    redirects.push_back({owner, original, replacement});
                }
            }
            if (delta) for (auto& ivar : owner->ivars) {
                const auto offset = ivar.offset + delta;
                if (ivar.offset_address) stage(*owner, ivar.offset_address, ivar.offset, offset, 4);
                offsets.emplace_back(&ivar, offset);
                const auto descriptor = ivar_descriptors.find({owner->address, ivar.name});
                if (descriptor != ivar_descriptors.end()) {
                    if (extra_ivar_owners.contains(descriptor->second))
                        throw std::runtime_error("Objective-C root patch cannot slide a shared ivar");
                    offsets.emplace_back(&ivar_records.at(descriptor->second), offset);
                }
            }
            append_children(owner->address, owner->size + delta);
        }

        std::sort(affected.begin(), affected.end());
        // A temporary cross-image redirect needs its original parent to
        // remain compatible until the replacement image is unloaded.
        for (const auto& entry : images) for (const auto& link : entry.second.redirects) {
            if (class_table.find(link.owner->address) == link.owner && link.owner->super == link.replacement &&
                std::binary_search(affected.begin(), affected.end(), link.previous))
                throw std::runtime_error("Objective-C class root patch would change a pending unload parent");
        }
        // Lock order is runtime, class allocation locks by address, then
        // individual store shards. Creation never calls guest code or takes
        // the runtime lock while holding an allocation lock.
        std::vector<std::unique_lock<std::shared_mutex>> allocations;
        if (!from->metaclass) {
            allocations.reserve(affected.size());
            for (const auto address : affected) allocations.emplace_back(cls(address)->allocation_mutex);
            if (process.objects().has_instances(affected))
                throw std::runtime_error("Objective-C class root patch would change a live instance layout");
        }
        for (const auto& [image, count] : counts) image->slots.reserve(image->slots.size() + count);
        auto& outgoing = images.at(to->module).redirects;
        outgoing.reserve(outgoing.size() + redirects.size());
        retired_buckets.reserve(retired_buckets.size() + cached_classes.size());
        const auto write = [&](const Image::Patch& cell, Address value) {
            if (cell.width == 4) memory.write32(cell.slot, static_cast<std::uint32_t>(value));
            else memory.write64(cell.slot, value);
        };
        std::size_t applied{};
        try {
            for (const auto& change : writes) { write(change.before, change.after); ++applied; }
        } catch (...) {
            bool failed{};
            while (applied) {
                const auto& cell = writes[--applied].before;
                try { write(cell, cell.original); } catch (...) { failed = true; }
            }
            if (failed) throw std::runtime_error("Objective-C class root rollback lost access to guest metadata");
            throw;
        }
        for (const auto& change : writes) change.image->slots.push_back(change.before);
        for (const auto& redirect : redirects) outgoing.push_back(redirect);
        for (const auto& [ivar, offset] : offsets) ivar->offset = offset;
        for (const auto& [owner, delta] : moves) {
            if (delta) {
                owner->instance_start += delta;
                owner->size += delta;
                owner->root_expanded = true;
            }
            if (owner->super == original) owner->super = replacement;
        }
        flush_caches();
    }
    // Slides a class's ivars past a larger superclass, as objc4's reconcileInstanceVariables does when it
    // realizes a class. The Swift runtime lays out a class with an Objective-C superclass from the class's
    // static InstanceStart and leaves this slide to the runtime; its ivar entries point at the field offset
    // globals or at the metadata's field offset vector, which therefore receive the slid offsets.
    void slide_ivars(Address address) {
        auto& memory = process.main_engine();
        const std::uint64_t super = memory.read64(address + 8), ro = memory.read64(address + 32) & ~std::uint64_t{7};
        if (!super || !ro || (memory.read32(ro) & 1U)) return;   // root classes and metaclasses (RO_META)
        std::uint32_t super_size{};
        {
            std::lock_guard lock(mutex);
            if (!classes.contains(super)) return;
            super_size = cls(super)->size;
        }
        const auto start = memory.read32(ro + 4), size = memory.read32(ro + 8);
        if (start >= super_size) return;
        struct Field { Address cell; std::uint32_t width, offset; };
        std::vector<Field> offsets;
        std::uint64_t alignment = 1;
        if (const auto ivars = memory.read64(ro + 48)) {
            const auto stride = memory.read32(ivars), count = memory.read32(ivars + 4);
            if (stride != 32 || count > 65536) throw std::runtime_error("Objective-C class has an invalid ivar list");
            for (std::uint32_t index = 0; index < count; ++index) {
                const auto entry = ivars + 8 + 32ULL * index;
                const auto offset = memory.read64(entry);
                if (!offset) continue;   // no offset to slide (anonymous bit fields)
                const auto exponent = memory.read32(entry + 24);
                if (exponent != UINT32_MAX && exponent > 20) throw std::runtime_error("Objective-C ivar has an invalid alignment");
                alignment = std::max<std::uint64_t>(alignment, exponent == UINT32_MAX ? 8 : 1ULL << exponent);
                offsets.push_back({offset, memory.read32(entry + 28), memory.read32(offset)});
            }
        }
        const auto diff = (super_size - start + alignment - 1) & ~(alignment - 1);
        if (size + diff > (1U << 26)) throw std::runtime_error("Objective-C instance exceeds limit after ivar sliding");
        // A runtime-created class can have a relative class extent and
        // already absolute field offsets. Only slide fields in the original
        // extent, and reject offsets outside both layouts before writing.
        for (auto& field : offsets) {
            const auto end = static_cast<std::uint64_t>(field.offset) + field.width;
            if (!field.width || (field.offset >= start && end <= size))
                field.offset = static_cast<std::uint32_t>(field.offset + diff);
            else if (field.offset < start + diff || end > size + diff)
                throw std::runtime_error("Objective-C ivar outside class instance extent");
        }
        const auto slid = writable_ro(address, ro);
        for (const auto& field : offsets) memory.write32(field.cell, field.offset);
        memory.write32(slid + 4, static_cast<std::uint32_t>(start + diff));
        memory.write32(slid + 8, static_cast<std::uint32_t>(size + diff));
    }
    // The class_ro_t slide_ivars may write. The Swift runtime's classes keep theirs in writable memory (it updates
    // InstanceStart and InstanceSize itself), as do objc_readClassPair's; a statically emitted one may sit in a
    // read-only __objc_const, so the class then gets a writable copy, as objc4's make_ro_writeable gives it. The
    // ivar offsets it points at are __DATA globals or Swift metadata, both writable.
    Address writable_ro(Address address, Address ro) {
        auto& memory = process.main_engine();
        try {
            memory.write32(ro + 4, memory.read32(ro + 4));
            return ro;
        } catch (const std::runtime_error&) {}
        // RO_HAS_SWIFT_INITIALIZER (0x40): the trailing _swiftMetadataInitializer_NEVER_USE[0].
        const std::size_t size = (memory.read32(ro) & 0x40U) ? 80 : 72;
        std::vector<std::uint8_t> bytes(size);
        memory.read_bytes(ro, bytes);
        const auto copy = process.allocate_guest(size);
        memory.write_bytes(copy, bytes);
        memory.write64(address + 32, copy | (memory.read64(address + 32) & 7));
        return copy;
    }
    // Rebuilds a class's layout from its (Swift-updated) class_ro_t.
    void publish_swift_layout(Address address, unsigned depth = 0) {
        std::lock_guard lock(mutex);
        if (depth > 256) throw std::runtime_error("invalid Swift superclass chain");
        const auto value = cls(address);
        if (value->super && cls(value->super)->swift_pending)
            publish_swift_layout(value->super, depth + 1);
        slide_ivars(address);
        const auto info = parse_objc_runtime_class(process, process.main_engine(), address, false, ObjcLayoutPhase::completed);
        value->instance_start = info.instance_start;
        value->ivars = info.ivars;
        value->flags_address = info.flags_address;
        value->size = std::max<std::uint32_t>(info.instance_size, 8);
        if (value->super && value->size < cls(value->super)->size)
            throw std::runtime_error("Swift class " + value->name + " is smaller than its superclass");
        if (value->swift && value->swift_pending) {
            // Reflect realization in class data without marking a static
            // template shared by other Swift metadata instances as realized.
            auto& memory = process.main_engine();
            const auto data = memory.read64(address + 32);
            std::array<std::uint8_t, 80> layout{};
            memory.read_bytes(info.flags_address, layout);
            const auto copy = arena_allocate(layout.size());
            memory.write_bytes(copy, layout);
            memory.write32(copy, memory.read32(copy) | 0x80000000U);
            if (value->module) patch(images.at(value->module), address + 32, copy | (data & 7));
            else memory.write64(address + 32, copy | (data & 7));
            value->flags_address = copy;
        }
        if (value->swift_pending.exchange(false)) publish_realized(*value);
        flush_caches();
    }
    // Keep the first class by name, even when both definitions are usable
    // through their distinct addresses. During a load the new images may
    // not yet be in the process's published image list.
    void duplicate_class(const std::string& name, Address first, Address second,
                         std::span<const ImageRuntimeInfo> loading = {}) {
        if (debug_duplicates == DiagnosticMode::off) return;
        const auto loaded = process.images();
        const auto owner = [&](Address address) -> std::string {
            for (const auto& image : loading)
                if (address >= image.begin && address < image.end && !image.name.empty()) return image.name;
            for (const auto& image : loaded)
                if (address >= image.begin && address < image.end && !image.name.empty()) return image.name;
            return "<runtime>";
        };
        std::ostringstream message;
        message << "Class " << name << " is implemented in both " << owner(first) << " (0x" << std::hex << first
                << ") and " << owner(second) << " (0x" << second << "). This may cause spurious casting failures "
                << "and mysterious crashes. One of the duplicates must be removed or renamed.";
        if (debug_duplicates == DiagnosticMode::fatal) fatal_error(message.str(), true);
        diagnostic(message.str());
    }
    // Registers a class pair built outside any image (objc_readClassPair, or
    // _objc_realizeClassFromSwift for a class no image lists).
    Address register_runtime_pair(Address address, bool explicit_read = false) {
        auto& memory = process.main_engine();
        bool known{};
        {
            std::lock_guard lock(mutex);
            // A class disabled by a missing weak dependency must stay
            // disabled even when the guest retained its raw class address.
            if (ignored_classes.contains(address)) return 0;
            known = classes.contains(address);
            if (known && explicit_read && cls(address)->module && !cls(address)->swift) {
                // Image ivar cells may have been slid at load time while
                // class_ro_t still describes the original compiler layout.
                const auto target = cls(address);
                if (target->metaclass) return 0;
                duplicate_class(target->name, address, address);
                std::vector<std::shared_ptr<Class>> hierarchy;
                for (auto current = target; current->module && !current->swift && current->super; current = cls(current->super)) {
                    if (hierarchy.size() >= classes.size()) throw std::runtime_error("cyclic Objective-C inheritance");
                    hierarchy.push_back(current);
                }
                for (auto it = hierarchy.rbegin(); it != hierarchy.rend(); ++it)
                    reconcile_layout(**it, images.at((*it)->module));
                return address;
            }
        }
        if (!known) slide_ivars(address);
        auto info = parse_objc_runtime_class(process, memory, address, false);
        // Both objc_readClassPair and a new pair supplied by Swift must
        // respect RO_ROOT, just like a pair from the image class list.
        if (!info.superclass && !info.root) return 0;
        auto meta_info = parse_objc_runtime_class(process, memory, info.metaclass, true);
        if (info.name.empty() || meta_info.name.empty()) {
            // objc_hook_lazyClassNamer: the Swift runtime names generic classes.
            const auto namer = lazy_namer_hook.load(std::memory_order_acquire);
            if (!namer) return 0;
            const std::array<Address, 1> args{address};
            const auto name = process.calling_engine().invoke_callback(namer, args);
            if (!name) return 0;
            info.name = meta_info.name = text(memory, name);
        }
        std::lock_guard lock(mutex);
        // Decoding and the lazy class namer run outside the runtime lock.
        if (ignored_classes.contains(address) || ignored_classes.contains(info.superclass)) return 0;
        if (classes.contains(address)) {
            // Realized earlier (first use): adopt the completed superclass links.
            const auto value = cls(address), meta = cls(value->meta);
            value->flags_address = info.flags_address;
            meta->flags_address = meta_info.flags_address;
            if (info.superclass && is_class(info.superclass)) value->super = info.superclass;
            if (meta_info.superclass && is_class(meta_info.superclass)) meta->super = meta_info.superclass;
            if (!info.swift_initializer) {
                value->instance_start = info.instance_start;
                value->ivars = info.ivars;
                value->size = std::max<std::uint32_t>(info.instance_size, 8);
            }
            flush_caches();
            return address;
        }
        if (info.name != meta_info.name) return 0;
        if (info.superclass && (!is_class(info.superclass) || cls(info.superclass)->metaclass ||
                                !cls(info.superclass)->registered)) return 0;
        const auto duplicate = names.find(info.name);
        const bool shared_meta = classes.contains(info.metaclass);
        if (shared_meta && (duplicate == names.end() || cls(duplicate->second)->meta != info.metaclass)) return 0;
        if (duplicate != names.end()) {
            if (!explicit_read) return 0;
            duplicate_class(info.name, duplicate->second, address);
        }
        const auto make = [&](const ObjcClassInfo& source) {
            auto value = std::make_shared<Class>();
            value->address = source.address; value->meta = source.metaclass; value->super = source.superclass;
            value->name = source.name; value->name_address = string(source.name);
            value->size = source.is_metaclass ? 40 : std::max<std::uint32_t>(source.instance_size, 8);
            value->instance_start = source.instance_start;
            value->metaclass = source.is_metaclass; value->ivars = source.ivars; value->properties = source.properties;
            value->swift = source.swift; value->swift_initializer = source.swift_initializer;
            value->swift_pending = source.swift_initializer != 0;
            value->forbids_associated_objects = source.forbids_associated_objects;
            value->flags_address = source.flags_address;
            for (const auto& method : source.methods) {
                auto entry = make_method(method, &source);
                value->methods[entry.selector] = entry; method_owners[entry.descriptor] = value->address;
            }
            return value;
        };
        auto value = make(info);
        value->shared_meta = shared_meta;
        value->disposable = explicit_read;
        const auto meta = shared_meta ? nullptr : make(meta_info);
        publish_class(value);
        if (meta) publish_class(meta);
        index_name(*value);
        return address;
    }
    // Registers the class pair at `address` when it lies in a loaded image's
    // data and decodes as a class whose superclass is (or can be) registered.
    bool register_image_class(Address address, unsigned depth = 0) {
        if (!address || (address & 7) || depth > 64) return false;
        if (is_class(address)) return true;
        bool inside = false;
        for (const auto& image : process.images()) if (address >= image.begin && address < image.end) { inside = true; break; }
        if (!inside) return false;
        try {
            const auto info = parse_objc_runtime_class(process, process.main_engine(), address, false);
            if (info.superclass && !register_image_class(info.superclass, depth + 1)) return false;
            if (register_runtime_pair(address)) return true;
            last_registration_failure += "[0x" + std::to_string(address) + "] class " + info.name + " is a duplicate or has an unusable superclass; ";
            return false;
        } catch (const std::exception& error) { last_registration_failure += "[" + std::to_string(address) + "] " + error.what() + "; "; return false; }
    }
    static inline thread_local std::string last_registration_failure;
    // A Swift class listed in an image can precede installation of the
    // runtime's lazyClassNamer. Resolve only on demand, outside the lock,
    // and publish a single name shared by the class and its metaclass.
    Address class_name_address(Address address) {
        std::shared_ptr<Class> target;
        {
            std::lock_guard lock(mutex);
            const auto known = classes.find(address);
            if (known == classes.end()) {
                for (const auto& entry : future_classes)
                    if (entry.second.address == address) return entry.second.name_address;
                unknown_class(address);
            }
            target = known->second;
            if (target->name_address) return target->name_address;
            if (target->metaclass) {
                const auto owner = std::find_if(classes.begin(), classes.end(), [address](const auto& entry) {
                    return !entry.second->metaclass && entry.second->meta == address;
                });
                if (owner == classes.end()) return 0;
                target = owner->second;
            }
        }
        const auto hook = lazy_namer_hook.load(std::memory_order_acquire);
        if (!hook || !target->swift) return 0;
        struct Naming { const Class* target; Naming* previous; };
        static thread_local Naming* active{};
        for (auto* at = active; at; at = at->previous) if (at->target == target.get()) return 0;
        Naming current{target.get(), active};
        struct Restore { Naming* previous; ~Restore() { active = previous; } } restore{active};
        active = &current;
        auto& engine = process.calling_engine();
        const auto result = engine.invoke_callback(hook, target->address);
        if (!result) return 0;
        const auto name = text(engine, result);
        if (name.empty()) return 0;
        std::lock_guard lock(mutex);
        const auto live = classes.find(target->address);
        if (live == classes.end() || live->second != target) return 0;
        if (!target->name_address) {
            const auto meta = cls(target->meta);
            const auto storage = string(name);
            target->name = meta->name = name;
            target->name_address = meta->name_address = storage;
            index_name(*target);
            publish_debugger_name(*target);
        }
        return target->name_address;
    }
    // objc_getClass/objc_lookUpClass fallback through the Swift runtime's
    // getClass hook (mangled Swift class names). Runs without the runtime lock.
    Address class_from_hook(Address name, std::string_view spelling) {
        const auto hook = get_class_hook.load(std::memory_order_acquire);
        if (!hook || !name) return 0;
        // Hooks can look up dependencies. Suppress only cycles on this
        // thread, comparing names even when the guest made another copy.
        struct Lookup {
            Impl* runtime;
            std::string_view name;
            Lookup* previous;
        };
        static thread_local Lookup* active{};
        for (auto* it = active; it; it = it->previous)
            if (it->runtime == this && it->name == spelling) return 0;
        Lookup current{this, spelling, active};
        struct Restore { Lookup* previous; ~Restore() { active = previous; } } restore{active};
        active = &current;
        const auto out = arena_allocate(8);
        auto& engine = process.calling_engine();
        engine.write64(out, 0);
        const std::array<Address, 2> args{name, out};
        const auto found = engine.invoke_callback(hook, args) & 0xff;
        const auto result = found ? engine.read64(out) : 0;
        return result && is_class(result) ? result : 0;
    }
    // Both ordinary image categories and categories on Swift stubs belong
    // to the contributing image, including their rollback records.
    void attach_category(Image& image, const ObjcCategoryInfo& category, Address target,
                         const std::vector<Address>& adopted_protocols) {
        const auto value = cls(target);
        if (value->metaclass) throw std::runtime_error("Objective-C category target is a metaclass");
        const auto append = [&](const std::shared_ptr<Class>& owner, const auto& methods, const auto& properties) {
            for (const auto& info : methods) {
                auto entry = make_method(info);
                const auto previous = method(owner->address, entry.selector, true);
                image.replaced.push_back({owner->address, entry.selector, previous, entry.descriptor});
                if (previous) owner->shadowed_methods.push_back(previous->descriptor);
                owner->methods[entry.selector] = entry;
                method_owners[entry.descriptor] = owner->address;
            }
            owner->properties.insert(owner->properties.begin(), properties.begin(), properties.end());
            for (const auto& info : properties) {
                ++property_records[info.address];
                image.attached_properties.emplace_back(owner->address, info.address);
            }
        };
        append(value, category.instance_methods, category.properties);
        append(cls(value->meta), category.class_methods, category.class_properties);
        for (const auto proto : adopted_protocols) {
            if (std::find(value->protocols.begin(), value->protocols.end(), proto) != value->protocols.end()) continue;
            value->protocols.push_back(proto);
            image.adopted.emplace_back(target, proto);
        }
    }
    Image::Stub* swift_stub(Address address) {
        for (auto& [id, image] : images) {
            static_cast<void>(id);
            if (const auto found = image.stubs.find(address); found != image.stubs.end()) return &found->second;
        }
        return nullptr;
    }
    void publish_stub(Address stub, Address target) {
        std::lock_guard lock(mutex);
        auto* record = swift_stub(stub);
        if (!record) return;
        if (record->target && record->target != target)
            throw std::runtime_error("Swift stub returned conflicting classes");
        if (record->target) return;
        for (auto& [id, image] : images) {
            static_cast<void>(id);
            for (const auto& item : image.deferred_categories)
                if (item.category.target_class == stub) attach_category(image, item.category, target, item.protocols);
            for (auto& [address, entry] : image.stubs) if (address == stub) entry.target = target;
        }
        flush_caches();
    }
    // Different images may have tagged references to the same stub. Run
    // the initializer once per referencing cell, even after another image
    // has published the target. Enumeration has no cell and realizes once.
    Address load_classref(Address slot, Address stub = 0) {
        auto& memory = process.calling_engine();
        std::unique_lock lock(mutex);
        for (;;) {
            if (slot) {
                const auto reference = memory.read64(slot);
                if (!(reference & 1)) return reference;
                stub = reference - 1;
            }
            const auto* record = swift_stub(stub);
            if (!record) throw std::runtime_error("unlisted Swift class stub");
            if (!slot && record->target) return record->target;
            const auto [it, acquired] = resolving_classrefs.emplace(stub, std::this_thread::get_id());
            if (acquired) break;
            if (it->second == std::this_thread::get_id()) {
                if (record->target) return record->target;
                throw std::runtime_error("recursive Swift class stub");
            }
            image_changed.wait(lock);
        }
        struct Finish {
            Impl& runtime;
            Address stub;
            ~Finish() {
                std::lock_guard guard(runtime.mutex);
                runtime.resolving_classrefs.erase(stub);
                runtime.image_changed.notify_all();
            }
        } finish{*this, stub};
        const auto initializer = swift_stub(stub)->initializer;
        lock.unlock();
        const auto target = invoke_imp(initializer, {stub, 0});
        lock.lock();
        if (!target || !is_class(target) || cls(target)->metaclass)
            throw std::runtime_error("Swift initializer returned an invalid class");
        publish_stub(stub, target);
        if (slot) memory.write64(slot, target);
        if (print_custom) {
            lock.unlock();
            report_custom_methods();
        }
        return target;
    }
    void realize_stubs() {
        std::set<Address> pending;
        {
            std::lock_guard lock(mutex);
            for (const auto& [id, image] : images) {
                static_cast<void>(id);
                for (const auto& [stub, entry] : image.stubs) if (!entry.target) pending.insert(stub);
            }
        }
        for (const auto stub : pending) static_cast<void>(load_classref(0, stub));
    }
    enum class MethodChange : Address { set = 1, exchange = 2, replace = 3, replace_bulk = 4 };
    // Call after committing changes and dropping the method lock. Each notification
    // observes the current hook, even if an earlier callback installed another one.
    void notify_method_change(MethodChange source, Address owner, Address descriptor, Address sel_data,
                              Address imp_data, std::uint32_t count = 1) {
        auto& engine = process.calling_engine();
        Address hook;
        {
            std::lock_guard lock(mutex);
            engine.write64(method_change_counter, engine.read64(method_change_counter) + count);
            hook = method_change_hook;
        }
        if (!hook) return;
        // Bulk calls lend their arrays. Other callers need independent storage
        // for the single pair, including when a hook performs another swizzle.
        const auto temporary = source == MethodChange::replace_bulk ? Address{} : process.allocate_guest(16);
        try {
            if (temporary) {
                engine.write64(temporary, sel_data);
                engine.write64(temporary + 8, imp_data);
            }
            const std::array<Address, 6> args{owner, descriptor, count, temporary ? temporary : sel_data,
                                              temporary ? temporary + 8 : imp_data, static_cast<Address>(source)};
            static_cast<void>(engine.invoke_callback(hook, args));
        } catch (...) { process.release_guest(temporary); throw; }
        process.release_guest(temporary);
    }
    void install_swift_support() {
        const auto function = [this](std::string name, transmute::GuestCallHandler handler) {
            return process.install_function(std::move(name), std::move(handler), objc_library);
        };
        function("__objc_realizeClassFromSwift", [this](auto& s, auto& m) {
            const auto address = s.x[0];
            if (!address) { s.x[0] = 0; return; }
            bool known{};
            { std::lock_guard lock(mutex); known = classes.contains(address); }
            if (!known) {
                const auto super = m.read64(address + 8);
                if ((super && !register_image_class(super)) || !register_runtime_pair(address)) {
                    s.x[0] = 0;
                    return;
                }
            }
            publish_swift_layout(address);
            if (s.x[1] && s.x[1] != address) {
                publish_stub(s.x[1], address);
                report_custom_methods();
            }
            s.x[0] = address;
        });
        function("_objc_readClassPair", [this](auto& s, auto&) { s.x[0] = s.x[0] ? register_runtime_pair(s.x[0], true) : 0; });
        // Each hook chain ends in a hook that finds nothing (it answers NO or NULL), as Apple's runtime's does:
        // a newly installed hook receives it as the previous hook and may call it unconditionally (the Swift
        // runtime's getClass hook does, for names it can't resolve).
        const auto no_hook = function("__alchemy_objc_hook_none", [](auto& s, auto&) { s.x[0] = 0; });
        const auto hook_setter = [this, function, no_hook](std::string name, std::atomic<Address> Impl::* slot) {
            function(std::move(name), [this, slot, no_hook](auto& s, auto& m) {
                const auto previous = (this->*slot).exchange(s.x[0]);
                if (s.x[1]) m.write64(s.x[1], previous ? previous : no_hook);
            });
        };
        hook_setter("_objc_setHook_getClass", &Impl::get_class_hook);
        hook_setter("_objc_setHook_getImageName", &Impl::image_name_hook);
        hook_setter("_objc_setHook_lazyClassNamer", &Impl::lazy_namer_hook);
        function("__objc_setClassCopyFixupHandler", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::lock_guard lock(mutex);
            Address owner{};
            for (const auto& image : process.images())
                if (image.begin <= s.x[0] && s.x[0] < image.end && images.contains(image.module_id)) {
                    owner = image.module_id; break;
                }
            copy_fixups.push_back({s.x[0], owner});
        });
        function("__objc_rootAutorelease", [this](auto& s, auto&) { s.x[0] = queue_autorelease(s.x[0]); });
        // The root class's own implementations (objc-internal.h), for classes that override
        // retain/release/alloc and still want NSObject's behaviour underneath.
        for (const auto* name : {"__objc_rootAlloc", "__objc_rootAllocWithZone"})
            function(name, [this](auto& s, auto&) { s.x[0] = s.x[0] ? allocate(s.x[0]) : 0; });
        function("__objc_rootInit", [](auto&, auto&) {});
        function("__objc_rootRetain", [this](auto& s, auto&) { s.x[0] = root_retain(s.x[0]); });
        function("__objc_rootRelease", [this](auto& s, auto&) { root_release(s.x[0]); });
        function("__objc_rootRetainCount", [this](auto& s, auto&) { s.x[0] = root_retain_count(s.x[0]); });
        function("__objc_rootDealloc", [this](auto& s, auto&) {
            if (!s.x[0] || immortal(s.x[0])) return;
            destruct(s.x[0]); process.objects().dispose(s.x[0]); });
        function("__objc_rootTryRetain", [this](auto& s, auto&) {
            s.x[0] = s.x[0] && (immortal(s.x[0]) || process.objects().try_retain(s.x[0])) ? 1 : 0; });
        function("__objc_rootIsDeallocating", [this](auto& s, auto&) {
            const auto view = s.x[0] && !immortal(s.x[0]) ? process.objects().peek(s.x[0]) : std::nullopt;
            s.x[0] = view && view->destroying ? 1 : 0; });
        function("__objc_rootHash", [](auto&, auto&) {});   // the object's address
        function("__objc_rootZone", [this](auto& s, auto&) {
            const auto zone = process.resolve("/usr/lib/libSystem.B.dylib", "_malloc_default_zone");
            s.x[0] = zone ? process.calling_engine().invoke_callback(zone->address, std::span<const Address>{}) : 0; });
        // id objc_retain_autorelease(id): retained, then autoreleased.
        function("_objc_retain_autorelease", [this](auto& s, auto&) { s.x[0] = autorelease(retain(s.x[0])); });
        // id objc_retain_autoreleaseReturnValue(id): retained, then returned autoreleased.
        function("_objc_retain_autoreleaseReturnValue", [this](auto& s, auto& m) { s.x[0] = return_autoreleased(retain(s.x[0]), s.x[30], m); });
        function("_objc_isUniquelyReferenced", [this](auto& s, auto&) {
            const auto object = s.x[0];
            if (!object || immortal(object)) { s.x[0] = 0; return; }
            // Classes with custom retain/release may keep their count
            // outside the object store, including in their own ivars.
            auto* owner = ownership_class(object);
            if (owner && !default_rr(*owner)) {
                const auto imp = class_imp(owner->address, sel_retain_count);
                s.x[0] = imp && invoke_imp(imp, {object, sel_retain_count}) == 1;
                return;
            }
            const auto record = process.objects().find(object);
            s.x[0] = record && !record->immortal && record->references.load() == 1;
        });
        function("_object_isClass", [this](auto& s, auto&) { s.x[0] = s.x[0] && is_class(s.x[0]); });
        function("_object_setClass", [this](auto& s, auto& m) {
            s.x[0] = set_object_class(m, s.x[0], s.x[1]);
        });
        const auto set_superclass = [this](Address address, Address superclass, transmute::GuestMemory& m) {
            std::unique_lock lock(mutex);
            const auto value = cls(address);
            const auto previous = value->super.load();
            if (superclass && cls(superclass)->metaclass) throw std::runtime_error("class_setSuperclass to a metaclass");
            value->super = superclass;
            m.write64(address + 8, superclass);
            const auto meta = cls(value->meta);
            meta->super = superclass ? cls(superclass)->meta : value->address;
            m.write64(meta->address + 8, meta->super);
            flush_caches();
            lock.unlock();
            report_custom_methods();
            return previous;
        };
        function("_class_setSuperclass", [set_superclass](auto& s, auto& m) { s.x[0] = set_superclass(s.x[0], s.x[1], m); });
        function("_objc_setSuperclass", [set_superclass](auto& s, auto& m) { static_cast<void>(set_superclass(s.x[0], s.x[1], m)); });
        function("__objc_patch_root_of_class", [this](auto& s, auto&) {
            patch_class_root(s.x[0], s.x[1], s.x[2], s.x[3]);
            report_custom_methods();
        });
        function("__objc_setHook_methodSetImplementation", [this](auto& s, auto& m) {
            std::lock_guard lock(mutex);
            // This chain starts with NULL. The installer must see its predecessor
            // before a concurrent swizzle can enter the new hook.
            if (s.x[1]) m.write64(s.x[1], method_change_hook);
            method_change_hook = s.x[0];
        });
        function("_method_exchangeImplementations", [this](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) return;   // objc4: nothing happens
            const auto left = s.x[0], right = s.x[1];
            std::unique_lock lock(mutex);
            const auto first = method_owners.find(left), second = method_owners.find(right);
            if (first == method_owners.end() || second == method_owners.end()) throw std::runtime_error("invalid Objective-C Method exchange");
            const auto left_sel = m.read64(left), right_sel = m.read64(right);
            const auto a = m.read64(left + 16), b = m.read64(right + 16);
            m.write64(left + 16, b); m.write64(right + 16, a);
            const std::array<std::tuple<Address, Address, Address>, 2> updates{{{left, first->second, b}, {right, second->second, a}}};
            for (const auto& [descriptor, owner, imp] : updates)
                update_implementation(owner, m.read64(descriptor), descriptor, imp, false);
            flush_caches({{left_sel, left}, {right_sel, right}});
            lock.unlock();
            report_custom_methods();
            notify_method_change(MethodChange::exchange, 0, left, left_sel, b);
            notify_method_change(MethodChange::exchange, 0, right, right_sel, a);
        });
        // A caller-owned snapshot of the occupied (selector, IMP) pairs.
        // Release the cache lock before invoking the guest allocator.
        function("_class_copyImpCache", [this](auto& s, auto& m) {
            std::vector<Address> entries;
            if (s.x[0]) {
                std::lock_guard lock(mutex);
                const auto owner = cls(s.x[0]);
                if (owner->cache_buckets && !owner->cache_disabled) {
                    entries.reserve(2 * owner->cache_occupied);
                    for (std::uint32_t i = 0; i <= owner->cache_mask; ++i) {
                        const auto slot = owner->cache_buckets + 16ULL * i;
                        if (const auto sel = m.read64(slot)) {
                            entries.push_back(sel);
                            entries.push_back(m.read64(slot + 8));
                        }
                    }
                }
            }
            if (s.x[1]) m.write32(s.x[1], static_cast<std::uint32_t>(entries.size() / 2));
            s.x[0] = copy_words(entries, 0, m);
        });
        // The class's own methods (not its superclasses'), as Method descriptors.
        function("_class_copyMethodList", [this](auto& s, auto& m) {
            std::vector<Address> values;
            if (s.x[0]) {
                std::lock_guard lock(mutex);
                const auto owner = cls(s.x[0]);
                values.reserve(owner->methods.size() + owner->shadowed_methods.size());
                for (const auto& [sel, entry] : owner->methods) values.push_back(entry.descriptor);
                values.insert(values.end(), owner->shadowed_methods.rbegin(), owner->shadowed_methods.rend());
            }
            s.x[0] = copy_words(values, s.x[1], m);
        });
        // _objc_msgForward: an IMP that forwards the message it is called with (forward()).
        process.install_export(objc_library, "__objc_msgForward", {message_forward, ExportKind::function});
        // void objc_setForwardHandler(void* fwd, void* fwd_stret): fwd_stret has no use on arm64.
        function("_objc_setForwardHandler", [this](auto& s, auto&) { std::lock_guard lock(mutex); forward_handler = s.x[0]; });
        function("_class_copyIvarList", [this](auto& s, auto& m) {
            std::vector<Address> values;
            { std::lock_guard lock(mutex); if (s.x[0]) for (const auto& ivar : cls(s.x[0])->ivars) values.push_back(ivar_descriptor(s.x[0], ivar)); }
            s.x[0] = copy_words(values, s.x[1], m);
        });
        function("_objc_constructInstance", [this](auto& s, auto& m) {
            s.x[0] = construct_in_place(s.x[0], s.x[1], m);
        });
    }
    void install_blocks(Address root) {
        const auto block_root = native_class("NSBlock", root, 8);
        const auto heap_only = [this](auto&& action) {
            return [this, action](auto& s, auto&) { if (heap_block(s.x[0])) action(s); };
        };
        add_native(block_root, "copy", [this](auto& s, auto&) { s.x[0] = blocks_call("__Block_copy", s.x[0]); }, false);
        add_native(block_root, "copyWithZone:", [this](auto& s, auto&) { s.x[0] = blocks_call("__Block_copy", s.x[0]); }, false, "@@:^v");
        // Heap blocks count references in their flag word; stack and global blocks are not reference counted.
        add_native(block_root, "retain", [this](auto& s, auto& m) {
            const auto flags = m.read32(s.x[0] + 8);
            if ((flags & block_needs_free) || ((flags & (1U << 28)) && process.has_bundles))
                s.x[0] = blocks_call("__Block_copy", s.x[0]);
        }, false);
        add_native(block_root, "release", heap_only([this](auto& s) { static_cast<void>(blocks_call("__Block_release", s.x[0])); }), false, "v@:");
        add_native(block_root, "autorelease", heap_only([this](auto& s) { s.x[0] = queue_autorelease(s.x[0]); }), false);
        add_native(block_root, "retainCount", [this](auto& s, auto& m) {
            s.x[0] = heap_block(s.x[0]) ? (m.read32(s.x[0] + 8) & block_refcount_mask) >> 1 : 1; }, false, "Q@:");
        add_native(block_root, "invoke", [this](auto& s, auto& m) {
            const std::array<Address, 1> args{s.x[0]};
            s.x[0] = EngineAdapter(process.calling_engine()).call(m.read64(s.x[0] + 16), args); }, false, "v@:");
        // The Blocks runtime's isa symbols become the classes themselves.
        for (const auto& [name, symbol, block] : std::array<std::tuple<const char*, const char*, bool>, 6>{{
                 {"__NSStackBlock__", "__NSConcreteStackBlock", true}, {"__NSMallocBlock__", "__NSConcreteMallocBlock", true},
                 {"__NSGlobalBlock__", "__NSConcreteGlobalBlock", true}, {"__NSAutoBlock__", "__NSConcreteAutoBlock", true},
                 {"__NSFinalizingBlock__", "__NSConcreteFinalizingBlock", true},
                 {"__NSBlockVariable__", "__NSConcreteWeakBlockVariable", false}}}) {
            Address storage{};
            if (const auto existing = process.resolve(system_library, symbol)) storage = existing->address;
            else {
                storage = arena_allocate(256, 16);
                process.install_export(system_library, symbol, {storage, ExportKind::data});
            }
            const auto address = native_class(name, block ? block_root : root, 8, true, storage);
            class_record(address).block = block;
        }
    }
    // Runtime API state: class_setVersion's versions, layouts set before registration, and the
    // guest copies of image names class_getImageName returns (runtime lock).
    std::map<Address, std::int32_t> class_versions;
    std::map<std::pair<Address, bool>, Address> ivar_layouts;
    std::map<Address, Address> image_names;
    Address image_name(Address module) {
        {
            std::lock_guard lock(mutex);
            if (const auto found = image_names.find(module); found != image_names.end()) return found->second;
        }
        for (const auto& image : process.images())
            if (image.module_id == module) {
                const auto address = string(image.name);
                std::lock_guard lock(mutex);
                note_fork_mutation();
                return image_names.emplace(module, address).first->second;
            }
        return 0;
    }
    void notify_image(ImageCallback callback, const ImageRuntimeInfo& info) {
        std::array<Address, 2> args{info.header, 0};
        if (callback.with_sections) {
            std::lock_guard lock(mutex);
            const auto found = images.find(info.module_id);
            if (found == images.end()) return;
            auto& locations = found->second.section_locations;
            if (!locations) {
                // Alchemy's opaque snapshot, not a reconstruction of dyld's
                // private layout. Keep a stable guest address per image, with
                // the actual slid ranges in load-command order.
                const auto snapshot = arena_allocate(16 + info.sections.size() * 16);
                auto& memory = process.calling_engine();
                memory.write64(snapshot, info.header);
                memory.write64(snapshot + 8, info.sections.size());
                Address cursor = snapshot + 16;
                for (const auto& section : info.sections) {
                    memory.write64(cursor, section.address);
                    memory.write64(cursor + 8, section.size);
                    cursor += 16;
                }
                locations = snapshot;
            }
            args[1] = locations;
        }
        static_cast<void>(process.calling_engine().invoke_callback(
            callback.function, std::span<const Address>(args.data(), callback.with_sections ? 2 : 1)));
    }
    void add_image_callback(ImageCallback callback) {
        if (!callback.function) return;
        std::set<Address> modules;
        std::vector<std::shared_ptr<SuppliedImage>> supplied;
        {
            std::lock_guard lock(mutex);
            load_image_functions.push_back(callback);
            // initialize_image snapshots the preceding callbacks before it
            // marks an image initializing, so replay that image exactly once.
            for (const auto& [module, image] : images) {
                if (!image.initialized && !image.initializing) continue;
                if (image.supplied) supplied.push_back(image.supplied);
                else modules.insert(module);
            }
        }
        for (const auto& info : process.images())
            if (modules.contains(info.module_id) && info.header) notify_image(callback, info);
        // Supplied module IDs count down from UINT64_MAX.
        for (auto it = supplied.rbegin(); it != supplied.rend(); ++it) notify_image(callback, (*it)->info);
    }
    // A malloc'd block the guest frees (method_copyReturnType, property_copyAttributeList).
    Address malloc_block(std::uint64_t size) {
        const auto allocator = process.resolve(system_library, "_malloc");
        if (!allocator) throw std::runtime_error("Objective-C copies require the libSystem allocator");
        const std::array<Address, 1> bytes{std::max<std::uint64_t>(size, 1)};
        const auto result = process.calling_engine().invoke_callback(allocator->address, bytes);
        if (!result) throw std::runtime_error("Objective-C copy allocation failed");
        return result;
    }
    Address malloc_text(transmute::GuestMemory& memory, const std::string& value) {
        const auto result = malloc_block(value.size() + 1);
        if (!value.empty()) memory.write_bytes(result, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
        memory.write8(result + value.size(), 0);
        return result;
    }
    // An Objective-C type encoding split into its types (return type first), each without
    // its frame offset: "v24@0:8@16" is {"v", "@", ":", "@"}.
    static std::vector<std::string> split_types(std::string_view encoding) {
        std::vector<std::string> result;
        std::size_t at = 0;
        const auto skip_digits = [&] { if (at < encoding.size() && encoding[at] == '-') ++at; while (at < encoding.size() && std::isdigit(static_cast<unsigned char>(encoding[at]))) ++at; };
        std::function<void()> one = [&] {
            while (at < encoding.size() && std::string_view("rnNoORVA+j|!").find(encoding[at]) != std::string_view::npos) ++at;
            if (at >= encoding.size()) return;
            const auto c = encoding[at++];
            if (c == '^') { one(); return; }
            if (c == 'b') { skip_digits(); return; }
            if (c == '[') { skip_digits(); one(); if (at < encoding.size() && encoding[at] == ']') ++at; return; }
            if (c == '{' || c == '(') {
                const auto close = c == '{' ? '}' : ')';
                for (int depth = 1; at < encoding.size() && depth;) {
                    const auto current = encoding[at++];
                    if (current == c) ++depth; else if (current == close) --depth;
                    else if (current == '"') while (at < encoding.size() && encoding[at++] != '"') {}
                }
                return;
            }
            if (c == '@') {
                if (at < encoding.size() && encoding[at] == '"') { ++at; while (at < encoding.size() && encoding[at++] != '"') {} }
                else if (at < encoding.size() && encoding[at] == '?') {
                    ++at;
                    if (at < encoding.size() && encoding[at] == '<')
                        for (int depth = 1; ++at < encoding.size() && depth;) { if (encoding[at] == '<') ++depth; else if (encoding[at] == '>') --depth; }
                }
            }
        };
        while (at < encoding.size()) {
            const auto begin = at;
            one();
            if (at == begin) break;
            result.emplace_back(encoding.substr(begin, at - begin));
            skip_digits();
        }
        return result;
    }
    // Attribute names are one byte or quoted. A quote in the value (e.g.
    // a getter or setter name) is data, not the start of another name.
    static std::vector<std::pair<std::string, std::string>> split_attributes(const std::string& value) {
        std::vector<std::pair<std::string, std::string>> result;
        std::size_t at = 0;
        while (at < value.size()) {
            if (value[at] == ',') { ++at; continue; }
            auto name = value.substr(at++, 1);
            if (name == "\"") {
                const auto close = value.find('"', at);
                if (close == std::string::npos) break;
                name = value.substr(at, close - at);
                at = close + 1;
            }
            auto search = at;
            if (name == "T" && value.compare(at, 2, "@\"") == 0) {
                const auto close = value.find('"', at + 2);
                if (close != std::string::npos) search = close + 1;
            }
            const auto end = std::min(value.find(',', search), value.size());
            if (!name.empty()) result.emplace_back(std::move(name), value.substr(at, end - at));
            at = end + 1;
        }
        return result;
    }
    static std::string encode_attributes(transmute::GuestMemory& memory, Address entries, std::uint32_t count) {
        std::string result;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto entry = entries + 16ULL * i;
            const auto value = memory.read64(entry + 8);
            if (!value) continue;  // A null value omits the attribute. An empty string encodes a flag.
            const auto name = text(memory, memory.read64(entry));
            if (name.empty()) continue;
            if (!result.empty()) result += ',';
            if (name.size() == 1) result += name;
            else result += '"' + name + '"';
            result += text(memory, value);
        }
        return result;
    }
    // Objective-C exceptions (install_exceptions): the exported type-info vtable's object
    // pointer, the stub that returns into libc++abi, the payload destructor and the terminate
    // handler; objc_setUncaughtExceptionHandler's handler.
    Address ehtype_vptr{}, throw_stub{}, exception_destructor{}, terminate_handler{}, previous_terminate{};
    Address uncaught_handler{}, exception_preprocessor{}, default_preprocessor{};
    // objc_setExceptionMatcher's matcher (none: the default) and the default's guest address.
    Address exception_matcher{}, default_matcher{};
    std::atomic<Address> next_exception_token{1};
    std::atomic<bool> terminate_installed{false};
    // A libc++abi function, or 0 before it is loaded: a provider export, else the loaded guest
    // LLVM runtime's, found as dlsym(RTLD_DEFAULT) finds it (provider resolution sees provider
    // exports only). Found addresses are kept.
    std::mutex cxx_mutex;
    std::unordered_map<std::string, Address> cxx_found;
    Address cxx_runtime(std::string_view name) {
        const ProcessContext::RuntimeLookup lookup;   // internal probe must never bind a probe stub
        for (const auto library : {std::string_view("/usr/lib/libc++abi.dylib"), std::string_view("/usr/lib/libc++.1.dylib"),
                                   std::string_view(system_library)})
            if (const auto found = process.resolve(library, name)) return found->address;
        {
            std::lock_guard lock(cxx_mutex);
            if (const auto found = cxx_found.find(std::string(name)); found != cxx_found.end()) return found->second;
        }
        const auto dlsym = process.resolve(system_library, "_dlsym");
        if (!dlsym || name.size() < 2 || name.front() != '_') return 0;
        const auto symbol = std::string(name.substr(1));
        auto& engine = process.calling_engine();
        auto& memory = static_cast<transmute::GuestMemory&>(engine);
        const auto text_address = process.allocate_guest(symbol.size() + 1);
        memory.write_bytes(text_address, std::span(reinterpret_cast<const std::uint8_t*>(symbol.data()), symbol.size()));
        memory.write8(text_address + symbol.size(), 0);
        const std::array<Address, 2> args{static_cast<Address>(-2), text_address};   // RTLD_DEFAULT
        const auto address = EngineAdapter(engine).call(dlsym->address, args);
        process.release_guest(text_address);
        if (address) { std::lock_guard lock(cxx_mutex); cxx_found.emplace(std::string(name), address); }
        return address;
    }
    // Ends the current provider call by entering `target` as if its caller had called it:
    // the stub restores the caller's return address from x17 and branches to x16, so the
    // unwinder sees the guest caller, not this provider.
    void redirect_to(transmute::CpuState& s, Address target) {
        s.x[16] = target; s.x[17] = s.x[30]; s.x[30] = throw_stub;
    }
    template <class Function> void install_exceptions(const Function& function) {
        // _objc_ehtype_vtable: offset-to-top, type_info, the two destructors, libc++abi's
        // __shim_type_info noop1 and noop2, then can_catch (virtual slot 4); the rest pad
        // __class_type_info's search slots, which these types never reach.
        const auto noop = function("___alchemy_objc_ehtype_noop", [](auto&, auto&) {});
        // Whether the exception's class is the handler's class or a subclass of it: the default exception matcher,
        // int (*)(Class catch_class, id exception), which objc_setExceptionMatcher first returns.
        const auto is_kind = [this](Address handler_class, Address object) {
            for (auto address = object_class(object); address; address = class_record(address).super)
                if (address == handler_class) return true;
            return false;
        };
        // A chainable preprocessor must be callable even before anyone has
        // installed one. Returning the incoming id leaves x0 unchanged.
        default_preprocessor = function("___alchemy_objc_identity_preprocessor", [](auto&, auto&) {});
        default_matcher = function("___alchemy_objc_default_exception_matcher", [is_kind](auto& s, auto&) {
            s.x[0] = s.x[0] && s.x[1] && is_kind(s.x[0], s.x[1]) ? 1 : 0;
        });
        // bool can_catch(const __shim_type_info* catch_type, const __shim_type_info* thrown, void*& adjusted)
        const auto can_catch = function("___alchemy_objc_ehtype_can_catch", [this, is_kind](auto& s, auto& m) {
            const auto catch_type = s.x[0], thrown = s.x[1], adjusted = s.x[2];
            s.x[0] = 0;
            if (!thrown || !adjusted || m.read64(thrown) != ehtype_vptr) return;   // a C++ exception
            const auto object = m.read64(m.read64(adjusted));
            if (const auto handler_class = m.read64(catch_type + 16)) {   // NULL: OBJC_EHTYPE_id
                if (!object) return;
                Address matcher{};
                { std::lock_guard lock(mutex); matcher = exception_matcher; }
                bool kind{};
                if (matcher && matcher != default_matcher) {
                    const std::array<Address, 2> args{handler_class, object};
                    kind = (process.calling_engine().invoke_callback(matcher, args) & 0xffffffffU) != 0;
                } else kind = is_kind(handler_class, object);
                if (!kind) return;
            }
            m.write64(adjusted, object);   // __cxa_begin_catch hands the object to the @catch
            s.x[0] = 1;
        });
        const std::array<Address, 10> slots{0, 0, noop, noop, noop, noop, can_catch, noop, noop, noop};
        auto& memory = process.main_engine();
        const auto vtable = arena_allocate(slots.size() * 8, 16);
        for (std::size_t index = 0; index < slots.size(); ++index) memory.write64(vtable + index * 8, slots[index]);
        process.install_export(objc_library, "_objc_ehtype_vtable", {vtable, ExportKind::data});
        ehtype_vptr = vtable + 16;
        const auto id_type = arena_allocate(24, 8);
        memory.write64(id_type, ehtype_vptr); memory.write64(id_type + 8, string("id")); memory.write64(id_type + 16, 0);
        process.install_export(objc_library, "_OBJC_EHTYPE_id", {id_type, ExportKind::data});
        // The payload destructor releases the thrown object (retained by objc_exception_throw).
        exception_destructor = function("___alchemy_objc_exception_destructor", [this](auto& s, auto& m) { release(m.read64(s.x[0])); });
        terminate_handler = function("___alchemy_objc_terminate_handler", [this](auto& s, auto& m) { terminate(s, m); });
        // mov x30, x17; br x16
        throw_stub = process.allocate_guest(16);
        memory.write32(throw_stub, 0xaa1103fe); memory.write32(throw_stub + 4, 0xd61f0200);
        memory.set_memory_access(throw_stub, true, false, true);
    }
    // objc_exception_throw: {object, type info} in a libc++abi exception, then __cxa_throw.
    void throw_exception(transmute::CpuState& s, transmute::GuestMemory& m, Address object) {
        const auto allocate_exception = cxx_runtime("___cxa_allocate_exception"), cxa_throw = cxx_runtime("___cxa_throw");
        if (!allocate_exception || !cxa_throw)
            throw std::runtime_error("Objective-C exceptions need libc++abi (no LLVM runtime loaded); thrown: " + exception_text(object, m));
        install_terminate_handler();
        // objc_setExceptionPreprocessor's function sees the object first and returns the one thrown.
        Address preprocessor{};
        { std::lock_guard lock(mutex); preprocessor = exception_preprocessor; }
        if (preprocessor && preprocessor != default_preprocessor) {
            const std::array<Address, 1> argument{object};
            object = process.calling_engine().invoke_callback(preprocessor, argument);
        }
        object = retain(object);
        const std::array<Address, 1> size{32};
        const auto payload = process.calling_engine().invoke_callback(allocate_exception, size);
        if (!payload) { release(object); throw std::runtime_error("Objective-C exception allocation failed"); }
        Address name{}, object_type{};
        if (object) { object_type = object_class(object); std::lock_guard lock(mutex); name = cls(object_type)->name_address; }
        m.write64(payload, object);
        m.write64(payload + 8, ehtype_vptr); m.write64(payload + 16, name); m.write64(payload + 24, object_type);
        s.x[0] = payload; s.x[1] = payload + 8; s.x[2] = exception_destructor;
        redirect_to(s, cxa_throw);
    }
    // std::set_terminate(handler) once, as objc4 does, so an uncaught Objective-C exception
    // reaches the uncaught-exception handler and stops with its name and reason.
    void install_terminate_handler() {
        if (terminate_installed.exchange(true)) return;
        if (const auto set_terminate = cxx_runtime("__ZSt13set_terminatePFvvE")) {
            const std::array<Address, 1> args{terminate_handler};
            previous_terminate = process.calling_engine().invoke_callback(set_terminate, args);
        }
    }
    [[noreturn]] void terminate(transmute::CpuState&, transmute::GuestMemory& m) {
        Address object{};
        bool objc = false;
        if (const auto type_of = cxx_runtime("___cxa_current_exception_type")) {
            const std::array<Address, 0> none{};
            const auto type = process.calling_engine().invoke_callback(type_of, none);
            if (type && m.read64(type) == ehtype_vptr) { objc = true; object = m.read64(type - 8); }
        }
        if (objc) {
            Address handler{};
            { std::lock_guard lock(mutex); handler = uncaught_handler; }
            if (handler) { const std::array<Address, 1> args{object}; static_cast<void>(process.calling_engine().invoke_callback(handler, args)); }
            throw std::runtime_error("uncaught Objective-C exception: " + exception_text(object, m));
        }
        if (previous_terminate) { const std::array<Address, 0> none{}; static_cast<void>(process.calling_engine().invoke_callback(previous_terminate, none)); }
        throw std::runtime_error("the program terminated (std::terminate)");
    }
    void publish_tagged_class(std::size_t slot, Address address) {
        process.main_engine().write64(tags.guest_slots + 8 * slot, address);
        tags.slots[slot].store(address, std::memory_order_release);
    }
    enum class TagBinding { guest, decoder };
    void register_tagged_class(std::uint32_t tag, Address address, TagBinding binding) {
        if (!tags.enabled) fatal_error("tagged pointers are disabled");
        if (tag == 7 || tag >= tags.slots.size()) fatal_error("tag index " + std::to_string(tag) + " is invalid");
        const auto slot = tags.slot_for_tag(tag);
        std::lock_guard lock(mutex);
        // The guest SPI stores a Class verbatim, including an unrealized
        // metaclass. Only framework decoders require an instance class.
        if (address && (!is_class(address) || (binding == TagBinding::decoder && class_record(address).metaclass)))
            fatal_error("invalid Objective-C class for tag index " + std::to_string(tag));
        const auto previous = tags.slots[slot].load();
        if (address && previous && address != previous) {
            std::ostringstream error;
            error << "tag index " << tag << " used for two different classes (was 0x" << std::hex
                  << previous << ' ' << class_record(previous).name << ", now 0x" << address << ' '
                  << class_record(address).name << ')';
            fatal_error(error.str());
        }
        publish_tagged_class(slot, address);
        if (address != previous) note_fork_mutation();
    }
    void install_tagged_pointers(Address root) {
        auto& encoding = static_cast<ProcessContext::ObjcTags&>(tags);
        if (process.objc_tags) {
            encoding = *process.objc_tags;
        } else {
            tags.enabled = !enabled_option(process, "OBJC_DISABLE_TAGGED_POINTERS");
            if (tags.enabled && !enabled_option(process, "OBJC_DISABLE_TAG_OBFUSCATION")) {
                std::random_device random;
                // Preserve the marker, the constant pointer discriminator, and
                // the three bits encoded separately by the slot permutation.
                tags.obfuscator = ((static_cast<Address>(random()) << 32) | random()) & 0x3ffffffffffffff8ULL;
                if (!tags.obfuscator) tags.obfuscator = 8;
                std::shuffle(tags.permutation.begin(), tags.permutation.begin() + 7, random);
            }
            process.objc_tags = encoding;
        }
        const auto data = [this](const char* name, Address address) {
            process.install_export(objc_library, name, {address, ExportKind::data});
        };
        const auto scalar = [this, &data](const char* name, Address value) {
            const auto address = arena_allocate(8);
            process.main_engine().write64(address, tags.enabled ? value : 0);
            data(name, address);
        };
        scalar("_objc_debug_taggedpointer_mask", TaggedPointers::marker);
        scalar("_objc_debug_taggedpointer_slot_shift", 0);
        scalar("_objc_debug_taggedpointer_slot_mask", 7);
        scalar("_objc_debug_taggedpointer_payload_lshift", 1);
        scalar("_objc_debug_taggedpointer_payload_rshift", 4);
        scalar("_objc_debug_taggedpointer_ext_mask", TaggedPointers::marker | 7);
        scalar("_objc_debug_taggedpointer_ext_slot_shift", 55);
        scalar("_objc_debug_taggedpointer_ext_slot_mask", 255);
        scalar("_objc_debug_taggedpointer_ext_payload_lshift", 9);
        scalar("_objc_debug_taggedpointer_ext_payload_rshift", 12);
        scalar("_objc_debug_taggedpointer_obfuscator", tags.obfuscator);
        scalar("_objc_debug_constant_cfstring_tag_bits", 0xc000000000000007ULL);
        const auto permutations = arena_allocate(tags.permutation.size());
        process.main_engine().write_bytes(permutations, tags.permutation);
        data("_objc_debug_tag60_permutations", permutations);
        const auto bytes = tags.slots.size() * sizeof(Address);
        tags.guest_slots = arena_allocate(bytes);
        process.main_engine().fill_bytes(tags.guest_slots, 0, bytes);
        data("_objc_debug_taggedpointer_classes", tags.guest_slots);
        data("_objc_debug_taggedpointer_ext_classes", tags.guest_slots + 8 * sizeof(Address));
        if (tags.enabled) publish_tagged_class(7, native_class("__NSUnrecognizedTaggedPointer", root, 8));
        static_cast<void>(process.install_function("__objc_getClassForTag", [this](auto& s, auto&) {
            const auto tag = static_cast<std::uint32_t>(s.x[0]);
            s.x[0] = tag == 7 || tag >= tags.slots.size() ? 0 :
                tags.slots[tags.slot_for_tag(tag)].load(std::memory_order_acquire);
        }, objc_library));
        static_cast<void>(process.install_function("__objc_registerTaggedPointerClass", [this](auto& s, auto&) {
            register_tagged_class(static_cast<std::uint32_t>(s.x[0]), s.x[1], TagBinding::guest);
        }, objc_library));
    }
    // A metadata-only header has no file or executable segments. Its section
    // addresses are displacements from the header and can point backwards
    // (for example, from a stack header to a static class list).
    std::shared_ptr<SuppliedImage> supplied_class_list(Address header, transmute::GuestMemory& memory,
                                                      std::span<const ImageRuntimeInfo> loaded) {
        if (!header || (header & 7) || header > UINT64_MAX - 32 - 72 - 2 * 80 ||
            memory.read32(header) != 0xfeedfacf || memory.read32(header + 12) != 0 ||
            memory.read32(header + 16) != 1 || memory.read64(header + 24))
            throw std::runtime_error("_objc_map_images: unsupported in-memory Mach header");
        const auto cpu = memory.read32(header + 4);
        if (cpu && cpu != 0x0100000c) throw std::runtime_error("_objc_map_images: expected arm64 metadata");
        const auto name_at = [&](Address field) {
            std::array<std::uint8_t, 16> bytes{};
            memory.read_bytes(field, bytes);
            return std::string(bytes.begin(), std::find(bytes.begin(), bytes.end(), 0));
        };
        const auto command = header + 32;
        const auto section_count = memory.read32(command + 64);
        if (!section_count || section_count > 2 || memory.read32(header + 20) != 72 + section_count * 80 ||
            memory.read32(command) != 0x19 || memory.read32(command + 4) != memory.read32(header + 20) ||
            name_at(command + 8) != "__DATA" || memory.read64(command + 24) || memory.read64(command + 32) ||
            memory.read64(command + 40) || memory.read64(command + 48) || (memory.read32(command + 56) & 4) ||
            (memory.read32(command + 60) & 4) || memory.read32(command + 68))
            throw std::runtime_error("_objc_map_images: expected a metadata-only __DATA segment");
        auto result = std::make_shared<SuppliedImage>();
        auto& info = result->info;
        info.header = header;
        for (std::uint32_t index = 0; index < section_count; ++index) {
            const auto section = command + 72 + index * 80;
            const auto name = name_at(section);
            const auto offset = memory.read64(section + 32), size = memory.read64(section + 40);
            const auto address = header + offset;
            if (name_at(section + 16) != "__DATA" || memory.read32(section + 48) ||
                memory.read64(section + 56) || memory.read32(section + 64) || !address ||
                (offset >> 63 ? address > header : address < header) || size > UINT64_MAX - address ||
                (!info.sections.empty() && info.sections.front().name == name))
                throw std::runtime_error("_objc_map_images: invalid in-memory section");
            if (name == "__objc_imageinfo") {
                if (size != 8 || memory.read64(address) != 0)
                    throw std::runtime_error("_objc_map_images: unsupported in-memory image flags");
            } else if (name == "__objc_classlist") {
                if ((address & 7) || !size || (size & 7) || size > 4096 * 8)
                    throw std::runtime_error("_objc_map_images: invalid in-memory class list");
                info.begin = address;
                info.end = address + size;
                for (Address slot = info.begin; slot < info.end; slot += 8) {
                    const auto address_of_class = memory.read64(slot);
                    const auto owner = std::find_if(loaded.begin(), loaded.end(), [&](const auto& image) {
                        return address_of_class >= image.begin && address_of_class < image.end && image.end - address_of_class >= 40;
                    });
                    if (owner == loaded.end() || (result->owner_module && result->owner_module != owner->module_id))
                        throw std::runtime_error("_objc_map_images: class outside its loaded image");
                    const auto meta = memory.read64(address_of_class);
                    if (meta < owner->begin || meta >= owner->end || owner->end - meta < 40)
                        throw std::runtime_error("_objc_map_images: metaclass outside its loaded image");
                    result->owner_module = owner->module_id;
                }
            } else throw std::runtime_error("_objc_map_images: unsupported in-memory section " + name);
            info.sections.push_back({"__DATA", name, address, size});
        }
        if (!info.begin) throw std::runtime_error("_objc_map_images: no class list");
        return result;
    }

    void map_images(std::uint32_t count, Address paths, Address headers, transmute::GuestMemory& memory) {
        if (count > 4096 || (count && !headers) || headers > UINT64_MAX - 8ULL * count || paths > UINT64_MAX - 8ULL * count)
            throw std::runtime_error("_objc_map_images: invalid image list");
        const auto loaded = process.images();
        std::set<Address> seen;
        std::vector<std::shared_ptr<SuppliedImage>> pending;
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto header = memory.read64(headers + index * 8ULL);
            if (header && std::any_of(loaded.begin(), loaded.end(), [&](const auto& image) { return image.header == header; })) continue;
            if (paths && memory.read64(paths + index * 8ULL))
                throw std::runtime_error("_objc_map_images: a named image the loader did not map");
            if (!seen.insert(header).second) throw std::runtime_error("_objc_map_images: duplicate in-memory header");
            pending.push_back(supplied_class_list(header, memory, loaded));
        }
        if (pending.empty()) return;
        std::lock_guard lock(mutex);
        std::vector<ImageRuntimeInfo> batch;
        for (const auto& image : pending) {
            if (!images.contains(image->owner_module)) throw std::runtime_error("_objc_map_images: class owner was unloaded");
            for (const auto& [id, current] : images)
                if (current.supplied && current.supplied->info.header == image->info.header && !current.initialized)
                    throw std::runtime_error("_objc_map_images: header already awaiting load");
            while (images.contains(next_supplied_module)) --next_supplied_module;
            image->info.module_id = next_supplied_module--;
            batch.push_back(image->info);
            // The image-info word was checked above. Authorize only the list's
            // exact extent, never the gap between two disjoint guest sections.
            std::erase_if(batch.back().sections, [](const auto& section) { return section.name == "__objc_imageinfo"; });
        }
        // The ordinary image decoder checks class metadata and executable IMP
        // ranges, then commits the whole batch or rolls back every new class.
        process.prepare_images(batch);
        for (const auto& image : pending) images.at(image->info.module_id).supplied = image;
    }

    void install_debugger_classes() {
        const auto function = [this](std::string name, transmute::GuestCallHandler handler) {
            return process.install_function(std::move(name), std::move(handler), objc_library);
        };
        auto& memory = process.main_engine();
        const auto prototype = arena_allocate(32);
        memory.write64(prototype, function("__alchemy_debug_class_hash", [](auto& s, auto& m) {
            s.x[0] = s.x[1] ? debugger_hash(text(m, s.x[1])) : 0;
        }));
        memory.write64(prototype + 8, function("__alchemy_debug_class_equal", [](auto& s, auto& m) {
            s.x[0] = s.x[1] == s.x[2] || (s.x[1] && s.x[2] && text(m, s.x[1]) == text(m, s.x[2]));
        }));
        // NXStrValueMapPrototype borrows both keys and values.
        memory.write64(prototype + 16, function("__alchemy_debug_class_free", [](auto&, auto&) {}));
        memory.write64(prototype + 24, 0);
        process.install_export(objc_library, "_NXStrValueMapPrototype", {prototype, ExportKind::data});
        debugger.table = arena_allocate(24);
        memory.write64(debugger.table, prototype);
        memory.write32(debugger.table + 8, 0);
        grow_debugger_table();
        const auto debugger_word = [&](const char* name, Address value) {
            const auto cell = arena_allocate(sizeof(Address));
            memory.write64(cell, value);
            process.install_export(objc_library, name, {cell, ExportKind::data});
            return cell;
        };
        method_change_counter = debugger_word("_objc_debug_methodSetImplementationCallCount", 0);
        debugger_word("_gdb_objc_realized_classes", debugger.table);
        debugger_word("_objc_debug_class_rw_data_mask", class_data_pointer_mask);
        // objc_headeropt_rw_t belongs to the dyld shared cache. Alchemy
        // maps each Mach-O independently, so the debugger pointer is null.
        debugger_word("_objc_debug_headerInfoRWs", 0);
        // Debugger data describes the runtime's capabilities even when the
        // main image requests raw instances. The absolute symbol's address
        // is the mask itself, unlike the three readable uintptr_t globals.
        debugger_word("_objc_debug_isa_class_mask", packed_capable ? objc_isa::class_mask : UINT64_MAX);
        debugger_word("_objc_debug_isa_magic_mask", packed_capable ? objc_isa::magic_mask : 0);
        debugger_word("_objc_debug_isa_magic_value", packed_capable ? objc_isa::magic_value : 0);
        if (packed_capable)
            process.install_export(objc_library, "_objc_absolute_packed_isa_class_mask", {objc_isa::class_mask, ExportKind::data});
        debugger_word("_objc_debug_indexed_isa_magic_mask", 0);
        debugger_word("_objc_debug_indexed_isa_magic_value", 0);
        debugger_word("_objc_debug_indexed_isa_index_mask", 0);
        debugger_word("_objc_debug_indexed_isa_index_shift", 0);
        debugger_word("_objc_indexed_classes_count", 0);
        debugger_word("_objc_indexed_classes", 0); // reserved, invalid index zero
        for (const auto& [address, value] : classes) { static_cast<void>(address); publish_realized(*value); }

        // Only the runtime's string-keyed class map is supported. Never interpret
        // an arbitrary guest table as one of our own.
        const auto require_table = [this](Address table) {
            if (table != debugger.table) throw std::runtime_error("unsupported Objective-C NXMapTable");
        };
        const auto lookup = [this, require_table](auto& s, auto& m, bool member) {
            require_table(s.x[0]);
            const auto key = s.x[1] ? text(m, s.x[1]) : std::string();
            std::lock_guard lock(mutex);
            const auto* entry = debugger.slots[debugger_slot(key)];
            if (member && entry && s.x[2]) m.write64(s.x[2], entry->address);
            s.x[0] = member ? (entry ? entry->name_address : UINT64_MAX) : (entry ? entry->address : 0);
        };
        function("_NXMapGet", [lookup](auto& s, auto& m) { lookup(s, m, false); });
        function("_NXMapMember", [lookup](auto& s, auto& m) { lookup(s, m, true); });
        function("_NXCountMapTable", [this, require_table](auto& s, auto&) {
            require_table(s.x[0]);
            std::lock_guard lock(mutex);
            s.x[0] = debugger.count;
        });
        function("_NXInitMapState", [require_table](auto& s, auto&) { require_table(s.x[0]); s.x[0] = 0; });
        function("_NXNextMapState", [this, require_table](auto& s, auto& m) {
            require_table(s.x[0]);
            std::lock_guard lock(mutex);
            auto index = m.read32(s.x[1]);
            while (index < debugger.slots.size() && !debugger.slots[index]) ++index;
            if (index >= debugger.slots.size()) { s.x[0] = 0; return; }
            const auto* entry = debugger.slots[index];
            m.write32(s.x[1], index + 1);
            if (s.x[2]) m.write64(s.x[2], entry->name_address);
            if (s.x[3]) m.write64(s.x[3], entry->address);
            s.x[0] = 1;
        });
        // Unlike objc_copyClassList this does not realize stubs, run a Swift
        // metadata initializer or ask the lazy class-naming hook for a name.
        function("_objc_copyRealizedClassList", [this](auto& s, auto& m) {
            std::vector<Address> result;
            {
                std::lock_guard lock(mutex);
                for (const auto& [address, value] : classes)
                    if (value->registered && realized(*value)) result.push_back(address);
            }
            s.x[0] = copy_words(result, s.x[0], m);
        });
        function("_objc_debug_class_getNameRaw", [this, nil_name = string("nil")](auto& s, auto&) {
            // Return the mangled name, asking Swift for it only if the
            // class record had no name. This must not run +initialize.
            s.x[0] = s.x[0] ? class_name_address(s.x[0]) : nil_name;
        });
    }

    void install() {
        const auto function = [this](std::string name, auto handler) {
            return process.install_function(std::move(name),
                [this, handler = std::move(handler)](transmute::CpuState& s, transmute::GuestMemory& m) mutable {
                    try { handler(s, m); }
                    catch (const GuestMethodException& error) {
                        s.x[0] = error.primary;
                        redirect_to(s, error.resume);
                    }
                    catch (const UnknownClass& error) {
                        // Unwind the runtime's locks before reporting a fatal
                        // class validation error to the guest.
                        fatal_error(error.what(), true);
                    }
                }, objc_library);
        };
        sel_retain = selector("retain"); sel_release = selector("release"); sel_autorelease = selector("autorelease");
        sel_class = selector("class"); sel_self = selector("self"); sel_new = selector("new");
        sel_is_kind = selector("isKindOfClass:"); sel_responds = selector("respondsToSelector:");
        sel_retain_count = selector("retainCount"); sel_initiate_dealloc = selector("_objc_initiateDealloc");
        sel_alloc_zone = selector("allocWithZone:");
        sel_dealloc = selector("dealloc"); sel_initialize = selector("initialize"); sel_alloc = selector("alloc");
        sel_init = selector("init"); sel_construct = selector(".cxx_construct"); sel_destruct = selector(".cxx_destruct");
        sel_resolve_instance = selector("resolveInstanceMethod:"); sel_resolve_class = selector("resolveClassMethod:");
        sel_forwarding_target = selector("forwardingTargetForSelector:");
        sel_set_weakly_referenced = selector("_setWeaklyReferenced");
        sel_allows_weak = selector("allowsWeakReference"); sel_retain_weak = selector("retainWeakReference");
        sel_is_deallocating = selector("_isDeallocating"); sel_try_retain = selector("_tryRetain");
        protocol_marker->protocol_marker = true;
        nil = process.allocate_guest(32);
        for (std::size_t i = 0; i < nil_code.size(); ++i) process.main_engine().write32(nil + 4 * i, nil_code[i]);
        process.main_engine().set_memory_access(nil, true, false, true);
        const auto helper = function("___alchemy_objc_lookup", [this](auto& state, auto& memory) {
            const auto caller = trace_filter().enabled ? memory.read64(state.sp + dispatcher_saved_lr) : 0;
            if (perf::enabled()) {
                perf::add(perf::objc_slow);
                // Which messages miss the guest dispatcher's cache probe.
                try {
                    auto receiver = state.x[0];
                    if (state.x[2] && receiver) receiver = memory.read64(receiver);
                    if (receiver) {
                        const auto actual = object_class(receiver);
                        perf::count_key("objc slow lookups", message_name(receiver, actual, state.x[1], memory) +
                                        (state.x[2] ? " (super)" : ""));
                    }
                } catch (const std::exception&) {}
            }
            if (!dump_path.empty() && !dumped_first.exchange(true)) write_dump();
            Address forwarded{};
            const auto mode = static_cast<unsigned>(state.x[2]);
            try {
                if (!mode && fork_layout && fork_layout->initializer_stub_address && begin_guest_initializer(state, memory)) return;
                state.x[0] = lookup(state.x[0], state.x[1], mode, memory, caller, &forwarded);
            } catch (const GuestMethodException& error) {
                // Return through the slow dispatcher's normal epilogue to
                // restore the caller's LR, stack and callee-saved state.
                // Pass the primary in x0, even for an objc_super send.
                memory.write64(state.sp, error.primary);
                memory.write64(state.sp + 208, 0);
                state.x[0] = error.resume;
                return;
            }
            // The slow path restores x0 and x15 from its frame (x0 at sp, x15 at sp + 208): a
            // forwarding target replaces the receiver, and _objc_msgForward's mode 3 must not
            // take the super sends' objc_super load.
            if (forwarded) memory.write64(state.sp, forwarded);
            if (mode == 3) memory.write64(state.sp + 208, 0);
        });
        send = install_dispatcher(helper); send_super2 = send + dispatcher_super2; send_super = send + dispatcher_super;
        {
            constexpr auto slow_path = dispatcher_slow;
            static_assert(dispatcher[slow_path] == 0xd10383ff && dispatcher.size() - slow_path == 30 &&
                          dispatcher.back() == 0xd503201f); // sub sp, sp, #224 ... br x16, nop pad
            const auto words = dispatcher.size() - slow_path;
            message_forward = process.allocate_guest(4 + words * 4 + 8, 16);
            auto& code = process.main_engine();
            code.write32(message_forward, 0xd280006f);   // mov x15, #3
            for (std::size_t index = 0; index < words; ++index) code.write32(message_forward + 4 + index * 4, dispatcher[slow_path + index]);
            code.write64(message_forward + 4 + words * 4, helper);
            code.set_memory_access(message_forward, true, false, true);
        }
        Address exported_send = send, exported_super2 = send_super2, exported_super = send_super;
        if (perf::enabled()) {
            const auto counter = process.allocate_guest(16);
            exported_send = counting_entry(send, counter);
            exported_super2 = counting_entry(send_super2, counter);
            exported_super = counting_entry(send_super, counter);
            perf::set_counter_source(perf::objc_send, [this, counter] { return process.main_engine().read64(counter); });
        }
        process.install_export(objc_library, "_objc_msgSend", {exported_send});
        // arm64 no-argument methods use the same return ABI (including SIMD).
        process.install_export(objc_library, "_objc_msgSend_noarg", {exported_send});
        // arm64 callers tail-branch to x17. Leave the receiver, selector,
        // integer/FP arguments and indirect result register untouched.
        function("_objc_msgLookup", [this](auto& s, auto&) {
            s.x[17] = s.x[0] ? implementation_or_forward(object_class(s.x[0]), s.x[1], true) : nil;
        });
        process.install_export(objc_library, "_objc_msgSendSuper2", {exported_super2});
        process.install_export(objc_library, "_objc_msgSendSuper", {exported_super});
        const auto empty_cache = arena_allocate(32, 16);
        process.install_export(objc_library, "__objc_empty_cache", {empty_cache, ExportKind::data});
        realized_class_generation_slot = arena_allocate(8, 8);
        process.main_engine().write64(realized_class_generation_slot, 0);
        process.install_export(objc_library, "_objc_debug_realized_class_generation_count",
            {realized_class_generation_slot, ExportKind::data});
        process.install_export(objc_library, "__objc_debug_realized_class_generation_count",
            {realized_class_generation_slot, ExportKind::data});
        install_debugger_classes();
        install_objc_hash_tables(process);
        process.objects().set_weak_clearer([this](Address object) { clear_weak(object); });
        const auto optimized_alloc = [this](Address address, bool zone) -> Address {
            if (!address) return 0;
            if (default_alloc(address)) return allocate(address);
            const auto sel = zone ? sel_alloc_zone : sel_alloc;
            const auto imp = lookup(address, sel, 0, process.calling_engine());
            return zone ? invoke_imp(imp, {address, sel, 0}) : invoke_imp(imp, {address, sel});
        };
        const auto alloc_init = [this, optimized_alloc](auto& s, auto&) {
            if (!s.x[0]) return;
            const auto object = optimized_alloc(s.x[0], false);
            if (!object) { s.x[0] = 0; return; }
            const auto init = class_imp(object_class(object), sel_init);
            s.x[0] = init ? invoke_imp(init, {object, sel_init}) : object;
        };
        function("_objc_alloc_init", alloc_init);
        const auto optimized = [this](auto& s, auto& m, std::string_view name, bool argument = false) {
            if (!s.x[0]) return;
            const auto sel = selector(name), imp = lookup(s.x[0], sel, 0, m);
            s.x[0] = argument ? invoke_imp(imp, {s.x[0], sel, s.x[1]}) : invoke_imp(imp, {s.x[0], sel});
        };
        function("_objc_opt_new", [this, optimized, alloc_init](auto& s, auto& m) {
            if (default_core_class(s.x[0])) alloc_init(s, m);
            else optimized(s, m, "new");
        });
        function("_objc_opt_self", [this, optimized](auto& s, auto& m) {
            if (s.x[0] && !tagged(s.x[0]) && !default_core_class(s.x[0])) optimized(s, m, "self");
        });
        function("_objc_opt_class", [this, optimized](auto& s, auto& m) {
            if (const auto actual = default_core_class(s.x[0])) {
                if (!class_record(actual).metaclass) s.x[0] = actual;
            } else optimized(s, m, "class");
        });
        function("_objc_opt_respondsToSelector", [this, optimized](auto& s, auto& m) {
            if (const auto actual = default_core_class(s.x[0])) s.x[0] = responds_to(actual, s.x[1], s.x[0]);
            else optimized(s, m, "respondsToSelector:", true);
        });
        function("_objc_opt_isKindOfClass", [this, optimized](auto& s, auto& m) {
            if (const auto actual = default_core_class(s.x[0])) s.x[0] = inherits_from(actual, s.x[1]);
            else optimized(s, m, "isKindOfClass:", true);
        });
        function("_sel_registerName", [this](auto& s, auto& m) { s.x[0] = s.x[0] ? selector(text(m, s.x[0])) : 0; });
        function("_sel_getUid", [this](auto& s, auto& m) { s.x[0] = s.x[0] ? selector(text(m, s.x[0])) : 0; });
        function("_sel_lookUpByName", [this](auto& s, auto& m) {
            if (!s.x[0]) return;
            const auto name = text(m, s.x[0]);
            std::lock_guard lock(mutex);
            const auto it = selectors.find(name);
            s.x[0] = it == selectors.end() ? 0 : it->second;
        });
        function("_sel_getName", [this, null_name = string("<null selector>")](auto& s, auto&) {
            if (!s.x[0]) { s.x[0] = null_name; return; }
            std::lock_guard lock(mutex);
            if (!selector_addresses.contains(s.x[0])) throw std::runtime_error("invalid Objective-C selector"); });
        function("_sel_isEqual", [](auto& s, auto&) { s.x[0] = s.x[0] == s.x[1]; });
        const auto find = [this](auto& s, auto& m) {
            const auto name_address = s.x[0];
            if (!name_address) { s.x[0] = 0; return; }
            const auto name = text(m, name_address);
            const auto registered = [&] {
                std::lock_guard lock(mutex);
                const auto it = class_name_entry(name);
                if (it == names.end()) return false;
                const auto value = cls(it->second);
                s.x[0] = value->registered ? it->second : 0;
                if (s.x[0]) observe_class(*value);
                return true;
            };
            if (registered()) return;
            // Image registration and Swift's own getClass hook can re-enter
            // libobjc. Never hold the class table lock while running them.
            if (process.load_swift_core &&
                ((name.starts_with("Swift.") && name.size() > 6) ||
                 (name.starts_with("_TtCs") && name.size() > 5 && name[5] >= '1' && name[5] <= '9')) &&
                process.load_swift_core() && registered()) return;
            s.x[0] = class_from_hook(name_address, name);
        };
        function("_objc_getClass", find); function("_objc_lookUpClass", find);
        function("_objc_getFutureClass", [this](auto& s, auto& m) {
            s.x[0] = s.x[0] ? future_class(text(m, s.x[0])) : 0;
        });
        function("_objc_getRequiredClass", [find](auto& s, auto& m) { find(s, m);
            if (!s.x[0]) throw std::runtime_error("required Objective-C class is not registered"); });
        function("_objc_getMetaClass", [this, find](auto& s, auto& m) { find(s,m); if (s.x[0]) { std::lock_guard lock(mutex); s.x[0] = cls(s.x[0])->meta; } });
        function("_objc_getClassList", [this](auto& s, auto& m) {
            realize_stubs();
            if (s.x[1] > INT32_MAX) throw std::runtime_error("invalid Objective-C class-list capacity");
            std::vector<Address> result;
            { std::lock_guard lock(mutex); for (const auto& [name, address] : names) {
                static_cast<void>(name); if (cls(address)->registered) result.push_back(address);
            } }
            if (s.x[0]) for (std::size_t i = 0; i < std::min<std::uint64_t>(s.x[1], result.size()); ++i) {
                if (s.x[0] > UINT64_MAX - 8 * i) throw std::runtime_error("Objective-C class-list address overflow");
                m.write64(s.x[0] + 8 * i, result[i]);
            }
            s.x[0] = result.size();
        });
        function("_object_getClass", [this](auto& s, auto&) {
            // Swift can inspect unfinished class metadata before registration.
            // Do not realize a foreign class just to read the isa.
            const auto object = s.x[0];
            if (!object || immortal(object) || process.objects().peek(object)) { s.x[0] = object_class(object); return; }
            const auto isa = process.objects().load_isa(object);
            if (objc_isa::is_packed(isa) && is_class(objc_isa::decode(isa))) {
                s.x[0] = objc_isa::decode(isa);
                return;
            }
            s.x[0] = is_class(isa) ? object_class(object) : isa;
        });
        const auto nil_name = string("nil");
        function("_object_getClassName", [this, nil_name](auto& s, auto&) { const auto address = object_class(s.x[0]);
            s.x[0] = address ? class_name_address(address) : nil_name; });
        function("_class_getName", [this, nil_name](auto& s, auto&) { s.x[0] = s.x[0] ? class_name_address(s.x[0]) : nil_name; });
        function("_class_getSuperclass", [this](auto& s, auto& m) {
            std::lock_guard lock(mutex);
            // Unregistered class metadata (Swift completing a class before
            // objc_readClassPair) reports its superclass word.
            s.x[0] = !s.x[0] ? 0 : is_class(s.x[0]) ? cls(s.x[0])->super.load() : m.read64(s.x[0] + 8);
        });
        function("_class_isMetaClass", [this](auto& s, auto&) { std::lock_guard lock(mutex); s.x[0] = s.x[0] && cls(s.x[0])->metaclass; });
        // These metadata predicates must also work before registration. A
        // Swift stub has only a kind and a callback, no class data word.
        const auto class_data = [](const transmute::GuestMemory& memory, Address address) -> Address {
            if (!address) return 0;
            const auto isa = memory.read64(address);
            return isa && isa < 16 ? 0 : memory.read64(address + 32);
        };
        function("__class_isFutureClass", [this, class_data](auto& s, auto& m) {
            std::lock_guard lock(mutex);
            const auto data = class_data(m, s.x[0]) & class_data_pointer_mask;
            s.x[0] = data && (m.read32(data) & rw_future);
        });
        function("__class_isSwift", [this, class_data](auto& s, auto& m) {
            std::lock_guard lock(mutex);
            s.x[0] = (class_data(m, s.x[0]) & 2) != 0; // FAST_IS_SWIFT_STABLE
        });
        function("_class_getInstanceSize", [this](auto& s, auto&) {
            std::lock_guard lock(mutex);
            s.x[0] = s.x[0] ? ((static_cast<std::uint64_t>(cls(s.x[0])->size) + 7ULL) & ~7ULL) : 0;
        });
        function("_class_getInstanceVariable", [this](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
            const auto name = text(m, s.x[1]); std::lock_guard lock(mutex); auto address = s.x[0]; s.x[0] = 0;
            while (address) { const auto value = cls(address);
                for (const auto& ivar : value->ivars) if (ivar.name == name) { s.x[0] = ivar_descriptor(address, ivar); return; }
                address = value->super;
            }
        });
        function("_ivar_getName", [this](auto& s, auto& m) { std::lock_guard lock(mutex);
            if (!ivar_records.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Ivar"); s.x[0] = m.read64(s.x[0] + 8); });
        function("_ivar_getTypeEncoding", [this](auto& s, auto& m) { std::lock_guard lock(mutex);
            if (!ivar_records.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Ivar"); s.x[0] = m.read64(s.x[0] + 16); });
        function("_ivar_getOffset", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            const auto it = ivar_records.find(s.x[0]); if (it == ivar_records.end()) throw std::runtime_error("invalid Objective-C Ivar"); s.x[0] = it->second.offset; });
        // Declared properties come from the image's class_ro_t and category
        // metadata; an objc_property_t is the property_t entry itself. Host
        // (provider) classes declare none, so they answer NULL, as a class
        // without @property declarations does on macOS.
        function("_class_getProperty", [this](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
            const auto name = text(m, s.x[1]); std::lock_guard lock(mutex);
            s.x[0] = find_property(s.x[0], name);
        });
        function("_class_copyPropertyList", [this](auto& s, auto& m) {
            std::vector<Address> values;
            { std::lock_guard lock(mutex); if (s.x[0]) for (const auto& property : cls(s.x[0])->properties) values.push_back(property.address); }
            s.x[0] = copy_words(values, s.x[1], m);
        });
        function("_property_getName", [this](auto& s, auto& m) { std::lock_guard lock(mutex);
            if (!property_records.contains(s.x[0])) throw std::runtime_error("invalid Objective-C property"); s.x[0] = m.read64(s.x[0]); });
        function("_property_getAttributes", [this](auto& s, auto& m) { s.x[0] = property_attributes(m, s.x[0], true); });
        // ---- runtime API (objc/runtime.h) beyond the dispatch core ----
        // int class_getVersion(Class) / void class_setVersion(Class, int): 0 until set
        // for ordinary classes, 7 (OBJC_META_VERSION) for metaclasses.
        function("_class_getVersion", [this](auto& s, auto&) {
            if (!s.x[0]) { s.x[0] = 0; return; }
            std::lock_guard lock(mutex);
            const auto found = class_versions.find(s.x[0]);
            if (found != class_versions.end()) { s.x[0] = static_cast<std::uint32_t>(found->second); return; }
            s.x[0] = cls(s.x[0])->metaclass ? 7U : 0U; });
        function("_class_setVersion", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::lock_guard lock(mutex);
            class_versions[s.x[0]] = static_cast<std::int32_t>(s.x[1]);
            note_fork_mutation();
        });
        // const char* class_getImageName(Class): invokes registered getImageName
        // hook first, then falls back to the defining image (NULL for dynamic/provider classes).
        function("_class_getImageName", [this](auto& s, auto&) {
            if (!s.x[0]) { s.x[0] = 0; return; }
            if (const auto hook = image_name_hook.load(std::memory_order_acquire)) {
                const auto out = arena_allocate(8);
                auto& engine = process.calling_engine();
                engine.write64(out, 0);
                const std::array<Address, 2> args{s.x[0], out};
                if (engine.invoke_callback(hook, args) & 0xff) {
                    s.x[0] = engine.read64(out);
                    return;
                }
            }
            Address module{};
            { std::lock_guard lock(mutex); module = cls(s.x[0])->module; }
            s.x[0] = module ? image_name(module) : 0; });
        // const char** objc_copyImageNames(unsigned* count): the images with Objective-C metadata.
        function("_objc_copyImageNames", [this](auto& s, auto& m) {
            std::vector<Address> modules, names;
            { std::lock_guard lock(mutex); for (const auto& [module, image] : images) { static_cast<void>(image); modules.push_back(module); } }
            for (const auto module : modules) if (const auto name = image_name(module)) names.push_back(name);
            s.x[0] = copy_words(names, s.x[0], m); });
        // const struct mach_header** objc_copyImageHeaders(unsigned* count): the headers of the images with
        // Objective-C metadata, as objc_copyImageNames lists them.
        function("_objc_copyImageHeaders", [this](auto& s, auto& m) {
            std::set<Address> modules;
            { std::lock_guard lock(mutex); for (const auto& [module, image] : images) { static_cast<void>(image); modules.insert(module); } }
            std::vector<Address> headers;
            for (const auto& image : process.images()) if (image.header && modules.contains(image.module_id)) headers.push_back(image.header);
            s.x[0] = copy_words(headers, s.x[0], m); });
        // const char** objc_copyClassNamesForImage(const char* image, unsigned* count)
        function("_objc_copyClassNamesForImage", [this](auto& s, auto& m) {
            const auto wanted = text(m, s.x[0]);
            Address module{};
            for (const auto& image : process.images()) if (image.name == wanted) { module = image.module_id; break; }
            std::vector<Address> owners, names;
            if (module) {
                std::lock_guard lock(mutex);
                if (const auto found = images.find(module); found != images.end())
                    for (const auto address : found->second.classes) if (const auto value = cls(address); !value->metaclass && value->registered) owners.push_back(address);
            }
            for (const auto owner : owners) if (const auto name = class_name_address(owner)) names.push_back(name);
            s.x[0] = copy_words(names, s.x[1], m); });
        // void objc_addLoadImageFunc(void (*)(const struct mach_header*)): called now for every image already
        // initialized, then for each image initialized later, after its classes are set up and before
        // its +load methods.
        function("_objc_addLoadImageFunc", [this](auto& s, auto&) {
            add_image_callback({s.x[0], false});
        });
        function("_objc_addLoadImageFunc2", [this](auto& s, auto&) {
            add_image_callback({s.x[0], true});
        });
        // void objc_enumerateClasses(const void* image, const char* prefix, Protocol* conforming,
        //     Class subclassing, void (^block)(Class, BOOL* stop)): the image's registered classes (NULL: the
        // caller's image; OBJC_DYNAMIC_CLASSES, -1: classes made at run time).
        // A non-null superclass filter selects only its descendants.
        function("_objc_enumerateClasses", [this](auto& s, auto& m) {
            const auto image = s.x[0], block = s.x[4];
            if (!block) return;
            std::optional<Address> module;
            if (image != ~0ULL) {
                const auto caller = s.x[30] & 0x0000ffffffffffffULL;
                auto header = image;
                if (image) {
                    // A dlopen token and a Mach header are both valid inputs.
                    // Resolve the token outside the class-map lock.
                    const ProcessContext::RuntimeLookup lookup;
                    if (const auto dyld = process.resolve(system_library, "__dyld_get_dlopen_image_header")) {
                        const std::array<Address, 1> args{image};
                        if (const auto found = process.calling_engine().invoke_callback(dyld->address, args)) header = found;
                    }
                }
                const auto published = process.images();
                std::lock_guard lock(mutex);
                for (const auto& info : published)
                    if (images.contains(info.module_id) && (image ? info.header == header : (caller >= info.begin && caller < info.end))) {
                        module = info.module_id;
                        break;
                    }
                if (!module && image) {
                    for (const auto& [id, entry] : images)
                        if (entry.supplied && entry.supplied->info.header == header) { module = id; break; }
                }
                if (!module) return;
            }
            const auto prefix = s.x[1] ? text(m, s.x[1]) : std::string();
            std::vector<Address> matches;
            {
                std::lock_guard lock(mutex);
                const auto proto = s.x[2] ? canonical_protocol(s.x[2]) : Address{};
                std::vector<Address> candidates;
                if (module) { if (const auto found = images.find(*module); found != images.end()) candidates = found->second.classes; }
                else for (const auto& [name, address] : names) { static_cast<void>(name); if (cls(address)->constructed) candidates.push_back(address); }
                for (const auto address : candidates) {
                    const auto value = cls(address);
                    if (value->metaclass || !value->registered || !value->name.starts_with(prefix)) continue;
                    if (proto && !hierarchy_conforms(address, proto)) continue;
                    if (s.x[3]) {
                        auto current = value->super.load();
                        for (auto remaining = classes.size(); remaining && current && current != s.x[3]; --remaining)
                            current = cls(current)->super;
                        if (current != s.x[3]) continue;
                    }
                    matches.push_back(address);
                }
            }
            if (matches.empty()) return;
            const auto invoke = m.read64(block + 16);
            const auto stop = process.allocate_guest(8);
            try {
                for (const auto address : matches) {
                    m.write8(stop, 0);
                    const std::array<Address, 3> arguments{block, address, stop};
                    static_cast<void>(process.calling_engine().invoke_callback(invoke, arguments));
                    if (m.read8(stop)) break;
                }
            } catch (...) { process.release_guest(stop); throw; }
            process.release_guest(stop); });
        // Class* objc_copyClassesForImage(const char* image, unsigned* count): the image's registered classes.
        function("_objc_copyClassesForImage", [this](auto& s, auto& m) {
            const auto wanted = text(m, s.x[0]);
            Address module{};
            for (const auto& image : process.images()) if (image.name == wanted) { module = image.module_id; break; }
            std::vector<Address> classes;
            if (module) {
                std::lock_guard lock(mutex);
                if (const auto found = images.find(module); found != images.end())
                    for (const auto address : found->second.classes) if (const auto value = cls(address); !value->metaclass && value->registered) classes.push_back(address);
            }
            s.x[0] = copy_words(classes, s.x[1], m); });
        // Class* objc_copyClassList(unsigned* count): every registered class, NULL-terminated.
        function("_objc_copyClassList", [this](auto& s, auto& m) {
            realize_stubs();
            std::vector<Address> result;
            { std::lock_guard lock(mutex); for (const auto& [name, address] : names) { static_cast<void>(name); if (cls(address)->registered) result.push_back(address); } }
            s.x[0] = copy_words(result, s.x[0], m); });
        // id* class_createInstances(Class, size_t extra, id* results, unsigned count): count made.
        function("_class_createInstances", [this](auto& s, auto& m) {
            const auto count = static_cast<std::uint32_t>(s.x[3]);
            std::uint32_t made = 0;
            if (s.x[0] && s.x[2]) for (; made < count; ++made) m.write64(s.x[2] + 8ULL * made, allocate(s.x[0], s.x[1], Allocation::raw));
            s.x[0] = made; });
        // Method signatures: the type encoding's return type and arguments (self and _cmd included).
        // A NULL Method has no types (objc4: no arguments, a NULL copy, an empty string).
        const auto method_types = [this](transmute::GuestMemory& m, Address method_address) {
            Address types{};
            if (!method_address) return std::vector<std::string>{};
            { std::lock_guard lock(mutex); if (!method_owners.contains(method_address)) throw std::runtime_error("invalid Objective-C Method"); }
            types = m.read64(method_address + 8);
            return types ? split_types(text(m, types)) : std::vector<std::string>{};
        };
        function("_method_getNumberOfArguments", [method_types](auto& s, auto& m) {
            const auto parts = method_types(m, s.x[0]); s.x[0] = parts.empty() ? 0 : parts.size() - 1; });
        // char* method_copyReturnType(Method) / method_copyArgumentType(Method, index): malloc'd, or NULL.
        function("_method_copyReturnType", [this, method_types](auto& s, auto& m) {
            if (!s.x[0]) return;
            const auto parts = method_types(m, s.x[0]); s.x[0] = malloc_text(m, parts.empty() ? std::string("?") : parts[0]); });
        function("_method_copyArgumentType", [this, method_types](auto& s, auto& m) {
            const auto parts = method_types(m, s.x[0]); const std::size_t index = static_cast<std::uint32_t>(s.x[1]);
            s.x[0] = index + 1 < parts.size() ? malloc_text(m, parts[index + 1]) : 0; });
        // void method_getReturnType(Method, char* dst, size_t) / method_getArgumentType(Method, index, dst, size):
        // strncpy semantics, an empty string when the argument does not exist.
        const auto copy_type = [](transmute::GuestMemory& m, Address out, std::uint64_t size, const std::string& value) {
            if (!out || !size) return;
            const auto count = std::min<std::uint64_t>(size, value.size());
            if (count) m.write_bytes(out, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), static_cast<std::size_t>(count)));
            if (count < size) m.fill_bytes(out + count, 0, size - count);
        };
        function("_method_getReturnType", [method_types, copy_type](auto& s, auto& m) {
            const auto parts = method_types(m, s.x[0]); copy_type(m, s.x[1], s.x[2], parts.empty() ? std::string() : parts[0]); });
        function("_method_getArgumentType", [method_types, copy_type](auto& s, auto& m) {
            const auto parts = method_types(m, s.x[0]); const std::size_t index = static_cast<std::uint32_t>(s.x[1]);
            copy_type(m, s.x[2], s.x[3], index + 1 < parts.size() ? parts[index + 1] : std::string()); });
        // struct objc_method_description* method_getDescription(Method): the Method's {SEL, types} words.
        function("_method_getDescription", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::lock_guard lock(mutex); if (!method_owners.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Method"); });
        function("__class_getIvarMemoryManagement", [this](auto& s, auto& m) {
            s.x[0] = s.x[0] && s.x[1] ? static_cast<unsigned>(ivar_access(s.x[0], s.x[1], m).ownership) : 0;
        });
        function("_object_getIvar", [this](auto& s, auto& m) { s.x[0] = read_ivar(m, s.x[0], s.x[1], s.x[30]); });
        for (const bool strong : {false, true})
            function(strong ? "_object_setIvarWithStrongDefault" : "_object_setIvar", [this, strong](auto& s, auto& m) {
                write_ivar(m, s.x[0], s.x[1], s.x[2], strong); });
        // Ivar object_getInstanceVariable(id, const char* name, void** out) / object_setInstanceVariable(id, name, void* value)
        const auto named_ivar = [this](transmute::GuestMemory& m, Address object, Address name_address) -> Address {
            if (!object || !name_address) return 0;
            const auto name = text(m, name_address);
            std::lock_guard lock(mutex);
            for (auto address = object_class(object); address; address = cls(address)->super)
                for (const auto& ivar : cls(address)->ivars) if (ivar.name == name) return ivar_descriptor(address, ivar);
            return 0;
        };
        function("_object_getInstanceVariable", [this, named_ivar](auto& s, auto& m) {
            const auto ivar = named_ivar(m, s.x[0], s.x[1]);
            if (s.x[2]) m.write64(s.x[2], read_ivar(m, s.x[0], ivar));
            s.x[0] = ivar; });
        for (const bool strong : {false, true})
            function(strong ? "_object_setInstanceVariableWithStrongDefault" : "_object_setInstanceVariable", [this, named_ivar, strong](auto& s, auto& m) {
                const auto ivar = named_ivar(m, s.x[0], s.x[1]);
                write_ivar(m, s.x[0], ivar, s.x[2], strong);
                s.x[0] = ivar; });
        // The legacy zone argument is ignored by the modern macOS runtime.
        const auto copy_object = [this](auto& s, auto& m) { s.x[0] = copy_instance(m, s.x[0], s.x[1]); };
        function("_object_copy", copy_object);
        function("_object_copyFromZone", copy_object);
        // void* object_getIndexedIvars(id): the extra bytes after the instance (class_createInstance).
        function("_object_getIndexedIvars", [this](auto& s, auto& m) {
            if (!s.x[0] || tagged(s.x[0])) { s.x[0] = 0; return; }
            std::lock_guard lock(mutex);
            if (is_class(s.x[0]) && cls(s.x[0])->swift) {
                const auto extent = swift_extent(m, s.x[0]);
                s.x[0] = extent.base + ((extent.size + 7ULL) & ~7ULL);
                return;
            }
            s.x[0] += std::max<std::uint64_t>((static_cast<std::uint64_t>(cls(object_class(s.x[0]))->size) + 7ULL) & ~7ULL, 8ULL);
        });
        // Class variables are the metaclass's instance variables.
        function("_class_getClassVariable", [this](auto& s, auto& m) {
            const auto name = s.x[0] && s.x[1] ? text(m, s.x[1]) : std::string();
            std::lock_guard lock(mutex); auto address = s.x[0] ? cls(s.x[0])->meta : 0; s.x[0] = 0;
            for (; address && !name.empty(); address = cls(address)->super)
                for (const auto& ivar : cls(address)->ivars) if (ivar.name == name) { s.x[0] = ivar_descriptor(address, ivar); return; }
        });
        for (const bool weak : {false, true}) {
            function(weak ? "_class_getWeakIvarLayout" : "_class_getIvarLayout", [this, weak](auto& s, auto& m) {
                std::lock_guard lock(mutex);
                s.x[0] = s.x[0] ? ivar_layout(*cls(s.x[0]), weak, m) : 0; });
            function(weak ? "_class_setWeakIvarLayout" : "_class_setIvarLayout", [this, weak](auto& s, auto& m) {
                if (!s.x[0]) return;
                std::unique_lock lock(mutex);
                const auto owner = cls(s.x[0]);
                if (!owner->registered) {
                    ivar_layouts[{s.x[0], weak}] = s.x[1] ? string(text(m, s.x[1])) : 0;
                    note_fork_mutation();
                    return;
                }
                // A published layout cannot change while other threads
                // are accessing ivars. Reject before reading the layout.
                observe_class(*owner);
                const auto name = owner->name;
                lock.unlock();
                diagnostic(std::string("*** Can't set ") + (weak ? "weak " : "") +
                           "ivar layout for already-registered class '" + name + "'");
            });
        }
        // BOOL sel_isMapped(SEL)
        function("_sel_isMapped", [this](auto& s, auto&) { std::lock_guard lock(mutex); s.x[0] = s.x[0] && selector_addresses.contains(s.x[0]); });
        // class_addProperty refuses inherited names too. class_replaceProperty
        // updates the visible declaration or adds one. The attribute string is
        // the attributes joined by commas, each its name then its value (T@"NSString",&,N,V_name).
        for (const bool replace : {false, true})
            function(replace ? "_class_replaceProperty" : "_class_addProperty", [this, replace](auto& s, auto& m) {
                if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
                const auto name = text(m, s.x[1]);
                std::lock_guard lock(mutex);
                const auto existing = find_property(s.x[0], name);
                if (existing && !replace) { s.x[0] = 0; return; }
                const auto attributes = encode_attributes(m, s.x[2], static_cast<std::uint32_t>(s.x[3]));
                if (existing) {
                    replaced_attributes[existing] = string(attributes);
                    note_fork_mutation();
                    s.x[0] = 1; return;
                }
                const auto record = arena_allocate(16, 8);
                auto& memory = process.main_engine();
                memory.write64(record, string(name)); memory.write64(record + 8, string(attributes));
                ++property_records[record];
                cls(s.x[0])->properties.push_back(ObjcPropertyInfo{name, attributes, record});
                note_fork_mutation();
                s.x[0] = 1; });
        // objc_property_attribute_t* property_copyAttributeList(objc_property_t, unsigned* count):
        // one malloc'd block, the {name, value} pairs followed by their strings.
        function("_property_copyAttributeList", [this](auto& s, auto& m) {
            // These utilities also accept caller-owned {name, attributes}
            // records. GuestMemory validates both the record and its string.
            const auto attributes = property_attributes(m, s.x[0]);
            const auto parts = split_attributes(attributes ? text(m, attributes) : std::string());
            if (s.x[1]) m.write32(s.x[1], static_cast<std::uint32_t>(parts.size()));
            if (parts.empty()) { s.x[0] = 0; return; }
            std::uint64_t size = (parts.size() + 1) * 16;
            for (const auto& [key, value] : parts) size += key.size() + value.size() + 2;
            const auto block = malloc_block(size);
            auto cursor = block + (parts.size() + 1) * 16;
            for (std::size_t index = 0; index < parts.size(); ++index) {
                for (const auto* piece : {&parts[index].first, &parts[index].second}) {
                    m.write64(block + index * 16 + (piece == &parts[index].first ? 0 : 8), cursor);
                    if (!piece->empty()) m.write_bytes(cursor, std::span(reinterpret_cast<const std::uint8_t*>(piece->data()), piece->size()));
                    m.write8(cursor + piece->size(), 0);
                    cursor += piece->size() + 1;
                }
            }
            m.write64(block + parts.size() * 16, 0); m.write64(block + parts.size() * 16 + 8, 0);
            s.x[0] = block; });
        // char* property_copyAttributeValue(objc_property_t, const char* name): malloc'd, or NULL.
        function("_property_copyAttributeValue", [this](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
            const auto attributes = property_attributes(m, s.x[0]);
            const auto wanted = text(m, s.x[1]);
            s.x[0] = 0;
            for (const auto& [key, value] : split_attributes(attributes ? text(m, attributes) : std::string()))
                if (key == wanted) { s.x[0] = malloc_text(m, value); return; }
        });
        // id objc_retainedObject(objc_objectptr_t) and friends: ARC's bridging casts, identities.
        for (const auto name : {"_objc_retainedObject", "_objc_unretainedObject", "_objc_unretainedPointer"})
            function(name, [](auto&, auto&) {});
        // arm64 outlined ARC calls (deployment targets of macOS 14 and later): objc_retain_xN /
        // objc_release_xN retain or release the object in xN, as objc_retain/objc_release of x0.
        for (const unsigned reg : {0U, 1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 9U, 10U, 11U, 12U, 13U, 14U, 15U,
                                   19U, 20U, 21U, 22U, 23U, 24U, 25U, 26U, 27U, 28U}) {
            function("_objc_retain_x" + std::to_string(reg), [this, reg](auto& s, auto&) { s.x[0] = retain(s.x[reg]); });
            function("_objc_release_x" + std::to_string(reg), [this, reg](auto& s, auto&) { release(s.x[reg]); });
        }
        function("_class_addIvar", [this](auto& s, auto& m) {
            const auto name = text(m, s.x[1]), types = text(m, s.x[4]); std::lock_guard lock(mutex); const auto value = cls(s.x[0]);
            if (value->registered || value->metaclass) { s.x[0] = 0; return; }
            if (!s.x[2] || s.x[2] > (1U << 26) || s.x[3] > 20)
                throw std::runtime_error("invalid or unsupported dynamic Objective-C ivar");
            for (const auto& ivar : value->ivars) if (ivar.name == name) { s.x[0] = 0; return; }
            const auto alignment = 1U << static_cast<unsigned>(s.x[3]);
            const auto offset = (value->size + alignment - 1ULL) & ~(alignment - 1ULL);
            if (offset + s.x[2] > (1U << 26)) throw std::runtime_error("dynamic Objective-C instance exceeds limit");
            const auto slot = arena_allocate(4, 4); m.write32(slot, static_cast<std::uint32_t>(offset));
            value->ivars.push_back({name, types, slot, static_cast<std::uint32_t>(offset), static_cast<std::uint32_t>(s.x[2]), alignment});
            value->size = static_cast<std::uint32_t>(offset + s.x[2]);
            if (value->swift) m.write32((m.read64(value->address + 32) & ~7ULL) + 8, value->size.load());
            s.x[0] = 1;
        });
        // Reflection does not request +initialize. A miss can still send a
        // resolver message, after which the installed Method wins over its BOOL.
        const auto reflected_method = [this](Address from, Address sel) -> Address {
            if (!from || !sel) return 0;
            auto result = method(from, sel);
            if (!result) {
                static_cast<void>(resolve_missing_method(from, resolver_class(from), sel));
                result = method(from, sel);
            }
            return result ? result->descriptor : 0;
        };
        function("_class_getInstanceMethod", [reflected_method](auto& s, auto&) {
            s.x[0] = reflected_method(s.x[0], s.x[1]);
        });
        function("_class_getClassMethod", [this, reflected_method](auto& s, auto&) {
            if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
            const auto& value = class_record(s.x[0]);
            // A metaclass already describes class methods. Its isa can be a
            // different (root) metaclass.
            s.x[0] = reflected_method(value.metaclass ? value.address : value.meta, s.x[1]);
        });
        function("_class_getMethodImplementation", [this](auto& s, auto&) { s.x[0] = implementation_or_forward(s.x[0], s.x[1]); });
        // Internal probes for the resolvers themselves must stay side-effect free.
        const auto reflects_response = [this](auto& s, auto&) {
            s.x[0] = responds_to(s.x[0], s.x[1]);
        };
        function("_class_respondsToSelector", reflects_response);
        // The pre-2.0 names of the two above.
        function("_class_respondsToMethod", reflects_response);
        function("_class_lookupMethod", [this](auto& s, auto&) { s.x[0] = implementation_or_forward(s.x[0], s.x[1]); });
        // objc4's method_* getters answer nil for a NULL Method (a class_getInstanceMethod miss).
        function("_method_getImplementation", [this](auto& s, auto& m) { if (!s.x[0]) return; std::lock_guard lock(mutex);
            if (!method_owners.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Method");
            s.x[0] = m.read64(s.x[0] + 16); });
        // id method_invoke(id receiver, Method m, ...): the method's IMP with its selector in x1 and the
        // remaining registers as they are (callers cast it to the IMP's own type).
        function("_method_invoke", [this](auto& s, auto& m) {
            { std::lock_guard lock(mutex); if (!method_owners.contains(s.x[1])) throw std::runtime_error("method_invoke received an invalid Objective-C Method"); }
            const auto imp = m.read64(s.x[1] + 16);
            s.x[1] = m.read64(s.x[1]);
            redirect_to(s, imp); });
        function("_method_getName", [this](auto& s, auto& m) { if (!s.x[0]) return; std::lock_guard lock(mutex);
            if (!method_owners.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Method");
            s.x[0] = m.read64(s.x[0]); });
        function("_method_getTypeEncoding", [this](auto& s, auto& m) { if (!s.x[0]) return; std::lock_guard lock(mutex);
            if (!method_owners.contains(s.x[0])) throw std::runtime_error("invalid Objective-C Method");
            s.x[0] = m.read64(s.x[0] + 8); });
        // Caller holds the runtime lock. Only methods declared on the target
        // prevent an addition. A nil IMP masks an inherited method by forwarding.
        const auto change_method = [this](transmute::GuestMemory& m, Class& target, Address name, Address imp,
                                          Address types, bool replace, bool& changed, bool single = false) -> Address {
            const auto sel = selector_addresses.contains(name) ? name : selector(text(m, name));
            const auto existing = target.methods.find(sel);
            if (existing != target.methods.end() && !replace) return existing->second.implementation;
            // Only a new class_addMethod entry can be replayed. Keep the
            // ordinary mutation guard for replacement, bulk changes, new
            // selectors and anything that cannot fit in the reserved arena.
            if (single && !replace && fork_layout && !fork_runtime_changed &&
                fork_layout->selectors == selectors.size() && fork_layout->methods.size() < ForkState::max_methods &&
                fork_method_target(target, sel, imp)) {
                ForkState::AddedMethod added{target.address, sel, imp, 0, 0, types ? text(m, types) : std::string()};
                auto cursor = fork_layout->next_method;
                if (place_fork_method(added, cursor, type_strings)) {
                    invalidate_caches_locked({});
                    try { publish_fork_method(target, added); }
                    catch (...) { note_fork_mutation(); throw; }
                    fork_layout->next_method = cursor;
                    changed = true;
                    return 0;
                }
            }
            // Invalidate once per operation, before publishing any changes.
            if (!changed) { flush_caches(); changed = true; }
            if (!imp) imp = message_forward;
            if (existing != target.methods.end()) {
                // Preserve both the Method identity and its original type encoding.
                m.write64(existing->second.descriptor + 16, imp);
                existing->second.root_default = false;
                return std::exchange(existing->second.implementation, imp);
            }
            auto value = make_method(text(m, sel), imp, type_string(types ? text(m, types) : std::string()));
            value.dynamic = true;
            target.has_dynamic_methods = true;
            target.methods.emplace(sel, value);
            method_owners[value.descriptor] = target.address;
            return 0;
        };
        for (const bool replace : {false, true}) {
            function(replace ? "_class_replaceMethod" : "_class_addMethod", [this, replace, change_method](auto& s, auto& m) {
                if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
                std::unique_lock lock(mutex);
                bool changed = false;
                const auto old = change_method(m, *cls(s.x[0]), s.x[1], s.x[2], s.x[3], replace, changed, true);
                lock.unlock();
                if (changed) report_custom_methods();
                if (replace && old) notify_method_change(MethodChange::replace, s.x[0], 0, s.x[1], s.x[2]);
                s.x[0] = replace ? old : changed;
            });
            function(replace ? "_class_replaceMethodsBulk" : "_class_addMethodsBulk", [this, replace, change_method](auto& s, auto& m) {
                const auto count = static_cast<std::uint32_t>(s.x[4]);
                if (replace && (!s.x[0] || !count)) return;
                std::vector<Address> failed;
                bool changed = false;
                {
                    std::lock_guard lock(mutex);
                    const auto target = s.x[0] ? cls(s.x[0]) : nullptr;
                    for (std::uint32_t i = 0; i < count; ++i) {
                        const auto offset = 8ULL * i;
                        const auto name = m.read64(s.x[1] + offset);
                        if (!target || !name) { if (!replace) failed.push_back(name); continue; }
                        const auto old = change_method(m, *target, name, m.read64(s.x[2] + offset),
                            s.x[3] ? m.read64(s.x[3] + offset) : 0, replace, changed);
                        if (old && !replace) failed.push_back(name);
                    }
                }
                if (changed) report_custom_methods();
                if (replace) notify_method_change(MethodChange::replace_bulk, s.x[0], 0, s.x[1], s.x[2], count);
                else s.x[0] = copy_words(failed, s.x[5], m);
            });
        }
        // objc4 SPI the conformance suite links:
        // _objc_flush_caches(Class): every method cache goes (any class's; a NULL class too).
        function("__objc_flush_caches", [this](auto&, auto&) {
            std::lock_guard lock(mutex);
            for (const auto& pair : classes) check_superclass(*pair.second);
            invalidate_caches_locked({});
        });
        function("_objc_loadClassref", [this](auto& s, auto&) { s.x[0] = s.x[0] ? load_classref(s.x[0]) : 0; });
        // Class gdb_class_getClass(Class): the debugger's view of a realized class is the class.
        function("_gdb_class_getClass", [](auto&, auto&) {});
        // IMP object_getMethodImplementation(id, SEL): its class's, NULL for nil.
        function("_object_getMethodImplementation", [this](auto& s, auto&) {
            s.x[0] = s.x[0] ? implementation_or_forward(object_class(s.x[0], IsaUse::method_lookup), s.x[1]) : 0;
        });
        // dispatch_async_f supplies the unretained object as its context.
        // The queue has already selected the thread. Send -dealloc directly
        // so neither the caller's custom -release nor its initiation runs again.
        function("__objc_deallocOnMainThreadHelper", [this](auto& s, auto&) {
            static_cast<void>(send_message(s.x[0], 0, sel_dealloc, {}));
        });
        function("__class_setCustomDeallocInitiation", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::lock_guard lock(mutex);
            cls(s.x[0])->custom_dealloc_initiation = true;
            note_fork_mutation();
            has_custom_dealloc_initiation.store(true, std::memory_order_release);
        });
        // Replay every realized class that has begun or completed +initialize.
        // Different images can own distinct classes with the same name.
        function("__objc_addWillInitializeClassFunc", [this](auto& s, auto&) {
            const auto function_address = s.x[0], context = s.x[1];
            std::vector<Address> replay;
            {
                std::scoped_lock lock(mutex, will_initialize_mutex);
                for (const auto& [address, record] : classes) {
                    if (!record->registered || !realized(*record)) continue;
                    std::lock_guard guard(record->initialize_mutex);
                    if (record->initializing() || record->state == Class::State::complete)
                        replay.push_back(address);
                }
                will_initialize.emplace_back(function_address, context);
            }
            for (const auto address : replay) static_cast<void>(invoke_imp(function_address, {context, address}));
        });
        // _objc_map_images(count, paths, headers) and _objc_load_image(path, header): dyld's notifications. The
        // loader handles ordinary images. A guest may also submit a class list for already mapped code.
        function("__objc_map_images", [this](auto& s, auto& m) {
            map_images(static_cast<std::uint32_t>(s.x[0]), s.x[1], s.x[2], m);
        });
        function("__objc_load_image", [this](auto& s, auto&) {
            const auto header = s.x[1];
            for (const auto& image : process.images()) if (header && image.header == header) return;
            Address module{};
            if (!s.x[0] && header) {
                std::lock_guard lock(mutex);
                for (const auto& [id, image] : images)
                    if (image.supplied && image.supplied->info.header == header) { module = id; break; }
            }
            if (!module) throw std::runtime_error("_objc_load_image: unknown image header");
            process.initialize_image(module);
        });
        // IMP method_setImplementation(Method, IMP): nil, changing nothing, for a NULL Method or IMP (objc4's
        // _method_setImplementation; Qt's swizzling passes method_getImplementation of a method that may be missing).
        // A Method this runtime does not hold stays an error: its dispatch would not change.
        const auto set_imp = [this](auto& s, auto& m, bool raw) {
            const auto descriptor = s.x[0], replacement = s.x[1];
            if (!descriptor || (raw && !replacement)) { s.x[0] = 0; return; }
            std::unique_lock lock(mutex);
            const auto owner = method_owners.find(descriptor);
            if (owner == method_owners.end()) {
                std::ostringstream message;
                message << "method_setImplementation: Method 0x" << std::hex << s.x[0] << " is not one of this runtime's";
                throw std::runtime_error(message.str());
            }
            const auto sel = m.read64(descriptor);
            Address previous{};
            if (replacement) {
                previous = m.read64(descriptor + 16);
                m.write64(descriptor + 16, replacement);
                update_implementation(owner->second, sel, descriptor, replacement, raw);
                if (!raw) flush_caches();
                else if (replacement != previous) note_fork_mutation();
            }
            lock.unlock();
            // A nil IMP leaves dispatch unchanged, but the public API still
            // reports the call for a non-null Method. Raw writes never do.
            if (replacement && !raw) report_custom_methods();
            if (!raw) notify_method_change(MethodChange::set, 0, descriptor, sel, replacement);
            s.x[0] = previous;
        };
        function("_method_setImplementation", [set_imp](auto& s, auto& m) { set_imp(s, m, false); });
        function("__method_setImplementationRawUnsafe", [set_imp](auto& s, auto& m) { set_imp(s, m, true); });
        // objc_allocateClassPair(superclass, name, extraBytes): NULL for a name in use, as Apple's runtime.
        function("_objc_allocateClassPair", [this](auto& s, auto& m) {
            const auto name = s.x[1] ? text(m, s.x[1]) : std::string();
            s.x[0] = native_class(name, s.x[0], 8, false, 0, s.x[2]); });
        function("_objc_registerClassPair", [this](auto& s, auto&) {
            std::lock_guard lock(mutex);
            const auto value = cls(s.x[0]);
            if (!value->registered.exchange(true)) publish_debugger_name(*value);
        });
        // Class objc_duplicateClass(Class original, const char* name, size_t extraBytes): a registered copy under
        // a new name sharing original's metaclass (as objc4 does), with the original's superclass, instance
        // layout and variables, protocols, properties and methods (each its own Method, so
        // method_setImplementation on one leaves the other); Nil for a name in use.
        function("_objc_duplicateClass", [this](auto& s, auto& m) {
            const auto name = s.x[0] && s.x[1] ? text(m, s.x[1]) : std::string();
            const auto extra = s.x[2];
            std::unique_lock lock(mutex);
            if (name.empty() || names.contains(name) || extra > (1U << 26)) { s.x[0] = 0; return; }
            const auto original = cls(s.x[0]);
            if (original->metaclass) throw std::runtime_error("objc_duplicateClass of a metaclass");
            SwiftRecords records;
            if (original->swift) {
                records = copy_swift_records(lock, original, extra, false);
                if (!records.ordinary || names.contains(name)) { s.x[0] = 0; return; }
            }
            auto target = std::make_shared<Class>();
            target->address = records.ordinary ? records.ordinary : arena_allocate(40 + extra, 16);
            target->storage = std::move(records.ordinary_storage);
            auto& memory = process.main_engine();
            if (extra && !records.ordinary) memory.fill_bytes(target->address + 40, 0, extra);
            target->meta = original->meta;
            target->shared_meta = true;
            target->super = original->super.load();
            target->name = name;
            target->name_address = string(name);
            target->size = original->size.load();
            target->instance_start = original->instance_start;
            target->flags_address = original->flags_address.load();
            target->native = original->native;
            target->constructed = original->constructed;
            target->disposable = true;
            target->forbids_associated_objects = forbids_associations(*original, m);
            target->registered = true;
            target->ivars = original->ivars;
            if (records.ordinary) finish_swift_record(*target, records.kind);
            // Ivars describe a shared layout. The existing descriptors must
            // compare equal even if neither class has been queried yet.
            for (const auto& ivar : original->ivars) {
                const auto descriptor = ivar_descriptor(original->address, ivar);
                ivar_descriptors[{target->address, ivar.name}] = descriptor;
                ++extra_ivar_owners[descriptor];
            }
            if (const auto version = class_versions.find(original->address); version != class_versions.end())
                class_versions[target->address] = version->second;
            for (const bool weak : {false, true}) {
                if (const auto it = ivar_layouts.find({original->address, weak}); it != ivar_layouts.end())
                    ivar_layouts[{target->address, weak}] = it->second;
            }
            target->properties = original->properties;
            target->custom_dealloc_initiation = original->custom_dealloc_initiation;
            target->protocols = original->protocols;
            target->native_protocols = original->native_protocols;
            const auto copy_descriptor = [&](Address descriptor) {
                const auto copy = arena_allocate(24);
                memory.write64(copy, memory.read64(descriptor));
                memory.write64(copy + 8, memory.read64(descriptor + 8));
                memory.write64(copy + 16, memory.read64(descriptor + 16));
                method_owners[copy] = target->address;
                return copy;
            };
            for (const auto& [sel, meth] : original->methods)
                target->methods[sel] = Method{copy_descriptor(meth.descriptor), sel, meth.implementation, meth.types, meth.root_default};
            for (const auto descriptor : original->shadowed_methods)
                target->shadowed_methods.push_back(copy_descriptor(descriptor));
            memory.write64(target->address, target->meta);
            memory.write64(target->address + 8, target->super);
            publish_class(target);
            names.emplace(target->name, target->address);
            flush_caches();
            s.x[0] = target->address;
        });
        function("_objc_disposeClassPair", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::unique_lock lock(mutex);
            const auto value = cls(s.x[0]);
            // Image teardown and provider teardown own their original classes.
            if (value->metaclass || !value->disposable) return;
            flush_caches();
            const bool dispose_meta = !value->shared_meta && value->meta && !transfer_metaclass(*value);
            // Address reuse must wait for weak and associated references
            // to be cleared, including callbacks that dispose other pairs.
            const auto meta_storage = dispose_meta ? retire_class(value->meta) : nullptr;
            const auto storage = retire_class(value->address);
            // Releasing associated values can enter the guest runtime again.
            lock.unlock();
            process.objects().clear_untracked_references(value->address);
            if (dispose_meta) process.objects().clear_untracked_references(value->meta);
        });
        const auto create_instance = [this](auto& s, auto&) {
            s.x[0] = s.x[0] ? allocate(s.x[0], s.x[1], Allocation::raw) : 0;
        };
        function("_class_createInstance", create_instance);
        function("_class_createInstanceFromZone", create_instance);
        function("_objc_alloc", [optimized_alloc](auto& s, auto&) { s.x[0] = optimized_alloc(s.x[0], false); });
        function("_objc_allocWithZone", [optimized_alloc](auto& s, auto&) { s.x[0] = optimized_alloc(s.x[0], true); });
        function("_objc_retain", [this](auto& s, auto&) { s.x[0] = retain(s.x[0]); });
        function("_objc_release", [this](auto& s, auto&) { release(s.x[0]); });
        function("_objc_autorelease", [this](auto& s, auto&) { s.x[0] = autorelease(s.x[0]); });
        function("_objc_retainAutoreleasedReturnValue", [this](auto& s, auto&) { s.x[0] = claim_return(s.x[0], s.x[30], Claim::retain); });
        function("_objc_retainAutoreleaseReturnValue", [this](auto& s, auto& m) { s.x[0] = return_autoreleased(retain(s.x[0]), s.x[30], m); });
        function("_objc_retainAutorelease", [this](auto& s, auto&) { s.x[0] = autorelease(retain(s.x[0])); });
        function("_objc_autoreleaseReturnValue", [this](auto& s, auto& m) { s.x[0] = return_autoreleased(s.x[0], s.x[30], m); });
        function("_objc_unsafeClaimAutoreleasedReturnValue", [this](auto& s, auto&) { s.x[0] = claim_return(s.x[0], s.x[30], Claim::unsafe); });
        function("_objc_claimAutoreleasedReturnValue", [this](auto& s, auto&) { s.x[0] = claim_return(s.x[0], s.x[30], Claim::immediate); });
        function("_objc_storeStrong", [this](auto& s, auto& m) { store_strong(m, s.x[0], s.x[1]); });
        // copy: 0 retains the new value, 1 stores -copy, 2 stores -mutableCopy
        // (objc_setProperty's shouldCopy).
        const auto set_property = [this](auto& s, auto& m, unsigned copy) {
            // Offset zero names the isa, not a retained property.
            if (!s.x[2]) { set_object_class(m, s.x[0], s.x[3]); return; }
            if (s.x[2] > UINT64_MAX - s.x[0]) throw std::runtime_error("Objective-C property address overflow");
            const auto record = process.objects().require(s.x[0]);
            if (s.x[2] > record->size || record->size - s.x[2] < 8) throw std::runtime_error("Objective-C property outside instance");
            Address value{};
            if (!copy || !s.x[3]) value = retain(s.x[3]);
            else {
                const auto sel = selector(copy == 2 ? "mutableCopy" : "copy");
                value = invoke_imp(class_imp(object_class(s.x[3]), sel), {s.x[3], sel});
            }
            Address previous{};
            try { std::lock_guard lock(mutex); previous = m.read64(s.x[0] + s.x[2]); m.write64(s.x[0] + s.x[2], value); }
            catch (...) { release(value); throw; }
            release(previous);
        };
        function("_objc_setProperty", [set_property](auto& s, auto& m) { set_property(s, m, static_cast<unsigned>(s.x[5] & 0xff)); });
        function("_objc_setProperty_atomic", [set_property](auto& s, auto& m) { std::swap(s.x[2], s.x[3]); set_property(s, m, 0); });
        function("_objc_setProperty_nonatomic", [set_property](auto& s, auto& m) { std::swap(s.x[2], s.x[3]); set_property(s, m, false); });
        function("_objc_setProperty_atomic_copy", [set_property](auto& s, auto& m) { std::swap(s.x[2], s.x[3]); set_property(s, m, true); });
        function("_objc_setProperty_nonatomic_copy", [set_property](auto& s, auto& m) { std::swap(s.x[2], s.x[3]); set_property(s, m, true); });
        function("_objc_getProperty", [this](auto& s, auto& m) {
            if (!s.x[2]) { s.x[0] = object_class(s.x[0]); return; }
            const auto record = process.objects().require(s.x[0]);
            if (s.x[2] > record->size || record->size - s.x[2] < 8) throw std::runtime_error("Objective-C property outside instance");
            Address value{}; bool pinned{};
            { std::lock_guard lock(mutex); value = m.read64(s.x[0] + s.x[2]);
                pinned = s.x[3] && value && !immortal(value) && process.objects().try_retain(value);
            }
            if (s.x[3]) {
                Address retained{};
                try { retained = retain(value); } catch (...) { if (pinned) process.objects().release(value); throw; }
                if (pinned) process.objects().release(value);
                s.x[0] = autorelease(retained);
            } else s.x[0] = value;
        });
        const auto pool_push = function("_objc_autoreleasePoolPush", [this](auto& s, auto&) {
            s.x[0] = push_pool(*process.current_thread()); });
        const auto pool_pop = function("_objc_autoreleasePoolPop", [this](auto& s, auto&) { drain(*process.current_thread(), s.x[0]); });
        // _objc_autoreleasePoolPush / Pop: objc4's SPI names of the same calls (NSObject.mm), which some
        // frameworks' code links directly.
        process.install_export(objc_library, "__objc_autoreleasePoolPush", {pool_push, ExportKind::function});
        process.install_export(objc_library, "__objc_autoreleasePoolPop", {pool_pop, ExportKind::function});
        // _objc_empty_vtable: an absolute symbol of value 0 in objc4 (objc-cache.mm), which old compilers put in a
        // class's vtable field; binding it gives 0, as there.
        process.install_export(objc_library, "__objc_empty_vtable", {0, ExportKind::data});
        // void objc_autoreleasePoolPrint(void): the calling thread's pools and the objects each will release, on
        // the guest's stderr (a debugging aid; the layout is Alchemy's).
        function("_objc_autoreleasePoolPrint", [this](auto&, auto&) {
            const auto& thread = *process.current_thread();
            const auto prefix = diagnostic_prefix();
            std::size_t pending = thread.unpooled_autoreleases.size();
            for (const auto& pool : thread.autorelease_pools) pending += pool.objects.size();
            std::ostringstream text;
            text << prefix << "##############\n" << prefix << "AUTORELEASE POOLS for thread " << thread.identity << '\n'
                 << prefix << pending << " releases pending.\n";
            const auto entry = [&](Address object) {
                std::string name = "?";
                try { if (const auto address = object_class(object)) { std::lock_guard lock(mutex); name = cls(address)->name; } }
                catch (const std::exception&) {}
                text << prefix << "  0x" << std::hex << object << std::dec << "  " << name << '\n';
            };
            if (!thread.unpooled_autoreleases.empty()) text << prefix << "(outside any pool)\n";
            for (const auto object : thread.unpooled_autoreleases) entry(object);
            for (const auto& pool : thread.autorelease_pools) {
                text << prefix << "POOL " << pool.token << '\n';
                for (const auto object : pool.objects) entry(object);
            }
            text << prefix << "##############\n";
            const auto bytes = text.str();
            static_cast<void>(process.output(2, std::span(reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size())));
        });
        // A dealloc that calls objc_destructInstance and returns without object_dispose keeps the
        // memory (ObjectStore::note_destructed): freed by a later object_dispose.
        function("_objc_destructInstance", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            // A heap block's last _Block_release: its weak references (it has no object record).
            if (is_block(s.x[0])) { process.objects().clear_untracked_references(s.x[0]); return; }
            end_instance(s.x[0], false);
        });
        function("_object_dispose", [this](auto& s, auto&) {
            if (s.x[0]) end_instance(s.x[0], true);
            s.x[0] = 0; });
        cleanup = function("___alchemy_objc_cleanup", [this](auto&, auto&) { cleanup_thread(*process.current_thread()); });
        function("_objc_initWeak", [this](auto& s, auto&) { s.x[0] = store_weak(s.x[0], s.x[1]); });
        function("_objc_storeWeak", [this](auto& s, auto&) { s.x[0] = store_weak(s.x[0], s.x[1]); });
        function("_objc_initWeakOrNil", [this](auto& s, auto&) { s.x[0] = store_weak(s.x[0], s.x[1], true); });
        function("_objc_storeWeakOrNil", [this](auto& s, auto&) { s.x[0] = store_weak(s.x[0], s.x[1], true); });
        function("_objc_loadWeakRetained", [this](auto& s, auto&) { s.x[0] = load_weak_retained(s.x[0]); });
        // Synthesized MRC weak getters can tail-call objc_loadWeak. An ARC
        // caller can then immediately claim the temporary retain.
        function("_objc_loadWeak", [this](auto& s, auto& m) {
            s.x[0] = return_autoreleased(load_weak_retained(s.x[0]), s.x[30], m); });
        function("_objc_destroyWeak", [this](auto& s, auto&) { destroy_weak(s.x[0]); });
        function("_objc_clear_deallocating", [this](auto& s, auto&) {
            // ObjectStore owns the lifetime of an active deallocation.
            // Tear down the weak registrations without freeing its storage.
            if (s.x[0] && !tagged(s.x[0])) clear_weak(s.x[0]);
        });
        function("_objc_copyWeak", [this](auto& s, auto&) { copy_weak(s.x[0], s.x[1]); });
        function("_objc_moveWeak", [this](auto& s, auto&) { move_weak(s.x[0], s.x[1]); });
        // Objective-C exceptions are C++ ABI exceptions (as in objc4): thrown with the guest
        // libc++abi's __cxa_throw and unwound by its libunwind through guest frames. The
        // payload is {id object; objc_typeinfo {vtable, class name, class}}; the type info's
        // vtable is _objc_ehtype_vtable + 16, whose can_catch matches an @catch clause's type
        // info (clang's OBJC_EHTYPE_$_<class>, or OBJC_EHTYPE_id) by class. An exception that
        // would unwind through a provider's native frame, or that nothing catches, ends in the
        // terminate handler below: the uncaught-exception handler, then an explicit stop with
        // the exception's name and reason.
        install_exceptions(function);
        function("_objc_addExceptionHandler", [this](auto& s, auto&) {
            if (!s.x[0]) throw std::runtime_error("objc_addExceptionHandler: null callback");
            auto& alternate = process.current_thread()->objc_exception_handlers;
            const auto token = next_exception_token.fetch_add(1, std::memory_order_relaxed);
            alternate.push_back({token, s.sp, s.x[30], s.x[0], s.x[1]});
            s.x[0] = token;
        });
        function("_objc_removeExceptionHandler", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            auto& alternate = process.current_thread()->objc_exception_handlers;
            const auto it = std::find_if(alternate.begin(), alternate.end(),
                [&](const auto& entry) { return entry.token == s.x[0]; });
            if (it == alternate.end()) throw std::runtime_error("objc_removeExceptionHandler: inactive token on this thread");
            alternate.erase(it);
        });
        function("_objc_exception_throw", [this](auto& s, auto& m) { throw_exception(s, m, s.x[0]); });
        function("_objc_exception_rethrow", [this](auto& s, auto&) {
            const auto rethrow = cxx_runtime("___cxa_rethrow");
            if (!rethrow) throw std::runtime_error("Objective-C exception handling needs libc++abi's __cxa_rethrow");
            redirect_to(s, rethrow);
        });
        // The catch side is libc++abi's, as in objc4: __cxa_begin_catch returns the adjusted
        // pointer can_catch stored, which for an Objective-C exception is the object.
        for (const auto& [name, target] : std::initializer_list<std::pair<const char*, const char*>>{
                 {"_objc_begin_catch", "___cxa_begin_catch"}, {"_objc_end_catch", "___cxa_end_catch"}})
            function(name, [this, target](auto& s, auto&) {
                const auto found = cxx_runtime(target);
                if (!found) throw std::runtime_error(std::string("Objective-C exception handling needs libc++abi's ") + (target + 1));
                const std::array<Address, 1> args{s.x[0]};
                s.x[0] = process.calling_engine().invoke_callback(found, args);
            });
        // objc_uncaught_exception_handler objc_setUncaughtExceptionHandler(handler): the previous one.
        function("_objc_setUncaughtExceptionHandler", [this](auto& s, auto&) {
            std::lock_guard lock(mutex); s.x[0] = std::exchange(uncaught_handler, s.x[0]); });
        // objc_exception_preprocessor objc_setExceptionPreprocessor(fn): the previous one.
        function("_objc_setExceptionPreprocessor", [this](auto& s, auto&) {
            std::lock_guard lock(mutex);
            const auto prior = std::exchange(exception_preprocessor, s.x[0]);
            s.x[0] = prior ? prior : default_preprocessor;
        });
        // objc_exception_matcher objc_setExceptionMatcher(fn): the previous one (at first the default matcher). An
        // @catch naming a class asks the matcher whether the exception matches; @catch (id) catches every one.
        function("_objc_setExceptionMatcher", [this](auto& s, auto&) {
            std::lock_guard lock(mutex);
            const auto previous = exception_matcher ? exception_matcher : default_matcher;
            exception_matcher = s.x[0];
            s.x[0] = previous;
        });
        // objc_terminate: the uncaught-exception path; it never returns.
        function("_objc_terminate", [this](auto& s, auto& m) { terminate(s, m); });
        // objc_copyStruct(dest, src, size, atomic, hasStrong): the accessor
        // copy of a nonatomic or atomic struct property. Atomic copies are
        // serialized by one lock, as libobjc's striped property locks do per
        // address; hasStrong needs no extra work without a garbage collector.
        function("_objc_copyStruct", [this](auto& s, auto& m) {
            const auto size = static_cast<std::int64_t>(s.x[2]);
            if (size < 0 || size > (1LL << 24)) throw std::runtime_error("objc_copyStruct size is out of range");
            if (!size) return;
            if (!s.x[0] || !s.x[1]) throw std::runtime_error("objc_copyStruct with a null address");
            std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
            std::unique_lock lock(struct_copy_mutex, std::defer_lock);
            if (s.x[3] & 0xff) lock.lock();
            m.read_bytes(s.x[1], bytes);
            m.write_bytes(s.x[0], bytes);
        });
        // ARC's block retain is _Block_copy.
        function("_objc_retainBlock", [this](auto& s, auto&) { if (s.x[0]) s.x[0] = blocks_call("__Block_copy", s.x[0]); });
        function("_objc_sync_enter", [this](auto& s, auto&) { s.x[0] = sync_enter(s.x[0]); });
        function("_objc_sync_exit", [this](auto& s, auto&) {
            const auto object = s.x[0];
            s.x[0] = sync_exit(object);
            if (s.x[0] == sync_not_owning && debug_sync != DiagnosticMode::off) {
                std::ostringstream message;
                message << "objc_sync_exit(0x" << std::hex << object << ") returned error -1";
                if (debug_sync == DiagnosticMode::fatal) fatal_error(message.str(), true);
                diagnostic(message.str());
            }
        });
        const auto check_association = [this](auto& s, auto& m, bool enforce) {
            if (enforce) note_fork_mutation();
            const auto actual = object_class(s.x[0]);
            for (auto address = actual; address; address = class_record(address).super) {
                if (!forbids_associations(class_record(address), m)) continue;
                if (enforce) {
                    std::ostringstream error;
                    error << "objc_setAssociatedObject called on instance (0x" << std::hex << s.x[0] << ") of class "
                          << diagnostic_name(class_record(actual)) << " which does not allow associated objects";
                    fatal_error(error.str());
                }
                s.x[0] = 1;
                return;
            }
            s.x[0] = 0;
        };
        function("___alchemy_objc_forbids_associated_objects", [check_association](auto& s, auto& m) { check_association(s, m, false); });
        function("___alchemy_objc_check_association", [check_association](auto& s, auto& m) { check_association(s, m, true); });
        // BOOL objc_sync_try_enter(id): YES when it took the object's @synchronized monitor without waiting.
        function("_objc_sync_try_enter", [this](auto& s, auto&) { s.x[0] = sync_try_enter(s.x[0]) ? 1 : 0; });
        function("_objc_setEnumerationMutationHandler", [this](auto& s, auto&) { std::lock_guard lock(mutex); mutation_handler = s.x[0]; });
        function("_objc_enumerationMutation", [this](auto& s, auto&) {
            Address handler{}; { std::lock_guard lock(mutex); handler = mutation_handler; }
            if (handler) { const std::array<Address, 1> args{s.x[0]}; static_cast<void>(process.calling_engine().invoke_callback(handler, args)); return; }
            std::string name = "object";
            try { if (const auto address = object_class(s.x[0])) { std::lock_guard lock(mutex); name = cls(address)->name; } } catch (const std::exception&) {}
            throw std::runtime_error("Objective-C collection " + name + " was mutated while being enumerated");
        });
        function("_objc_getProtocol", [this](auto& s, auto& m) { const auto name = text(m, s.x[0]); std::lock_guard lock(mutex);
            const auto found = protocol_names.find(name); s.x[0] = found == protocol_names.end() ? 0 : found->second; });
        function("_protocol_getName", [this](auto& s, auto&) { std::lock_guard lock(mutex); s.x[0] = s.x[0] ? protocol(s.x[0])->name_address : 0; });
        function("_protocol_isEqual", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            s.x[0] = s.x[0] && s.x[1] && canonical_protocol(s.x[0]) == canonical_protocol(s.x[1]); });
        function("_protocol_conformsToProtocol", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            s.x[0] = s.x[0] && s.x[1] && protocol_conforms(canonical_protocol(s.x[0]), canonical_protocol(s.x[1])); });
        function("_class_conformsToProtocol", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            s.x[0] = s.x[0] && s.x[1] && class_conforms(s.x[0], canonical_protocol(s.x[1])); });
        function("_class_addProtocol", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            if (!s.x[0] || !s.x[1]) { s.x[0] = 0; return; }
            const auto proto = canonical_protocol(s.x[1]);
            if (class_conforms(s.x[0], proto)) { s.x[0] = 0; return; }
            cls(s.x[0])->protocols.push_back(proto);
            note_fork_mutation();
            s.x[0] = 1; });
        function("_class_copyProtocolList", [this](auto& s, auto& m) { std::vector<Address> values;
            { std::lock_guard lock(mutex); if (s.x[0]) values = cls(s.x[0])->protocols; }
            s.x[0] = copy_words(values, s.x[1], m); });
        function("_protocol_copyProtocolList", [this](auto& s, auto& m) { std::vector<Address> values;
            { std::lock_guard lock(mutex); if (s.x[0]) values = protocol(s.x[0])->protocols; }
            s.x[0] = copy_words(values, s.x[1], m); });
        function("_objc_copyProtocolList", [this](auto& s, auto& m) { std::vector<Address> values;
            { std::lock_guard lock(mutex); for (const auto& [name, address] : protocol_names)
                if (protocols.at(address)->name == name) values.push_back(address); }
            s.x[0] = copy_words(values, s.x[0], m); });
        // Both reflection APIs search incorporated protocols in the same
        // order. Compare SEL identity without reading the guest name per call.
        const auto description = [this](auto& s, auto& m, bool extended) -> std::pair<Address, Address> {
            if (!s.x[0] || !s.x[1]) return {};
            const auto list = (s.x[2] & 0xff ? 0U : 2U) + (s.x[3] & 0xff ? 0U : 1U);
            std::lock_guard lock(mutex);
            Address sel = s.x[1];
            if (!selector_addresses.contains(sel)) {
                const auto found = selectors.find(text(m, sel));
                if (found == selectors.end()) return {};
                sel = found->second;
            }
            std::vector<Address> pending{canonical_protocol(s.x[0])}; std::set<Address> visited;
            for (std::size_t i = 0; i < pending.size(); ++i) {
                const auto& current = protocols.at(pending[i]);
                if (!visited.insert(current->address).second) continue;
                for (const auto& entry : current->methods[list]) if (protocol_selector(entry, m) == sel) {
                    return {sel, type_string(extended && !entry.extended_types.empty() ? entry.extended_types : entry.types)};
                }
                pending.insert(pending.end(), current->protocols.begin(), current->protocols.end());
            }
            return {};
        };
        // struct objc_method_description { SEL name; char *types; } returns in x0/x1.
        function("_protocol_getMethodDescription", [description](auto& s, auto& m) {
            const auto [sel, types] = description(s, m, false);
            s.x[0] = sel; s.x[1] = types;
        });
        // const char* _protocol_getMethodTypeEncoding(Protocol*, SEL, BOOL required, BOOL instance):
        // the method's extended type encoding (with block signatures, such as @?<v@?@"NSError">),
        // or its plain types when the protocol records no extended ones; incorporated protocols
        // are searched; NULL when none has the method. NSXPCInterface reads reply block types here.
        function("__protocol_getMethodTypeEncoding", [description](auto& s, auto& m) {
            s.x[0] = description(s, m, true).second;
        });
        function("_protocol_copyMethodDescriptionList", [this](auto& s, auto& m) {
            const auto list = (s.x[1] & 0xff ? 0U : 2U) + (s.x[2] & 0xff ? 0U : 1U);
            std::vector<Address> values;
            { std::lock_guard lock(mutex); if (s.x[0]) for (const auto& entry : protocol(s.x[0])->methods[list]) {
                values.push_back(protocol_selector(entry, m)); values.push_back(type_string(entry.types)); } }
            const auto count = values.size() / 2, out = s.x[3];
            if (count) values.push_back(0); // Two-word {NULL, NULL} terminator with copy_words' final word.
            s.x[0] = copy_words(values, 0, m);
            if (out) m.write32(out, static_cast<std::uint32_t>(count)); });
        // Protocols made at run time: objc_allocateProtocol (NULL when the name is taken), then
        // protocol_add{MethodDescription,Protocol,Property} while it is under construction, then
        // objc_registerProtocol, after which it is immutable and objc_getProtocol finds it.
        function("_objc_allocateProtocol", [this](auto& s, auto& m) {
            const auto name = text(m, s.x[0]);
            const auto display = swift_protocol_name(name);
            std::lock_guard lock(mutex);
            if (protocol_names.contains(name) || (!display.empty() && protocol_names.contains(display))) {
                s.x[0] = 0; return;
            }
            for (const auto address : constructing_protocols) {
                const auto& pending = *protocols.at(address);
                if (pending.name == name || pending.display_name == name ||
                    (!display.empty() && (pending.name == display || pending.display_name == display))) {
                    s.x[0] = 0; return;
                }
            }
            auto value = std::make_shared<Protocol>();
            value->name = name;
            value->display_name = display;
            value->name_address = string(value->display_name.empty() ? name : value->display_name);
            own_protocol(*value);
            const auto address = value->address;
            protocols.emplace(address, value);
            add_protocol_alias(address, address);
            constructing_protocols.insert(address);
            s.x[0] = address; });
        function("_objc_registerProtocol", [this](auto& s, auto&) {
            if (!s.x[0]) return;
            std::unique_lock lock(mutex);
            const auto value = protocol(s.x[0]);
            if (constructing_protocols.erase(s.x[0])) {
                publish_protocol_name(*value);
                return;
            }
            lock.unlock();
            diagnostic("objc_registerProtocol: protocol '" + value->name + "' was already registered!");
        });
        // The protocol under construction, or 0 (the additions are ignored otherwise, as objc4's).
        const auto constructing = [this](Address value) -> Protocol* {
            if (!value || !constructing_protocols.contains(value)) return nullptr;
            return protocols.at(value).get();
        };
        // void protocol_addMethodDescription(Protocol*, SEL, const char* types, BOOL required, BOOL instance)
        function("_protocol_addMethodDescription", [this, constructing](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1]) return;
            const auto name = text(m, s.x[1]), types = s.x[2] ? text(m, s.x[2]) : std::string();
            std::unique_lock lock(mutex);
            if (auto* value = constructing(s.x[0])) {
                value->methods[(s.x[3] & 0xff ? 0U : 2U) + (s.x[4] & 0xff ? 0U : 1U)].push_back({selector(name), 0, types, {}});
                return;
            }
            const auto owner = protocol(s.x[0]);
            lock.unlock();
            diagnostic("protocol_addMethodDescription: protocol '" + owner->name + "' is not under construction!");
        });
        function("_protocol_addProtocol", [this, constructing](auto& s, auto&) {
            if (!s.x[0] || !s.x[1]) return;
            std::unique_lock lock(mutex);
            auto* value = constructing(s.x[0]);
            if (!value) {
                const auto owner = protocol(s.x[0]);
                lock.unlock();
                diagnostic("protocol_addProtocol: modified protocol '" + owner->name + "' is not under construction!");
                return;
            }
            const auto addition = canonical_protocol(s.x[1]);
            if (constructing_protocols.contains(addition)) {
                const auto other = protocol(addition);
                lock.unlock();
                diagnostic("protocol_addProtocol: added protocol '" + other->name + "' is still under construction!");
                return;
            }
            if (std::find(value->protocols.begin(), value->protocols.end(), addition) == value->protocols.end()) value->protocols.push_back(addition); });
        // void protocol_addProperty(Protocol*, const char* name, const objc_property_attribute_t*, unsigned count,
        // BOOL required, BOOL instance): required properties only (optional ones are not kept, as objc4).
        function("_protocol_addProperty", [this, constructing](auto& s, auto& m) {
            if (!s.x[1] || !(s.x[4] & 0xff)) return;
            const auto name = text(m, s.x[1]);
            const auto attributes = encode_attributes(m, s.x[2], static_cast<std::uint32_t>(s.x[3]));
            std::lock_guard lock(mutex);
            auto* value = constructing(s.x[0]);
            if (!value) return;
            auto& list = value->properties[s.x[5] & 0xff ? 0 : 1];
            if (std::any_of(list.begin(), list.end(), [&](const ObjcPropertyInfo& entry) { return entry.name == name; })) return;
            const auto record = arena_allocate(16, 8);
            auto& memory = process.main_engine();
            memory.write64(record, string(name)); memory.write64(record + 8, string(attributes));
            ++property_records[record];
            list.push_back(ObjcPropertyInfo{name, attributes, record}); });
        // objc_property_t* protocol_copyPropertyList(Protocol*, unsigned*) and
        // protocol_copyPropertyList2(..., BOOL required, BOOL instance): the protocol's own
        // properties (optional ones: none).
        const auto property_list = [this](Address proto, bool required, bool instance) {
            std::vector<Address> values;
            if (!proto || !required) return values;
            std::lock_guard lock(mutex);
            for (const auto& property : protocol(proto)->properties[instance ? 0 : 1]) values.push_back(property.address);
            return values;
        };
        function("_protocol_copyPropertyList", [this, property_list](auto& s, auto& m) { s.x[0] = copy_words(property_list(s.x[0], true, true), s.x[1], m); });
        function("_protocol_copyPropertyList2", [this, property_list](auto& s, auto& m) {
            s.x[0] = copy_words(property_list(s.x[0], s.x[2] & 0xff, s.x[3] & 0xff), s.x[1], m); });
        // objc_property_t protocol_getProperty(Protocol*, const char* name, BOOL required, BOOL instance):
        // the protocol's, then its inherited protocols'.
        function("_protocol_getProperty", [this](auto& s, auto& m) {
            if (!s.x[0] || !s.x[1] || !(s.x[2] & 0xff)) { s.x[0] = 0; return; }
            const auto name = text(m, s.x[1]);
            const auto instance = (s.x[3] & 0xff) != 0;
            std::lock_guard lock(mutex);
            std::vector<Address> pending{canonical_protocol(s.x[0])}; std::set<Address> visited;
            while (!pending.empty()) {
                const auto current = protocols.at(pending.front()); pending.erase(pending.begin());
                if (!visited.insert(current->address).second) continue;
                for (const auto& property : current->properties[instance ? 0 : 1]) if (property.name == name) { s.x[0] = property.address; return; }
                pending.insert(pending.end(), current->protocols.begin(), current->protocols.end());
            }
            s.x[0] = 0; });
        const auto root = native_class("NSObject", 0, 8);
        add_native(root, "alloc", [this](auto& s, auto&) {
            if (default_alloc(s.x[0])) { s.x[0] = allocate(s.x[0]); return; }
            const auto imp = class_imp(object_class(s.x[0]), sel_alloc_zone);
            s.x[0] = invoke_imp(imp, {s.x[0], sel_alloc_zone, 0});
        }, true);
        // The zone is ignored, as Apple's runtime has done since zones were retired: every object comes
        // from the default allocator (NSDefaultMallocZone, malloc_default_zone or a custom zone alike).
        add_native(root, "allocWithZone:", [this](auto& s, auto&) { s.x[0] = allocate(s.x[0]); }, true, "@@:^v");
        add_native(root, "new", [alloc_init](auto& s, auto& m) { alloc_init(s, m); }, true);
        // +[NSObject initialize] does nothing; subclasses reach it through [super initialize].
        add_native(root, "initialize", [](auto&, auto&) {}, true, "v@:");
        add_native(root, "init", [](auto&, auto&) {}, false);
        // As Apple's, the root dealloc disposes: the memory is freed (inside the destruction, once
        // the dealloc returns).
        add_native(root, "dealloc", [this](auto& s, auto&) { destruct(s.x[0]); process.objects().dispose(s.x[0]); }, false, "v@:");
        add_native(root, "self", [](auto&, auto&) {}, false);
        add_native(root, "self", [](auto&, auto&) {}, true);
        add_native(root, "class", [this](auto& s, auto&) { s.x[0] = object_class(s.x[0]); }, false, "#@:");
        add_native(root, "class", [](auto&, auto&) {}, true, "#@:");
        add_native(root, "superclass", [this](auto& s, auto&) { std::lock_guard lock(mutex); s.x[0] = cls(s.x[0])->super; }, true, "#@:");
        add_native(root, "retain", [this](auto& s, auto&) { s.x[0] = root_retain(s.x[0]); }, false);
        add_native(root, "release", [this](auto& s, auto&) { root_release(s.x[0]); }, false, "v@:");
        add_native(root, "autorelease", [this](auto& s, auto&) { s.x[0] = queue_autorelease(s.x[0]); }, false);
        add_native(root, "retain", [](auto&, auto&) {}, true);
        add_native(root, "release", [](auto&, auto&) {}, true, "v@:");
        add_native(root, "autorelease", [](auto&, auto&) {}, true);
        add_native(root, "retainCount", [](auto& s, auto&) { s.x[0] = UINT64_MAX; }, true, "Q@:");
        add_native(root, "retainCount", [this](auto& s, auto&) { s.x[0] = root_retain_count(s.x[0]); }, false, "Q@:");
        add_native(root, "isEqual:", [](auto& s, auto&) { s.x[0] = s.x[0] == s.x[2]; }, false, "B@:@");
        add_native(root, "hash", [](auto&, auto&) {}, false, "Q@:");
        add_native(root, "instancesRespondToSelector:", [this](auto& s, auto&) { s.x[0] = responds_to(s.x[0], s.x[2]); }, true, "B@::");
        for (const bool meta : {false, true}) {
            // The instance methods respect a guest's -class override. The
            // class methods start at the metaclass, independent of +class.
            const auto start = [this, meta](Address receiver) {
                return meta ? object_class(receiver) : send_message(receiver, 0, sel_class, {}).x0;
            };
            add_native(root, "respondsToSelector:", [this, start](auto& s, auto&) {
                s.x[0] = responds_to(start(s.x[0]), s.x[2], s.x[0]);
            }, meta, "B@::");
            add_native(root, "isKindOfClass:", [this, start](auto& s, auto&) {
                s.x[0] = inherits_from(start(s.x[0]), s.x[2]);
            }, meta, "B@:#");
        }
        add_native(root, "conformsToProtocol:", [this](auto& s, auto&) { s.x[0] = conforms(object_class(s.x[0]), s.x[2]); }, false, "B@:@");
        add_native(root, "conformsToProtocol:", [this](auto& s, auto&) { s.x[0] = conforms(s.x[0], s.x[2]); }, true, "B@:@");
        // The rest of libobjc's NSObject: messaging and introspection helpers.
        // performSelector: sends the message, so a -forwardingTargetForSelector: target receives it.
        const auto perform = [this](auto& s, std::initializer_list<Address> arguments) {
            if (!s.x[2]) throw std::runtime_error("Objective-C performSelector: received a null selector");
            Address forwarded{};
            const auto imp = resolve(s.x[0], 0, s.x[2], process.calling_engine(), 0, &forwarded);
            CallRegs registers{};
            registers.x[0] = forwarded ? forwarded : s.x[0]; registers.x[1] = s.x[2];
            std::size_t index = 2;
            for (const auto value : arguments) registers.x[index++] = value;
            s.x[0] = call_imp(imp, registers).x0;
        };
        for (const bool class_method : {false, true}) {
            add_native(root, "performSelector:", [perform](auto& s, auto&) { perform(s, {}); }, class_method, "@@::");
            add_native(root, "performSelector:withObject:", [perform](auto& s, auto&) { perform(s, {s.x[3]}); }, class_method, "@@::@");
            add_native(root, "performSelector:withObject:withObject:", [perform](auto& s, auto&) { perform(s, {s.x[3], s.x[4]}); }, class_method, "@@::@@");
            // methodForSelector: is class_getMethodImplementation of the receiver's class
            // (_objc_msgForward for a message no method answers).
            add_native(root, "methodForSelector:", [this](auto& s, auto&) {
                if (!s.x[2]) throw std::runtime_error("Objective-C methodForSelector: received a null selector");
                s.x[0] = implementation_or_forward(object_class(s.x[0]), s.x[2]); }, class_method, "^?@::");
            add_native(root, "isMemberOfClass:", [this](auto& s, auto&) { s.x[0] = object_class(s.x[0]) == s.x[2]; }, class_method, "B@:#");
            add_native(root, "isProxy", [](auto& s, auto&) { s.x[0] = 0; }, class_method, "B@:");
            add_native(root, "zone", [](auto& s, auto&) { s.x[0] = 0; }, class_method, "^v@:");
            add_native(root, "doesNotRecognizeSelector:", [this](auto& s, auto& m) {
                throw std::runtime_error("unsupported Objective-C message " + message_name(s.x[0], object_class(s.x[0]), s.x[2], m) +
                    " (doesNotRecognizeSelector:)"); }, class_method, "v@::");
            add_native(root, "forwardingTargetForSelector:", [](auto& s, auto&) { s.x[0] = 0; }, class_method, "@@::");
        }
        add_native(root, "superclass", [this](auto& s, auto&) { s.x[0] = class_record(object_class(s.x[0])).super; }, false, "#@:");
        add_native(root, "instanceMethodForSelector:", [this](auto& s, auto&) {
            s.x[0] = implementation_or_forward(s.x[0], s.x[2]);
        }, true, "^?@::");
        add_native(root, "isSubclassOfClass:", [this](auto& s, auto&) { s.x[0] = inherits_from(s.x[0], s.x[2]); }, true, "B@:#");
        for (const auto name : {"resolveInstanceMethod:", "resolveClassMethod:"})
            add_native(root, name, [](auto& s, auto&) { s.x[0] = 0; }, true, "B@::");
        // -copy and -mutableCopy defer to the NSCopying methods a subclass implements.
        add_native(root, "copy", [this](auto& s, auto&) { s.x[0] = send_message(s.x[0], 0, selector("copyWithZone:"), {}).x0; }, false);
        add_native(root, "mutableCopy", [this](auto& s, auto&) { s.x[0] = send_message(s.x[0], 0, selector("mutableCopyWithZone:"), {}).x0; }, false);
        // Classes are their own copies (dictionary keys).
        add_native(root, "copy", [](auto&, auto&) {}, true);
        add_native(root, "copyWithZone:", [](auto&, auto&) {}, true, "@@:^v");
        for (const bool class_method : {false, true}) {
            add_native(root, "debugDescription", [this](auto& s, auto&) {
                const auto desc = selector("description");
                s.x[0] = class_responds(object_class(s.x[0]), desc) ? send_message(s.x[0], 0, desc, {}).x0 : 0;
            }, class_method);
        }
        root_is_deallocating = add_native(root, "_isDeallocating", [this](auto& s, auto&) {
            const auto view = s.x[0] && !immortal(s.x[0]) ? process.objects().peek(s.x[0]) : std::nullopt;
            s.x[0] = view && view->destroying ? 1 : 0;
        }, false, "B@:");
        add_native(root, "_isDeallocating", [](auto& s, auto&) { s.x[0] = 0; }, true, "B@:");
        root_try_retain = add_native(root, "_tryRetain", [this](auto& s, auto&) {
            s.x[0] = s.x[0] && (immortal(s.x[0]) || process.objects().try_retain(s.x[0])) ? 1 : 0;
        }, false, "B@:");
        add_native(root, "_tryRetain", [](auto& s, auto&) { s.x[0] = 1; }, true, "B@:");
        for (const auto* name : {"allowsWeakReference", "retainWeakReference"})
            add_native(root, name, [](auto& s, auto&) { s.x[0] = 1; }, true, "B@:");
        root_allows_weak = add_native(root, "allowsWeakReference", [this](auto& s, auto&) {
            const auto imp = class_imp(object_class(s.x[0]), sel_is_deallocating);
            s.x[0] = (invoke_imp(imp, {s.x[0], sel_is_deallocating}) & 0xff) ? 0 : 1;
        }, false, "B@:");
        root_retain_weak = add_native(root, "retainWeakReference", [this](auto& s, auto&) {
            const auto imp = class_imp(object_class(s.x[0]), sel_try_retain);
            s.x[0] = invoke_imp(imp, {s.x[0], sel_try_retain}) & 0xff;
        }, false, "B@:");
        for (const auto address : {root, cls(root)->meta})
            for (auto& pair : cls(address)->methods) pair.second.root_default = true;
        protocol_class = native_class("Protocol", root, 8);
        protocol_marker->meta = protocol_class;
        {
            // Canonical built-in <NSObject> protocol adopted by NSObject itself.
            std::lock_guard lock(mutex);
            const auto proto_addr = arena_allocate(96, 8);
            auto& memory = process.main_engine();
            memory.fill_bytes(proto_addr, 0, 96);
            const auto proto_name = string("NSObject");
            memory.write64(proto_addr, protocol_class);
            memory.write64(proto_addr + 8, proto_name);
            memory.write32(proto_addr + 64, 96);
            auto proto = std::make_shared<Protocol>();
            proto->address = proto_addr;
            proto->name = "NSObject";
            proto->name_address = proto_name;
            const auto signature = [this](const char* name, const char* types) {
                return ProtocolMethod{selector(name), 0, types, {}};
            };
            proto->methods[0] = {
                signature("isEqual:", "B24@0:8@16"), signature("hash", "Q16@0:8"), signature("superclass", "#16@0:8"),
                signature("class", "#16@0:8"), signature("self", "@16@0:8"), signature("performSelector:", "@24@0:8:16"),
                signature("performSelector:withObject:", "@32@0:8:16@24"),
                signature("performSelector:withObject:withObject:", "@40@0:8:16@24@32"),
                signature("isProxy", "B16@0:8"), signature("isKindOfClass:", "B24@0:8#16"),
                signature("isMemberOfClass:", "B24@0:8#16"), signature("conformsToProtocol:", "B24@0:8@16"),
                signature("respondsToSelector:", "B24@0:8:16"), signature("retain", "@16@0:8"),
                signature("release", "Vv16@0:8"), signature("autorelease", "@16@0:8"),
                signature("retainCount", "Q16@0:8"), signature("zone", "^{_NSZone=}16@0:8"),
                signature("description", "@16@0:8"),
            };
            proto->methods[2] = {signature("debugDescription", "@16@0:8")};
            protocols.emplace(proto_addr, proto);
            protocol_names.emplace("NSObject", proto_addr);
            add_protocol_alias(proto_addr, proto_addr);
            cls(root)->protocols.push_back(proto_addr);
        }
        add_native(protocol_class, "name", [this](auto& s, auto&) { std::lock_guard lock(mutex); s.x[0] = protocol(s.x[0])->name_address; }, false, "r*@:");
        add_native(protocol_class, "conformsTo:", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            s.x[0] = s.x[2] && protocol_conforms(canonical_protocol(s.x[0]), canonical_protocol(s.x[2])); }, false, "B@:@");
        add_native(protocol_class, "isEqual:", [this](auto& s, auto&) { std::lock_guard lock(mutex);
            s.x[0] = s.x[2] && protocol_aliases.contains(s.x[2]) && canonical_protocol(s.x[0]) == canonical_protocol(s.x[2]); }, false, "B@:@");
        install_tagged_pointers(root);
        install_blocks(root);
        install_swift_support();
    }
};

void ObjcRuntime::prepare_process_fork() {
    auto& runtime = *impl_;
    std::lock_guard lock(runtime.mutex);
    if (!runtime.process.can_fork_static_objc()) return;
    // Guest registers and writable sections can hold both Class and SEL
    // values. Compare their addresses and spellings in registration order,
    // independent of the host hash table's enumeration order.
    std::uint64_t identity = 14695981039346656037ULL;
    const auto mix = [&](std::uint64_t value) { identity = (identity ^ value) * 1099511628211ULL; };
    const auto name = [&](std::string_view spelling) {
        mix(spelling.size());
        for (const auto c : spelling) mix(static_cast<unsigned char>(c));
    };
    for (const auto& [address, value] : runtime.classes) {
        mix(address); mix(value->meta); mix(value->super.load()); mix(value->module);
        mix(value->name_address); name(value->name);
        // Guest code can keep Ivar and class_getImageName results across
        // fork. Materialize these in the same order before either process
        // begins allocating caches and other transient runtime storage.
        if (value->module) mix(runtime.image_name(value->module));
        for (const auto& ivar : value->ivars) {
            mix(runtime.ivar_descriptor(address, ivar));
            mix(ivar.offset_address); mix(ivar.offset);
            name(ivar.name); name(ivar.types);
        }
    }
    std::vector<std::pair<Address, std::string_view>> ordered;
    ordered.reserve(runtime.selectors.size());
    for (const auto& [spelling, address] : runtime.selectors) ordered.emplace_back(address, spelling);
    std::sort(ordered.begin(), ordered.end());
    for (const auto& [address, spelling] : ordered) { mix(address); name(spelling); }
    Impl::ForkLayout layout;
    layout.classes = runtime.classes.size();
    layout.selectors = runtime.selectors.size();
    layout.protocols = runtime.protocols.size();
    layout.images = runtime.images.size();
    layout.objects = runtime.process.objects().live_count(true);
    // libSystem can pull in the guest unwinder even for a pure Objective-C
    // executable. prepare_images records it too. It must not contribute any
    // Objective-C state or widen the set of valid IMPs and return addresses.
    const auto images = runtime.process.images();
    const auto only_unwinder = [&] {
        if (images.size() != 2) return false;
        const auto& library = images.back();
        const auto found = runtime.images.find(library.module_id);
        if (found == runtime.images.end() || library.module_id == images.front().module_id ||
            found->second.header != library.header || found->second.bundle || found->second.supplied ||
            !found->second.classes.empty() || !library.tls.empty()) return false;
        std::string_view filename = library.name;
        if (const auto slash = filename.find_last_of("/\\"); slash != filename.npos) filename.remove_prefix(slash + 1);
        return filename == "libunwind.dylib" && std::none_of(library.sections.begin(), library.sections.end(),
            [](const auto& section) {
                return section.segment == "__OBJC" || section.name.starts_with("__objc_") ||
                       section.name.starts_with("__swift");
            });
    };
    if (images.size() == runtime.images.size() && (images.size() == 1 || only_unwinder())) {
        const auto& image = images.front();
        const auto source = runtime.images.find(image.module_id);
        if (image.module_id && source != runtime.images.end() && image.header == source->second.header &&
            !image.code_ranges.empty() && !source->second.classes.empty() && !source->second.bundle && !source->second.supplied) {
            layout.module = image.module_id;
            layout.code = image.code_ranges;
            layout.next_method = layout.method_base = runtime.process.allocate_guest(Impl::arena_chunk);
            mix(layout.method_base);
            if (!runtime.process.has_image_named("libc++abi.dylib")) {
                layout.initializer_stub_address = runtime.install_initializer_stub();
                mix(layout.initializer_stub_address);
                mix(runtime.send);
            }
        }
    }
    layout.identity = identity;
    runtime.fork_layout = std::move(layout);
}

bool ObjcRuntime::capture_process_fork(ForkState& state, std::string* refusal,
                                       std::span<const std::uint64_t> parked) const {
    auto& runtime = *impl_;
    state = {};
    if (refusal) refusal->clear();
    const Impl::ForkRefusal refuse{refusal};
    // Called only with all other guest threads quiescent. The one
    // resumable initializer has no saved host call or driver frame.
    std::scoped_lock lock(runtime.mutex, runtime.weak_mutex, runtime.will_initialize_mutex);
    if (!runtime.future_classes.empty()) return refuse("unresolved future classes");
    if (!runtime.future_remaps.empty()) return refuse("remapped future classes");
    if (!runtime.fork_layout) {
        // A C client can still send messages to the preinstalled providers.
        // Never inherit a guest class's cache word without its runtime state.
        for (const auto& [address, value] : runtime.classes) {
            if (value->module) return refuse("guest class without a static layout " + std::to_string(address));
            if (value->disposable) return refuse("dynamic class without a static layout " + std::to_string(address));
        }
        return true;
    }
    const auto& layout = *runtime.fork_layout;
    if (!runtime.process.can_fork_static_objc()) return refuse("image linkage no longer static");
    if (!refuse.matches("class", layout.classes, runtime.classes.size()) ||
        !refuse.matches("selector", layout.selectors, runtime.selectors.size()) ||
        !refuse.matches("protocol", layout.protocols, runtime.protocols.size()) ||
        !refuse.matches("image", layout.images, runtime.images.size()) ||
        !refuse.matches("live object", layout.objects, runtime.process.objects().live_count(true))) return false;
    if (runtime.fork_runtime_changed) return refuse("unrecorded runtime mutation");
    if (!runtime.weak_targets.empty()) return refuse("live weak references");
    if (!runtime.will_initialize.empty()) return refuse("class initialization callbacks");
    if (!runtime.load_image_functions.empty()) return refuse("image load callbacks");
    if (!runtime.copy_fixups.empty()) return refuse("class copy fixups");
    if (!runtime.load_queues.empty()) return refuse("pending +load methods");
    if (runtime.get_class_hook) return refuse("class lookup hook");
    if (runtime.image_name_hook) return refuse("image name hook");
    if (runtime.lazy_namer_hook) return refuse("lazy class name hook");
    if (runtime.forward_handler) return refuse("guest forwarding handler");
    if (runtime.method_change_hook) return refuse("method change hook");
    if (runtime.mutation_handler) return refuse("enumeration mutation handler");
    if (runtime.uncaught_handler) return refuse("uncaught exception handler");
    if (runtime.exception_preprocessor) return refuse("exception preprocessor");
    if (runtime.exception_matcher) return refuse("exception matcher");
    for (const auto& [id, image] : runtime.images) {
        if (image.error) return refuse("failed initialization of image " + std::to_string(id));
        if (image.initializing) return refuse("initializing image " + std::to_string(id));
        if (!image.initialized) return refuse("uninitialized image " + std::to_string(id));
        if (image.supplied) return refuse("externally supplied image " + std::to_string(id));
        if (!image.stubs.empty()) return refuse("class stubs in image " + std::to_string(id));
    }
    state.layout = layout.identity;
    state.classes.reserve(layout.classes);
    for (const auto& [address, value] : runtime.classes) {
        std::lock_guard guard(value->initialize_mutex);
        if (value->disposable) return refuse("disposable class " + std::to_string(address));
        if (value->swift) return refuse("Swift class " + std::to_string(address));
        if (!value->registered) return refuse("unregistered class " + std::to_string(address));
        if (value->guest_initializer) {
            if (!runtime.capture_guest_initializer(*value, state, refuse, parked)) return false;
        } else if (value->initializing())
            return refuse("unresumable initialization of class " + std::to_string(address));
        if (value->state == Impl::Class::State::failed)
            return refuse("failed initialization of class " + std::to_string(address));
        state.classes.push_back(static_cast<std::uint8_t>((value->initialized ? 1 : 0) |
            (value->generation_pending ? 2 : 0)));
    }
    return runtime.capture_fork_methods(state, refuse);
}

void ObjcRuntime::restore_process_fork(const ForkState& state, bool multithreaded) {
    auto& runtime = *impl_;
    std::lock_guard lock(runtime.mutex);
    // Darwin discards ordinary @synchronized locks even when the caller
    // owned them recursively. No peer can still be waiting in this fresh
    // child. Drop any registration-time monitors before child handlers run.
    const auto reset_monitors = [&] {
        std::lock_guard guard(runtime.monitor_mutex);
        runtime.monitors.clear();
    };
    if (!runtime.fork_layout && !state.layout && state.classes.empty() && state.methods.empty() && !state.initializer)
        return reset_monitors();
    if (!runtime.fork_layout || state.layout != runtime.fork_layout->identity ||
        runtime.classes.size() != state.classes.size() || runtime.fork_runtime_changed ||
        runtime.selectors.size() != runtime.fork_layout->selectors)
        throw std::runtime_error("Objective-C class or selector layout changed across fork");
    auto& memory = runtime.process.main_engine();
    std::size_t index{};
    for (const auto& [address, value] : runtime.classes) {
        static_cast<void>(address);
        const auto flags = state.classes[index++];
        if (flags > 3 || (!(flags & 1) && value->initialized) || ((flags & 2) && !value->generation_pending))
            throw std::runtime_error("invalid Objective-C class state at fork");
    }
    runtime.restore_fork_methods(state);
    index = 0;
    for (const auto& [address, value] : runtime.classes) {
        const auto flags = state.classes[index++];
        if (!(flags & 2)) runtime.observe_class(*value);
        if ((flags & 1) && !value->metaclass) {
            value->state = Impl::Class::State::complete;
            value->initialized.store(true, std::memory_order_release);
        }
        // The parent populated its dispatch cache in a private engine
        // allocation. Its header arrived in __objc_data but the buckets
        // must never be dereferenced by the child. Providers are remapped
        // independently and were not part of the writable section copy.
        if (value->module && memory.read64(address + cache_check) == address && memory.read64(address + cache_word))
            memory.write64(address + cache_word, 0);
    }
    if (state.initializer) runtime.restore_guest_initializer(*state.initializer);
    runtime.multithreaded_child = multithreaded;
    for (auto& entry : runtime.images) entry.second.initialized = true;
    reset_monitors();
}

ObjcRuntime::ObjcRuntime(ProcessContext& process, IsaMode isa) : impl_(std::make_unique<Impl>(process, isa)) {
    process.objects().set_immediate_resolver([this](Address object, std::shared_ptr<ObjectPayload>* payload) {
        return impl_->tags.immediate(object, payload);
    });
    process.prepare_images = [this](auto images) { prepare_images(images); };
    process.rollback_images = [this](auto ids) { rollback_images(ids); };
    process.can_unload_bundle = [this](auto id) { return can_unload_bundle(id); };
    process.unload_bundle = [this](auto id) { unload_bundle(id); };
    process.initialize_image = [this](auto id) { initialize_image(id); };
    process.cleanup_objects = [this](auto& thread) { cleanup_thread(thread); };
    process.abandon_objc_initializer = [this](auto& thread) { impl_->abandon_initializer(thread); };
}
ObjcRuntime::~ObjcRuntime() {
    abandon_initializer();
    try { impl_->write_dump(); } catch (const std::exception&) {}
    impl_->process.prepare_images = {}; impl_->process.rollback_images = {};
    impl_->process.can_unload_bundle = {}; impl_->process.unload_bundle = {};
    impl_->process.initialize_image = {}; impl_->process.cleanup_objects = {};
    impl_->process.abandon_objc_initializer = {};
    impl_->process.objects().set_immediate_resolver({});
    impl_->process.objects().set_weak_clearer({});
    perf::retire_counter_source(perf::objc_send);   // its guest word goes away with the process
}
std::uint64_t ObjcRuntime::selector(std::string_view name) { return impl_->selector(name); }
void ObjcRuntime::install_tagged_class(std::uint32_t tag, Address cls, ObjectKind kind, TaggedDecoder decoder) {
    auto& tags = impl_->tags;
    if (!tags.enabled) return;
    if (tag >= tags.providers.size() || !cls || !decoder) throw std::invalid_argument("invalid framework tagged class");
    impl_->register_tagged_class(tag, cls, Impl::TagBinding::decoder);
    tags.providers[tags.slot_for_tag(tag)] = {cls, kind, decoder};
}
std::uint64_t ObjcRuntime::tagged_pointer(std::uint32_t tag, Address payload) const {
    const auto& tags = impl_->tags;
    if (!tags.enabled || tag >= tags.providers.size() || (payload >> 60)) return 0;
    const auto slot = tags.slot_for_tag(tag);
    const auto cls = tags.providers[slot].cls;
    if (!cls || tags.slots[slot].load(std::memory_order_acquire) != cls) return 0;
    return Impl::TaggedPointers::marker | ((payload << 3) ^ tags.obfuscator) | slot;
}
void ObjcRuntime::set_foundation_forward_handler(Address handler) {
    std::lock_guard lock(impl_->mutex);
    impl_->foundation_forward_handler = handler;
}
void ObjcRuntime::set_probe_messages(bool enabled) { impl_->probe_messages.store(enabled); }
std::vector<std::string> ObjcRuntime::probed_messages() const { std::lock_guard lock(impl_->mutex); return impl_->probed_order; }
std::string ObjcRuntime::dump_json() const { return impl_->dump_json(); }
std::uint64_t ObjcRuntime::find_class(std::string_view name) const { std::lock_guard lock(impl_->mutex);
    const auto found = impl_->class_name_entry(name); return found == impl_->names.end() ? 0 : found->second; }
std::uint64_t ObjcRuntime::register_native_class(std::string name, Address superclass, std::uint32_t size,
    const std::source_location& where) {
    registration_audit::Site site(where);  // the class symbols it publishes belong to the caller
    registration_audit::record_class(name, where);
    return impl_->native_class(std::move(name), superclass, size); }
std::uint64_t ObjcRuntime::register_native_class_in(Address storage, std::string name, Address superclass, std::uint32_t size,
    const std::source_location& where) {
    if (!storage || (storage & 15)) throw std::runtime_error("Objective-C class storage must be a 16-aligned guest address");
    registration_audit::Site site(where);
    registration_audit::record_class(name, where);
    return impl_->native_class(std::move(name), superclass, size, true, storage); }
void ObjcRuntime::publish_class(std::string_view name, Address cls, std::string_view library, const std::source_location& where) {
    registration_audit::Site site(where);
    auto& process = impl_->process;
    const auto metaclass = process.main_engine().read64(cls);
    for (const auto& [prefix, address] : {std::pair<std::string_view, Address>{"_OBJC_CLASS_$_", cls}, {"_OBJC_METACLASS_$_", metaclass}}) {
        std::string symbol(prefix);
        symbol += name;
        {
            const ProcessContext::RuntimeLookup lookup;   // the check must never bind a probe stub
            if (const auto bound = process.resolve(library, symbol); bound && bound->address == address) continue;
        }
        process.install_export(std::string(library), std::move(symbol), {address, ExportKind::data});
    }
}
std::uint64_t ObjcRuntime::add_native_method(Address cls, std::string name, transmute::GuestCallHandler handler, bool class_method, std::string types,
    const std::source_location& where) {
    registration_audit::Site site(where);
    if (registration_audit::enabled()) {
        std::string class_name;
        {
            std::lock_guard lock(impl_->mutex);
            class_name = impl_->cls(cls)->name;
        }
        registration_audit::record_method(class_name, name, class_method, where);
    }
    return impl_->add_native(cls, std::move(name), std::move(handler), class_method, std::move(types)); }
std::uint64_t ObjcRuntime::allocate(Address cls) { return impl_->allocate(cls); }
std::uint64_t ObjcRuntime::object_class(Address object) const { return impl_->object_class(object); }

// ---- host -> guest messaging ------------------------------------------------
// The same resolution as objc_msgSend (method cache included); native IMPs
// run their C++ handler directly, guest IMPs through EngineAdapter::call_regs.
std::uint64_t ObjcRuntime::lookup_imp(Address receiver, Address sel) {
    return impl_->resolve(receiver, 0, sel, impl_->process.calling_engine(), 0);
}
std::uint64_t ObjcRuntime::lookup_super_imp(Address receiver, Address cls, Address sel) {
    const auto start = impl_->class_record(cls).super.load();
    if (!start) throw std::runtime_error("Objective-C super message from a root class");
    return impl_->resolve(receiver, start, sel, impl_->process.calling_engine(), 0);
}
bool ObjcRuntime::responds(Address receiver, Address sel) const {
    if (!receiver) return false;
    return impl_->class_responds(impl_->object_class(receiver), sel);
}
bool ObjcRuntime::instances_respond(Address cls, Address sel) const {
    return impl_->class_responds(cls, sel);
}
void ObjcRuntime::throw_exception(transmute::CpuState& state, Address exception) {
    impl_->throw_exception(state, impl_->process.calling_engine(), exception);
}
std::uint64_t ObjcRuntime::cxx_runtime(std::string_view symbol) { return impl_->cxx_runtime(symbol); }
CallResult ObjcRuntime::send(Address receiver, Address sel, CallRegs registers) {
    return impl_->send_message(receiver, 0, sel, std::move(registers));
}
std::optional<CallResult> ObjcRuntime::send_if_responds(Address receiver, Address sel, CallRegs registers) {
    if (!responds(receiver, sel)) return std::nullopt;
    return impl_->send_message(receiver, 0, sel, std::move(registers));
}
CallResult ObjcRuntime::send_super(Address receiver, Address cls, Address sel, CallRegs registers) {
    if (!receiver) { CallResult zero{}; zero.complete = true; return zero; }
    const auto imp = lookup_super_imp(receiver, cls, sel);
    registers.x[0] = receiver; registers.x[1] = sel;
    return impl_->call_imp(imp, registers);
}
void ObjcRuntime::add_native_protocol(Address cls, std::string_view protocol) {
    if (protocol.empty()) throw std::runtime_error("Objective-C protocol name is empty");
    std::lock_guard lock(impl_->mutex);
    auto& names = impl_->cls(cls)->native_protocols;
    if (std::find(names.begin(), names.end(), protocol) == names.end()) names.emplace_back(protocol);
}
std::shared_ptr<ObjectPayload> ObjcRuntime::host_payload(Address object,
    const std::function<std::shared_ptr<ObjectPayload>()>& make) const {
    // Providers can probe guest literals before CoreFoundation adopts them.
    // Only creation requires an existing compatibility object.
    const auto& objects = impl_->process.objects();
    const auto record = make ? objects.require(object) : objects.find(object);
    if (!record) return {};
    std::lock_guard lock(impl_->payload_mutex);
    if (!record->payload && make) {
        record->payload = make();
        if (!record->payload) throw std::runtime_error("Objective-C host state factory returned null");
    }
    return record->payload;
}
bool ObjcRuntime::tracing() noexcept { return trace_filter().enabled; }
void ObjcRuntime::abandon_initializer() noexcept { impl_->abandon_initializer(impl_->main_initializer); }
void ObjcRuntime::cleanup_thread(ThreadContext& thread) {
    if (!thread.engine) throw std::runtime_error("Objective-C cleanup requires a thread engine");
    static_cast<void>(thread.engine->invoke_callback(impl_->cleanup, std::span<const Address>{}));
}
void ObjcRuntime::with_registration_pool(const std::function<void()>& install) {
    const auto thread = impl_->process.current_thread();
    // The guest may be entitled to its first empty-pool placeholder or
    // still have a return value to claim. Pool operations normally change
    // both, even if the installer throws. Never rewind allocated tokens.
    struct Restore {
        ThreadContext& thread;
        bool storage;
        Impl::ReturnSlot handoff;
        ~Restore() {
            thread.autorelease_storage = storage;
            Impl::return_slot() = std::move(handoff);
        }
    } restore{*thread, thread->autorelease_storage, Impl::return_slot()};
    impl_->with_autorelease_pool(std::cref(install));
}
void ObjcRuntime::prepare_images(std::span<const ImageRuntimeInfo> runtime_images) {
    std::vector<ObjcImageInfo> decoded;
    try { decoded = parse_objc_images(impl_->process, impl_->process.main_engine(), runtime_images); }
    catch (const FatalObjcMetadata& error) { impl_->fatal_error(error.what(), true); }
    std::vector<Address> added;
    try {
        std::lock_guard lock(impl_->mutex);
        for (std::size_t i = 0; i < decoded.size(); ++i) {
            const auto& image = decoded[i];
            if (impl_->images.contains(image.module_id)) continue;
            auto& transaction = impl_->images.try_emplace(image.module_id).first->second;
            transaction.header = runtime_images[i].header;
            transaction.begin = runtime_images[i].begin;
            transaction.end = runtime_images[i].end;
            transaction.bundle = runtime_images[i].bundle;
            added.push_back(image.module_id);
            for (const auto& entry : image.swift_stubs) {
                const auto* previous = impl_->swift_stub(entry.address);
                transaction.stubs.emplace(entry.address, Impl::Image::Stub{
                    entry.initializer, previous ? previous->target : 0});
            }
        }
        const auto fresh = [&](const ObjcImageInfo& image) { return std::find(added.begin(), added.end(), image.module_id) != added.end(); };
        // Canonicalize protocols by name, first definition wins: listed protocols in batch
        // order, then protocols that are only referenced.
        std::vector<std::pair<const ObjcProtocolInfo*, Address>> defined;
        for (const bool listed : {true, false}) for (const auto& image : decoded) {
            if (!fresh(image)) continue;
            auto& transaction = impl_->images.at(image.module_id);
            for (const auto& info : image.protocols) {
                if (info.listed != listed || impl_->protocol_aliases.contains(info.address)) continue;
                transaction.protocol_aliases.push_back(info.address);
                if (const auto found = impl_->protocol_names.find(info.name); found != impl_->protocol_names.end()) {
                    impl_->add_protocol_alias(info.address, found->second); continue;
                }
                auto value = std::make_shared<Impl::Protocol>();
                value->address = info.address; value->name = info.name; value->module = image.module_id;
                value->display_name = info.demangled_name.empty() ? swift_protocol_name(info.name) : info.demangled_name;
                value->name_address = impl_->string(value->display_name.empty() ? info.name : value->display_name);
                // Bind selectors in image declaration order, before fixing up
                // call sites. Each extended encoding travels with its method.
                const std::array lists{&info.instance_methods, &info.class_methods,
                                       &info.optional_instance_methods, &info.optional_class_methods};
                std::size_t next = 0;
                for (std::size_t list = 0; list < lists.size(); ++list) {
                    auto& target = value->methods[list];
                    target.reserve(lists[list]->size());
                    for (const auto& entry : *lists[list]) {
                        target.push_back({impl_->selector(entry.selector), entry.selector_slot, entry.types,
                                          next < info.extended_types.size() ? info.extended_types[next] : std::string{}});
                        ++next;
                    }
                }
                value->properties = {info.properties, info.class_properties};
                if (transaction.bundle) impl_->own_protocol(*value);
                for (const auto& list : value->properties) for (const auto& property : list) ++impl_->property_records[property.address];
                impl_->protocols.emplace(value->address, value);
                impl_->publish_protocol_name(*value);
                impl_->add_protocol_alias(info.address, value->address);
                if (transaction.bundle) impl_->add_protocol_alias(value->address, value->address);
                transaction.protocols.push_back(value->address); defined.emplace_back(&info, value->address);
            }
        }
        for (const auto& [info, address] : defined) {
            auto& parents = impl_->protocols.at(address)->protocols;
            for (const auto& entry : info->protocols) parents.push_back(impl_->canonical_protocol(entry.protocol));
        }
        // objc4 missingWeakSuperclass: a class without a superclass that is not
        // a root class had its superclass weak-linked and missing. It is
        // ignored, and so is every class that inherits from an ignored class.
        for (bool changed = true; changed;) {
            changed = false;
            for (const auto& image : decoded) {
                if (!fresh(image)) continue;
                for (const auto& info : image.classes) {
                    if (info.is_metaclass || impl_->ignored_classes.contains(info.address)) continue;
                    if ((!info.superclass && !info.root) || impl_->ignored_classes.contains(info.superclass)) {
                        impl_->ignored_classes.insert(info.address);
                        impl_->ignored_classes.insert(info.metaclass);
                        auto& transaction = impl_->images.at(image.module_id);
                        transaction.ignored.push_back(info.address);
                        transaction.ignored.push_back(info.metaclass);
                        changed = true;
                    }
                }
            }
        }
        const auto ignored = [&](Address address) { return impl_->ignored_classes.contains(address); };
        if (!impl_->future_classes.empty()) {
            std::set<Address> claimed;
            for (const auto& image : decoded)
                if (fresh(image)) impl_->claim_future_classes(image, impl_->images.at(image.module_id), claimed);
        }
        for (auto& image : decoded) {
            if (!fresh(image)) continue;
            auto& transaction = impl_->images.at(image.module_id);
            if (!impl_->future_remaps.empty()) impl_->complete_future_classes(image, transaction);
            // Break the superclass chain of skipped descendants as well as
            // their references. Rollback must restore the original topology.
            for (const auto& info : image.classes)
                if (!info.is_metaclass && info.superclass && ignored(info.address))
                    impl_->patch(transaction, info.address + 8, 0);
            for (const auto reference : image.class_references) {
                const auto source = impl_->process.main_engine().read64(reference);
                const auto target = ignored(source) ? 0 : impl_->remap_class(source);
                if (source != target) impl_->patch(transaction, reference, target);
            }
        }
        for (const auto& image : decoded) {
            if (!fresh(image)) continue;
            auto& transaction = impl_->images.at(image.module_id);
            for (const auto& info : image.classes) {
                if (ignored(info.address)) continue;
                if (impl_->classes.contains(info.address))
                    throw std::runtime_error("duplicate Objective-C class " + info.name);
                auto value = std::make_shared<Impl::Class>();
                value->address = info.address; value->meta = info.metaclass; value->super = info.superclass;
                value->name = info.name; value->name_address = info.name.empty() ? 0 : impl_->string(info.name); value->size = info.instance_size;
                value->instance_start = info.instance_start;
                value->metaclass = info.is_metaclass; value->module = image.module_id; value->ivars = info.ivars;
                value->properties = info.properties;
                value->swift = info.swift; value->swift_initializer = info.swift_initializer;
                value->swift_pending = info.swift_initializer != 0;
                value->forbids_associated_objects = info.forbids_associated_objects;
                value->flags_address = info.flags_address;
                transaction.classes.push_back(value->address);
                impl_->publish_class(value);
                // Duplicate class names across images keep the first registered class in `names` (as objc4 does).
                if (!value->metaclass && !value->name.empty()) {
                    if (const auto first = impl_->index_name(*value))
                        impl_->duplicate_class(value->name, first, value->address, runtime_images);
                }
                for (const auto& method : info.methods) { auto entry = impl_->make_method(method, &info);
                    value->methods[entry.selector] = entry; impl_->method_owners[entry.descriptor] = value->address; }
            }
        }
        // Non-fragile ivars: a class compiled against a smaller superclass
        // (ivars hidden in the superclass's @implementation, or a provider
        // class larger than the SDK's) has its ivars slid past the
        // superclass, superclasses first, as objc4's reconcileInstanceVariables.
        std::map<Address, Impl::Image*> fresh_classes;
        for (const auto& image : decoded) {
            if (!fresh(image)) continue;
            for (const auto& info : image.classes)
                if (!info.is_metaclass && !ignored(info.address)) fresh_classes.emplace(info.address, &impl_->images.at(image.module_id));
        }
        std::set<Address> reconciled;
        std::function<void(Address)> reconcile = [&](Address address) {
            const auto found = fresh_classes.find(address);
            if (found == fresh_classes.end() || !reconciled.insert(address).second) return;
            const auto value = impl_->cls(address);
            if (!value->super || value->swift_pending) return;
            reconcile(value->super);
            impl_->reconcile_layout(*value, *found->second);
        };
        for (const auto& [address, entry] : fresh_classes) reconcile(address);
        for (const auto& image : decoded) {
            if (std::find(added.begin(), added.end(), image.module_id) == added.end()) continue;
            auto& transaction = impl_->images.at(image.module_id);
            for (const auto& info : image.classes) {
                if (ignored(info.address)) continue;
                const auto value = impl_->cls(info.address); static_cast<void>(impl_->cls(value->meta));
                if (value->super) static_cast<void>(impl_->cls(value->super));
                if (!value->metaclass && !value->swift_pending) {
                    const auto meta = impl_->cls(value->meta);
                    if (!meta->metaclass || meta->name != value->name) throw std::runtime_error("Objective-C class has an invalid metaclass");
                    if (value->super && impl_->cls(value->super)->metaclass) throw std::runtime_error("Objective-C superclass is a metaclass");
                    const auto expected_super = value->super ? impl_->cls(value->super)->meta : value->address;
                    const auto expected_isa = value->super ? impl_->cls(impl_->cls(value->super)->meta)->meta : value->meta;
                    if (meta->super != expected_super || meta->meta != expected_isa)
                        throw std::runtime_error("Objective-C metaclass inheritance or isa of " + value->name + " is invalid" +
                            (meta->super != expected_super ? " (metaclass superclass is not " +
                                (value->super ? impl_->cls(value->super)->name : value->name) + "'s metaclass)" : " (isa is not the root metaclass)"));
                    std::set<Address> seen; auto parent = value->address;
                    while (parent) { if (!seen.insert(parent).second) throw std::runtime_error("cyclic Objective-C superclass metadata"); parent = impl_->cls(parent)->super; }
                    const auto start = value->instance_start;
                    // A root without an explicit isa and any ivar-free
                    // descendants may all have zero declared storage. Real
                    // allocations still reserve at least one word for the isa.
                    const bool empty_layout = !start && !value->size && value->ivars.empty();
                    if ((!empty_layout && value->size < 8) || (value->super && (value->size < impl_->cls(value->super)->size ||
                        start < impl_->cls(value->super)->size)))
                        throw std::runtime_error("Objective-C instance layout of " + value->name + " (start " +
                            std::to_string(start) + ", size " + std::to_string(value->size) +
                            ") overlaps its superclass" + (value->super ? " " + impl_->cls(value->super)->name + " (size " +
                            std::to_string(impl_->cls(value->super)->size) + ")" : std::string()) + " or isa");
                }
            }
            for (const auto& reference : image.selectors) {
                transaction.slots.push_back({reference.slot, impl_->process.main_engine().read64(reference.slot)});
                impl_->process.main_engine().write64(reference.slot, impl_->selector(reference.name));
            }
            // Protocol objects get the Protocol class as isa; every reference names the canonical object.
            const auto adopt = [&](const std::vector<ObjcProtocolReference>& references) {
                std::vector<Address> result;
                for (const auto& entry : references) {
                    const auto canonical = impl_->canonical_protocol(entry.protocol);
                    impl_->patch(transaction, entry.slot, canonical);
                    if (std::find(result.begin(), result.end(), canonical) == result.end()) result.push_back(canonical);
                }
                return result;
            };
            for (const auto& info : image.protocols) {
                impl_->patch(transaction, info.address, impl_->protocol_class);
                static_cast<void>(adopt(info.protocols));
            }
            static_cast<void>(adopt(image.protocol_references));
            for (const auto& info : image.classes) if (!ignored(info.address)) impl_->cls(info.address)->protocols = adopt(info.protocols);
            for (const auto& category : image.categories) {
                if (!category.target_class || ignored(category.target_class)) continue;   // objc4 drops categories of missing/ignored classes
                auto target = category.target_class;
                auto protocols = adopt(category.protocols);
                if (const auto* stub = impl_->swift_stub(target)) {
                    if (!stub->target) {
                        transaction.deferred_categories.push_back({category, std::move(protocols)});
                        continue;
                    }
                    target = stub->target;
                }
                impl_->attach_category(transaction, category, target, protocols);
                if (std::find(image.nonlazy_categories.begin(), image.nonlazy_categories.end(), category.address) != image.nonlazy_categories.end())
                    for (const auto& entry : category.class_methods) if (entry.selector == "load") transaction.loads.emplace_back(target, entry.implementation);
            }
            std::vector<std::pair<Address, Address>> class_loads;
            std::set<Address> loaded;
            const auto append_load = [&](auto&& self, Address address) -> void {
                const auto value = impl_->cls(address); if (value->super && value->module == impl_->cls(value->super)->module) self(self, value->super);
                if (!loaded.insert(address).second) return;
                if (std::find(image.nonlazy_classes.begin(), image.nonlazy_classes.end(), address) != image.nonlazy_classes.end())
                    for (const auto& metadata : image.classes) if (metadata.address == value->meta)
                        for (const auto& entry : metadata.methods) if (entry.selector == "load") class_loads.emplace_back(address, entry.implementation);
            };
            for (const auto address : image.nonlazy_classes) if (!ignored(address)) append_load(append_load, address);
            transaction.loads.insert(transaction.loads.begin(), class_loads.begin(), class_loads.end());
        }
        // Categories may have replaced cached IMPs of existing classes.
        impl_->flush_caches();
    } catch (...) { rollback_images(added); throw; }
    impl_->report_custom_methods();
}
bool ObjcRuntime::can_unload_bundle(Address id) const {
    // The loader excludes other guest threads and nested image operations.
    // Inspect only published runtime state. No resolution, +initialize,
    // reference counting or guest callbacks may run during this check.
    auto& rt = *impl_;
    std::lock_guard lock(rt.mutex);
    const auto found = rt.images.find(id);
    if (found == rt.images.end()) return false;
    const auto& image = found->second;
    if (!image.bundle || !image.initialized || image.initializing || image.error || !image.begin || image.end <= image.begin ||
        !image.stubs.empty() || !image.future_sources.empty() || !image.redirects.empty() || image.supplied ||
        !rt.load_queues.empty() || !rt.resolving_classrefs.empty()) return false;
    const auto inside = [&](Address address) { return address >= image.begin && address < image.end; };
    const auto& memory = static_cast<const transmute::GuestMemory&>(rt.process.main_engine());
    try {
        if (rt.process.objects().references_image(image.begin, image.end)) return false;
        const auto thread = rt.process.current_thread();
        if (thread->objc_initializing_depth || std::ranges::any_of(thread->unpooled_autoreleases, inside)) return false;
        for (const auto& pool : thread->autorelease_pools)
            if (std::ranges::any_of(pool.objects, inside)) return false;
        for (const auto& handler : thread->objc_exception_handlers)
            if (inside(handler.function) || inside(handler.context) || inside(handler.return_pc)) return false;
        if (inside(rt.forward_handler.value_or(0)) || inside(rt.foundation_forward_handler) || inside(rt.mutation_handler) ||
            inside(rt.get_class_hook) || inside(rt.image_name_hook) || inside(rt.lazy_namer_hook) || inside(rt.method_change_hook) ||
            inside(rt.uncaught_handler) || inside(rt.exception_preprocessor) || inside(rt.exception_matcher) ||
            inside(rt.previous_terminate) || inside(rt.ehtype_vptr)) return false;
        for (const auto& [name, address] : rt.cxx_found) if (inside(address)) return false;
        for (const auto& callback : rt.load_image_functions) if (inside(callback.function)) return false;
        for (const auto& [function, context] : rt.will_initialize) if (inside(function) || inside(context)) return false;
        for (const auto& handler : rt.copy_fixups) if (inside(handler.function) || handler.module == id) return false;
        for (const auto& slot : rt.tags.slots) if (inside(slot)) return false;
        for (const auto& provider : rt.tags.providers) if (inside(provider.cls)) return false;
        for (const auto& [slot, target] : rt.weak_targets)
            if (inside(slot) || inside(target.object) || inside(target.external_retain)) return false;
        for (const auto& [owner, monitor] : rt.monitors) if (inside(owner) && monitor->depth) return false;

        // Never retire another image's metadata or leave a pending rollback
        // that could restore an address from this one after it is unmapped.
        for (const auto& slot : image.slots) if (!inside(slot.slot)) return false;
        for (const auto alias : image.protocol_aliases) if (!inside(alias)) return false;
        for (const auto& [other_id, other] : rt.images) {
            if (other_id == id) continue;
            if (other.initializing || (other.supplied && other.supplied->owner_module == id)) return false;
            for (const auto& slot : other.slots)
                if (inside(slot.slot) || (slot.width == 8 && inside(slot.original))) return false;
            for (const auto& link : other.redirects)
                if (inside(link.owner->address) || inside(link.previous) || inside(link.replacement)) return false;
            for (const auto& [address, stub] : other.stubs)
                if (inside(address) || inside(stub.initializer) || inside(stub.target)) return false;
            for (const auto& change : other.replaced) if (inside(change.owner)) return false;
            for (const auto& pair : other.adopted) if (inside(pair.first) || inside(pair.second)) return false;
            for (const auto& pair : other.attached_properties) if (inside(pair.first) || inside(pair.second)) return false;
            for (const auto alias : other.protocol_aliases) if (inside(alias)) return false;
        }
        // A category can be detached only while its full replacement chain
        // is on top. A later category may be holding our Method in reserve.
        std::map<std::pair<Address, Address>, Address> visible;
        std::set<Address> detached;
        for (auto it = image.replaced.rbegin(); it != image.replaced.rend(); ++it) {
            const auto owner = rt.classes.find(it->owner);
            if (owner == rt.classes.end()) return false;
            const auto current = owner->second->methods.find(it->selector);
            if (current == owner->second->methods.end()) return false;
            auto& top = visible.try_emplace(std::pair{it->owner, it->selector}, current->second.descriptor).first->second;
            if (top != it->descriptor) return false;
            top = it->previous ? it->previous->descriptor : 0;
            detached.insert(it->descriptor);
        }
        const auto method_references_image = [&](Address descriptor) {
            return inside(descriptor) || inside(memory.read64(descriptor)) || inside(memory.read64(descriptor + 8)) ||
                   inside(memory.read64(descriptor + 16));
        };
        const auto property_references_image = [&](const ObjcPropertyInfo& property) {
            return inside(property.address) || inside(memory.read64(property.address)) || inside(memory.read64(property.address + 8));
        };
        for (const auto& [address, value] : rt.classes) {
            if (value->initializing()) return false;
            if (value->module == id) {
                if (!inside(address) || value->swift || rt.metaclass_borrowers.contains(address)) return false;
                continue;
            }
            if (inside(address) || inside(value->meta) || inside(value->super) || inside(value->flags_address) ||
                inside(value->swift_initializer) || inside(memory.read64(address)) || inside(memory.read64(address + 8)) ||
                inside(memory.read64(address + 32) & class_data_pointer_mask) || inside(rt.ivar_layout(*value, false, memory)) ||
                inside(rt.ivar_layout(*value, true, memory))) return false;
            // An inherited or swizzled IMP may still be cached even after
            // its Method changed. Rollback must be able to withdraw the
            // published word on every surviving class before code vanishes.
            if (const auto published = Impl::published_cache(memory, address)) {
                const auto region = memory.query_region(address + cache_word);
                if (!value->cache_buckets || (published & cache_buckets_mask) != value->cache_buckets ||
                    !region || !region->writable) return false;
            }
            for (const auto& [sel, method] : value->methods)
                if (!detached.contains(method.descriptor) &&
                    (inside(method.implementation) || method_references_image(method.descriptor))) return false;
            for (const auto descriptor : value->shadowed_methods)
                if (!detached.contains(descriptor) && method_references_image(descriptor)) return false;
            for (const auto& ivar : value->ivars) if (inside(ivar.offset_address)) return false;
            for (const auto& property : value->properties)
                if (property_references_image(property) &&
                    std::ranges::find(image.attached_properties, std::pair{address, property.address}) == image.attached_properties.end())
                    return false;
        }
        for (const auto& [address, protocol] : rt.protocols) {
            if (inside(address) || std::ranges::any_of(protocol->protocols, inside)) return false;
            for (const auto& list : protocol->properties)
                if (std::ranges::any_of(list, property_references_image)) return false;
            for (const auto& list : protocol->methods) for (const auto& method : list) {
                if (protocol->module == id) static_cast<void>(rt.protocol_selector(method, memory));
                else if (inside(method.selector_slot)) return false;
            }
        }
    } catch (const std::exception&) {
        // A guest may have made one of its records unreadable. Keep the
        // image mapped if a reference cannot be ruled out.
        return false;
    }
    return true;
}

void ObjcRuntime::unload_bundle(Address id) {
    if (!can_unload_bundle(id)) throw std::runtime_error("Objective-C bundle is still in use");
    {
        std::lock_guard lock(impl_->mutex);
        auto& image = impl_->images.at(id);
        // Only a successful unload promotes these records to process
        // lifetime. A failed dlopen must still remove its protocols entirely.
        for (const auto address : image.protocols) {
            auto& protocol = *impl_->protocols.at(address);
            for (auto& list : protocol.methods) for (auto& method : list) {
                method.selector = impl_->protocol_selector(method, impl_->process.main_engine());
                method.selector_slot = 0;
            }
            protocol.module = 0;
        }
        image.protocols.clear();
        std::erase_if(impl_->monitors, [&](const auto& entry) { return entry.first >= image.begin && entry.first < image.end; });
        auto& slot = Impl::return_slot();
        if (slot.caller >= image.begin && slot.caller < image.end) slot = {};
    }
    rollback_images(std::span(&id, 1));
}

void ObjcRuntime::rollback_images(std::span<const Address> ids) {
    std::unique_lock lock(impl_->mutex);
    // Supplied class lists borrow their defining module's static records.
    // Retire them first, while their owner is still available.
    std::vector<Address> retiring(ids.begin(), ids.end()), cleared;
    std::vector<ProcessContext::RuntimeStorage> retired_storage;
    for (const auto& [id, image] : impl_->images)
        if (image.supplied && std::find(ids.begin(), ids.end(), image.supplied->owner_module) != ids.end())
            retiring.push_back(id);
    impl_->flush_caches();
    std::exception_ptr failure;
    for (auto index = retiring.rbegin(); index != retiring.rend(); ++index) {
        const auto found = impl_->images.find(*index); if (found == impl_->images.end()) continue;
        auto& image = found->second;
        // Restore a surviving subclass's original parent before retiring
        // the replacement. Keep any extra padding and slid offsets so that
        // objects allocated while the replacement was active still fit.
        for (auto it = image.redirects.rbegin(); it != image.redirects.rend(); ++it) {
            auto& owner = *it->owner;
            if (impl_->class_table.find(owner.address) != &owner || owner.super != it->replacement) continue;
            image.slots.push_back({owner.address + 8, it->previous});
            owner.super = it->previous;
        }
        for (auto it = image.replaced.rbegin(); it != image.replaced.rend(); ++it) {
            const auto owner = it->owner, sel = it->selector;
            const auto& previous = it->previous;
            const auto target = impl_->cls(owner);
            const auto current = target->methods.find(sel);
            if (current != target->methods.end()) impl_->method_owners.erase(current->second.descriptor);
            if (previous) {
                std::erase(target->shadowed_methods, previous->descriptor);
                // A caller may have changed the hidden IMP through its Method.
                auto restored = *previous;
                restored.implementation = impl_->process.main_engine().read64(restored.descriptor + 16);
                target->methods[sel] = restored;
            } else target->methods.erase(sel);
        }
        for (auto it = image.adopted.rbegin(); it != image.adopted.rend(); ++it) {
            const auto owner = impl_->classes.find(it->first); if (owner == impl_->classes.end()) continue;
            auto& list = owner->second->protocols;
            if (const auto position = std::find(list.rbegin(), list.rend(), it->second); position != list.rend())
                list.erase(std::next(position).base());
        }
        for (auto it = image.attached_properties.rbegin(); it != image.attached_properties.rend(); ++it) {
            impl_->forget_property(it->second);
            const auto owner = impl_->classes.find(it->first); if (owner == impl_->classes.end()) continue;
            auto& list = owner->second->properties;
            std::erase_if(list, [&](const ObjcPropertyInfo& property) { return property.address == it->second; });
        }
        std::erase_if(impl_->copy_fixups, [&](const auto& handler) { return handler.module == *index; });
        for (const auto source : image.future_sources) impl_->future_remaps.erase(source);
        for (const auto address : image.ignored) impl_->ignored_classes.erase(address);
        for (const auto address : image.protocol_aliases) impl_->remove_protocol_alias(address);
        for (const auto address : image.protocols) {
            if (image.bundle) impl_->remove_protocol_alias(address);
            for (const auto& list : impl_->protocols.at(address)->properties)
                for (const auto& property : list) impl_->forget_property(property.address);
            const auto& value = *impl_->protocols.at(address);
            impl_->protocol_names.erase(value.name);
            const auto alias = impl_->protocol_names.find(value.display_name);
            if (alias != impl_->protocol_names.end() && alias->second == address) impl_->protocol_names.erase(alias);
            impl_->protocols.erase(address);
        }
        for (auto slot_it = image.slots.rbegin(); slot_it != image.slots.rend(); ++slot_it) {
            const auto [slot, value, width] = *slot_it;
            auto& memory = impl_->process.main_engine();
            std::vector<transmute::GuestMemory::RegionInfo> changed;
            try {
                auto cursor = slot;
                while (cursor - slot < width) {
                    const auto region = memory.query_region(cursor);
                    if (!region || cursor < region->base || cursor - region->base >= region->size)
                        throw std::runtime_error("Objective-C rollback metadata memory is unavailable");
                    if (!region->writable) { changed.push_back(*region); memory.set_memory_access(region->base, true, true, region->executable); }
                    const auto count = std::min<std::uint64_t>(width - (cursor - slot), region->size - (cursor - region->base));
                    cursor += count;
                }
                if (width == 4) memory.write32(slot, static_cast<std::uint32_t>(value));
                else memory.write64(slot, value);
            } catch (...) { if (!failure) failure = std::current_exception(); }
            for (const auto& region : changed) {
                try { memory.set_memory_access(region.base, region.readable, region.writable, region.executable); }
                catch (...) { if (!failure) failure = std::current_exception(); }
            }
        }
        // A runtime duplicate may borrow a metaclass from this image.
        // Remove it before another definition can take over the same name.
        for (const auto address : image.classes) {
            const auto borrowers = impl_->metaclass_borrowers.find(address);
            if (borrowers == impl_->metaclass_borrowers.end()) continue;
            const auto copies = borrowers->second;
            for (const auto copy : copies) {
                if (auto storage = impl_->retire_class(copy)) retired_storage.push_back(std::move(storage));
                cleared.push_back(copy);
            }
        }
        for (const auto address : image.classes) {
            if (!impl_->classes.contains(address)) continue;
            if (auto storage = impl_->retire_class(address)) retired_storage.push_back(std::move(storage));
            cleared.push_back(address);
        }
        impl_->image_names.erase(*index);
        impl_->images.erase(found);
    }
    impl_->image_changed.notify_all();
    lock.unlock();
    for (const auto address : cleared) {
        try { impl_->process.objects().clear_untracked_references(address); }
        catch (...) { if (!failure) failure = std::current_exception(); }
    }
    if (failure) std::rethrow_exception(failure);
    impl_->report_custom_methods();
}
void ObjcRuntime::initialize_image(Address id) {
    const auto owner = std::this_thread::get_id();
    std::vector<Impl::ImageCallback> load_image_functions;
    std::shared_ptr<Impl::SuppliedImage> supplied;
    bool has_loads{};
    {
        std::unique_lock lock(impl_->mutex);
        impl_->image_changed.wait(lock, [&] {
            const auto found = impl_->images.find(id);
            return found == impl_->images.end() || !found->second.initializing || found->second.owner == owner;
        });
        const auto found = impl_->images.find(id);
        if (found == impl_->images.end()) return;
        auto& image = found->second;
        if (image.error) std::rethrow_exception(image.error);
        if (image.initialized || image.initializing) return;
        load_image_functions = impl_->load_image_functions;
        supplied = image.supplied;
        has_loads = !image.loads.empty();
        image.initializing = true;
        image.owner = owner;
    }
    bool driving_queue{};
    const auto finish = [&](std::exception_ptr failure) {
        std::lock_guard lock(impl_->mutex);
        const auto complete = [&](Address module) {
            const auto found = impl_->images.find(module);
            if (found == impl_->images.end()) return; // A nested load rolled back.
            auto& image = found->second;
            image.error = failure;
            image.initialized = !failure;
            image.initializing = false;
        };
        complete(id);
        if (driving_queue) {
            for (const auto module : impl_->load_queues.at(owner)) complete(module);
            impl_->load_queues.erase(owner);
        }
        impl_->image_changed.notify_all();
    };
    try {
        // objc_addLoadImageFunc's functions see the image before its +load methods run.
        if (supplied) {
            for (const auto callback : load_image_functions) impl_->notify_image(callback, supplied->info);
        } else if (!load_image_functions.empty())
            for (const auto& info : impl_->process.images())
                if (info.module_id == id && info.header) {
                    for (const auto callback : load_image_functions) impl_->notify_image(callback, info);
                    break;
                }
        if (has_loads) {
            {
                std::lock_guard lock(impl_->mutex);
                driving_queue = impl_->load_queues.try_emplace(owner).second;
                if (!driving_queue) {
                    impl_->load_queues.at(owner).push_back(id);
                    return;
                }
            }
            const auto load = selector("load");
            auto module = id;
            std::size_t next{};
            for (;;) {
                std::vector<std::pair<Address, Address>> loads;
                {
                    std::lock_guard lock(impl_->mutex);
                    const auto found = impl_->images.find(module);
                    if (found != impl_->images.end()) loads = found->second.loads;
                }
                if (!loads.empty()) impl_->with_autorelease_pool([&] {
                    for (const auto& [receiver, imp] : loads) {
                        const std::array<Address, 2> args{receiver, load};
                        static_cast<void>(impl_->process.calling_engine().invoke_callback(imp, args));
                    }
                });
                std::lock_guard lock(impl_->mutex);
                const auto& pending = impl_->load_queues.at(owner);
                if (next == pending.size()) break;
                module = pending[next++];
            }
        }
        finish(nullptr);
    } catch (...) {
        finish(std::current_exception());
        throw;
    }
}
} // namespace alchemy
