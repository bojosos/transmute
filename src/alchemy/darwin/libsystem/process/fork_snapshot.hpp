#pragma once

// Guest state carried by a process fork. The envelope and descriptors are
// handled by launch.cpp. No C++ object layouts, host pointers or JIT code
// are serialized. A failed restore exits before acknowledging the parent.
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/process/scheduling.hpp"
#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/objc_runtime.hpp"

#include <cstring>

namespace alchemy {

class ForkSnapshot {
public:
    // Held until the new process acknowledges its restore. Duplicating
    // a section alone does not pin a removed segment within a SysV pool.
    struct Resources {
        std::vector<host::OwnedHandle> sections;
        std::vector<ProcessContext::NamedSemaphore> semaphores;
        std::vector<std::shared_ptr<void>> attachments;
    };

private:
    static constexpr std::uint64_t version = 0x504b524f464d4c41ULL;
    static constexpr std::uint64_t pty_tag = 0x31305954504d4c41ULL; // ALMPTY01
    static constexpr std::size_t max_ranges = 65536;
    using Memory = transmute::GuestMemory;
    using Range = std::pair<std::uint64_t, std::uint64_t>;

    struct Writer {
        std::vector<std::uint8_t> data;
        std::span<std::uint8_t> append(std::uint64_t size) {
            if (size > max_fork_snapshot_size - data.size()) throw ProcessError(12, "fork snapshot exceeds 64 MiB");
            const auto offset = data.size();
            data.resize(offset + static_cast<std::size_t>(size));
            return std::span(data).subspan(offset);
        }
        void word(std::uint64_t value) {
            auto bytes = append(8);
            for (auto& byte : bytes) { byte = static_cast<std::uint8_t>(value); value >>= 8; }
        }
        void bytes(Memory& memory, std::uint64_t address, std::uint64_t size) {
            if (size) memory.read_bytes(address, append(size));
        }
    };

    struct Reader {
        std::span<const std::uint8_t> data;
        [[noreturn]] static void bad() { throw std::runtime_error("invalid Alchemy fork snapshot"); }
        std::span<const std::uint8_t> take(std::uint64_t size) {
            if (size > data.size()) bad();
            const auto bytes = data.first(static_cast<std::size_t>(size));
            data = data.subspan(bytes.size());
            return bytes;
        }
        std::uint64_t word() {
            auto bytes = take(8);
            std::uint64_t value = 0;
            for (unsigned i = 0; i != 8; ++i) value |= static_cast<std::uint64_t>(bytes[i]) << (8 * i);
            return value;
        }
        std::uint32_t count(std::uint32_t maximum = static_cast<std::uint32_t>(max_ranges)) {
            const auto value = word();
            if (value > maximum) bad();
            return static_cast<std::uint32_t>(value);
        }
        void expect(std::uint64_t value, const char* field) {
            const auto parent = word();
            if (parent != value) throw std::runtime_error(std::string("fork layout mismatch for ") + field +
                " (parent " + std::to_string(parent) + ", child " + std::to_string(value) + ")");
        }
        Range stack() {
            expect(version, "version");
            const auto lower = word(), upper = word();
            if (lower >= upper || upper - lower > (1ULL << 30)) bad();
            return {lower, upper};
        }
    };

    static void write_tags(Writer& out, const ProcessContext& context) {
        const auto& tags = context.objc_tags;
        out.word(tags.has_value());
        if (!tags) return;
        out.word(tags->enabled);
        out.word(tags->obfuscator);
        std::ranges::copy(tags->permutation, out.append(tags->permutation.size()).begin());
    }

    static std::optional<ProcessContext::ObjcTags> read_tags(Reader& in) {
        if (!in.count(1)) return std::nullopt;
        ProcessContext::ObjcTags tags;
        tags.enabled = in.count(1) != 0;
        tags.obfuscator = in.word();
        if ((tags.obfuscator & 0xc000000000000007ULL) || (!tags.enabled && tags.obfuscator)) Reader::bad();
        const auto bytes = in.take(tags.permutation.size());
        unsigned seen{};
        for (std::size_t i = 0; i < bytes.size(); ++i) {
            const auto slot = bytes[i];
            if (slot > 7 || (seen & (1U << slot)) || (i == 7 && slot != 7) ||
                (!tags.obfuscator && slot != i)) Reader::bad();
            seen |= 1U << slot;
            tags.permutation[i] = slot;
        }
        return tags;
    }

    // A guest block inherited from malloc now owns a guest mapping. Register
    // it with the normal release path, never with the child's native heap.
    static void map_block(ProcessContext& context, std::uint64_t address, std::span<const std::uint8_t> bytes) {
        context.reserve_fork_guest(address, std::max<std::size_t>(1, bytes.size()));
        if (!bytes.empty()) context.main_engine().write_bytes(address, bytes);
    }

    // Resumed peers may close the last handle before the child attaches.
    // Keep the open records alive in the caller, independent of the guest
    // cells. Only the identity travels. The permit count stays shared.
    static void write_semaphores(Writer& out, ProcessContext& context,
                                 std::vector<ProcessContext::NamedSemaphore>& pins) {
        const auto count = context.open_named_semaphores.load();
        if (count > max_ranges) throw ProcessError(12, "too many named semaphores at fork");
        out.word(count);
        if (!count) return;
        if (!context.capture_named_semaphores) throw ProcessError(45, "missing semaphore provider at fork");
        pins = context.capture_named_semaphores();
        if (pins.size() != count) throw ProcessError(45, "named semaphore set changed at fork");
        for (const auto& handle : pins) {
            if (!handle.pin) throw ProcessError(45, "missing semaphore reference at fork");
            out.word(handle.address);
            out.word(handle.slot);
            out.word(handle.generation);
            out.bytes(context.main_engine(), handle.address, 8);
        }
    }

    static void read_semaphores(Reader& in, ProcessContext& context) {
        const auto count = in.count();
        if (!count) return;
        if (!context.restore_named_semaphores || context.open_named_semaphores)
            Reader::bad();
        std::vector<ProcessContext::NamedSemaphore> handles;
        handles.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            const ProcessContext::NamedSemaphore handle{in.word(), in.count(UINT32_MAX), in.word(), {}};
            if (!handle.generation || !handle.address || (handle.address & 15) ||
                (!handles.empty() && handle.address <= handles.back().address)) Reader::bad();
            map_block(context, handle.address, in.take(8));
            handles.push_back(handle);
        }
        if (!context.restore_named_semaphores(handles) || context.open_named_semaphores != count) Reader::bad();
    }

    // A vanished worker can have published a pointer to a stack variable,
    // errno, TSD or TLS. Map those bytes privately. No scheduler records,
    // provider locks, cleanup callbacks or runnable continuations cross over.
    using PeerRange = DarwinThreads::ForkRange;
    static constexpr std::size_t stack_page = 4096;
    // Cover a full roster of default Darwin pthread stacks while bounding
    // both work in the parent and zero-page expansion in a fresh child.
    static constexpr std::uint64_t max_peer_stacks = 1ULL << 30;
    static bool valid_peer_range(const PeerRange& range) {
        const auto mask = range.stack ? stack_page - 1 : 15ULL;
        return range.address && !(range.address & mask) && range.size &&
               range.size <= UINT64_MAX - range.address &&
               (!range.stack || !(range.size & mask));
    }
    // Copy every nonzero page, including stale data below the current SP.
    // A guest may still hold a pointer to any byte of the mapping. Reserve
    // the whole stack at restore so even empty pages retain their address.
    static void write_peer_stack(Writer& out, Memory& memory, const PeerRange& range) {
        const auto pages = static_cast<std::size_t>(range.size / stack_page);
        const auto bitmap = out.data.size();
        out.append((pages + 7) / 8);
        static constexpr std::array<std::uint8_t, stack_page> zero{};
        std::array<std::uint8_t, stack_page> bytes;
        for (std::size_t i = 0; i < pages; ++i) {
            memory.read_bytes(range.address + i * stack_page, bytes);
            if (bytes == zero) continue;
            out.data[bitmap + i / 8] |= static_cast<std::uint8_t>(1U << (i % 8));
            std::ranges::copy(bytes, out.append(stack_page).begin());
        }
    }
    static void read_peer_stack(Reader& in, ProcessContext& context, const PeerRange& range) {
        const auto pages = static_cast<std::size_t>(range.size / stack_page);
        const auto bitmap = in.take((pages + 7) / 8);
        if (pages % 8 && (bitmap.back() >> (pages % 8))) Reader::bad();
        context.reserve_fork_guest(range.address, static_cast<std::size_t>(range.size));
        for (std::size_t i = 0; i < pages; ++i)
            if (bitmap[i / 8] & (1U << (i % 8)))
                context.main_engine().write_bytes(range.address + i * stack_page, in.take(stack_page));
    }
    static void write_peers(Writer& out, ProcessContext& context, std::span<const PeerRange> inherited,
                            std::span<const PeerRange> fresh) {
        if (inherited.size() > max_ranges || fresh.size() > max_ranges - inherited.size())
            throw ProcessError(12, "too many private thread ranges at fork");
        {
            std::lock_guard lock(context.mutex_);
            if (context.next_thread_ > 0x7fffffff) throw ProcessError(45, "pthread identity space exhausted at fork");
            out.word(context.next_thread_);
        }
        out.word(inherited.size() + fresh.size());
        auto remaining = max_peer_stacks;
        for (const auto ranges : {inherited, fresh}) for (const auto& range : ranges) {
            if (!valid_peer_range(range)) throw ProcessError(45, "invalid pthread storage at fork");
            out.word(range.address);
            out.word(range.size);
            out.word(range.stack);
            if (range.stack) {
                if (range.size > remaining) throw ProcessError(12, "too much peer stack memory at fork");
                remaining -= range.size;
                write_peer_stack(out, context.main_engine(), range);
            } else out.bytes(context.main_engine(), range.address, range.size);
        }
    }
    static void read_peers(Reader& in, ProcessContext& context, std::vector<PeerRange>& ranges,
                           std::array<Range, 2> bootstrap) {
        const auto next = in.count(0x7fffffff);
        if (next < context.next_thread_ || !ranges.empty()) Reader::bad();
        context.next_thread_ = next;
        const auto count = in.count();
        ranges.reserve(count);
        auto remaining = max_peer_stacks;
        for (std::uint32_t i = 0; i < count; ++i) {
            const PeerRange range{in.word(), in.word(), in.count(1) != 0};
            if (!valid_peer_range(range)) Reader::bad();
            // reserve_fork_guest also rejects overlaps with previous ranges
            // and the child's own stack, image and provider allocations.
            if (range.stack) {
                if (range.size > remaining) Reader::bad();
                remaining -= range.size;
                read_peer_stack(in, context, range);
            } else {
                // A pthread caller takes over the child's main engine. Only
                // the two known bootstrap allocations may already exist, and
                // both must occur exactly once among the vanished peers.
                const auto existing = std::ranges::find(bootstrap, Range{range.address, range.size});
                const auto bytes = in.take(range.size);
                if (existing == bootstrap.end()) map_block(context, range.address, bytes);
                else {
                    context.main_engine().write_bytes(range.address, bytes);
                    *existing = {};
                }
            }
            ranges.push_back(range);
        }
        if (bootstrap[0].first || bootstrap[1].first) Reader::bad();
    }

    static void write_caller(Writer& out, ProcessContext& context, const ThreadContext& thread,
                             DarwinThreads* threads) {
        const auto worker = context.fork_pthread_entry || thread.engine != &context.main_engine();
        out.word(worker);
        if (!worker) return;
        if (!threads || !thread.pthread_storage) throw ProcessError(45, "missing calling pthread at fork");
        out.word(thread.engine->read64(thread.pthread_storage));
        out.word(thread.errno_address);
        out.word(threads->fork_caller_stack_size());
    }

    static std::array<Range, 2> read_caller(Reader& in, ProcessContext& context, ThreadContext& thread,
                                            DarwinThreads* threads, std::uint64_t stack_size) {
        context.fork_pthread_entry = in.count(1) != 0;
        if (!context.fork_pthread_entry) return {};
        const auto handle = in.word(), error = in.word(), requested = in.word();
        if (!threads || !thread.pthread_storage || !requested || requested > stack_size ||
            !valid_peer_range({handle, ThreadContext::pthread_object_size, false}) ||
            !valid_peer_range({error, 8, false})) Reader::bad();
        const auto original = context.main_engine().read64(thread.pthread_storage);
        const auto original_error = thread.errno_address;
        if (!original || !original_error) Reader::bad();
        context.reserve_fork_guest(handle, ThreadContext::pthread_object_size);
        context.reserve_fork_guest(error, 8);
        context.main_stack_size = requested;
        thread.errno_address = error;
        threads->restore_fork_caller(handle);
        return {Range{original, ThreadContext::pthread_object_size}, Range{original_error, 8}};
    }

    // Guest pointers into the provider metadata must keep their addresses.
    // Rebuild these pages from the child's registered providers, never from
    // bytes supplied by the parent or from a new dlopen.
    static void write_provider_images(Writer& out, const ProcessContext& context) {
        std::lock_guard lock(context.mutex_);
        if (context.provider_images_.size() > max_ranges) throw ProcessError(12, "too many provider images at fork");
        out.word(context.provider_images_.size());
        for (const auto& [library, image] : context.provider_images_) {
            out.word(image.header);
            out.word(library.size());
            auto name = out.append(library.size());
            std::copy(library.begin(), library.end(), name.begin());
        }
    }

    static void read_provider_images(Reader& in, ProcessContext& context) {
        std::lock_guard lock(context.mutex_);
        const auto count = in.count();
        std::string_view previous;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto header = in.word();
            const auto bytes = in.take(in.count(4096));
            if (header < 0x100000000ULL || bytes.empty()) Reader::bad();
            const std::string_view library(reinterpret_cast<const char*>(bytes.data()), bytes.size());
            if (library <= previous || !context.provider_image_locked(library, header)) Reader::bad();
            previous = library;
        }
        if (context.provider_images_.size() != count) Reader::bad();
    }

    // Guest stack frames keep opaque pool tokens, including the first
    // placeholder (1). Preserve the issuer too: a recently popped token
    // can be newer than every token left on the stack.
    static void write_pools(Writer& out, const ProcessContext& context, const ThreadContext& thread) {
        if (thread.autorelease_pools.size() > max_ranges) throw ProcessError(12, "too many autorelease pools at fork");
        if (!thread.unpooled_autoreleases.empty()) throw ProcessError(45, "unpooled autoreleases at fork");
        out.word(context.next_pool_token_.load(std::memory_order_relaxed));
        out.word(thread.autorelease_storage);
        out.word(thread.autorelease_pools.size());
        for (const auto& pool : thread.autorelease_pools) {
            if (!pool.objects.empty()) throw ProcessError(45, "pending autoreleases at fork");
            out.word(pool.token);
        }
    }

    static void read_pools(Reader& in, ProcessContext& context, ThreadContext& thread) {
        const auto next = in.word();
        if (next < context.next_pool_token_.load(std::memory_order_relaxed) || next == UINT64_MAX ||
            !thread.autorelease_pools.empty() || !thread.unpooled_autoreleases.empty()) Reader::bad();
        thread.autorelease_storage = in.count(1) != 0;
        const auto count = in.count();
        thread.autorelease_pools.reserve(count);
        std::uint64_t previous{};
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto token = in.word();
            if (token <= previous || token >= next || (token != 1 && !thread.autorelease_storage)) Reader::bad();
            thread.autorelease_pools.push_back({token, {}});
            previous = token;
        }
        context.next_pool_token_.store(next, std::memory_order_relaxed);
    }

    // The slow guest message dispatcher owns a fixed save area. Its
    // continuation and matching empty pool must both still be live.
    static bool valid_initializer(const ObjcRuntime::ForkState::Initializer& init, const ThreadContext& thread,
                                  std::uint64_t sp, std::uint64_t upper) {
        return !(init.frame & 15) && sp <= init.frame && init.frame <= upper && upper - init.frame >= 224 &&
               !thread.autorelease_pools.empty() && thread.autorelease_pools.back().token == init.pool;
    }

    // The guest may have kept the addresses of these cells, replaced their
    // values or edited the loader's original program name in place.
    static bool valid_crt(const ProcessContext::CrtCells& cells) {
        const bool pair = (cells.argc && cells.argv) || (!cells.argc && !cells.argv);
        return pair && cells.progname && cells.initial_name && cells.initial_name_size;
    }

    static void write_crt(Writer& out, Memory& memory, const ProcessContext::CrtCells& cells) {
        if (!valid_crt(cells)) throw ProcessError(45, "incomplete CRT globals at fork");
        for (const auto cell : {cells.argc, cells.argv}) {
            out.word(cell);
            if (cell) out.bytes(memory, cell, 8);
        }
        out.word(cells.progname);
        out.word(cells.initial_name);
        out.word(cells.initial_name_size);
        out.word(memory.read64(cells.progname));
        out.bytes(memory, cells.initial_name, cells.initial_name_size);
    }

    static void read_crt(Reader& in, Memory& memory, ProcessContext& context) {
        auto& cells = context.crt_cells;
        // Lazy cells normally have no child allocation yet. Never overwrite
        // a different allocation that happens to occupy a parent's address.
        for (auto* cell : {&cells.argc, &cells.argv}) {
            const auto address = in.word();
            if ((address & 7) || (*cell && address != *cell)) Reader::bad();
            if (!address) continue;
            const auto bytes = in.take(8);
            if (*cell) memory.write_bytes(*cell, bytes);
            else map_block(context, address, bytes);
            *cell = address;
        }
        if (!valid_crt(cells)) Reader::bad();
        in.expect(cells.progname, "program name cell");
        in.expect(cells.initial_name, "program name buffer");
        in.expect(cells.initial_name_size, "program name size");
        const auto name = in.word();
        memory.write_bytes(cells.initial_name, in.take(cells.initial_name_size));
        // The target may be a stack, image, heap, TLS or shared-memory
        // address. All these mappings are restored before the CRT cells.
        const auto argv = cells.argv ? memory.read64(cells.argv) : 0;
        try {
            if (argv) validate(memory, argv, 8, false);
            if (name) validate(memory, name, 1, false);
        } catch (const ServiceError&) { Reader::bad(); }
        memory.write64(cells.progname, name);
    }

    // Code from a loaded image is re-created at its original address. An
    // anonymous trampoline or synthetic provider address has no such guarantee.
    static bool valid_fork_handlers(const Memory& memory, std::span<const ImageRuntimeInfo> images,
                                    std::span<const DarwinThreads::ForkHandler> handlers) {
        for (const auto& handler : handlers) {
            for (const auto entry : {handler.prepare, handler.parent, handler.child}) {
                if (!entry) continue;
                const auto code = memory.query_region(entry);
                if ((entry & 3) || !code || !code->mapped || !code->executable ||
                    code->size < 4 || entry - code->base > code->size - 4) return false;
                if (std::none_of(images.begin(), images.end(), [entry](const auto& image) {
                    return std::any_of(image.code_ranges.begin(), image.code_ranges.end(), [entry](const auto& range) {
                        return entry >= range.begin && entry < range.end && range.end - entry >= 4;
                    });
                })) return false;
            }
        }
        return true;
    }

    // Darwin places the pthread handle in slot 0 and the owner token after
    // the array. Keep both of the new thread's own values. The child's
    // provider must have allocated the same guest handle before resumption.
    static void write_keys(Writer& out, Memory& memory, const ThreadContext& thread, DarwinThreads* threads,
                           std::span<const ImageRuntimeInfo> images, std::size_t active) {
        if (!threads || !thread.pthread_storage) throw ProcessError(45, "missing pthread state at fork");
        const auto keys = threads->fork_keys();
        out.word(memory.read64(thread.pthread_storage));
        out.word(keys.scheduling_policy);
        out.word(keys.scheduling_param);
        out.bytes(memory, thread.pthread_storage + 8, (ThreadContext::pthread_slots - 1) * 8);
        const auto objc = thread.owns_objc_storage(memory);
        out.word(objc);
        if (objc) out.bytes(memory, thread.pthread_storage + ThreadContext::objc_offset, ThreadContext::objc_storage_size);
        out.word(keys.next);
        out.word(keys.destructors.size());
        for (const auto& [key, destructor] : keys.destructors) {
            out.word(key);
            out.word(destructor);
            if (key >= ThreadContext::pthread_slots) {
                const auto value = thread.key_values.find(key);
                out.word(value == thread.key_values.end() ? 0 : value->second);
            }
        }
        // Registrations made by prepare handlers are inherited, but their
        // child handlers first participate in the next fork.
        if (active > keys.handlers.size() || keys.handlers.size() > DarwinThreads::max_fork_handlers ||
            !valid_fork_handlers(memory, images, keys.handlers))
            throw ProcessError(45, "unrestorable pthread_atfork handler");
        out.word(keys.handlers.size());
        out.word(active);
        for (const auto& handler : keys.handlers) {
            out.word(handler.prepare); out.word(handler.parent); out.word(handler.child);
        }
    }

    static void read_keys(Reader& in, Memory& memory, ThreadContext& thread, DarwinThreads* threads,
                          std::span<const ImageRuntimeInfo> images) {
        if (!threads || !thread.pthread_storage) Reader::bad();
        in.expect(memory.read64(thread.pthread_storage), "pthread handle");
        DarwinThreads::ForkKeys keys;
        keys.scheduling_policy = in.count(pthread_sched::fifo);
        keys.scheduling_param = in.word();
        if (!pthread_sched::valid_policy(keys.scheduling_policy) ||
            static_cast<std::uint32_t>(keys.scheduling_param) > pthread_sched::max_kernel_priority) Reader::bad();
        memory.write_bytes(thread.pthread_storage + 8, in.take((ThreadContext::pthread_slots - 1) * 8));
        if (in.count(1)) {
            memory.write_bytes(thread.pthread_storage + ThreadContext::objc_offset, in.take(ThreadContext::objc_storage_size));
            thread.bind_objc_storage(memory);
        }
        keys.next = in.word();
        if (keys.next < keys.first_dynamic || keys.next > UINT64_MAX - 512) Reader::bad();
        thread.key_values.clear();
        unsigned dynamic = 0;
        for (auto count = in.count(ThreadContext::pthread_slots - 1); count; --count) {
            const auto key = in.word(), destructor = in.word();
            if (!key || key >= keys.next || !keys.destructors.emplace(key, destructor).second) Reader::bad();
            if (key >= keys.first_dynamic && ++dynamic > 512) Reader::bad();
            if (key >= ThreadContext::pthread_slots) {
                const auto value = in.word();
                if (value) thread.key_values.emplace(key, value);
            }
        }
        const auto count = in.count(DarwinThreads::max_fork_handlers);
        const auto active = in.count(count);
        keys.handlers.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) keys.handlers.push_back({in.word(), in.word(), in.word()});
        if (!valid_fork_handlers(memory, images, keys.handlers)) Reader::bad();
        threads->restore_fork_keys(std::move(keys), active);
    }

public:
    // Saving a split stack must never restore over a shared or unrelated
    // mapping. A private VM reservation can contain a Mach remap alias.
    static bool private_stack(const DarwinVmSpace& space, std::uint64_t begin, std::uint64_t end) {
        std::lock_guard lock(space.mutex_);
        if (begin >= end || !space.owns(begin, end)) return false;
        auto& engine = space.context_.main_engine();
        for (auto address = begin; address < end;) {
            const auto info = engine_region_from(engine, address);
            if (!info || info->base > address || !info->readable || !info->writable || info->executable ||
                info->size <= address - info->base) return false;
            std::uint64_t offset{}, extent{};
            bool writable{};
            if (const auto alias = engine_duplicate_section(engine, address, offset, extent, writable)) {
                host::close(host::Handle{reinterpret_cast<std::uintptr_t>(alias)});
                return false;
            }
            address += std::min(end - address, info->size - (address - info->base));
        }
        return true;
    }

    static std::uint64_t tls_size(const std::vector<ImageRuntimeInfo>& images, std::uint64_t module) {
        for (const auto& image : images) for (const auto& tls : image.tls)
            if (tls.module_id == module && tls.zero_fill_size <= UINT64_MAX - tls.initial_data.size())
                return tls.initial_data.size() + tls.zero_fill_size;
        throw std::runtime_error("fork cannot locate the guest TLS template");
    }

private:
    static std::vector<Range> writable_sections(Memory& memory, const ImageRuntimeInfo& image) {
        std::vector<Range> ranges;
        for (const auto& section : image.sections) {
            if (!section.size) continue;
            // These slots belong to the child's loader. In particular a
            // thread-local descriptor can point at a generated TLV stub at a
            // different address, even for an identical Mach-O slide. The
            // thread's actual values are copied separately below.
            const auto type = section.flags & 0xffU;
            if (type == 0x6 || type == 0x7 || type == 0x10 || type == 0x13 || type == 0x14) continue;
            const auto region = memory.query_region(section.address);
            if (!region || !region->mapped) throw ProcessError(45, "unmapped section in fork image");
            if (!region->writable) continue;
            if (!region->readable || section.size > region->base + region->size - section.address)
                throw ProcessError(45, "inaccessible section in fork image");
            ranges.emplace_back(section.address, section.size);
        }
        return ranges;
    }

    static void write_vm(Writer& out, DarwinVmSpace& space) {
        std::lock_guard lock(space.mutex_);
        auto& engine = space.context_.main_engine();
        // A single owned extent may span several protection runs.
        std::vector<std::array<std::uint64_t, 3>> runs;
        for (const auto& [begin, end] : space.owned_) {
            for (auto address = begin; address < end;) {
                const auto info = engine_region_from(engine, address);
                std::uint64_t offset{}, extent{};
                bool writable{};
                if (const auto alias = engine_duplicate_section(engine, address, offset, extent, writable)) {
                    host::close(host::Handle{reinterpret_cast<std::uintptr_t>(alias)});
                    throw ProcessError(45, "cannot clone a Mach VM alias as private memory");
                }
                if (!info || info->base > address || !info->readable || info->executable ||
                    info->size <= address - info->base || runs.size() >= max_ranges)
                    throw ProcessError(45, "unsupported protection in private fork mapping");
                const auto size = std::min(end - address, info->size - (address - info->base));
                if (size % darwin_arm64_page_size) throw ProcessError(45, "unaligned private fork mapping");
                runs.push_back({address, size, info->writable ? 3ULL : 1ULL});
                address += size;
            }
        }
        out.word(runs.size());
        for (const auto& [address, size, protection] : runs) {
            out.word(address); out.word(size); out.word(protection);
            out.bytes(engine, address, size);
        }
    }

    static void read_vm(Reader& in, DarwinVmSpace& space) {
        auto& engine = space.context_.main_engine();
        for (auto count = in.count(); count; --count) {
            const auto address = in.word(), size = in.word(), protection = in.word();
            if (!size || (address | size) % darwin_arm64_page_size || size > UINT64_MAX - address ||
                (protection != 1 && protection != 3)) Reader::bad();
            const auto bytes = in.take(size);
            if (!engine.is_range_available(address, size)) {
                if (engine_fork_host_conflict(engine, address, size)) throw ForkImageConflict{};
                throw std::runtime_error("fork child private mapping collision");
            }
            try {
                // MAP_PRIVATE | MAP_FIXED | MAP_ANON, in unowned memory only.
                if (space.map(address, size, 3, 0x1012) != address) Reader::bad();
                engine.write_bytes(address, bytes);
                if (protection != 3 && !space.protect(address, size, protection)) Reader::bad();
            } catch (const DarwinVmError&) {
                throw std::runtime_error("fork child could not restore private mapping");
            }
        }
    }

    template<class Services>
    static void write_sections(Writer& out, Services& services, Resources& resources) {
        auto& sections = resources.sections;
        auto& engine = services.context.main_engine();
        if (services.mappings.size() > 4096) throw ProcessError(12, "too many shared mappings for fork");
        out.word(services.mappings.size());
        sections.reserve(services.mappings.size());
        for (const auto& [address, mapping] : services.mappings) {
            const auto info = engine.query_region(address);
            if (!mapping.section || !info || info->base != address || info->size != mapping.size ||
                !mapping.view || mapping.view > mapping.size || mapping.object.size() > 1024)
                throw ProcessError(45, "unsupported shared mapping at fork");
            std::uint64_t offset{}, size{};
            bool writable{};
            const auto raw = engine_duplicate_section(engine, address, offset, size, writable);
            const host::OwnedHandle copy(host::Handle{reinterpret_cast<std::uintptr_t>(raw)});
            if (!copy || offset != mapping.file_offset || (info->writable && !writable))
                throw ProcessError(45, "cannot export shared mapping at fork");
            const auto inherited = host::process::inheritable(copy.get());
            if (!inherited) throw ProcessError(12, "cannot pass shared mapping to fork child");
            sections.emplace_back(*inherited);
            if (mapping.sysv) resources.attachments.emplace_back(mapping.sysv);
            out.word(inherited->value); out.word(address); out.word(mapping.size);
            out.word(offset); out.word(mapping.view);
            out.word(writable); out.word(info->readable); out.word(info->writable);
            out.word(mapping.object.size());
            auto bytes = out.append(mapping.object.size());
            std::copy(mapping.object.begin(), mapping.object.end(), bytes.begin());
        }
    }

    template<class Services>
    static void read_sections(Reader& in, Services& services, const ChildLaunch& launch) {
        auto& engine = services.context.main_engine();
        std::set<std::uint64_t> handles;
        if (launch.ready_event) handles.insert(launch.ready_event->get().value);
        for (const auto& fd : launch.fds) {
            handles.insert(fd.handle);
            if (fd.terminal_section) handles.insert(fd.terminal_section);
        }
        // Status pages have already moved from the launch to the descriptor
        // table. They are host resources, never inherited guest mappings.
        for (const auto& entry : services.files) {
            const auto& status = entry.second->stream_status;
            if (const auto section = status ? status->section_handle() : 0) handles.insert(section);
        }
        for (auto count = in.count(4096); count; --count) {
            const auto handle = in.word(), address = in.word(), size = in.word();
            if (!handle || !handles.insert(handle).second) Reader::bad();
            const host::OwnedHandle owned(host::Handle{static_cast<std::uintptr_t>(handle)});
            const auto offset = in.word(), view = in.word();
            const bool can_write = in.count(1) != 0, readable = in.count(1) != 0, writable = in.count(1) != 0;
            const auto name = in.take(in.count(1024));
            if (!size || !view || view > size || (address | size | offset) % darwin_arm64_page_size ||
                address < 0x100000000ULL || size > UINT64_MAX - address || view > UINT64_MAX - offset ||
                (writable && !can_write)) Reader::bad();
            if (engine_fork_host_conflict(engine, address, size)) throw ForkImageConflict{};
            const auto mapped = engine_map_section(engine, address, size, reinterpret_cast<void*>(owned.get().value),
                                                   offset, view, can_write, readable, writable);
            if (!mapped || *mapped != address) throw std::runtime_error("fork shared mapping address conflict");
            typename Services::Mapping mapping{
                size, false, true, can_write, std::string(name.begin(), name.end()), offset, view};
            services.restore_sysv_attachment(owned.get(), address, mapping);
            services.mappings.emplace(address, std::move(mapping));
            services.section_mappings.fetch_add(1);
        }
    }

public:
    template<class Engine>
    static DarwinServices::ForkLayout prepare(Engine& engine, const ChildLaunch& launch) {
        if constexpr (requires { engine.prepare_fork_stack(0, 0); }) {
            Reader in{launch.fork_snapshot};
            const auto [lower, upper] = in.stack();
            // Still before guest code or acknowledgement. Reuse the
            // loader's single placement retry for a fixed stack conflict.
            if (!engine.prepare_fork_stack(lower, upper)) throw ForkImageConflict{};
            std::vector<std::uint64_t> bases(in.count());
            for (auto& base : bases) {
                base = in.word();
                if (base < 0x100000000ULL || (base & (darwin_arm64_page_size - 1))) Reader::bad();
            }
            return {std::move(bases), read_tags(in)};
        } else throw std::runtime_error("process fork requires alchemy-fx");
    }

    // The three standard FILEs have fixed startup addresses. The others are
    // separate guest allocations, outside the malloc snapshot. Rebuild each
    // public prefix and lock without flushing or reopening the descriptor.
    // The caller holds services.mutex after verifying a single guest thread.
    // A DIR has a private listing and a libc position separate from the
    // descriptor's getdirentries offset. A fresh scan after fork could see
    // different names, and a guest can still hold the last readdir result.
    template<class Services, class Table>
    static void write_directories(Writer& out, Services& services, const Table& table, Memory& memory) {
        if (services.directories.size() > table.slots.size()) throw ProcessError(45, "orphan DIR at fork");
        out.word(services.directories.size());
        std::set<int> descriptors;
        std::size_t remaining = max_ranges;
        for (const auto& [address, dir] : services.directories) {
            if (!dir.descriptor || !descriptors.insert(*dir.descriptor).second)
                throw ProcessError(45, "missing or reused DIR descriptor at fork");
            const auto slot = table.slots.find(*dir.descriptor);
            if (slot == table.slots.end() || !slot->second.file->directory ||
                memory.read64(address) != 0x414c434844495221ULL || dir.at > dir.size())
                throw ProcessError(45, "invalid directory stream at fork");
            if (dir.entries.size() > remaining) throw ProcessError(12, "too many DIR entries for fork");
            remaining -= dir.entries.size();
            out.word(address); out.word(dir.buffer); out.word(static_cast<unsigned>(*dir.descriptor));
            out.word(dir.inode_seed); out.word(dir.at); out.word(dir.entries.size());
            out.bytes(memory, address, 16); out.bytes(memory, dir.buffer, 1048);
            for (const auto& entry : dir.entries) {
                if (entry.name.empty() || entry.name.size() > 1023) throw ProcessError(45, "invalid DIR entry at fork");
                out.word(entry.type); out.word(entry.name.size());
                std::memcpy(out.append(entry.name.size()).data(), entry.name.data(), entry.name.size());
            }
        }
    }

    template<class Services>
    static void read_directories(Reader& in, Services& services, Memory& memory) {
        if (!services.directories.empty()) Reader::bad();
        std::set<int> descriptors;
        auto remaining = static_cast<std::uint32_t>(max_ranges);
        for (auto count = in.count(4096); count; --count) {
            const auto address = in.word(), buffer = in.word();
            const auto fd = static_cast<int>(in.count(4095));
            const auto slot = services.files.find(fd);
            if (address < 0x100000000ULL || buffer < 0x100000000ULL || ((address | buffer) & 15) ||
                slot == services.files.end() || !slot->second->directory || !descriptors.insert(fd).second)
                Reader::bad();
            typename Services::Directory dir;
            dir.buffer = buffer; dir.descriptor = fd;
            dir.inode_seed = in.word(); dir.at = in.count(remaining + 2);
            const auto entries = in.count(remaining);
            if (dir.at > entries + 2) Reader::bad();
            remaining -= entries;
            services.context.reserve_fork_guest(address, 16);
            services.context.reserve_fork_guest(buffer, 1048);
            memory.write_bytes(address, in.take(16));
            memory.write_bytes(buffer, in.take(1048));
            if (memory.read64(address) != 0x414c434844495221ULL) Reader::bad();
            dir.entries.reserve(entries);
            for (std::uint32_t i = 0; i < entries; ++i) {
                const auto type = static_cast<std::uint8_t>(in.count(255));
                const auto bytes = in.take(in.count(1023));
                if (bytes.empty()) Reader::bad();
                std::string name(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                if (name.find('/') != name.npos || name.find('\0') != name.npos) Reader::bad();
                dir.entries.push_back({std::move(name), type});
            }
            if (!services.directories.emplace(address, std::move(dir)).second) Reader::bad();
        }
    }

    template<class Services, class Table>
    static void write_stdio(Writer& out, Services& services, const Table& table, Memory& memory) {
        if (services.pending_streams) throw ProcessError(45, "unfinished FILE at fork");
        if (services.streams.size() > max_ranges) throw ProcessError(12, "too many streams for fork");
        const auto& standard = services.standard_streams;
        for (const auto address : standard) out.word(address);
        out.word(services.streams.size());
        for (const auto& [address, stream] : services.streams) {
            if (stream.backend || stream.popen_pid || stream.address != address)
                throw ProcessError(45, "unsupported FILE at fork");
            const auto fixed = std::find(standard.begin(), standard.end(), address);
            if (fixed != standard.end()) {
                if (stream.descriptor != static_cast<int>(fixed - standard.begin()) || !stream.counted)
                    throw ProcessError(45, "reused standard FILE address at fork");
            } else {
                const auto slot = table.slots.find(stream.descriptor);
                if (slot == table.slots.end() || slot->second.file->directory ||
                    slot->second.file->closed || slot->second.file->popen_endpoint ||
                    (memory.read8(address + 18) | (memory.read8(address + 19) << 8)) != stream.descriptor)
                    throw ProcessError(45, "FILE without an inheritable descriptor at fork");
            }
            out.word(address); out.word(static_cast<unsigned>(stream.descriptor)); out.word(stream.counted);
            const auto& buffer = *stream.buffer;
            out.word(buffer.mode); out.word(buffer.data); out.word(buffer.size); out.word(buffer.used); out.word(buffer.owned);
            out.word(static_cast<unsigned>(stream.orientation + 1));
            out.word(static_cast<unsigned>(stream.encoding));
            out.word(stream.pending_bytes);
            // freopen can change the access mode. dup2 alone leaves it alone.
            out.word(memory.read8(address + 16) & 0x1cU);
            out.word(memory.read8(address + 17) & 1U); // __SAPP
            out.word(stream.eof); out.word(stream.error);
            out.word(static_cast<unsigned>(stream.pushed + 1)); // zero is empty, one is a pushed NUL
        }
    }

    template<class Services>
    static void read_stdio(Reader& in, Services& services, Memory& memory) {
        const auto& standard = services.standard_streams;
        for (const auto address : standard) in.expect(address, "standard FILE");
        std::array<bool, 3> present{};
        std::set<std::uint64_t> owned_buffers;
        std::uint64_t previous{};
        for (auto count = in.count(); count; --count) {
            const auto address = in.word();
            if (address < 0x100000000ULL || (address & 15) || address <= previous) Reader::bad();
            previous = address;
            const auto descriptor = static_cast<int>(in.count(4095));
            const bool counted = in.count(1) != 0;
            const auto fixed = std::find(standard.begin(), standard.end(), address);
            if (fixed != standard.end()) {
                const auto index = static_cast<std::size_t>(fixed - standard.begin());
                if (!counted || descriptor != static_cast<int>(index)) Reader::bad();
                present[index] = true;
            } else {
                try {
                    const auto file = services.descriptor_file(descriptor);
                    if (file && (file->closed || file->directory || file->queue)) Reader::bad();
                } catch (const ServiceError&) { Reader::bad(); }
                services.context.reserve_fork_guest(address, guest_file_size);
                memory.fill_bytes(address, 0, guest_file_size);
                auto [it, inserted] = services.streams.try_emplace(address);
                if (!inserted) Reader::bad();
                it->second.address = address;
                it->second.descriptor = descriptor;
                it->second.counted = counted;
                memory.write8(address + 18, static_cast<std::uint8_t>(descriptor));
                memory.write8(address + 19, static_cast<std::uint8_t>(descriptor >> 8));
            }
            auto& stream = services.streams.at(address);
            auto& buffer = *stream.buffer;
            buffer.mode = static_cast<std::uint8_t>(in.count(2));
            buffer.data = in.word();
            buffer.size = in.count(INT32_MAX);
            buffer.used = in.count(buffer.size);
            buffer.owned = in.count(1) != 0;
            if (buffer.mode == 2) {
                if (buffer.data || buffer.used || buffer.owned || buffer.size > 1) Reader::bad();
            } else {
                if (!buffer.data || !buffer.size) Reader::bad();
                if (buffer.owned) {
                    const auto block = services.allocations.find(buffer.data);
                    if (!block || block->size != buffer.size || !owned_buffers.insert(buffer.data).second) Reader::bad();
                }
                try { validate(memory, buffer.data, buffer.size, true); }
                catch (const ServiceError&) { Reader::bad(); }
            }
            stream.orientation = static_cast<int>(in.count(2)) - 1;
            using Encoding = DarwinLocaleServices::Encoding;
            stream.encoding = static_cast<Encoding>(in.count(static_cast<unsigned>(Encoding::euc_jp)));
            if (stream.encoding != Encoding::single_byte && stream.orientation != 1) Reader::bad();
            stream.pending_bytes = static_cast<std::uint32_t>(in.count(0xffffffU));
            if (stream.pending_bytes &&
                DarwinLocaleServices::decode_bytes(stream.encoding, stream.pending_bytes) != DarwinLocaleServices::incomplete)
                Reader::bad();
            const auto access = in.count(0x10);
            const auto append = in.count(1);
            if (access != 4 && access != 8 && access != 16) Reader::bad();
            if (access == 4 && (append || buffer.used)) Reader::bad();
            stream.eof = in.count(1) != 0;
            stream.error = in.count(1) != 0;
            stream.pushed = static_cast<int>(in.count(0x1000000U)) - 1;
            if (stream.pending_bytes && (access == 8 || stream.pushed >= 0 || buffer.used)) Reader::bad();
            if (stream.pushed >= 0) {
                std::array<std::uint8_t, 4> bytes{};
                if (access == 8 || stream.eof ||
                    !DarwinLocaleServices::encode_bytes(stream.encoding, static_cast<std::uint32_t>(stream.pushed), bytes))
                    Reader::bad();
            }
            memory.write8(address + 16, static_cast<std::uint8_t>(access |
                (stream.eof ? 0x20U : 0U) | (stream.error ? 0x40U : 0U)));
            memory.write8(address + 17, static_cast<std::uint8_t>(append));
            services.publish_buffer(memory, stream);
        }
        for (std::size_t index = 0; index < standard.size(); ++index) {
            if (present[index]) continue;
            services.streams.erase(standard[index]);
            services.context.release_guest(standard[index]);
        }
    }

    // A real directory FD can be recreated from its path only while the
    // path still names the object opened by the guest. Never substitute a
    // fresh cursor for a shared offset, snapshot listing or dup alias.
    template<class File>
    static bool pristine_directory(const File& file) {
        if (!file.directory || file.closed || file.directory_cursor || !file.directory_identity) return false;
        const auto info = host::files::metadata(path_text(file.path));
        return info && info->directory && info->created_ns && File::directory_id(*info) == *file.directory_identity;
    }

    // Auto selects a process before creating the CRT and mapping shared
    // memory. Recheck after prepare callbacks, before duplicating handles.
    // Never replay a child in a worker after refusing a process snapshot.
    template<class Services>
    static void check_process_state(Services& services, bool parked, std::uint64_t expected_threads) {
        auto& context = services.context;
        if (dispatch_has_fork_state(context))
            throw ProcessError(45, "live dispatch state at process fork");
        // AIO can still write into guest memory without a guest thread.
        // Its completion path takes the AIO gate before the services lock.
        if (services.has_async_requests())
            throw ProcessError(45, "outstanding asynchronous I/O at process fork");
        // ITIMER_REAL and pending signals stay in the parent. Its helper,
        // including a disarmed one, must be one of the parked siblings.
        // The arming thread's signal mask belongs to a separate identity.
        const auto siblings = parked ? context.thread_identities() : std::vector<std::uint64_t>{};
        const auto caller = parked ? context.current_thread()->identity : 0;
        {
            std::lock_guard lock(services.mutex);
            const auto helper = services.timer_helper;
            if (services.timer_started &&
                (!parked || !helper || helper == caller ||
                 !std::binary_search(siblings.begin(), siblings.end(), helper)))
                throw ProcessError(45, "unparked interval timer at process fork");
        }
        if (!context.auto_process_fork && !parked) return;
        if (context.auto_process_fork &&
            ((&context.calling_engine() != &context.main_engine() && !(parked && services.implicit_process_fork)) ||
             context.threads_seen() != expected_threads))
            throw ProcessError(45, "automatic fork requires a stable caller and pthread roster");
        if (context.dynamic_fork_state)
            throw ProcessError(45, "process fork after dynamic loading");
        if (context.open_fts_handles)
            throw ProcessError(45, "open file hierarchy at process fork");
        std::lock_guard lock(services.mutex);
        if (services.pending_streams ||
            !services.copy_states.empty() || !services.network_results.empty() ||
            !services.network_interface_results.empty() || !services.spawn_actions.empty() ||
            !services.spawn_attributes.empty())
            throw ProcessError(45, "live host library state at process fork");
        // write_stdio checks each stream against the actual fork table,
        // after descriptors that cannot be inherited have been removed.
    }

    template<class Services, class Table>
    static std::vector<std::uint8_t> capture(Services& services, const Table& table, const transmute::CpuState& s,
                                              Resources& resources, std::size_t active_handlers,
                                              const typename Services::PtyPair* pty, const DarwinThreads::ForkPeers& peers) {
        auto& context = services.context;
        auto& engine = context.calling_engine();
        const auto thread = context.current_thread();
        const auto roster = context.thread_identities();
        if (!peers && (&engine != &context.main_engine() || roster.size() != 1))
            throw ProcessError(45, "process fork requires quiescent peers");
        if (thread->objc_initializing_depth &&
            (!thread->in_guest_initializer() || !services.fork_objc ||
             (!peers && context.threads_seen() != 1) || !services.inherited_thread_ranges.empty()))
            throw ProcessError(45, "active Objective-C class initialization at fork");
        if (!thread->objc_exception_handlers.empty())
            throw ProcessError(45, "active Objective-C exception handlers at fork");
        if constexpr (requires { engine.can_snapshot_fork(); }) {
            // A callback's saved outer registers and pending host work are
            // C++ state, even when its guest pool holds no objects.
            if (!engine.can_snapshot_fork()) throw ProcessError(45, "fork inside a host callback");
        }
        if (thread->exiting_process) throw ProcessError(45, "fork during process cleanup");
        if (context.open_objc_hash_tables) throw ProcessError(45, "live Objective-C hash tables at process fork");
        const auto [lower, upper] = engine.stack_bounds();
        if (s.sp < lower || s.sp > upper || (s.sp & 15)) throw ProcessError(45, "fork on an alternate guest stack");
        Writer out;
        out.word(version); out.word(lower); out.word(upper);
        const auto images = context.images();
        out.word(images.size());
        for (const auto& image : images) out.word(image.header);
        write_tags(out, context);
        write_pools(out, context, *thread);
        out.word(s.sp);
        for (auto reg : s.x) out.word(reg);
        for (const auto& reg : s.v) { out.word(reg[0]); out.word(reg[1]); }
        out.word(s.nzcv); out.word(s.fpcr); out.word(s.fpsr);
        out.word(context.startup_argc); out.word(context.startup_argv);
        out.word(engine.read64(services.environment_cell));
        out.bytes(engine, s.sp, upper - s.sp);
        for (const auto& image : images) {
            out.word(image.end); out.word(image.module_id);
            out.word(image.name.size());
            auto path = out.append(image.name.size());
            std::copy(image.name.begin(), image.name.end(), path.begin());
            const auto ranges = writable_sections(engine, image);
            out.word(ranges.size());
            for (const auto& [address, size] : ranges) {
                out.word(address); out.word(size); out.bytes(engine, address, size);
            }
        }
        write_provider_images(out, context);
        ObjcRuntime::ForkState objc;
        std::string objc_refusal;
        const auto parked = peers ? std::span<const std::uint64_t>(roster) : std::span<const std::uint64_t>{};
        if (services.fork_objc && !services.fork_objc->capture_process_fork(objc, &objc_refusal, parked))
            throw ProcessError(45, "unsupported live Objective-C state at fork (" + objc_refusal + ")");
        if (objc.classes.size() > max_ranges) throw ProcessError(12, "too many Objective-C classes for fork");
        out.word(objc.layout);
        out.word(objc.classes.size());
        std::ranges::copy(objc.classes, out.append(objc.classes.size()).begin());
        if (objc.methods.size() > ObjcRuntime::ForkState::max_methods)
            throw ProcessError(12, "too many Objective-C methods for fork");
        out.word(objc.methods.size());
        for (const auto& method : objc.methods) {
            if (method.encoding.size() > ObjcRuntime::ForkState::max_encoding ||
                method.encoding.find('\0') != std::string::npos)
                throw ProcessError(45, "unsupported Objective-C type encoding at fork");
            out.word(method.owner);
            out.word(method.selector);
            out.word(method.implementation);
            out.word(method.descriptor);
            out.word(method.types);
            out.word(method.encoding.size());
            std::ranges::copy(method.encoding, out.append(method.encoding.size()).begin());
        }
        if (objc.initializer.has_value() != (thread->objc_initializing_depth == 1) ||
            (objc.initializer && !valid_initializer(*objc.initializer, *thread, s.sp, upper)))
            throw ProcessError(45, "unrestorable Objective-C initialization frame at fork");
        out.word(objc.initializer.has_value());
        if (objc.initializer) {
            out.word(objc.initializer->owner);
            out.word(objc.initializer->implementation);
            out.word(objc.initializer->frame);
            out.word(objc.initializer->pool);
        }
        std::vector<Range> heap;
        if (!services.allocations.fork_ranges(heap, max_ranges)) throw ProcessError(12, "too many allocations for fork");
        out.word(heap.size());
        for (const auto& [address, size] : heap) {
            out.word(address); out.word(size); out.bytes(engine, address, size);
        }
        write_semaphores(out, context, resources.semaphores);
        write_vm(out, services.vm_space);
        write_caller(out, context, *thread, services.fork_threads);
        write_peers(out, context, services.inherited_thread_ranges, peers.ranges());
        out.word(engine.read32(thread->errno_address));
        write_keys(out, engine, *thread, services.fork_threads, images, active_handlers);
        if (thread->tls_blocks.size() > max_ranges || thread->finalizers.size() > max_ranges)
            throw ProcessError(12, "too many thread-local blocks or finalizers for fork");
        out.word(thread->tls_blocks.size());
        for (const auto& [module, base] : thread->tls_blocks) {
            out.word(module); out.word(base); out.bytes(engine, base, tls_size(images, module));
        }
        out.word(thread->finalizers.size());
        for (const auto& [function, argument] : thread->finalizers) { out.word(function); out.word(argument); }
        {
            std::lock_guard lock(context.mutex_);
            if (context.finalizers_.size() > max_ranges) throw ProcessError(12, "too many exit handlers for fork");
            out.word(context.finalizers_.size());
            for (const auto& item : context.finalizers_) { out.word(item.function); out.word(item.argument); out.word(item.dso); }
            if (context.quick_exit_functions_.size() > max_ranges) throw ProcessError(12, "too many quick-exit handlers for fork");
            out.word(context.quick_exit_functions_.size());
            for (const auto function : context.quick_exit_functions_) out.word(function);
        }
        out.word(table.slots.size());
        for (const auto& [fd, slot] : table.slots) {
            out.word(static_cast<unsigned>(fd)); out.word(slot.cloexec);
            const auto& file = *slot.file;
            out.word(file.directory);
            if (!file.directory) continue;
            if (!pristine_directory(file))
                throw ProcessError(45, "active or unverified directory descriptor at fork");
            out.word(file.guest_root);
            for (const auto value : *file.directory_identity) out.word(value);
        }
        {
            std::lock_guard lock(services.mutex);
            write_directories(out, services, table, engine);
            write_sections(out, services, resources);
            write_stdio(out, services, table, engine);
            for (const auto& action : services.signal_actions) {
                out.word(action.handler); out.word(action.mask); out.word(action.flags);
            }
            const auto& alt = services.alternate_stacks[thread->identity];
            if (alt.active) throw ProcessError(45, "fork in active signal stack");
            out.word(alt.base); out.word(alt.size); out.word(alt.disabled);
            for (const auto& id : services.credential_ids) out.word(id.load());
        }
        write_crt(out, engine, context.crt_cells);
        // Ordinary fork snapshots have no suffix. A forkpty child must first
        // restore both original descriptors for any atfork child handlers.
        if (pty) {
            out.word(pty_tag);
            out.word(static_cast<unsigned>(pty->master));
            out.word(static_cast<unsigned>(pty->slave));
            out.word(pty->terminal->number);
        }
        return std::move(out.data);
    }

    template<class Services, class Engine>
    static void restore(Services& services, Engine& engine, const ChildLaunch& launch) {
        Reader in{launch.fork_snapshot};
        auto& context = services.context;
        const auto thread = context.thread(engine);
        const auto bounds = in.stack();
        if (engine.stack_bounds() != bounds) Reader::bad();
        const auto images = context.images();
        in.expect(images.size(), "image count");
        for (const auto& image : images) in.expect(image.header, "image base");
        if (read_tags(in) != context.objc_tags) Reader::bad();
        read_pools(in, context, *thread);
        transmute::CpuState state{};
        state.sp = in.word();
        if (state.sp < bounds.first || state.sp > bounds.second || (state.sp & 15)) Reader::bad();
        for (auto& reg : state.x) reg = in.word();
        for (auto& reg : state.v) { reg[0] = in.word(); reg[1] = in.word(); }
        state.x[0] = 0;
        state.pc = state.x[30];
        state.nzcv = in.count(UINT32_MAX); state.fpcr = in.count(UINT32_MAX); state.fpsr = in.count(UINT32_MAX);
        context.startup_argc = in.word(); context.startup_argv = in.word();
        const auto environment = in.word();
        engine.write_bytes(state.sp, in.take(bounds.second - state.sp));
        for (const auto& image : images) {
            in.expect(image.end, "image end"); in.expect(image.module_id, "module ID");
            const auto name = in.take(in.word());
            if (std::string_view(reinterpret_cast<const char*>(name.data()), name.size()) != image.name)
                throw std::runtime_error("fork child loaded a different image");
            const auto ranges = writable_sections(engine, image);
            in.expect(ranges.size(), "section count");
            for (const auto& [address, size] : ranges) {
                in.expect(address, "section address"); in.expect(size, "section size");
                engine.write_bytes(address, in.take(size));
            }
        }
        read_provider_images(in, context);
        ObjcRuntime::ForkState objc;
        objc.layout = in.word();
        const auto classes = in.take(in.count());
        objc.classes.assign(classes.begin(), classes.end());
        const auto method_count = in.count(ObjcRuntime::ForkState::max_methods);
        objc.methods.reserve(method_count);
        for (std::uint32_t i = 0; i < method_count; ++i) {
            auto& method = objc.methods.emplace_back();
            method.owner = in.word();
            method.selector = in.word();
            method.implementation = in.word();
            method.descriptor = in.word();
            method.types = in.word();
            const auto encoding = in.take(in.count(ObjcRuntime::ForkState::max_encoding));
            if (std::ranges::find(encoding, 0) != encoding.end()) Reader::bad();
            method.encoding.assign(encoding.begin(), encoding.end());
        }
        if (in.count(1)) {
            objc.initializer = ObjcRuntime::ForkState::Initializer{in.word(), in.word(), in.word(), in.word()};
            if (!valid_initializer(*objc.initializer, *thread, state.sp, bounds.second)) Reader::bad();
        }
        for (auto count = in.count(); count; --count) {
            const auto address = in.word(), size = in.word();
            map_block(context, address, in.take(size));
            services.allocations.insert(address, {size, 0});
        }
        read_semaphores(in, context);
        read_vm(in, services.vm_space);
        const auto bootstrap = read_caller(in, context, *thread, services.fork_threads, bounds.second - bounds.first);
        read_peers(in, context, services.inherited_thread_ranges, bootstrap);
        engine.write32(thread->errno_address, in.count(UINT32_MAX));
        read_keys(in, engine, *thread, services.fork_threads, images);
        // The class initializer owns the inline pthread list entry. Restore
        // its owner only after the guest thread's storage and pools exist.
        if (objc.initializer && (context.threads_seen() != 1 || !thread->owns_objc_storage(engine))) Reader::bad();
        // Every discarded peer contributes its pthread object and errno
        // storage. Their presence also preserves the child policy on refork.
        if (services.fork_objc) services.fork_objc->restore_process_fork(objc, !services.inherited_thread_ranges.empty());
        else if (objc.layout || !objc.classes.empty() || !objc.methods.empty() || objc.initializer) Reader::bad();
        for (auto count = in.count(); count; --count) {
            const auto module = in.word(), base = in.word();
            map_block(context, base, in.take(tls_size(images, module)));
            if (!thread->tls_blocks.emplace(module, base).second) Reader::bad();
        }
        for (auto count = in.count(); count; --count) {
            const auto function = in.word(), argument = in.word();
            thread->finalizers.emplace_back(function, argument);
        }
        context.finalizers_.clear();
        for (auto count = in.count(); count; --count) {
            const auto function = in.word(), argument = in.word(), dso = in.word();
            context.register_finalizer(function, argument, dso);
        }
        context.quick_exit_functions_.clear();
        for (auto count = in.count(); count; --count)
            if (!context.register_quick_exit_function(in.word())) Reader::bad();
        in.expect(launch.fds.size(), "descriptor count");
        for (const auto& fd : launch.fds) {
            in.expect(static_cast<unsigned>(fd.fd), "descriptor number");
            services.set_descriptor_cloexec(fd.fd, in.count(1) != 0);
            const bool directory = fd.kind == ChildFdKind::directory;
            in.expect(directory, "directory descriptor");
            if (!directory) continue;
            const auto entry = services.files.find(fd.fd);
            if (entry == services.files.end() || !pristine_directory(*entry->second)) Reader::bad();
            auto& file = *entry->second;
            file.guest_root = in.count(1) != 0;
            if (file.guest_root && file.path != services.translate_path("/")) Reader::bad();
            for (const auto value : *file.directory_identity) in.expect(value, "directory identity");
        }
        read_directories(in, services, engine);
        read_sections(in, services, launch);
        read_stdio(in, services, engine);
        for (auto& action : services.signal_actions) {
            action.handler = in.word(); action.mask = in.count(UINT32_MAX); action.flags = in.count(UINT32_MAX);
        }
        auto& alt = services.alternate_stacks[thread->identity];
        alt.base = in.word(); alt.size = in.word(); alt.disabled = in.count(1) != 0;
        for (auto& id : services.credential_ids) id = in.count(UINT32_MAX);
        read_crt(in, engine, context);
        if (!in.data.empty()) {
            in.expect(pty_tag, "forkpty continuation");
            const auto master = in.count(4095), slave = in.count(4095);
            const auto number = in.count(UINT32_MAX);
            if (master == slave) Reader::bad();
            typename Services::PtyPair pair{static_cast<int>(master), static_cast<int>(slave), services.terminal_for(number)};
            try { services.check_fork_pty(pair); }
            catch (const ServiceError&) { Reader::bad(); }
            services.pending_fork_pty = std::move(pair);
        }
        if (!in.data.empty()) Reader::bad();
        // The vector and its strings live in the restored private heap or
        // in guest memory supplied by a caller through *_NSGetEnviron().
        // Bind the original pointer without overwriting the caller's data.
        engine.write64(services.environment_cell, environment);
        if constexpr (requires { engine.resume_fork(state); }) {
            engine.resume_fork(state);
            services.publish_signal_masks();
        } else throw std::runtime_error("process fork requires alchemy-fx");
    }
};

} // namespace alchemy
