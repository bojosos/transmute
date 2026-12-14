#include "alchemy/darwin_support.hpp"
#include "alchemy/hash_map.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <initializer_list>
#include <new>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy {
namespace {

using Word = std::uint64_t;
enum class Key { u32, u64, pair, string };
struct Family { const char* prefix; Key key; bool set; };
enum class Op { init, destroy, insert, find, erase, entry, count, clear, visit };
struct Error { std::uint32_t code; };

// Keep the entire table in guest memory so a process fork or a move of an
// enclosing struct needs no host address fixups. The 24-byte LP64 opaque
// object holds the bucket address, capacity, live count and occupied count.
// Each 32-byte bucket holds hash, the two key words and the caller's payload.
// Zero hash ends a probe. Zero payload with a hash marks a deleted entry.
struct Collection {
    ProcessContext& process;
    transmute::GuestMemory& memory;
    Family family;
    Word object;
    Word data{}, capacity{};
    std::uint32_t count{}, used{};
    static constexpr Word stride = 32;

    Word call(Word function, std::initializer_list<Word> args) const {
        return process.calling_engine().invoke_callback(function, std::span(args.begin(), args.size()));
    }

    Word heap(std::string_view name, std::initializer_list<Word> args) const {
        const auto fn = process.resolve("/usr/lib/libSystem.B.dylib", name);
        if (!fn) throw std::runtime_error("os/collections requires the guest allocator");
        return call(fn->address, args);
    }

    std::string text(Word address) const {
        if (!address) throw Error{14};
        bool terminated{};
        const auto bytes = memory.read_string(address, 1, 1U << 20, &terminated);
        if (!terminated) throw Error{22};
        return {bytes.begin(), bytes.end()};
    }

    void load() {
        data = memory.read64(object);
        capacity = memory.read64(object + 8);
        count = memory.read32(object + 16);
        used = memory.read32(object + 20);
        if (!data || !std::has_single_bit(capacity) || capacity > UINT32_MAX ||
            data > UINT64_MAX - stride * capacity || count > used || used >= capacity) throw Error{22};
    }

    void resize(Word size) {
        if (size > UINT32_MAX) throw Error{12};
        const Word next = heap("_calloc", {size, stride});
        if (!next) throw Error{12};
        try {
            for (Word i = 0; i < capacity; ++i) {
                const Word from = data + stride * i;
                if (!memory.read64(from + 24)) continue;
                Word slot = memory.read64(from) & (size - 1);
                while (memory.read64(next + stride * slot)) slot = (slot + 1) & (size - 1);
                memory.copy_bytes(next + stride * slot, from, stride);
            }
            memory.write64(object, next);
            memory.write64(object + 8, size);
            memory.write32(object + 20, count);
        } catch (...) {
            heap("_free", {next});
            throw;
        }
        if (data) heap("_free", {data});
        data = next;
        capacity = size;
        used = count;
    }

    // A set stores a pointer but is searched by the value behind it. String
    // keys compare by bytes while entry() and callbacks retain their identity.
    Word lookup(Op op, Word a, Word b, Word c) {
        const bool insert = op == Op::insert;
        const Word value = family.set ? a : family.key == Key::pair ? c : b;
        if (insert && !value) throw Error{22};
        Word low = a;
        if (insert && family.set) low = family.key == Key::u32 ? memory.read32(a) : memory.read64(a);
        if (family.key == Key::u32) low = static_cast<std::uint32_t>(low);
        const Word high = family.key == Key::pair ? b : 0;
        const bool string = family.key == Key::string;
        const auto bytes = string ? text(low) : std::string{};
        Word hash = string ? string_hash{}(bytes) : address_hash{}(low ^ std::rotl(Word{address_hash{}(high)}, 17));
        hash |= Word{1} << 63;
        if (insert && used + 1 >= capacity - capacity / 4)
            resize(count < capacity / 2 ? capacity : capacity * 2);

        Word hole = 0;
        for (Word i = 0; i < capacity; ++i) {
            const Word at = data + stride * ((hash + i) & (capacity - 1));
            const Word seen = memory.read64(at);
            if (!seen) {
                if (!insert) return 0;
                const Word target = hole ? hole : at;
                memory.write64(target, hash);
                memory.write64(target + 8, low);
                memory.write64(target + 16, high);
                memory.write64(target + 24, value);
                if (!hole) memory.write32(object + 20, used + 1);
                memory.write32(object + 16, count + 1);
                return 0;
            }
            const Word payload = memory.read64(at + 24);
            if (!payload) {
                if (!hole) hole = at;
                continue;
            }
            if (seen != hash || memory.read64(at + 16) != high) continue;
            const Word stored = memory.read64(at + 8);
            if (stored != low && (!string || text(stored) != bytes)) continue;
            if (op == Op::entry) return stored;
            if (op == Op::erase) {
                memory.write64(at + 24, 0);
                memory.write32(object + 16, count - 1);
            }
            return payload;
        }
        throw Error{22};
    }

    void visit(Word block, bool clear) {
        // Snapshot only guest addresses and scalar keys. A clear callback
        // can release keys or reenter the newly empty collection.
        struct Entry { Word low, high, value; };
        std::vector<Entry> entries;
        if (block) {
            entries.reserve(count);
            for (Word i = 0; i < capacity; ++i) {
                const Word at = data + stride * i;
                if (const Word value = memory.read64(at + 24))
                    entries.push_back({memory.read64(at + 8), memory.read64(at + 16), value});
            }
        }
        if (clear) {
            memory.fill_bytes(data, 0, stride * capacity);
            memory.write64(object + 16, 0);
        }
        if (entries.empty()) return;
        const Word invoke = memory.read64(block + 16);
        for (const auto& entry : entries) {
            const Word more = family.set ? call(invoke, {block, entry.value})
                : family.key == Key::pair ? call(invoke, {block, entry.low, entry.high, entry.value})
                : call(invoke, {block, entry.low, entry.value});
            if (!clear && !(more & 1)) break;
        }
    }

    Word run(Op op, Word a, Word b, Word c) {
        if (!object || object > UINT64_MAX - 24) throw Error{14};
        if (op == Op::init) {
            const Word requested = a && static_cast<std::uint32_t>(b) == 1 ? memory.read32(a + 8) : 0;
            memory.fill_bytes(object, 0, 24);
            resize(std::bit_ceil(std::max<Word>(8, requested + requested / 2)));
            return 0;
        }
        load();
        if (op == Op::count) return count;
        if (op == Op::destroy) {
            memory.fill_bytes(object, 0, 24);
            heap("_free", {data});
            return 0;
        }
        if (op == Op::clear || op == Op::visit) {
            visit(a, op == Op::clear);
            return 0;
        }
        return lookup(op, a, b, c);
    }
};

} // namespace

void install_darwin_os_collections(ProcessContext& context) {
    constexpr Family families[]{
        {"_os_map_32_", Key::u32, false}, {"_os_map_64_", Key::u64, false},
        {"_os_map_128_", Key::pair, false}, {"_os_map_str_", Key::string, false},
        {"_os_set_32_ptr_", Key::u32, true}, {"_os_set_64_ptr_", Key::u64, true},
        {"_os_set_str_ptr_", Key::string, true},
    };
    for (const auto family : families) {
        const auto add = [&](const char* suffix, Op op) {
            static_cast<void>(context.install_function(std::string(family.prefix) + suffix,
                [&context, family, op](auto& state, auto& memory) {
                    try {
                        Collection table{context, memory, family, state.x[0]};
                        state.x[0] = table.run(op, state.x[1], state.x[2], state.x[3]);
                    } catch (const Error& error) {
                        context.set_errno(error.code);
                        state.x[0] = 0;
                    } catch (const std::bad_alloc&) {
                        context.set_errno(12);
                        state.x[0] = 0;
                    }
                }));
        };
        add("init", Op::init);
        add("destroy", Op::destroy);
        add("count", Op::count);
        add("insert", Op::insert);
        add("find", Op::find);
        add("delete", Op::erase);
        add("clear", Op::clear);
        add("foreach", Op::visit);
        if (!family.set && family.key == Key::string) add("entry", Op::entry);
    }
}

} // namespace alchemy
