// DarwinServices' files: *at calls, links, permissions, statvfs/statfs,
// file times, copyfile, temporary files, directories, extended attributes,
// shm_open/msync, and the stdio and wide-character calls installed with them.
#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/libsystem/fs/program_stat.hpp"

namespace alchemy {

std::optional<std::uint32_t> libsystem::explicit_mode(const std::filesystem::path& path) {
    return host::files::recorded_attributes(path_text(path)).permissions;
}

bool libsystem::immutable_directory(const std::filesystem::path& path, bool follow) {
    if (follow) return host::files::recorded_attributes(path_text(path)).immutable_directory;
    const auto info = host::files::metadata(path_text(path), false);
    return info && !info->symlink && info->directory && info->recorded.immutable_directory;
}

bool libsystem::immutable_creation_parent(const std::filesystem::path& path) {
    // O_CREAT can follow a dangling link into a different directory.
    // The target's parent is the one where a new name would appear.
    auto target = path;
    for (unsigned links = 0; is_host_link(target); ++links) {
        // If a target cannot be established, let a non-creating open
        // report the host's lookup error without creating a new name.
        if (links == 32) return true;
        std::error_code error;
        const auto next = std::filesystem::read_symlink(target, error);
        if (error) return true;
        target = target.parent_path() / next;
    }
    return immutable_directory(target.parent_path());
}

void libsystem::require_mutable_entry(const std::filesystem::path& path, bool removing) {
    // A trailing slash on a directory does not change which parent owns
    // the entry. Unlink and rename operate on a final symlink itself.
    const auto entry = path.has_filename() ? path : path.parent_path();
    if (immutable_directory(entry.parent_path()) || (removing && immutable_directory(entry, false)))
        throw ServiceError{eperm};
}

namespace {

std::string descriptor_attribute_path(host::Handle handle) {
    auto name = host::files::attribute_path(handle);
    if (!name) throw ServiceError{file_failure(name.error())};
    return std::move(*name);
}

// std::filesystem::copy can merge into an existing tree. Check every
// destination directory it would enter, stopping at newly created branches.
void check_copy_destination(const std::filesystem::path& from, const std::filesystem::path& to, unsigned depth = 0) {
    std::error_code error;
    const auto target = std::filesystem::status(to, error);
    if (target.type() == std::filesystem::file_type::not_found) {
        if (libsystem::immutable_creation_parent(to)) throw ServiceError{eperm};
        return;
    }
    if (error) throw ServiceError{host_error(error)};
    if (!std::filesystem::is_directory(target)) return;
    if (libsystem::immutable_directory(to)) throw ServiceError{eperm};
    if (!std::filesystem::is_directory(from, error)) return;
    if (depth == 128) throw ServiceError{62}; // ELOOP
    for (std::filesystem::directory_iterator it(from, error), end; !error && it != end; it.increment(error))
        check_copy_destination(it->path(), to / it->path().filename(), depth + 1);
    if (error) throw ServiceError{host_error(error)};
}

// Host attributes are inode-local, so hard links and other Alchemy processes
// see the same flags and mode. Serialize updates of the shared record.
void change_attributes(const std::filesystem::path& path, std::optional<std::uint32_t> mode,
                       std::optional<std::uint32_t> flags, bool follow = true, host::Handle handle = {}) {
    constexpr std::uint32_t no_dump = 1, immutable = 2, hidden = 0x8000;
    if (flags && (*flags & ~(no_dump | immutable | hidden))) throw ServiceError{45}; // ENOTSUP
    static std::mutex changes;
    std::lock_guard lock(changes);
    const auto name = handle ? descriptor_attribute_path(handle) : path_text(path);
    const auto before = handle ? host::files::metadata(handle) : host::files::metadata(name, follow);
    if (!before) throw ServiceError{file_failure(before.error())};
    // Regular files would also require immutable writes, mappings and
    // truncation through existing descriptors. Do not promise those yet.
    if (flags && (*flags & immutable) && (!before->directory || before->symlink)) throw ServiceError{45};
    if (mode && before->recorded.immutable_directory) throw ServiceError{eperm};
    auto next = before->recorded;
    if (mode) next.permissions = *mode & 0777U; // The guest does not grant set-ID privileges.
    if (flags) {
        next.no_dump = (*flags & no_dump) != 0;
        next.immutable_directory = (*flags & immutable) != 0;
    }
    const bool want_hidden = flags ? (*flags & hidden) != 0 : before->hidden;
    const bool want_read_only = mode ? (*mode & 0200) == 0 : before->read_only;
    bool read_only = before->read_only, recorded_changed = false, hidden_changed = false;
    const auto set_read_only = [&](bool value) {
        if (read_only == value) return;
        const auto changed = host::files::set_read_only(name, value);
        if (!changed) throw ServiceError{crt_failure(changed.error())};
        read_only = value;
    };
    const auto update = [&](auto write) {
        auto changed = write();
        // Some filesystems require write permission even for an owner's
        // metadata update. Restore the original attribute on failure.
        if (!changed && read_only && !before->symlink && !(flags && before->directory) &&
            changed.error() == host::Error::access_denied) {
            set_read_only(false);
            changed = write();
        }
        if (!changed && changed.error() == host::Error::unsupported) {
            // A volume without metadata storage still supports the existing
            // read-only projection of chmod. Never claim to store a lost flag.
            if (mode && !before->recorded.permissions) return false;
            throw ServiceError{45}; // ENOTSUP
        }
        if (!changed) throw ServiceError{file_failure(changed.error())};
        return true;
    };
    try {
        if (!want_read_only && !before->symlink) set_read_only(false);
        if (next != before->recorded)
            recorded_changed = update([&] { return host::files::set_recorded_attributes(name, next, follow); });
        if (before->hidden != want_hidden)
            hidden_changed = update([&] { return host::files::set_hidden(name, want_hidden, follow); });
        set_read_only(want_read_only);
    } catch (...) {
        if (hidden_changed) static_cast<void>(host::files::set_hidden(name, before->hidden, follow));
        if (recorded_changed) static_cast<void>(host::files::set_recorded_attributes(name, before->recorded, follow));
        if (read_only != before->read_only) static_cast<void>(host::files::set_read_only(name, before->read_only));
        throw;
    }
}

} // namespace

// Darwin's fallback counts names, including directories and links, but
// charges allocated file blocks only once across hard links. Reuse readdir's
// namespace so provider directories and links without a host entry are seen.
std::array<std::uint64_t, 2> DarwinServices::Impl::directory_statistics(const std::filesystem::path& start, bool guest_root) {
    if (device_node(start) || is_random_device(start)) throw ServiceError{enotdir};
    const auto top = host_metadata(start);
    if (!top.directory) throw ServiceError{enotdir};
    require_recorded_access(top.recorded.permissions, 4);
    std::uint64_t bytes{}, descendants{};
    std::unordered_set<std::uint64_t> visited_dirs{top.inode}, linked_files;
    std::vector<std::filesystem::path> pending{start};
    bool first = true;
    while (!pending.empty()) {
        auto parent = std::move(pending.back());
        pending.pop_back();
        Directory listing;
        try {
            listing.snapshot(parent, first && guest_root);
        } catch (const ServiceError&) {
            if (first) throw;
            continue; // An inaccessible or removed subtree does not fail the whole walk.
        }
        const auto guest = virtual_directory(parent, first && guest_root);
        first = false;
        for (const auto& entry : listing.entries) {
            try {
                auto child = guest ? translate_path((*guest == "/" ? *guest : *guest + "/") + entry.name)
                                   : parent / utf8_path(entry.name);
                if (entry.type == 10 && libsystem::symlink_record(child)) {
                    ++descendants; // A synthetic symlink has no allocated blocks.
                    continue;
                }
                const auto info = host_metadata(child, true);
                ++descendants;
                // A mount point itself is visible, but its contents are on a
                // different volume. /Volumes may alias the root's host drive.
                if (info.device != top.device || (guest && *guest == "/Volumes")) continue;
                if (info.directory && !info.symlink && entry.type != 10) {
                    require_recorded_access(info.recorded.permissions, 4);
                    if (visited_dirs.insert(info.inode).second) pending.push_back(std::move(child));
                    continue;
                }
                if (info.links > 1 && !linked_files.insert(info.inode).second) continue;
                // Match ATTR_FILE_ALLOCSIZE and st_blocks (512-byte units).
                if (info.allocated > static_cast<std::uint64_t>(INT64_MAX) - bytes - 511) throw ServiceError{eoverflow};
                bytes += (info.allocated + 511) & ~std::uint64_t{511};
            } catch (const ServiceError& error) {
                if (error.value == eoverflow) throw;
                // Like getattrlistbulk, ignore individual lookup failures.
            }
        }
    }
    return {bytes, descendants};
}

void DarwinServices::Impl::install_extra() {
    static_cast<void>(context.install_function("___assert_rtn", [](auto& s, auto& m) {
        try {
            const auto function = s.x[0] ? text(m, s.x[0]) : std::string("(unknown)");
            const auto filename = s.x[1] ? text(m, s.x[1]) : std::string("(unknown)");
            const auto expression = s.x[3] ? text(m, s.x[3]) : std::string("(unknown)");
            throw std::runtime_error("Darwin assertion failed: (" + expression + "), function " + function +
                ", file " + filename + ", line " + std::to_string(static_cast<std::uint32_t>(s.x[2])));
        } catch (const ServiceError&) {
            throw std::runtime_error("Darwin assertion failed with an invalid guest diagnostic string");
        }
    }));
    install("_openat", [this](auto& s, auto& m) {
        const auto mode = (s.x[2] & 0x200) ? m.read64(s.sp) : 0666;
        if (static_cast<std::int32_t>(s.x[0]) == -2 || (s.x[1] && m.read8(s.x[1]) == '/'))
            return static_cast<std::uint64_t>(open(m, s.x[1], s.x[2], mode));
        return static_cast<std::uint64_t>(open_path(path_at(m, s.x[0], s.x[1]), s.x[2], mode));
    });
    install("_unlinkat", [this](auto& s, auto& m) {
        if (s.x[2] != 0 && s.x[2] != 0x80) throw ServiceError{einval};
        remove_path(filesystem_path_at(m, s.x[0], s.x[1]), s.x[2] != 0);
        return std::uint64_t{0};
    });
    install("_fdopendir", [this](auto& s, auto& m) {
        const auto descriptor = static_cast<int>(s.x[0]);
        const auto record = file(descriptor);
        if (!record->directory) throw ServiceError{enotdir};
        return new_directory(m, record->path, record->guest_root, descriptor);
    }, 0);
    install("_lstat", [this](auto& s, auto& m) {
        const auto name = path(m, s.x[0]);
        if (virtual_system_node(name)) return stat(m, s.x[0], s.x[1], false);
        if (is_random_device(name)) return random_device_stat(m, s.x[1], name);
        if (const auto* node = device_node(name)) return device_stat(m, s.x[1], *node, current_credentials()[0]);
        if (const auto record = libsystem::symlink_record(name)) {
            validate(m, s.x[1], 144, true);
            m.fill_bytes(s.x[1], 0, 144);
            m.write8(s.x[1] + 4, 0xff); m.write8(s.x[1] + 5, 0xa1);   // S_IFLNK | 0777
            m.write8(s.x[1] + 6, 1);
            m.write32(s.x[1] + 16, current_credentials()[1]);
            m.write32(s.x[1] + 20, current_credentials()[3]);
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
            for (unsigned index = 0; index < 4; ++index) {
                m.write64(s.x[1] + 32 + index * 16, static_cast<std::uint64_t>(now / 1000000000));
                m.write64(s.x[1] + 40 + index * 16, static_cast<std::uint64_t>(now % 1000000000));
            }
            m.write64(s.x[1] + 96, record->size());
            m.write32(s.x[1] + 112, 4096);
            return std::uint64_t{0};
        }
        std::error_code error;
        const auto metadata = host::files::metadata(path_text(name), false);
        if (!metadata && file_failure(metadata.error()) == enoent) {
            const auto value = text(m, s.x[0]);
            if (is_virtual_program(value)) return program_stat(m, s.x[1], value);
        }
        const auto details = host_metadata(metadata);
        const auto link = details.symlink;
        if (error) throw ServiceError{host_error(error)};
        // Installed bundles record their macOS links (junction/hard-link hosts).
        const auto recorded = installed_link(name);
        if (!link && !recorded) return stat(m, s.x[0], s.x[1], false);
        validate(m, s.x[1], 144, true);
        std::size_t length{};
        if (recorded) length = recorded->target.size();
        else {
            const auto target = std::filesystem::read_symlink(name, error);
            if (error) throw ServiceError{host_error(error)};
            length = (target.is_absolute() ? guest_path_string(target) : path_text(target)).size();
        }
        m.fill_bytes(s.x[1], 0, 144);
        m.write8(s.x[1] + 4, 0xff); m.write8(s.x[1] + 5, 0xa1);
        m.write8(s.x[1] + 6, 1);
        m.write64(s.x[1] + 96, length);
        m.write32(s.x[1], details.device); m.write64(s.x[1] + 8, details.inode);
        for (std::size_t index = 0; index < details.times.size(); ++index) {
            m.write64(s.x[1] + 32 + index * 16, details.times[index][0]);
            m.write64(s.x[1] + 40 + index * 16, details.times[index][1]);
        }
        m.write64(s.x[1] + 104, (details.allocated + 511) / 512); m.write32(s.x[1] + 112, 4096);
        m.write32(s.x[1] + 116, details.darwin_flags());
        return std::uint64_t{0};
    });
    install("_ftruncate", [this](auto& s, auto&) {
        if (s.x[1] > INT64_MAX) throw ServiceError{einval};
        const auto record = file(static_cast<int>(s.x[0]));
        if (record->directory) throw ServiceError{eisdir};
        if (record->socket || record->queue) throw ServiceError{einval};
        if (!record->writable) throw ServiceError{ebadf};
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        // The end of file moves without touching the file position. Growing
        // works while sections view the file; shrinking a mapped file may be
        // refused by the host (Darwin allows it).
        if (const auto resized = host::files::set_size(record->native, s.x[1]); !resized) {
            if (resized.error() == host::Error::busy) {
                notice("ftruncate cannot shrink a file that is mapped with MAP_SHARED (EBUSY)");
                throw ServiceError{16};
            }
            throw ServiceError{file_failure(resized.error())};
        }
        return std::uint64_t{0};
    });
    // int shm_open(const char* name, int oflag, ... /* mode_t mode */): a host
    // file in the root's shm namespace (shm_directory), close-on-exec.
    install("_shm_open", [this](auto& s, auto& m) {
        constexpr std::uint64_t o_rdwr = 2, o_creat = 0x200, o_trunc = 0x400, o_excl = 0x800, o_cloexec = 0x1000000,
            o_nonblock = 4;
        const auto flags = s.x[1];
        if ((flags & ~(3 | o_creat | o_trunc | o_excl | o_cloexec | o_nonblock)) || (flags & 3) == 1 || (flags & 3) == 3 ||
            ((flags & o_trunc) && (flags & 3) != o_rdwr)) throw ServiceError{einval};
        const auto name = shm_path(m, s.x[0]);
        const auto mode = (flags & o_creat) ? m.read64(s.sp) & 0777 : 0;
        return static_cast<std::uint64_t>(open_path(name, (flags & (3 | o_creat | o_trunc | o_excl)) | o_cloexec, mode));
    });
    install("_shm_unlink", [this](auto& s, auto& m) {
        std::error_code error;
        if (!std::filesystem::remove(shm_path(m, s.x[0]), error)) throw ServiceError{error ? host_error(error) : enoent};
        return std::uint64_t{0};
    });
    // int msync(void* address, size_t length, int flags): shared file views
    // start writing their dirty pages back to the file (MS_SYNC and MS_ASYNC
    // alike: other processes see the pages at once anyway); private copies
    // have nothing to write back.
    install("_msync", [this](auto& s, auto& m) {
        constexpr std::uint64_t ms_async = 1, ms_invalidate = 2, ms_sync = 0x10;
        const auto flags = s.x[2];
        if ((flags & ~(ms_async | ms_invalidate | ms_sync)) || ((flags & ms_async) && (flags & ms_sync)) ||
            s.x[0] % darwin_arm64_page_size) throw ServiceError{einval};
        if (!s.x[1]) return std::uint64_t{0};
        {
            std::lock_guard lock(mutex);
            auto found = mappings.upper_bound(s.x[0]);
            if (found != mappings.begin()) {
                --found;
                const auto& mapping = found->second;
                const auto into = s.x[0] - found->first;
                if (into < mapping.size) {
                    if (s.x[1] > mapping.size - into) throw ServiceError{enomem};
                    if (mapping.section) {
                        // Keep the address bound to the same view until the
                        // flush and dirty-range accounting are both complete.
                        if (into < mapping.view && flags != ms_invalidate) {
                            const auto flush = std::min(page_round(s.x[1]), mapping.view - into);
                            const auto flushed = host::sections::flush(s.x[0], static_cast<std::size_t>(flush));
                            if (!flushed) throw ServiceError{file_failure(flushed.error())};
                            sync_mapping_times(mapping, into, flush);
                        }
                        return std::uint64_t{0};
                    }
                }
            }
        }
        try { static_cast<void>(m.read8(s.x[0])); static_cast<void>(m.read8(s.x[0] + s.x[1] - 1)); }
        catch (...) { throw ServiceError{enomem}; }
        return std::uint64_t{0};
    });
    install("_truncate", [this](auto& s, auto& m) {
        if (s.x[1] > INT64_MAX) throw ServiceError{einval};
        std::error_code error; std::filesystem::resize_file(filesystem_path(m, s.x[0]), s.x[1], error);
        if (error) throw ServiceError{host_error(error)};
        return std::uint64_t{0};
    });
    install("_remove", [this](auto& s, auto& m) {
        const auto target = filesystem_path(m, s.x[0]);
        libsystem::require_mutable_entry(target, true);
        std::error_code error;
        if (!std::filesystem::remove(target, error)) throw ServiceError{error ? host_error(error) : enoent};
        invalidate_case_cache(target.parent_path());
        notify_vnode_path(target, 0x1);
        return std::uint64_t{0};
    });
    install("_link", [this](auto& s, auto& m) {
        const auto target = filesystem_path(m, s.x[1]);
        libsystem::require_mutable_entry(target);
        std::error_code error;
        std::filesystem::create_hard_link(filesystem_path(m, s.x[0]), target, error);
        if (error) throw ServiceError{host_error(error)};
        invalidate_case_cache(target.parent_path());
        return std::uint64_t{0};
    });
    const auto make_link = [this](const std::string& target, const std::filesystem::path& link) {
        if (target.empty()) throw ServiceError{enoent};
        libsystem::require_mutable_entry(link);
        auto value = std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(target.data()), target.size()));
        if (value.has_root_directory() || value.has_root_name()) value = translate_path(target);
        if (is_random_device(value) || virtual_system_node(value)) throw ServiceError{enosys};
        if (libsystem::symlink_record(link)) throw ServiceError{eexist};
        std::error_code error;
#ifdef _WIN32
        // Windows encodes the target type in the reparse point. A file
        // symlink can expose the right text to readlink yet fail directory
        // opens. Probe relative to the link, keeping its original target.
        const auto destination = value.is_absolute() ? value : link.parent_path() / value;
        if (std::filesystem::is_directory(destination, error))
            std::filesystem::create_directory_symlink(value, link, error);
        else
#endif
            std::filesystem::create_symlink(value, link, error);
        if (!error) { invalidate_case_cache(link.parent_path()); return std::uint64_t{0}; }
        { std::error_code existing; if (std::filesystem::exists(std::filesystem::symlink_status(link, existing))) throw ServiceError{eexist}; }
        // Without host symlink privilege a link inside the Alchemy root is a
        // recorded run-time link (junction / hard link; see alchemy_root.hpp).
        // Links those cannot represent (a dangling target, a link or target
        // outside the root) are symlink records (symlink_records.hpp).
        const auto record = [&] {
            { std::error_code parent; if (!std::filesystem::is_directory(link.parent_path(), parent)) throw ServiceError{enoent}; }
            if (!libsystem::add_symlink_record(link, target)) throw ServiceError{eexist};
            invalidate_case_cache(link.parent_path());
            return std::uint64_t{0};
        };
        if (!configured_alchemy_root()) return record();
        auto relative = target;
        if (target.front() == '/') {
            const auto host_target = translate_path(target);
            relative = path_text(host_target.lexically_relative(link.parent_path()));
            if (relative.empty()) return record();
        }
        try { create_runtime_link(link, relative); }
        catch (const std::system_error& failure) {
            const auto code = failure.code().category() == std::generic_category() ? failure.code().value() : -1;
            if (code == ENOENT || code == EXDEV || code == EINVAL) return record();
            if (code >= 0) throw ServiceError{host_error(code)};
            throw ServiceError{host_error(failure.code())};
        }
        invalidate_case_cache(link.parent_path());
        return std::uint64_t{0};
    };
    install("_symlink", [this, make_link](auto& s, auto& m) {
        return make_link(text(m, s.x[0]), filesystem_path(m, s.x[1]));
    });
    install("_symlinkat", [this, make_link](auto& s, auto& m) {
        return make_link(text(m, s.x[0]), filesystem_path_at(m, s.x[1], s.x[2]));
    });
    const auto read_link = [](auto& m, const std::filesystem::path& name, std::uint64_t buffer, std::uint64_t size) {
        if (!size || is_random_device(name) || virtual_system_node(name)) throw ServiceError{einval};
        std::string value;
        if (const auto record = libsystem::symlink_record(name)) value = *record;
        else if (const auto recorded = installed_link(name)) value = recorded->target;
        else {
            std::error_code error; const auto target = std::filesystem::read_symlink(name, error);
            if (error) throw ServiceError{host_error(error)};
            value = target.is_absolute() ? guest_path_string(target) : path_text(target);
        }
        const auto count = static_cast<std::size_t>(std::min<std::uint64_t>(value.size(), size));
        validate(m, buffer, count, true);
        m.write_bytes(buffer, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), count));
        return static_cast<std::uint64_t>(count);
    };
    install("_readlink", [this, read_link](auto& s, auto& m) {
        return read_link(m, path(m, s.x[0]), s.x[1], s.x[2]);
    });
    install("_readlinkat", [this, read_link](auto& s, auto& m) {
        return read_link(m, path_at(m, s.x[0], s.x[1]), s.x[2], s.x[3]);
    });
    const auto resolve_components = [this](std::string pending, int fd, bool directory) {
        constexpr std::uint32_t eloop = 62, enametoolong = 63;
        constexpr auto path_limit = darwin_path_max;
        if (pending.empty()) throw ServiceError{enoent};
#ifdef _WIN32
        if (pending.size() >= 3 && pending[1] == ':' && (pending[2] == '/' || pending[2] == '\\'))
            pending = guest_path_string(utf8_path(pending));
        else if (directory && utf8_path(pending).has_root_name()) throw ServiceError{einval};
#endif
        // Guest '/' and '/Volumes' straddle multiple mounts. Resolve each
        // component in guest space, including links followed by '..', before
        // asking the host to canonicalize the resulting name.
        const auto virtual_root = [](const std::string& path) {
            return path == "/" || (path == "/Volumes" && !guest_root_mapping().host_generic.empty()) ||
                system_directory(path) != SystemDirectory::none;
        };
        std::string value;
        if (pending.front() == '/') value = "/";
        else if (fd == -2) value = guest_path_string(translate_path("."));
        else {
            std::filesystem::path base;
            bool guest_root;
            {
                const auto record = file(fd);
                std::lock_guard lock(record->mutex);
                if (record->closed) throw ServiceError{ebadf};
                if (!record->directory) throw ServiceError{enotdir};
                base = record->path;
                guest_root = record->guest_root;
            }
            if (const auto guest = virtual_directory(base, guest_root)) value = *guest;
            else value = guest_path_string(installed_real_path(base));
        }
        if (value.size() > 1 && value.back() == '/') value.pop_back();
        bool virtual_executable = false;
        unsigned links = 0;
        for (std::size_t next = 0; next < pending.size();) {
            const auto begin = pending.find_first_not_of('/', next);
            if (begin == std::string::npos) break;
            const auto slash = pending.find('/', begin);
            const auto part = pending.substr(begin, slash - begin);
            const bool more = slash != std::string::npos;
            next = more ? slash + 1 : pending.size();
            if (part == ".") continue;
            if (part == "..") {
                if (!virtual_root(value)) {
                    std::error_code error;
                    if (!std::filesystem::is_directory(translate_path(value), error))
                        throw ServiceError{error ? host_error(error) : enotdir};
                }
                value.resize(std::max<std::size_t>(1, value.rfind('/')));
                continue;
            }
#ifdef _WIN32
            // Win32 strips trailing dots and spaces and interprets a backslash
            // as a separator. Neither may silently name a different guest file.
            if (part.back() == '.' || part.back() == ' ' || part.find('\\') != std::string::npos)
                throw ServiceError{enoent};
#endif
            auto candidate = (value == "/" ? "/" : value + "/") + part;
            // Only realpath needs the whole absolute result in a PATH_MAX
            // buffer. An *at lookup can start from an already deep directory.
            if (!directory && candidate.size() >= path_limit) throw ServiceError{enametoolong};
            if (candidate == libsystem::system_version_path) {
                if (more || directory) throw ServiceError{enotdir};
                return candidate;
            }
            if (!virtual_root(candidate)) {
                const auto host = translate_path(candidate);
                if (device_node(host)) {
                    if (more) throw ServiceError{enotdir};
                } else {
                    auto link = libsystem::symlink_record(host);
                    if (!link) {
                        if (const auto installed = installed_link(host)) link = installed->target;
                    }
                    if (!link) {
                        std::error_code error;
                        const auto status = std::filesystem::symlink_status(host, error);
                        if (!error && std::filesystem::is_symlink(status)) {
                            const auto target = std::filesystem::read_symlink(host, error);
                            if (error) throw ServiceError{host_error(error)};
                            link = target.is_absolute() ? guest_path_string(target) : path_text(target);
                        } else if (status.type() == std::filesystem::file_type::not_found &&
                                   (candidate.starts_with("/bin/") || candidate.starts_with("/usr/") || candidate.starts_with("/opt/")) &&
                                   is_virtual_program(candidate)) {
                            // stat and access also expose the guest tools that
                            // exec resolves without a corresponding host file.
                            if (more || directory) throw ServiceError{enotdir};
                            virtual_executable = true;
                        } else if (more && std::filesystem::exists(status) && !std::filesystem::is_directory(status)) {
                            throw ServiceError{enotdir};
                        }
                    }
                    if (link) {
                        if (++links > 32) throw ServiceError{eloop};
                        if (link->empty()) throw ServiceError{enoent};
                        if (link->front() == '/') value = "/";
                        // A target ending in '/' already supplies the separator
                        // before the remaining components. Counting it twice
                        // can spuriously reject a path exactly at the limit.
                        pending.replace(0, more && link->back() == '/' ? slash + 1 : slash, *link);
                        if (pending.size() >= path_limit) throw ServiceError{enametoolong};
                        next = 0;
                        continue;
                    }
                }
            }
            value = std::move(candidate);
        }
        if (directory) return value;
        if (!virtual_executable && !virtual_root(value)) {
            const auto host = translate_path(value);
            if (!device_node(host)) {
                std::error_code error;
                const auto canonical = std::filesystem::canonical(host, error);
                if (error) throw ServiceError{host_error(error)};
                value = guest_path_string(resolve_installed_links(canonical));
                if (value.size() > 1 && value.back() == '/') value.pop_back();
            }
        }
        if (value.size() >= path_limit) throw ServiceError{enametoolong};
        return value;
    };
    install("_realpath", [this, resolve_components](auto& s, auto& m) {
        if (!s.x[0]) throw ServiceError{einval};
        const auto value = resolve_components(bounded_path(m, s.x[0]), -2, false);
        const auto address = s.x[1] ? s.x[1] : allocate(value.size() + 1);
        put_text(m, address, value);
        return address;
    }, 0);
    for (bool at : {false, true}) install(at ? "_dirstatat_np" : "_dirstat_np", [this, at, resolve_components](auto& s, auto& m) {
        const auto arg = at ? 1U : 0U;
        // Alchemy has no filesystem-maintained APFS counters. FAST_ONLY
        // forbids the walk even if the caller also asks for FORCE_FALLBACK.
        if (s.x[arg + 1] & 1) throw ServiceError{45}; // ENOTSUP
        // Follow links in the starting path, including any before "..".
        // Links discovered inside the tree count as entries and are not followed.
        const auto name = resolve_components(bounded_path(m, s.x[arg]), at ? static_cast<int>(s.x[0]) : -2, true);
        auto directory = translate_path(name);
        if (system_directory_at(directory) == SystemDirectory::none) directory = installed_real_path(directory);
        const auto output = s.x[arg + 2], size = std::min<std::uint64_t>(s.x[arg + 3], 16);
        validate(m, output, size, true);
        const auto result = directory_statistics(directory, name == "/");
        // The caller supplies its structure size for versioned prefix copies.
        if (size) m.write_bytes(output, std::span(reinterpret_cast<const std::uint8_t*>(result.data()), static_cast<std::size_t>(size)));
        return std::uint64_t{0};
    });
    // chflags follows a final symbolic link, lchflags does not.
    for (const auto& [chflags_name, follow] : std::array<std::pair<const char*, bool>, 2>{{{"_chflags", true}, {"_lchflags", false}}})
        install(chflags_name, [this, follow = follow](auto& s, auto& m) {
            const auto name = filesystem_path(m, s.x[0]);
            change_attributes(name, std::nullopt, static_cast<std::uint32_t>(s.x[1]), follow);
            return std::uint64_t{0};
        });
    for (bool flags : {false, true}) install(flags ? "_fchflags" : "_fchmod", [this, flags](auto& s, auto&) {
        const auto record = file(static_cast<int>(s.x[0]));
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (record->random_device) throw ServiceError{eperm};
        if (record->socket || record->queue || record->pipe || record->path.empty()) throw ServiceError{45};
        refuse_read_only(record->path);
        record->verify_directory();
        const auto value = static_cast<std::uint32_t>(s.x[1]);
        if (flags) change_attributes(record->path, std::nullopt, value, true, record->native);
        else change_attributes(record->path, value, std::nullopt, true, record->native);
        return std::uint64_t{0};
    });
    install("_fchmodat", [this](auto& s, auto& m) {
        if (s.x[3]) throw ServiceError{einval};
        const auto name = filesystem_path_at(m, s.x[0], s.x[1]);
        change_attributes(name, static_cast<std::uint32_t>(s.x[2]), std::nullopt);
        return std::uint64_t{0};
    });
    install("_statvfs", [this](auto& s, auto& m) {
        const auto name = path(m, s.x[0]);
        if (is_random_device(name) || virtual_system_node(name)) throw ServiceError{enosys};
        std::error_code error; const auto information = std::filesystem::space(name, error);
        if (error) throw ServiceError{host_error(error)};
        // Darwin arm64 struct statvfs (<sys/statvfs.h>, 64 bytes): unsigned long
        // f_bsize, f_frsize; fsblkcnt_t (uint32) f_blocks, f_bfree, f_bavail;
        // fsfilcnt_t (uint32) f_files, f_ffree, f_favail; unsigned long f_fsid,
        // f_flag, f_namemax. Block counts are in f_frsize units; a volume too
        // large for 32-bit counts reports a larger f_frsize so sizes stay exact.
        constexpr std::uint64_t statvfs_size = 64;
        validate(m, s.x[1], statvfs_size, true);
        m.fill_bytes(s.x[1], 0, statvfs_size);
        std::uint64_t fragment = 4096;
        while (information.capacity / fragment > UINT32_MAX) fragment *= 2;
        m.write64(s.x[1], 4096); m.write64(s.x[1] + 8, fragment);
        m.write32(s.x[1] + 16, static_cast<std::uint32_t>(information.capacity / fragment));
        m.write32(s.x[1] + 20, static_cast<std::uint32_t>(information.free / fragment));
        m.write32(s.x[1] + 24, static_cast<std::uint32_t>(information.available / fragment));
        for (const std::uint64_t offset : {28, 32, 36}) m.write32(s.x[1] + offset, UINT32_MAX);   // no inode limit
        m.write64(s.x[1] + 56, 255);   // f_namemax
        return std::uint64_t{0};
    });
    install("_copyfile_state_alloc", [this](auto&, auto&) { const auto address = context.allocate_guest(8); std::lock_guard lock(mutex); copy_states.emplace(address, CopyState{}); return address; }, 0);
    install("_copyfile_state_free", [this](auto& s, auto&) {
        if (!s.x[0]) return std::uint64_t{0};
        CopyState state;
        { std::lock_guard lock(mutex); const auto found = copy_states.find(s.x[0]); if (found == copy_states.end()) throw ServiceError{einval}; state = found->second; copy_states.erase(found); }
        for (const auto name : {state.source_name, state.destination_name}) if (name) context.release_guest(name);
        context.release_guest(s.x[0]);
        return std::uint64_t{0};
    });
    // copyfile_state_get/_set(state, flag, value): COPYFILE_STATE_SRC_FD 1, SRC_FILENAME 2, DST_FD 3,
    // DST_FILENAME 4, QUARANTINE 5, STATUS_CB 6, STATUS_CTX 7, COPIED 8, XATTRNAME 9, WAS_CLONED 10.
    // Descriptors are passed by address, the other values directly; get writes through `value`.
    // Alchemy copies with the host's copy calls, so no status callback is called and nothing is cloned.
    install("_copyfile_state_get", [this](auto& s, auto& m) {
        const auto out = s.x[2];
        if (!out) throw ServiceError{einval};
        std::lock_guard lock(mutex);
        const auto found = copy_states.find(s.x[0]);
        if (found == copy_states.end()) throw ServiceError{einval};
        const auto& state = found->second;
        switch (static_cast<std::uint32_t>(s.x[1])) {
        case 1: validate(m, out, 4, true); m.write32(out, static_cast<std::uint32_t>(state.source_fd)); break;
        case 3: validate(m, out, 4, true); m.write32(out, static_cast<std::uint32_t>(state.destination_fd)); break;
        case 2: validate(m, out, 8, true); m.write64(out, state.source_name); break;
        case 4: validate(m, out, 8, true); m.write64(out, state.destination_name); break;
        case 5: validate(m, out, 8, true); m.write64(out, state.quarantine); break;
        case 6: validate(m, out, 8, true); m.write64(out, state.status_callback); break;
        case 7: validate(m, out, 8, true); m.write64(out, state.status_context); break;
        case 8: validate(m, out, 8, true); m.write64(out, static_cast<std::uint64_t>(state.copied)); break;
        case 9: validate(m, out, 8, true); m.write64(out, 0); break;   // no extended attribute is being copied
        case 10: validate(m, out, 1, true); m.write8(out, state.cloned ? 1 : 0); break;
        default: throw ServiceError{einval};
        }
        return std::uint64_t{0};
    });
    install("_copyfile_state_set", [this](auto& s, auto& m) {
        const auto flag = static_cast<std::uint32_t>(s.x[1]);
        const std::uint64_t value = s.x[2];
        std::string name;
        if (flag == 2 || flag == 4) name = text(m, value);
        std::int32_t descriptor = -1;
        if (flag == 1 || flag == 3) { validate(m, value, 4, false); descriptor = static_cast<std::int32_t>(m.read32(value)); }
        std::lock_guard lock(mutex);
        const auto found = copy_states.find(s.x[0]);
        if (found == copy_states.end()) throw ServiceError{einval};
        auto& state = found->second;
        const auto keep = [&](std::uint64_t& slot) {
            const auto address = context.allocate_guest(name.size() + 1);
            put_text(m, address, name);
            if (slot) context.release_guest(slot);
            slot = address;
        };
        switch (flag) {
        case 1: state.source_fd = descriptor; break;
        case 3: state.destination_fd = descriptor; break;
        case 2: keep(state.source_name); break;
        case 4: keep(state.destination_name); break;
        case 5: state.quarantine = value; break;
        case 6: state.status_callback = value; break;
        case 7: state.status_context = value; break;
        default: throw ServiceError{einval};
        }
        return std::uint64_t{0};
    });
    const auto copy_file_data = [this](auto& s, auto& m) {
        static_cast<void>(seek(static_cast<int>(s.x[0]), 0, 0)); static_cast<void>(seek(static_cast<int>(s.x[1]), 0, 0));
        const auto buffer = context.allocate_guest(65536);
        try {
            for (;;) {
                const auto count = read(m, static_cast<int>(s.x[0]), buffer, 65536);
                if (!count) break;
                std::uint64_t written = 0;
                while (written < count) { const auto done = write(m, static_cast<int>(s.x[1]), buffer + written, count - written); if (!done) throw ServiceError{eio}; written += done; }
            }
            const auto length = seek(static_cast<int>(s.x[1]), 0, 1);
            if (s.x[2]) { std::lock_guard lock(mutex); if (const auto found = copy_states.find(s.x[2]); found != copy_states.end()) found->second.copied = static_cast<std::int64_t>(length); }
            const auto record = file(static_cast<int>(s.x[1]));
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (const auto resized = host::files::set_size(record->native, length); !resized) {
                // As ftruncate: the host may refuse to shrink a mapped file (EBUSY).
                if (resized.error() == host::Error::busy) {
                    notice("fcopyfile cannot shrink a destination that is mapped with MAP_SHARED (EBUSY)");
                    throw ServiceError{16};
                }
                throw ServiceError{crt_failure(resized.error())};
            }
            context.release_guest(buffer);
        } catch (...) { context.release_guest(buffer); throw; }
    };
    install("_fcopyfile", [this, copy_file_data](auto& s, auto& m) {
        constexpr unsigned acl = 1, stat = 2, xattr = 4, data = 8;
        const auto flags = static_cast<unsigned>(s.x[3]);
        if (!flags || (flags & ~(acl | stat | xattr | data)) || s.x[0] == s.x[1]) throw ServiceError{einval};
        const auto source = file(static_cast<int>(s.x[0])), target = file(static_cast<int>(s.x[1]));
        if (s.x[2]) {
            std::lock_guard lock(mutex);
            const auto found = copy_states.find(s.x[2]);
            if (found == copy_states.end()) throw ServiceError{einval};
            found->second.source_fd = static_cast<std::int32_t>(s.x[0]); found->second.destination_fd = static_cast<std::int32_t>(s.x[1]);
            found->second.copied = 0; found->second.cloned = false;
        }
        const auto describe = [](const auto& record) {
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (!record->native || record->pipe || record->socket || record->queue) throw ServiceError{einval};
            const auto info = host::files::metadata(record->native);
            if (!info) throw ServiceError{file_failure(info.error())};
            return *info;
        };
        const auto before = describe(source), destination = describe(target);
        if (before.device == destination.device && before.inode == destination.inode) throw ServiceError{einval};
        if ((flags & data) && (before.directory || destination.directory)) throw ServiceError{eisdir};
        if ((flags & (stat | xattr)) && destination.recorded.immutable_directory) throw ServiceError{eperm};
        if ((flags & stat) && before.recorded.immutable_directory && !destination.directory) throw ServiceError{45};
        if (flags & data) copy_file_data(s, m);
        // The guest ACL provider exposes no extended ACLs. The STAT and
        // XATTR host operations use paths, so never follow a stale fd name
        // to an unrelated replacement file.
        if (!(flags & (stat | xattr))) return std::uint64_t{0};
        const auto checked_path = [](const auto& record, const auto& expected) {
            const auto name = path_text(record->path);
            const auto current = host::files::metadata(name);
            if (!current) throw ServiceError{file_failure(current.error())};
            if (current->device != expected.device || current->inode != expected.inode) throw ServiceError{enoent};
            return name;
        };
        refuse_read_only(target->path);
        const auto to = checked_path(target, destination);
        const auto require_success = [](const host::Status& result) {
            if (!result) throw ServiceError{file_failure(result.error())};
        };
        if (flags & xattr) {
            const auto from = checked_path(source, before);
            const auto names = host::files::list_attributes(from);
            if (!names) throw ServiceError{file_failure(names.error())};
            for (const auto& name : *names) {
                const auto bytes = host::files::get_attribute(from, name);
                if (!bytes) throw ServiceError{file_failure(bytes.error())};
                require_success(host::files::set_attribute(to, name, *bytes));
            }
        }
        // Copy timestamps last, after writes to the data and attribute streams.
        if (flags & stat) {
            if (before.recorded != destination.recorded) require_success(host::files::set_recorded_attributes(to, before.recorded));
            if (before.hidden != destination.hidden) require_success(host::files::set_hidden(to, before.hidden));
            if (before.created_ns) require_success(host::files::set_creation_time(to, before.created_ns));
            require_success(host::files::set_times(to, before.accessed_ns, before.modified_ns));
            if (before.read_only != destination.read_only) require_success(host::files::set_read_only(to, before.read_only));
        }
        return std::uint64_t{0};
    });
    for (const auto& [alias, original] : std::array<std::pair<const char*, const char*>, 3>{{{"_fseeko", "_fseek"}, {"_ftello", "_ftell"}, {"_lstat$INODE64", "_lstat"}}})
        context.install_export(std::string(system_library), alias, *context.resolve(system_library, original));
    const auto set_buffer = [this](auto& m, std::uint64_t address, std::uint64_t data, std::uint32_t mode, std::uint64_t size) {
        if (mode > 2 || (mode != 2 && size > INT32_MAX)) throw ServiceError{einval};
        libc_hooks.file(address);
        libc_hooks.notify(LibcHooks::write, data, size);
        const auto value = stream(address);
        std::lock_guard stream_lock(*value.lock);
        flush_output(m, value);
        configure_stream_buffer(m, value, data, static_cast<std::uint8_t>(mode), static_cast<std::uint32_t>(size));
        std::lock_guard lock(mutex);
        auto& current = streams.at(address);
        current.pushed = -1;
        current.pending_bytes = 0;
        current.eof = false;
        m.write8(address + 16, static_cast<std::uint8_t>(m.read8(address + 16) & ~0x20U));
        m.write32(address + 8, 0);
        return std::uint64_t{0};
    };
    install("_setvbuf", [set_buffer](auto& s, auto& m) {
        return set_buffer(m, s.x[0], s.x[1], static_cast<std::uint32_t>(s.x[2]), s.x[3]);
    });
    install("_setbuf", [set_buffer](auto& s, auto& m) { return set_buffer(m, s.x[0], s.x[1], s.x[1] ? 0U : 2U, 1024); });
    install("_setbuffer", [set_buffer](auto& s, auto& m) { return set_buffer(m, s.x[0], s.x[1], s.x[1] ? 0U : 2U, s.x[2]); });
    install("_setlinebuf", [set_buffer](auto& s, auto& m) { return set_buffer(m, s.x[0], 0, 1, 0); });
    install("_fpurge", [this](auto& s, auto& m) {
        const auto value = stream(s.x[0]);
        std::lock_guard stream_lock(*value.lock);
        value.buffer->used = 0;
        publish_buffer(m, value);
        m.write32(s.x[0] + 8, 0);
        std::lock_guard lock(mutex);
        auto& current = streams.at(s.x[0]);
        current.pushed = -1;
        current.pending_bytes = 0;
        return std::uint64_t{0};
    });
    // isatty: fs/terminal.cpp (is_terminal).
    install("_isatty", [this](auto& s, auto&) {
        if (s.x[0] > INT32_MAX) throw ServiceError{ebadf};
        if (!is_terminal(static_cast<int>(s.x[0]))) throw ServiceError{25};
        return std::uint64_t{1};
    }, 0);
    install("_ungetc", [this](auto& s, auto& m) {
        const auto record = stream(s.x[1], -1); std::lock_guard stream_lock(*record.lock);
        if (record.orientation > 0) return UINT64_MAX;
        if (static_cast<std::uint32_t>(s.x[0]) == UINT32_MAX || !(m.read8(s.x[1] + 16) & 0x14U)) return UINT64_MAX;
        flush_output(m, record);
        std::lock_guard lock(mutex); auto& current = streams.at(s.x[1]);
        if (current.pushed != -1) return UINT64_MAX;
        current.pushed = static_cast<int>(s.x[0] & 255); current.eof = false;
        m.write8(s.x[1] + 16, static_cast<std::uint8_t>(m.read8(s.x[1] + 16) & ~0x20U));
        return s.x[0] & 255;
    });
    install("_flockfile", [this](auto& s, auto&) { stream(s.x[0]).lock->lock(); return std::uint64_t{0}; });
    install("_funlockfile", [this](auto& s, auto&) { stream(s.x[0]).lock->unlock(); return std::uint64_t{0}; });
    install("_ftrylockfile", [this](auto& s, auto&) { return stream(s.x[0]).lock->try_lock() ? std::uint64_t{0} : std::uint64_t{1}; });
    const auto encoding_error = [this](auto& m, const Stream& record, std::uint32_t error = 92) {
        stream_error(m, record);
        throw ServiceError{error}; // EILSEQ unless an incomplete conversion requires EINVAL
    };
    const auto write_wide = [this, encoding_error](auto& m, std::uint64_t file, std::u32string_view value) {
        const auto record = stream(file, 1);
        std::lock_guard stream_lock(*record.lock);
        if (stream(file).pending_bytes) encoding_error(m, record, einval);
        std::string bytes;
        bytes.reserve(value.size());
        std::array<std::uint8_t, 4> encoded{};
        for (const auto c : value) {
            const auto length = DarwinLocaleServices::encode_bytes(record.encoding, c, encoded);
            if (!length) encoding_error(m, record);
            bytes.append(reinterpret_cast<const char*>(encoded.data()), length);
        }
        static_cast<void>(output_stream(m, file, bytes, 1));
    };
    const auto put_wide = [write_wide](auto& m, std::uint64_t file, std::uint32_t scalar) {
        const auto c = static_cast<char32_t>(scalar);
        write_wide(m, file, {&c, 1});
        return scalar;
    };
    install("_fputwc", [put_wide](auto& s, auto& m) {
        return put_wide(m, s.x[1], static_cast<std::uint32_t>(s.x[0]));
    }, UINT32_MAX);
    const auto get_wide = [this, encoding_error](auto& m, std::uint64_t file) -> std::uint32_t {
        const auto record = stream(file, 1);
        std::lock_guard stream_lock(*record.lock);
        std::uint32_t prefix{};
        {
            std::lock_guard lock(mutex);
            auto& current = streams.at(file);
            if (current.pushed != -1) {
                const auto c = current.pushed;
                current.pushed = -1;
                return static_cast<std::uint32_t>(c);
            }
            prefix = current.pending_bytes;
        }
        // Use the FILE's one-byte buffer. Keep the stream lock across all
        // continuation reads. A nonblocking pipe can deliver a valid prefix
        // and then EAGAIN. Keep that prefix on this FILE for the next call.
        const auto byte = file + 119;
        const auto saved = prefix;
        const auto remember = [&](std::uint32_t pending) {
            if (saved == pending) return;
            std::lock_guard lock(mutex);
            streams.at(file).pending_bytes = pending;
        };
        for (;;) {
            std::uint64_t got;
            try { got = read_stream(m, file, byte, 1); }
            catch (const ServiceError&) { remember(prefix); throw; }
            if (!got) {
                if (prefix) {
                    remember(prefix);
                    encoding_error(m, record);
                }
                return UINT32_MAX;
            }
            prefix = (prefix << 8) | m.read8(byte);
            const auto c = DarwinLocaleServices::decode_bytes(record.encoding, prefix);
            if (c == DarwinLocaleServices::incomplete) continue;
            remember(0);
            if (c == DarwinLocaleServices::invalid) encoding_error(m, record);
            return c;
        }
    };
    install("_getwc", [get_wide](auto& s, auto& m) { return get_wide(m, s.x[0]); }, UINT32_MAX);
    install("_ungetwc", [this, encoding_error](auto& s, auto& m) -> std::uint64_t {
        const auto c = static_cast<std::uint32_t>(s.x[0]);
        if (c == UINT32_MAX) return UINT32_MAX;
        const auto record = stream(s.x[1], 1);
        std::lock_guard stream_lock(*record.lock);
        if (!(m.read8(s.x[1] + 16) & 0x14U)) return UINT32_MAX;
        if (stream(s.x[1]).pending_bytes) encoding_error(m, record, einval);
        std::array<std::uint8_t, 4> bytes{};
        if (!DarwinLocaleServices::encode_bytes(record.encoding, c, bytes)) encoding_error(m, record);
        flush_output(m, record);
        std::lock_guard lock(mutex);
        auto& current = streams.at(s.x[1]);
        if (current.pushed != -1) return UINT32_MAX;
        current.pushed = static_cast<int>(c);
        current.eof = false;
        m.write8(s.x[1] + 16, static_cast<std::uint8_t>(m.read8(s.x[1] + 16) & ~0x20U));
        return c;
    }, UINT32_MAX);
    context.install_export(std::string(system_library), "_fgetwc", *context.resolve(system_library, "_getwc"));
    context.install_export(std::string(system_library), "_putwc", *context.resolve(system_library, "_fputwc"));
    install("_putwchar", [this, put_wide](auto& s, auto& m) {
        return put_wide(m, standard_streams[1], static_cast<std::uint32_t>(s.x[0]));
    }, UINT32_MAX);
    install("_getwchar", [this, get_wide](auto&, auto& m) { return get_wide(m, standard_streams[0]); }, UINT32_MAX);
    install("_snprintf_l", [this](auto& s, auto& m) {
        validate_locale(s.x[2]);
        return print_formatted(m, s.fpcr, PrintfTarget::buffer, s.x[0], s.x[3], s.sp, s.x[1]);
    }, UINT32_MAX);
    install("_asprintf_l", [this](auto& s, auto& m) {
        validate_locale(s.x[1]);
        return print_formatted(m, s.fpcr, PrintfTarget::allocated, s.x[0], s.x[2], s.sp);
    }, UINT32_MAX);
    // The *printf_l forms: the C locale is the only one, so they print as their plain forms.
    for (const bool va : {false, true}) {
        install(va ? "_vprintf_l" : "_printf_l", [this, va](auto& s, auto& m) {
            validate_locale(s.x[0]);
            libc_hooks.locale(LibcHooks::read, s.x[0]);
            return print_formatted(m, s.fpcr, PrintfTarget::stream, standard_streams[1], s.x[1], va ? s.x[2] : s.sp);
        }, UINT32_MAX);
        install(va ? "_vfprintf_l" : "_fprintf_l", [this, va](auto& s, auto& m) {
            validate_locale(s.x[1]);
            libc_hooks.file(s.x[0]);
            libc_hooks.locale(LibcHooks::read, s.x[1]);
            return print_formatted(m, s.fpcr, PrintfTarget::stream, s.x[0], s.x[2], va ? s.x[3] : s.sp);
        }, UINT32_MAX);
    }
    for (const auto va : {false, true})
        install(va ? "_vsprintf_l" : "_sprintf_l", [this, va](auto& s, auto& m) {
            validate_locale(s.x[1]);
            return print_formatted(m, s.fpcr, PrintfTarget::buffer, s.x[0], s.x[2], va ? s.x[3] : s.sp);
        }, UINT32_MAX);
    install("_vsnprintf_l", [this](auto& s, auto& m) {
        validate_locale(s.x[2]);
        return print_formatted(m, s.fpcr, PrintfTarget::buffer, s.x[0], s.x[3], s.x[4], s.x[1]);
    }, UINT32_MAX);
    install("_vasprintf_l", [this](auto& s, auto& m) {
        validate_locale(s.x[1]);
        return print_formatted(m, s.fpcr, PrintfTarget::allocated, s.x[0], s.x[2], s.x[3]);
    }, UINT32_MAX);
    // Darwin va_list addresses the same 8-byte slots as the caller's stack.
    for (const bool va : {false, true}) {
        install(va ? "_vsscanf" : "_sscanf", [this, va](auto& s, auto& m) {
            return scan(context, m, s.x[0], s.x[1], va ? s.x[2] : s.sp, &libc_hooks);
        }, UINT32_MAX);
        install(va ? "_vsscanf_l" : "_sscanf_l", [this, va](auto& s, auto& m) {
            validate_locale(s.x[1]);
            return scan(context, m, s.x[0], s.x[2], va ? s.x[3] : s.sp, &libc_hooks, s.x[1]);
        }, UINT32_MAX);
    }
    for (const auto localized : {false, true}) install(localized ? "_strftime_l" : "_strftime", [this, localized](auto& s, auto& m) {
        if (localized) validate_locale(s.x[4]);
        // %z and %Z come from the Darwin tm's tm_gmtoff (+40) and tm_zone (+48), as
        // in wcsftime (misc/support.cpp); the host's zone does not describe a guest tm.
        std::string specification;
        {
            const auto source = text(m, s.x[2]);
            for (std::size_t at = 0; at < source.size(); ++at) {
                if (source[at] != '%' || at + 1 == source.size()) { specification += source[at]; continue; }
                const auto conversion = source[++at];
                if (conversion == 'z') {
                    const auto offset = std::bit_cast<std::int64_t>(m.read64(s.x[3] + 40));
                    if (offset < -86400 || offset > 86400) throw ServiceError{einval};
                    const auto absolute = offset < 0 ? -offset : offset;
                    std::array<char, 16> buffer{};
                    std::snprintf(buffer.data(), buffer.size(), "%c%02lld%02lld", offset < 0 ? '-' : '+',
                        static_cast<long long>(absolute / 3600), static_cast<long long>((absolute / 60) % 60));
                    specification += buffer.data();
                } else if (conversion == 'Z') {
                    if (const auto zone = m.read64(s.x[3] + 48))
                        for (const auto c : text(m, zone)) specification += c == '%' ? std::string("%%") : std::string(1, c);
                } else { specification += '%'; specification += conversion; }
            }
        }
        std::tm value{};
        const auto integer = [&](std::uint64_t at) { return std::bit_cast<std::int32_t>(m.read32(s.x[3] + at)); };
        value.tm_sec = integer(0); value.tm_min = integer(4); value.tm_hour = integer(8);
        value.tm_mday = integer(12); value.tm_mon = integer(16); value.tm_year = integer(20);
        value.tm_wday = integer(24); value.tm_yday = integer(28); value.tm_isdst = integer(32);
        if (value.tm_sec < 0 || value.tm_sec > 60 || value.tm_min < 0 || value.tm_min > 59 ||
            value.tm_hour < 0 || value.tm_hour > 23 || value.tm_mday < 1 || value.tm_mday > 31 ||
            value.tm_mon < 0 || value.tm_mon > 11 || value.tm_wday < 0 || value.tm_wday > 6 ||
            value.tm_yday < 0 || value.tm_yday > 365 || value.tm_year < -1900 || value.tm_year > 8099 ||
            value.tm_isdst < -1 || value.tm_isdst > 1) throw ServiceError{einval};
        const auto count = bounded_size(s.x[1]);
        if (!count) return std::uint64_t{0};
        std::vector<char> buffer(count);
        const auto written = std::strftime(buffer.data(), buffer.size(), specification.c_str(), &value);
        if (written) put_text(m, s.x[0], std::string_view(buffer.data(), written));
        return static_cast<std::uint64_t>(written);
    }, 0);
    for (const bool va : {false, true})
        install(va ? "_vswprintf" : "_swprintf", [this, va](auto& s, auto& m) -> std::uint64_t {
            const auto capacity = s.x[1];
            if (!capacity) return UINT32_MAX;
            const auto value = wide_format_text(m, s.x[2], va ? s.x[3] : s.sp, s.fpcr, locale_services.current_encoding());
            const auto count = std::min<std::uint64_t>(capacity - 1, value.size());
            for (std::size_t at = 0; at < count; ++at) m.write32(add(s.x[0], at * 4), static_cast<std::uint32_t>(value[at]));
            m.write32(add(s.x[0], count * 4), 0);
            return count == value.size() ? count : UINT32_MAX;
        }, UINT32_MAX);
    // Wide-character printf: wide_format_text. swscanf over the narrow
    // implementation: formats and scanned input must be ASCII (C locale), and
    // wide string/character conversions (%ls, %lc, %S, %C, %l[) fail explicitly.
    const auto narrow_wide = [this](auto& m, std::uint64_t address, const char* function) {
        std::string narrow;
        for (std::uint64_t at = 0;; ++at) {
            if (at == string_limit) throw std::runtime_error(std::string("Darwin ") + function + " string exceeds limit");
            const auto value = m.read32(add(address, at * 4));
            if (!value) break;
            if (value > 127) throw std::runtime_error(std::string("Darwin ") + function + " currently requires ASCII text");
            narrow += static_cast<char>(value);
        }
        return narrow;
    };
    const auto check_wide_conversions = [](const std::string& narrow, const char* function) {
        for (std::size_t at = 0; at + 1 < narrow.size(); ++at) {
            if (narrow[at] != '%') continue;
            auto next = at + 1;
            while (next < narrow.size() && std::string_view("0123456789.-+ #*'hjztqL").find(narrow[next]) != std::string_view::npos) ++next;
            if (next < narrow.size() && (narrow[next] == 'S' || narrow[next] == 'C' ||
                (narrow[next] == 'l' && next + 1 < narrow.size() && (narrow[next + 1] == 's' || narrow[next + 1] == 'c' || narrow[next + 1] == '['))))
                throw std::runtime_error(std::string("Darwin ") + function + " wide string arguments are unsupported");
            if (next < narrow.size() && narrow[next] == '%') at = next;
        }
    };
    for (const auto va : {false, true})
        install(va ? "_vswscanf" : "_swscanf", [this, narrow_wide, check_wide_conversions, va](auto& s, auto& m) {
            const auto name = va ? "vswscanf" : "swscanf";
            const auto input = narrow_wide(m, s.x[0], name), specification = narrow_wide(m, s.x[1], name);
            check_wide_conversions(specification, name);
            const auto input_address = context.allocate_guest(input.size() + 1);
            const auto format_address = context.allocate_guest(specification.size() + 1);
            try {
                put_text(m, input_address, input); put_text(m, format_address, specification);
                const auto result = scan(context, m, input_address, format_address, va ? s.x[2] : s.sp);
                context.release_guest(input_address); context.release_guest(format_address);
                return result;
            } catch (...) { context.release_guest(input_address); context.release_guest(format_address); throw; }
        }, UINT32_MAX);
    // fwscanf / vfwscanf / wscanf / vwscanf: vfscanf (misc/native.cpp) with the narrowed format.
    const auto wide_stream_scan = [this, narrow_wide, check_wide_conversions](auto& m, std::uint64_t file, std::uint64_t format_wide,
                                                                               std::uint64_t arguments, const char* name) -> std::uint64_t {
        const auto specification = narrow_wide(m, format_wide, name);
        check_wide_conversions(specification, name);
        const auto scanner = context.resolve(system_library, "_vfscanf");
        if (!scanner) throw std::runtime_error("Darwin wide scanf requires vfscanf");
        const auto format_address = context.allocate_guest(specification.size() + 1);
        try {
            put_text(m, format_address, specification);
            const std::array<std::uint64_t, 3> call_arguments{file, format_address, arguments};
            const auto result = EngineAdapter(context.calling_engine()).call(scanner->address, call_arguments);
            context.release_guest(format_address);
            return result & 0xffffffffULL;
        } catch (...) { context.release_guest(format_address); throw; }
    };
    install("_fwscanf", [wide_stream_scan](auto& s, auto& m) { return wide_stream_scan(m, s.x[0], s.x[1], s.sp, "fwscanf"); }, UINT32_MAX);
    install("_vfwscanf", [wide_stream_scan](auto& s, auto& m) { return wide_stream_scan(m, s.x[0], s.x[1], s.x[2], "vfwscanf"); }, UINT32_MAX);
    install("_wscanf", [this, wide_stream_scan](auto& s, auto& m) { return wide_stream_scan(m, standard_streams[0], s.x[0], s.sp, "wscanf"); }, UINT32_MAX);
    install("_vwscanf", [this, wide_stream_scan](auto& s, auto& m) { return wide_stream_scan(m, standard_streams[0], s.x[0], s.x[1], "vwscanf"); }, UINT32_MAX);
    // The result counts wide characters, independently of the stream encoding.
    const auto wide_print = [this, write_wide](auto& m, std::uint32_t fpcr, std::uint64_t file, std::uint64_t format_wide, std::uint64_t arguments) -> std::uint64_t {
        const auto record = stream(file, 1);
        std::lock_guard stream_lock(*record.lock);
        try {
            const auto value = wide_format_text(m, format_wide, arguments, fpcr, record.encoding);
            write_wide(m, file, value);
            return static_cast<std::uint64_t>(value.size());
        } catch (const ServiceError&) {
            stream_error(m, record);
            throw;
        }
    };
    install("_fwprintf", [wide_print](auto& s, auto& m) { return wide_print(m, s.fpcr, s.x[0], s.x[1], s.sp); }, UINT32_MAX);
    install("_vfwprintf", [wide_print](auto& s, auto& m) { return wide_print(m, s.fpcr, s.x[0], s.x[1], s.x[2]); }, UINT32_MAX);
    install("_wprintf", [this, wide_print](auto& s, auto& m) { return wide_print(m, s.fpcr, standard_streams[1], s.x[0], s.sp); }, UINT32_MAX);
    install("_vwprintf", [this, wide_print](auto& s, auto& m) { return wide_print(m, s.fpcr, standard_streams[1], s.x[0], s.x[1]); }, UINT32_MAX);
    install("_fputws", [this, write_wide](auto& s, auto& m) {
        libc_hooks.notify(LibcHooks::wcstring, s.x[0]);
        libc_hooks.file(s.x[1]);
        std::u32string value;
        for (std::uint64_t at = 0;; ++at) {
            if (at == string_limit) throw ServiceError{einval};
            const auto c = m.read32(add(s.x[0], at * 4));
            if (!c) break;
            value.push_back(static_cast<char32_t>(c));
        }
        write_wide(m, s.x[1], value);
        return std::uint64_t{0};
    }, UINT32_MAX);
    install("_fgetws", [this, get_wide](auto& s, auto& m) {
        const auto count = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[1]));
        if (count <= 0) throw ServiceError{einval};
        const auto record = stream(s.x[2], 1);
        std::lock_guard stream_lock(*record.lock);
        std::uint64_t position = 0;
        while (position + 1 < static_cast<std::uint64_t>(count)) {
            const auto c = get_wide(m, s.x[2]);
            if (c == UINT32_MAX) break;
            m.write32(add(s.x[0], position++ * 4), c);
            if (c == '\n') break;
        }
        if (!position && count != 1) return std::uint64_t{0};
        m.write32(add(s.x[0], position * 4), 0);
        return s.x[0];
    }, 0);
    // fwide(stream, mode): the orientation (negative bytes, positive wide); set once by a nonzero mode.
    install("_fwide", [this](auto& s, auto&) {
        const auto mode = static_cast<std::int32_t>(s.x[1]);
        const auto current = stream(s.x[0], mode < 0 ? -1 : mode > 0 ? 1 : 0);
        return static_cast<std::uint64_t>(static_cast<std::int64_t>(current.orientation)) & 0xffffffffULL;
    });
    // gets(buffer): a line from standard input, without its newline (the caller's buffer has no bound).
    install("_gets", [this](auto& s, auto& m) {
        const auto input = standard_streams[0];
        const auto value = stream(input);
        std::lock_guard stream_lock(*value.lock);
        const auto byte = context.allocate_guest(1);
        std::uint64_t position = 0;
        bool newline = false;
        try {
            while (read_stream(m, input, byte, 1)) {
                const auto c = m.read8(byte);
                if (c == '\n') { newline = true; break; }
                m.write8(add(s.x[0], position++), c);
            }
        } catch (...) { context.release_guest(byte); throw; }
        context.release_guest(byte);
        if (!position && !newline) return std::uint64_t{0};
        m.write8(add(s.x[0], position), 0);
        return s.x[0];
    }, 0);
    // ctermid(buffer): "/dev/tty", the controlling terminal's name (in buffer, or a static one).
    const auto ctermid_buffer = std::make_shared<std::uint64_t>(0);
    install("_ctermid", [this, ctermid_buffer](auto& s, auto& m) {
        auto target = s.x[0];
        if (!target) { std::lock_guard lock(mutex); if (!*ctermid_buffer) *ctermid_buffer = context.allocate_guest(16); target = *ctermid_buffer; }
        put_text(m, target, "/dev/tty");
        return target;
    }, 0);
}

void DarwinServices::Impl::install_python_services() {
    context.install_export(std::string(system_library), "_realpath$DARWIN_EXTSN", *context.resolve(system_library, "_realpath"));
    install("___srget", [this](auto& s, auto& m) {
        const auto temporary = context.allocate_guest(1);
        try { const auto count = read_stream(m, s.x[0], temporary, 1);
            const auto result = count ? static_cast<std::uint64_t>(m.read8(temporary)) : UINT64_MAX;
            m.write32(s.x[0] + 8, 0); context.release_guest(temporary); return result;
        } catch (...) { context.release_guest(temporary); throw; }
    });
    install("___swbuf", [this](auto& s, auto& m) {
        const char byte = static_cast<char>(s.x[0]); static_cast<void>(output_stream(m, s.x[1], std::string_view(&byte, 1)));
        m.write32(s.x[1] + 12, 0); return s.x[0] & 255;
    });
    // fseeko and ftello: aliases of fseek and ftell (install_extra).
    install("_rewind", [this](auto& s, auto& m) {
        const auto value = stream(s.x[0]);
        std::lock_guard stream_lock(*value.lock);
        // Even when seeking fails (for instance on a pipe), rewind clears
        // the stream's error indicator. Keep errno from the failed seek.
        const auto clear = [&] {
            std::lock_guard lock(mutex);
            auto& current = streams.at(s.x[0]);
            current.eof = current.error = false;
            m.write8(s.x[0] + 16, static_cast<std::uint8_t>(m.read8(s.x[0] + 16) & ~0x60U));
        };
        try { static_cast<void>(stream_seek(m, value, 0, 0)); }
        catch (const ServiceError&) { clear(); throw; }
        clear();
        m.write32(s.x[0] + 8, 0);
        return std::uint64_t{0};
    });
    install("_dup", [this](auto& s, auto&) { return static_cast<std::uint64_t>(duplicate(static_cast<int>(s.x[0]), 0)); });
    install("_dup2", [this](auto& s, auto&) { return static_cast<std::uint64_t>(duplicate(static_cast<int>(s.x[0]), 0, static_cast<int>(s.x[1]))); });
    install("_fsync", [this](auto& s, auto&) {
        const auto record = file(static_cast<int>(s.x[0]));
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (record->directory) { sync_directory(record->path); return std::uint64_t{0}; }   // LevelDB's SyncParent
        if (record->standard >= 0 || record->random_device || record->socket || record->queue) throw ServiceError{einval};
        if (!record->native) throw ServiceError{ebadf};
        if (const auto flushed = host::files::flush(record->native); !flushed) throw ServiceError{crt_failure(flushed.error())};
        return std::uint64_t{0};
    });
    install("_fcntl", [this](auto& s, auto& m) {
        const auto descriptor = static_cast<int>(s.x[0]);
        const auto command = static_cast<std::uint32_t>(s.x[1]);
        const auto record = descriptor_file(descriptor);
        if (command == 0 || command == 67)
            return static_cast<std::uint64_t>(duplicate(descriptor, static_cast<std::int32_t>(m.read32(s.sp)), {}, command == 67));
        if (command == 1) return static_cast<std::uint64_t>(descriptor_cloexec(descriptor));
        if (command == 3) { if (!record) return std::uint64_t{descriptor == 0 ? 0ULL : 1ULL}; std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf}; if (record->socket) return static_cast<std::uint64_t>(record->socket_flags());
            if (record->pipe || record->random_device) return record->open_flags() & std::uint64_t{7};
            // As xnu's F_GETFL: the access mode and the status flags (O_NONBLOCK, O_APPEND, O_ASYNC,
            // O_FSYNC, O_DSYNC), never the open-time flags (O_CREAT, O_EXCL, O_TRUNC, O_CLOEXEC...).
            return record->open_flags() & (3 | File::status_mask); }
        // Apple ARM64 variadic ints occupy a stack slot whose upper padding is
        // unspecified. Pointer-valued F_GETPATH arguments use the full word.
        const auto argument = command == 50 || (command >= 7 && command <= 9) ? m.read64(s.sp) : static_cast<std::uint64_t>(m.read32(s.sp));
        if (command == 2) {
            if (argument & ~1ULL) throw ServiceError{einval};
            set_descriptor_cloexec(descriptor, argument != 0);
            return std::uint64_t{0};
        }
        if (command == 4) {
            if (record && record->socket) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                const auto access = record->socket->terminal ? 3ULL : 2ULL;
                if (argument & ~(access | 4ULL | 0x1000000ULL)) throw ServiceError{einval};
                record->set_socket_nonblocking((argument & 4) != 0); return std::uint64_t{0};
            }
            if (record && record->random_device) {
                std::lock_guard lock(record->mutex);
                if (record->closed) throw ServiceError{ebadf};
                if (argument & ~(4ULL | 0x1000000ULL)) throw ServiceError{einval};
                record->stream_status->set_nonblocking((argument & 4) != 0); return std::uint64_t{0};
            }
            if (record && record->pipe) {
                // Pipe readers and writers each share O_NONBLOCK with their aliases.
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                record->stream_status->store(static_cast<std::uint32_t>(argument & 4)); return std::uint64_t{0};
            }
            if (record && record->null_device) {
                std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
                record->stream_status->set_nonblocking((argument & 4) != 0); return std::uint64_t{0};
            }
            // Files and directories, as xnu's F_SETFL: O_NONBLOCK and O_APPEND are the open file's (shared by
            // its duplicates). O_NONBLOCK changes nothing for them; O_APPEND makes every write go to the end
            // (the write path reads it). Other bits are ignored, but O_ASYNC (SIGIO) is not provided.
            // LibreOffice opens its temporary files nonblocking and then clears the flag.
            if (argument & 0x40) throw ServiceError{enosys};
            if (!record) {
                const auto current = descriptor == 0 ? 0ULL : 1ULL;
                if ((argument & (4 | 8)) != (current & (4 | 8))) throw ServiceError{enosys};
                return std::uint64_t{0};
            }
            std::lock_guard lock(record->mutex); if (record->closed) throw ServiceError{ebadf};
            if (!record->stream_status) throw ServiceError{enosys};
            record->stream_status->store(static_cast<std::uint32_t>(argument & (4 | 8)));
            return std::uint64_t{0};
        }
        if (command >= 7 && command <= 9) {
            // F_GETLK, F_SETLK, F_SETLKW: struct flock {off_t l_start, l_len;
            // pid_t l_pid; short l_type, l_whence;} (24 bytes); POSIX record
            // locks shared by every Alchemy process (record_locks.hpp).
            validate(m, argument, 24, command == 7);
            auto start = static_cast<std::int64_t>(m.read64(argument));
            auto length = static_cast<std::int64_t>(m.read64(argument + 8));
            const auto packed = m.read32(argument + 20);
            const auto type = static_cast<std::int16_t>(packed & 0xffff), whence = static_cast<std::int16_t>(packed >> 16);
            if (!record) throw ServiceError{descriptor >= 0 && descriptor <= 2 ? einval : ebadf};
            std::string key;
            bool readable{}, writable{};
            std::int64_t base = 0;
            {
                std::lock_guard lock(record->mutex);
                if (record->closed) throw ServiceError{ebadf};
                if (record->socket || record->pipe || record->queue) throw ServiceError{ebadf};   // not a vnode
                if (!record->native || !record->flock_owner) throw ServiceError{einval};
                readable = record->readable; writable = record->writable;
                key = record_locks::file_key(static_cast<std::intptr_t>(record->native.value));
                if (whence == 1) {
                    const auto position = host::files::seek(record->native, 0, host::files::Whence::current);
                    if (!position) throw ServiceError{crt_failure(position.error())};
                    base = static_cast<std::int64_t>(*position);
                } else if (whence == 2) base = static_cast<std::int64_t>(file_size(record->native, file_failure));
            }
            if (type < 1 || type > 3 || whence < 0 || whence > 2 || base < 0) throw ServiceError{einval};
            if (command != 7 && ((type == record_locks::read_lock && !readable) || (type == record_locks::write_lock && !writable))) throw ServiceError{ebadf};
            if (key.empty()) throw ServiceError{45};
            if ((base > 0 && start > INT64_MAX - base)) throw ServiceError{84};   // EOVERFLOW
            start += base;
            if (length < 0) { if (start < -length) throw ServiceError{einval}; start += length; length = -length; }
            if (start < 0) throw ServiceError{einval};
            if (length && start > INT64_MAX - length) throw ServiceError{84};
            const auto end = length ? start + length : record_locks::to_end;
            if (command == 7) {
                const auto conflict = type == record_locks::unlock ? std::nullopt : record_locks::test(key, start, end, type);
                if (!conflict) { m.write32(argument + 20, record_locks::unlock | (static_cast<std::uint32_t>(static_cast<std::uint16_t>(whence)) << 16)); return std::uint64_t{0}; }
                m.write64(argument, static_cast<std::uint64_t>(conflict->start));
                m.write64(argument + 8, conflict->end == record_locks::to_end ? 0 : static_cast<std::uint64_t>(conflict->end - conflict->start));
                m.write32(argument + 16, conflict->pid);
                m.write32(argument + 20, static_cast<std::uint32_t>(conflict->type));   // l_whence SEEK_SET
                return std::uint64_t{0};
            }
            const auto error = record_locks::set(key, start, end, type, command == 9, [this]() -> bool { return context.requested_exit().has_value(); });
            if (error) throw ServiceError{static_cast<std::uint32_t>(error)};
            return std::uint64_t{0};
        }
        if ((command == 48 || command == 55) && record) {   // F_NOCACHE / F_GLOBAL_NOCACHE (advisory I/O cache hints)
            std::lock_guard lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            return std::uint64_t{0};
        }
        if (command == 50 && record) {
            if (record->socket || record->queue) throw ServiceError{45};
            std::optional<std::string> virtual_path;
            { std::lock_guard lock(record->mutex); virtual_path = virtual_directory(record->path, record->guest_root); }
            const auto value = virtual_path.value_or(guest_path_string(record->path));   // "/", "/Volumes"
            if (value.size() >= 1024) throw ServiceError{63};
            validate(m, argument, value.size() + 1, true); put_text(m, argument, value);
            return std::uint64_t{0};
        }
        if (command == 51 && record) {
            std::lock_guard lock(record->mutex);
            if (!record->closed && record->directory) { sync_directory(record->path); return std::uint64_t{0}; }
            if (record->closed || !record->native) throw ServiceError{ebadf};
            if (const auto flushed = host::files::flush(record->native); !flushed) throw ServiceError{file_failure(flushed.error())};
            return std::uint64_t{0};
        }
        throw ServiceError{enosys};
    });
    for (const auto writing : {false, true}) {
        install(writing ? "_pwrite" : "_pread", [this, writing](auto& s, auto& m) {
            return positioned_io(m, static_cast<int>(s.x[0]), s.x[1], s.x[2], s.x[3], writing);
        });
        for (const auto positioned : {false, true}) install(writing ? (positioned ? "_pwritev" : "_writev") :
            (positioned ? "_preadv" : "_readv"), [this, writing, positioned](auto& s, auto& m) { return vector_io(s, m, writing, positioned); });
    }
    const auto check_access = [this](const std::filesystem::path& name, std::uint64_t mode, bool real_ids) {
        if (mode & ~7ULL) throw ServiceError{einval};
        if (mode & 2) refuse_read_only(name);
        if (system_directory_at(name) != SystemDirectory::none) return;
        if (system_file_at(name)) { if (mode & 1) throw ServiceError{eacces}; return; }
        if (is_random_device(name)) { if (mode & 3) throw ServiceError{eacces}; return; }
        if (is_null_device(name)) { if (mode & 1) throw ServiceError{eacces}; return; }
        if (const auto* node = device_node(name)) {
            const auto ids = current_credentials();
            const auto uid = ids[real_ids ? 0 : 1];
            if (uid == 0) { if (mode & 1) throw ServiceError{eacces}; return; }
            const auto bits = node->console && uid == ids[0] ? (node->mode >> 6) & 7 : node->mode & 7;
            if ((mode & 7) & ~bits) throw ServiceError{eacces};
            return;
        }
        if (const auto allowed = host::files::access(path_text(name), (mode & 2) != 0); !allowed) throw ServiceError{crt_failure(allowed.error())};
        const auto attributes = mode ? host::files::recorded_attributes(path_text(name)) : host::files::RecordedAttributes{};
        if ((mode & 2) && attributes.immutable_directory) throw ServiceError{eperm};
        const auto permissions = attributes.permissions;
        require_recorded_access(permissions, static_cast<unsigned>(mode & 6), real_ids);
        if (mode & 1) {
            std::error_code error;
            const auto info = std::filesystem::status(name, error);
            if (error) throw ServiceError{host_error(error)};
            if (permissions) {
                // X_OK tests permissions independently of the executable format.
                // Even root needs an execute bit on a regular file.
                if (std::filesystem::is_regular_file(info) && current_credentials()[real_ids ? 0 : 1] == 0 &&
                    !(*permissions & 0111)) throw ServiceError{eacces};
                require_recorded_access(permissions, 1, real_ids);
            } else if (!std::filesystem::is_directory(info) && !guest_executable(guest_path_string(name), exec_environment()))
                throw ServiceError{eacces};
        }
    };
    install("_access", [this, check_access](auto& s, auto& m) {
        // The built-in /bin/sh, /usr/bin/env and the guest Python alias exist for exec.
        if (const auto value = text(m, s.x[0]); !(s.x[1] & 2) && is_virtual_program(value)) return std::uint64_t{0};
        check_access(path(m, s.x[0]), s.x[1], true); return std::uint64_t{0};
    });
    // faccessat flags, as xnu: AT_EACCESS (0x10, effective ids) and
    // AT_SYMLINK_NOFOLLOW (0x20): a final symbolic link is checked itself (lrwxr-xr-x, the caller's
    // own), not followed, so F_OK holds for a dangling one.
    install("_faccessat", [this, check_access](auto& s, auto& m) {
        if ((s.x[2] & ~7ULL) || (s.x[3] & ~0x30ULL)) throw ServiceError{einval};
        const auto name = path_at(m, s.x[0], s.x[1]);
        if ((s.x[3] & 0x20) && !virtual_system_node(name) &&
            (libsystem::symlink_record(name) || installed_link(name) || is_host_link(name)))
            return std::uint64_t{0};
        check_access(name, s.x[2], !(s.x[3] & 0x10)); return std::uint64_t{0};
    });
    install("_chmod", [this](auto& s, auto& m) {
        const auto name = filesystem_path(m, s.x[0]);
        change_attributes(name, static_cast<std::uint32_t>(s.x[1]), std::nullopt);
        return std::uint64_t{0};
    });
    install("_fchdir", [this](auto& s, auto&) {
        const auto record = file(static_cast<int>(s.x[0]));
        std::filesystem::path directory;
        {
            std::lock_guard file_lock(record->mutex);
            if (record->closed) throw ServiceError{ebadf};
            if (!record->directory) throw ServiceError{enotdir};
            directory = record->path;
        }
        return change_directory(std::move(directory), true);
    });
    install("_mkdirat", [this](auto& s, auto& m) {
        return make_directory(filesystem_path_at(m, s.x[0], s.x[1]));
    });
    install("_renameat", [this](auto& s, auto& m) {
        rename_and_notify(filesystem_path_at(m, s.x[0], s.x[1]), filesystem_path_at(m, s.x[2], s.x[3], CaseResolveMode::parent_only));
        return std::uint64_t{0};
    });
    install("_linkat", [this](auto& s, auto& m) {
        if (s.x[4]) throw ServiceError{enosys};
        const auto dst = filesystem_path_at(m, s.x[2], s.x[3]);
        libsystem::require_mutable_entry(dst);
        std::error_code error; std::filesystem::create_hard_link(filesystem_path_at(m, s.x[0], s.x[1]), dst, error);
        if (error) throw ServiceError{host_error(error)};
        invalidate_case_cache(dst.parent_path());
        return std::uint64_t{0};
    });
    // Reuse the established checked Darwin layouts by calling the existing
    // implementations with a temporary guest pathname, without metadata locks.
    const auto call_path = [this](auto& memory, std::string_view target, const std::filesystem::path& name,
        std::uint64_t argument) {
        const auto value = guest_path_string(name);
        const auto temporary = context.allocate_guest(value.size() + 1);
        try {
            put_text(memory, temporary, value);
            const std::array<std::uint64_t, 2> arguments{temporary, argument};
            const auto result = EngineAdapter(context.calling_engine()).call(context.resolve(system_library, target)->address, arguments);
            context.release_guest(temporary); return result;
        } catch (...) { context.release_guest(temporary); throw; }
    };
    install("_fstatat", [this, call_path](auto& s, auto& m) {
        if (s.x[3] != 0 && s.x[3] != 0x20) throw ServiceError{einval};
        return call_path(m, s.x[3] ? "_lstat" : "_stat", path_at(m, s.x[0], s.x[1]), s.x[2]);
    });
    install("_fstatvfs", [this, call_path](auto& s, auto& m) { return call_path(m, "_statvfs", file(static_cast<int>(s.x[0]))->path, s.x[1]); });
}

void DarwinServices::Impl::install_file_services() {
    install("_mktemp", [this](auto& s, auto& m) { return create_temporary(m, s.x[0], 0, TemporaryKind::name_only); }, 0);
    context.install_export(std::string(system_library), "__mktemp", *context.resolve(system_library, "_mktemp"));
    install("_mkstemp", [this](auto& s, auto& m) { return create_temporary(m, s.x[0], 0, TemporaryKind::file); });
    install("_mkstemps", [this](auto& s, auto& m) {
        return create_temporary(m, s.x[0], static_cast<std::uint32_t>(s.x[1]), TemporaryKind::file);
    });
    install("_mkostemp", [this](auto& s, auto& m) {
        return create_temporary(m, s.x[0], 0, TemporaryKind::file, static_cast<std::uint32_t>(s.x[1]));
    });
    install("_mkostemps", [this](auto& s, auto& m) {
        return create_temporary(m, s.x[0], static_cast<std::uint32_t>(s.x[1]), TemporaryKind::file, static_cast<std::uint32_t>(s.x[2]));
    });
    install("_mkdtemp", [this](auto& s, auto& m) { return create_temporary(m, s.x[0], 0, TemporaryKind::directory); }, 0);
    install("_mkdtemps", [this](auto& s, auto& m) {
        return create_temporary(m, s.x[0], static_cast<std::uint32_t>(s.x[1]), TemporaryKind::directory);
    }, 0);
    install("_tmpfile", [this](auto&, auto&) {
        const auto directory = translate_path(temporary_directory());
        for (unsigned attempt = 0; attempt < 128; ++attempt) {
            int descriptor;
            try { descriptor = private_temporary_file(directory / ("alchemy-tmp-" + temporary_suffix()), true); }
            catch (const ServiceError& error) { if (error.value == eexist) continue; throw; }
            try { return new_stream(descriptor); }
            catch (...) { static_cast<void>(close(descriptor)); throw; }
        }
        throw ServiceError{eexist};
    }, 0);
    install("_dirfd", [this](auto& s, auto&) {
        int descriptor;
        { std::lock_guard lock(mutex); const auto found = directories.find(s.x[0]);
          if (found == directories.end() || !found->second.descriptor) throw ServiceError{ebadf};
          descriptor = *found->second.descriptor;
        }
        const auto record = file(descriptor);
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        return static_cast<std::uint64_t>(descriptor);
    });
    install("_flock", [this](auto& s, auto&) { return flock(static_cast<int>(s.x[0]), static_cast<std::uint32_t>(s.x[1])); });
    // Keep short waits on the high-resolution host timer. Longer waits wake
    // on pthread_kill and run the handler on the receiving guest thread.
    // An empty result means pthread cancellation redirected the return to
    // pthread_exit. Observe it outside the signal lock, even for zero waits.
    const auto wait_for_sleep = [this](std::chrono::steady_clock::time_point deadline,
                                       transmute::CpuState* cancellable) -> std::optional<std::uint32_t> {
        using namespace std::chrono;
        const auto thread = context.current_thread();
        const auto identity = thread->identity;
        for (;;) {
            // No signal, cancellation or service lock spans this point.
            // A sleeping peer can park without shortening its deadline.
            engine_fork_wait_checkpoint(*thread->engine);
            if (process_exiting(context)) return 89; // ECANCELED
            if (cancellable && context.pthread_cancel_point && context.pthread_cancel_point(*cancellable)) return std::nullopt;
            if (context.child_launch && !fork_child) process_tree::child_checkpoint();
            std::unique_lock lock(mutex);
            const auto mask = signal_masks[identity];
            if (pending_for_thread(identity) & ~mask) {
                lock.unlock();
                if (deliver_pending_signals(mask)) return libsystem::darwin::eintr;
                continue;
            }
            const auto remaining = deadline - steady_clock::now();
            if (remaining <= steady_clock::duration::zero()) return 0;
            if (remaining > milliseconds(30)) {
                signal_handled.wait_for(lock, milliseconds(10));
            } else {
                lock.unlock();
                precise_sleep_for(std::min(remaining, duration_cast<steady_clock::duration>(milliseconds(10))));
            }
        }
    };
    const auto sleep_request = [wait_for_sleep](auto& s, auto& m, bool cancellable) {
        using namespace std::chrono;
        perf::Scope timed(perf::guest_sleep_ticks, perf::guest_sleeps);
        const auto secs = m.read64(s.x[0]), nanos = m.read64(s.x[0] + 8), output = s.x[1];
        if (secs > 86400 || nanos >= 1000000000) throw ServiceError{einval};
        if (output) validate(m, output, 16, true);
        const auto deadline = steady_clock::now() + duration_cast<steady_clock::duration>(seconds(secs) + nanoseconds(nanos));
        const auto error = wait_for_sleep(deadline, cancellable ? &s : nullptr);
        if (!error) return s.x[0];
        if (output) {
            const auto left = std::max(deadline - steady_clock::now(), steady_clock::duration::zero());
            const auto whole = duration_cast<seconds>(left);
            m.write64(output, static_cast<std::uint64_t>(whole.count()));
            m.write64(output + 8, static_cast<std::uint64_t>(duration_cast<nanoseconds>(left - whole).count()));
        }
        if (*error) throw ServiceError{*error};
        return std::uint64_t{0};
    };
    install("_nanosleep", [sleep_request](auto& s, auto& m) { return sleep_request(s, m, true); });
    install("_nanosleep$NOCANCEL", [sleep_request](auto& s, auto& m) { return sleep_request(s, m, false); });
    install("_sleep", [this, wait_for_sleep](auto& s, auto&) {
        const auto seconds = static_cast<std::uint32_t>(s.x[0]);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        const auto error = wait_for_sleep(deadline, &s);
        if (!error) return s.x[0];
        if (!*error) return std::uint64_t{0};
        context.set_errno(*error);
        const auto remaining = std::max(deadline - std::chrono::steady_clock::now(), std::chrono::steady_clock::duration::zero());
        return static_cast<std::uint64_t>(std::chrono::ceil<std::chrono::seconds>(remaining).count());
    });
    install("_usleep", [wait_for_sleep](auto& s, auto&) {
        perf::Scope timed(perf::guest_sleep_ticks, perf::guest_sleeps);
        if (perf::enabled() && perf::is_main_thread())
            perf::count_key("usleep on the main thread (us requested)", std::to_string(static_cast<std::uint32_t>(s.x[0])));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::microseconds(static_cast<std::uint32_t>(s.x[0]));
        const auto error = wait_for_sleep(deadline, &s);
        if (!error) return s.x[0];
        if (*error) throw ServiceError{*error};
        return std::uint64_t{0};
    });
}

// statfs/fstatfs, file times, copyfile/renamex_np, readdir_r, extended
// attributes and the default malloc zone.
void DarwinServices::Impl::install_libsystem_files() {
    // struct statfs (64-bit inodes): f_bsize @0, f_iosize @4, f_blocks @8, f_bfree @16, f_bavail @24,
    // f_files @32, f_ffree @40, f_fsid @48, f_owner @56, f_type @60, f_flags @64, f_fssubtype @68,
    // f_fstypename[16] @72, f_mntonname[1024] @88, f_mntfromname[1024] @1112, f_flags_ext @2136; 2168 bytes.
    const auto statfs = [this](transmute::GuestMemory& m, const std::filesystem::path& name, std::uint64_t output) {
        if (is_random_device(name) || virtual_system_node(name)) throw ServiceError{enosys};
        validate(m, output, 2168, true);
        std::error_code error;
        const auto space = std::filesystem::space(name, error);
        if (error) throw ServiceError{host_error(error)};
        m.fill_bytes(output, 0, 2168);
        m.write32(output, 4096); m.write32(output + 4, 1024 * 1024);
        m.write64(output + 8, space.capacity / 4096); m.write64(output + 16, space.free / 4096); m.write64(output + 24, space.available / 4096);
        m.write64(output + 32, UINT32_MAX); m.write64(output + 40, UINT32_MAX); m.write32(output + 56, 1000);
        std::string type = "ntfs", from, mounted = "/";
        std::uint32_t flags = 0x1000; // MNT_LOCAL
        if (const auto volume = host::files::volume(path_text(name))) {
            type.clear();
            for (const auto c : volume->filesystem) type += static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : (static_cast<unsigned char>(c) < 128 ? c : '?'));
            m.write32(output + 48, volume->serial);
            if (volume->read_only) flags |= 0x1; // MNT_RDONLY
            if (volume->kind == host::files::VolumeKind::network) flags &= ~0x1000U;
            const auto root_path = utf8_path(volume->root);
            from = path_text(root_path);
            const bool is_root_volume = root.root_name().empty() ? (root_path == root) : (root_path.root_path() == root.root_path());
            mounted = is_root_volume ? "/" : guest_path_string(root_path);
            while (mounted.size() > 1 && mounted.back() == '/') mounted.pop_back();
        }
        m.write32(output + 64, flags);
        put_text(m, output + 72, type.substr(0, 15));
        put_text(m, output + 88, mounted.substr(0, 1023));
        put_text(m, output + 1112, from.substr(0, 1023));
        return std::uint64_t{0};
    };
    install("_statfs", [this, statfs](auto& s, auto& m) { return statfs(m, path(m, s.x[0]), s.x[1]); });
    install("_fstatfs", [this, statfs](auto& s, auto& m) { return statfs(m, file(static_cast<int>(s.x[0]))->path, s.x[1]); });
    // ssize_t fsgetpath(char* buffer, size_t size, fsid_t* fsid, uint64_t object): the path of the file `object`
    // (st_ino) on the volume `fsid` (f_fsid: {st_dev, 0}) under whatever name it has now; the length with the NUL.
    // ENOENT when the volume has no such file, ENOSPC when the path does not fit.
    install("_fsgetpath", [this](auto& s, auto& m) -> std::uint64_t {
        if (!s.x[0] || !s.x[2]) throw ServiceError{einval};
        validate(m, s.x[2], 8, false);
        const auto found = host::files::path_of(m.read32(s.x[2]), s.x[3]);
        if (!found) throw ServiceError{file_failure(found.error())};
        const auto guest = guest_path_string(utf8_path(*found));
        if (guest.size() + 1 > s.x[1]) throw ServiceError{enospc};
        validate(m, s.x[0], guest.size() + 1, true);
        m.write_bytes(s.x[0], std::span(reinterpret_cast<const std::uint8_t*>(guest.c_str()), guest.size() + 1));
        return guest.size() + 1;
    });
    for (const auto alias : {"_statfs$INODE64", "_fstatfs$INODE64"})
        context.install_export(std::string(system_library), alias, *context.resolve(system_library, std::string_view(alias).substr(0, std::string_view(alias).find('$'))));
    // The mounted file systems: the host volume that holds "/" first, then every other host
    // volume (each mounted on its /Volumes/<name> guest path). Volumes that statfs cannot
    // read (an empty card reader) are left out, as an unmounted device is.
    const auto mounted = [this] {
        std::vector<std::filesystem::path> result{root};
        if (const auto roots = host::files::volume_roots())
            for (const auto& value : *roots) {
                const auto volume_root = utf8_path(value);
                const bool same = root.root_name().empty() ? (volume_root == root) : (volume_root.root_path() == root.root_path());
                if (!same) result.push_back(volume_root);
            }
        return result;
    };
    // Fills `count` statfs records at `output`; returns how many were written.
    const auto fill_mounts = [this, statfs, mounted](transmute::GuestMemory& m, std::uint64_t output, std::uint64_t count) {
        std::uint64_t written = 0;
        for (const auto& volume_root : mounted()) {
            if (written == count) break;
            try { statfs(m, volume_root, output + written * 2168); ++written; }
            catch (const ServiceError&) {}
        }
        return written;
    };
    const auto mount_count = [this, statfs, mounted](transmute::GuestMemory& m) {
        const auto scratch = context.allocate_guest(2168);
        std::uint64_t count = 0;
        for (const auto& volume_root : mounted()) {
            try { statfs(m, volume_root, scratch); ++count; } catch (const ServiceError&) {}
        }
        context.release_guest(scratch);
        return count;
    };
    // int getfsstat(struct statfs* buf, int bufsize, int mode): NULL counts the file systems.
    install("_getfsstat", [fill_mounts, mount_count](auto& s, auto& m) {
        const auto size = static_cast<std::int32_t>(s.x[1]);
        if (!s.x[0]) return mount_count(m);
        if (size < 0) throw ServiceError{einval};
        return fill_mounts(m, s.x[0], static_cast<std::uint64_t>(size) / 2168);
    });
    // int getmntinfo(struct statfs** mntbufp, int flags): one buffer per process, replaced by the
    // next call (as Darwin's, which callers must not free); getmntinfo_r_np's is the caller's to free.
    const auto mount_buffer = std::make_shared<std::pair<std::uint64_t, std::uint64_t>>();   // address, capacity in records
    const auto mount_info = [this, fill_mounts, mount_count](transmute::GuestMemory& m, std::uint64_t out, bool owned,
                                                              std::shared_ptr<std::pair<std::uint64_t, std::uint64_t>> shared) {
        validate(m, out, 8, true);
        const auto count = mount_count(m);
        std::uint64_t buffer{};
        if (owned) {
            buffer = allocate(std::max<std::uint64_t>(count, 1) * 2168);   // the caller free()s it
        } else {
            std::lock_guard lock(mutex);
            if (shared->second < count) {
                if (shared->first) context.release_guest(shared->first);
                shared->first = context.allocate_guest(std::max<std::uint64_t>(count, 1) * 2168);
                shared->second = std::max<std::uint64_t>(count, 1);
            }
            buffer = shared->first;
        }
        const auto written = fill_mounts(m, buffer, count);
        m.write64(out, buffer);
        return written;
    };
    install("_getmntinfo", [mount_info, mount_buffer](auto& s, auto& m) { return mount_info(m, s.x[0], false, mount_buffer); }, 0);
    install("_getmntinfo_r_np", [mount_info](auto& s, auto& m) { return mount_info(m, s.x[0], true, {}); }, 0);

    // Times are nanoseconds since the Unix epoch; empty keeps the existing value.
    // `follow` false: a final symbolic link's own times (AT_SYMLINK_NOFOLLOW).
    const auto set_times = [](const std::filesystem::path& name, std::optional<std::int64_t> access, std::optional<std::int64_t> modified,
                              bool follow = true) {
        refuse_read_only(name);
        if ((access || modified) && libsystem::immutable_directory(name, follow)) throw ServiceError{eperm};
        const auto set = follow ? host::files::set_times(path_text(name), access, modified)
                                : host::files::set_link_times(path_text(name), access, modified);
        if (!set) throw ServiceError{file_failure(set.error())};
    };
    const auto now = [] { return static_cast<std::int64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count()); };
    // Both records occupy 16 bytes. Only timespec recognizes UTIME_NOW
    // and UTIME_OMIT. The two UTIME_NOW fields use one clock sample.
    const auto file_times = [now](transmute::GuestMemory& m, std::uint64_t times, bool micros) {
        const auto current = now();
        std::array<std::optional<std::int64_t>, 2> result{current, current};
        if (!times) return result;
        validate(m, times, 32, false);
        for (unsigned index = 0; index < 2; ++index) {
            const auto seconds = std::bit_cast<std::int64_t>(m.read64(times + index * 16));
            const auto subsecond = times + index * 16 + 8;
            const auto nanos = micros ? static_cast<std::int64_t>(m.read32(subsecond)) * 1000
                                      : std::bit_cast<std::int64_t>(m.read64(subsecond));
            if (!micros && nanos == -2) { result[index] = std::nullopt; continue; }
            if (!micros && nanos == -1) continue;
            constexpr std::int64_t billion = 1'000'000'000;
            if (nanos < 0 || nanos >= billion || seconds > INT64_MAX / billion || seconds < INT64_MIN / billion - 1)
                throw ServiceError{einval};
            if (seconds == INT64_MIN / billion - 1) {
                constexpr auto minimum = billion + INT64_MIN % billion;
                if (nanos < minimum) throw ServiceError{einval};
                result[index] = INT64_MIN + (nanos - minimum);
            } else {
                if (seconds == INT64_MAX / billion && nanos > INT64_MAX % billion) throw ServiceError{einval};
                result[index] = seconds * billion + nanos;
            }
        }
        return result;
    };
    for (bool follow : {true, false}) install(follow ? "_utimes" : "_lutimes", [this, follow, set_times, file_times](auto& s, auto& m) {
        const auto name = filesystem_path(m, s.x[0]);
        const auto times = file_times(m, s.x[1], true);
        set_times(name, times[0], times[1], follow);
        return std::uint64_t{0};
    });
    for (bool micros : {true, false}) install(micros ? "_futimes" : "_futimens", [this, micros, file_times, set_times](auto& s, auto& m) {
        const auto times = file_times(m, s.x[1], micros);
        const auto record = file(static_cast<int>(s.x[0]));
        std::lock_guard lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        // Directory descriptors currently store the directory path only.
        // Keep their metadata operations available through that path.
        if (record->directory && !record->native) {
            record->verify_directory();
            set_times(record->path, times[0], times[1]);
            return std::uint64_t{0};
        }
        if (!record->native || record->pipe || record->socket || record->queue || record->path.empty()) throw ServiceError{45};
        refuse_read_only(record->path);
        if (times[0] || times[1]) {
            const auto set = host::files::set_times(record->native, times[0], times[1]);
            if (!set) throw ServiceError{file_failure(set.error())};
        }
        return std::uint64_t{0};
    });
    install("_utimensat", [this, set_times, file_times](auto& s, auto& m) {
        if (s.x[3] & ~0x20ULL) throw ServiceError{einval}; // AT_SYMLINK_NOFOLLOW only
        const auto times = file_times(m, s.x[2], false);
        set_times(path_at(m, s.x[0], s.x[1]), times[0], times[1], (s.x[3] & 0x20) == 0);
        return std::uint64_t{0};
    });
    install("_utime", [this, set_times, now](auto& s, auto& m) {
        // struct utimbuf {time_t actime; time_t modtime}; NULL means now.
        std::optional<std::int64_t> access = now(), modified = access;
        if (s.x[1]) {
            validate(m, s.x[1], 16, false);
            const auto first = std::bit_cast<std::int64_t>(m.read64(s.x[1])), second = std::bit_cast<std::int64_t>(m.read64(s.x[1] + 8));
            if (first > INT64_MAX / 1'000'000'000 || second > INT64_MAX / 1'000'000'000 || first < INT64_MIN / 1'000'000'000 || second < INT64_MIN / 1'000'000'000) throw ServiceError{einval};
            access = first * 1'000'000'000; modified = second * 1'000'000'000;
        }
        set_times(filesystem_path(m, s.x[0]), access, modified);
        return std::uint64_t{0};
    });

    install("_renamex_np", [this](auto& s, auto& m) {
        const auto flags = s.x[2];
        if (flags & 2) throw ServiceError{45};          // RENAME_SWAP: no atomic exchange on the host
        if (flags & ~0x4ULL) throw ServiceError{einval}; // RENAME_EXCL is the only other flag
        const auto from = filesystem_path(m, s.x[0]), to = filesystem_path(m, s.x[1], true, CaseResolveMode::parent_only);
        rename_and_notify(from, to, (flags & 4) == 0);
        return std::uint64_t{0};
    });
    install("_renameatx_np", [this](auto& s, auto& m) {
        if (s.x[4] & ~0x4ULL) throw ServiceError{(s.x[4] & 2) ? 45U : einval};
        const auto from = filesystem_path_at(m, s.x[0], s.x[1]), to = filesystem_path_at(m, s.x[2], s.x[3], CaseResolveMode::parent_only);
        rename_and_notify(from, to, (s.x[4] & 4) == 0);
        return std::uint64_t{0};
    });
    // copyfile(from, to, state, flags): data and metadata copies of regular files and trees.
    install("_copyfile", [this](auto& s, auto& m) {
        constexpr std::uint64_t data = 1 << 3, recursive = 1 << 15, exclusive = 1 << 17, move = 1 << 20, unlink = 1 << 21,
            clone_force = 1 << 25, check = 1 << 16;
        const auto flags = s.x[3];
        if (s.x[2]) { std::lock_guard lock(mutex); if (!copy_states.contains(s.x[2])) throw ServiceError{einval}; }
        if (!s.x[0]) throw ServiceError{einval};
        const auto from = filesystem_path(m, s.x[0], false);
        if (virtual_system_node(from)) {
            if (flags & check) return std::uint64_t{0}; // No extended metadata.
            if (flags & move) refuse_read_only(from);
            throw ServiceError{45}; // No host source for copy_file or recursive copy.
        }
        if (flags & check) {
            // Metadata discovery is read-only. libarchive asks about the
            // source with a null destination, including for directories.
            constexpr std::uint64_t xattr = 1 << 2, nofollow_source = 1 << 18;
            std::error_code error;
            const auto source = flags & nofollow_source ? std::filesystem::symlink_status(from, error)
                                                        : std::filesystem::status(from, error);
            if (error) throw ServiceError{host_error(error)};
            if (!std::filesystem::exists(source)) throw ServiceError{enoent};
            // The guest ACL provider exposes no extended ACLs. Symbolic links
            // have no attributes of their own in Alchemy's filesystem.
            if (!(flags & xattr) || std::filesystem::is_symlink(source)) return std::uint64_t{0};
            const auto names = host::files::list_attributes(path_text(from));
            if (!names) throw ServiceError{file_failure(names.error())};
            return names->empty() ? std::uint64_t{0} : xattr;
        }
        if (!s.x[1]) throw ServiceError{einval};
        const auto to = filesystem_path(m, s.x[1]);
        if (s.x[2]) {
            // The state names the paths and counts the bytes copied (copyfile_state_get).
            const auto source = text(m, s.x[0]), destination = text(m, s.x[1]);
            std::lock_guard lock(mutex);
            auto& state = copy_states.at(s.x[2]);
            for (auto [slot, value] : {std::pair{&state.source_name, &source}, std::pair{&state.destination_name, &destination}}) {
                const auto address = context.allocate_guest(value->size() + 1);
                put_text(m, address, *value);
                if (*slot) context.release_guest(*slot);
                *slot = address;
            }
            state.copied = 0; state.cloned = false;
        }
        const auto count_copied = [&] {
            if (!s.x[2]) return;
            std::error_code size_error;
            const auto size = std::filesystem::is_regular_file(to, size_error) ? std::filesystem::file_size(to, size_error) : 0;
            std::lock_guard lock(mutex);
            if (const auto found = copy_states.find(s.x[2]); found != copy_states.end() && !size_error) found->second.copied = static_cast<std::int64_t>(size);
        };
        if (flags & ((1U << 22) | (1U << 23))) throw ServiceError{45}; // AppleDouble pack/unpack
        if (flags & clone_force) throw ServiceError{45};   // no copy-on-write clones on the host
        std::error_code error;
        const auto source = std::filesystem::status(from, error);
        if (error) throw ServiceError{host_error(error)};
        if ((flags & exclusive) && std::filesystem::exists(std::filesystem::symlink_status(to, error))) throw ServiceError{eexist};
        if (flags & move) { rename_and_notify(from, to, !(flags & exclusive)); return std::uint64_t{0}; }
        if (flags & unlink) {
            libsystem::require_mutable_entry(to, true);
            std::filesystem::remove(to, error);
            error.clear();
        }
        if (std::filesystem::is_directory(source)) {
            if (!(flags & recursive)) throw ServiceError{eisdir};
            check_copy_destination(from, to);
            std::filesystem::copy(from, to, std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing, error);
        } else if (flags & data) {
            check_copy_destination(from, to);
            std::filesystem::copy_file(from, to, std::filesystem::copy_options::overwrite_existing, error);
            if (!error) count_copied();
        } else if (std::filesystem::exists(to, error)) {
            // Metadata only: carry the modification time.
            if (libsystem::immutable_directory(to)) throw ServiceError{eperm};
            const auto time = std::filesystem::last_write_time(from, error);
            if (!error) std::filesystem::last_write_time(to, time, error);
        } else throw ServiceError{enoent};
        if (error) throw ServiceError{host_error(error)};
        return std::uint64_t{0};
    });

    install("_readdir_r", [this](auto& s, auto& m) {
        validate(m, s.x[2], 8, true);
        validate(m, s.x[1], 1048, true);
        std::lock_guard lock(mutex);
        const auto found = directories.find(s.x[0]);
        if (found == directories.end()) return static_cast<std::uint64_t>(ebadf);
        try { m.write64(s.x[2], found->second.read(m, s.x[1])); }
        catch (const ServiceError& error) { return static_cast<std::uint64_t>(error.value); }
        return std::uint64_t{0};
    });
    context.install_export(std::string(system_library), "_readdir_r$INODE64", *context.resolve(system_library, "_readdir_r"));

    // Extended attributes are the host's (host::files attributes; on Windows
    // NTFS alternate data streams). Names the host cannot hold (empty, '/',
    // '\\', longer than XATTR_MAXNAMELEN 127) fail with EINVAL / ENAMETOOLONG;
    // a missing attribute is ENOATTR (93). Only position 0 exists (no
    // resource fork); XATTR_NOFOLLOW is accepted (the host link
    // representations carry no attributes of their own), and XATTR_CREATE /
    // XATTR_REPLACE are honoured. Sockets, pipes and queues have no attributes
    // (EPERM). A host without attributes fails with ENOTSUP.
    constexpr std::uint32_t enoattr = 93;
    struct AttributeFile {
        std::shared_ptr<File> record;
        std::unique_lock<std::mutex> lock;
        std::string name;
        bool virtual_node{};
    };
    const auto xattr_file = [this](auto& m, bool descriptor, std::uint64_t argument, bool write = false) {
        AttributeFile target;
        if (!descriptor) {
            const auto path = filesystem_path(m, argument, write);
            if (write && libsystem::immutable_directory(path)) throw ServiceError{eperm};
            target.virtual_node = virtual_system_node(path);
            target.name = path_text(path);
            return target;
        }
        // Keep close/dup2 from recycling the handle during the attribute call.
        auto& record = target.record;
        record = file(static_cast<int>(argument));
        target.lock = std::unique_lock(record->mutex);
        if (record->closed) throw ServiceError{ebadf};
        if (record->socket || record->pipe || record->queue || record->standard >= 0 || record->random_device || record->path.empty()) throw ServiceError{eperm};
        if (write) refuse_read_only(record->path);
        record->verify_directory();
        if (write && record->directory && libsystem::immutable_directory(record->path)) throw ServiceError{eperm};
        target.virtual_node = virtual_system_node(record->path);
        target.name = record->native ? descriptor_attribute_path(record->native) : path_text(record->path);
        return target;
    };
    // The attribute name, checked; the file must exist.
    const auto xattr_name = [](auto& m, const AttributeFile& target, std::uint64_t name_address) {
        const auto name = text(m, name_address);
        if (name.empty() || name.find_first_of("/\\") != std::string::npos) throw ServiceError{einval};
        constexpr std::string_view reserved = "alchemy.attributes";
        if (name.size() == reserved.size() && path_detail::same_ascii_ci(name, reserved)) throw ServiceError{eperm};
        if (name.size() > 127) throw ServiceError{63};
        if (target.virtual_node) throw ServiceError{enoattr};
        if (!target.record || !target.record->native) {
            std::error_code error;
            if (!std::filesystem::exists(utf8_path(target.name), error)) throw ServiceError{enoent};
        }
        return name;
    };
    const auto attribute_failure = [](host::Error error) { return error == host::Error::not_found ? enoattr : file_failure(error); };
    for (const auto descriptor : {false, true}) {
        // getxattr(path, name, value, size, position, options)
        install(descriptor ? "_fgetxattr" : "_getxattr", [descriptor, xattr_file, xattr_name, attribute_failure](auto& s, auto& m) {
            if (static_cast<std::uint32_t>(s.x[4])) throw ServiceError{einval};
            const auto host = xattr_file(m, descriptor, s.x[0]);
            const auto value = host::files::get_attribute(host.name, xattr_name(m, host, s.x[1]));
            if (!value) throw ServiceError{attribute_failure(value.error())};
            const auto bytes = static_cast<std::uint64_t>(value->size());
            if (!s.x[2]) return bytes;
            if (bytes > s.x[3]) throw ServiceError{erange};
            validate(m, s.x[2], bytes, true);
            m.write_bytes(s.x[2], std::span(reinterpret_cast<const std::uint8_t*>(value->data()), value->size()));
            return bytes;
        });
        // setxattr(path, name, value, size, position, options)
        install(descriptor ? "_fsetxattr" : "_setxattr", [descriptor, xattr_file, xattr_name](auto& s, auto& m) {
            if (static_cast<std::uint32_t>(s.x[4])) throw ServiceError{einval};
            const auto options = static_cast<std::uint32_t>(s.x[5]);
            if (options & ~(1U | 2U | 4U | 0x20U)) throw ServiceError{einval};
            if ((options & 2) && (options & 4)) throw ServiceError{einval};
            const auto host = xattr_file(m, descriptor, s.x[0], true);
            const auto name = xattr_name(m, host, s.x[1]);
            // An attribute the host cannot query counts as absent, as before.
            const auto exists = host::files::has_attribute(host.name, name).value_or(false);
            if ((options & 2) && exists) throw ServiceError{eexist};
            if ((options & 4) && !exists) throw ServiceError{enoattr};
            if (s.x[3] > transfer_limit) throw ServiceError{7};   // E2BIG
            std::vector<std::uint8_t> value(static_cast<std::size_t>(s.x[3]));
            if (!value.empty()) { validate(m, s.x[2], s.x[3], false); m.read_bytes(s.x[2], value); }
            if (const auto set = host::files::set_attribute(host.name, name, std::as_bytes(std::span(value.data(), value.size()))); !set)
                throw ServiceError{file_failure(set.error())};
            return std::uint64_t{0};
        });
        install(descriptor ? "_fremovexattr" : "_removexattr", [descriptor, xattr_file, xattr_name, attribute_failure](auto& s, auto& m) {
            const auto host = xattr_file(m, descriptor, s.x[0], true);
            if (const auto removed = host::files::remove_attribute(host.name, xattr_name(m, host, s.x[1])); !removed)
                throw ServiceError{attribute_failure(removed.error())};
            return std::uint64_t{0};
        });
        // listxattr(path, namebuf, size, options): NUL-separated names.
        install(descriptor ? "_flistxattr" : "_listxattr", [descriptor, xattr_file](auto& s, auto& m) {
            const auto host = xattr_file(m, descriptor, s.x[0]);
            if (host.virtual_node) return std::uint64_t{0};
            const auto listed = host::files::list_attributes(host.name);
            if (!listed) throw ServiceError{file_failure(listed.error())};
            std::string names;
            for (const auto& name : *listed) { names += name; names.push_back('\0'); }
            if (!s.x[1]) return static_cast<std::uint64_t>(names.size());
            if (names.size() > s.x[2]) throw ServiceError{erange};
            validate(m, s.x[1], names.size(), true);
            m.write_bytes(s.x[1], std::span(reinterpret_cast<const std::uint8_t*>(names.data()), names.size()));
            return static_cast<std::uint64_t>(names.size());
        });
    }

    install("_malloc_good_size", [](auto& s, auto&) { return std::max<std::uint64_t>(16, (s.x[0] + 15) & ~15ULL); });
}

} // namespace alchemy
