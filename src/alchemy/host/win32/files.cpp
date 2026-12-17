#include "alchemy/host/files.hpp"

#include "alchemy/host/win32/win32.hpp"

#include <aclapi.h>
#include <sddl.h>
#include <winioctl.h>
#include <winternl.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace alchemy::host::files {

namespace {
// Convert 100 ns from 1601 to ns from 1970 before scaling to the narrower
// signed range. NTFS can also return dates outside that range.
constexpr std::int64_t unix_epoch_ticks = 116444736000000000LL;
constexpr std::int64_t unix_ns_from_ticks(std::int64_t ticks) {
    if (ticks < unix_epoch_ticks + INT64_MIN / 100) return INT64_MIN;
    if (ticks > unix_epoch_ticks + INT64_MAX / 100) return INT64_MAX;
    return (ticks - unix_epoch_ticks) * 100;
}
static_assert(unix_ns_from_ticks(0) == INT64_MIN);
static_assert(unix_ns_from_ticks(unix_epoch_ticks - 1) == -100);
static_assert(unix_ns_from_ticks(INT64_MAX) == INT64_MAX);
std::int64_t unix_ns(const LARGE_INTEGER& time) { return unix_ns_from_ticks(time.QuadPart); }
std::int64_t unix_ns(const FILETIME& time) {
    const auto ticks = (static_cast<std::uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    return ticks > static_cast<std::uint64_t>(INT64_MAX) ? INT64_MAX : unix_ns_from_ticks(static_cast<std::int64_t>(ticks));
}

// The protected owner-rights ACL of an owner-only file or directory: exclusive
// creation must never expose a new private file through an inherited public
// directory ACL.
struct OwnerOnly {
    PSECURITY_DESCRIPTOR descriptor{};
    SECURITY_ATTRIBUTES attributes{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
    bool make() {
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;FA;;;OW)", SDDL_REVISION_1, &descriptor, nullptr)) return false;
        attributes.lpSecurityDescriptor = descriptor;
        return true;
    }
    ~OwnerOnly() { if (descriptor) LocalFree(descriptor); }
};

// CreateFileW can report an invalid name or parameter for an oversized
// NTFS component. Only refine a failed lookup, and count UTF-16 code units
// separately for each name, drive prefix and alternate data stream.
Error open_error(std::wstring_view path, DWORD code) noexcept {
    if (code == ERROR_INVALID_NAME || code == ERROR_INVALID_PARAMETER) {
        std::size_t units = 0;
        for (const auto c : path) {
            if (!c) break;
            if (c == L'/' || c == L'\\' || c == L':') units = 0;
            else if (++units > 255) return Error::name_too_long;
        }
    }
    return win32::error(code);
}
} // namespace

Result<Handle> open(std::string_view path, Access access, Create create, std::uint32_t options) {
    DWORD desired = (options & open_deletable) ? DELETE : 0;
    if (static_cast<int>(access) & static_cast<int>(Access::read)) desired |= GENERIC_READ;
    if (static_cast<int>(access) & static_cast<int>(Access::write))
        desired |= (options & open_append) ? FILE_APPEND_DATA | SYNCHRONIZE : GENERIC_WRITE;
    DWORD disposition = OPEN_EXISTING;
    switch (create) {
    case Create::open_existing: disposition = OPEN_EXISTING; break;
    case Create::create_new: disposition = CREATE_NEW; break;
    case Create::open_or_create: disposition = OPEN_ALWAYS; break;
    case Create::truncate_existing: disposition = TRUNCATE_EXISTING; break;
    case Create::create_or_truncate: disposition = CREATE_ALWAYS; break;
    }
    OwnerOnly owner;
    if ((options & open_owner_only) && !owner.make()) return win32::last_error();
    const DWORD attributes = (options & open_create_read_only) ? FILE_ATTRIBUTE_READONLY : FILE_ATTRIBUTE_NORMAL;
    const auto name = win32::widen(path);
    const auto file = CreateFileW(name.c_str(), desired, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  (options & open_owner_only) ? &owner.attributes : nullptr, disposition,
                                  attributes | FILE_FLAG_BACKUP_SEMANTICS | ((options & open_sequential) ? FILE_FLAG_SEQUENTIAL_SCAN : 0), nullptr);
    if (file == INVALID_HANDLE_VALUE) return open_error(name, GetLastError());
    return win32::wrap(file);
}

Result<Handle> open_null(Access access) {
    DWORD desired = 0;
    if (static_cast<int>(access) & static_cast<int>(Access::read)) desired |= GENERIC_READ;
    if (static_cast<int>(access) & static_cast<int>(Access::write)) desired |= GENERIC_WRITE;
    const auto file = CreateFileW(L"NUL", desired, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return win32::last_error();
    return win32::wrap(file);
}

Result<std::size_t> read_at(Handle file, Bytes buffer, std::uint64_t offset) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD done = 0;
    const auto size = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), std::numeric_limits<DWORD>::max()));
    if (!ReadFile(win32::native(file), buffer.data(), size, &done, &position)) {
        const auto code = GetLastError();
        if (code == ERROR_HANDLE_EOF) return std::size_t{0};
        return win32::error(code);
    }
    return static_cast<std::size_t>(done);
}

Result<std::size_t> write_at(Handle file, ConstBytes data, std::uint64_t offset) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD done = 0;
    const auto size = static_cast<DWORD>(std::min<std::size_t>(data.size(), std::numeric_limits<DWORD>::max()));
    if (!WriteFile(win32::native(file), data.data(), size, &done, &position)) return win32::last_error();
    return static_cast<std::size_t>(done);
}

Result<std::size_t> read(Handle file, Bytes buffer) {
    DWORD done = 0;
    const auto size = static_cast<DWORD>(std::min<std::size_t>(buffer.size(), std::numeric_limits<DWORD>::max()));
    if (!ReadFile(win32::native(file), buffer.data(), size, &done, nullptr)) {
        const auto code = GetLastError();
        if (code == ERROR_HANDLE_EOF || code == ERROR_BROKEN_PIPE) return std::size_t{0};
        return win32::error(code);
    }
    return static_cast<std::size_t>(done);
}

Result<std::size_t> write(Handle file, ConstBytes data) {
    DWORD done = 0;
    const auto size = static_cast<DWORD>(std::min<std::size_t>(data.size(), std::numeric_limits<DWORD>::max()));
    if (!WriteFile(win32::native(file), data.data(), size, &done, nullptr)) return win32::last_error();
    return static_cast<std::size_t>(done);
}

Result<std::size_t> write_append(Handle file, ConstBytes data) {
    if (data.empty()) return write(file, data);
    // These are synchronous file handles. WriteFile interprets both
    // OVERLAPPED offsets set to all ones as a write at EOF and updates
    // the shared file pointer before returning.
    return write_at(file, data, UINT64_MAX);
}

Result<std::uint64_t> size(Handle file) {
    LARGE_INTEGER value{};
    if (!GetFileSizeEx(win32::native(file), &value)) return win32::last_error();
    return static_cast<std::uint64_t>(value.QuadPart);
}

Result<Attributes> attributes(std::string_view path) {
    const auto value = GetFileAttributesW(win32::widen(path).c_str());
    if (value == INVALID_FILE_ATTRIBUTES) {
        const auto code = GetLastError();
        return code == ERROR_PATH_NOT_FOUND || code == ERROR_INVALID_NAME ? Error::not_found : win32::error(code);
    }
    return Attributes{(value & FILE_ATTRIBUTE_DIRECTORY) != 0, (value & FILE_ATTRIBUTE_READONLY) != 0,
                      (value & FILE_ATTRIBUTE_HIDDEN) != 0, (value & FILE_ATTRIBUTE_REPARSE_POINT) != 0};
}

Result<Times> times(std::string_view path) {
    // Backup semantics open directories (and volume roots) too.
    const auto file = CreateFileW(win32::widen(path).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return win32::last_error();
    BY_HANDLE_FILE_INFORMATION details{};
    const auto ok = GetFileInformationByHandle(file, &details);
    const auto error = GetLastError();
    CloseHandle(file);
    if (!ok) return win32::error(error);
    return Times{unix_ns(details.ftCreationTime), unix_ns(details.ftLastWriteTime), unix_ns(details.ftLastAccessTime)};
}

namespace {
// The root of the volume holding `path`, with its trailing separator; empty on failure.
std::wstring volume_root(const std::wstring& path) {
    std::wstring root(MAX_PATH + 1, L'\0');
    if (!GetVolumePathNameW(path.c_str(), root.data(), static_cast<DWORD>(root.size()))) return {};
    root.resize(wcslen(root.c_str()));
    if (!root.empty() && root.back() != L'\\') root += L'\\';   // the volume APIs need the trailing separator
    return root;
}
} // namespace

Result<Volume> volume(std::string_view path) {
    const auto root = volume_root(win32::widen(path));
    if (root.empty()) return win32::last_error();
    Volume result;
    switch (GetDriveTypeW(root.c_str())) {
    case DRIVE_NO_ROOT_DIR: return Error::not_found;
    case DRIVE_FIXED: result.kind = VolumeKind::fixed; break;
    case DRIVE_REMOVABLE: result.kind = VolumeKind::removable; break;
    case DRIVE_CDROM: result.kind = VolumeKind::optical; break;
    case DRIVE_REMOTE: result.kind = VolumeKind::network; break;
    case DRIVE_RAMDISK: result.kind = VolumeKind::ram; break;
    default: result.kind = VolumeKind::unknown; break;
    }
    wchar_t label[MAX_PATH + 1]{}, filesystem[MAX_PATH + 1]{};
    DWORD serial = 0, maximum = 0, flags = 0;
    if (!GetVolumeInformationW(root.c_str(), label, MAX_PATH + 1, &serial, &maximum, &flags, filesystem, MAX_PATH + 1))
        return win32::last_error();
    result.root = win32::narrow(root);
    result.name = win32::narrow(label);
    result.filesystem = win32::narrow(filesystem);
    result.serial = serial;
    result.max_name_length = maximum;
    result.read_only = (flags & FILE_READ_ONLY_VOLUME) != 0;
    wchar_t windows[MAX_PATH + 1]{};
    if (const auto length = GetWindowsDirectoryW(windows, MAX_PATH + 1); length && length <= MAX_PATH)
        result.system = CompareStringOrdinal(volume_root(windows).c_str(), -1, root.c_str(), -1, TRUE) == CSTR_EQUAL;
    ULARGE_INTEGER available{}, total{}, free{};
    if (GetDiskFreeSpaceExW(root.c_str(), &available, &total, &free)) {
        result.total = total.QuadPart;
        result.free = free.QuadPart;
        result.available = available.QuadPart;
    }
    DWORD sectors = 0, bytes = 0, free_clusters = 0, clusters = 0;
    if (GetDiskFreeSpaceW(root.c_str(), &sectors, &bytes, &free_clusters, &clusters)) result.block_size = sectors * bytes;
    return result;
}

Result<std::vector<std::string>> volume_roots() {
    const auto drives = GetLogicalDrives();
    if (!drives) return win32::last_error();
    std::vector<std::string> roots;
    for (unsigned letter = 0; letter < 26; ++letter)
        if (drives & (1U << letter)) roots.push_back(std::string{static_cast<char>('A' + letter), ':', '\\'});
    return roots;
}

Result<std::string> create_temporary(std::string_view prefix) {
    wchar_t directory[MAX_PATH + 1]{}, name[MAX_PATH + 1]{};
    const auto length = GetTempPathW(MAX_PATH + 1, directory);
    if (!length || length > MAX_PATH) return length ? Error::name_too_long : win32::last_error();
    // GetTempFileNameW uses up to three characters of the prefix.
    const auto short_prefix = win32::widen(prefix.substr(0, 3));
    if (!GetTempFileNameW(directory, short_prefix.c_str(), 0, name)) return win32::last_error();
    return win32::narrow(name);
}

Status replace(std::string_view from, std::string_view to) {
    if (!MoveFileExW(win32::widen(from).c_str(), win32::widen(to).c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return win32::last_error();
    return {};
}

Result<Handle> mapped_time_handle(Handle file) {
    // Keep an independent metadata handle so explicitly setting LastWriteTime
    // cannot change the original descriptor's automatic timestamp behavior.
    // ReOpenFile may refuse a delete-pending file. Its existing writable
    // handle still names the right object, even after a replacement by name.
    const auto metadata = ReOpenFile(win32::native(file), FILE_WRITE_ATTRIBUTES,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, 0);
    if (metadata != INVALID_HANDLE_VALUE) return win32::wrap(metadata);
    return host::duplicate(file);
}

Status mark_mapped_write(Handle handle) {
    FILETIME now{};
    GetSystemTimePreciseAsFileTime(&now);
    FILE_BASIC_INFO update{};
    update.LastWriteTime.LowPart = now.dwLowDateTime;
    update.LastWriteTime.HighPart = static_cast<LONG>(now.dwHighDateTime);
    update.ChangeTime = update.LastWriteTime;
    if (!SetFileInformationByHandle(win32::native(handle), FileBasicInfo, &update, sizeof(update)))
        return win32::last_error();
    return {};
}

Result<Handle> open_metadata(std::string_view path) {
    // Backup semantics open directories too.
    const auto file = CreateFileW(win32::widen(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return win32::last_error();
    return win32::wrap(file);
}

Result<Info> info(Handle file) {
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(win32::native(file), FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(win32::native(file), FileStandardInfo, &standard, sizeof(standard)))
        return win32::last_error();
    Info result;
    result.modified_ns = unix_ns(basic.LastWriteTime);
    result.changed_ns = unix_ns(basic.ChangeTime);
    result.size = static_cast<std::uint64_t>(standard.EndOfFile.QuadPart);
    result.links = standard.NumberOfLinks;
    result.mode = basic.FileAttributes;
    result.directory = (basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    result.delete_pending = standard.DeletePending || standard.NumberOfLinks == 0;
    return result;
}

Result<std::string> final_path(Handle file) {
    std::wstring buffer(32768, L'\0');
    const auto length = GetFinalPathNameByHandleW(win32::native(file), buffer.data(), static_cast<DWORD>(buffer.size()), FILE_NAME_NORMALIZED);
    if (!length) return win32::last_error();
    if (length >= buffer.size()) return Error::name_too_long;
    buffer.resize(length);
    return win32::narrow(buffer);
}

Result<std::string> attribute_path(Handle file) {
    // NTFS stream APIs need a name. After POSIX deletion even the handle's
    // last name can point at a replacement, so check the opened file ID.
    auto path = final_path(file);
    if (!path) return path.error();
    const auto opened = open_metadata(*path);
    if (!opened) return opened.error();
    const OwnedHandle current(*opened);
    const auto expected = identity(file), found = identity(current.get());
    if (!expected) return expected.error();
    if (!found) return found.error();
    if (expected->volume != found->volume || expected->id != found->id) return Error::not_found;
    return path;
}

Result<Handle> watch_directory(std::string_view path) {
    const auto watch = FindFirstChangeNotificationW(win32::widen(path).c_str(), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME);
    if (watch == INVALID_HANDLE_VALUE) return win32::last_error();
    return win32::wrap(watch);
}

Result<bool> directory_changed(Handle watch) {
    const auto result = WaitForSingleObject(win32::native(watch), 0);
    if (result == WAIT_TIMEOUT) return false;
    if (result != WAIT_OBJECT_0) return win32::last_error();
    if (!FindNextChangeNotification(win32::native(watch))) return win32::last_error();
    return true;
}

void close_watch(Handle watch) noexcept {
    if (watch) FindCloseChangeNotification(win32::native(watch));
}

namespace {

// ReadDirectoryChangesW over the whole tree, one overlapped read kept
// outstanding between read() calls so no change is lost between them.
class Win32TreeWatch final : public TreeWatch {
public:
    Win32TreeWatch(HANDLE directory, HANDLE completed, HANDLE cancelled)
        : directory_(directory), completed_(completed), cancelled_(cancelled) {
        overlapped_.hEvent = completed_;
    }
    ~Win32TreeWatch() override {
        if (pending_) {
            CancelIoEx(directory_, &overlapped_);
            DWORD bytes{};
            GetOverlappedResult(directory_, &overlapped_, &bytes, TRUE);
        }
        CloseHandle(directory_);
        CloseHandle(completed_);
        CloseHandle(cancelled_);
    }
    Result<std::vector<TreeChange>> read(std::uint32_t timeout_ms, bool& overflow) override {
        overflow = false;
        if (WaitForSingleObject(cancelled_, 0) == WAIT_OBJECT_0) return Error::interrupted;
        if (!pending_) {
            constexpr DWORD filter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_ATTRIBUTES |
                                     FILE_NOTIFY_CHANGE_SIZE | FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION;
            ResetEvent(completed_);
            if (!ReadDirectoryChangesW(directory_, buffer_.data(), static_cast<DWORD>(buffer_.size() * sizeof(DWORD)), TRUE, filter,
                                       nullptr, &overlapped_, nullptr))
                return win32::last_error();
            pending_ = true;
        }
        const std::array<HANDLE, 2> events{completed_, cancelled_};
        const auto waited = WaitForMultipleObjects(2, events.data(), FALSE, timeout_ms);
        if (waited == WAIT_TIMEOUT) return std::vector<TreeChange>{};
        if (waited == WAIT_OBJECT_0 + 1) return Error::interrupted;
        if (waited != WAIT_OBJECT_0) return win32::last_error();
        DWORD bytes{};
        pending_ = false;
        if (!GetOverlappedResult(directory_, &overlapped_, &bytes, FALSE)) {
            const auto code = GetLastError();
            if (code == ERROR_NOTIFY_ENUM_DIR) { overflow = true; return std::vector<TreeChange>{}; }
            return win32::error(code);
        }
        std::vector<TreeChange> changes;
        if (bytes == 0) { overflow = true; return changes; }   // the buffer overflowed: changes were dropped
        const auto* base = reinterpret_cast<const std::uint8_t*>(buffer_.data());
        for (DWORD offset = 0;;) {
            const auto* entry = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + offset);
            TreeChange change;
            switch (entry->Action) {
            case FILE_ACTION_ADDED: change.kind = TreeChange::Kind::created; break;
            case FILE_ACTION_REMOVED: change.kind = TreeChange::Kind::removed; break;
            case FILE_ACTION_RENAMED_OLD_NAME: change.kind = TreeChange::Kind::renamed_from; break;
            case FILE_ACTION_RENAMED_NEW_NAME: change.kind = TreeChange::Kind::renamed_to; break;
            default: change.kind = TreeChange::Kind::modified; break;
            }
            change.path = win32::narrow(std::wstring_view(entry->FileName, entry->FileNameLength / sizeof(WCHAR)));
            std::replace(change.path.begin(), change.path.end(), '\\', '/');
            changes.push_back(std::move(change));
            if (!entry->NextEntryOffset) break;
            offset += entry->NextEntryOffset;
        }
        return changes;
    }
    void cancel() noexcept override { SetEvent(cancelled_); }

private:
    HANDLE directory_, completed_, cancelled_;
    OVERLAPPED overlapped_{};
    bool pending_{};
    std::array<DWORD, 16384> buffer_{};   // 64 KiB, DWORD-aligned as ReadDirectoryChangesW requires
};

} // namespace

Result<std::unique_ptr<TreeWatch>> watch_tree(std::string_view path) {
    const auto directory = CreateFileW(win32::widen(path).c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (directory == INVALID_HANDLE_VALUE) return win32::last_error();
    const auto completed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const auto cancelled = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!completed || !cancelled) {
        const auto failure = win32::last_error();
        if (completed) CloseHandle(completed);
        if (cancelled) CloseHandle(cancelled);
        CloseHandle(directory);
        return failure;
    }
    return std::unique_ptr<TreeWatch>(std::make_unique<Win32TreeWatch>(directory, completed, cancelled));
}

Result<std::uint64_t> seek(Handle file, std::int64_t offset, Whence whence) {
    LARGE_INTEGER distance{}, position{};
    distance.QuadPart = offset;
    const DWORD method = whence == Whence::set ? FILE_BEGIN : whence == Whence::current ? FILE_CURRENT : FILE_END;
    if (!SetFilePointerEx(win32::native(file), distance, &position, method)) {
        const auto code = GetLastError();
        // A negative resulting position: EINVAL, as lseek.
        return code == ERROR_NEGATIVE_SEEK ? Error::invalid_argument : win32::error(code);
    }
    return static_cast<std::uint64_t>(position.QuadPart);
}

Status set_size(Handle file, std::uint64_t size) {
    FILE_END_OF_FILE_INFO end{};
    end.EndOfFile.QuadPart = static_cast<LONGLONG>(size);
    if (!SetFileInformationByHandle(win32::native(file), FileEndOfFileInfo, &end, sizeof(end))) {
        const auto code = GetLastError();
        return code == ERROR_USER_MAPPED_FILE ? Error::busy : win32::error(code);
    }
    return {};
}

Status flush(Handle file) {
    if (!FlushFileBuffers(win32::native(file))) return win32::last_error();
    return {};
}

Status sync_directory(std::string_view path) {
    // FlushFileBuffers needs a handle open for writing; NTFS journals
    // directory metadata, so a directory that cannot be opened that way is
    // still durable.
    const auto directory = CreateFileW(win32::widen(path).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND) return Error::not_found;
        return {};
    }
    const bool flushed = FlushFileBuffers(directory) != 0;
    const auto code = GetLastError();
    CloseHandle(directory);
    if (!flushed && code != ERROR_ACCESS_DENIED && code != ERROR_INVALID_FUNCTION) return Error::io;
    return {};
}

bool is_character_device(Handle file) noexcept { return GetFileType(win32::native(file)) == FILE_TYPE_CHAR; }

Kind kind(Handle file) noexcept {
    switch (GetFileType(win32::native(file))) {
    case FILE_TYPE_DISK: return Kind::file;
    case FILE_TYPE_PIPE: return Kind::pipe;
    case FILE_TYPE_CHAR: return Kind::character;
    default: return Kind::unknown;
    }
}

Status remove_open(Handle file) {
    FILE_DISPOSITION_INFO_EX disposition{FILE_DISPOSITION_FLAG_DELETE | FILE_DISPOSITION_FLAG_POSIX_SEMANTICS};
    if (!SetFileInformationByHandle(win32::native(file), FileDispositionInfoEx, &disposition, sizeof(disposition))) return win32::last_error();
    return {};
}

Status create_directory(std::string_view path, bool owner_only) {
    OwnerOnly owner;
    if (owner_only && !owner.make()) return win32::last_error();
    const auto wide = win32::widen(path);
    if (!CreateDirectoryW(wide.c_str(), owner_only ? &owner.attributes : nullptr)) {
        const DWORD code = GetLastError();
        if (code == ERROR_ACCESS_DENIED && GetFileAttributesW(wide.c_str()) != INVALID_FILE_ATTRIBUTES) {
            return win32::error(ERROR_ALREADY_EXISTS);
        }
        return win32::error(code);
    }
    return {};
}

Status set_read_only(std::string_view path, bool read_only) {
    const auto wide = win32::widen(path);
    const auto attributes = GetFileAttributesW(wide.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return win32::last_error();
    const DWORD changed = read_only ? (attributes | FILE_ATTRIBUTE_READONLY) : (attributes & ~DWORD{FILE_ATTRIBUTE_READONLY});
    if (changed != attributes && !SetFileAttributesW(wide.c_str(), changed ? changed : FILE_ATTRIBUTE_NORMAL)) return win32::last_error();
    return {};
}

Result<Pipe> create_pipe() {
    HANDLE read_end{}, write_end{};
    if (!CreatePipe(&read_end, &write_end, nullptr, 65536)) return win32::last_error();   // a 64 KiB buffer
    return Pipe{win32::wrap(read_end), win32::wrap(write_end)};
}

Result<std::size_t> pipe_available(Handle pipe) {
    DWORD available = 0;
    if (!PeekNamedPipe(win32::native(pipe), nullptr, 0, nullptr, &available, nullptr)) return win32::last_error();
    return static_cast<std::size_t>(available);
}

Result<std::size_t> pipe_space(Handle writer) {
    // FilePipeLocalInformation (MS-FSCC 2.4.38) reports the remaining
    // quota at this end, unlike GetNamedPipeInfo's initial buffer sizes.
    struct PipeLocalInfo {
        ULONG type, configuration, maximum_instances, current_instances;
        ULONG inbound_quota, readable, outbound_quota, writable, state, end;
    } info{};
    using QueryFile = LONG (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, void*, ULONG, ULONG);
    static const auto query = reinterpret_cast<QueryFile>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile")));
    if (!query) return Error::unsupported;
    IO_STATUS_BLOCK io{};
    const auto status = query(win32::native(writer), &io, &info, sizeof(info), 24);
    if (status < 0) {
        using Translate = ULONG (NTAPI*)(LONG);
        static const auto translate = reinterpret_cast<Translate>(
            reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlNtStatusToDosError")));
        return translate ? win32::error(translate(status)) : Error::io;
    }
    if (info.state != 3 /* FILE_PIPE_CONNECTED_STATE */) return Error::broken_pipe;
    return static_cast<std::size_t>(info.writable);
}

Result<std::size_t> try_write_pipe(Handle writer, ConstBytes data, std::size_t atomic_limit) {
    if (data.empty()) return std::size_t{0};
    const auto file = win32::native(writer);
    // A byte-mode PIPE_NOWAIT write can transfer a prefix. Serialize the
    // quota check with the write across inherited handles so two atomic
    // writes cannot both consume the same room. CreatePipe uses a unique
    // name per instance. Providers without FileNameInfo share a fallback.
    alignas(FILE_NAME_INFO) std::array<std::byte, 1024> storage{};
    std::uint64_t key{};
    if (GetFileInformationByHandleEx(file, FileNameInfo, storage.data(), static_cast<DWORD>(storage.size()))) {
        const auto* name = reinterpret_cast<const FILE_NAME_INFO*>(storage.data());
        for (const wchar_t c : std::wstring_view(name->FileName, name->FileNameLength / sizeof(wchar_t)))
            key = (key ^ c) * 1099511628211ULL;
    }
    // Reuse the named mutex handle across repeated non-blocking pipe writes (e.g.
    // byte-at-a-time capacity probes) to avoid CreateMutexW/CloseHandle per call.
    auto pipe_mutex = [](std::uint64_t key) -> std::shared_ptr<void> {
        static std::mutex gate;
        static std::unordered_map<std::uint64_t, std::shared_ptr<void>> cache;
        static std::deque<std::uint64_t> order;
        {
            std::lock_guard lock(gate);
            if (const auto it = cache.find(key); it != cache.end()) return it->second;
        }
        const auto name = L"Local\\AlchemyPipeWrite-" + std::to_wstring(key);
        HANDLE raw = CreateMutexW(nullptr, FALSE, name.c_str());
        if (!raw) return {};
        std::shared_ptr<void> entry(raw, [](void* h) { CloseHandle(static_cast<HANDLE>(h)); });
        std::lock_guard lock(gate);
        if (const auto [it, inserted] = cache.emplace(key, entry); !inserted) return it->second;
        order.push_back(key);
        while (order.size() > 64) {
            cache.erase(order.front());
            order.pop_front();
        }
        return entry;
    }(key);
    if (!pipe_mutex) return win32::last_error();
    const auto acquired = WaitForSingleObject(pipe_mutex.get(), 0);
    if (acquired == WAIT_TIMEOUT) return Error::would_block;
    if (acquired != WAIT_OBJECT_0 && acquired != WAIT_ABANDONED) return win32::last_error();
    struct Unlock { HANDLE handle; ~Unlock() { ReleaseMutex(handle); } } unlock{pipe_mutex.get()};

    const auto space = pipe_space(writer);
    if (!space) return space.error();
    if (!*space || (data.size() <= atomic_limit && data.size() > *space)) return Error::would_block;
    // Holding the per-pipe mutex and capping the write to *space guarantees
    // WriteFile fits in the available buffer without blocking or toggling mode.
    const auto sent = write(writer, data.first(std::min(data.size(), *space)));
    if (sent && !*sent) return Error::would_block;
    return sent;
}

namespace {
// Whether the file's DACL is exactly the protected owner-rights ACL of OwnerOnly.
bool owner_only_acl(HANDLE file) {
    bool result = false;
    PACL acl{};
    PSECURITY_DESCRIPTOR security{};
    if (GetSecurityInfo(file, SE_FILE_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, &acl, nullptr, &security) != ERROR_SUCCESS)
        return false;
    SECURITY_DESCRIPTOR_CONTROL control{};
    DWORD revision{};
    void* entry{};
    if (acl && acl->AceCount == 1 && GetSecurityDescriptorControl(security, &control, &revision) && (control & SE_DACL_PROTECTED) &&
        GetAce(acl, 0, &entry)) {
        const auto* ace = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
        if (ace->Header.AceType == ACCESS_ALLOWED_ACE_TYPE && ace->Header.AceFlags == 0 && ace->Mask == FILE_ALL_ACCESS) {
            const auto sid = const_cast<DWORD*>(&ace->SidStart);
            constexpr SID_IDENTIFIER_AUTHORITY creator{{0, 0, 0, 0, 0, 3}};   // CREATOR OWNER RIGHTS (S-1-3-4)
            result = IsValidSid(sid) && *GetSidSubAuthorityCount(sid) == 1 &&
                     std::memcmp(GetSidIdentifierAuthority(sid), &creator, sizeof(creator)) == 0 && *GetSidSubAuthority(sid, 0) == 4;
        }
    }
    LocalFree(security);
    return result;
}
// A reserved NTFS stream belongs to the file, surviving hard links and
// renames without leaving sidecar names in guest directory listings.
constexpr std::string_view recorded_name = "alchemy.attributes";
RecordedAttributes read_recorded(std::wstring name, const Metadata* expected = nullptr) {
    while (name.size() > 3 && (name.back() == L'/' || name.back() == L'\\')) name.pop_back();
    name += L":alchemy.attributes";
    const auto stream = CreateFileW(name.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (stream == INVALID_HANDLE_VALUE) return {};
    const OwnedHandle owned(win32::wrap(stream));
    if (expected) {
        BY_HANDLE_FILE_INFORMATION info{};
        if (!GetFileInformationByHandle(stream, &info) || info.dwVolumeSerialNumber != expected->device ||
            ((static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow) != expected->inode) return {};
    }
    std::array<std::uint8_t, 8> bytes{};
    DWORD read{};
    const auto ok = ReadFile(stream, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr);
    if (!ok || read != bytes.size() || std::memcmp(bytes.data(), "ALC\x01", 4)) return {};
    RecordedAttributes attributes;
    if (bytes[4] & 1) attributes.permissions = (bytes[5] | (bytes[6] << 8)) & 0777U;
    attributes.no_dump = (bytes[4] & 2) != 0;
    attributes.immutable_directory = (bytes[4] & 4) != 0;
    return attributes;
}

Result<Metadata> describe(HANDLE file, bool symlinks) {
    BY_HANDLE_FILE_INFORMATION information{};
    FILE_BASIC_INFO basic{};
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandle(file, &information) || !GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic)) ||
        !GetFileInformationByHandleEx(file, FileStandardInfo, &standard, sizeof(standard)))
        return win32::last_error();
    Metadata result;
    if (symlinks && (information.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        FILE_ATTRIBUTE_TAG_INFO tag{};
        if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &tag, sizeof(tag))) return win32::last_error();
        result.symlink = tag.ReparseTag == IO_REPARSE_TAG_SYMLINK || tag.ReparseTag == IO_REPARSE_TAG_MOUNT_POINT;
    }
    result.device = information.dwVolumeSerialNumber;
    result.inode = (static_cast<std::uint64_t>(information.nFileIndexHigh) << 32) | information.nFileIndexLow;
    result.size = static_cast<std::uint64_t>(standard.EndOfFile.QuadPart);
    result.allocated = static_cast<std::uint64_t>(standard.AllocationSize.QuadPart);
    result.links = information.nNumberOfLinks;
    result.mode = information.dwFileAttributes;
    result.directory = (information.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    result.read_only = (information.dwFileAttributes & FILE_ATTRIBUTE_READONLY) != 0;
    result.hidden = (information.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) != 0;
    result.owner_only = owner_only_acl(file);
    result.accessed_ns = unix_ns(basic.LastAccessTime);
    result.modified_ns = unix_ns(basic.LastWriteTime);
    result.changed_ns = unix_ns(basic.ChangeTime);
    result.created_ns = unix_ns(basic.CreationTime);
    return result;
}
} // namespace

Result<Metadata> metadata(std::string_view path, bool follow) {
    auto name = win32::widen(path);
    const auto file = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES | READ_CONTROL, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT), nullptr);
    if (file == INVALID_HANDLE_VALUE) return open_error(name, GetLastError());
    auto result = describe(file, !follow);
    CloseHandle(file);
    if (result && !result->symlink) result->recorded = read_recorded(std::move(name));
    return result;
}

Result<Metadata> metadata(Handle file) {
    const auto handle = win32::native(file);
    auto result = describe(handle, false);
    if (!result) return result;
    std::wstring name(512, L'\0');
    auto length = GetFinalPathNameByHandleW(handle, name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_DOS);
    if (length >= name.size()) {
        name.resize(length + 1);
        length = GetFinalPathNameByHandleW(handle, name.data(), static_cast<DWORD>(name.size()), VOLUME_NAME_DOS);
    }
    if (length && length < name.size()) {
        name.resize(length);
        result->recorded = read_recorded(std::move(name), &*result);
    }
    return result;
}

RecordedAttributes recorded_attributes(std::string_view path) { return read_recorded(win32::widen(path)); }

Status set_recorded_attributes(std::string_view path, const RecordedAttributes& attributes, bool follow) {
    while (path.size() > 3 && (path.back() == '/' || path.back() == '\\')) path.remove_suffix(1);
    const auto info = GetFileAttributesW(win32::widen(path).c_str());
    if (info == INVALID_FILE_ATTRIBUTES) return win32::last_error();
    // Opening a stream on a reparse point would modify the target instead.
    if (!follow && (info & FILE_ATTRIBUTE_REPARSE_POINT)) return Error::unsupported;
    const auto mode = attributes.permissions.value_or(0);
    const std::array<std::uint8_t, 8> bytes{'A', 'L', 'C', 1,
        static_cast<std::uint8_t>((attributes.permissions ? 1 : 0) | (attributes.no_dump ? 2 : 0) |
                                  (attributes.immutable_directory ? 4 : 0)),
        static_cast<std::uint8_t>(mode), static_cast<std::uint8_t>(mode >> 8), 0};
    const auto written = set_attribute(path, recorded_name, std::as_bytes(std::span(bytes)));
    if (!written && written.error() == Error::invalid_argument) return Error::unsupported;
    return written;
}

Result<std::string> path_of(std::uint64_t device, std::uint64_t inode) {
    // The drive whose volume serial number is `device`, then the file by its 64-bit file index there.
    const auto drives = GetLogicalDrives();
    for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
        if (!(drives & (1UL << (letter - L'A')))) continue;
        const std::wstring root{letter, L':', L'\\'};
        DWORD serial{};
        if (!GetVolumeInformationW(root.c_str(), nullptr, 0, &serial, nullptr, nullptr, nullptr, 0) || serial != device) continue;
        const auto volume = CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (volume == INVALID_HANDLE_VALUE) return win32::last_error();
        FILE_ID_DESCRIPTOR id{};
        id.dwSize = sizeof(id);
        id.Type = FileIdType;
        id.FileId.QuadPart = static_cast<LONGLONG>(inode);
        const auto file = OpenFileById(volume, &id, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, FILE_FLAG_BACKUP_SEMANTICS);
        CloseHandle(volume);
        if (file == INVALID_HANDLE_VALUE) {
            const auto error = GetLastError();
            return error == ERROR_INVALID_PARAMETER ? Error::not_found : win32::error(error);
        }
        std::wstring path(1024, L'\0');
        auto length = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        if (length >= path.size()) {
            path.resize(length + 1);
            length = GetFinalPathNameByHandleW(file, path.data(), static_cast<DWORD>(path.size()), FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        }
        const auto failure = length ? 0 : GetLastError();
        CloseHandle(file);
        if (!length || length >= path.size()) return failure ? win32::error(failure) : Error::io;
        path.resize(length);
        if (path.starts_with(L"\\\\?\\UNC\\")) path = L"\\\\" + path.substr(8);
        else if (path.starts_with(L"\\\\?\\")) path = path.substr(4);
        return win32::narrow(path);
    }
    return Error::not_found;
}

Result<Identity> identity(Handle file) {
    FILE_ID_INFO information{};
    if (!GetFileInformationByHandleEx(win32::native(file), FileIdInfo, &information, sizeof(information))) return win32::last_error();
    Identity result;
    result.volume = information.VolumeSerialNumber;
    std::memcpy(result.id.data(), information.FileId.Identifier, result.id.size());
    return result;
}

Status lock(Handle file, std::uint64_t offset, std::uint64_t length, bool exclusive) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    if (!LockFileEx(win32::native(file), LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0), 0,
                    static_cast<DWORD>(length), static_cast<DWORD>(length >> 32), &position)) {
        const auto code = GetLastError();
        return code == ERROR_LOCK_VIOLATION ? Error::would_block : win32::error(code);
    }
    return {};
}

Status unlock(Handle file, std::uint64_t offset, std::uint64_t length) {
    OVERLAPPED position{};
    position.Offset = static_cast<DWORD>(offset);
    position.OffsetHigh = static_cast<DWORD>(offset >> 32);
    if (!UnlockFileEx(win32::native(file), 0, static_cast<DWORD>(length), static_cast<DWORD>(length >> 32), &position)) return win32::last_error();
    return {};
}

namespace {
Status set_native_times(HANDLE file, std::optional<std::int64_t> accessed_ns, std::optional<std::int64_t> modified_ns,
                        std::optional<std::int64_t> created_ns = std::nullopt) {
    const auto convert = [](std::int64_t value, FILETIME& out) {
        const auto hundreds = value / 100 - (value % 100 < 0);
        if (hundreds < INT64_MIN / 100) return false;
        const auto ticks = static_cast<std::uint64_t>(hundreds + unix_epoch_ticks);
        out = FILETIME{static_cast<DWORD>(ticks), static_cast<DWORD>(ticks >> 32)};
        return true;
    };
    FILETIME accessed{}, modified{}, created{};
    if ((accessed_ns && !convert(*accessed_ns, accessed)) || (modified_ns && !convert(*modified_ns, modified)) ||
        (created_ns && !convert(*created_ns, created))) return Error::invalid_argument;
    if (!SetFileTime(file, created_ns ? &created : nullptr, accessed_ns ? &accessed : nullptr,
                     modified_ns ? &modified : nullptr)) return win32::last_error();
    return {};
}

Status set_path_times(std::string_view path, std::optional<std::int64_t> accessed_ns, std::optional<std::int64_t> modified_ns, bool follow,
                      std::optional<std::int64_t> created_ns = std::nullopt) {
    // FILE_FLAG_OPEN_REPARSE_POINT opens a symbolic link itself.
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    const auto file = CreateFileW(win32::widen(path).c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, flags, nullptr);
    if (file == INVALID_HANDLE_VALUE) return win32::last_error();
    const auto result = set_native_times(file, accessed_ns, modified_ns, created_ns);
    CloseHandle(file);
    return result;
}
} // namespace

Status set_times(std::string_view path, std::optional<std::int64_t> accessed_ns, std::optional<std::int64_t> modified_ns) {
    return set_path_times(path, accessed_ns, modified_ns, true);
}

Status set_times(Handle file, std::optional<std::int64_t> accessed_ns, std::optional<std::int64_t> modified_ns) {
    const auto original = win32::native(file);
    auto result = set_native_times(original, accessed_ns, modified_ns);
    if (result || result.error() != Error::access_denied) return result;
    // A read-only descriptor may lack FILE_WRITE_ATTRIBUTES even when the
    // current user can update attributes. Reopen the same object by handle.
    const auto attributes = ReOpenFile(original, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       FILE_FLAG_BACKUP_SEMANTICS);
    if (attributes == INVALID_HANDLE_VALUE) return win32::last_error();
    result = set_native_times(attributes, accessed_ns, modified_ns);
    CloseHandle(attributes);
    return result;
}

Status set_link_times(std::string_view path, std::optional<std::int64_t> accessed_ns, std::optional<std::int64_t> modified_ns) {
    return set_path_times(path, accessed_ns, modified_ns, false);
}

Status set_creation_time(std::string_view path, std::int64_t created_ns, bool follow) {
    return set_path_times(path, std::nullopt, std::nullopt, follow, created_ns);
}

Status set_hidden(std::string_view path, bool hidden, bool follow) {
    // Through a handle, so that a symbolic link itself can be reached (FILE_FLAG_OPEN_REPARSE_POINT).
    const DWORD flags = FILE_FLAG_BACKUP_SEMANTICS | (follow ? 0 : FILE_FLAG_OPEN_REPARSE_POINT);
    const auto file = CreateFileW(win32::widen(path).c_str(), FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, flags, nullptr);
    if (file == INVALID_HANDLE_VALUE) return win32::last_error();
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{file};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic))) return win32::last_error();
    const DWORD changed = hidden ? (basic.FileAttributes | FILE_ATTRIBUTE_HIDDEN) : (basic.FileAttributes & ~DWORD{FILE_ATTRIBUTE_HIDDEN});
    if (changed == basic.FileAttributes) return {};
    // Zero times leave them as they are; no attribute at all is FILE_ATTRIBUTE_NORMAL.
    FILE_BASIC_INFO update{};
    update.FileAttributes = changed ? changed : FILE_ATTRIBUTE_NORMAL;
    if (!SetFileInformationByHandle(file, FileBasicInfo, &update, sizeof(update))) return win32::last_error();
    return {};
}

Status rename(std::string_view from, std::string_view to, bool replace) {
    const auto source = win32::widen(from), target = win32::widen(to);
    if (replace) {
        // POSIX semantics: the name is replaced even while the old file is
        // open elsewhere (with FILE_SHARE_DELETE, as every Alchemy open is),
        // as rename(2) does; MoveFileEx refuses that with access denied.
        const auto file = CreateFileW(source.c_str(), DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            // The full target path in its verbatim form (\\?\C:\...), as the call needs.
            std::wstring name(GetFullPathNameW(target.c_str(), 0, nullptr, nullptr), L'\0');
            if (!name.empty()) name.resize(GetFullPathNameW(target.c_str(), static_cast<DWORD>(name.size()), name.data(), nullptr));
            if (name.empty()) name = target;
            if (name.size() > 2 && name[1] == L':') name = LR"(\\?\)" + name;
            std::vector<std::byte> buffer(sizeof(FILE_RENAME_INFO) + name.size() * sizeof(wchar_t));
            auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
            info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            info->RootDirectory = nullptr;
            info->FileNameLength = static_cast<DWORD>(name.size() * sizeof(wchar_t));
            std::memcpy(info->FileName, name.data(), name.size() * sizeof(wchar_t));
            const bool renamed = SetFileInformationByHandle(file, FileRenameInfoEx, info, static_cast<DWORD>(buffer.size())) != 0;
            const auto code = GetLastError();
            CloseHandle(file);
            if (renamed) return {};
            // A file system or host without POSIX renames (FAT, older Windows), or
            // a case-colliding overwrite where NTFS POSIX semantics rejects a
            // different-cased existing entry with ERROR_ALREADY_EXISTS, falls back.
            if (code != ERROR_INVALID_PARAMETER && code != ERROR_NOT_SUPPORTED && code != ERROR_INVALID_FUNCTION &&
                code != ERROR_ACCESS_DENIED && code != ERROR_ALREADY_EXISTS)
                return win32::error(code);
        }
    }
    if (!MoveFileExW(source.c_str(), target.c_str(), replace ? MOVEFILE_REPLACE_EXISTING : 0)) return win32::last_error();
    return {};
}

Status access(std::string_view path, bool write) {
    const auto name = win32::widen(path);
    auto attributes = GetFileAttributesW(name.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return win32::last_error();
    if (attributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        // GetFileAttributesW describes the link itself, even when it dangles.
        // Open its target for attributes only, including directory targets.
        const auto target = CreateFileW(name.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
        if (target == INVALID_HANDLE_VALUE) return win32::last_error();
        FILE_BASIC_INFO basic{};
        if (!GetFileInformationByHandleEx(target, FileBasicInfo, &basic, sizeof(basic))) {
            const auto error = win32::last_error();
            CloseHandle(target);
            return error;
        }
        CloseHandle(target);
        attributes = basic.FileAttributes;
    }
    if (write && (attributes & FILE_ATTRIBUTE_READONLY)) return Error::access_denied;
    return {};
}

bool is_console(Handle file) noexcept {
    DWORD mode = 0;
    return GetConsoleMode(win32::native(file), &mode) != 0;
}

Result<ConsoleInputMode> console_input_mode(Handle input) {
    DWORD mode = 0;
    if (!GetConsoleMode(win32::native(input), &mode)) return win32::last_error();
    return ConsoleInputMode{(mode & ENABLE_LINE_INPUT) != 0, (mode & ENABLE_ECHO_INPUT) != 0, (mode & ENABLE_PROCESSED_INPUT) != 0,
                            (mode & ENABLE_VIRTUAL_TERMINAL_INPUT) != 0};
}

Status set_console_input_mode(Handle input, const ConsoleInputMode& value) {
    DWORD mode = 0;
    if (!GetConsoleMode(win32::native(input), &mode)) return win32::last_error();
    mode &= ~static_cast<DWORD>(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT | ENABLE_VIRTUAL_TERMINAL_INPUT);
    if (value.line) mode |= ENABLE_LINE_INPUT;
    if (value.line && value.echo) mode |= ENABLE_ECHO_INPUT;   // the console echoes only in line mode
    if (value.signals) mode |= ENABLE_PROCESSED_INPUT;
    if (value.escape_sequences) mode |= ENABLE_VIRTUAL_TERMINAL_INPUT;
    if (!SetConsoleMode(win32::native(input), mode)) return win32::last_error();
    return {};
}

Status enable_console_escape_sequences(Handle output) {
    DWORD mode = 0;
    if (!GetConsoleMode(win32::native(output), &mode)) return win32::last_error();
    if (!SetConsoleMode(win32::native(output), mode | ENABLE_PROCESSED_OUTPUT | ENABLE_VIRTUAL_TERMINAL_PROCESSING)) return win32::last_error();
    return {};
}

Status flush_console_input(Handle input) {
    if (!FlushConsoleInputBuffer(win32::native(input))) return win32::last_error();
    return {};
}

namespace {
// An attribute is the alternate data stream "file:name". A ':' in a name
// (com.apple.metadata:...) is stored as U+F03A, the private-use mapping WSL
// and Cygwin use for characters NTFS names cannot hold.
std::wstring attribute_stream(std::string_view path, std::string_view name) {
    auto stream = win32::widen(name);
    std::replace(stream.begin(), stream.end(), L':', L'\xf03a');
    return win32::widen(path) + L":" + stream;
}
Error attribute_error(DWORD code) { return code == ERROR_FILE_NOT_FOUND || code == ERROR_PATH_NOT_FOUND ? Error::not_found : win32::error(code); }
} // namespace

Result<std::vector<std::byte>> get_attribute(std::string_view path, std::string_view name) {
    const auto stream = CreateFileW(attribute_stream(path, name).c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (stream == INVALID_HANDLE_VALUE) return attribute_error(GetLastError());
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{stream};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(stream, &size)) return win32::last_error();
    if (size.QuadPart > 0x7fffffffLL) return Error::out_of_range;
    std::vector<std::byte> value(static_cast<std::size_t>(size.QuadPart));
    DWORD read = 0;
    if (!value.empty() && (!ReadFile(stream, value.data(), static_cast<DWORD>(value.size()), &read, nullptr) || read != value.size())) return Error::io;
    return value;
}

Result<bool> has_attribute(std::string_view path, std::string_view name) {
    if (GetFileAttributesW(attribute_stream(path, name).c_str()) != INVALID_FILE_ATTRIBUTES) return true;
    const auto error = attribute_error(GetLastError());
    if (error == Error::not_found) return false;
    return error;
}

Status set_attribute(std::string_view path, std::string_view name, ConstBytes value) {
    if (value.size() > 0x7fffffffU) return Error::out_of_range;
    const auto stream = CreateFileW(attribute_stream(path, name).c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, CREATE_ALWAYS, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (stream == INVALID_HANDLE_VALUE) return win32::last_error();
    struct Close { HANDLE handle; ~Close() { CloseHandle(handle); } } close{stream};
    // An extended attribute is not the file's data: writing it must not move the file's modification or access
    // time (all-ones FILETIMEs stop NTFS from updating them for this handle).
    FILETIME keep{0xFFFFFFFFU, 0xFFFFFFFFU};
    static_cast<void>(SetFileTime(stream, nullptr, &keep, &keep));
    DWORD written = 0;
    if (!value.empty() && (!WriteFile(stream, value.data(), static_cast<DWORD>(value.size()), &written, nullptr) || written != value.size()))
        return win32::last_error();
    return {};
}

Status remove_attribute(std::string_view path, std::string_view name) {
    if (!DeleteFileW(attribute_stream(path, name).c_str())) return attribute_error(GetLastError());
    return {};
}

Result<std::vector<std::string>> list_attributes(std::string_view path) {
    std::vector<std::string> names;
    WIN32_FIND_STREAM_DATA data{};
    const auto search = FindFirstStreamW(win32::widen(path).c_str(), FindStreamInfoStandard, &data, 0);
    if (search == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        if (code == ERROR_HANDLE_EOF) return names;   // no streams at all (a directory)
        return attribute_error(code);
    }
    do {
        // ":name:$DATA"; the unnamed data stream is the file itself, not an attribute.
        std::wstring stream = data.cStreamName;
        if (stream.size() < 8 || stream.compare(stream.size() - 6, 6, L":$DATA") != 0) continue;
        auto name = stream.substr(1, stream.size() - 7);
        if (name.empty() || CompareStringOrdinal(name.c_str(), -1, L"alchemy.attributes", -1, TRUE) == CSTR_EQUAL) continue;
        std::replace(name.begin(), name.end(), L'\xf03a', L':');
        names.push_back(win32::narrow(name));
    } while (FindNextStreamW(search, &data));
    FindClose(search);
    return names;
}

Status create_symbolic_link(std::string_view link, std::string_view target, bool directory) {
    auto text = win32::widen(target);
    std::replace(text.begin(), text.end(), L'/', L'\\');
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (directory) flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    if (!CreateSymbolicLinkW(win32::widen(link).c_str(), text.c_str(), flags)) return win32::last_error();
    return {};
}

Status create_junction(std::string_view link, std::string_view absolute_target) {
    // One separator between components (the reparse data names an NT path,
    // which does not collapse doubled separators the way CreateFile does).
    auto absolute = std::filesystem::path(win32::widen(absolute_target)).lexically_normal().make_preferred().wstring();
    if (absolute.starts_with(L"\\\\?\\")) absolute.erase(0, 4);
    if (absolute.size() < 3 || absolute[1] != L':') return Error::invalid_argument;
    const auto substitute = L"\\??\\" + absolute;
    const auto substitute_bytes = substitute.size() * sizeof(wchar_t);
    const auto print_bytes = absolute.size() * sizeof(wchar_t);
    const auto path_bytes = substitute_bytes + sizeof(wchar_t) + print_bytes + sizeof(wchar_t);
    const auto data_length = 8 + path_bytes;   // four USHORT offsets/lengths, then the names
    if (data_length > MAXIMUM_REPARSE_DATA_BUFFER_SIZE - 8) return Error::name_too_long;
    std::vector<unsigned char> buffer(8 + data_length, 0);
    const auto put16 = [&](std::size_t offset, std::size_t value) {
        const auto narrow = static_cast<unsigned short>(value);
        std::memcpy(buffer.data() + offset, &narrow, sizeof(narrow));
    };
    const DWORD tag = IO_REPARSE_TAG_MOUNT_POINT;
    std::memcpy(buffer.data(), &tag, sizeof(tag));
    put16(4, data_length);
    put16(8, 0);                                         // SubstituteNameOffset
    put16(10, substitute_bytes);                         // SubstituteNameLength
    put16(12, substitute_bytes + sizeof(wchar_t));       // PrintNameOffset
    put16(14, print_bytes);                              // PrintNameLength
    std::memcpy(buffer.data() + 16, substitute.data(), substitute_bytes);
    std::memcpy(buffer.data() + 16 + substitute_bytes + sizeof(wchar_t), absolute.data(), print_bytes);
    const auto wide_link = win32::widen(link);
    if (!CreateDirectoryW(wide_link.c_str(), nullptr)) return win32::last_error();
    const auto handle = CreateFileW(wide_link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        const auto code = GetLastError();
        RemoveDirectoryW(wide_link.c_str());
        return win32::error(code);
    }
    DWORD returned = 0;
    const auto ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, buffer.data(), static_cast<DWORD>(buffer.size()), nullptr, 0, &returned, nullptr);
    const auto code = GetLastError();
    CloseHandle(handle);
    if (!ok) {
        RemoveDirectoryW(wide_link.c_str());
        return win32::error(code);
    }
    return {};
}

Status create_hard_link(std::string_view link, std::string_view target) {
    if (!CreateHardLinkW(win32::widen(link).c_str(), win32::widen(target).c_str(), nullptr)) return win32::last_error();
    return {};
}

namespace {
Status remove_tree_wide(const std::wstring& path) {
    const auto attributes = GetFileAttributesW(path.c_str());
    if (attributes == INVALID_FILE_ATTRIBUTES) return {};
    if (attributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), attributes & ~DWORD{FILE_ATTRIBUTE_READONLY});
    if (attributes & FILE_ATTRIBUTE_DIRECTORY) {
        // A link or junction is removed itself, never followed.
        if (!(attributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
            std::vector<std::wstring> children;
            WIN32_FIND_DATAW entry{};
            const auto search = FindFirstFileW((path + L"\\*").c_str(), &entry);
            if (search != INVALID_HANDLE_VALUE) {
                do {
                    const std::wstring_view name(entry.cFileName);
                    if (name != L"." && name != L"..") children.push_back(path + L"\\" + entry.cFileName);
                } while (FindNextFileW(search, &entry));
                FindClose(search);
            }
            for (const auto& child : children)
                if (const auto removed = remove_tree_wide(child); !removed) return removed;
        }
        if (!RemoveDirectoryW(path.c_str())) return win32::last_error();
    } else if (!DeleteFileW(path.c_str())) {
        return win32::last_error();
    }
    return {};
}
} // namespace

Status remove_tree(std::string_view path) {
    auto wide = win32::widen(path);
    std::replace(wide.begin(), wide.end(), L'/', L'\\');
    while (wide.size() > 3 && wide.back() == L'\\') wide.pop_back();
    return remove_tree_wide(wide);
}

Error error(const std::error_code& code) noexcept {
    if (!code) return Error::none;
    if (code.category() == std::system_category()) return win32::error(static_cast<DWORD>(code.value()));
    switch (code.default_error_condition().value()) {
    case EPERM: return Error::permission;
    case ENOENT: return Error::not_found;
    case EACCES: return Error::access_denied;
    case EBADF: return Error::bad_handle;
    case ENOMEM: return Error::no_memory;
    case EEXIST: return Error::exists;
    case ENOTDIR: return Error::not_directory;
    case EISDIR: return Error::is_directory;
    case EINVAL: return Error::invalid_argument;
    case EMFILE: return Error::too_many_open;
    case ENOSPC: return Error::no_space;
    case ERANGE: return Error::out_of_range;
    case ENOTEMPTY: return Error::not_empty;
    case EPIPE: return Error::broken_pipe;
    case ENAMETOOLONG: return Error::name_too_long;
    case EXDEV: return Error::cross_device;
    default: return Error::other;
    }
}

} // namespace alchemy::host::files
