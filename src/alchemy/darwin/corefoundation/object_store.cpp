#include "alchemy/object_store.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/objc_isa.hpp"
#include "alchemy/perf.hpp"
#include "alchemy/process_context.hpp"

// Only the alchemy-fx prelude substitutes FxEngine for ReferenceEngine.
#if defined(ReferenceEngine)
#include "fx/host/guard.hpp"
#endif

#include <algorithm>
#include <limits>
#include <stdexcept>

namespace alchemy {
namespace {
std::uint64_t packed_for(const ObjectRecord& record, std::uint64_t cls, bool requested, bool has_cxx_dtor) {
    if (!requested || record.kind != ObjectKind::instance || record.immortal || record.forward_retain ||
        (record.address & 7) || !objc_isa::can_encode(cls)) return 0;
    auto word = objc_isa::magic_value | cls;
    if (has_cxx_dtor) word |= objc_isa::cxx_dtor;
    if (record.weakly_referenced) word |= objc_isa::weak;
    if (record.has_associations) word |= objc_isa::associated;
    const auto count = record.references.load(std::memory_order_relaxed);
    const auto spilled = record.packed_word ? count - (record.packed_word >> objc_isa::rc_shift) : 0;
    return objc_isa::with_count(word, count, spilled);
}
} // namespace

ObjectStore::ObjectStore(ProcessContext& process) : process_(process) {}
ObjectStore::~ObjectStore() = default;

ObjectStore::Shard& ObjectStore::shard(std::uint64_t address) const noexcept {
    // Objects are at least 16-byte aligned; mix the remaining bits (Fibonacci hashing).
    return shards_[static_cast<std::size_t>(((address >> 4) * 0x9e3779b97f4a7c15ULL) >> 58)];
}

void ObjectStore::release_memory(std::uint64_t address, bool heap) {
    if (heap) engine_heap_release(process_.main_engine(), address);
    else process_.release_guest(address);
}

// FX dispatch reads the word directly, without taking the object shard.
// Guard the atomic access itself against an unmapped or protected guest page.
// The reference engine serializes whole-word accesses under its address-space
// lock and does not map guest addresses at the same host addresses.
std::uint64_t ObjectStore::load_isa(std::uint64_t address) const {
#if defined(ReferenceEngine)
    if (!(address & 7)) {
        std::uint64_t value{};
        if (!transmute::fx::host::call_guarded_memory([&] {
            std::atomic_ref word(*reinterpret_cast<std::uint64_t*>(address));
            value = word.load(std::memory_order_acquire);
        })) throw std::runtime_error("cannot read Objective-C isa");
        return value;
    }
#endif
    return process_.main_engine().read64(address);
}

bool ObjectStore::write_isa(std::uint64_t address, std::uint64_t word, std::optional<std::uint64_t> expected) {
#if defined(ReferenceEngine)
    if (!(address & 7)) {
        bool written = true;
        if (!transmute::fx::host::call_guarded_memory([&] {
            std::atomic_ref target(*reinterpret_cast<std::uint64_t*>(address));
            if (expected) written = target.compare_exchange_strong(*expected, word, std::memory_order_release,
                                                                   std::memory_order_relaxed);
            else target.store(word, std::memory_order_release);
        })) throw std::runtime_error("cannot write Objective-C isa");
        return written;
    }
#endif
    auto& memory = process_.main_engine();
    if (expected && memory.read64(address) != *expected) return false;
    memory.write64(address, word);
    return true;
}

void ObjectStore::update_packed(ObjectRecord& record, std::uint64_t word) {
    // Guest code can write a raw isa directly. Never replace that class with
    // stale bits on the next retain, weak registration or association.
    if (record.packed_word && record.packed_word != word)
        record.packed_word = write_isa(record.address, word, record.packed_word) ? word : 0;
}

void ObjectStore::set_references(ObjectRecord& record, std::uint64_t count) {
    if (const auto word = record.packed_word) {
        const auto spilled = record.references.load(std::memory_order_relaxed) - (word >> objc_isa::rc_shift);
        update_packed(record, objc_isa::with_count(word, count, spilled));
    }
    record.references = count;
}

std::uint64_t ObjectStore::create(std::uint64_t size, std::uint64_t class_address,
    ObjectKind kind, std::shared_ptr<ObjectPayload> payload,
    std::function<void(std::uint64_t)> destroy, bool immortal, bool packed_isa, bool has_cxx_dtor) {
    size = std::max<std::uint64_t>(size, 8);
    // Engine heap blocks are zero-filled like a fresh guest mapping, without
    // one mapping (and one guard gap) per object.
    const auto heap = engine_heap_allocate(process_.main_engine(), size, 16);
    const auto address = heap ? *heap : process_.allocate_guest(size);
    try {
        auto record = std::make_shared<ObjectRecord>();
        record->address = address;
        record->size = size;
        record->class_address = class_address;
        record->kind = kind;
        record->payload = std::move(payload);
        record->destroy = std::move(destroy);
        record->immortal = immortal;
        record->heap_memory = heap.has_value();
        record->packed_word = packed_for(*record, class_address, packed_isa, has_cxx_dtor);
        write_isa(address, record->packed_word ? record->packed_word : class_address);
        auto& part = shard(address);
        std::lock_guard lock(part.mutex);
        part.objects.emplace(address, std::move(record));
    } catch (...) { release_memory(address, heap.has_value()); throw; }
    perf::add(perf::objc_alloc);
    return address;
}

void ObjectStore::adopt(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
    ObjectKind kind, std::shared_ptr<ObjectPayload> payload, bool immortal) {
    if (address == 0 || size < 8) throw std::runtime_error("invalid adopted compatibility object");
    auto record = std::make_shared<ObjectRecord>();
    record->address = address;
    record->size = size;
    record->class_address = class_address;
    record->kind = kind;
    record->payload = std::move(payload);
    record->immortal = immortal;
    record->owned_memory = false;
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto [position, inserted] = part.objects.try_emplace(address, record);
    if (!inserted && (position->second->kind != kind || position->second->class_address != class_address))
        throw std::runtime_error("conflicting adopted compatibility object");
}

void ObjectStore::adopt_malloc(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
    std::uint64_t guest_free, std::function<void(std::uint64_t)> destroy) {
    if (!address || size < 8 || !class_address || !guest_free || !destroy)
        throw std::runtime_error("invalid malloc-backed compatibility object");
    auto record = std::make_shared<ObjectRecord>();
    record->address = address;
    record->size = size;
    record->class_address = class_address;
    record->destroy = std::move(destroy);
    record->guest_free = guest_free;
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto [position, inserted] = part.objects.try_emplace(address, record);
    if (!inserted && (position->second->guest_free != guest_free || position->second->class_address != class_address))
        throw std::runtime_error("conflicting malloc-backed compatibility object");
}

std::shared_ptr<ObjectRecord> ObjectStore::begin_in_place(std::uint64_t address, std::uint64_t size,
    std::uint64_t class_address, std::uint64_t guest_free, std::function<void(std::uint64_t)> destroy,
    bool packed_isa, bool has_cxx_dtor) {
    if (!address || size < 8 || !class_address || !destroy)
        throw std::runtime_error("invalid caller-provided Objective-C storage");
    auto record = std::make_shared<ObjectRecord>();
    record->address = address;
    record->size = size;
    record->class_address = class_address;
    record->destroy = std::move(destroy);
    record->in_place = true;
    record->owned_memory = guest_free != 0;
    record->guest_free = guest_free;
    record->packed_word = packed_for(*record, class_address, packed_isa, has_cxx_dtor);
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto [position, inserted] = part.objects.try_emplace(address, record);
    if (!inserted) return {};
    try { write_isa(address, record->packed_word ? record->packed_word : class_address); }
    catch (...) { part.objects.erase(position); throw; }
    return record;
}

std::uint64_t ObjectStore::change_class(const std::shared_ptr<ObjectRecord>& record, std::uint64_t replacement,
                                        bool packed_isa, bool has_cxx_dtor) {
    if (!record || !replacement) throw std::runtime_error("invalid Objective-C class change");
    auto& part = shard(record->address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(record->address);
    if (found == part.objects.end() || found->second != record)
        throw std::runtime_error("class change on a retired Objective-C object");
    const auto old = load_isa(record->address);
    const auto packed = packed_for(*record, replacement, packed_isa && (!old || old == record->packed_word), has_cxx_dtor);
    if (!write_isa(record->address, packed ? packed : replacement, old))
        throw std::runtime_error("isa modified during Objective-C class change");
    record->packed_word = packed;
    record->class_address = replacement;
    return objc_isa::decode(old);
}

void ObjectStore::cancel_in_place(const std::shared_ptr<ObjectRecord>& record) {
    // Preserve caller storage even when the failed construction used malloc.
    // finish checks identity in case a callback already retired the record.
    if (record && record->in_place) finish(record, true);
}

void ObjectStore::set_immediate_resolver(ImmediateResolver resolver) { immediate_ = std::move(resolver); }

std::shared_ptr<ObjectRecord> ObjectStore::find(std::uint64_t address) const {
    perf::add(perf::objc_store_lookups);
    if ((address >> 63) && immediate_) {
        std::shared_ptr<ObjectPayload> payload;
        if (const auto view = immediate_(address, &payload)) {
            auto record = std::make_shared<ObjectRecord>();
            record->address = address;
            record->class_address = view->class_address;
            record->kind = view->kind;
            record->payload = std::move(payload);
            record->immortal = true;
            record->owned_memory = false;
            return record;
        }
    }
    const auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    return found == part.objects.end() ? nullptr : found->second;
}

std::shared_ptr<ObjectRecord> ObjectStore::require(std::uint64_t address) const {
    auto record = find(address);
    if (!record) throw std::runtime_error("invalid or destroyed compatibility object");
    return record;
}

std::optional<ObjectStore::View> ObjectStore::peek(std::uint64_t address, std::uint64_t* isa) const {
    perf::add(perf::objc_store_lookups);
    if (isa) *isa = 0;
    if ((address >> 63) && immediate_) {
        if (const auto view = immediate_(address, nullptr)) return view;
    }
    const auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    if (found == part.objects.end()) return std::nullopt;
    const auto& record = *found->second;
    if (isa && record.kind == ObjectKind::instance) *isa = load_isa(address);
    return View{record.class_address.load(std::memory_order_relaxed), record.kind, record.immortal, record.destroying.load()};
}

void ObjectStore::adopt_forwarding(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
    std::function<void(std::uint64_t)> retain, std::function<bool(std::uint64_t)> release,
    ObjectKind kind, std::shared_ptr<ObjectPayload> payload, std::function<void(std::uint64_t)> destroy) {
    if (address == 0 || size < 8 || !retain || !release) throw std::runtime_error("invalid forwarding compatibility object");
    auto record = std::make_shared<ObjectRecord>();
    record->address = address;
    record->size = size;
    record->class_address = class_address;
    record->kind = kind;
    record->payload = std::move(payload);
    record->destroy = std::move(destroy);
    record->owned_memory = false;
    record->forward_retain = std::move(retain);
    record->forward_release = std::move(release);
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    part.objects.insert_or_assign(address, std::move(record));
}

std::uint64_t ObjectStore::retain(std::uint64_t address) {
    if (!retain_if_present(address)) throw std::runtime_error("retain of an invalid compatibility object");
    return address;
}

bool ObjectStore::retain_if_present(std::uint64_t address) {
    if (address == 0) return true;
    if ((address >> 63) && immediate_ && immediate_(address, nullptr)) return true;
    perf::add(perf::objc_store_lookups);
    auto& part = shard(address);
    std::unique_lock lock(part.mutex);
    const auto found = part.objects.find(address);
    if (found == part.objects.end()) return false;
    auto& record = *found->second;
    if (record.immortal) return true;
    if (record.forward_retain) {
        const auto hook = record.forward_retain;
        lock.unlock();
        hook(address);
        return true;
    }
    // A retain during the object's own destruction (Swift's -dealloc thunk retains self before its deinit
    // consumes it) changes nothing, as objc4's rootRetain answers for a deallocating object.
    if (record.destroying) return true;
    if (record.references == 0) throw std::runtime_error("retain during object destruction");
    if (record.references == std::numeric_limits<std::uint64_t>::max()) throw std::runtime_error("object retain count overflow");
    set_references(record, record.references.load(std::memory_order_relaxed) + 1);
    return true;
}

bool ObjectStore::try_retain(std::uint64_t address) {
    if (address == 0) return false;
    if ((address >> 63) && immediate_ && immediate_(address, nullptr)) return true;
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    if (found == part.objects.end()) return false;
    auto& record = *found->second;
    if (record.immortal) return true;
    if (record.forward_retain) return false;   // no weak loads of forwarded objects
    if (record.destroying || record.references == 0) return false;
    if (record.references == std::numeric_limits<std::uint64_t>::max()) throw std::runtime_error("object retain count overflow");
    set_references(record, record.references.load(std::memory_order_relaxed) + 1);
    return true;
}

void ObjectStore::clear_references(ObjectRecord& record) {
    if (record.has_associations && association_clearer_ && record.has_associations.exchange(false))
        association_clearer_(record.address);
    if (record.weakly_referenced && weak_clearer_ && record.weakly_referenced.exchange(false))
        weak_clearer_(record.address);
}

void ObjectStore::clear_untracked_references(std::uint64_t address) {
    if (association_clearer_) association_clearer_(address);
    if (weak_clearer_) weak_clearer_(address);
}

void ObjectStore::finish(const std::shared_ptr<ObjectRecord>& record, bool keep_memory) {
    bool removed = false;
    {
        auto& part = shard(record->address);
        std::lock_guard lock(part.mutex);
        const auto found = part.objects.find(record->address);
        if (found != part.objects.end() && found->second == record) {
            part.objects.erase(found);
            removed = true;
        }
    }
    if (!removed) return;
    perf::add(perf::objc_dealloc);
    // A forwarding record's destroy frees only its side storage (the object's
    // memory is the other runtime's); it runs once, by whoever removed the record.
    if (record->forward_release && record->destroy) record->destroy(record->address);
    clear_references(*record);
    if (!record->owned_memory || keep_memory) return;
    // A message to the freed object misses the dispatch cache (isa 0) and
    // fails explicitly in the slow path instead of running a stale method.
    try { write_isa(record->address, 0); } catch (const std::exception&) {}
    if (record->guest_free) {
        const std::array<std::uint64_t, 1> args{record->address};
        static_cast<void>(process_.calling_engine().invoke_callback(record->guest_free, args));
    } else release_memory(record->address, record->heap_memory);
}

void ObjectStore::release(std::uint64_t address) {
    if (!release_if_present(address)) throw std::runtime_error("release of an invalid compatibility object");
}

bool ObjectStore::release_if_present(std::uint64_t address) {
    if (address == 0) return true;
    if ((address >> 63) && immediate_ && immediate_(address, nullptr)) return true;
    perf::add(perf::objc_store_lookups);
    std::shared_ptr<ObjectRecord> record;
    {
        auto& part = shard(address);
        std::lock_guard lock(part.mutex);
        const auto found = part.objects.find(address);
        if (found == part.objects.end()) return false;
        auto& current = *found->second;
        if (current.immortal) return true;
        if (!current.forward_release) {
            if (current.destroying) return true;   // its own destruction's balancing release (see retain)
            if (current.references == 0) throw std::runtime_error("release during object destruction");
            const auto remaining = current.references.load(std::memory_order_relaxed) - 1;
            set_references(current, remaining);
            if (remaining) return true;
            current.destroying = true;
        }
        // Only forwarding and last-release callbacks need to keep the record
        // alive after unlocking. The shard owns it throughout the decrement.
        record = found->second;
    }
    if (record->forward_release) {
        if (record->forward_release(address)) finish(record);
        return true;
    }
    try { if (record->destroy) record->destroy(address); }
    catch (...) { finish(record); throw; }
    // A custom initiator can still be waiting for its target queue. It
    // ends the lifetime with object_dispose or the root -dealloc itself.
    if (record->custom_deallocation) return true;
    if (record->destructed && !record->disposed) {
        // The dealloc destructed the object and kept its memory (objc_destructInstance without
        // object_dispose): the address stays taken until object_dispose.
        record->destroying = false;
        return true;
    }
    finish(record);
    return true;
}

bool ObjectStore::destructed(std::uint64_t address) const {
    if (address == 0) return false;
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    return found != part.objects.end() && found->second->destructed && !found->second->destroying;
}

void ObjectStore::note_destructed(std::uint64_t address) {
    if (address == 0) return;
    std::shared_ptr<ObjectRecord> record;
    {
        auto& part = shard(address);
        std::lock_guard lock(part.mutex);
        const auto found = part.objects.find(address);
        if (found != part.objects.end()) {
            record = found->second;
            if (record->destroying) {
                record->destructed = true;
                if (record->custom_deallocation) record->destroying = false;
            }
        }
    }
    if (!record) { clear_untracked_references(address); return; }
    clear_references(*record);
    // The runtime that keeps a forwarding record's object is freeing it (Swift's
    // swift_deallocClassInstance destructs before it frees, and never calls
    // object_dispose): the record goes with the object.
    // Outside -dealloc, objc_destructInstance returns a malloc block to
    // its caller. Non-heap storage always belongs to the caller, including
    // when a custom -dealloc destructs an instance in place.
    if ((record->in_place && !record->owned_memory) ||
        (!record->destroying && !record->custom_deallocation && (record->forward_release || record->guest_free)))
        finish(record, true);
}

void ObjectStore::retire_forwarding(const std::shared_ptr<ObjectRecord>& record) {
    if (record && record->forward_release) finish(record);
}

void ObjectStore::dispose(std::uint64_t address) {
    if (address == 0) return;
    std::shared_ptr<ObjectRecord> record;
    bool inside_dealloc{};
    {
        auto& part = shard(address);
        std::lock_guard lock(part.mutex);
        const auto found = part.objects.find(address);
        if (found == part.objects.end()) throw std::runtime_error("dispose of an invalid compatibility object");
        record = found->second;
        if (record->immortal) return;
        inside_dealloc = record->destroying;
        if (inside_dealloc) record->disposed = true;
        else {
            set_references(*record, 0);
            record->destroying = true;
        }
    }
    // [super dealloc] clears weak slots before returning to the subclass.
    // Keep the dying record visible during weak and association cleanup.
    // Only the ordinary synchronous path has an outer release that will
    // reclaim the storage after -dealloc returns.
    if (inside_dealloc) {
        clear_references(*record);
        if (!record->custom_deallocation) return;
    }
    finish(record);
}

void ObjectStore::set_class(ObjectKind kind, std::uint64_t class_address) {
    for (auto& part : shards_) {
        std::lock_guard lock(part.mutex);
        for (const auto& [address, record] : part.objects) {
            if (record->kind != kind) continue;
            // Compiler constants can be in read-only Mach-O storage.
            if (record->owned_memory) {
                write_isa(address, class_address);
                record->packed_word = 0;
            }
            record->class_address = class_address;
        }
    }
}

bool ObjectStore::mark_weakly_referenced(std::uint64_t address) {
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    if (found == part.objects.end()) return false;
    auto& record = *found->second;
    if (record.destroying || (!record.immortal && record.references == 0)) return false;
    update_packed(record, record.packed_word | objc_isa::weak);
    record.weakly_referenced = true;
    return true;
}

void ObjectStore::mark_associated(std::uint64_t address) {
    auto& part = shard(address);
    std::lock_guard lock(part.mutex);
    const auto found = part.objects.find(address);
    if (found == part.objects.end()) return; // classes, blocks and other foreign objects
    auto& record = *found->second;
    update_packed(record, record.packed_word | objc_isa::associated);
    record.has_associations = true;
}

void ObjectStore::set_weak_clearer(std::function<void(std::uint64_t)> clearer) { weak_clearer_ = std::move(clearer); }
void ObjectStore::set_association_clearer(std::function<void(std::uint64_t)> clearer) { association_clearer_ = std::move(clearer); }

bool ObjectStore::has_instances(std::span<const std::uint64_t> sorted_classes) const {
    for (const auto& part : shards_) {
        std::lock_guard lock(part.mutex);
        for (const auto& entry : part.objects) {
            const auto& record = *entry.second;
            if (std::binary_search(sorted_classes.begin(), sorted_classes.end(),
                                   record.class_address.load(std::memory_order_relaxed))) return true;
            // Guest code can have replaced the isa directly, leaving the
            // allocation's original class in its ownership record.
            if (record.kind == ObjectKind::instance && record.owned_memory &&
                std::binary_search(sorted_classes.begin(), sorted_classes.end(),
                                   objc_isa::decode(load_isa(record.address)))) return true;
        }
    }
    return false;
}

void ObjectStore::add_image_reference_check(ImageReferenceCheck check) {
    image_reference_checks_.push_back(std::move(check));
}

bool ObjectStore::references_image(std::uint64_t begin, std::uint64_t end) const {
    const auto inside = [=](std::uint64_t address) { return address >= begin && address < end; };
    for (const auto& part : shards_) {
        std::lock_guard lock(part.mutex);
        for (const auto& entry : part.objects) {
            const auto& record = *entry.second;
            if (inside(record.address) || (record.address < begin && record.size > begin - record.address) ||
                inside(record.class_address.load(std::memory_order_relaxed)) || inside(record.guest_free)) return true;
            // A guest may change the actual isa without notifying the store,
            // including on storage supplied to objc_constructInstance.
            if (record.kind == ObjectKind::instance && record.size >= 8 &&
                inside(objc_isa::decode(load_isa(record.address)))) return true;
        }
    }
    // Association and Blocks tables have their own locks. Never nest them
    // under an object shard or invoke guest code during an unload probe.
    for (const auto& check : image_reference_checks_) if (check(begin, end)) return true;
    return false;
}

std::size_t ObjectStore::live_count(bool include_immortal) const {
    std::size_t count = 0;
    for (const auto& part : shards_) {
        std::lock_guard lock(part.mutex);
        count += static_cast<std::size_t>(std::count_if(part.objects.begin(), part.objects.end(),
            [include_immortal](const auto& item) { return include_immortal || !item.second->immortal; }));
    }
    return count;
}
} // namespace alchemy
