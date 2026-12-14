#pragma once

#include "alchemy/hash_map.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace alchemy {
class ProcessContext;

enum class ObjectKind { instance, string, data, number, boolean, array, dictionary, url, locale, date, url_enumerator };
struct ObjectPayload { virtual ~ObjectPayload() = default; };
struct ObjectRecord {
    std::uint64_t address{}, size{};
    std::atomic<std::uint64_t> class_address{0}, references{1};
    // Last packed isa published by the store, or zero for raw storage.
    // Only the owning shard accesses this, including when a guest replaces it.
    std::uint64_t packed_word{};
    ObjectKind kind{ObjectKind::instance};
    // _objc_initiateDealloc, possibly on a different queue, owns the
    // eventual disposal. The object stays at +0 and rejects weak loads.
    std::atomic<bool> custom_deallocation{false};
    std::shared_ptr<ObjectPayload> payload;
    std::function<void(std::uint64_t)> destroy;
    bool immortal{}, owned_memory{true};
    bool heap_memory{}; // owned memory came from the engine heap (engine_heap_allocate)
    bool in_place{}; // explicit objc_constructInstance, possibly in non-heap storage
    std::atomic<bool> destroying{false};
    std::atomic<bool> weakly_referenced{false}; // an Objective-C weak reference names this object
    std::atomic<bool> has_associations{false};
    // The dealloc destructed the object (objc_destructInstance) and nothing disposed it
    // (object_dispose, or the root -[NSObject dealloc], which disposes): the guest keeps the
    // memory (Chrome's Objective-C zombies), so it is not freed then. A kept record stays
    // `destructed` until object_dispose frees it.
    std::atomic<bool> destructed{false}, disposed{false};
    std::uint64_t guest_free{}; // a guest malloc allocation must go back through its zone
    // Forwarding records (adopt_forwarding): objects whose reference count
    // lives elsewhere (heap Blocks). retain/release run these instead of the
    // record's count; forward_release returns true when the object is gone.
    std::function<void(std::uint64_t)> forward_retain;
    std::function<bool(std::uint64_t)> forward_release;
};

// Guest pointers identify objects. Payloads and ownership never escape to guest code.
// Destruction runs outside the store lock and may invoke guest code recursively.
// The table is sharded by address: lookups of different objects rarely share a lock.
class ObjectStore {
public:
    explicit ObjectStore(ProcessContext& process);
    ~ObjectStore();
    // Owned object memory comes from the engine's guest heap when it has one
    // (fx), else from a mapped guest region; it is zero-filled with the isa
    // at offset 0.
    [[nodiscard]] std::uint64_t create(std::uint64_t size, std::uint64_t class_address,
        ObjectKind kind = ObjectKind::instance, std::shared_ptr<ObjectPayload> payload = {},
        std::function<void(std::uint64_t)> destroy = {}, bool immortal = false,
        bool packed_isa = false, bool has_cxx_dtor = false);
    void adopt(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
        ObjectKind kind, std::shared_ptr<ObjectPayload> payload, bool immortal = true);
    // A guest allocated a raw-isa instance with malloc. Keep its original
    // storage and initial +1, and dispose through libSystem after dealloc.
    void adopt_malloc(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
        std::uint64_t guest_free, std::function<void(std::uint64_t)> destroy);
    // Reserve a new lifetime and publish its initial isa before constructors.
    // Only storage positively identified as a malloc block has a guest_free.
    // A live object at the same address makes construction fail.
    [[nodiscard]] std::shared_ptr<ObjectRecord> begin_in_place(std::uint64_t address, std::uint64_t size,
        std::uint64_t class_address, std::uint64_t guest_free, std::function<void(std::uint64_t)> destroy,
        bool packed_isa = false, bool has_cxx_dtor = false);
    void cancel_in_place(const std::shared_ptr<ObjectRecord>& record);
    [[nodiscard]] std::uint64_t load_isa(std::uint64_t address) const;
    // Return the previous class. A nonzero raw isa stays raw, even when
    // the new class supports packing. Cleared storage may start packed.
    [[nodiscard]] std::uint64_t change_class(const std::shared_ptr<ObjectRecord>& record,
        std::uint64_t replacement, bool packed_isa = false, bool has_cxx_dtor = false);
    // An object whose reference count another runtime keeps (a heap Block, a
    // guest-implemented string): retain/release forward to the hooks, and the
    // record goes away when `release` reports the object gone or that runtime
    // destructs the object (note_destructed). The record may carry a kind and
    // payload; `destroy` (side storage only, never the object's memory) runs
    // once, when the record leaves the store.
    void adopt_forwarding(std::uint64_t address, std::uint64_t size, std::uint64_t class_address,
        std::function<void(std::uint64_t)> retain, std::function<bool(std::uint64_t)> release,
        ObjectKind kind = ObjectKind::instance, std::shared_ptr<ObjectPayload> payload = {},
        std::function<void(std::uint64_t)> destroy = {});
    [[nodiscard]] std::shared_ptr<ObjectRecord> find(std::uint64_t address) const;
    [[nodiscard]] std::shared_ptr<ObjectRecord> require(std::uint64_t address) const;
    // The registered class and kind of a live object without taking shared
    // ownership of its record (the Objective-C dispatch path).
    struct View { std::uint64_t class_address{}; ObjectKind kind{}; bool immortal{}, destroying{}; };
    // An optional isa output captures a tracked instance's actual word
    // under the same shard as its class. Other objects have no such word.
    [[nodiscard]] std::optional<View> peek(std::uint64_t address, std::uint64_t* isa = nullptr) const;
    // Immediate values have no guest allocation or persistent record. The
    // runtime installs their decoder before guest threads start. A null
    // payload output asks for the view only (including retain and release).
    using ImmediateResolver = std::function<std::optional<View>(std::uint64_t, std::shared_ptr<ObjectPayload>*)>;
    void set_immediate_resolver(ImmediateResolver resolver);
    // Apply normal root ownership, including forwarding and balanced calls
    // during destruction. Only an unknown address returns false, allowing
    // NSObject to validate and adopt raw guest storage outside the shard lock.
    [[nodiscard]] bool retain_if_present(std::uint64_t address);
    [[nodiscard]] bool release_if_present(std::uint64_t address);
    [[nodiscard]] std::uint64_t retain(std::uint64_t address);
    // retain unless the object is unknown or being destroyed (weak loads);
    // returns whether a reference was taken (always true for immortal objects).
    [[nodiscard]] bool try_retain(std::uint64_t address);
    void release(std::uint64_t address);
    void dispose(std::uint64_t address);
    // objc_destructInstance on an object being destroyed. When its dealloc does that and returns
    // without object_dispose (or the root -[NSObject dealloc], which disposes), the record and
    // its memory stay (references 0) until object_dispose frees them: whoever destructed it owns
    // the memory, as with Apple's runtime, and no new object takes its address. Host deallocs
    // that end an object without [super dealloc] call object_dispose, as Apple's runtime frees.
    void note_destructed(std::uint64_t address);
    // Removes this forwarding record if it is still the one at its address (its object is gone and a later
    // object may already have a record of its own there); runs its destroy as release would.
    void retire_forwarding(const std::shared_ptr<ObjectRecord>& record);
    // Whether a live record was destructed and kept (object_dispose then only frees it: its isa
    // may already name another class, as a zombie's does).
    [[nodiscard]] bool destructed(std::uint64_t address) const;
    void set_class(ObjectKind kind, std::uint64_t class_address);
    [[nodiscard]] std::size_t live_count(bool include_immortal = false) const;
    // Caller excludes publication of new instances for these sorted classes.
    // Dying objects still occupy their original layout until retirement.
    [[nodiscard]] bool has_instances(std::span<const std::uint64_t> sorted_classes) const;
    // Providers retaining guest pointers outside ObjectRecords register a
    // read-only probe. The loader calls these only with guest work quiescent.
    using ImageReferenceCheck = std::function<bool(std::uint64_t begin, std::uint64_t end)>;
    void add_image_reference_check(ImageReferenceCheck check);
    [[nodiscard]] bool references_image(std::uint64_t begin, std::uint64_t end) const;
    // Objective-C weak references (objc_storeWeak): marks a live object, false
    // when it is unknown or being destroyed. When a marked object is
    // destructed, the clearer runs once with its address (outside the store
    // locks, before the memory is released). Set by the Objective-C runtime
    // while no guest thread runs; an empty function removes it.
    [[nodiscard]] bool mark_weakly_referenced(std::uint64_t address);
    void mark_associated(std::uint64_t address);
    void set_weak_clearer(std::function<void(std::uint64_t)> clearer);
    // The Foundation provider installs this during startup. Heap blocks may
    // have associations even when the Blocks runtime owns all their storage.
    void set_association_clearer(std::function<void(std::uint64_t)> clearer);
    void clear_untracked_references(std::uint64_t address);
private:
    struct Shard {
        mutable std::mutex mutex;
        // Records are shared_ptr values: nothing keeps a reference into the
        // table across an insert or erase (open addressing moves elements).
        hash_map<std::uint64_t, std::shared_ptr<ObjectRecord>, address_hash> objects;
    };
    static constexpr std::size_t shard_count = 64;
    [[nodiscard]] Shard& shard(std::uint64_t address) const noexcept;
    bool write_isa(std::uint64_t address, std::uint64_t word, std::optional<std::uint64_t> expected = {});
    void update_packed(ObjectRecord& record, std::uint64_t word);
    void set_references(ObjectRecord& record, std::uint64_t count);
    void finish(const std::shared_ptr<ObjectRecord>& record, bool keep_memory = false);
    void clear_references(ObjectRecord& record);
    void release_memory(std::uint64_t address, bool heap);
    ProcessContext& process_;
    mutable std::array<Shard, shard_count> shards_;
    ImmediateResolver immediate_;
    std::function<void(std::uint64_t)> weak_clearer_;
    std::function<void(std::uint64_t)> association_clearer_;
    std::vector<ImageReferenceCheck> image_reference_checks_;
};
} // namespace alchemy
