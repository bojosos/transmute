#include "alchemy/objc_runtime.hpp"
#include "alchemy/process_context.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace alchemy {
namespace {
using Address = std::uint64_t;
using Memory = transmute::GuestMemory;
using Call = transmute::CpuState;

constexpr std::uint32_t max_buckets = (1U << 20) - 1;
constexpr Address bucket_bytes = 16;
constexpr Address prototype_bytes = 32;

struct Callbacks {
    Address hash, equal, dispose;
    bool operator==(const Callbacks&) const = default;
};

void write_prototype(Memory& memory, Address address, Callbacks callbacks) {
    memory.write64(address, callbacks.hash);
    memory.write64(address + 8, callbacks.equal);
    memory.write64(address + 16, callbacks.dispose);
    memory.write64(address + 24, 0);
}

Address nx_string_hash(const Memory& memory, Address address) {
    if (!address) return 0;
    Address result = 0;
    for (Address i = 0; i < 1024 * 1024; ++i) {
        const auto byte = memory.read8(address + i);
        if (!byte) return result;
        result ^= static_cast<Address>(byte) << (8 * (i % 4));
    }
    throw std::runtime_error("NXStrHash key exceeds 1 MiB");
}

bool nx_string_equal(const Memory& memory, Address a, Address b) {
    if (a == b) return true;
    for (Address i = 0; i < 1024 * 1024; ++i) {
        const auto left = a ? memory.read8(a + i) : 0;
        const auto right = b ? memory.read8(b + i) : 0;
        if (left != right) return false;
        if (!left) return true;
    }
    throw std::runtime_error("NXStrIsEqual key exceeds 1 MiB");
}

struct Bucket {
    std::vector<Address> items;
    Address array{};
};

struct Table {
    Address address{}, prototype{}, info{}, buckets{};
    Callbacks callbacks{};
    std::vector<Bucket> slots;
    std::uint32_t count{};
    bool busy{};
};

struct HashTables {
    explicit HashTables(ProcessContext& context) : process(context) {}
    ProcessContext& process;
    std::mutex mutex;
    std::map<Address, std::shared_ptr<Table>> tables;
    std::array<Callbacks, 4> defaults{};
    Address prototypes{};

    // Reserve a table for the duration of a call, without holding a lock
    // while executing guest code. A callback can inspect the public header
    // or work with another table, but cannot recursively mutate this one.
    struct Use {
        HashTables& owner;
        std::shared_ptr<Table> table;
        Use(HashTables& state, Address address) : owner(state) {
            std::lock_guard lock(owner.mutex);
            const auto found = owner.tables.find(address);
            if (found == owner.tables.end()) throw std::runtime_error("invalid NXHashTable");
            table = found->second;
            if (table->busy) throw std::runtime_error("NXHashTable already in use");
            table->busy = true;
        }
        ~Use() {
            std::lock_guard lock(owner.mutex);
            table->busy = false;
        }
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;
    };

    bool references_image(Address begin, Address end) {
        const auto inside = [=](Address address) { return address >= begin && address < end; };
        std::unique_lock lock(mutex, std::try_to_lock);
        if (!lock) return true;
        for (const auto& entry : tables) {
            const auto& table = entry.second;
            if (table->busy || inside(table->info) || inside(table->callbacks.hash) ||
                inside(table->callbacks.equal) || inside(table->callbacks.dispose)) return true;
            const bool indirect = table->callbacks.hash == defaults[2].hash || table->callbacks.hash == defaults[3].hash ||
                                  table->callbacks.equal == defaults[2].equal || table->callbacks.equal == defaults[3].equal;
            for (const auto& bucket : table->slots) {
                for (const auto value : bucket.items) {
                    if (inside(value)) return true;
                    if (indirect && value) {
                        try { if (inside(process.calling_engine().read64(value))) return true; }
                        catch (const std::runtime_error&) { return true; }
                    }
                }
            }
        }
        return false;
    }

    Address invoke(Address callback, std::initializer_list<Address> arguments) const {
        return process.calling_engine().invoke_callback(callback, std::span(arguments.begin(), arguments.size()));
    }

    Address allocator_call(const char* name, std::initializer_list<Address> arguments) const {
        const auto function = process.resolve("/usr/lib/libSystem.B.dylib", name);
        if (!function) throw std::runtime_error("NXHashTable requires the libSystem allocator");
        return invoke(function->address, arguments);
    }

    Address allocate(Address bytes) const {
        const auto result = allocator_call("_calloc", {1, bytes});
        if (!result) throw std::bad_alloc();
        return result;
    }

    void release(Address address) const {
        if (address) static_cast<void>(allocator_call("_free", {address}));
    }

    // The exported and interned prototype records are runtime metadata,
    // independent of the lifetime of the caller's by-value argument.
    Address intern(Memory& memory, Callbacks callbacks, Address& fresh) {
        for (std::size_t i = 0; i < defaults.size(); ++i)
            if (defaults[i] == callbacks) return prototypes + i * prototype_bytes;
        for (const auto& entry : tables)
            if (entry.second->callbacks == callbacks) return entry.second->prototype;
        fresh = process.allocate_guest(prototype_bytes);
        write_prototype(memory, fresh, callbacks);
        return fresh;
    }

    Address create(Memory& memory, Callbacks callbacks, std::uint32_t capacity, Address info) {
        if (capacity > max_buckets) return 0;
        if (!callbacks.hash) callbacks.hash = defaults[0].hash;
        if (!callbacks.equal) callbacks.equal = defaults[0].equal;
        if (!callbacks.dispose) callbacks.dispose = defaults[0].dispose;
        auto table = std::make_shared<Table>();
        table->callbacks = callbacks;
        table->info = info;
        const auto size = std::bit_ceil(std::max(2U, capacity + 1)) - 1;
        table->slots.resize(size);
        Address fresh{};
        table->address = allocate(32);
        try {
            table->buckets = allocate(bucket_bytes * size);
            memory.write32(table->address + 12, size);
            memory.write64(table->address + 16, table->buckets);
            memory.write64(table->address + 24, info);
            std::lock_guard lock(mutex);
            table->prototype = intern(memory, callbacks, fresh);
            memory.write64(table->address, table->prototype);
            tables.emplace(table->address, table);
            ++process.open_objc_hash_tables;
        } catch (...) {
            if (fresh) process.release_guest(fresh);
            release(table->buckets);
            release(table->address);
            throw;
        }
        return table->address;
    }

    // A one-element bucket holds its value inline, including NULL.
    // Collision lists are also in guest memory, never host pointers.
    Address publish(Memory& memory, Address bucket, const std::vector<Address>& items) const {
        const auto array = items.size() > 1 ? allocate(items.size() * sizeof(Address)) : 0;
        try {
            if (array) {
                for (std::size_t i = 0; i < items.size(); ++i) memory.write64(array + i * 8, items[i]);
            }
            memory.write64(bucket + 8, items.size() == 1 ? items[0] : array);
            memory.write32(bucket, static_cast<std::uint32_t>(items.size()));
        } catch (...) {
            release(array);
            throw;
        }
        return array;
    }

    Address hash(const Table& table, Address item) const {
        return invoke(table.callbacks.hash, {table.info, item});
    }

    // Build the replacement separately so callback and allocation failures
    // leave the original set intact.
    void grow(Memory& memory, Table& table, Address item, Address item_hash) const {
        const auto size = table.slots.size() * 2 + 1;
        std::vector<Bucket> next(size);
        for (const auto& slot : table.slots)
            for (const auto value : slot.items) next[hash(table, value) % size].items.push_back(value);
        auto& target = next[item_hash % size].items;
        target.insert(target.begin(), item);
        const auto buckets = allocate(bucket_bytes * size);
        try {
            for (std::size_t i = 0; i < size; ++i)
                if (!next[i].items.empty()) next[i].array = publish(memory, buckets + bucket_bytes * i, next[i].items);
            memory.write64(table.address + 16, buckets);
            memory.write32(table.address + 12, static_cast<std::uint32_t>(size));
        } catch (...) {
            for (const auto& slot : next) release(slot.array);
            release(buckets);
            throw;
        }
        table.slots.swap(next);
        release(std::exchange(table.buckets, buckets));
        for (const auto& slot : next) release(slot.array);
    }

    enum class Action { member, get, insert, absent, remove };
    Address access(Memory& memory, Table& table, Address item, Action action) const {
        const auto key = hash(table, item);
        const auto index = key % table.slots.size();
        auto& slot = table.slots[index];
        const auto found = std::find_if(slot.items.begin(), slot.items.end(), [&](Address old) {
            return item == old || static_cast<std::uint32_t>(invoke(table.callbacks.equal, {table.info, item, old})) != 0;
        });
        const bool present = found != slot.items.end();
        const auto previous = present ? *found : 0;
        if (action == Action::member) return present;
        if (action == Action::get || (action == Action::absent && present) ||
            (action == Action::remove && !present)) return previous;
        if (present && action == Action::insert) {
            const auto offset = static_cast<Address>(found - slot.items.begin());
            memory.write64(slot.array ? slot.array + 8 * offset : table.buckets + bucket_bytes * index + 8, item);
            *found = item;
            return previous;
        }
        if (!present && table.count == table.slots.size() && table.slots.size() < max_buckets) {
            grow(memory, table, item, key);
        } else {
            auto items = slot.items;
            if (present) items.erase(items.begin() + (found - slot.items.begin()));
            else items.insert(items.begin(), item);
            const auto array = publish(memory, table.buckets + bucket_bytes * index, items);
            slot.items.swap(items);
            release(std::exchange(slot.array, array));
        }
        if (present) --table.count;
        else ++table.count;
        memory.write32(table.address + 8, table.count);
        return action == Action::absent ? item : previous;
    }

    void clear(Memory& memory, Table& table, bool dispose) const {
        for (std::size_t i = 0; i < table.slots.size(); ++i) {
            auto& slot = table.slots[i];
            if (dispose && table.callbacks.dispose != defaults[0].dispose) {
                // Retire each item before invoking user code. A callback
                // that unwinds must not cause another release on retry.
                const auto bucket = table.buckets + bucket_bytes * i;
                while (!slot.items.empty()) {
                    const auto item = slot.items.back();
                    slot.items.pop_back();
                    if (slot.items.size() < 2) {
                        memory.write64(bucket + 8, slot.items.empty() ? 0 : slot.items.front());
                        release(std::exchange(slot.array, 0));
                    }
                    memory.write32(bucket, static_cast<std::uint32_t>(slot.items.size()));
                    memory.write32(table.address + 8, --table.count);
                    invoke(table.callbacks.dispose, {table.info, item});
                }
            }
            release(std::exchange(slot.array, 0));
            slot.items.clear();
        }
        table.count = 0;
        memory.write32(table.address + 8, 0);
        memory.fill_bytes(table.buckets, 0, table.slots.size() * bucket_bytes);
    }

    void destroy(Memory& memory, Table& table, bool dispose) {
        clear(memory, table, dispose);
        bool release_prototype = table.prototype < prototypes || table.prototype >= prototypes + defaults.size() * prototype_bytes;
        {
            std::lock_guard lock(mutex);
            tables.erase(table.address);
            --process.open_objc_hash_tables;
            for (const auto& entry : tables)
                if (entry.second->prototype == table.prototype) release_prototype = false;
        }
        if (release_prototype) process.release_guest(table.prototype);
        release(table.buckets);
        release(table.address);
    }

    Address copy(Memory& memory, const Table& source) {
        const auto address = create(memory, source.callbacks, static_cast<std::uint32_t>(source.slots.size()), source.info);
        Use destination(*this, address);
        try {
            for (const auto& slot : source.slots)
                for (auto it = slot.items.rbegin(); it != slot.items.rend(); ++it)
                    access(memory, *destination.table, *it, Action::insert);
        } catch (...) {
            // Copies own their storage but borrow the original values.
            destroy(memory, *destination.table, false);
            throw;
        }
        return address;
    }

    bool compare(Memory& memory, Address first, Address second) {
        if (first == second) return true;
        Use left(*this, first), right(*this, second);
        if (left.table->count != right.table->count) return false;
        for (const auto& slot : left.table->slots)
            for (const auto value : slot.items)
                if (!access(memory, *right.table, value, Action::member)) return false;
        return true;
    }

    static bool next(Memory& memory, const Table& table, Address cursor, Address output) {
        auto i = memory.read32(cursor);
        auto j = memory.read32(cursor + 4);
        if (i > table.slots.size()) return false;
        while (!j && i) j = static_cast<std::uint32_t>(table.slots[--i].items.size());
        memory.write32(cursor, i);
        if (!j || i >= table.slots.size() || j > table.slots[i].items.size()) return false;
        memory.write32(cursor + 4, --j);
        memory.write64(output, table.slots[i].items[j]);
        return true;
    }
};

} // namespace

void install_objc_hash_tables(ProcessContext& process) {
    const auto state = std::make_shared<HashTables>(process);
    const auto bind = [state](const char* name, auto handler) {
        return state->process.install_function(name, [state, handler](Call& s, Memory& m) {
            try {
                handler(*state, s, m);
            } catch (const std::bad_alloc&) {
                state->process.set_errno(12);
                s.x[0] = 0;
            }
        }, objc_library);
    };

    const auto no_free = bind("_NXNoEffectFree", [](HashTables&, Call&, Memory&) {});
    const auto really_free = bind("_NXReallyFree", [](HashTables& tables, Call& s, Memory&) { tables.release(s.x[1]); });
    const auto install_keys = [&](const char* hash_name, const char* equal_name, bool indirect, bool strings) {
        const auto key = [indirect](Memory& m, Address value) { return indirect && value ? m.read64(value) : value; };
        const auto hash = bind(hash_name, [key, strings](HashTables&, Call& s, Memory& m) {
            const auto value = key(m, s.x[1]);
            s.x[0] = strings ? nx_string_hash(m, value) : value ^ (value >> 16);
        });
        const auto equal = bind(equal_name, [key, strings](HashTables&, Call& s, Memory& m) {
            const auto a = key(m, s.x[1]), b = key(m, s.x[2]);
            s.x[0] = strings ? nx_string_equal(m, a, b) : a == b;
        });
        return Callbacks{hash, equal, indirect ? really_free : no_free};
    };
    state->defaults[0] = install_keys("_NXPtrHash", "_NXPtrIsEqual", false, false);
    state->defaults[1] = install_keys("_NXStrHash", "_NXStrIsEqual", false, true);
    state->defaults[2] = install_keys("__alchemy_nx_ptr_key_hash", "__alchemy_nx_ptr_key_equal", true, false);
    state->defaults[3] = install_keys("__alchemy_nx_str_key_hash", "__alchemy_nx_str_key_equal", true, true);
    constexpr std::array names{"_NXPtrPrototype", "_NXStrPrototype", "_NXPtrStructKeyPrototype", "_NXStrStructKeyPrototype"};
    state->prototypes = process.allocate_guest(names.size() * prototype_bytes);
    for (std::size_t i = 0; i < names.size(); ++i) {
        const auto address = state->prototypes + i * prototype_bytes;
        write_prototype(process.main_engine(), address, state->defaults[i]);
        process.install_export(objc_library, names[i], {address, ExportKind::data});
    }

    // Darwin arm64 passes this 32-byte value indirectly in x0. The zone
    // argument is retained for ABI compatibility and ignored on macOS.
    const auto create = [](HashTables& tables, Call& s, Memory& m) {
        const auto p = s.x[0];
        if (!p || m.read32(p + 24)) { s.x[0] = 0; return; }
        const Callbacks callbacks{m.read64(p), m.read64(p + 8), m.read64(p + 16)};
        s.x[0] = tables.create(m, callbacks, static_cast<std::uint32_t>(s.x[1]), s.x[2]);
    };
    bind("_NXCreateHashTable", create);
    bind("_NXCreateHashTableFromZone", create);
    const auto action = [&bind](const char* name, HashTables::Action operation) {
        bind(name, [operation](HashTables& tables, Call& s, Memory& m) {
            HashTables::Use active(tables, s.x[0]);
            s.x[0] = tables.access(m, *active.table, s.x[1], operation);
        });
    };
    action("_NXHashMember", HashTables::Action::member);
    action("_NXHashGet", HashTables::Action::get);
    action("_NXHashInsert", HashTables::Action::insert);
    action("_NXHashInsertIfAbsent", HashTables::Action::absent);
    action("_NXHashRemove", HashTables::Action::remove);
    bind("_NXCountHashTable", [](HashTables&, Call& s, Memory& m) { s.x[0] = m.read32(s.x[0] + 8); });
    bind("_NXInitHashState", [](HashTables&, Call& s, Memory& m) {
        // NXHashState is two 32-bit integers returned together in x0.
        s.x[0] = m.read32(s.x[0] + 12);
    });
    bind("_NXNextHashState", [](HashTables& tables, Call& s, Memory& m) {
        HashTables::Use active(tables, s.x[0]);
        s.x[0] = HashTables::next(m, *active.table, s.x[1], s.x[2]);
    });
    bind("_NXCompareHashTables", [](HashTables& tables, Call& s, Memory& m) {
        s.x[0] = tables.compare(m, s.x[0], s.x[1]);
    });
    bind("_NXCopyHashTable", [](HashTables& tables, Call& s, Memory& m) {
        HashTables::Use active(tables, s.x[0]);
        s.x[0] = tables.copy(m, *active.table);
    });
    bind("_NXEmptyHashTable", [](HashTables& tables, Call& s, Memory& m) {
        HashTables::Use active(tables, s.x[0]);
        tables.clear(m, *active.table, false);
    });
    bind("_NXResetHashTable", [](HashTables& tables, Call& s, Memory& m) {
        HashTables::Use active(tables, s.x[0]);
        tables.clear(m, *active.table, true);
    });
    bind("_NXFreeHashTable", [](HashTables& tables, Call& s, Memory& m) {
        HashTables::Use active(tables, s.x[0]);
        tables.destroy(m, *active.table, true);
    });
    process.objc_hash_references_image = [state](Address begin, Address end) { return state->references_image(begin, end); };
}

} // namespace alchemy
