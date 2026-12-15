// DarwinServices (include/alchemy/darwin_services.hpp): the libSystem core.
// install_all installs everything in its fixed order (the libc core here,
// then fs/files.cpp, process/identity.cpp, net/sockets.cpp,
// process/process_model.cpp and the other libSystem providers).
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/fs/program_stat.hpp"

namespace alchemy {

void DarwinServices::Impl::remove_path(const std::filesystem::path& name, bool directory) {
    // unlink and unlinkat act on the final link itself. This also applies to
    // runtime junctions, hard links and links with no host directory entry.
    libsystem::require_mutable_entry(name, true);
    if (directory && libsystem::symlink_record(name)) throw ServiceError{enotdir};
    if (!directory && libsystem::remove_symlink_record(name)) {
        invalidate_case_cache(name.parent_path());
        notify_vnode_path(name, 0x1);
        return;
    }
    const bool recorded = installed_link(name).has_value();
    const bool link = recorded || is_host_link(name);
    std::error_code error;
    const bool is_directory = !link && std::filesystem::is_directory(name, error);
    if (error) throw ServiceError{host_error(error)};
    if (directory != is_directory) throw ServiceError{directory ? enotdir : eisdir};
    if (directory && !libsystem::symlink_record_names(name).empty()) throw ServiceError{enotempty};
    if (!directory && !link) remove_unix_socket_file(name);
    if (!std::filesystem::remove(name, error)) throw ServiceError{error ? host_error(error) : enoent};
    if (recorded) forget_installed_link(name);
    invalidate_case_cache(name.parent_path());
    notify_vnode_path(name, 0x1);
}

std::uint64_t DarwinServices::Impl::make_directory(const std::filesystem::path& directory) {
    // mkdir and mkdirat test the final name itself. A link occupies it even
    // when its target is absent. Only probe native links if creation failed.
    if (libsystem::symlink_record(directory) || installed_link(directory)) throw ServiceError{eexist};
    libsystem::require_mutable_entry(directory);
    if (const auto created = host::files::create_directory(path_text(directory)); !created) {
        if (created.error() == host::Error::exists || is_host_link(directory)) throw ServiceError{eexist};
        throw ServiceError{file_failure(created.error())};
    }
    invalidate_case_cache(directory.parent_path());
    return 0;
}

std::uint64_t DarwinServices::Impl::change_directory(std::filesystem::path directory, bool open_directory) {
    if (is_random_device(directory)) throw ServiceError{enotdir};
    if (system_directory_at(directory) == SystemDirectory::none) {
        // fchdir already has a verified directory. In particular openat can
        // reach a directory deeper than a single host pathname can express.
        // fchdir must recheck search permission even if the descriptor was
        // opened before chmod revoked access.
        if (open_directory) require_recorded_access(libsystem::explicit_mode(directory), 1);
        else {
            const auto details = host_metadata(directory);
            if (!details.directory) throw ServiceError{enotdir};
            require_recorded_access(details.recorded.permissions, 1);
        }
        // getcwd reports a physical path. Use realpath's spelling even for
        // host junctions, short Windows temp paths and recorded bundle links.
        directory = installed_real_path(directory);
        if (directory.has_relative_path() && !directory.has_filename()) directory = directory.parent_path();
    }
    if (overlay) { overlay->cwd = std::move(directory); return 0; }
    std::lock_guard lock(mutex);
    context.working_directory = std::move(directory);
    process_tree::set_cwd(guest_path_string(context.working_directory));
    return 0;
}

void DarwinServices::Impl::Directory::snapshot(const std::filesystem::path& directory, bool guest_root) {
    // Keep the raw directory stream's stable name hash in both interfaces.
    inode_seed = dirent_hash(guest_path_string(directory) + "/");
    if (const auto error = libsystem::snapshot_directory(directory, guest_root, entries)) throw ServiceError{error};
}

std::uint32_t libsystem::snapshot_directory(const std::filesystem::path& directory, bool guest_root,
                                           std::vector<DirectoryEntry>& entries) {
    if (system_file_at(directory)) return enotdir;
#ifdef _WIN32
    // A built-in tool can request the guest mount directly, before a Darwin
    // directory descriptor has materialized its backing directory.
    if (directory == "/Volumes" && !guest_root_mapping().host_generic.empty()) {
        const auto roots = host::files::volume_roots();
        if (!roots) return file_failure(roots.error());
        for (const auto& value : *roots)
            if (value.size() >= 2 && value[1] == ':' && std::isalpha(static_cast<unsigned char>(value[0])))
                entries.push_back({std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(value[0])))), 4});
        return 0;
    }
#endif
    if (const auto provider = system_directory_at(directory); provider != SystemDirectory::none) {
        for (const auto& entry : libsystem::system_children(provider))
            entries.push_back({entry.name, static_cast<std::uint8_t>(entry.directory ? 4 : 8)});
        return 0;
    }
    // Keep virtual links in the same snapshot as host entries so telldir,
    // seekdir, rewinddir and FTS all see a consistent list and d_type.
    auto links = libsystem::symlink_record_names(directory);
    std::error_code error;
    for (std::filesystem::directory_iterator it(directory, error), end; !error && it != end; it.increment(error)) {
        if (!links.empty() && libsystem::symlink_record(it->path())) continue;
        std::error_code status_error;
        const auto status = it->symlink_status(status_error);
        std::uint8_t type = 0;
        if (std::filesystem::is_symlink(status) || (installed_link_count() && installed_link(it->path()))) type = 10;
        else if (!status_error) {
            using Type = std::filesystem::file_type;
            switch (status.type()) {
            case Type::fifo: type = 1; break;
            case Type::character: type = 2; break;
            case Type::directory: type = 4; break;
            case Type::block: type = 6; break;
            case Type::regular: type = 8; break;
            case Type::socket: type = 12; break;
            default: break;
            }
        }
        entries.push_back({path_text(it->path().filename()), type});
    }
    if (error) return host_error(error);
    for (auto& name : links) entries.push_back({std::move(name), 10});
    if (!guest_root) return 0;

    // '/' and a host volume can have the same backing directory. Only the
    // former includes Darwin mounts. An entry on the host (such as Linux's
    // /bin symlink) must not shadow a mounted guest directory or duplicate it.
    const auto mount = [&](std::string_view name, bool exists = true) {
        std::erase_if(entries, [name](const DirectoryEntry& entry) {
            return entry.name.size() == name.size() && path_detail::same_ascii_ci(entry.name, name);
        });
        if (exists) entries.push_back({std::string(name), 4});
    };
    mount("System");
    if (!guest_root_mapping().host_generic.empty()) {
        for (const auto name : guest_root_directories) {
            const auto mapped = guest_root_host_path("/" + std::string(name));
            std::error_code status_error;
            mount(name, mapped && std::filesystem::is_directory(*mapped, status_error));
        }
#ifdef _WIN32
        mount("Volumes");
        mount("tmp");
#endif
    }
    return 0;
}

void DarwinServices::Impl::Directory::write_entry(transmute::GuestMemory& memory, std::uint64_t address,
                                                 std::size_t index, std::uint32_t length) const {
    const auto [name, type] = entry_at(index);
    const auto inode = dirent_hash(name, inode_seed);
    memory.write64(address, inode ? inode : 1);
    memory.write64(address + 8, index + 1);
    memory.write32(address + 16, length | (static_cast<std::uint32_t>(name.size()) << 16));
    memory.write8(address + 20, type);
    put_text(memory, address + 21, name);
}

std::uint64_t DarwinServices::Impl::Directory::read(transmute::GuestMemory& memory, std::uint64_t address) {
    if (at >= size()) return 0;
    const auto length = entry_at(at).first.size();
    if (length > 1023) throw ServiceError{erange};
    memory.fill_bytes(address, 0, 1048);
    write_entry(memory, address, at, static_cast<std::uint32_t>((22 + length + 3) & ~3ULL));
    ++at;
    return address;
}

std::uint64_t DarwinServices::Impl::print_formatted(transmute::GuestMemory& memory, std::uint32_t fpcr, PrintfTarget target,
        std::uint64_t address, std::uint64_t format_address, std::uint64_t arguments, std::uint64_t capacity) {
    if (target == PrintfTarget::allocated) validate(memory, address, 8, true);
    const auto* hooks = target == PrintfTarget::stream ? &libc_hooks : nullptr;
    if (hooks) hooks->notify(LibcHooks::cstring, format_address);
    const auto input = text(memory, format_address);
    PrintfOutput value;
    try {
        auto* counts = immutable_format(memory, format_address, input.size()) ? &memory : nullptr;
        value = format_text(memory, input, arguments, counts, hooks, fpcr);
    } catch (const MutablePrintfFormat& error) {
        // As with os_crash(), notify the guest synchronously, then trap if
        // the callback returned. Neither the destination nor %n is written.
        const auto crash = context.resolve(system_library, "__os_crash");
        if (crash) {
            const std::string_view message(error.what());
            const auto guest = context.allocate_guest(message.size() + 1);
            try {
                put_text(memory, guest, message);
                static_cast<void>(context.calling_engine().invoke_callback(crash->address, guest));
            } catch (...) { context.release_guest(guest); throw; }
            context.release_guest(guest);
            if (const auto status = context.requested_exit()) return *status;
        }
        throw;
    } catch (const ServiceError& failure) {
        if (target == PrintfTarget::stream && failure.value == eoverflow) stream_error(memory, stream(address));
        throw;
    }

    if (target == PrintfTarget::stream) {
        if (value.runs.empty()) return output_stream(memory, address, value.bytes);
        const auto record = stream(address, -1);
        std::lock_guard stream_lock(*record.lock);
        value.emit(memory, value.total, [&](std::string_view piece) {
            static_cast<void>(output_stream(memory, address, piece));
        });
        return value.total;
    }
    if (!capacity) return value.total;
    const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(capacity - 1, value.total));
    const auto destination = target == PrintfTarget::allocated ? allocate(count + 1) : address;
    try {
        validate(memory, destination, count + 1, true);
        auto cursor = destination;
        value.emit(memory, count, [&](std::string_view piece) {
            memory.write_bytes(cursor, {reinterpret_cast<const std::uint8_t*>(piece.data()), piece.size()});
            cursor += piece.size();
        });
        memory.write8(cursor, 0);
        if (target == PrintfTarget::allocated) memory.write64(address, destination);
    } catch (...) {
        if (target == PrintfTarget::allocated) release(destination);
        throw;
    }
    return value.total;
}

void DarwinServices::Impl::install_all() {
    if (installed) return;
    installed = true;
    context.map_guest_path = [this](std::string_view value) -> std::filesystem::path {
        try {
            auto path = translate_path(value);
            // A provider can have an install name and a guest URL without
            // any corresponding host file. Do not expose a drive-relative
            // /System path to filesystem calls made by framework providers.
            if (virtual_system_node(path)) return {};
            return path;
        }
        catch (const ServiceError& error) {
            if (error.value == enoent && guest_system_path(value)) return {};
            throw std::runtime_error("invalid Darwin pathname '" + std::string(value) + "' (errno " + std::to_string(error.value) + ")");
        }
    };
    context.shared_location = [this](std::uint64_t address) -> std::optional<ProcessContext::SharedLocation> {
        if (!section_mappings.load(std::memory_order_relaxed)) return std::nullopt;
        std::lock_guard lock(mutex);
        auto found = mappings.upper_bound(address);
        if (found == mappings.begin()) return std::nullopt;
        --found;
        // The extra zeros in a final Darwin file page are per-view. Only
        // the actual file bytes name a common cross-process wait location.
        if (!found->second.section || address - found->first >= found->second.view) return std::nullopt;
        return ProcessContext::SharedLocation{found->second.object, found->second.file_offset + (address - found->first)};
    };
    context.child_exited = [this](std::uint32_t pid) -> std::optional<bool> {
        std::unique_lock lock(children_mutex);
        const auto found = children.find(pid);
        if (found == children.end()) {
            // Another process of the Alchemy tree (process_tree.hpp): running,
            // or gone (no exit status to keep; nobody reaps it here).
            lock.unlock();
            if (pid != process_id() && process_tree::alive(pid)) return false;
            return std::nullopt;
        }
        if (found->second.reaped) return std::nullopt;
        if (found->second.pseudo_status) return true;
        // The child's host process (launch.cpp's opaque handle) has an exit code once it ends.
        return found->second.process &&
               static_cast<bool>(host::process::exit_code(host::Handle{reinterpret_cast<std::uintptr_t>(found->second.process)}));
    };
    locale_services = install_darwin_locale(context);
    // Host path variables become guest paths (/Volumes/C/...). Darwin processes always
    // inherit TMPDIR; without one, the host temporary directory supplies it. A
    // Windows PATH means nothing to the guest: it becomes the Darwin default
    // (where exec finds the built-in sh and env). An Alchemy child receives its
    // parent's guest environment unchanged.
    if (!context.child_launch) {
        for (auto& entry : context.environment) {
            if (!entry.starts_with("PATH=")) continue;
            const auto value = std::string_view(entry).substr(5);
            if (value.find(';') != std::string_view::npos || value.find('\\') != std::string_view::npos ||
                (value.size() >= 2 && value[1] == ':')) entry = "PATH=" + std::string(default_guest_path);
        }
        std::optional<std::string> temporary;
        bool has_tmpdir{};
        for (auto& entry : context.environment) {
            const auto equals = entry.find('=');
            if (equals == std::string::npos) continue;
            const auto key = entry.substr(0, equals);
            auto value = entry.substr(equals + 1);
            if (key != "TMPDIR" && key != "TMP" && key != "TEMP" && key != "HOME") continue;
            if (value.size() >= 3 && value[1] == ':' && (value[2] == '\\' || value[2] == '/') && value.find(';') == std::string::npos &&
                ((value[0] >= 'A' && value[0] <= 'Z') || (value[0] >= 'a' && value[0] <= 'z'))) {
                value = guest_path_string(utf8_path(value));
                entry = key + "=" + value;
            }
            if (key == "TMPDIR") has_tmpdir = true;
            else if ((key == "TMP" || key == "TEMP") && !temporary && value.starts_with("/")) temporary = value;
        }
        if (!has_tmpdir && temporary) context.environment.push_back("TMPDIR=" + *temporary + (temporary->ends_with("/") ? "" : "/"));
    }
    const bool fork_sections = process_fork && engine_can_stop<transmute::ReferenceEngine>;
    // A real fork replays provider installation with the current, possibly
    // resized, environment. Keep the environ cell fixed and allocate its
    // variable-length contents after the pthread and image addresses are set.
    environment_cell = context.allocate_guest(8);
    if (!fork_sections) update_environment();
    context.install_export(std::string(system_library), "_environ", {environment_cell, ExportKind::data});
    for (int descriptor = 0; descriptor < 3; ++descriptor) {
        const auto stream_address = new_stream(descriptor);
        standard_streams[static_cast<std::size_t>(descriptor)] = stream_address;
        const auto cell = context.allocate_guest(8);
        context.calling_engine().write64(cell, stream_address);
        const std::array names{"___stdinp", "___stdoutp", "___stderrp"};
        context.install_export(std::string(system_library), names[static_cast<std::size_t>(descriptor)], {cell, ExportKind::data});
    }
    // Both return from main and exit() run finalizers in reverse order.
    // Register before guest atexit handlers. The raw exit paths (including
    // quick_exit) bypass this entirely; service destruction must not flush.
    const auto stdio_cleanup = context.install_function("__alchemy_stdio_cleanup",
        [this](auto&, auto& memory) {
            try { flush_streams(memory, true); }
            catch (const ServiceError&) {} // exit status is independent of late I/O failures
        }, "alchemy.internal");
    context.register_finalizer(stdio_cleanup, 0, 0);
    install("___error", [this](auto&, auto&) { return context.current_thread()->errno_address; });
    install("__NSGetEnviron", [this](auto&, auto& m) {
        std::lock_guard lock(mutex);
        return environment_location(m);
    }, 0);
    install("__NSGetProgname", [this](auto&, auto&) {
        // The loader and setprogname share this cell. A second copy would
        // become stale as soon as the program changes its display name.
        const auto cell = context.resolve(system_library, "___progname");
        return cell ? cell->address : std::uint64_t{0};
    }, 0);
    // The system malloc zone: malloc_zone_t with adapters over the process allocator; malloc(3) and
    // the zone registry over it are malloc/malloc_zones.cpp.
    // Layout: reserved1, reserved2, size, malloc, calloc, valloc, free, realloc, destroy, zone_name,
    // batch_malloc, batch_free, introspect, version, memalign, free_definite_size, pressure_relief,
    // claimed_address. The members after realloc that need only the heap's public operations
    // (destroy, batch_*, introspect, pressure_relief, claimed_address, version) are filled by
    // install_malloc_zones.
    const auto adapter = [this](const char* name, std::function<std::uint64_t(transmute::CpuState&, transmute::GuestMemory&)> operation) {
        return context.install_function(name, [this, operation = std::move(operation)](auto& s, auto& m) {
            try { s.x[0] = operation(s, m); }
            catch (const ServiceError& error) { context.set_errno(error.value); s.x[0] = 0; }
            catch (const std::bad_alloc&) { context.set_errno(enomem); s.x[0] = 0; }
        }, "alchemy.internal");
    };
    // size(zone, ptr): 0 only for pointers the zone does not own (a malloc(0) block has one usable byte).
    const auto zone_size = adapter("__alchemy_zone_size", [this](auto& s, auto&) {
        const auto block = allocations.find(s.x[1]); return block ? std::max<std::uint64_t>(block->size, 1) : 0;
    });
    const auto zone_malloc = adapter("__alchemy_zone_malloc", [this](auto& s, auto&) { return allocate(s.x[1]); });
    const auto zone_calloc = adapter("__alchemy_zone_calloc", [this](auto& s, auto& m) {
        if (s.x[1] && s.x[2] > UINT64_MAX / s.x[1]) throw ServiceError{enomem};
        const auto address = allocate(s.x[1] * s.x[2]); m.fill_bytes(address, 0, s.x[1] * s.x[2]); return address;
    });
    const auto zone_valloc = adapter("__alchemy_zone_valloc", [this](auto& s, auto&) { return allocate(s.x[1], darwin_arm64_page_size); });
    const auto zone_free = adapter("__alchemy_zone_free", [this](auto& s, auto&) { release(s.x[1]); return std::uint64_t{0}; });
    const auto zone_realloc = adapter("__alchemy_zone_realloc", [this](auto& s, auto& m) {
        if (!s.x[1]) return allocate(s.x[2]);
        const auto old_size = allocation_size(s.x[1], "zone realloc");
        const auto address = allocate(std::max<std::uint64_t>(s.x[2], 1));
        m.copy_bytes(address, s.x[1], std::min(old_size, s.x[2])); release(s.x[1]); return address;
    });
    const auto zone_memalign = adapter("__alchemy_zone_memalign", [this](auto& s, auto&) {
        if (s.x[1] < 8 || (s.x[1] & (s.x[1] - 1))) throw ServiceError{einval};
        return allocate(s.x[2], s.x[1]);
    });
    const auto zone_free_size = adapter("__alchemy_zone_free_definite_size", [this](auto& s, auto&) { release(s.x[1]); return std::uint64_t{0}; });
    malloc_zone = context.allocate_guest(256);
    {
        auto& memory = context.calling_engine();
        memory.fill_bytes(malloc_zone, 0, 256);
        const auto zone_name = context.allocate_guest(32);
        put_text(memory, zone_name, "DefaultMallocZone");
        const std::array<std::pair<unsigned, std::uint64_t>, 9> slots{{{2, zone_size}, {3, zone_malloc}, {4, zone_calloc},
            {5, zone_valloc}, {6, zone_free}, {7, zone_realloc}, {9, zone_name}, {14, zone_memalign}, {15, zone_free_size}}};
        for (const auto& [slot, value] : slots) memory.write64(malloc_zone + slot * 8, value);
        memory.write32(malloc_zone + 13 * 8, 8); // version
    }
    libsystem::install_malloc_zones(context, {
        [this](std::uint64_t size, std::uint64_t alignment) -> std::uint64_t {
            try { return allocate(size, alignment); }
            catch (const ServiceError& error) { context.set_errno(error.value); return 0; }
            catch (const std::bad_alloc&) { context.set_errno(enomem); return 0; }
        },
        [this](std::uint64_t address) { release(address); },
        [this](std::uint64_t address) { return allocations.find(address).has_value(); },
        [this](std::uint64_t address) { const auto block = allocations.find(address); return block ? std::max<std::uint64_t>(block->size, 1) : 0; },
        [this](std::uint64_t& blocks, std::uint64_t& bytes, std::uint64_t& peak) {
            blocks = allocations.count(); bytes = allocations.bytes(); peak = allocations.peak();
        },
        [this](std::uint64_t size) { return allocate_small(size); },
        [this](std::uint64_t address) { return release_small(address); }}, malloc_zone);
    install("_memcpy", [](auto& s, auto& m) { m.copy_bytes(s.x[0], s.x[1], s.x[2]); return s.x[0]; });
    install("_memmove", [](auto& s, auto& m) { m.copy_bytes(s.x[0], s.x[1], s.x[2], true); return s.x[0]; });
    install("_memset", [](auto& s, auto& m) { m.fill_bytes(s.x[0], static_cast<std::uint8_t>(s.x[1]), s.x[2]); return s.x[0]; });
    context.install_export(std::string(system_library), "__platform_memset", *context.resolve(system_library, "_memset"));
    // Apple's bzero/bcopy leave x0 untouched, and clang's Darwin arm64 lowering relies on it:
    // `return memset(p, 0, n)` compiles to a tail call of bzero that returns p.
    install("_bzero", [](auto& s, auto& m) { m.fill_bytes(s.x[0], 0, s.x[1]); return s.x[0]; });
    install("_bcopy", [](auto& s, auto& m) { m.copy_bytes(s.x[1], s.x[0], s.x[2], true); return s.x[0]; });
    context.install_export(std::string(system_library), "___bzero", *context.resolve(system_library, "_bzero"));
    // memcmp/memchr/strlen/strcmp/strncmp read guest bytes in chunks that
    // never cross a 4 KiB page past the bytes a byte-wise loop would read
    // (the same faults), instead of one checked read per byte.
    install("_memcmp", [](auto& s, auto& m) {
        std::uint8_t a[256], b[256];
        for (std::uint64_t at = 0; at < s.x[2];) {
            const auto chunk = page_chunk(add(s.x[0], at), add(s.x[1], at), s.x[2] - at, sizeof(a));
            if (!chunk_read(m, add(s.x[0], at), std::span(a, chunk)) || !chunk_read(m, add(s.x[1], at), std::span(b, chunk))) {
                // Near the end of a mapping: byte-wise, with the same faults as before.
                for (std::size_t i = 0; i < chunk; ++i) {
                    const auto x = m.read8(add(s.x[0], at + i)), y = m.read8(add(s.x[1], at + i));
                    if (x != y) return static_cast<std::uint64_t>(static_cast<std::int64_t>(x) - y);
                }
                at += chunk;
                continue;
            }
            for (std::size_t i = 0; i < chunk; ++i)
                if (a[i] != b[i]) return static_cast<std::uint64_t>(static_cast<std::int64_t>(a[i]) - b[i]);
            at += chunk;
        }
        return std::uint64_t{0};
    });
    install("_memchr", [](auto& s, auto& m) {
        std::uint8_t bytes[256];
        for (std::uint64_t at = 0; at < s.x[2];) {
            const auto chunk = page_chunk(add(s.x[0], at), add(s.x[0], at), s.x[2] - at, sizeof(bytes));
            if (!chunk_read(m, add(s.x[0], at), std::span(bytes, chunk))) {
                for (std::size_t i = 0; i < chunk; ++i)
                    if (m.read8(add(s.x[0], at + i)) == static_cast<std::uint8_t>(s.x[1])) return add(s.x[0], at + i);
                at += chunk;
                continue;
            }
            if (const auto* found = static_cast<const std::uint8_t*>(std::memchr(bytes, static_cast<int>(s.x[1] & 0xff), chunk)))
                return add(s.x[0], at + static_cast<std::uint64_t>(found - bytes));
            at += chunk;
        }
        return std::uint64_t{0};
    });
    install("_strlen", [](auto& s, auto& m) {
        bool terminated = false;
        std::size_t length = 0;
        try { length = m.string_length(s.x[0], 1, string_limit, &terminated); }
        catch (const std::runtime_error&) { throw ServiceError{efault}; }
        if (!terminated) throw std::runtime_error("Darwin string exceeds its checked length limit");
        return static_cast<std::uint64_t>(length);
    });
    // maxlen only bounds the scan and never fails: strnlen(p, SIZE_MAX) is
    // strlen(p) (Dawn measures null-terminated WGPUStringViews this way). A
    // string longer than the checked limit is an explicit stop, as in strlen.
    install("_strnlen", [](auto& s, auto& m) {
        const auto maximum = std::min<std::uint64_t>(s.x[1], transfer_limit);
        bool terminated = false;
        std::size_t length = 0;
        try { length = m.string_length(s.x[0], 1, static_cast<std::size_t>(maximum), &terminated); }
        catch (const std::runtime_error&) { throw ServiceError{efault}; }
        if (!terminated && maximum < s.x[1]) throw std::runtime_error("Darwin strnlen string exceeds its checked length limit");
        return static_cast<std::uint64_t>(length);
    });
    for (const auto bounded : {false, true}) {
        install(bounded ? "_strncmp" : "_strcmp", [bounded](auto& s, auto& m) {
            const auto maximum = bounded ? s.x[2] : string_limit;
            std::uint8_t a[128], b[128];
            for (std::uint64_t at = 0; at < maximum;) {
                const auto chunk = page_chunk(add(s.x[0], at), add(s.x[1], at), maximum - at, sizeof(a));
                if (!chunk_read(m, add(s.x[0], at), std::span(a, chunk)) || !chunk_read(m, add(s.x[1], at), std::span(b, chunk))) {
                    for (std::size_t i = 0; i < chunk; ++i) {
                        const auto x = m.read8(add(s.x[0], at + i)), y = m.read8(add(s.x[1], at + i));
                        if (x != y) return static_cast<std::uint64_t>(static_cast<std::int64_t>(x) - y);
                        if (!x) return std::uint64_t{0};
                    }
                    at += chunk;
                    continue;
                }
                for (std::size_t i = 0; i < chunk; ++i) {
                    if (a[i] != b[i]) return static_cast<std::uint64_t>(static_cast<std::int64_t>(a[i]) - b[i]);
                    if (!a[i]) return std::uint64_t{0};
                }
                at += chunk;
            }
            if (!bounded) throw std::runtime_error("Darwin strcmp string exceeds limit");
            return std::uint64_t{0};
        });
    }
    install("_strcpy", [](auto& s, auto& m) { put_text(m, s.x[0], text(m, s.x[1])); return s.x[0]; });
    install("_strncpy", [](auto& s, auto& m) {
        const auto count = bounded_size(s.x[2]);
        const auto bytes = m.read_string(s.x[1], 1, count);
        m.write_bytes(s.x[0], bytes);
        if (bytes.size() < count) m.fill_bytes(add(s.x[0], bytes.size()), 0, count - bytes.size());
        return s.x[0];
    });
    install("_strcat", [](auto& s, auto& m) { const auto first = text(m, s.x[0]); put_text(m, add(s.x[0], first.size()), text(m, s.x[1])); return s.x[0]; });
    install("_strlcpy", [](auto& s, auto& m) { const auto value = text(m, s.x[1]); if (s.x[2]) put_text(m, s.x[0], std::string_view(value.data(), static_cast<std::size_t>(std::min<std::uint64_t>(value.size(), s.x[2] - 1)))); return static_cast<std::uint64_t>(value.size()); });
    install("_strlcat", [](auto& s, auto& m) { const auto source = text(m, s.x[1]); const auto target = m.read_string(s.x[0], 1, static_cast<std::size_t>(std::min<std::uint64_t>(s.x[2], transfer_limit))); if (target.size() < s.x[2]) put_text(m, add(s.x[0], target.size()), std::string_view(source.data(), static_cast<std::size_t>(std::min<std::uint64_t>(source.size(), s.x[2] - target.size() - 1)))); return static_cast<std::uint64_t>(source.size() + target.size()); });
    for (const auto reverse : {false, true}) install(reverse ? "_strrchr" : "_strchr", [reverse](auto& s, auto& m) {
        const auto value = text(m, s.x[0]);
        if (!(s.x[1] & 255)) return add(s.x[0], value.size());
        const auto found = reverse ? value.rfind(static_cast<char>(s.x[1])) : value.find(static_cast<char>(s.x[1]));
        return found == std::string::npos ? 0 : add(s.x[0], found);
    });
    install("_strstr", [](auto& s, auto& m) { const auto source = text(m, s.x[0]), target = text(m, s.x[1]); const auto found = source.find(target); return found == std::string::npos ? 0 : add(s.x[0], found); });
    install("_strdup", [this](auto& s, auto& m) { const auto value = text(m, s.x[0]); const auto address = allocate(value.size() + 1); put_text(m, address, value); return address; }, 0);
    install("_atoi", [](auto& s, auto& m) { const auto value = text(m, s.x[0]); return static_cast<std::uint64_t>(std::strtoll(value.c_str(), nullptr, 10)); });
    for (const auto unsigned_value : {false, true}) install(unsigned_value ? "_strtoull" : "_strtoll", [this, unsigned_value](auto& s, auto& m) {
        const auto source = text(m, s.x[0]);
        if (s.x[2] != 0 && (s.x[2] < 2 || s.x[2] > 36)) {
            if (s.x[1]) m.write64(s.x[1], s.x[0]);
            context.set_errno(einval);
            return std::uint64_t{0};
        }
        char* end = nullptr;
        errno = 0;
        const auto base = static_cast<int>(s.x[2]);
        const auto value = unsigned_value ? std::strtoull(source.c_str(), &end, base) : static_cast<unsigned long long>(std::strtoll(source.c_str(), &end, base));
        // C99/Darwin: "0xz" in base 0 or 16 parses "0" with *endptr at 'x' (Windows UCRT stops at '0').
        if (end == source.c_str() && (base == 0 || base == 16)) {
            std::size_t at = 0;
            while (at < source.size() && space(source[at])) ++at;
            if (at < source.size() && (source[at] == '+' || source[at] == '-')) ++at;
            if (at + 1 < source.size() && source[at] == '0' && (source[at + 1] == 'x' || source[at + 1] == 'X'))
                end = const_cast<char*>(source.c_str() + at + 1);
        }
        if (s.x[1]) m.write64(s.x[1], add(s.x[0], static_cast<std::size_t>(end - source.c_str())));
        if (errno) context.set_errno(host_error(errno));
        return static_cast<std::uint64_t>(value);
    });
    for (const auto& [alias, target] : std::array<std::pair<const char*, const char*>, 4>{{{"_strtol", "_strtoll"}, {"_strtoul", "_strtoull"}, {"_atol", "_atoi"}, {"_atoll", "_atoi"}}})
        context.install_export(std::string(system_library), alias, *context.resolve(system_library, target));
    install("_open", [this](auto& s, auto& m) { return static_cast<std::uint64_t>(open(m, s.x[0], s.x[1], (s.x[1] & 0x200) ? m.read64(s.sp) : 0666)); });
    install("_close", [this](auto& s, auto&) { return close(static_cast<int>(s.x[0])); });
    install("_read", [this](auto& s, auto& m) { return read(m, static_cast<int>(s.x[0]), s.x[1], s.x[2]); });
    install("_write", [this](auto& s, auto& m) { return write(m, static_cast<int>(s.x[0]), s.x[1], s.x[2]); });
    install("_lseek", [this](auto& s, auto&) { return seek(static_cast<int>(s.x[0]), s.x[1], static_cast<int>(s.x[2])); });
    for (const auto target : {"_read", "_write", "_open", "_close", "_lseek"})
        context.install_export(std::string(system_library), std::string(target) + "$NOCANCEL", *context.resolve(system_library, target));
    install("_fstat", [this](auto& s, auto& m) { return stat(m, s.x[0], s.x[1], true); });
    const auto stat_by_name = [this](auto& m, std::uint64_t address, std::uint64_t result, std::string_view value) {
        try { return stat(m, address, result, false, value); }
        catch (const ServiceError& error) {
            if (error.value != enoent) throw;
            if ((!value.starts_with("/bin/") && !value.starts_with("/usr/") && !value.starts_with("/opt/")) ||
                !is_virtual_program(value)) throw;
            return program_stat(m, result, value);
        }
    };
    install("_stat", [stat_by_name](auto& s, auto& m) {
        return stat_by_name(m, s.x[0], s.x[1], text(m, s.x[0]));
    });
    // Subsystem roots are guest prefixes, never replacements for Alchemy's
    // host mount table. Only ENOENT permits trying the next candidate.
    for (bool opening : {false, true}) install(opening ? "_open_with_subsystem" : "_stat_with_subsystem",
        [this, stat_by_name, opening](auto& s, auto& m) -> std::uint64_t {
            if (opening && (s.x[1] & 0x200)) throw ServiceError{einval}; // O_CREAT
            const auto original = bounded_path(m, s.x[0]);
            if (original.empty()) throw ServiceError{enoent};
            std::string_view roots;
            if (context.child_launch) roots = context.child_launch->subsystem_root_path;
            std::string candidate;
            std::string_view name = original;
            for (;;) {
                try {
                    if (opening) return static_cast<std::uint64_t>(open_guest(name, s.x[1], 0));
                    return stat_by_name(m, s.x[0], s.x[1], name);
                } catch (const ServiceError& error) {
                    if (error.value != enoent) throw;
                    while (roots.starts_with(':')) roots.remove_prefix(1);
                    if (roots.empty()) throw;
                }
                const auto prefix = roots.substr(0, roots.find(':'));
                roots.remove_prefix(prefix.size());
                if (prefix.size() + original.size() >= darwin_path_max) throw ServiceError{63}; // ENAMETOOLONG
                candidate.assign(prefix).append(original);
                name = candidate;
            }
        });
    for (const auto target : {"stat", "fstat"}) for (const auto suffix : {"64", "$INODE64"}) {
        const auto original = std::string("_") + target;
        context.install_export(std::string(system_library), original + suffix, *context.resolve(system_library, original));
    }
    install("_libc_set_introspection_hooks", [this](auto& s, auto& m) {
        auto& hooks = libc_hooks.slots;
        std::array<std::uint64_t, 5> replacement{};
        if (s.x[2] < sizeof(replacement)) throw ServiceError{einval};
        if (s.x[0]) {
            validate(m, s.x[0], sizeof(replacement), false);
            for (std::size_t i = 0; i < hooks.size(); ++i) replacement[i] = m.read64(s.x[0] + i * 8);
        }
        if (s.x[1]) {
            validate(m, s.x[1], s.x[2], true);
            for (std::size_t i = 0; i < hooks.size(); ++i) m.write64(s.x[1] + i * 8, hooks[i].load());
            if (s.x[2] > sizeof(replacement)) m.fill_bytes(s.x[1] + sizeof(replacement), 0, s.x[2] - sizeof(replacement));
        }
        if (s.x[0]) {
            for (std::size_t i = 0; i < hooks.size(); ++i) hooks[i].store(replacement[i]);
        }
        return std::uint64_t{0};
    });
    // Guest execution has no set-user-ID or set-group-ID transitions.
    install("_issetugid", [](auto&, auto&) { return std::uint64_t{0}; });
    // Darwin LP64 tempnam and tmpnam use snprintf followed by mktemp. Their
    // format strings, default arguments and tmpnam(NULL) buffer belong to the
    // guest process. Never give a guest introspection hook a host pointer.
    struct TemporaryNames {
        std::once_flag literals, buffer;
        std::uint64_t directory{}, fallback{}, key{}, prefix{}, slash{}, empty{};
        std::uint64_t fixed{}, custom{}, numbered{}, shared{};
        std::atomic<std::uint64_t> count{};
    };
    static constexpr std::uint64_t name_capacity = 1024; // L_tmpnam and MAXPATHLEN
    const auto names = std::make_shared<TemporaryNames>();
    const auto ensure_names = [this, names](auto& m) {
        std::call_once(names->literals, [&] {
            const auto literal = [&](std::string_view value) {
                const auto address = context.allocate_guest(value.size() + 1);
                put_text(m, address, value);
                return address;
            };
            names->directory = literal("/var/tmp/");
            names->fallback = literal("/tmp/");
            names->key = literal("TMPDIR");
            names->prefix = literal("tmp.");
            names->slash = literal("/");
            names->empty = names->slash + 1;
            names->fixed = literal("%s%sXXXXXX");
            names->custom = literal("%s%s%sXXXXXX");
            names->numbered = literal("%stmp.%lu.XXXXXX");
        });
    };
    const auto name_call = [this](std::string_view symbol, std::initializer_list<std::uint64_t> args) {
        const auto function = context.resolve(system_library, symbol);
        if (!function) throw ServiceError{enosys};
        return EngineAdapter(context.calling_engine()).call(function->address, std::span(args.begin(), args.size()));
    };
    const auto make_name = [this, name_call](auto& m, std::uint64_t target, std::uint64_t pattern,
                                              std::initializer_list<std::uint64_t> args, std::size_t strings) {
        // The format is a C string. Each %s conversion consumes a byte range
        // excluding the terminator. The final %lu in tmpnam is a value.
        if (libc_hooks.slots[LibcHooks::read].load(std::memory_order_relaxed))
            libc_hooks.locale(LibcHooks::read, locale_services.current());
        libc_hooks.notify(LibcHooks::cstring, pattern);
        if (libc_hooks.slots[LibcHooks::read].load(std::memory_order_relaxed)) {
            for (const auto address : std::span(args.begin(), strings))
                libc_hooks.notify(LibcHooks::read, address, text(m, address).size());
        }
        // The existing Darwin formatter takes one 8-byte guest slot per
        // argument, including unsigned long on Windows LLP64 hosts.
        std::string path_template;
        const auto slots = allocate(args.size() * 8);
        try {
            auto slot = slots;
            for (const auto value : args) { m.write64(slot, value); slot += 8; }
            path_template = format(m, pattern, slots);
        } catch (...) { release(slots); throw; }
        release(slots);
        if (path_template.size() >= name_capacity) {
            context.set_errno(63); // ENAMETOOLONG
            return std::uint64_t{0};
        }
        put_text(m, target, path_template);
        return name_call("_mktemp", {target});
    };
    install("_tmpnam", [this, names, ensure_names, make_name](auto& s, auto& m) {
        ensure_names(m);
        auto target = s.x[0];
        if (!target) {
            std::call_once(names->buffer, [&] { names->shared = context.allocate_guest(name_capacity); });
            target = names->shared;
        }
        libc_hooks.notify(LibcHooks::write, target, name_capacity);
        validate(m, target, name_capacity, true);
        return make_name(m, target, names->numbered, {names->directory, names->count.fetch_add(1)}, 1);
    }, 0);
    install("_tempnam", [this, names, ensure_names, name_call, make_name](auto& s, auto& m) -> std::uint64_t {
        libc_hooks.notify(LibcHooks::cstring, s.x[0]);
        libc_hooks.notify(LibcHooks::cstring, s.x[1]);
        ensure_names(m);
        const auto prefix = s.x[1] ? s.x[1] : names->prefix;
        const auto target = name_call("_malloc", {name_capacity});
        if (!target) return 0;
        try {
            const auto custom = [&](std::uint64_t directory) {
                if (!directory || name_call("_access", {directory, 2})) return false;
                const auto separator = text(m, directory).ends_with('/') ? names->empty : names->slash;
                return make_name(m, target, names->custom, {directory, separator, prefix}, 3) != 0;
            };
            // UNIX03 checks the caller's directory before P_tmpdir. TMPDIR
            // and _PATH_TMP are fallbacks if neither yields a usable name.
            if (custom(s.x[0])) return target;
            if (!name_call("_access", {names->directory, 2}) &&
                make_name(m, target, names->fixed, {names->directory, prefix}, 2)) return target;
            if (!name_call("_issetugid", {}) && custom(name_call("_getenv", {names->key}))) return target;
            if (make_name(m, target, names->fixed, {names->fallback, prefix}, 2)) return target;
            throw ServiceError{m.read32(context.current_thread()->errno_address)};
        } catch (...) {
            static_cast<void>(name_call("_free", {target}));
            throw;
        }
    }, 0);
    const auto fopen_flags = [](std::string_view mode) {
        if (mode.empty() || std::string_view("rwa").find(mode[0]) == std::string_view::npos) throw ServiceError{einval};
        bool plus = false, exclusive = false, cloexec = false;
        // Darwin (FreeBSD __sflags) stops at the first unknown character, so
        // modes such as "wt" or "rb,ccs=UTF-8" are accepted.
        for (std::size_t at = 1; at < mode.size(); ++at) {
            if (mode[at] == '+') plus = true;
            else if (mode[at] == 'x') exclusive = true;
            else if (mode[at] == 'e') cloexec = true;
            else if (mode[at] != 'b') break;
        }
        if (exclusive && mode[0] != 'w') throw ServiceError{einval};
        std::uint64_t flags = plus ? 2 : (mode[0] == 'r' ? 0 : 1);
        if (mode[0] == 'w') flags |= 0x200 | 0x400;
        if (mode[0] == 'a') flags |= 0x200 | 8;
        if (exclusive) flags |= 0x800;
        if (cloexec) flags |= 0x1000000;
        return flags;
    };
    const auto open_stdio = [this](auto& memory, std::uint64_t path_address, std::uint64_t flags) {
        const auto descriptor = open(memory, path_address, flags, 0666);
        // Darwin positions a newly opened append stream at EOF before its
        // first ftell. fdopen, which adopts an existing position, skips this.
        if (flags & 8) {
            try { static_cast<void>(seek(descriptor, 0, 2)); }
            catch (const ServiceError&) {} // An append stream need not be seekable.
        }
        return descriptor;
    };
    // Darwin's extended entry points do not charge STREAM_MAX. Opening a
    // new descriptor still checks RLIMIT_NOFILE in both variants.
    for (const bool counted : {true, false}) {
        install(counted ? "_fopen" : "_fopen$DARWIN_EXTSN", [this, fopen_flags, open_stdio, counted](auto& s, auto& m) {
            libc_hooks.notify(LibcHooks::cstring, s.x[0]);
            libc_hooks.notify(LibcHooks::cstring, s.x[1]);
            const auto flags = fopen_flags(text(m, s.x[1], 16));
            StreamSlot slot(*this, counted);
            const auto descriptor = open_stdio(m, s.x[0], flags);
            try { return new_stream(descriptor, slot, flags & 3); }
            catch (...) { static_cast<void>(close(descriptor)); throw; }
        }, 0);
        install(counted ? "_fdopen" : "_fdopen$DARWIN_EXTSN", [this, fopen_flags, counted](auto& s, auto& m) {
            libc_hooks.notify(LibcHooks::cstring, s.x[1]);
            const auto descriptor = static_cast<int>(s.x[0]);
            if (descriptor > INT16_MAX) throw ServiceError{emfile}; // Darwin FILE._file
            return new_stream(descriptor, fopen_flags(text(m, s.x[1], 16)), counted);
        }, 0);
    }
    install("_freopen", [this, fopen_flags, open_stdio](auto& s, auto& m) {
        if (!s.x[0]) throw ServiceError{einval}; // mode-only changes are unsupported
        libc_hooks.notify(LibcHooks::cstring, s.x[0]);
        libc_hooks.notify(LibcHooks::cstring, s.x[1]);
        libc_hooks.file(s.x[2]);
        const auto value = stream(s.x[2]);
        if (value.backend) throw ServiceError{ebadf};
        std::lock_guard stream_lock(*value.lock);
        // Keep the FILE address and descriptor number. Reopening discards
        // unread bytes, error indicators and the old stream's orientation.
        const auto flags = fopen_flags(text(m, s.x[1], 16));
        flush_output(m, value);
        const auto descriptor = open_stdio(m, s.x[0], flags);
        if (descriptor != value.descriptor) {
            try { static_cast<void>(duplicate(descriptor, 0, value.descriptor, (flags & 0x1000000) != 0)); }
            catch (...) { static_cast<void>(close(descriptor)); throw; }
            static_cast<void>(close(descriptor));
        }
        discard_stream_buffer(value);
        publish_buffer(m, value);
        std::lock_guard lock(mutex);
        auto& current = streams.at(s.x[2]);
        current.eof = current.error = false;
        current.encoding = {};
        current.pending_bytes = 0;
        current.pushed = -1;
        current.orientation = 0;
        m.write8(s.x[2] + 16, (flags & 2) ? 18 : (flags & 1) ? 10 : 6);
        m.write8(s.x[2] + 17, 0);
        return s.x[2];
    }, 0);
    install("_fclose", [this](auto& s, auto& m) {
        libc_hooks.file(s.x[0]);
        return close_stream(m, stream(s.x[0]));
    });
    install("_fileno", [this](auto& s, auto&) {
        const auto value = stream(s.x[0]);
        if (value.backend) throw ServiceError{ebadf};
        return static_cast<std::uint64_t>(value.descriptor);
    });
    install("_fread", [this](auto& s, auto& m) {
        if (!s.x[1] || !s.x[2]) return std::uint64_t{0};
        if (s.x[2] > UINT64_MAX / s.x[1]) throw ServiceError{einval};
        libc_hooks.file(s.x[3]);
        libc_hooks.notify(LibcHooks::write, s.x[0], s.x[1] * s.x[2]);
        return read_stream(m, s.x[3], s.x[0], s.x[1] * s.x[2]) / s.x[1];
    }, 0);
    install("_fwrite", [this](auto& s, auto& m) {
        if (!s.x[1] || !s.x[2]) return std::uint64_t{0};
        if (s.x[2] > UINT64_MAX / s.x[1]) throw ServiceError{einval};
        libc_hooks.file(s.x[3]);
        libc_hooks.notify(LibcHooks::read, s.x[0], s.x[1] * s.x[2]);
        const auto value = stream(s.x[3], -1);
        std::lock_guard stream_lock(*value.lock);
        std::uint64_t total = 0;
        try {
            while (total < s.x[1] * s.x[2]) {
                const auto count = stream_write(m, value, add(s.x[0], total), s.x[1] * s.x[2] - total);
                if (!count) throw ServiceError{eio};
                total += count;
            }
        } catch (const ServiceError& error) {
            stream_error(m, value);
            context.set_errno(error.value);
        }
        return total / s.x[1];
    }, 0);
    install("_fflush", [this](auto& s, auto& m) {
        if (s.x[0]) {
            libc_hooks.file(s.x[0]);
            const auto value = stream(s.x[0]);
            std::lock_guard stream_lock(*value.lock);
            flush_stream(m, value);
        } else flush_streams(m);
        return std::uint64_t{0};
    });
    install("_feof", [this](auto& s, auto&) { return static_cast<std::uint64_t>(stream(s.x[0]).eof); });
    install("_ferror", [this](auto& s, auto&) { return static_cast<std::uint64_t>(stream(s.x[0]).error); });
    install("_clearerr", [this](auto& s, auto& m) { static_cast<void>(stream(s.x[0])); std::lock_guard lock(mutex); streams.at(s.x[0]).eof = false; streams.at(s.x[0]).error = false; m.write8(s.x[0] + 16, static_cast<std::uint8_t>(m.read8(s.x[0] + 16) & ~0x60U)); return std::uint64_t{0}; });
    install("_fseek", [this](auto& s, auto& m) {
        static_cast<void>(stream_seek(m, stream(s.x[0]), s.x[1], static_cast<int>(s.x[2])));
        return std::uint64_t{0};
    });
    install("_ftell", [this](auto& s, auto& m) { return stream_seek(m, stream(s.x[0]), 0, 1, true); });
    install("_fgetc", [this](auto& s, auto& m) {
        const auto byte = context.allocate_guest(1);
        try { const auto count = read_stream(m, s.x[0], byte, 1);
            const auto result = count ? static_cast<std::uint64_t>(m.read8(byte)) : UINT64_MAX;
            context.release_guest(byte);
            if (!count) { std::lock_guard lock(mutex); streams.at(s.x[0]).eof = true; }
            return result;
        } catch (...) { context.release_guest(byte); throw; }
    });
    install("_fputc", [this](auto& s, auto& m) { const char byte = static_cast<char>(s.x[0]); static_cast<void>(output_stream(m, s.x[1], std::string_view(&byte, 1))); return s.x[0] & 255; });
    install("_fputs", [this](auto& s, auto& m) {
        libc_hooks.notify(LibcHooks::cstring, s.x[0]);
        libc_hooks.file(s.x[1]);
        static_cast<void>(output_stream(m, s.x[1], text(m, s.x[0])));
        return std::uint64_t{0};
    });
    context.install_export(std::string(system_library), "_getc", *context.resolve(system_library, "_fgetc"));
    context.install_export(std::string(system_library), "_putc", *context.resolve(system_library, "_fputc"));
    install("_fgets", [this](auto& s, auto& m) {
        const auto count = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[1]));
        if (count <= 0) throw ServiceError{einval};
        libc_hooks.notify(LibcHooks::write, s.x[0], static_cast<std::uint64_t>(count));
        libc_hooks.file(s.x[2]);
        const auto value = stream(s.x[2], -1);
        std::lock_guard stream_lock(*value.lock);
        validate(m, s.x[0], static_cast<std::uint64_t>(count), true);
        std::uint64_t position = 0;
        try {
            while (position < static_cast<std::uint64_t>(count - 1)) {
                const auto received = read_stream(m, s.x[2], s.x[0] + position, 1);
                if (!received) { std::lock_guard lock(mutex); streams.at(s.x[2]).eof = true; break; }
                ++position;
                if (m.read8(s.x[0] + position - 1) == '\n') break;
            }
        } catch (const ServiceError&) { std::lock_guard lock(mutex); streams.at(s.x[2]).error = true; throw; }
        if (!position && count != 1) return std::uint64_t{0};
        m.write8(s.x[0] + position, 0);
        return s.x[0];
    }, 0);
    // getdelim(3)/getline(3): the line buffer is the caller's malloc block,
    // grown through the process's realloc export.
    const auto getdelim = [this](transmute::CpuState& s, transmute::GuestMemory& m, std::uint64_t delimiter, std::uint64_t file) -> std::uint64_t {
        const auto line_cell = s.x[0], capacity_cell = s.x[1];
        validate(m, line_cell, 8, true);
        validate(m, capacity_cell, 8, true);
        const auto value = stream(file);
        std::lock_guard stream_lock(*value.lock);
        std::string line;
        try {
            const auto byte = context.allocate_guest(1);
            try {
                for (;;) {
                    if (!read_stream(m, file, byte, 1)) { std::lock_guard lock(mutex); streams.at(file).eof = true; break; }
                    const auto c = static_cast<char>(m.read8(byte));
                    line.push_back(c);
                    if (static_cast<unsigned char>(c) == (delimiter & 255)) break;
                }
            } catch (...) { context.release_guest(byte); throw; }
            context.release_guest(byte);
        } catch (const ServiceError&) { std::lock_guard lock(mutex); streams.at(file).error = true; throw; }
        if (line.empty()) return UINT64_MAX;
        auto buffer = m.read64(line_cell);
        auto capacity = buffer ? m.read64(capacity_cell) : 0;
        if (capacity < line.size() + 1) {
            const auto reallocate = context.resolve(system_library, "_realloc");
            if (!reallocate) throw ServiceError{enomem};
            capacity = std::max<std::uint64_t>(line.size() + 1, 128);
            const std::array<std::uint64_t, 2> arguments{buffer, capacity};
            buffer = context.calling_engine().invoke_callback(reallocate->address, arguments);
            if (!buffer) throw ServiceError{enomem};
            m.write64(line_cell, buffer);
            m.write64(capacity_cell, capacity);
        }
        m.write_bytes(buffer, {reinterpret_cast<const std::uint8_t*>(line.data()), line.size()});
        m.write8(buffer + line.size(), 0);
        return line.size();
    };
    install("_getdelim", [getdelim](auto& s, auto& m) { return getdelim(s, m, s.x[2], s.x[3]); });
    install("_getline", [getdelim](auto& s, auto& m) { return getdelim(s, m, '\n', s.x[2]); });
    install("_fgetpos", [this](auto& s, auto& m) { m.write64(s.x[1], stream_seek(m, stream(s.x[0]), 0, 1, true)); return std::uint64_t{0}; });
    install("_fsetpos", [this](auto& s, auto& m) {
        static_cast<void>(stream_seek(m, stream(s.x[0]), m.read64(s.x[1]), 0));
        return std::uint64_t{0};
    });
    install("_puts", [this](auto& s, auto& m) { return output_stream(m, standard_streams[1], text(m, s.x[0]) + '\n'); }, UINT32_MAX);
    install("_putchar", [this](auto& s, auto& m) { const char byte = static_cast<char>(s.x[0]); static_cast<void>(output_stream(m, standard_streams[1], std::string_view(&byte, 1))); return s.x[0] & 255; }, UINT32_MAX);
    for (const bool va : {false, true}) {
        install(va ? "_vprintf" : "_printf", [this, va](auto& s, auto& m) {
            return print_formatted(m, s.fpcr, PrintfTarget::stream, standard_streams[1], s.x[0], va ? s.x[1] : s.sp);
        }, UINT32_MAX);
        install(va ? "_vfprintf" : "_fprintf", [this, va](auto& s, auto& m) {
            libc_hooks.file(s.x[0]);
            return print_formatted(m, s.fpcr, PrintfTarget::stream, s.x[0], s.x[1], va ? s.x[2] : s.sp);
        }, UINT32_MAX);
    }
    for (const auto va : {false, true}) install(va ? "_vsnprintf" : "_snprintf", [this, va](auto& s, auto& m) {
        return print_formatted(m, s.fpcr, PrintfTarget::buffer, s.x[0], s.x[2], va ? s.x[3] : s.sp, s.x[1]);
    }, UINT32_MAX);
    for (const auto va : {false, true}) install(va ? "_vsprintf" : "_sprintf", [this, va](auto& s, auto& m) {
        return print_formatted(m, s.fpcr, PrintfTarget::buffer, s.x[0], s.x[1], va ? s.x[2] : s.sp);
    }, UINT32_MAX);
    for (const auto va : {false, true}) install(va ? "_vasprintf" : "_asprintf", [this, va](auto& s, auto& m) {
        return print_formatted(m, s.fpcr, PrintfTarget::allocated, s.x[0], s.x[1], va ? s.x[2] : s.sp);
    }, UINT32_MAX);
    install("_getenv", [this](auto& s, auto& m) {
        const auto key = text(m, s.x[0]);
        if (key.empty() || key.find('=') != std::string::npos) return std::uint64_t{0};
        std::lock_guard lock(mutex);
        const auto vector = m.read64(environment_location(m));
        if (!vector) return std::uint64_t{0};
        const auto prefix = key + '=';
        if (!fork_child && vector == environment_array) {
            for (const auto& value : context.environment) if (value.starts_with(prefix))
                return add(environment_string(m, value), prefix.size());
            return std::uint64_t{0};
        }
        for (std::uint64_t index = 0; index < 65536; ++index) {
            const auto slot = add(vector, index * 8);
            validate(m, slot, 8, false);
            const auto item = m.read64(slot);
            if (!item) break;
            if (text(m, item).starts_with(prefix)) return add(item, prefix.size());
        }
        return std::uint64_t{0};
    }, 0);
    install("_setenv", [this](auto& s, auto& m) {
        const auto key = text(m, s.x[0]), value = text(m, s.x[1]);
        if (key.empty() || key.find('=') != std::string::npos) throw ServiceError{einval};
        std::lock_guard lock(mutex);
        auto& environment = mutable_environment(m);
        auto found = std::find_if(environment.begin(), environment.end(), [&](const auto& item) { return item.starts_with(key + '='); });
        if (found != environment.end()) { if (!s.x[2]) return std::uint64_t{0}; *found = key + '=' + value; }
        else environment.push_back(key + '=' + value);
        publish_environment(m);
        return std::uint64_t{0};
    });
    install("_unsetenv", [this](auto& s, auto& m) {
        const auto key = text(m, s.x[0]);
        if (key.empty() || key.find('=') != std::string::npos) throw ServiceError{einval};
        std::lock_guard lock(mutex);
        std::erase_if(mutable_environment(m), [&](const auto& value) { return value.starts_with(key + '='); });
        publish_environment(m);
        return std::uint64_t{0};
    });
    install("_getcwd", [this](auto& s, auto& m) {
        std::filesystem::path directory;
        if (overlay) directory = overlay->cwd;
        else { std::lock_guard lock(mutex); directory = context.working_directory; }
        const auto value = guest_path_string(directory);
        auto address = s.x[0];
        if (!address) address = allocate(std::max<std::uint64_t>(value.size() + 1, s.x[1]));
        else if (s.x[1] == 0) throw ServiceError{einval};
        else if (s.x[1] <= value.size()) throw ServiceError{erange};
        put_text(m, address, value);
        return address;
    }, 0);
    install("_chdir", [this](auto& s, auto& m) { return change_directory(path(m, s.x[0])); });
    install("_mkdir", [this](auto& s, auto& m) { return make_directory(filesystem_path(m, s.x[0])); });
    install("_unlink", [this](auto& s, auto& m) {
        remove_path(filesystem_path(m, s.x[0]), false);
        return std::uint64_t{0};
    });
    install("_rmdir", [this](auto& s, auto& m) {
        const auto value = path(m, s.x[0]);
        if (is_random_device(value)) throw ServiceError{enotdir};
        refuse_read_only(value);
        remove_path(value, true);
        return std::uint64_t{0};
    });
    install("_rename", [this](auto& s, auto& m) {
        rename_and_notify(filesystem_path(m, s.x[0]), filesystem_path(m, s.x[1], true, CaseResolveMode::parent_only));
        return std::uint64_t{0};
    });
    install("_opendir", [this](auto& s, auto& m) {
        const auto name = text(m, s.x[0]);
        return new_directory(m, translate_path(name), path_text(utf8_path(name).lexically_normal()) == "/");
    }, 0);
    // __getdirentries64 uses 8-byte records and a descriptor-owned cursor.
    // Validate the complete result before writing it or advancing the cursor.
    install("___getdirentries64", [this](auto& s, auto& m) -> std::uint64_t {
        const auto record = file(static_cast<int>(s.x[0]));
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (!record->directory) throw ServiceError{enotdir};
        if (!record->directory_cursor) record->directory_cursor = std::make_shared<DirectoryCursor>();
        auto& cursor = *record->directory_cursor;
        if (!cursor.listing) {
            auto listing = std::make_shared<Directory>();
            listing->snapshot(record->path, record->guest_root);
            cursor.listing = std::move(listing);
        }
        const auto& listing = *cursor.listing;
        const auto record_size = [&](std::size_t index) {
            const auto length = listing.entry_at(index).first.size();
            if (length > 1023) throw ServiceError{erange};
            return static_cast<std::uint32_t>((22 + length + 7) & ~7ULL);
        };
        auto next = cursor.position;
        std::uint64_t bytes = 0;
        while (next < listing.size()) {
            const auto length = record_size(next);
            if (length > s.x[2] - bytes) break;
            bytes += length;
            ++next;
        }
        if (!bytes && next < listing.size()) throw ServiceError{einval};
        validate(m, s.x[1], bytes, true);
        if (s.x[3]) {
            validate(m, s.x[3], 8, true);
            m.write64(s.x[3], cursor.position);
        }
        if (bytes) m.fill_bytes(s.x[1], 0, bytes);
        auto address = s.x[1];
        for (auto index = cursor.position; index < next; ++index) {
            const auto length = record_size(index);
            listing.write_entry(m, address, index, length);
            address += length;
        }
        cursor.position = next;
        return bytes;
    });
    install("_readdir", [this](auto& s, auto& m) {
        std::lock_guard lock(mutex);
        const auto found = directories.find(s.x[0]);
        if (found == directories.end()) throw ServiceError{ebadf};
        auto& directory = found->second;
        return directory.read(m, directory.buffer);
    }, 0);
    context.install_export(std::string(system_library), "_readdir$INODE64", *context.resolve(system_library, "_readdir"));
    install("_closedir", [this](auto& s, auto&) { std::uint64_t buffer; std::optional<int> descriptor; { std::lock_guard lock(mutex); const auto found = directories.find(s.x[0]); if (found == directories.end()) throw ServiceError{ebadf}; buffer = found->second.buffer; descriptor = found->second.descriptor; directories.erase(found); } if (descriptor) static_cast<void>(close(*descriptor)); context.release_guest(buffer); context.release_guest(s.x[0]); return std::uint64_t{0}; });
    // long telldir(DIR*) / void seekdir(DIR*, long): the position among the directory's entries.
    install("_telldir", [this](auto& s, auto&) { std::lock_guard lock(mutex); const auto found = directories.find(s.x[0]); if (found == directories.end()) throw ServiceError{ebadf}; return static_cast<std::uint64_t>(found->second.at); });
    install("_seekdir", [this](auto& s, auto&) { std::lock_guard lock(mutex); const auto found = directories.find(s.x[0]); if (found == directories.end()) throw ServiceError{ebadf}; found->second.at = static_cast<std::size_t>(std::min<std::uint64_t>(s.x[1], found->second.size())); return std::uint64_t{0}; });
    install("_rewinddir", [this](auto& s, auto&) { std::lock_guard lock(mutex); const auto found = directories.find(s.x[0]); if (found == directories.end()) throw ServiceError{ebadf}; found->second.at = 0; return std::uint64_t{0}; });
    // clock_gettime and clock_gettime_nsec_np: install_darwin_support (misc/support.cpp).
    install("_gettimeofday", [this](auto& s, auto& m) {
        if (s.x[0]) validate(m, s.x[0], 16, true);
        if (s.x[1]) validate(m, s.x[1], 8, true);
        const auto micros = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        if (s.x[1]) {
            // Darwin struct timezone {int tz_minuteswest; int tz_dsttime;}: the
            // standard-time offset west of UTC and whether DST is in effect now,
            // from the guest's own localtime_r (so TZ=UTC gives 0/0).
            const auto local = context.resolve(system_library, "_localtime_r");
            const auto standard = context.resolve(system_library, "_timezone");
            if (!local || !standard) throw ServiceError{enosys};
            // Scratch from the guest heap (a guest mapping per call cost ~50 us).
            const auto scratch = allocate(64);
            std::int64_t offset; std::uint32_t summer;
            try {
                m.write64(scratch, static_cast<std::uint64_t>(micros / 1000000));
                const std::array<std::uint64_t, 2> arguments{scratch, scratch + 8};
                if (EngineAdapter(context.calling_engine()).call(local->address, arguments) != scratch + 8) throw ServiceError{eoverflow};
                summer = m.read32(scratch + 8 + 32);
                // localtime_r refreshes the guest's seconds west of UTC.
                // A daylight transition can shift the clock by half an hour.
                offset = std::bit_cast<std::int64_t>(m.read64(standard->address));
                release(scratch);
            } catch (...) { release(scratch); throw; }
            const auto dst = std::bit_cast<std::int32_t>(summer) > 0;
            m.write32(s.x[1], static_cast<std::uint32_t>(offset / 60));
            m.write32(s.x[1] + 4, dst ? 1U : 0U);
        }
        if (s.x[0]) { m.write64(s.x[0], static_cast<std::uint64_t>(micros / 1000000)); m.write32(s.x[0] + 8, static_cast<std::uint32_t>(micros % 1000000)); m.write32(s.x[0] + 12, 0); }
        return std::uint64_t{0};
    });
    install("_time", [](auto& s, auto& m) { const auto value = static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count()); if (s.x[0]) m.write64(s.x[0], value); return value; });
    install("_getpagesize", [](auto&, auto&) { return darwin_arm64_page_size; });
    // long sysconf(int name), Darwin's <unistd.h> numbering: the limits this system has (macOS 14's where
    // they are the platform's own: ARG_MAX, the passwd/group buffer sizes, IOV_MAX), the processors and
    // physical pages of the host, CLK_TCK 100, and the POSIX options as macOS reports them (200112 when
    // provided; -1, without an error, when not). A name this list does not know is EINVAL.
    install("_getdtablesize", [this](auto&, auto&) { return static_cast<std::uint64_t>(nofile_limit()); });
    install("_sysconf", [this](auto& s, auto&) -> std::uint64_t {
        constexpr std::int64_t posix = 200112, absent = -1;
        const auto processors = static_cast<std::int64_t>(std::max(1U, std::thread::hardware_concurrency()));
        std::int64_t value{};
        switch (static_cast<std::int32_t>(s.x[0])) {
        case 1: value = 1048576; break;                     // _SC_ARG_MAX
        case 2: { // _SC_CHILD_MAX
            std::lock_guard lock(mutex);
            const auto soft = nproc_soft_limit_locked();
            if (soft > INT64_MAX) throw ServiceError{eoverflow};
            return soft == INT64_MAX ? UINT64_MAX : soft;
        }
        case 3: value = 100; break;                         // _SC_CLK_TCK
        case 4: value = 16; break;                          // _SC_NGROUPS_MAX
        case 5: case 26: { // LP64 sysconf reports the soft limit, even RLIM_INFINITY.
            std::lock_guard lock(mutex);
            const auto soft = nofile_soft_limit_locked();
            return soft <= INT64_MAX ? soft : UINT64_MAX;
        }
        case 6: case 7: case 8: case 17: value = posix; break;   // _SC_JOB_CONTROL, _SC_SAVED_IDS, _SC_VERSION, _SC_2_VERSION
        case 9: case 11: value = 99; break;                 // _SC_BC_BASE_MAX, _SC_BC_SCALE_MAX
        case 10: value = 2048; break;                       // _SC_BC_DIM_MAX
        case 12: value = 1000; break;                       // _SC_BC_STRING_MAX
        case 13: value = 2; break;                          // _SC_COLL_WEIGHTS_MAX
        case 14: value = 32; break;                         // _SC_EXPR_NEST_MAX
        case 15: value = 2048; break;                       // _SC_LINE_MAX
        case 16: value = 255; break;                        // _SC_RE_DUP_MAX
        case 27: value = 255; break;                        // _SC_TZNAME_MAX
        case 29: value = static_cast<std::int64_t>(darwin_arm64_page_size); break;   // _SC_PAGESIZE
        case 42: value = aio_list_limit; break;             // _SC_AIO_LISTIO_MAX
        case 43: value = aio_process_limit; break;          // _SC_AIO_MAX
        case 44: value = absent; break;                     // _SC_AIO_PRIO_DELTA_MAX
        // Darwin queries kern.sysv.semmns here even though sem_init is unavailable.
        case 49: value = ipc_limits::semmns; break;         // _SC_SEM_NSEMS_MAX
        case 50: value = ipc_limits::semaphore_value; break; // _SC_SEM_VALUE_MAX
        case 56: value = 1024; break;                       // _SC_IOV_MAX
        case 57: case 58: value = processors; break;        // _SC_NPROCESSORS_CONF, _SC_NPROCESSORS_ONLN
        case 70: case 71: value = 4096; break;              // _SC_GETGR_R_SIZE_MAX, _SC_GETPW_R_SIZE_MAX
        case 72: case 73: case 101: value = 255; break;     // _SC_HOST_NAME_MAX, _SC_LOGIN_NAME_MAX, _SC_TTY_NAME_MAX
        case 85: value = 4; break;                          // _SC_THREAD_DESTRUCTOR_ITERATIONS
        case 86: value = 512; break;                        // _SC_THREAD_KEYS_MAX
        case 93: value = 16384; break;                      // _SC_THREAD_STACK_MIN
        case 107: value = INT32_MAX; break;                 // _SC_ATEXIT_MAX
        case 120: value = 32; break;                        // _SC_SYMLOOP_MAX
        case 200: {                                         // _SC_PHYS_PAGES
            const auto memory = host::system::memory();
            if (!memory) throw ServiceError{einval};
            value = static_cast<std::int64_t>(memory->physical / darwin_arm64_page_size);
            break;
        }
        // POSIX options provided here: fsync, mapped files, memory protection, the monotonic clock,
        // reader-writer locks, regular expressions, the shell, spawn, threads and their safe functions, IPv6.
        case 38: case 47: case 32: case 74: case 76: case 77: case 78: case 79: case 96: case 91: case 118:
            value = posix; break;
        // Not provided: asynchronous and prioritized I/O, memory locking, message passing, priority
        // scheduling, real-time signals, unnamed semaphores, shared memory objects, synchronized I/O,
        // timers, barriers, spin locks, typed memory, tracing.
        case 28: case 30: case 31: case 33: case 34: case 35: case 36: case 37: case 39: case 40: case 41:
        case 66: case 80: case 102: case 97:
            value = absent; break;
        default: throw ServiceError{einval};
        }
        return static_cast<std::uint64_t>(value);
    });
    install("_sysctl", [](auto& s, auto& m) { return numeric_sysctl(s, m); });
    install("_sysctlbyname", [](auto& s, auto& m) {
        const auto value = sysctl_named(text(m, s.x[0]));
        if (!value) throw ServiceError{enoent};
        return sysctl_output(m, *value, s.x[1], s.x[2], s.x[3], s.x[4]);
    });
    install("_sysctlnametomib", [](auto& s, auto& m) { return sysctl_name_to_mib(m, text(m, s.x[0]), s.x[1], s.x[2]); });
    install("_getpid", [this](auto&, auto&) { return static_cast<std::uint64_t>(process_id()); });
    install("_getentropy", [](auto& s, auto& m) { if (s.x[1] > 256) throw ServiceError{eio}; random_guest_bytes(m, s.x[0], s.x[1]); return std::uint64_t{0}; });
    install("_arc4random", [](auto&, auto&) {
        std::array<std::uint8_t, 4> bytes{};
        try { cryptographic_random(bytes); }
        catch (const ServiceError&) { throw std::runtime_error("Darwin arc4random host entropy provider failed"); }
        std::uint32_t value{}; std::memcpy(&value, bytes.data(), sizeof(value)); return static_cast<std::uint64_t>(value);
    });
    install("_arc4random_buf", [](auto& s, auto& m) {
        try { random_guest_bytes(m, s.x[0], bounded_size(s.x[1])); }
        catch (const ServiceError& error) { if (error.value == eio) throw std::runtime_error("Darwin arc4random_buf host entropy provider failed"); throw; }
        return std::uint64_t{0};
    });
    install("_atexit", [this](auto& s, auto&) { context.register_finalizer(s.x[0], 0, 0); return std::uint64_t{0}; });
    install("___cxa_atexit", [this](auto& s, auto&) { context.register_finalizer(s.x[0], s.x[1], s.x[2]); return std::uint64_t{0}; });
    install("___cxa_finalize", [this](auto& s, auto&) { context.run_finalizers(s.x[0] ? std::optional(s.x[0]) : std::nullopt); return std::uint64_t{0}; });
    // These replacement bodies are guest ARM64 code. A real SVC exits the run;
    // synthetic host callbacks deliberately have ordinary return semantics.
    const auto cleanup = context.install_function("__alchemy_exit_cleanup",
        [this](auto&, auto&) {
            // exit() on the child side of an emulated fork must not run the
            // parent's atexit handlers or thread cleanup: it is _exit there.
            if (fork_child) return;
            // The autoreleased objects stay alive for the atexit handlers and static destructors, as on
            // Darwin (LibreOffice's read a string an early drain had freed); they are drained after them.
            const auto current = context.current_thread();
            current->exiting_process = true;
            if (context.cleanup_thread) context.cleanup_thread(*current);
            context.run_finalizers();
            if (context.cleanup_objects) context.cleanup_objects(*current);
        }, "alchemy.internal");
    const std::array<std::uint32_t, 14> exit_instructions{
        0xd10083ffU, // sub sp, sp, #32
        0xa9017bfdU, // stp x29, x30, [sp, #16]
        0xf90003e0U, // str x0, [sp]
        0xd2800010U | (static_cast<std::uint32_t>(cleanup & 0xffff) << 5),
        0xf2a00010U | (static_cast<std::uint32_t>((cleanup >> 16) & 0xffff) << 5),
        0xf2c00010U | (static_cast<std::uint32_t>((cleanup >> 32) & 0xffff) << 5),
        0xf2e00010U | (static_cast<std::uint32_t>((cleanup >> 48) & 0xffff) << 5),
        0xd63f0200U, // blr x16
        0xf94003e0U, // ldr x0, [sp]
        0xa9417bfdU, // ldp x29, x30, [sp, #16]
        0x910083ffU, // add sp, sp, #32
        0xd2800030U, // mov x16, #1
        0xd4001001U, // svc #0x80
        0xd4200000U};
    const auto exit_address = context.allocate_guest(sizeof(exit_instructions));
    for (std::size_t index = 0; index < exit_instructions.size(); ++index)
        context.calling_engine().write32(exit_address + index * 4, exit_instructions[index]);
    context.calling_engine().set_memory_access(exit_address, true, false, true);
    context.install_export(std::string(system_library), "_exit", {exit_address, ExportKind::function});
    const auto raw_exit = context.allocate_guest(12);
    context.calling_engine().write32(raw_exit, 0xd2800030U);
    context.calling_engine().write32(raw_exit + 4, 0xd4001001U);
    context.calling_engine().write32(raw_exit + 8, 0xd4200000U);
    context.calling_engine().set_memory_access(raw_exit, true, false, true);
    context.install_export(std::string(system_library), "__exit", {raw_exit, ExportKind::function});
    // The raw exit stub under a private name, for exec() without fork().
    context.install_export(std::string(system_library), "__alchemy_raw_exit", {raw_exit, ExportKind::function});
    context.install_export(std::string(system_library), "__Exit", {raw_exit, ExportKind::function});
    install("_abort", [this](auto&, auto& memory) -> std::uint64_t {
        constexpr std::uint32_t sigabrt = 6;
        // A pre-exec worker shares the parent's streams and signal handlers.
        // Report only its own death, without entering parent guest code.
        if (fork_child) fork_child_signal(sigabrt);
        static thread_local bool aborting = false;
        if (!aborting) {
            aborting = true;
            struct Reset {
                bool& flag;
                ~Reset() { flag = false; }
            } reset{aborting};
            // Darwin abort flushes stdio and gives a caught SIGABRT one
            // chance to take control, even if the caller blocked it.
            try { flush_streams(memory, true); } catch (const ServiceError&) {}
            const auto identity = context.current_thread()->identity;
            bool caught = false;
            {
                std::lock_guard lock(mutex);
                caught = signal_actions[sigabrt].handler > 1;
                if (caught) {
                    signal_masks[identity] &= ~(1U << (sigabrt - 1));
                    publish_signal_masks();
                }
            }
            if (caught && deliver_self_signal) {
                deliver_self_signal(sigabrt);
                if (const auto status = context.requested_exit()) return *status;
            }
        }
        fatal_signal(sigabrt, "Darwin abort() called");
    });
    install("___stack_chk_fail", [this](auto&, auto&) -> std::uint64_t {
        // Darwin's stack protector calls __abort directly, bypassing handlers.
        fatal_signal(6, "Darwin guest stack protector failure");
    });
    const auto canary = context.allocate_guest(8);
    context.calling_engine().write64(canary, 0x8a13be027ff30000ULL);
    context.install_export(std::string(system_library), "___stack_chk_guard", {canary, ExportKind::data});
    // libm: install_darwin_numeric (misc/numeric_math.cpp).
    install("_mmap", [this, fork_sections](auto& s, auto& m) {
        constexpr std::uint64_t map_shared = 1, map_private = 2, map_anonymous = 0x1000;
        auto flags = s.x[3];
        const auto protection = s.x[2];
        if ((flags & map_shared) && (flags & map_anonymous) && !(flags & map_private)) {
            if (fork_sections) {
                // A fork must inherit a view of the same anonymous object.
                // Give that object a process-independent key for shared waits.
                if (!s.x[1] || s.x[5] || s.x[1] > transfer_limit || (protection & ~3ULL) ||
                    (flags & ~(map_shared | map_anonymous | 0x40ULL | 0x200ULL | 0x400ULL))) throw ServiceError{einval};
                const auto size = page_round(s.x[1]);
                const auto handle = host::sections::create_section(size);
                if (!handle) throw ServiceError{enomem};
                const host::OwnedHandle owned(*handle);
                std::optional<std::uint64_t> mapped;
                try {
                    mapped = engine_map_section(context.main_engine(), 0, size, reinterpret_cast<void*>(handle->value),
                                                0, size, true, (protection & 3) != 0, (protection & 2) != 0);
                } catch (const std::exception&) { throw ServiceError{enomem}; }
                if (!mapped) throw ServiceError{enosys};
                static std::atomic<std::uint64_t> next_object{};
                auto key = "anon-" + std::to_string(process_id()) + "-" + std::to_string(++next_object);
                std::lock_guard lock(mutex);
                mappings.emplace(*mapped, Mapping{size, false, true, true, std::move(key), 0, size});
                section_mappings.fetch_add(1);
                return *mapped;
            }
            // The synchronous worker already shares its parent's address space.
            flags = (flags & ~map_shared) | map_private;
        }
        else if (flags & map_shared) {
            if (const auto mapped = map_shared_file(s.x[0], s.x[1], protection, flags, static_cast<int>(s.x[4]), s.x[5]))
                return mapped;
            flags = map_private;   // read-only, engine without section views: a private copy
        }
        constexpr std::uint64_t map_fixed = 0x10, map_jit = 0x800, hints = 0x40 | 0x200 | 0x400;
        // MAP_FIXED anonymous memory over pages of the calling thread's own
        // stack below its stack pointer replaces them, as on Darwin: they read
        // as zeros with the requested protection. Rust's runtime remaps the
        // lowest page of the main thread's stack this way for its guard page.
        if ((flags & map_fixed) && (flags & map_anonymous) && (flags & map_private) && s.x[1] &&
            s.x[0] % darwin_arm64_page_size == 0 && s.x[1] <= transfer_limit && !(protection & ~7ULL)) {
            const auto [low, high] = context.calling_engine().stack_bounds();
            const auto size = page_round(s.x[1]);
            if (s.x[0] >= low && s.x[0] <= high && size <= high - s.x[0] && s.x[0] + size <= s.sp) {
                protect_engine_range(context.calling_engine(), s.x[0], size, true, true, false);
                m.fill_bytes(s.x[0], 0, size);
                protect_engine_range(context.calling_engine(), s.x[0], size, (protection & 1) != 0, (protection & 2) != 0,
                                     (protection & 4) != 0);
                return s.x[0];
            }
        }
        if ((flags & map_anonymous) && vm_space.enabled()) {
            if (s.x[5] != 0) throw ServiceError{einval};
            return vm_result([&] { return vm_space.map(s.x[0], s.x[1], protection, flags); });
        }
        // A private file copy on engines with VM ranges is anonymous memory
        // (DarwinVmSpace: hints, MAP_FIXED, partial munmap and mprotect) that
        // the file's bytes are read into.
        const bool ranged_copy = vm_space.enabled() && !(flags & map_anonymous);
        const bool fixed_copy = ranged_copy && (flags & map_fixed);
        if ((flags & map_fixed) && !ranged_copy) {
            notice((flags & map_anonymous) ? "mmap(MAP_FIXED) needs an engine with Darwin VM ranges"
                                           : "mmap(MAP_PRIVATE | MAP_FIXED) of a file is unsupported: file copies are placed by Alchemy");
            throw ServiceError{einval};
        }
        flags &= ~map_fixed;
        // A non-null address without MAP_FIXED is only a hint; MAP_NORESERVE,
        // MAP_HASSEMAPHORE, MAP_NOCACHE and (anonymous) MAP_JIT change nothing here.
        flags &= ~(hints | ((flags & map_anonymous) ? map_jit : 0));
        if (!s.x[1] || (protection & ~7ULL) ||
            (flags != map_private && flags != (map_private | map_anonymous))) throw ServiceError{einval};
        if ((flags & map_anonymous) ? (s.x[5] != 0) : (s.x[5] % darwin_arm64_page_size != 0)) throw ServiceError{einval};
        // Address-space reservations (PROT_NONE or beyond the copy limit) need an
        // engine that can reserve without backing and commit through mprotect.
        if ((flags & map_anonymous) && (protection == 0 || s.x[1] > transfer_limit) && s.x[1] <= (1ULL << 40)) {
            if (const auto reserved = reserve_engine_range(context.main_engine(), page_round(s.x[1]),
                    darwin_arm64_page_size, (protection & 1) != 0, (protection & 2) != 0)) {
                std::lock_guard lock(mutex);
                mappings.emplace(*reserved, Mapping{page_round(s.x[1]), true});
                return *reserved;
            }
        }
        if (s.x[1] > transfer_limit) throw ServiceError{einval};
        const auto size = page_round(s.x[1]);
        // Check the descriptor and complete the read before MAP_FIXED can
        // discard an existing private mapping. Even a write-only protection
        // request needs read access to the underlying file.
        std::vector<std::uint8_t> bytes;
        if (!(flags & map_anonymous)) {
            if ((fixed_copy && s.x[0] % darwin_arm64_page_size) || s.x[5] > INT64_MAX) throw ServiceError{einval};
            const auto record = file(static_cast<int>(s.x[4]));
            if (record->directory) throw ServiceError{eisdir};
            if (record->random_device) throw ServiceError{enosys};
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (!record->readable) throw ServiceError{eacces};
            if (!record->native) throw ServiceError{ebadf};
            const auto file_pages = page_round(file_size(record->native));
            if (s.x[5] > file_pages || size > file_pages - s.x[5])
                throw std::runtime_error("Darwin mmap beyond file pages requires Transmute fault-backed mappings");
            bytes.resize(bounded_size(size));
            // A positional read on a synchronous Windows handle can still
            // update its shared offset. Restore it under the description lock.
            const auto previous = host::files::seek(record->native, 0, host::files::Whence::current);
            if (!previous) throw ServiceError{crt_failure(previous.error())};
            const auto read = host::files::read_at(record->native, std::as_writable_bytes(std::span(bytes)), s.x[5]);
            if (const auto restored = host::files::seek(record->native, static_cast<std::int64_t>(*previous), host::files::Whence::set); !restored)
                throw ServiceError{crt_failure(restored.error())};
            if (!read) throw ServiceError{crt_failure(read.error())};
            bytes.resize(*read);
        }
        const auto address = ranged_copy
            ? vm_result([&] { return vm_space.map(s.x[0], size, 3, map_private | map_anonymous | (fixed_copy ? map_fixed : 0)); })
            : context.allocate_guest(size, darwin_arm64_page_size);
        try {
            if (!bytes.empty()) m.write_bytes(address, bytes);
            if (ranged_copy) {
                if (protection != 3) vm_result([&] { return vm_space.protect(address, size, protection); });
                return address;
            }
            m.set_memory_access(address, (protection & 1) != 0, (protection & 2) != 0, (protection & 4) != 0);
            std::lock_guard lock(mutex);
            mappings.emplace(address, Mapping{size});
            return address;
        } catch (...) {
            if (ranged_copy) { try { vm_space.unmap(address, size); } catch (...) {} }
            else context.release_guest(address);
            throw;
        }
    });
    install("_munmap", [this](auto& s, auto&) {
        if (vm_space.enabled()) return unmap_ranges(s.x[0], s.x[1]);
        if (!s.x[1] || s.x[1] > transfer_limit || s.x[0] % darwin_arm64_page_size) throw ServiceError{einval};
        const auto length = page_round(s.x[1]);
        { std::lock_guard lock(mutex); const auto found = mappings.find(s.x[0]);
          if (found == mappings.end() || found->second.size != length) EngineAdapter::require("range unmapping for partial Darwin munmap");
          if (found->second.engine_reserved || found->second.section) {
              update_mapping_time(found->second, s.x[0], found->second.view);
              if (found->second.section) section_mappings.fetch_sub(1);
              mappings.erase(found); context.main_engine().unmap_memory(s.x[0]); return std::uint64_t{0}; }
          mappings.erase(found); }
        context.release_guest(s.x[0]);
        return std::uint64_t{0};
    });
    install("_mprotect", [this](auto& s, auto& m) {
        if (vm_space.enabled() && vm_result([&] { return vm_space.protect(s.x[0], s.x[1], s.x[2]); })) return std::uint64_t{0};
        if ((s.x[2] & ~7ULL) || s.x[0] % darwin_arm64_page_size || s.x[1] > transfer_limit) throw ServiceError{einval};
        if (!s.x[1]) return std::uint64_t{0};
        const auto length = page_round(s.x[1]);
        if (s.x[0] > UINT64_MAX - length) throw ServiceError{einval};
        {
            std::lock_guard lock(mutex);
            // Check every overlapping section, including a subrange of
            // SHM_RDONLY or a range crossing multiple mmap/shmat views.
            auto first = mappings.lower_bound(s.x[0]);
            if (first != mappings.begin()) {
                const auto prev = std::prev(first);
                if (prev->first + prev->second.size > s.x[0]) first = prev;
            }
            for (auto it = first; it != mappings.end() && it->first < s.x[0] + length; ++it) {
                const auto& view = it->second;
                if (view.section && (((s.x[2] & 2) && !view.writable_section) || (s.x[2] & 4)))
                    throw ServiceError{eacces};
            }
            if (first == mappings.end() || first->first != s.x[0] || first->second.size != length) {
                if (protect_engine_range(context.main_engine(), s.x[0], length, (s.x[2] & 1) != 0, (s.x[2] & 2) != 0, (s.x[2] & 4) != 0)) return std::uint64_t{0};
                EngineAdapter::require("range protection for partial Darwin mprotect");
            }
        }
        m.set_memory_access(s.x[0], (s.x[2] & 1) != 0, (s.x[2] & 2) != 0, (s.x[2] & 4) != 0);
        return std::uint64_t{0};
    });
    install_extra();
    install_python_services();
    install_memory_streams();
    install_async_io();
    install_process_identity();
    install_fault_signals();
    install_file_services();
    install_network_services();
    install_libsystem_files();
    install_sysv_shm();
    install_terminals();
    install_darwin_support(context);
    install_darwin_libsystem_extra(context, {
        [this] { const auto identity = context.current_thread()->identity; std::lock_guard lock(mutex); return signal_masks[identity]; },
        [this](std::uint32_t value) {
            const auto identity = context.current_thread()->identity;
            std::lock_guard lock(mutex); signal_masks[identity] = value & ~((1U << 8) | (1U << 16)); // SIGKILL/SIGSTOP stay unblocked
            publish_signal_masks();
        }});
    // Replaces libsystem_extra's madvise: MADV_FREE of anonymous memory lets the host drop its pages.
    install("_madvise", [this](auto& s, auto&) {
        if (vm_space.enabled() && vm_result([&] { return vm_space.advise(s.x[0], s.x[1], s.x[2]); })) return std::uint64_t{0};
        // Advice 0-9 never changes visible contents of other memory (MADV_FREE may keep pages).
        if (s.x[2] > 9) throw ServiceError{einval};
        return std::uint64_t{0};
    });
    // Last: replaces the stubs above (popen, pclose) and the ENOSYS process calls.
    install_process_services();
    install_inherited_descriptors();
    // NSLog, CoreFoundation and the Objective-C runtime can emit bytes
    // without calling write(2). Resolve the current guest table on each
    // call, including after dup2, close or a fork-worker redirection.
    context.descriptor_output = [this](unsigned fd, std::span<const std::uint8_t> data) -> OutputResult {
        if (fd >= 4096) return {0, ebadf};
        try {
            const auto descriptor = static_cast<int>(fd);
            const auto record = descriptor_file(descriptor);
            if (record && record->directory) return {0, eisdir};
            if (record ? !record->writable : descriptor == 0) return {0, ebadf};
            if (!record || !record->socket) return write_file_bytes(record, descriptor, data);
            // Socket and terminal writes use the guest-memory adapter for
            // blocking, signal handling and terminal output processing.
            if (data.empty()) return {};
            auto& memory = context.calling_engine();
            const auto address = context.allocate_guest(data.size());
            struct Release {
                ProcessContext& context;
                std::uint64_t address;
                ~Release() { context.release_guest(address); }
            } release_scratch{context, address};
            memory.write_bytes(address, data);
            const auto count = record->socket->terminal ? terminal_write(memory, record, address, data.size())
                : network_io(memory, record, address, data.size(), 0, true);
            return {static_cast<std::size_t>(count), 0};
        } catch (const ServiceError& failure) {
            return {0, failure.value};
        } catch (const std::bad_alloc&) {
            return {0, enomem};
        }
    };
    // These calls do not yet test for pthread cancellation. The separate
    // _nanosleep$NOCANCEL entry in fs/files.cpp skips the ordinary sleep check.
    for (const auto target : {"_accept", "_aio_suspend", "_connect", "_fsync", "_msync", "_openat", "_poll", "_pread", "_pwrite",
                              "_readv", "_writev", "_recvfrom", "_recvmsg", "_sendmsg", "_sendto", "_select$DARWIN_EXTSN"}) {
        const auto found = context.resolve(system_library, target);
        if (!found) throw std::logic_error(std::string("Alchemy libSystem: no ") + target + " for its $NOCANCEL variant");
        context.install_export(std::string(system_library), std::string(target) + "$NOCANCEL", *found);
    }
    context.install_export(std::string(system_library), "_lstat64", *context.resolve(system_library, "_lstat"));
    // int mlockall(int) / munlockall(void): ENOSYS, as Darwin's kernel answers them (mlock locks ranges).
    for (const auto name : {"_mlockall", "_munlockall"})
        install(name, [](auto&, auto&) -> std::uint64_t { throw ServiceError{enosys}; });
}

std::uint64_t DarwinServices::Impl::syscall(std::uint64_t number, transmute::CpuState& s, transmute::GuestMemory& m) {
    switch (number) {
    case 1: fork_child_exit(static_cast<std::uint32_t>(s.x[0]));   // only the child side of an emulated fork
    case 3: return read(m, static_cast<int>(s.x[0]), s.x[1], s.x[2]);
    case 4: return write(m, static_cast<int>(s.x[0]), s.x[1], s.x[2]);
    case 5: return static_cast<std::uint64_t>(open(m, s.x[0], s.x[1], s.x[2]));
    case 6: return close(static_cast<int>(s.x[0]));
    case 20: return process_id();
    case 199: return seek(static_cast<int>(s.x[0]), s.x[1], static_cast<int>(s.x[2]));
    case 202: return numeric_sysctl(s, m);
    case 338: return stat(m, s.x[0], s.x[1], false);
    case 339: return stat(m, s.x[0], s.x[1], true);
    default: throw ServiceError{enosys};
    }
}

DarwinServices::DarwinServices(ProcessContext& context) : impl_(std::make_shared<Impl>(context)) {
    // Test the service lifetime before any provider inspects guest memory.
    install_image_check();
    install();
    context.allocate_runtime_block = [weak = std::weak_ptr{impl_}](std::uint64_t bytes) -> ProcessContext::RuntimeStorage {
        struct Block final : ProcessContext::RuntimeBlock {
            std::weak_ptr<Impl> owner;
            ~Block() {
                if (const auto heap = owner.lock(); heap && base) {
                    try { heap->release(base); }
                    catch (...) { /* A guest may already have freed the allocation. */ }
                }
            }
        };
        const auto heap = weak.lock();
        if (!heap) return {};
        auto block = std::make_shared<Block>();
        block->owner = heap;
        try { block->base = heap->allocate(bytes, 16); }
        catch (const ServiceError& error) { heap->context.set_errno(error.value); return {}; }
        catch (const std::bad_alloc&) { heap->context.set_errno(enomem); return {}; }
        return block;
    };
    if (context.child_launch) context.deliver_parent_signals = [weak = std::weak_ptr{impl_}] {
        if (const auto services = weak.lock()) return services->deliver_parent_signals();
        return false;
    };
    context.poll_wait_signals = [weak = std::weak_ptr{impl_}] {
        const auto services = weak.lock();
        if (!services || services->fork_child || !services->deliver_pending_signals) return false;
        if (services->context.poll_parent_signals()) return true;
        const auto identity = services->context.current_thread()->identity;
        std::uint32_t mask;
        {
            std::lock_guard lock(services->mutex);
            mask = services->signal_masks[identity];
            if (!(services->pending_for_thread(identity) & ~mask)) return false;
        }
        return services->deliver_pending_signals(mask);
    };
}
DarwinServices::~DarwinServices() {
    // Process teardown may be the last reference to a view that was never
    // explicitly synced or unmapped. The engine is still available here.
    std::lock_guard lock(impl_->mutex);
    if (!impl_->track_mapping_times) return;
    for (const auto& [address, mapping] : impl_->mappings) {
        try { impl_->update_mapping_time(mapping, address, mapping.view); }
        catch (...) { /* No caller remains to receive a file-system error. */ }
    }
}
void DarwinServices::install() { impl_->install_all(); }
void DarwinServices::initialize_environment() {
    if (!impl_->environment_array && !impl_->context.main_engine().read64(impl_->environment_cell))
        impl_->update_environment();
}
bool DarwinServices::handles_syscall(std::uint64_t number) const noexcept {
    switch (number) {
    case 1: return impl_->fork_child_handles_exit();   // _exit on the child side of an emulated fork
    case 3: case 4: case 5: case 6: case 20: case 199: case 202: case 338: case 339: return true;
    default: return false;
    }
}
std::optional<std::uint32_t> DarwinServices::supervisor_call(const transmute::SupervisorCall& call,
    transmute::CpuState& state, transmute::GuestMemory& memory) {
    if (call.immediate != 0x80) throw std::runtime_error("unsupported Darwin supervisor-call immediate");
    try {
        state.x[0] = impl_->syscall(state.x[16], state, memory);
        state.x[1] = 0;
        state.nzcv &= ~carry;
    } catch (const ServiceError& error) {
        state.x[0] = error.value;
        state.x[1] = 0;
        state.nzcv |= carry;
    } catch (const std::bad_alloc&) {
        state.x[0] = enomem;
        state.x[1] = 0;
        state.nzcv |= carry;
    } catch (const std::runtime_error&) {
        // Checked bad paths/buffers fault; explicit capability errors retain their diagnosis.
        throw;
    }
    return std::nullopt;
}

} // namespace alchemy
