#include "alchemy/alchemy_root.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/object_store.hpp"
#include "alchemy/process.hpp"
#include "alchemy/path.hpp"
#include "alchemy/released_ranges.hpp"

#include <array>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

constexpr std::string_view system_library = "/usr/lib/libSystem.B.dylib";
void require(bool value, std::string_view description) {
    if (!value) throw std::runtime_error(std::string(description));
}
void put(transmute::GuestMemory& memory, std::uint64_t address, std::string_view value) {
    memory.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
    memory.write8(address + value.size(), 0);
}
std::string get(const transmute::GuestMemory& memory, std::uint64_t address) {
    const auto bytes = memory.read_string(address, 1, 4096);
    return std::string(bytes.begin(), bytes.end());
}
std::string utf8(const std::filesystem::path& path) {
    const auto value = path.u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}
struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    std::string output;
    alchemy::ProcessContext context{engine, [this](unsigned descriptor, auto bytes) {
        require(descriptor == 1 || descriptor == 2, "wrong output descriptor");
        output.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        return alchemy::OutputResult{bytes.size(), 0};
    }};
    alchemy::DarwinServices services{context};
    Fixture() { context.working_directory = std::filesystem::current_path(); }
    std::uint64_t call(std::string_view name, std::initializer_list<std::uint64_t> args) {
        const auto symbol = context.resolve(system_library, name);
        require(symbol.has_value(), "required service symbol missing");
        return engine.invoke_callback(symbol->address, std::span(args.begin(), args.size()));
    }
    std::uint64_t string(std::string_view value) { const auto address = context.allocate_guest(value.size() + 1); put(engine, address, value); return address; }
    void slot(unsigned index, std::uint64_t value) { engine.write64(((engine.state().sp - 256) & ~15ULL) + index * 8, value); }
};

void variant_profiles() {
    namespace fs = std::filesystem;
    const auto base = fs::temp_directory_path() /
        ("alchemy-variant-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup {
        fs::path path;
        ~Cleanup() { alchemy::clear_alchemy_root(); std::error_code error; fs::remove_all(path, error); }
    } cleanup{base};
    const auto probe = [&](const char* name, const char* overrides, unsigned disabled) {
        const auto root = alchemy::create_alchemy_root(base / name);
        const auto config = root / "var" / "db" / "ConfigurationProfiles" / "Settings";
        fs::create_directories(config);
        std::ofstream(config / "com.apple.InternalDiagnostics.plist", std::ios::binary)
            << "<plist version=\"1.0\"><dict><key>AppleInternal</key><true/></dict></plist>";
        const auto file = root / "var" / "db" / "os_variant_override";
        std::ofstream(file, std::ios::binary) << overrides;
        alchemy::configure_alchemy_root(root);
        Fixture f;
        const auto status = f.context.allocate_guest(8), length = f.context.allocate_guest(8);
        f.engine.write64(length, 8);
        require(!f.call("_sysctlbyname", {f.string("kern.osvariant_status"), status, length, 0, 0}) &&
                ((f.engine.read64(status) >> 6) & 3) == 3 && ((f.engine.read64(status) >> 32) & 15) == disabled,
                "variant status lost the raw diagnostics profile or override mask");
        const auto active = !(disabled & 2);
        require(f.call("_os_variant_has_internal_diagnostics", {0}) == active &&
                !f.call("_os_variant_has_internal_content", {0}), "profile granted unrelated internal content");
        std::ofstream(file, std::ios::binary) << (active ? "diagnostics" : "ui");
        require(f.call("_os_variant_check", {0, f.string("hasinternaldiagnostics")}) == active,
                "guest variant changed after the boot profile was cached");
        const auto description = f.call("_os_variant_copy_description", {0});
        require(description && get(f.engine, description) == (active ? "HasFullLogging HasInternalDiagnostics" : "HasFullLogging"),
                "incorrect guest variant description");
        f.call("_free", {description});
    };
    probe("diagnostics", "content,ui\n", 5);
    probe("overridden", "diagnostics\nsecurity", 10);
    probe("disabled", "", 15);
}

void provider_registration() {
    using Context = alchemy::ProcessContext;
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    Context context{engine, [](auto, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; }};
    const std::string symbol = "_provider_test_long_callback_name";
    const auto address = context.install_function(symbol, [](auto& state, auto&) { state.x[0] += 7; });
    for (const auto* alias : {"/usr/lib/libSystem.dylib", "/usr/lib/system/libsystem_c.dylib",
                              "/usr/lib/system/libsystem_m.dylib", "/usr/lib/system/libdispatch.dylib"}) {
        const auto bound = context.resolve(alias, symbol);
        require(bound && bound->address == address, "libSystem alias did not bind the installed callback");
    }
    require(!context.resolve("/usr/lib/system/libsystem_x.dylib", symbol), "same-length library mistaken for an alias");
    require(context.export_name(address) == symbol + " (" + std::string(system_library) + ")", "export key lost original names");
    struct Guard final : alchemy::ForkChildGuard {
        std::string library, name;
        void check_call(std::string_view lib, std::string_view sym) override { library = lib; name = sym; }
    } guard;
    // The guard must still own its names after the original export is replaced.
    context.install_export(std::string(system_library), symbol, {123, alchemy::ExportKind::data});
    {
        struct Restore {
            alchemy::ForkChildGuard* previous = Context::fork_child_guard();
            ~Restore() { Context::fork_child_guard() = previous; }
        } restore;
        Context::fork_child_guard() = &guard;
        require(engine.invoke_callback(address, 5) == 12 && guard.library == system_library && guard.name == symbol,
                "callback no longer supplies its original fork guard identity");
    }
    // A reentrant replacement takes effect on the next lookup. This lookup
    // must finish with its own immutable rule snapshot.
    Context::add_provider_override([](std::string_view library) {
        if (library != "@rpath/test-old.dylib") return false;
        Context::add_provider_override([](std::string_view request) { return request == "@rpath/test-new.dylib"; },
                                       "/usr/lib/test-override.dylib");
        return true;
    }, "/usr/lib/test-override.dylib");
    require(Context::provider_override("@rpath/test-old.dylib") == "/usr/lib/test-override.dylib" &&
            Context::provider_override("@rpath/test-old.dylib").empty() &&
            Context::provider_override("@rpath/test-new.dylib") == "/usr/lib/test-override.dylib",
            "provider matcher replacement changed an active lookup or lost a later lookup");
}

void memory_and_format() {
    Fixture f;
    const auto memory = f.call("_calloc", {8, 8});
    for (unsigned at = 0; at < 64; ++at) require(static_cast<transmute::GuestMemory&>(f.engine).read8(memory + at) == 0, "calloc failed to zero");
    f.engine.write64(memory, 0x1020304050607080ULL);
    const auto enlarged = f.call("_realloc", {memory, 128});
    require(f.engine.read64(enlarged) == 0x1020304050607080ULL, "realloc lost prefix");
    require(!f.engine.query_region(memory), "realloc did not release old storage");
    const auto cell = f.context.allocate_guest(8);
    require(f.call("_posix_memalign", {cell, 256, 64}) == 0 && f.engine.read64(cell) % 256 == 0, "aligned allocation failed");
    const auto aligned = f.engine.read64(cell);
    require(f.call("_posix_memalign", {cell, 3, 64}) == 22 && f.engine.read64(cell) == aligned, "invalid alignment changed result");
    require(f.call("_calloc", {UINT64_MAX, 2}) == 0, "calloc overflow accepted");
    const auto errno_address = f.call("___error", {});
    require(f.engine.read32(errno_address) == 12, "calloc errno wrong");
    const auto message = f.string("%s:%04d:%lx:%.2f:%%");
    f.slot(0, f.string("guest")); f.slot(1, 27); f.slot(2, 0xabc); f.slot(3, std::bit_cast<std::uint64_t>(1.25));
    const auto destination = f.context.allocate_guest(128);
    require(f.call("_snprintf", {destination, 128, message}) == 21, "snprintf return wrong");
    require(get(f.engine, destination) == "guest:0027:abc:1.25:%", "format slots/numeric types wrong");
    f.slot(0, 12345);
    require(f.call("_snprintf", {destination, 3, f.string("%d")}) == 5 && get(f.engine, destination) == "12", "snprintf truncation wrong");
    bool rejected = false;
    try { static_cast<void>(f.call("_printf", {f.string("before %q")})); }
    catch (const std::runtime_error& error) { rejected = std::string_view(error.what()).find("unsupported") != std::string_view::npos; }
    require(rejected && f.output.empty(), "unsupported format produced output");
    static_cast<void>(f.call("_free", {enlarged})); static_cast<void>(f.call("_free", {aligned}));
    require(!f.engine.query_region(enlarged), "free left memory accessible");
}

void printf_limits_and_callbacks() {
    Fixture f;
    transmute::GuestMemory& memory = f.engine;
    const auto destination = f.context.allocate_guest(128);
    const auto count = f.context.allocate_guest(8);
    const auto error = f.call("___error", {});
    const auto out = memory.read64(f.context.resolve(system_library, "___stdoutp")->address);
    constexpr std::size_t length = 1024 * 1024 + 17;
    const auto large = f.context.allocate_guest(length + 1);
    memory.fill_bytes(large, 'x', length);
    memory.write8(large + length, 0);
    f.slot(0, large); f.slot(1, large);
    memory.fill_bytes(destination, 0xac, 128);
    require(f.call("_snprintf", {destination, 5, f.string("[%s:%s]")}) == 2 * length + 3 &&
        get(memory, destination) == "[xxx" && memory.read8(destination + 5) == 0xac, "large snprintf prefix or guard");
    require(f.call("_fprintf", {out, f.string("<%s>")}) == length + 2 && f.output == "<" + std::string(length, 'x') + ">",
        "large fprintf lost data at a chunk boundary");
    f.output.clear();

    // Exercise both a single field and a sum at INT_MAX without allocating
    // or writing gigabytes. The stream and destination must stay untouched.
    f.slot(0, f.string("x")); f.slot(1, large);
    require(f.call("_fprintf", {out, f.string("%2147483640s:%s")}) == UINT32_MAX && memory.read32(error) == 84 &&
        f.output.empty() && f.call("_ferror", {out}) == 1, "cumulative fprintf overflow");
    require(f.call("_clearerr", {out}) == 0, "clear fprintf error");
    f.slot(0, 0x80000000U); f.slot(1, large);
    require(f.call("_snprintf", {destination, 5, f.string("%*s")}) == UINT32_MAX && memory.read32(error) == 84 &&
        get(memory, destination) == "[xxx", "INT_MIN width overflow");
    const auto limit = f.string("%2147483646s%n");
    f.engine.set_memory_access(limit, true, false, false);
    f.slot(0, f.string("x")); f.slot(1, count);
    require(f.call("_snprintf", {destination, 5, limit}) == 2147483646 && get(memory, destination) == "    " &&
        memory.read32(count) == 2147483646 && memory.read8(destination + 5) == 0xac, "truncated snprintf count or %n");
    f.slot(0, 17); f.slot(1, 42); f.slot(2, 0xfffffffdU); f.slot(3, std::bit_cast<std::uint64_t>(1.25));
    const std::string fields = "     017|0x00002a|-000000003|         1";
    require(f.call("_snprintf", {destination, 128, f.string("%08.3d|%#08x|%+010d|%10.0f")}) == fields.size() &&
        get(memory, destination) == fields, "printf sign, prefix or precision padding");
    f.slot(0, 3);
    require(f.call("_snprintf", {destination, 5, f.string("%.1000000000d")}) == 1000000000 &&
        get(memory, destination) == "0000", "integer precision should not expand the discarded suffix");

    const auto crash_slot = f.context.resolve(system_library, "__os_crash_callback");
    require(crash_slot.has_value(), "missing OS crash callback slot");
    unsigned calls = 0;
    std::string message;
    const auto callback = f.context.install_function("_test_printf_crash", [&](auto& state, auto& m) {
        ++calls;
        message = get(m, state.x[0]);
        state.x[0] = 0;
    });
    memory.write64(crash_slot->address, callback);
    const auto writable = f.string("%010d%n");
    f.slot(0, 0); f.slot(1, 0);
    require(f.call("_snprintf", {0, 0, writable}) == 10 && !calls, "Darwin skips a null %n pointer");
    f.slot(1, count);
    memory.write32(count, 0xdecafbad);
    bool rejected = false;
    try { static_cast<void>(f.call("_snprintf", {destination, 128, writable})); }
    catch (const std::runtime_error& failure) {
        rejected = std::string_view(failure.what()).find("non-immutable") != std::string_view::npos;
    }
    require(rejected && calls == 1 && message.find("%n") != std::string::npos && memory.read32(count) == 0xdecafbad &&
        get(memory, destination) == "0000", "returning crash callback bypassed writable-format rejection");
    const auto terminating = f.context.install_function("_test_printf_crash_exit", [&](auto&, auto&) {
        ++calls;
        f.context.request_exit(23);
    });
    memory.write64(crash_slot->address, terminating);
    require(f.call("_fprintf", {out, writable}) == 23 && calls == 2 && f.context.requested_exit() == 23 &&
        memory.read32(count) == 0xdecafbad && f.output.empty(), "printf continued past an exiting guest callback");
}

void files_stdio_syscalls() {
    Fixture f;
    const auto filename = std::filesystem::temp_directory_path() /
        ("alchemy-services-" + std::to_string(f.call("_getpid", {})) + ".bin");
    const auto pathname = f.string(utf8(filename));
    f.slot(0, 0600);
    const auto descriptor = f.call("_open", {pathname, 2 | 0x200 | 0x400});
    require(descriptor >= 3 && descriptor != UINT64_MAX, "open failed");
    const std::array<std::uint8_t, 5> payload{0, 1, 2, 255, 27};
    const auto bytes = f.context.allocate_guest(64);
    f.engine.write_bytes(bytes, payload);
    require(f.call("_write", {descriptor, bytes, payload.size()}) == payload.size(), "binary write failed");
    require(f.call("_lseek", {descriptor, 0, 0}) == 0, "seek failed");
    const auto copied = f.context.allocate_guest(64);
    require(f.call("_read", {descriptor, copied, 64}) == payload.size(), "read byte count wrong");
    for (unsigned at = 0; at < payload.size(); ++at) require(static_cast<transmute::GuestMemory&>(f.engine).read8(copied + at) == payload[at], "binary read changed bytes");
    const auto metadata = f.context.allocate_guest(144);
    require(f.call("_fstat", {descriptor, metadata}) == 0 && f.engine.read64(metadata + 96) == payload.size(), "Darwin stat layout wrong");
    const auto mapped_file = f.call("_mmap", {0, 1, 3, 2, descriptor, 0});
    require(mapped_file != UINT64_MAX && f.engine.query_region(mapped_file)->size == alchemy::darwin_arm64_page_size &&
        static_cast<transmute::GuestMemory&>(f.engine).read8(mapped_file + 4) == 27 &&
        static_cast<transmute::GuestMemory&>(f.engine).read8(mapped_file + 5) == 0,
        "private file mapping lost rounded page contents/zero-fill");
    static_cast<transmute::GuestMemory&>(f.engine).write8(mapped_file + 4, 99);
    require(f.call("_lseek", {descriptor, 0, 1}) == payload.size(), "mmap changed descriptor offset");
    require(f.call("_munmap", {mapped_file, 1}) == 0 &&
        f.call("_mmap", {0, 1, 1, 2, descriptor, 4096}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 22, "file mmap accepted 4 KiB offset");
    require(f.call("_lseek", {descriptor, 4, 0}) == 4 && f.call("_read", {descriptor, copied, 1}) == 1 &&
        static_cast<transmute::GuestMemory&>(f.engine).read8(copied) == 27,
        "private mapping wrote into original file");
    const auto alias = filename.parent_path() / (filename.filename().string() + ".hardlink");
    const auto alias_pathname = f.string(utf8(alias));
    require(f.call("_link", {pathname, alias_pathname}) == 0, "hardlink creation failed");
    const auto alias_metadata = f.context.allocate_guest(144);
    require(f.call("_stat", {alias_pathname, alias_metadata}) == 0 &&
        f.call("_fstat", {descriptor, metadata}) == 0, "file identity metadata failed");
    require(f.engine.read64(metadata + 8) != 0 &&
        f.engine.read64(metadata + 8) == f.engine.read64(alias_metadata + 8) &&
        f.engine.read32(metadata) == f.engine.read32(alias_metadata),
        "hardlinks do not share stable Darwin file identity");
    require(std::filesystem::equivalent(filename, alias) &&
        f.engine.read64(alias_metadata + 96) == std::filesystem::file_size(alias),
        "file_size/equivalent differ from native filesystem");
    require(((f.engine.read32(metadata + 4) & 0xffff) & 0170000) == 0100000 &&
        (f.engine.read32(metadata + 4) >> 16) >= 2, "regular file kind/link count wrong");
    for (const std::uint64_t offset : {32ULL, 48ULL, 64ULL, 80ULL})
        require(f.engine.read64(metadata + offset + 8) < 1000000000, "file timestamp nanoseconds invalid");
#ifdef _WIN32
    require(f.engine.read64(metadata + 80) > 0, "file birth timestamp missing");
#endif
    require(f.call("_stat", {f.string(utf8(filename.parent_path())), alias_metadata}) == 0 &&
        (f.engine.read32(alias_metadata + 4) & 0170000) == 0040000, "directory classified as regular file");
    const auto symbolic = filename.parent_path() / (filename.filename().string() + ".symlink");
    std::error_code symlink_error;
    std::filesystem::create_symlink(filename, symbolic, symlink_error);
    if (!symlink_error) {
        const auto symbolic_pathname = f.string(utf8(symbolic));
        require(f.call("_stat", {symbolic_pathname, alias_metadata}) == 0 &&
            (f.engine.read32(alias_metadata + 4) & 0170000) == 0100000 &&
            f.engine.read64(alias_metadata + 8) == f.engine.read64(metadata + 8),
            "stat failed to follow symbolic link");
        require(f.call("_lstat", {symbolic_pathname, alias_metadata}) == 0 &&
            (f.engine.read32(alias_metadata + 4) & 0170000) == 0120000 &&
            f.engine.read64(alias_metadata + 8) != f.engine.read64(metadata + 8),
            "lstat did not preserve symbolic link identity/kind");
        require(f.call("_unlink", {symbolic_pathname}) == 0, "symbolic link cleanup failed");
        const auto missing = filename.parent_path() / (filename.filename().string() + ".absent");
        std::filesystem::create_symlink(missing.filename(), symbolic);
        const auto error = f.call("___error", {});
        require(f.call("_mkdir", {symbolic_pathname, 0700}) == UINT64_MAX && f.engine.read32(error) == 17,
            "mkdir on a dangling native link must return EEXIST");
        const auto parent = f.call("_open", {f.string(utf8(filename.parent_path())), 0x100000});
        require(parent != UINT64_MAX && f.call("_mkdirat", {parent, f.string(utf8(symbolic.filename())), 0700}) == UINT64_MAX &&
            f.engine.read32(error) == 17, "mkdirat on a dangling native link must return EEXIST");
        require(f.call("_close", {parent}) == 0 && std::filesystem::is_symlink(std::filesystem::symlink_status(symbolic)) &&
            !std::filesystem::exists(missing) && f.call("_unlink", {symbolic_pathname}) == 0, "mkdir through a dangling link modified the filesystem");
    } else {
        bool permission_or_unsupported = symlink_error == std::errc::operation_not_permitted ||
            symlink_error == std::errc::permission_denied || symlink_error == std::errc::not_supported;
#ifdef _WIN32
        // ERROR_PRIVILEGE_NOT_HELD is not mapped to std::errc by MSVC STL.
        permission_or_unsupported = permission_or_unsupported ||
            (symlink_error.category() == std::system_category() && symlink_error.value() == 1314);
        // Without the privilege the link is a symlink record (no Alchemy root here):
        // readlink and lstat see the link, unlink removes it.
        if (symlink_error.category() == std::system_category() && symlink_error.value() == 1314) {
            const auto link = f.string(utf8(symbolic)), text = f.context.allocate_guest(4096), info = f.context.allocate_guest(144);
            require(f.call("_symlink", {pathname, link}) == 0, "symbolic link without host privilege did not become a record");
            require(f.call("_readlink", {link, text, 4096}) == utf8(filename).size(), "readlink of a symlink record");
            require(f.call("_lstat", {link, info}) == 0 && (f.engine.read32(info + 4) & 0170000) == 0120000, "lstat of a symlink record");
            require(f.call("_unlink", {link}) == 0, "unlink of a symlink record");
        }
#endif
        require(permission_or_unsupported, "unexpected native symbolic link creation failure: " +
            std::to_string(symlink_error.value()) + " " + symlink_error.message());
    }
    require(f.call("_unlink", {alias_pathname}) == 0, "hardlink cleanup failed");
    transmute::CpuState state{};
    state.x[16] = 199; state.x[0] = descriptor; state.x[1] = 0; state.x[2] = 0;
    static_cast<void>(f.services.supervisor_call({0, 0x80}, state, f.engine));
    require(state.x[0] == 0 && !(state.nzcv & (1U << 29)), "direct seek syscall failed");
    state.x[16] = 3; state.x[0] = descriptor; state.x[1] = 0; state.x[2] = 1;
    static_cast<void>(f.services.supervisor_call({0, 0x80}, state, f.engine));
    require(state.x[0] == 14 && (state.nzcv & (1U << 29)), "direct invalid-buffer error wrong");
    require(f.call("_close", {descriptor}) == 0, "close failed");
    require(f.call("_read", {descriptor, copied, 1}) == UINT64_MAX && f.engine.read32(f.call("___error", {})) == 9, "closed fd remained valid");
    const auto stream = f.call("_fopen", {pathname, f.string("rb")});
    require(stream && f.call("_fread", {copied, 1, 64, stream}) == 5 && f.call("_feof", {stream}) == 1, "stdio EOF wrong");
    require(f.call("_fputc", {'Q', stream}) == UINT64_MAX && f.call("_ferror", {stream}) == 1,
        "failed stream output did not set error indicator");
    require(f.call("_clearerr", {stream}) == 0 && f.call("_ferror", {stream}) == 0 &&
        f.call("_feof", {stream}) == 0, "clearerr did not clear stream indicators");
    require(f.call("_fseek", {stream, 0, 0}) == 0 && f.call("_feof", {stream}) == 0, "stdio seek did not clear EOF");
    require(f.call("_ungetc", {'Q', stream}) == 'Q' && f.call("_getc", {stream}) == 'Q' &&
        f.call("_getc", {stream}) == 0, "stdio pushback lost a character");
    require(!f.call("_fclose", {stream}), "close read stream");
    const auto append = f.call("_fopen", {pathname, f.string("a+")});
    require(append && f.call("_ftell", {append}) == payload.size() && !f.call("_setvbuf", {append, 0, 0, 16}) &&
            f.call("_fputc", {'!', append}) == '!' && f.call("_ftell", {append}) == payload.size() + 1,
            "fopen append starts at EOF and counts pending output");
    require(f.call("_freopen", {pathname, f.string("a"), append}) == append &&
            f.call("_ftell", {append}) == payload.size() + 1 && !f.call("_fseek", {append, 1, 0}),
            "freopen append positions after flushing the old stream");
    const auto append_fd = f.call("_dup", {f.call("_fileno", {append})});
    const auto adopted = f.call("_fdopen", {append_fd, f.string("a")});
    require(adopted && (f.call("_fcntl", {append_fd, 3}) & 8) && f.call("_ftell", {adopted}) == 1 &&
            f.call("_fputc", {'?', adopted}) == '?' && !f.call("_fflush", {adopted}) &&
            f.call("_ftell", {adopted}) == payload.size() + 2 && !f.call("_fclose", {adopted}),
            "fdopen preserves the position of an O_APPEND descriptor until write");
    require(!f.call("_fclose", {append}) && !f.call("_unlink", {pathname}), "stdio/file cleanup failed");
}

void stdio_descriptor_modes() {
    Fixture f;
    const auto error = f.call("___error", {});
    const auto r = f.string("rb"), w = f.string("w");
    require(!f.call("_fdopen", {0, f.string("rb+")}) && f.engine.read32(error) == 22 &&
            !f.call("_fdopen", {1, f.string("w+")}) && f.engine.read32(error) == 22 &&
            !f.call("_fdopen", {2, r}) && f.engine.read32(error) == 22, "fdopen rejects incompatible standard modes");
    require(!f.call("_fdopen", {UINT32_MAX, r}) && f.engine.read32(error) == 9 &&
            !f.call("_fdopen", {32768, r}) && f.engine.read32(error) == 24, "invalid and unrepresentable FILE descriptors");

    // A standard descriptor does not need a file record. fdopen consumes a
    // stream slot independently of the descriptor count, including on dup(0).
    const auto copy = f.call("_dup", {0});
    const auto limit = f.context.allocate_guest(16);
    require(copy == 3 && !f.call("_getrlimit", {8, limit}), "prepare stream limits");
    const auto saved = f.engine.read64(limit);
    f.engine.write64(limit, 4);
    require(!f.call("_setrlimit", {8, limit}), "lower stream limit");
    const auto first = f.call("_fdopen", {copy, r});
    require(first && !f.call("_fdopen", {0, r}) && f.engine.read32(error) == 24, "STREAM_MAX includes standard streams");
    const auto output = f.call("_fdopen$DARWIN_EXTSN", {1, w});
    require(output && f.call("_fileno", {output}) == 1 && !f.call("_setvbuf", {output, 0, 0, 16}) &&
            !f.call("_fputs", {f.string("out"), output}) && f.output.empty(), "extended stdout stream with buffering");
    f.engine.write64(limit, 5);
    require(!f.call("_setrlimit", {8, limit}), "raise stream limit");
    const auto input = f.call("_fdopen", {0, r});
    require(input && !f.call("_fileno", {input}) && !f.call("_fdopen", {2, w}) && f.engine.read32(error) == 24,
            "raising STREAM_MAX makes one counted slot available");
    const auto path = f.string("/dev/zero");
    require(!f.call("_fopen", {path, r}) && f.engine.read32(error) == 24, "fopen shares the fdopen stream limit");
    const auto extended = f.call("_fopen$DARWIN_EXTSN", {path, r});
    require(extended && !f.call("_fclose", {extended}) && !f.call("_fclose", {first}), "release stream slot");
    const auto diagnostic = f.call("_fdopen", {2, w});
    require(diagnostic && f.call("_fileno", {diagnostic}) == 2, "fclose releases a counted slot");
    f.engine.write64(limit, saved);
    require(!f.call("_setrlimit", {8, limit}) && !f.call("_fclose", {input}) &&
            !f.call("_fdopen", {0, r}) && f.engine.read32(error) == 9, "closed stdin must give EBADF");
    require(!f.call("_dup2", {2, 0}) && !f.call("_fdopen", {0, r}) && f.engine.read32(error) == 22,
            "fdopen checks the replacement descriptor's access");
    const auto redirected = f.call("_fdopen", {0, w});
    require(redirected && !f.call("_fputs", {f.string("err"), redirected}) && !f.call("_fclose", {redirected}) &&
            !f.call("_fclose", {output}) && f.output == "errout" && !f.call("_fclose", {diagnostic}) &&
            !f.call("_fdopen$DARWIN_EXTSN", {1, w}) && f.engine.read32(error) == 9, "flush and retire reassigned streams");
}

void stdio_file_modes() {
    Fixture f;
    const auto file = f.call("_tmpfile", {}), fd = f.call("_fileno", {file});
    require(file && !f.call("_fputs", {f.string("abc"), file}) && !f.call("_fseek", {file, 0, 0}), "prepare fdopen modes");
    const auto input = f.call("_fdopen", {f.call("_dup", {fd}), f.string("r")});
    require(input && f.call("_fputc", {'!', input}) == UINT64_MAX && f.call("_ferror", {input}) &&
            f.call("_fgetc", {input}) == 'a' && !f.call("_fclose", {input}), "read-only FILE on a read-write descriptor");
    const auto copy = f.call("_dup", {fd});
    const auto append = f.call("_fdopen", {copy, f.string("a")});
    require(append && !(f.call("_fcntl", {copy, 3}) & 8) &&
            f.call("_fgetc", {append}) == UINT64_MAX && f.call("_ferror", {append}), "append only affects the FILE");
    require(!f.call("_clearerr", {append}) && !f.call("_setvbuf", {append, 0, 0, 8}) &&
            f.call("_fputc", {'d', append}) == 'd' && f.call("_ftell", {append}) == 4 && !f.call("_fclose", {append}) &&
            !f.call("_fseek", {file, 2, 0}) && f.call("_fgetc", {file}) == 'c' &&
            f.call("_fgetc", {file}) == 'd' && !f.call("_fclose", {file}), "fdopen append seeks to EOF when flushing");
}

void stdio_buffering() {
    Fixture f;
    const transmute::GuestMemory& guest = f.engine;
    const auto out = f.engine.read64(f.context.resolve(system_library, "___stdoutp")->address);
    require(f.call("_setenv", {f.string("STDBUF"), f.string("F16"), 1}) == 0 &&
            f.call("_setenv", {f.string("STDBUF1"), f.string("L32"), 1}) == 0, "stdio environment setup");
    const auto file = f.call("_tmpfile", {});
    require(file != 0 && f.call("_fputs", {f.string("abc\n"), file}) == 0 &&
            !(guest.read8(file + 16) & 3) && guest.read32(file + 32) == 16, "STDBUF full buffering");
    const auto fd = f.call("_fileno", {file});
    require(f.call("_ftell", {file}) == 4 && f.call("_lseek", {fd, 0, 1}) == 0, "ftell must include pending output");
    require(f.call("_printf", {f.string("first\nsecond")}) == 12 && f.output == "first\n" &&
            (guest.read8(out + 16) & 3) == 1 && guest.read32(out + 32) == 32, "STDBUF1 line buffering");
    require(f.call("_fflush", {0}) == 0 && f.output == "first\nsecond" && f.call("_lseek", {fd, 0, 1}) == 4,
            "fflush(NULL) must flush every descriptor stream");
    require(f.call("_fputs", {f.string("next"), file}) == 0 && f.call("_fseek", {file, 4, 0}) == 0 &&
            f.call("_fgetc", {file}) == 'n' && f.call("_ftell", {file}) == 5, "seek flushes pending output");
    const auto position = f.context.allocate_guest(8);
    require(f.call("_ungetc", {'Q', file}) == 'Q' && f.call("_ftello", {file}) == 4 &&
            !f.call("_fgetpos", {file, position}) && guest.read64(position) == 4 && f.call("_lseek", {fd, 0, 1}) == 5 &&
            f.call("_fgetc", {file}) == 'Q' && f.call("_ftell", {file}) == 5, "pushback affects logical position only");
    require(f.call("_ungetc", {UINT32_MAX, file}) == UINT64_MAX && f.call("_ftell", {file}) == 5 &&
            f.call("_ungetc", {'X', file}) == 'X' && !f.call("_fseeko", {file, 0, 1}) &&
            f.call("_fgetc", {file}) == 'n', "SEEK_CUR discards pushback relative to the logical position");
    require(f.call("_ungetc", {'Y', file}) == 'Y' && f.call("_fseek", {file, 1ULL << 63, 1}) == UINT64_MAX &&
            f.call("_fgetc", {file}) == 'Y' && !f.call("_fseek", {file, 0, 2}) &&
            f.call("_fgetc", {file}) == UINT64_MAX && f.call("_feof", {file}), "failed seek preserves pushback");
    require(f.call("_ungetc", {'Z', file}) == 'Z' && !f.call("_feof", {file}) && !(guest.read8(file + 16) & 0x20U) &&
            !f.call("_fsetpos", {file, position}) && f.call("_fgetc", {file}) == 'n' && !f.call("_fclose", {file}),
            "ungetc clears EOF and absolute positioning discards the replacement");

    f.output.clear();
    const auto user = f.context.allocate_guest(4);
    require(f.call("_setvbuf", {out, user, 0, 4}) == 0 && f.engine.read64(out + 24) == user &&
            f.call("_fwrite", {f.string("xy\n"), 1, 3, out}) == 3 && f.output.empty() &&
            guest.read8(user + 2) == '\n' && guest.read64(out) == user + 3, "user-supplied buffer");
    require(f.call("_putchar", {'z'}) == 'z' && f.output == "xy\nz", "capacity flush");
    require(f.call("_fputs", {f.string("bad"), out}) == 0 && f.call("_fpurge", {out}) == 0 &&
            f.call("_fflush", {out}) == 0 && f.output == "xy\nz", "fpurge discards output");
    require(f.call("_setvbuf", {out, 0, 9, 0}) != 0 && f.call("_putchar", {'a'}) == 'a' &&
            f.output == "xy\nz", "invalid mode changed buffering");
    require(f.call("_setbuf", {out, 0}) == 0 && f.output == "xy\nza" && (guest.read8(out + 16) & 3) == 2 &&
            guest.read32(out + 32) == 1 && f.call("_putchar", {'b'}) == 'b' && f.output == "xy\nzab",
            "setbuf(NULL) flushes once and keeps unbuffered mode");
    f.context.release_guest(user);

    // A reentrant short write followed by a failed flush must leave only
    // the unwritten suffix for the caller's next fflush.
    unsigned writes = 0;
    std::string received;
    const auto writer = f.context.install_function("_test_short_writer", [&](auto& state, auto& memory) {
        if (++writes == 2) { state.x[0] = 0; return; }
        require(f.call("_fflush", {0}) == 0 && state.x[2] >= 2, "reentrant fflush");
        received += static_cast<char>(memory.read8(state.x[1]));
        received += static_cast<char>(memory.read8(state.x[1] + 1));
        state.x[0] = 2;
    });
    const auto custom = f.call("_funopen", {0, 0, writer, 0, 0});
    require(custom && f.call("_setvbuf", {custom, 0, 0, 8}) == 0 &&
            f.call("_fputs", {f.string("abcd"), custom}) == 0 && !writes, "buffered funopen write");
    require(f.call("_fflush", {custom}) != 0 && f.call("_ferror", {custom}) && received == "ab", "short fflush");
    require(f.call("_fflush", {custom}) == 0 && received == "abcd" && f.call("_fclose", {custom}) == 0,
            "retry must not duplicate bytes already written");
}

void stdio_input_flush() {
    Fixture f;
    const auto error = f.call("___error", {});
    const auto data = f.context.allocate_guest(8);
    const auto file = f.call("_tmpfile", {}), fd = f.call("_fileno", {file});
    require(file && !f.call("_setvbuf", {file, 0, 0, 8}) && !f.call("_fputs", {f.string("abc"), file}) &&
            !f.call("_fseek", {file, 0, 0}), "prepare shared input descriptor");
    const auto input = f.call("_fdopen", {f.call("_dup", {fd}), f.string("r")});
    require(input && f.call("_fread", {data, 1, 1, input}) == 1 && !f.call("_fflush", {input}) &&
            f.call("_lseek", {fd, 0, 1}) == 1 && f.call("_fgetc", {input}) == 'b' &&
            f.call("_ungetc", {'X', input}) == 'X' && !f.call("_fflush", {input}) &&
            f.call("_lseek", {fd, 0, 1}) == 1 && f.call("_fgetc", {input}) == 'b',
            "fflush discards input pushback and synchronizes the shared offset");
    require(f.call("_ungetc", {'Q', input}) == 'Q' && !f.call("_fflush", {0}) &&
            f.call("_lseek", {fd, 0, 1}) == 1 && f.call("_fgetc", {input}) == 'b' &&
            f.call("_ungetc", {'Y', input}) == 'Y' && !f.call("_fclose", {input}) &&
            f.call("_lseek", {fd, 0, 1}) == 1, "fflush(NULL) and fclose synchronize read-only streams");

    require(f.call("_fputc", {'B', file}) == 'B' && f.call("_lseek", {fd, 0, 1}) == 1 &&
            f.call("_ungetc", {'Q', file}) == 'Q' && f.call("_lseek", {fd, 0, 1}) == 2 &&
            !f.call("_fflush", {file}) && f.call("_fgetc", {file}) == 'B',
            "ungetc flushes pending update-stream output before entering read mode");
    require(f.call("_fread", {data, 1, 8, file}) == 1 && f.call("_feof", {file}) &&
            !f.call("_fflush", {file}) && f.call("_ftell", {file}) == 3 && f.call("_feof", {file}) &&
            f.call("_fputc", {'!', file}) == '!' && !f.call("_feof", {file}) &&
            f.call("_fgetc", {file}) == UINT64_MAX && f.call("_lseek", {fd, 0, 1}) == 4 &&
            !f.call("_fclose", {file}), "fflush and ftell preserve EOF until an update stream switches to writing");

    const auto ends = f.context.allocate_guest(8);
    require(!f.call("_pipe", {ends}), "create input pipe");
    const auto writer = f.engine.read32(ends + 4);
    const auto pipe = f.call("_fdopen", {f.engine.read32(ends), f.string("r")});
    require(pipe && f.call("_write", {writer, f.string("abc"), 3}) == 3 && !f.call("_close", {writer}) &&
            !f.call("_setbuffer", {pipe, data, 8}) && f.call("_fgetc", {pipe}) == 'a' &&
            f.call("_ungetc", {'Q', pipe}) == 'Q' && !f.call("_fflush", {pipe}) && !f.call("_ferror", {pipe}) &&
            f.call("_ftell", {pipe}) == UINT64_MAX && f.engine.read32(error) == 29 &&
            f.call("_fgetc", {pipe}) == 'Q' && f.call("_fgetc", {pipe}) == 'b' && f.call("_fgetc", {pipe}) == 'c' &&
            !f.call("_fclose", {pipe}), "ESPIPE leaves pushback and unread pipe bytes intact");

    const auto out = f.engine.read64(f.context.resolve(system_library, "___stdoutp")->address);
    require(!f.call("_setvbuf", {out, 0, 0, 8}) && !f.call("_fputs", {f.string("ok"), out}) && f.output.empty(),
            "queue independent output for fflush(NULL)");
    const auto mem = f.call("_fmemopen", {f.string("abc"), 3, f.string("r+")});
    require(mem && !f.call("_setvbuf", {mem, 0, 0, 8}) && f.call("_ungetc", {'X', mem}) == 'X' &&
            f.call("_fflush", {0}) == UINT64_MAX && f.engine.read32(error) == 22 && f.output == "ok" &&
            f.call("_fflush", {mem}) == UINT64_MAX && f.engine.read32(error) == 22 && !f.call("_ferror", {mem}) &&
            f.call("_fgetc", {mem}) == 'X' && f.call("_fgetc", {mem}) == 'a',
            "failed input flush reports EINVAL, preserves pushback and allows other streams to flush");
    require(f.call("_ungetc", {'Y', mem}) == 'Y' && !f.call("_fflush", {mem}) &&
            !f.call("_fgetpos", {mem, data}) && !f.engine.read64(data) && f.call("_fgetc", {mem}) == 'a',
            "fmemopen synchronizes pushback relative to its own cursor");
    require(f.call("_ungetc", {'Z', mem}) == 'Z' && f.call("_fputc", {'B', mem}) == 'B' &&
            !f.call("_fflush", {mem}) && f.call("_ftell", {mem}) == 2 && f.call("_fgetc", {mem}) == 'c',
            "switching to output drops stale input pushback");
    require(!f.call("_fseek", {mem, 0, 2}) && f.call("_fputc", {'!', mem}) == '!' &&
            f.call("_ungetc", {'Z', mem}) == UINT64_MAX && f.engine.read32(error) == 28 && f.call("_ferror", {mem}) &&
            f.call("_fclose", {mem}) == UINT64_MAX && f.engine.read32(error) == 28,
            "fmemopen reports pending-output ENOSPC at ungetc and fclose");

    require(f.call("_setlocale", {0, f.string("fr_FR.UTF-8")}) != 0, "wide input locale");
    const auto wide = f.call("_tmpfile", {}), wide_fd = f.call("_fileno", {wide});
    require(wide && !f.call("_setvbuf", {wide, 0, 0, 8}) && f.call("_fputwc", {0x20ac, wide}) == 0x20ac &&
            f.call("_ungetwc", {0x2603, wide}) == 0x2603 && f.call("_lseek", {wide_fd, 0, 1}) == 3 &&
            !f.call("_ftell", {wide}) && !f.call("_fflush", {wide}) && !f.call("_lseek", {wide_fd, 0, 1}) &&
            f.call("_fgetwc", {wide}) == 0x20ac && !f.call("_fclose", {wide}),
            "wide pushback synchronizes the encoded byte count");

    unsigned seeks = 0;
    const auto reader = f.context.install_function("_test_reader", [](auto& state, auto& memory) {
        memory.write8(state.x[1], 'a');
        state.x[0] = 1;
    });
    const auto seeker = f.context.install_function("_test_seeker", [&](auto& state, auto&) {
        require(++seeks == 1 && state.x[1] == UINT64_MAX && state.x[2] == 1 && !f.call("_fflush", {0}),
                "reentrant fflush must not rewind the same pushback twice");
        state.x[0] = 0;
    });
    const auto custom = f.call("_funopen", {0, reader, 0, seeker, 0});
    require(custom && f.call("_fgetc", {custom}) == 'a' && f.call("_ungetc", {'X', custom}) == 'X' &&
            !f.call("_fflush", {custom}) && seeks == 1 && f.call("_fgetc", {custom}) == 'a' &&
            !f.call("_fclose", {custom}), "funopen input flush uses the guest seek callback once");
}

void environment_clock_mapping() {
    Fixture f;
    const auto name = f.string("ALCHEMY_TEST"), value = f.string("value");
    require(f.call("_setenv", {name, value, 1}) == 0 && get(f.engine, f.call("_getenv", {name})) == "value", "virtual environment failed");
    const auto environment_export = f.context.resolve(system_library, "_environ");
    require(environment_export && get(f.engine, f.engine.read64(f.engine.read64(environment_export->address))) == "ALCHEMY_TEST=value", "environ data export wrong");
    require(f.call("_unsetenv", {name}) == 0 && f.call("_getenv", {name}) == 0, "unsetenv failed");
    // setenv and unsetenv rewrite one environ array in place (a new one per call left a host mapping each).
    const auto array = f.engine.read64(environment_export->address);
    for (int round = 0; round < 2000; ++round)
        require(f.call("_setenv", {name, value, 1}) == 0 && f.call("_unsetenv", {name}) == 0, "setenv/unsetenv loop failed");
    require(f.call("_setenv", {name, value, 1}) == 0 && f.engine.read64(environment_export->address) == array,
        "setenv replaced the environ array");
    bool listed = false;
    for (auto entry = array; f.engine.read64(entry); entry += 8) listed |= get(f.engine, f.engine.read64(entry)) == "ALCHEMY_TEST=value";
    require(listed && f.call("_unsetenv", {name}) == 0 && f.engine.read64(environment_export->address) == array,
        "environ array lost the entry or moved");
    for (auto entry = array; f.engine.read64(entry); entry += 8)
        require(get(f.engine, f.engine.read64(entry)) != "ALCHEMY_TEST=value", "unsetenv left the entry in environ");
    // Distinct values share pooled guest storage; every getenv result stays readable.
    std::vector<std::uint64_t> results;
    for (int round = 0; round < 3000; ++round) {
        require(f.call("_setenv", {name, f.string("value " + std::to_string(round)), 1}) == 0, "setenv of a new value failed");
        if (round % 1000 == 0) results.push_back(f.call("_getenv", {name}));
    }
    require(get(f.engine, f.call("_getenv", {name})) == "value 2999" && get(f.engine, results[0]) == "value 0" &&
        get(f.engine, results[2]) == "value 2000" && f.call("_unsetenv", {name}) == 0, "pooled environment strings wrong");
    const auto timestamp = f.context.allocate_guest(16);
    require(f.call("_clock_gettime", {6, timestamp}) == 0 && f.engine.read64(timestamp + 8) < 1000000000, "monotonic clock malformed");
    const auto monotonic = f.engine.read64(timestamp) * 1000000000 + f.engine.read64(timestamp + 8);
    require(f.call("_clock_gettime_nsec_np", {6}) >= monotonic, "monotonic clock moved backwards");
    const auto uptime = f.call("_clock_gettime_nsec_np", {8});
    require(uptime > 0 && f.call("_clock_gettime_nsec_np", {4}) >= uptime,
        "continuous and uptime-raw clock profiles inconsistent");
    require(f.call("_clock_gettime", {UINT64_MAX, timestamp}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 22, "unsupported clock did not return EINVAL");
    // gettimeofday(&tv, &tz) fills both; struct timezone is {minuteswest, dsttime}.
    const auto timeval = f.context.allocate_guest(16), zone = f.context.allocate_guest(8), calendar = f.context.allocate_guest(64);
    f.engine.fill_bytes(timeval, 0xcc, 16); f.engine.fill_bytes(zone, 0xcc, 8);
    const auto wall = f.call("_time", {0});
    require(f.call("_gettimeofday", {timeval, zone}) == 0, "gettimeofday with timezone failed");
    const auto seconds = f.engine.read64(timeval);
    require(seconds + 2 >= wall && seconds <= wall + 2 && f.engine.read32(timeval + 8) < 1000000 &&
        f.engine.read32(timeval + 12) == 0, "gettimeofday timeval with timezone malformed");
    const auto west = std::bit_cast<std::int32_t>(f.engine.read32(zone));
    const auto dst = f.engine.read32(zone + 4);
    require(west >= -24 * 60 && west <= 24 * 60 && dst <= 1, "gettimeofday timezone out of range");
    f.engine.write64(timestamp, seconds);
    const auto standard = f.context.resolve(system_library, "_timezone");
    // gettimeofday reports the standard offset. The seasonal change in a
    // local calendar need not be an hour (e.g. Australia/Lord_Howe).
    require(standard && std::bit_cast<std::int64_t>(f.engine.read64(standard->address)) / 60 == west &&
        f.call("_localtime_r", {timestamp, calendar}) == calendar &&
        (f.engine.read32(calendar + 32) != 0) == (dst == 1) &&
        (dst || std::bit_cast<std::int64_t>(f.engine.read64(calendar + 40)) == -60LL * west) &&
        f.call("_mktime", {calendar}) == seconds,
        "gettimeofday timezone disagrees with localtime_r");
    require(f.call("_gettimeofday", {0, zone}) == 0 && f.call("_gettimeofday", {0, 0}) == 0, "gettimeofday optional arguments");
    const auto tz_name = f.string("TZ"), utc_value = f.string("UTC");
    require(f.call("_setenv", {tz_name, utc_value, 1}) == 0 && f.call("_gettimeofday", {timeval, zone}) == 0 &&
        f.engine.read32(zone) == 0 && f.engine.read32(zone + 4) == 0, "gettimeofday TZ=UTC zone");
    require(f.call("_unsetenv", {tz_name}) == 0, "TZ cleanup");
    constexpr auto page_size = alchemy::darwin_arm64_page_size;
    require(page_size == 16384 && f.call("_getpagesize", {}) == page_size &&
        f.call("_sysconf", {29}) == page_size, "ARM64 page queries inconsistent");
    const auto length = f.context.allocate_guest(8), query = f.context.allocate_guest(8);
    f.engine.write64(length, 8);
    require(f.call("_sysctlbyname", {f.string("hw.pagesize"), query, length, 0, 0}) == 0 &&
        f.engine.read64(query) == page_size && f.engine.read64(length) == 8,
        "named page query wrong size/value");
    const auto mib = f.context.allocate_guest(8);
    f.engine.write32(mib, 6); f.engine.write32(mib + 4, 7); f.engine.write64(length, 4);
    require(f.call("_sysctl", {mib, 2, query, length, 0, 0}) == 0 &&
        f.engine.read32(query) == page_size && f.engine.read64(length) == 4,
        "numeric page query wrong size/value");
    f.engine.write64(length, 1);
    require(f.call("_sysctlbyname", {f.string("hw.pagesize"), query, length, 0, 0}) == UINT64_MAX &&
        f.engine.read64(length) == 8 && f.engine.read32(f.call("___error", {})) == 12,
        "short sysctl buffer did not return Darwin ENOMEM");
    transmute::CpuState state{};
    f.engine.write64(length, 4);
    state.x[16] = 202; state.x[0] = mib; state.x[1] = 2; state.x[2] = query; state.x[3] = length;
    static_cast<void>(f.services.supervisor_call({0, 0x80}, state, f.engine));
    require(state.x[0] == 0 && !(state.nzcv & (1U << 29)) && f.engine.read32(query) == page_size,
        "sysctl direct syscall disagrees with library query");
    const auto mapping = f.call("_mmap", {0, 4096, 3, 0x1002, UINT64_MAX, 0});
    require(mapping != UINT64_MAX && mapping % page_size == 0 && f.engine.read64(mapping) == 0 &&
        f.engine.query_region(mapping)->size == page_size, "anonymous mmap failed ARM64 page rounding");
    f.engine.write64(mapping, 27);
    require(f.call("_mprotect", {mapping, 4096, 1}) == 0, "whole-map protection failed");
    require(!f.engine.query_region(mapping)->writable && f.engine.read64(mapping) == 27, "protection lost data");
    bool unsupported = false;
    try { static_cast<void>(f.call("_mprotect", {mapping, 1, 1})); }
    catch (const std::runtime_error&) { unsupported = true; }
    // A one-byte request rounds to one page, so remains a whole-map operation.
    require(!unsupported, "page-rounded whole-map protection rejected");
    require(f.call("_munmap", {mapping, 4096}) == 0 && !f.engine.query_region(mapping), "whole-map unmap failed");
    const auto large_mapping = f.call("_mmap", {0, page_size + 1, 3, 0x1002, UINT64_MAX, 0});
    require(f.engine.query_region(large_mapping)->size == 2 * page_size, "multi-page mmap rounding wrong");
    require(f.call("_mprotect", {large_mapping + 4096, page_size, 1}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 22, "host 4 KiB alignment leaked into Darwin VM");
    unsupported = false;
    try { static_cast<void>(f.call("_munmap", {large_mapping, page_size})); }
    catch (const std::runtime_error& error) {
        unsupported = std::string_view(error.what()).find("range unmapping") != std::string_view::npos;
    }
    require(unsupported && f.engine.query_region(large_mapping), "partial unmap lost explicit engine requirement");
    require(f.call("_munmap", {large_mapping, page_size + 1}) == 0, "multi-page unmap failed");
    // Without engine VM ranges: an address is only a hint, MAP_NORESERVE and
    // MAP_JIT are accepted, MAP_FIXED fails explicitly (EINVAL).
    const auto hinted = f.call("_mmap", {0x5a0000000000ULL, page_size, 7, 0x1002 | 0x40 | 0x800, UINT64_MAX, 0});
    require(hinted != UINT64_MAX && hinted % page_size == 0, "hinted MAP_JIT mmap failed");
    require(f.call("_madvise", {hinted, page_size, 7}) == 0 && f.call("_madvise", {hinted, page_size, 8}) == 0,
        "MADV_FREE_REUSABLE/REUSE failed");
    require(f.call("_madvise", {hinted, page_size, 99}) == UINT64_MAX && f.engine.read32(f.call("___error", {})) == 22,
        "invalid madvise advice accepted");
    require(f.call("_mmap", {hinted, page_size, 3, 0x1012, UINT64_MAX, 0}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 22, "MAP_FIXED without engine VM ranges did not fail with EINVAL");
    require(f.call("_munmap", {hinted, page_size}) == 0, "hinted unmap failed");
}

void termination_wrappers() {
    for (const std::string_view kind : {"__exit", "__Exit", "_quick_exit", "_exit"}) {
        const bool normal = kind == "_exit";
        const bool quick = kind == "_quick_exit";
        Fixture f;
        const auto out = f.engine.read64(f.context.resolve(system_library, "___stdoutp")->address);
        require(f.call("_setlinebuf", {out}) == 0 && f.call("_printf", {f.string("hello, ")}) == 7 &&
                f.call("_fflush", {out}) == 0 && f.call("_printf", {f.string("world")}) == 5 &&
                f.output == "hello, ", "explicit line buffering before exit");
        unsigned finalized = 0, cleaned = 0;
        const auto finalizer = f.context.install_function("_service_test_finalizer",
            [&](auto&, auto&) { ++finalized; });
        f.context.register_finalizer(finalizer, 0, 0);
        const auto raw = f.string("abc");
        const auto quick_handler = f.context.install_function("_service_quick_handler", [&](auto&, auto&) {
            require(f.call("_write", {1, raw, 3}) == 3, "quick-exit raw write");
        });
        require(f.call("_at_quick_exit", {quick_handler}) == 0, "quick-exit registration");
        f.context.cleanup_thread = [&](auto&) { ++cleaned; };
        f.engine.set_supervisor_call_handler([&](const auto& call, auto& state, auto&) {
            require(call.immediate == 0x80 && state.x[16] == 1, "termination did not issue Darwin exit");
            f.context.request_exit(static_cast<std::uint32_t>(state.x[0]));
            return std::optional(static_cast<std::uint32_t>(state.x[0]));
        });
        const auto status = f.call(kind, {7});
        require(status == 7 && f.context.requested_exit() == 7, "termination status lost");
        require(finalized == (normal ? 1U : 0U) && cleaned == (normal ? 1U : 0U),
            "raw and normal exit cleanup rules wrong");
        require(f.output == (normal ? "hello, world" : quick ? "hello, abc" : "hello, "),
            "only normal exit flushes pending output");
    }
}

void locale_and_scanning() {
    Fixture f;
    const auto locale = f.call("_newlocale", {63, f.string("C"), 0});
    require(locale && f.call("___mb_cur_max_l", {locale}) == 1, "C locale profile missing");
    require(f.call("_isalpha_l", {'A', locale}) == 1 && f.call("_isdigit_l", {'A', locale}) == 0,
        "C character classes wrong");
    require(f.call("_newlocale", {63, f.string("unavailable.UTF-8"), 0}) == 0,
        "unsupported locale accepted");
    // newlocale(3): a NULL name is the C locale (newlocale(LC_ALL_MASK, NULL, NULL)).
    const auto unnamed = f.call("_newlocale", {63, 0, 0});
    require(unnamed && f.call("___mb_cur_max_l", {unnamed}) == 1, "newlocale with a NULL name is not the C locale");
    const auto wide = f.context.allocate_guest(32), byte = f.string("A");
    require(f.call("_mbrtowc_l", {wide, byte, 1, 0, locale}) == 1 && f.engine.read32(wide) == 'A',
        "Darwin wchar conversion wrong");
    const auto high_byte = f.context.allocate_guest(1);
    static_cast<transmute::GuestMemory&>(f.engine).write8(high_byte, 0xff);
    // Darwin C locale ("NONE" encoding) maps 0x80..0xff 1:1.
    require(f.call("_mbrtowc_l", {wide, high_byte, 1, 0, locale}) == 1 && f.engine.read32(wide) == 0xff,
        "Darwin C-locale 8-bit passthrough wrong");
    // UTF-8 locale supports multibyte sequences, rejects invalid bytes with EILSEQ, and reports its name via querylocale.
    const auto utf8_loc = f.call("_newlocale", {63, f.string("en_US.UTF-8"), 0});
    require(utf8_loc && f.call("___mb_cur_max_l", {utf8_loc}) == 4, "UTF-8 locale MB_CUR_MAX wrong");
    require(get(f.engine, f.call("_querylocale", {2, utf8_loc})) == "en_US.UTF-8", "querylocale did not report UTF-8 locale name");
    require(f.call("_mbrtowc_l", {wide, high_byte, 1, 0, utf8_loc}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 92, "invalid UTF-8 byte accepted");
    const auto utf8_str = f.string("\xc3\xa9\xf0\x9f\x98\x80"); // U+00E9 + U+1F600
    const auto mbst = f.context.allocate_guest(128);
    static_cast<transmute::GuestMemory&>(f.engine).fill_bytes(mbst, 0, 128);
    // Split 2-byte UTF-8 sequence across two mbrtowc_l calls.
    require(f.call("_mbrtowc_l", {wide, utf8_str, 1, mbst, utf8_loc}) == UINT64_MAX - 1, "incomplete UTF-8 did not return -2");
    require(f.call("_mbrtowc_l", {wide, utf8_str + 1, 1, mbst, utf8_loc}) == 1 && f.engine.read32(wide) == 0x00e9,
        "split 2-byte UTF-8 decode failed");
    require(f.call("_mbrtowc_l", {wide, utf8_str + 2, 4, mbst, utf8_loc}) == 4 && f.engine.read32(wide) == 0x1f600,
        "4-byte UTF-8 decode failed");
    const auto out_mb = f.context.allocate_guest(8);
    require(f.call("_wcrtomb_l", {out_mb, 0x1f600, mbst, utf8_loc}) == 4 &&
        static_cast<transmute::GuestMemory&>(f.engine).read8(out_mb) == 0xf0 &&
        static_cast<transmute::GuestMemory&>(f.engine).read8(out_mb + 3) == 0x80, "4-byte UTF-8 encode failed");
    require(f.call("_iswalpha_l", {0x00e9, utf8_loc}) == 1 && f.call("_towupper_l", {0x00e9, utf8_loc}) == 0x00c9,
        "UTF-8 Unicode iswalpha/towupper failed");
    require(f.call("_freelocale", {utf8_loc}) == 0, "UTF-8 locale cleanup failed");
    {
        const auto weights = f.context.allocate_guest(12);
        const auto lookup = [&](std::uint64_t address, std::uint64_t handle = 0) {
            f.engine.write32(weights, 0);
            if (handle) f.call("___collate_lookup_l", {address, weights, weights + 4, weights + 8, handle});
            else f.call("___collate_lookup", {address, weights, weights + 4, weights + 8});
            return std::array{f.engine.read32(weights), f.engine.read32(weights + 4), f.engine.read32(weights + 8)};
        };
        require(lookup(high_byte) == std::array{1U, 255U, 0U}, "C lookup read beyond the first unsigned byte");
        require(lookup(f.string("")) == std::array{0U, 0U, 0U}, "empty lookup returned a weight");
        require(f.call("_setlocale", {6, f.string("de_DE.ISO8859-1")}) &&
                f.call("_rpmatch", {f.string("ja")}) == 1 && f.call("_rpmatch", {f.string("No")}) == 0 &&
                get(f.engine, f.call("_nl_langinfo", {54})) == "ja", "German LC_MESSAGES response");
        require(f.call("_setlocale", {6, f.string("C")}) && f.call("_rpmatch", {f.string("j")}) == UINT64_MAX &&
                get(f.engine, f.call("_nl_langinfo", {54})) == "yes", "restoring LC_MESSAGES");
        const auto latin = f.call("_newlocale", {63, f.string("fr_FR.ISO8859-1"), 0});
        require(latin && f.call("_uselocale", {latin}) == UINT64_MAX, "Latin-1 thread locale");
        require(get(f.engine, f.call("_nl_langinfo", {0})) == "ISO8859-1" && f.call("_isalpha", {0xe9}) == 1 &&
                f.call("_toupper", {0xe9}) == 0xc9, "Latin-1 character encoding and case");
        const auto plain = lookup(f.string("ex")), accent = lookup(f.string("\xe9x"));
        require(plain[0] == 1 && plain[1] && plain[2] && accent[1] == plain[1] && accent[2] > plain[2],
            "Latin-1 accent level");
        f.engine.write32(wide, 0xe9);
        f.engine.write32(wide + 4, 0);
        require(lookup(wide, latin) == accent && lookup(wide, UINT64_MAX) == std::array{1U, 233U, 0U},
            "locale-specific wide lookup ignored the explicit locale");
        const auto regex = f.context.allocate_guest(32);
        require(f.call("_regcomp", {regex, f.string("^[[=\xe9=]]$"), 0}) == 0 &&
                f.call("_regexec", {regex, f.string("e"), 0, 0, 0}) == 0 &&
                f.call("_regexec", {regex, f.string("\xc9"), 0, 0, 0}) == 1, "case-sensitive Latin-1 equivalence");
        f.call("_regfree", {regex});
        require(f.call("_regcomp", {regex, f.string("[[=o=]]"), 2}) == 0, "case-insensitive equivalence compile");
        require(f.call("_uselocale", {UINT64_MAX}) == latin, "restore global locale");
        require(f.call("_regexec", {regex, f.string("\xd6"), 0, 0, 0}) == 0 &&
                f.call("_regexec", {regex, f.string("\xba"), 0, 0, 0}) == 0 &&
                f.call("_regexec", {regex, f.string("q"), 0, 0, 0}) == 1, "regex lost its compile-time locale");
        f.call("_regfree", {regex});
        require(f.call("_regcomp", {regex, f.string("[[=o=]]"), 0}) == 0 &&
                f.call("_regexec", {regex, f.string("O"), 0, 0, 0}) == 1 &&
                f.call("_regexec", {regex, f.string("\xf6"), 0, 0, 0}) == 1, "C equivalence folded non-identical bytes");
        f.call("_regfree", {regex});
        f.call("_freelocale", {latin});
        require(f.call("_setlocale", {0, f.string("fr_FR.UTF-8")}) != 0, "UTF-8 global locale");
        const auto utf8_accent = lookup(utf8_str);
        require(utf8_accent[0] == 2 && utf8_accent[1] == accent[1] && utf8_accent[2] == accent[2] &&
                lookup(utf8_str + 2)[0] == 4, "UTF-8 lookup weights or consumed byte count");
        f.context.set_errno(0);
        require(lookup(f.string("\xed\xa0\x80")) == std::array{1U, 237U, 0U} && f.engine.read32(f.call("___error", {})) == 92,
                "UTF-8 invalid scalar fallback");
        const auto left = f.string("\xc3\xa9"), right = f.string("f");
        const auto keys = f.context.allocate_guest(128);
        require(static_cast<std::int32_t>(f.call("_strcoll", {left, right})) < 0 &&
                f.call("_strxfrm", {keys, left, 64}) < 64 && f.call("_strxfrm", {keys + 64, right, 64}) < 64 &&
                get(f.engine, keys) < get(f.engine, keys + 64), "strcoll and transformed sort order disagree");
        require(f.call("_setlocale", {0, f.string("C")}) != 0, "restore C locale");
    }
    const auto integer = f.context.allocate_guest(8), number = f.context.allocate_guest(8);
    const auto word = f.context.allocate_guest(32), count = f.context.allocate_guest(8);
    f.slot(0, integer); f.slot(1, number); f.slot(2, word); f.slot(3, count);
    require(f.call("_sscanf_l", {f.string("-27 1.25 name"), locale, f.string("%d %lf %s%n")}) == 3,
        "checked scanf assignment count wrong");
    require(f.engine.read32(integer) == static_cast<std::uint32_t>(-27) &&
        std::bit_cast<double>(f.engine.read64(number)) == 1.25 && get(f.engine, word) == "name" &&
        f.engine.read32(count) == 13, "scanf destination types/counter wrong");
    const auto wide_format = f.context.allocate_guest(16);
    f.engine.write32(wide_format, '%'); f.engine.write32(wide_format + 4, 'd'); f.engine.write32(wide_format + 8, 0);
    f.slot(0, 27);
    require(f.call("_swprintf", {wide, 8, wide_format}) == 2 && f.engine.read32(wide) == '2' &&
        f.engine.read32(wide + 4) == '7' && f.engine.read32(wide + 8) == 0, "wide formatting used Windows wchar width");
    require(f.call("_freelocale", {locale}) == 0, "locale cleanup failed");
    bool asserted = false;
    try { static_cast<void>(f.call("___assert_rtn", {f.string("main"), f.string("fixture.c"), 27, f.string("value != 0")})); }
    catch (const std::runtime_error& error) {
        const std::string_view message(error.what());
        asserted = message.find("value != 0") != std::string_view::npos && message.find("fixture.c") != std::string_view::npos && message.find("27") != std::string_view::npos;
    }
    require(asserted, "Darwin assertion did not terminate with checked diagnostic");
}

void guest_path_roundtrips() {
    Fixture f;
    const auto directory = f.call("_getcwd", {0, 0});
    const auto guest_directory = get(f.engine, directory);
    require(guest_directory.starts_with('/'), "getcwd returned a host drive-relative guest path");
    require(f.context.map_guest_path && f.context.map_guest_path(guest_directory).lexically_normal() ==
        f.context.working_directory.lexically_normal(), "cwd guestpath failed roundtrip");
    const auto canonical = f.call("_realpath", {f.string("."), 0});
    require(canonical && f.context.map_guest_path(get(f.engine, canonical)) ==
        std::filesystem::canonical(f.context.working_directory), "canonical guestpath failed roundtrip");
#ifdef _WIN32
    require(f.context.map_guest_path("/tmp").lexically_normal() ==
        std::filesystem::temp_directory_path().lexically_normal(), "temporary guest mount incorrect");
    const auto drive = f.context.working_directory.root_path();
    require(f.context.map_guest_path("/") == drive &&
        f.context.map_guest_path(alchemy::guest_path_string(drive)) == drive,
        "guest root/volume mappings incorrect");
#endif
    static_cast<void>(f.call("_free", {directory}));
    static_cast<void>(f.call("_free", {canonical}));
}

std::uint64_t guest_code(Fixture& f, std::initializer_list<std::uint32_t> instructions) {
    const auto address = f.context.allocate_guest(instructions.size() * 4);
    std::uint64_t at = address;
    for (const auto value : instructions) { f.engine.write32(at, value); at += 4; }
    f.engine.set_memory_access(address, true, false, true);
    return address;
}
std::uint64_t symbol(Fixture& f, std::string_view name) {
    const auto value = f.context.resolve(system_library, name);
    require(value.has_value(), "libSystem symbol missing");
    return value->address;
}

void jumps_and_contexts() {
    Fixture f;
    // jumper(buf, setjmp, longjmp): setjmp; longjmp(buf, 7) after clobbering x19; returns x19 - value.
    const auto jumper = guest_code(f, {0xa9bd7bfdU, 0xa90153f3U, 0xa9025bf5U, 0x910003fdU, 0xaa0003f3U, 0xaa0203f5U,
        0xd63f0020U, 0xb50000c0U, 0xaa1303e0U, 0xd2800013U, 0xd28000e1U, 0xd63f02a0U, 0xd4200020U,
        0xcb000260U, 0xd503201fU, 0xa9425bf5U, 0xa94153f3U, 0xa8c37bfdU, 0xd65f03c0U});
    for (const auto& [save, restore] : std::array<std::pair<const char*, const char*>, 3>{{
            {"_setjmp", "_longjmp"}, {"__setjmp", "__longjmp"}, {"_sigsetjmp", "_siglongjmp"}}}) {
        const auto buffer = f.context.allocate_guest(192);
        const std::array arguments{buffer, symbol(f, save), symbol(f, restore)};
        require(f.engine.invoke_callback(jumper, arguments) == buffer - 7, "longjmp did not restore callee-saved state and value");
    }
    bool rejected{};
    try { static_cast<void>(f.call("_longjmp", {f.context.allocate_guest(192), 1})); }
    catch (const std::runtime_error& error) { rejected = std::string(error.what()).find("did not initialize") != std::string::npos; }
    require(rejected, "longjmp accepted an uninitialized jmp_buf");

    // swapper(main, target, swapcontext): x19 = 5 survives a makecontext round trip.
    const auto swapper = guest_code(f, {0xa9be7bfdU, 0xa90153f3U, 0x910003fdU, 0xd28000b3U, 0xd63f0040U,
        0x8b130000U, 0xa94153f3U, 0xa8c27bfdU, 0xd65f03c0U});
    const auto main_context = f.context.allocate_guest(880), target = f.context.allocate_guest(880);
    const auto stack = f.context.allocate_guest(65536);
    std::array<std::uint64_t, 2> received{};
    const auto function = f.context.install_function("test_context_function", [&](auto& s, auto&) {
        received = {s.x[0], s.x[1]}; s.x[0] = 0;
    });
    require(f.call("_getcontext", {target}) == 0, "getcontext");
    f.engine.write64(target + 8, stack); f.engine.write64(target + 16, 65536); f.engine.write64(target + 32, main_context);
    f.slot(0, 11); f.slot(1, 22);
    static_cast<void>(f.call("_makecontext", {target, function, 2}));
    const std::array swap{main_context, target, symbol(f, "_swapcontext")};
    const auto result = f.engine.invoke_callback(swapper, swap);
    require(received[0] == 11 && received[1] == 22, "makecontext arguments");
    require(result == 5, "uc_link did not resume the swapped-out context");
}

void blocks_runtime() {
    Fixture f;
    auto& m = static_cast<transmute::GuestMemory&>(f.engine);
    const auto stack_isa = symbol(f, "__NSConcreteStackBlock"), global_isa = symbol(f, "__NSConcreteGlobalBlock");
    unsigned copies{}, disposals{};
    bool fail_copy{}, fail_dispose{};
    std::uint64_t rejected{};
    const auto copy_helper = f.context.install_function("test_block_copy", [&](auto& s, auto& memory) {
        if (fail_copy) {
            rejected = s.x[0];
            throw std::runtime_error("test block copy failure");
        }
        ++copies; memory.write64(s.x[0] + 32, memory.read64(s.x[1] + 32) + 1); s.x[0] = 0;
    });
    const auto dispose_helper = f.context.install_function("test_block_dispose", [&](auto& s, auto&) {
        const auto address = s.x[0];
        require(f.call("_malloc_size", {address}) == 40 && f.call("__Block_isDeallocating", {address}) &&
                !f.call("__Block_tryRetain", {address}) && !f.call("__Block_copy", {address}),
                "dispose helper saw freed storage or resurrected its block");
        ++disposals;
        if (fail_dispose) throw std::runtime_error("test block dispose failure");
        s.x[0] = 0;
    });
    const auto descriptor = f.context.allocate_guest(32);
    f.engine.write64(descriptor, 0); f.engine.write64(descriptor + 8, 40);
    f.engine.write64(descriptor + 16, copy_helper); f.engine.write64(descriptor + 24, dispose_helper);
    const auto block = f.context.allocate_guest(40);
    f.engine.write64(block, stack_isa); f.engine.write32(block + 8, 1U << 25); f.engine.write32(block + 12, 0);
    f.engine.write64(block + 16, 0x1234); f.engine.write64(block + 24, descriptor); f.engine.write64(block + 32, 41);
    const auto heap = f.call("__Block_copy", {block});
    require(heap && heap != block && f.engine.read64(heap) == symbol(f, "__NSConcreteMallocBlock"), "Block_copy did not move the block to the heap");
    require(f.call("_malloc_size", {heap}) == 40 && !f.call("_malloc_size", {block}), "promoted block has no malloc ownership");
    require(f.engine.read64(heap + 32) == 42 && copies == 1, "Block_copy did not run the copy helper");
    require((f.engine.read32(heap + 8) & 0xfffe) == 2 && (f.engine.read32(heap + 8) & (1U << 24)), "heap block reference count");
    require(f.call("__Block_copy", {heap}) == heap && (f.engine.read32(heap + 8) & 0xfffe) == 4, "Block_copy of a heap block retains it");
    // A collection relinquishes one reference. The remaining owner releases through libSystem.
    f.context.objects().adopt_forwarding(heap, 32, m.read64(heap),
        [&](auto address) { f.call("__Block_copy", {address}); },
        [&](auto address) {
            const auto last = (m.read32(address + 8) & 0xfffe) == 2;
            f.call("__Block_release", {address});
            return last;
        });
    f.context.objects().release(heap);
    require(f.engine.query_region(heap) && f.call("_malloc_size", {heap}) == 40 && f.context.objects().find(heap) &&
            disposals == 0 && copies == 1, "first release freed or recopied the retained block");
    static_cast<void>(f.call("__Block_release", {heap}));
    require(!f.engine.query_region(heap) && !f.call("_malloc_size", {heap}) && !f.context.objects().find(heap) &&
            disposals == 1, "last release left block storage or forwarding state alive");

    fail_copy = true;
    try { f.call("__Block_copy", {block}); }
    catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find("test block copy failure") == std::string_view::npos) throw;
        fail_copy = false;
    }
    require(!fail_copy && rejected && !f.call("_malloc_size", {rejected}) && !f.engine.query_region(rejected) &&
            disposals == 1 && m.read64(block + 32) == 41, "failed copy leaked storage or disposed incomplete captures");
    const auto retry = f.call("__Block_copy", {block});
    bool cleared_associations{};
    f.context.objects().set_association_clearer([&](auto address) {
        cleared_associations = address == retry && f.call("_malloc_size", {address}) == 40;
    });
    fail_dispose = true;
    try { f.call("__Block_release", {retry}); }
    catch (const std::runtime_error& error) {
        if (std::string_view(error.what()).find("test block dispose failure") == std::string_view::npos) throw;
        fail_dispose = false;
    }
    f.context.objects().set_association_clearer({});
    require(!fail_dispose && cleared_associations && copies == 2 && disposals == 2 && !f.call("_malloc_size", {retry}) &&
            !f.engine.query_region(retry), "failed dispose left block ownership or associations alive");
    const auto global = f.context.allocate_guest(32);
    f.engine.write64(global, global_isa); f.engine.write32(global + 8, 1U << 28); f.engine.write64(global + 24, descriptor);
    require(f.call("__Block_copy", {global}) == global, "global blocks are not copied");
    static_cast<void>(f.call("__Block_release", {global}));
    // __block variable without helpers: payload moves to the heap, the stack forwards to it.
    const auto byref = f.context.allocate_guest(32), destination = f.context.allocate_guest(8);
    f.engine.write64(byref, 0); f.engine.write64(byref + 8, byref); f.engine.write32(byref + 16, 0); f.engine.write32(byref + 20, 32);
    f.engine.write64(byref + 24, 0xfeed);
    static_cast<void>(f.call("__Block_object_assign", {destination, byref, 8}));
    const auto moved = f.engine.read64(destination);
    require(moved != byref && f.engine.read64(byref + 8) == moved && f.engine.read64(moved + 8) == moved, "__block forwarding");
    require(f.engine.read64(moved + 24) == 0xfeed, "__block payload copy");
    static_cast<void>(f.call("__Block_object_assign", {destination, byref, 8}));
    require(f.engine.read64(destination) == moved, "second __block capture shares the heap copy");
    static_cast<void>(f.call("__Block_object_dispose", {moved, 8}));
    static_cast<void>(f.call("__Block_object_dispose", {moved, 8}));
    require(f.engine.query_region(moved).has_value(), "__block copy freed while the stack frame still references it");
    static_cast<void>(f.call("__Block_object_dispose", {byref, 8}));
    require(!f.engine.query_region(moved), "__block copy outlived its last reference");
}

void mach_and_identity() {
    Fixture f;
    const std::uint64_t task = 0xa1c1; // mach_task_self_
    const auto name = f.context.allocate_guest(8);
    require(f.call("_semaphore_create", {task, name, 0, 1}) == 0, "semaphore_create");
    const auto semaphore = f.engine.read32(name);
    require(f.call("_semaphore_wait", {semaphore}) == 0, "semaphore permit");
    require(f.call("_semaphore_timedwait", {semaphore, 0}) == 49, "semaphore timed wait expiry");
    require(f.call("_semaphore_signal", {semaphore}) == 0 && f.call("_semaphore_timedwait", {semaphore, 0}) == 0, "semaphore signal");
    require(f.call("_semaphore_destroy", {task, semaphore}) == 0 && f.call("_semaphore_signal", {semaphore}) == 4, "semaphore destroy");
    const auto info = f.context.allocate_guest(64), count = f.context.allocate_guest(4);
    f.engine.write32(count, 12);
    require(f.call("_task_info", {task, 20, info, count}) == 0 && f.engine.read32(count) == 12 && f.engine.read64(info + 8) > 0, "MACH_TASK_BASIC_INFO");
    f.engine.write32(count, 2);
    require(f.call("_task_info", {task, 20, info, count}) == 4, "task_info accepted a short count");
    const auto clock = f.context.allocate_guest(4), time = f.context.allocate_guest(8);
    require(f.call("_host_get_clock_service", {f.call("_mach_host_self", {}), 1, clock}) == 0 &&
        f.call("_clock_get_time", {f.engine.read32(clock), time}) == 0 && f.engine.read32(time) > 1'600'000'000U, "calendar clock");
    require(f.call("_thread_policy_set", {f.call("_mach_thread_self", {}), 4, info, 1}) == 46, "affinity policy is unsupported");
    require(f.call("_task_set_exception_ports", {task, 0x1fe, 0, 1, 0}) == 0 && f.call("_task_set_exception_ports", {task, 0x1fe, 77, 1, 0}) == 46,
        "exception port registration");
    require(f.call("_mach_port_deallocate", {task, f.call("_mach_thread_self", {})}) == 0, "port deallocate");
    const auto versions = f.context.allocate_guest(16);
    f.engine.write32(versions, 1); f.engine.write32(versions + 4, 0x000e0000);
    require(f.call("__availability_version_check", {1, versions}) == 1, "macOS 14.0 available");
    f.engine.write32(versions + 4, 0x000f0000);
    require(f.call("__availability_version_check", {1, versions}) == 0, "macOS 15.0 unavailable");
    const auto uuid = f.context.allocate_guest(16), uuid_text = f.context.allocate_guest(40);
    for (unsigned index = 0; index < 16; ++index) static_cast<transmute::GuestMemory&>(f.engine).write8(uuid + index, static_cast<std::uint8_t>(index * 17));
    static_cast<void>(f.call("_uuid_unparse", {uuid, uuid_text}));
    require(get(f.engine, uuid_text) == "00112233-4455-6677-8899-AABBCCDDEEFF", "uuid_unparse");
    require(f.call("_uuid_parse", {uuid_text, info}) == 0 && f.call("_uuid_compare", {uuid, info}) == 0, "uuid_parse round trip");
    const auto host = f.context.allocate_guest(16);
    require(f.call("_gethostuuid", {host, 0}) == 0 && f.call("_uuid_is_null", {host}) == 0, "gethostuuid");
    // sysctl: values USD and TBB validate.
    const auto value = f.context.allocate_guest(64), length = f.context.allocate_guest(8);
    f.engine.write64(length, 8);
    require(f.call("_sysctlbyname", {f.string("hw.cachelinesize"), value, length, 0, 0}) == 0 &&
        f.engine.read64(value) == 128 && f.engine.read64(length) == 8, "hw.cachelinesize");
    f.engine.write64(length, 4);
    require(f.call("_sysctlbyname", {f.string("hw.ncpu"), value, length, 0, 0}) == 0 && f.engine.read32(value) >= 1, "hw.ncpu");
    const auto mib = f.context.allocate_guest(8), mib_count = f.context.allocate_guest(8);
    f.engine.write64(mib_count, 2);
    require(f.call("_sysctlnametomib", {f.string("hw.physicalcpu"), mib, mib_count}) == 0, "sysctlnametomib");
    f.engine.write64(length, 4);
    require(f.call("_sysctl", {mib, 2, value, length, 0, 0}) == 0 && f.engine.read32(value) >= 1, "sysctl private MIB");
    for (const auto* feat : {"hw.optional.armv8_1_atomics", "hw.optional.arm.FEAT_LSE", "hw.optional.arm.FEAT_DotProd",
                             "hw.optional.arm.FEAT_LRCPC", "hw.optional.arm.FEAT_FRINTTS", "hw.optional.arm.FEAT_PMULL",
                             "hw.optional.arm.FEAT_JSCVT", "hw.optional.arm.FEAT_I8MM", "hw.optional.arm.FEAT_FHM",
                             "hw.optional.arm.FEAT_SHA3", "hw.optional.arm.FEAT_SHA512"}) {
        f.engine.write64(length, 4);
        require(f.call("_sysctlbyname", {f.string(feat), value, length, 0, 0}) == 0 && f.engine.read32(value) == 1, feat);
    }
    f.engine.write64(length, 4);
    require(f.call("_sysctlbyname", {f.string("hw.optional.arm.FEAT_SVE"), value, length, 0, 0}) == 0 &&
        f.engine.read32(value) == 0, "hw.optional.arm.FEAT_SVE absent");
    require(f.call("_sysctlbyname", {f.string("hw.nonexistent"), value, length, 0, 0}) == UINT64_MAX, "unknown sysctl");
    // passwd for the virtual user.
    const auto record = f.call("_getpwuid", {f.call("_getuid", {})});
    require(record && get(f.engine, f.engine.read64(record)) == "alchemy" && !get(f.engine, f.engine.read64(record + 48)).empty(), "getpwuid");
    const auto storage = f.context.allocate_guest(4096), passwd = f.context.allocate_guest(72), out = f.context.allocate_guest(8);
    require(f.call("_getpwuid_r", {1000, passwd, storage, 4096, out}) == 0 && f.engine.read64(out) == passwd, "getpwuid_r");
    require(f.call("_getpwuid_r", {1000, passwd, storage, 4, out}) == 34, "getpwuid_r ERANGE");
}

void patterns_and_directories() {
    Fixture f;
    require(f.call("_fnmatch", {f.string("*.txt"), f.string("a.txt"), 0}) == 0, "fnmatch star");
    require(f.call("_fnmatch", {f.string("*"), f.string("a/b"), 2}) == 1, "FNM_PATHNAME star stops at slash");
    require(f.call("_fnmatch", {f.string("*/b"), f.string("a/b"), 2}) == 0, "FNM_PATHNAME components");
    require(f.call("_fnmatch", {f.string("*"), f.string(".hidden"), 4}) == 1, "FNM_PERIOD");
    require(f.call("_fnmatch", {f.string("*/*"), f.string("a/.b"), 6}) == 1, "FNM_PERIOD after a separator");
    require(f.call("_fnmatch", {f.string("[a-c]x[!0-9]"), f.string("bxz"), 0}) == 0, "fnmatch brackets");
    require(f.call("_fnmatch", {f.string("A*"), f.string("abc"), 16}) == 0, "FNM_CASEFOLD");
    // Backtracking: a later star takes over (one backtrack point), escapes, FNM_LEADING_DIR.
    require(f.call("_fnmatch", {f.string("*ab*cd"), f.string("xxabyyabzzcd"), 0}) == 0, "two stars");
    require(f.call("_fnmatch", {f.string("a*b?c"), f.string("axxbyc"), 0}) == 0 && f.call("_fnmatch", {f.string("a*b?c"), f.string("axxbc"), 0}) == 1,
            "star then question mark");
    require(f.call("_fnmatch", {f.string("*\\*"), f.string("ab*"), 0}) == 0 && f.call("_fnmatch", {f.string("*\\*"), f.string("ab"), 0}) == 1,
            "an escaped star");
    require(f.call("_fnmatch", {f.string("a*/c"), f.string("ab/x/c"), 2}) == 1, "FNM_PATHNAME star does not take a slash when backtracking");
    require(f.call("_fnmatch", {f.string("a*"), f.string("ab/c"), 2 | 8}) == 0, "FNM_LEADING_DIR");
    // glob's pathological pattern: 30 stars against 100 'a's is immediate (the recursion took C(n + k, k) steps).
    std::string stars, name(100, 'a');
    for (int index = 0; index < 30; ++index) stars += "a*";
    require(f.call("_fnmatch", {f.string(stars + "b"), f.string(name), 0}) == 1 && f.call("_fnmatch", {f.string(stars), f.string(name), 0}) == 0,
            "a pathological pattern");
    const auto regex = f.context.allocate_guest(32), matches = f.context.allocate_guest(64);
    require(f.call("_regcomp", {regex, f.string("^a(b+)c$"), 1}) == 0 && f.engine.read64(regex + 8) == 1, "ERE compile");
    require(f.call("_regexec", {regex, f.string("abbbc"), 2, matches, 0}) == 0, "ERE match");
    require(f.engine.read64(matches + 16) == 1 && f.engine.read64(matches + 24) == 4, "ERE group offsets");
    require(f.call("_regexec", {regex, f.string("ac"), 0, 0, 0}) == 1, "REG_NOMATCH");
    static_cast<void>(f.call("_regfree", {regex}));
    require(f.call("_regcomp", {regex, f.string("a\\(b*\\)c"), 0}) == 0 && f.call("_regexec", {regex, f.string("xabbc"), 0, 0, 0}) == 0, "BRE");
    static_cast<void>(f.call("_regfree", {regex}));
    require(f.call("_regcomp", {regex, f.string("a("), 1}) == 8, "REG_EPAREN");
    const auto message = f.context.allocate_guest(128);
    require(f.call("_regerror", {8, regex, message, 128}) > 1 && get(f.engine, message) == "parentheses not balanced", "regerror");
    require(f.call("_regcomp", {regex, f.string("^b"), 9}) == 0 && f.call("_regexec", {regex, f.string("a\nb"), 0, 0, 0}) == 0, "REG_NEWLINE anchors");
    static_cast<void>(f.call("_regfree", {regex}));
    require(f.call("_regncomp", {regex, f.string("([[:digit:]])\\2!"), 15, 1}) == 0, "length-delimited ERE compile");
    const auto digits = f.string("x529");
    f.engine.write64(matches, 1);
    f.engine.write64(matches + 8, 1);
    require(f.call("_regnexec", {regex, digits, 2, 2, matches, 4}) == 0 &&
            f.engine.read64(matches) == 1 && f.engine.read64(matches + 8) == 3 &&
            f.engine.read64(matches + 16) == 1 && f.engine.read64(matches + 24) == 2,
            "regnexec did not apply REG_STARTEND offset to its explicit length and captures");
    require(f.call("_regexec", {regex, digits, 1ULL << 60, matches, 0}) == 16,
            "regexec accepted an overflowing match buffer length");
    static_cast<void>(f.call("_regfree", {regex}));
    require(f.call("_regcomp", {regex, f.string("\\(xy\\)\\1\\0"), 4}) == 0 &&
            f.call("_regexec", {regex, f.string("xyxy0"), 1, 0, 0}) == 0 &&
            f.call("_regexec", {regex, f.string("xyxy1"), 0, 0, 0}) == 1,
            "REG_NOSUB suppressed a BRE backreference or changed a quoted zero");
    static_cast<void>(f.call("_regfree", {regex}));
    require(f.call("_regcomp", {regex, f.string("x\\{2,256\\}"), 0}) == 18, "BRE repetition limit");

    const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto directory = std::filesystem::temp_directory_path() / ("alchemy-glob-" + unique);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { std::error_code ignored; std::filesystem::remove_all(path, ignored); } } cleanup{directory};
    std::filesystem::create_directories(directory / "sub");
    for (const auto name : {"b.txt", "a.txt", "c.dat", ".hidden.txt"}) { std::ofstream file(directory / name); file << name; }
    const auto guest = alchemy::guest_path_string(directory);
    const auto results = f.context.allocate_guest(88);
    f.engine.fill_bytes(results, 0, 88);
    { const auto code = f.call("_glob", {f.string(guest + "/*.txt"), 0, 0, results}); require(code == 0 && f.engine.read64(results) == 2, "glob matches " + std::to_string(code) + " " + std::to_string(f.engine.read64(results)) + " " + guest); }
    const auto paths = f.engine.read64(results + 32);
    require(get(f.engine, f.engine.read64(paths)) == guest + "/a.txt" && get(f.engine, f.engine.read64(paths + 8)) == guest + "/b.txt" &&
        f.engine.read64(paths + 16) == 0, "glob sorted results");
    require(f.call("_glob", {f.string(guest + "/*.dat"), 1, 0, results}) == 0 && f.engine.read64(results) == 3, "GLOB_APPEND");
    require(f.call("_glob", {f.string(guest + "/{a,c}.*"), 0x80 | 1, 0, results}) == 0 && f.engine.read64(results) == 5, "GLOB_BRACE");
    static_cast<void>(f.call("_globfree", {results}));
    require(f.engine.read64(results) == 0 && f.engine.read64(results + 32) == 0, "globfree");
    require(f.call("_glob", {f.string(guest + "/*.none"), 0, 0, results}) == static_cast<std::uint32_t>(-3), "GLOB_NOMATCH");
    require(f.call("_glob", {f.string(guest + "/*/"), 8, 0, results}) == 0 && f.engine.read64(results) == 1 &&
        get(f.engine, f.engine.read64(f.engine.read64(results + 32))) == guest + "/sub/", "glob directories with GLOB_MARK");
    static_cast<void>(f.call("_globfree", {results}));

    const auto list = f.context.allocate_guest(8);
    const auto count = f.call("_scandir", {f.string(guest), list, 0, symbol(f, "_alphasort")});
    require(count == 7, "scandir includes both dot entries and the five files and directories");
    const auto array = f.engine.read64(list);
    require(get(f.engine, f.engine.read64(array) + 21) == "." && get(f.engine, f.engine.read64(array + 8) + 21) == ".." &&
        get(f.engine, f.engine.read64(array + 16) + 21) == ".hidden.txt" && get(f.engine, f.engine.read64(array + 48) + 21) == "sub", "scandir alphasort order");
    for (std::uint64_t index = 0; index < count; ++index) static_cast<void>(f.call("_free", {f.engine.read64(array + index * 8)}));
    static_cast<void>(f.call("_free", {array}));

    const auto stats = f.context.allocate_guest(2168);
    require(f.call("_statfs", {f.string(guest), stats}) == 0 && f.engine.read32(stats) == 4096 && f.engine.read64(stats + 8) > 0 &&
        !get(f.engine, stats + 72).empty() && !get(f.engine, stats + 88).empty(), "statfs");
    require(f.call("_renamex_np", {f.string(guest + "/a.txt"), f.string(guest + "/b.txt"), 4}) == UINT64_MAX &&
        f.engine.read32(f.context.current_thread()->errno_address) == 17, "RENAME_EXCL refuses an existing target");
    require(f.call("_renamex_np", {f.string(guest + "/a.txt"), f.string(guest + "/d.txt"), 4}) == 0 &&
        std::filesystem::exists(directory / "d.txt"), "RENAME_EXCL rename");
    const auto times = f.context.allocate_guest(32);
    f.engine.write64(times, 1'000'000'000); f.engine.write64(times + 8, 0); f.engine.write64(times + 16, 1'500'000'000); f.engine.write64(times + 24, 0);
    const auto descriptor = f.call("_open", {f.string(guest + "/d.txt"), 0});
    require(f.call("_futimens", {descriptor, times}) == 0 && f.call("_close", {descriptor}) == 0, "futimens");
    const auto modified = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::clock_cast<std::chrono::system_clock>(std::filesystem::last_write_time(directory / "d.txt")).time_since_epoch()).count();
    require(modified == 1'500'000'000, "futimens modification time");
    require(f.call("_copyfile", {f.string(guest + "/d.txt"), f.string(guest + "/e.txt"), 0, 8}) == 0 && std::filesystem::file_size(directory / "e.txt") == 5, "copyfile data");
#ifdef _WIN32
    // Extended attributes are NTFS streams: a fresh file has none.
    require(f.call("_listxattr", {f.string(guest + "/d.txt"), 0, 0, 0}) == 0, "listxattr of a file without attributes");
#else
    const auto xattr_count = f.call("_listxattr", {f.string(guest + "/d.txt"), 0, 0, 0});
    require(xattr_count == 0 || (xattr_count == UINT64_MAX && f.engine.read32(f.context.current_thread()->errno_address) == 45),
            "listxattr of a fresh file (0 or ENOTSUP)");
#endif
    const auto directory_stream = f.call("_opendir", {f.string(guest)});
    const auto entry = f.context.allocate_guest(1048), result = f.context.allocate_guest(8);
    unsigned entries{};
    while (f.call("_readdir_r", {directory_stream, entry, result}) == 0 && f.engine.read64(result)) {
        if (entries < 2) require(get(f.engine, entry + 21) == (entries ? ".." : ".") &&
                                 static_cast<transmute::GuestMemory&>(f.engine).read8(entry + 20) == 4,
            "readdir_r returns dot entries as directories");
        ++entries;
    }
    require(entries == 8 && f.call("_closedir", {directory_stream}) == 0, "readdir_r");
}

void libc_leftovers() {
    Fixture f;
    require(f.call("_abs", {static_cast<std::uint32_t>(-5)}) == 5, "abs");
    require(f.call("_div", {static_cast<std::uint32_t>(-7), 2}) == (static_cast<std::uint32_t>(-3) | (static_cast<std::uint64_t>(static_cast<std::uint32_t>(-1)) << 32)), "div");
    static_cast<void>(f.call("_srand", {1}));
    require(f.call("_rand", {}) == 16807 && f.call("_rand", {}) == 282475249, "Darwin rand sequence");
    const auto clock = f.context.allocate_guest(8), buffer = f.context.allocate_guest(32);
    f.engine.write64(clock, 0);
    require(f.call("_ctime_r", {clock, buffer}) == buffer && get(f.engine, buffer).size() == 25, "ctime_r");
    const auto tm = f.context.allocate_guest(64);
    f.engine.fill_bytes(tm, 0, 64);
    f.engine.write32(tm + 12, 16); f.engine.write32(tm + 16, 8); f.engine.write32(tm + 20, 73); f.engine.write32(tm + 24, 0);
    f.engine.write32(tm + 8, 1); f.engine.write32(tm + 4, 3); f.engine.write32(tm, 52);
    require(get(f.engine, f.call("_asctime", {tm})) == "Sun Sep 16 01:03:52 1973\n", "asctime");
    require(f.engine.read32(symbol(f, "_sys_nerr")) == 108, "sys_nerr includes ENOTCAPABLE");
    require(get(f.engine, f.engine.read64(symbol(f, "_sys_errlist") + 8)) == "Operation not permitted" &&
            get(f.engine, f.engine.read64(symbol(f, "_sys_errlist") + 106 * 8)) == get(f.engine, f.call("_strerror", {106})), "sys_errlist");
    const auto capability_error = f.engine.read64(symbol(f, "_sys_errlist") + 107 * 8);
    require(f.call("_strerror", {107}) == capability_error &&
            get(f.engine, capability_error) == "Capabilities insufficient", "strerror uses the last sys_errlist entry");
    require(f.call("_strerror_r", {108, buffer, 32}) == 22 && get(f.engine, buffer) == "Unknown error: 108",
            "first unknown error after ENOTCAPABLE");
    require(f.engine.read32(symbol(f, "__res") + 8) == 0, "_res is an uninitialized res_state (no RES_INIT)");
    require(f.call("_strtoumax", {f.string("18446744073709551615"), 0, 10}) == UINT64_MAX, "strtoumax");
    const auto block = f.call("_malloc", {100});
    const auto stats = f.context.allocate_guest(32);
    static_cast<void>(f.call("_malloc_zone_statistics", {f.call("_malloc_default_zone", {}), stats}));
    require(f.engine.read32(stats) >= 1 && f.engine.read64(stats + 8) >= 100, "malloc_zone_statistics");
    static_cast<void>(f.call("_free", {block}));
    // popen runs the built-in shell in a child Alchemy process (alchemy_process_model
    // covers that); this host test checks argument validation only.
    require(f.call("_popen", {f.string("ls"), f.string("x")}) == 0 && f.engine.read32(f.context.current_thread()->errno_address) == 22, "popen invalid mode EINVAL");
    const auto frames = f.context.allocate_guest(16);
    f.engine.write64(frames, 0x1234); f.engine.write64(frames + 8, 0x5678);
    const auto symbols = f.call("_backtrace_symbols", {frames, 2});
    require(symbols && get(f.engine, f.engine.read64(symbols + 8)).find("0x0000000000005678") != std::string::npos, "backtrace_symbols");
    static_cast<void>(f.call("_free", {symbols}));
    const auto region = f.context.allocate_guest(65536), residency = f.context.allocate_guest(4);
    const auto cache = (region + 16383) & ~16383ULL;
    require(f.call("_mincore", {cache, 1, residency}) == 0 && static_cast<transmute::GuestMemory&>(f.engine).read8(residency) == 1, "mincore");
    require(f.call("_mincore", {cache + 1, 1, residency}) == UINT64_MAX, "mincore alignment");
    require(f.call("_posix_madvise", {cache, 16384, 4}) == 0 && f.call("_posix_madvise", {cache, 16384, 9}) == 22, "posix_madvise");
    static_cast<void>(f.call("_sys_icache_invalidate", {cache, 16}));
}

void compiled_fixture(const std::filesystem::path& program) {
#ifdef _WIN32
    for (const auto jit : {false, true})
#else
    for (const auto jit : {false})
#endif
        for (const auto rebased : {false, true}) {
        std::string output, error_output;
        alchemy::RunOptions options;
        options.jit = jit;
        options.jit_stats = jit;
        options.load_base = rebased ? std::optional<std::uint64_t>(0x180000000ULL) : std::nullopt;
        const auto unique = std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
        const auto path = std::filesystem::temp_directory_path() / ("alchemy-services-guest-" + unique + ".bin");
        const std::array arguments{utf8(path)};
        const auto result = alchemy::run_program(program, arguments, options,
            [&output, &error_output](unsigned descriptor, auto bytes) {
                require(descriptor == 1 || descriptor == 2, "compiled service output descriptor wrong");
                (descriptor == 1 ? output : error_output).append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
                return alchemy::OutputResult{bytes.size(), 0};
            });
        require(result.exit_code == 0, "compiled C service fixture failed with exit " + std::to_string(result.exit_code));
        require(output == "services passed\nservices finalized\n", "compiled service/finalizer output wrong");
        require(error_output.empty(), "compiled service fixture wrote stderr");
        if (jit) require(result.jit.native_guest_instructions != 0, "service fixture did not execute translated code");
    }
}

} // namespace

// rename(2) of a link onto a link and unlink(2) of a link inside an Alchemy root, as Chromium's updater uses them
// ("Current" replaced by renaming a fresh "NewCurrent" link onto it), also for a link this process has no record
// of (another process made it).
void runtime_link_renames() {
    const auto base = std::filesystem::temp_directory_path() /
        ("alchemy-runtime-links-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto root = alchemy::create_alchemy_root(base);
    struct Cleanup { std::filesystem::path path; ~Cleanup() { alchemy::clear_alchemy_root(); std::error_code e; std::filesystem::remove_all(path, e); } } cleanup{base};
    alchemy::configure_alchemy_root(root);
    const auto folder = root / "Users" / "links";
    std::filesystem::create_directories(folder / "152");
    std::ofstream(folder / "152" / "marker") << "x";
    Fixture f;
    const auto current = f.string("/Users/links/Current"), fresh = f.string("/Users/links/NewCurrent"), target = f.string("152");
    std::error_code error;
    const auto present = [&](std::string_view name) { return std::filesystem::exists(std::filesystem::symlink_status(folder / name, error)); };
    require(f.call("_symlink", {target, fresh}) == 0 && f.call("_symlink", {target, current}) == 0, "two links to one directory");
    require(f.call("_rename", {fresh, current}) == 0, "rename of a link onto a link");
    require(!present("NewCurrent") && std::filesystem::is_regular_file(folder / "Current" / "marker"), "the renamed link replaced the other");
    const auto text = f.context.allocate_guest(64);
    require(f.call("_readlink", {current, text, 64}) == 3, "the moved link keeps its text");
    require(f.call("_unlink", {current}) == 0 && !present("Current") && std::filesystem::is_regular_file(folder / "152" / "marker"),
            "unlink removes the link, not its target");
    // A link without a record here: unlink still removes the link itself.
    require(f.call("_symlink", {target, current}) == 0, "the link again");
    std::filesystem::remove(root / ".alchemy" / "links" / "runtime.tsv");
    alchemy::configure_alchemy_root(root);
    require(f.call("_unlink", {current}) == 0 && !present("Current") && std::filesystem::is_regular_file(folder / "152" / "marker"),
            "unlink of a link another process made");
}

// Under an Alchemy root, /Volumes holds an entry per host drive, and names relative to descriptors opened as "/"
// and "/Volumes" are guest paths: they reach the host drives (not <root>/.alchemy/Volumes, not the drive's root).
void volumes_lookups() {
    const auto base = std::filesystem::temp_directory_path() /
        ("alchemy-volumes-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    const auto root = alchemy::create_alchemy_root(base / "root");
    struct Cleanup { std::filesystem::path path; ~Cleanup() { alchemy::clear_alchemy_root(); std::error_code e; std::filesystem::remove_all(path, e); } } cleanup{base};
    alchemy::configure_alchemy_root(root);
    const auto work = base / "work";
    std::filesystem::create_directories(work);
    std::ofstream(work / "input.txt") << "x";
    Fixture f;
    {
        const auto info = f.context.allocate_guest(144);
        const auto file = f.string(alchemy::guest_path_string(work / "permissions"));
        const auto renamed = f.string(alchemy::guest_path_string(work / "moved"));
        std::ofstream(work / "permissions") << "ordinary text";
        const auto fd = f.call("_open", {file, 0});
        require(fd < 1024 && f.call("_chflags", {file, 1}) == 0 && f.call("_fstat", {fd, info}) == 0 &&
                f.engine.read32(info + 116) == 1, "UF_NODUMP must reach an existing descriptor");
        require(f.call("_fchmod", {fd, 0710}) == 0 && f.call("_access", {file, 1}) == 0 &&
                f.call("_stat", {file, info}) == 0 && (f.engine.read32(info + 4) & 0777U) == 0710 &&
                f.engine.read32(info + 116) == 1, "chmod lost flags or treated X_OK as a binary format test");
        require(f.call("_fchflags", {fd, 0x8001}) == 0 && f.call("_lstat", {file, info}) == 0 &&
                f.engine.read32(info + 116) == 0x8001 && (f.engine.read32(info + 4) & 0777U) == 0710,
                "stat combined flags and mode");
        require(f.call("_chflags", {file, 2}) == UINT64_MAX && f.engine.read32(f.call("___error", {})) == 45 &&
                f.call("_stat", {file, info}) == 0 && f.engine.read32(info + 116) == 0x8001,
                "unsupported flags partially changed metadata");
        require(f.call("_lchflags", {file, 1}) == 0 && f.call("_listxattr", {file, 0, 0, 0}) == 0,
                "private metadata leaked into listxattr");
        require(f.call("_rename", {file, renamed}) == 0 &&
                f.call("_stat", {renamed, info}) == 0 && f.engine.read32(info + 116) == 1 &&
                (f.engine.read32(info + 4) & 0777U) == 0710, "rename dropped metadata");
        std::ofstream(work / "permissions") << "replacement";
        require(f.call("_fchmod", {fd, 0700}) == 0 && f.call("_close", {fd}) == 0 &&
                f.call("_stat", {renamed, info}) == 0 && (f.engine.read32(info + 4) & 0777U) == 0700,
                "fchmod lost track of the renamed file");
        require(f.call("_stat", {file, info}) == 0 && !f.engine.read32(info + 116) &&
                !(f.engine.read32(info + 4) & 0111U), "replacement inherited stale path metadata");
        require(f.call("_chmod", {renamed, 0200}) == 0 && f.call("_access", {renamed, 1}) == UINT64_MAX &&
                f.call("_open", {renamed, 0}) == UINT64_MAX && f.engine.read32(f.call("___error", {})) == 13,
                "recorded mode did not deny read and execute");
        require(f.call("_chmod", {renamed, 0601}) == 0 && f.call("_access", {renamed, 1}) == UINT64_MAX,
                "an owner should not use other execute permission");
        // A second process sees the file's metadata and distinguishes real
        // from effective credentials when only the other execute bit is set.
        transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
        alchemy::ProcessContext process{engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; }};
        process.environment = {"ALCHEMY_SUPERUSER=1"};
        alchemy::DarwinServices services{process};
        const auto target = process.allocate_guest(4096);
        put(engine, target, alchemy::guest_path_string(work / "moved"));
        const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> args) {
            const auto symbol = process.resolve(system_library, name);
            require(symbol.has_value(), "credential test symbol");
            return engine.invoke_callback(symbol->address, std::span(args.begin(), args.size()));
        };
        require(call("_seteuid", {1000}) == 0 && call("_access", {target, 1}) == 0 &&
                call("_faccessat", {static_cast<std::uint64_t>(-2), target, 1, 0x10}) == UINT64_MAX,
                "AT_EACCESS did not select the effective uid");
        require(f.call("_chmod", {renamed, 0600}) == 0 && call("_access", {target, 1}) == UINT64_MAX,
                "root executed an ordinary file without execute permission");
    }
    const auto resolved = f.context.allocate_guest(1024);
    const auto frameworks = "/System/Library/Frameworks";
    require(!std::filesystem::exists(root / "System") && !alchemy::guest_root_host_path(frameworks) &&
        get(f.engine, f.call("_realpath", {f.string(frameworks), resolved})) == frameworks, "initialized System framework directory");
    const auto status = f.context.allocate_guest(144);
    const auto system_library = f.string("/System/Library");
    require(f.call("_lstat", {system_library, status}) == 0 && (f.engine.read32(status + 4) & 0xffff) == 0040555 &&
        f.call("_access", {system_library, 5}) == 0, "guest System directory is readable and searchable");
    const auto inode = f.engine.read64(status + 8);
    const auto fd = f.call("_open", {system_library, 0});
    require(fd < 1024 && f.call("_fstat", {fd, status}) == 0 && f.engine.read64(status + 8) == inode &&
        f.call("_fstatat", {fd, f.string("Frameworks"), status, 0}) == 0 && f.engine.read64(status + 8) != inode &&
        f.call("_close", {fd}) == 0, "System descriptor and relative framework lookup preserve identity");
    require(f.call("_access", {system_library, 2}) == UINT64_MAX && f.call("_rmdir", {system_library}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 30, "System directory is read-only");
    std::filesystem::create_directories(root / "System" / "Library" / "Unrelated");
    require(f.call("_stat", {f.string("/System/Library/Unrelated"), status}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 2, "System ignores writable files in the application root");
    const auto library = f.call("_opendir", {f.string("/System/Library")});
    require(library != 0, "guest can list its own System/Library");
    bool listed = false;
    while (const auto entry = f.call("_readdir", {library})) {
        require(get(f.engine, entry + 21) != "Unrelated", "guest System listing included application files");
        if (get(f.engine, entry + 21) == "Frameworks" &&
            static_cast<transmute::GuestMemory&>(f.engine).read8(entry + 20) == 4) listed = true;
    }
    require(f.call("_closedir", {library}) == 0 && listed, "System/Library lists the Frameworks directory");
    const auto list_root = [&](std::uint64_t stream) {
        require(stream != 0, "open a guest root stream");
        unsigned bin = 0, usr = 0, system_count = 0;
        while (const auto item = f.call("_readdir", {stream})) {
            const auto name = get(f.engine, item + 21);
            if (name == "bin") ++bin;
            else if (name == "usr") ++usr;
            else if (name == "System") ++system_count;
            else continue;
            require(static_cast<transmute::GuestMemory&>(f.engine).read8(item + 20) == 4, "mounted paths must have DT_DIR type");
        }
        require(bin == 1 && usr == 1 && system_count == 1, "the guest root must list its mounts exactly once");
        const auto descriptor = f.call("_dirfd", {stream});
        require(f.call("_fstatat", {descriptor, f.string("System/Library"), status, 0}) == 0 &&
                f.call("_closedir", {stream}) == 0, "root stream descriptor preserves guest mount lookup");
    };
    list_root(f.call("_opendir", {f.string("/")}));
    const auto root_at = f.call("_openat", {UINT64_MAX, f.string("/"), 0x100000});
    list_root(f.call("_fdopendir", {root_at}));
    const auto stream_fd = f.call("_open", {system_library, 0x100000});
    const auto alias_fd = f.call("_dup", {stream_fd});
    const auto basep = f.context.allocate_guest(8);
    const auto entries = [&](std::uint64_t descriptor, std::uint64_t bytes) {
        return f.call("___getdirentries64", {descriptor, resolved, bytes, basep});
    };
    require(stream_fd < 1024 && alias_fd < 1024 && entries(stream_fd, 1) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 22 &&
        entries(stream_fd, 24) == 24 && get(f.engine, resolved + 21) == "." && !f.engine.read64(basep) &&
        entries(alias_fd, 24) == 24 && get(f.engine, resolved + 21) == ".." && f.engine.read64(basep) == 1,
        "raw directory reads share a cursor across dup and keep it on a short buffer");
    require(f.call("___getdirentries64", {alias_fd, 0, 1024, basep}) == UINT64_MAX &&
        f.engine.read32(f.call("___error", {})) == 14 &&
        entries(stream_fd, 1024) >= 32 && f.engine.read64(basep) == 2 && get(f.engine, resolved + 21) == "Frameworks" &&
        !entries(alias_fd, 1024) && f.call("_lseek", {alias_fd, 0, 0}) == 0 &&
        entries(stream_fd, 24) == 24 && get(f.engine, resolved + 21) == ".",
        "raw directory reads see virtual entries, preserve the cursor on EFAULT and honor rewind");
    require(f.call("_close", {alias_fd}) == 0 && f.call("_close", {stream_fd}) == 0, "close directory duplicates");
    const auto reopened = f.call("_open", {system_library, 0x100000});
    require(reopened < 1024 && entries(reopened, 24) == 24 && !f.engine.read64(basep) &&
        get(f.engine, resolved + 21) == "." && f.call("_close", {reopened}) == 0,
        "a new directory open has its own cursor");
    const auto users = f.string("/Users/");
    const auto dir_fd = f.call("_open", {users, 0});
    require(dir_fd < 1024 && f.call("_chdir", {users}) == 0 &&
        get(f.engine, f.call("_getcwd", {resolved, 1024})) == "/Users" &&
        f.call("_chdir", {system_library}) == 0 && f.call("_fchdir", {dir_fd}) == 0 &&
        get(f.engine, f.call("_getcwd", {resolved, 1024})) == "/Users" &&
        f.call("_close", {dir_fd}) == 0, "chdir and fchdir publish the same physical directory as realpath");
    require(f.call("_symlink", {f.string("../usr/bin"), f.string("/Users/tools")}) == 0 &&
        get(f.engine, f.call("_realpath", {f.string("/Users/tools/uname"), resolved})) == "/usr/bin/uname",
        "realpath reaches a virtual program through a directory link");
    const auto users_fd = f.call("_open", {f.string("/Users"), 0});
    const auto tools = f.string("tools");
    const auto link_text = f.string("..........");
    require(users_fd < 1024 && f.call("_readlinkat", {users_fd, tools, link_text, 10}) == 10 &&
        get(f.engine, link_text) == "../usr/bin" && f.call("_unlinkat", {users_fd, tools, 0}) == 0 &&
        f.call("_close", {users_fd}) == 0 && std::filesystem::is_directory(root / "usr" / "bin"),
        "readlinkat and unlinkat use the link itself and preserve its directory target");
    const auto guest_work = alchemy::guest_path_string(work);   // /Volumes/<drive>/... on Windows
#ifndef _WIN32
    if (!guest_work.starts_with("/Volumes/")) return;
#endif
    require(guest_work.starts_with("/Volumes/"), "the work directory's guest path");
    const auto drive = guest_work.substr(9, 1);
    const auto stat_buffer = f.context.allocate_guest(144);
    const auto root_fd = f.call("_open", {f.string("/"), 0});
    const auto volumes_fd = f.call("_open", {f.string("/Volumes"), 0});
    require(root_fd < 1024 && volumes_fd < 1024, "open / and /Volumes");
    require(f.call("_fstatat", {root_fd, f.string(guest_work.substr(1) + "/input.txt"), stat_buffer, 0}) == 0,
        "fstatat from / reaches the drive under Volumes");
    require(f.call("_fstatat", {volumes_fd, f.string(guest_work.substr(9) + "/input.txt"), stat_buffer, 0}) == 0,
        "fstatat from /Volumes reaches the drive");
    require(f.call("_mkdirat", {volumes_fd, f.string(guest_work.substr(9) + "/made"), 0755}) == 0 && std::filesystem::is_directory(work / "made"),
        "mkdirat from /Volumes creates on the drive");
    std::error_code error;
    require(std::filesystem::is_directory(root / ".alchemy" / "Volumes" / drive) &&
        std::filesystem::is_empty(root / ".alchemy" / "Volumes" / drive, error), "/Volumes lists the drive, and nothing is created below it");
    require(get(f.engine, f.call("_realpath", {f.string("/Volumes"), resolved})) == "/Volumes" &&
        get(f.engine, f.call("_realpath", {f.string("/Volumes/" + drive), resolved})) == "/Volumes/" + drive, "realpath of /Volumes and a drive");
    static_cast<void>(f.call("_close", {root_fd}));
    static_cast<void>(f.call("_close", {volumes_fd}));
}

// A freed block with its own guest mapping stays readable for a while (libmalloc keeps freed medium and large
// blocks' pages), until 64 MiB of later frees push it out.
void freed_large_blocks() {
    Fixture f;
    auto& memory = static_cast<transmute::GuestMemory&>(f.engine);
    const auto block = f.call("_malloc", {300 * 1024});
    memory.write8(block + 1000, 0x5a);
    f.call("_free", {block});
    require(memory.read8(block + 1000) == 0x5a, "a freed 300 KiB block is still readable");
    for (int index = 0; index < 70; ++index) f.call("_free", {f.call("_malloc", {1024 * 1024})});
    std::string fault;
    try { static_cast<void>(memory.read8(block + 1000)); } catch (const std::exception& error) { fault = error.what(); }
    require(!fault.empty(), "64 MiB of later frees unmap the oldest freed block");
    // The release is on record, for fx's fault message (released_ranges.hpp).
    const auto released = alchemy::released_ranges::find(block + 1000);
    require(released && released->first.address == block && released->first.size >= 300 * 1024, "the released mapping is on record");
    // Unmapped buffer validation fails with EFAULT (also exercises ALCHEMY_TRACE_EFAULT when enabled).
    require(f.call("_write", {1, 0x1000, 16}) == UINT64_MAX && f.engine.read32(f.call("___error", {})) == 14,
            "write with unmapped buffer returns EFAULT");
}

void libc_conformance_fixes() {
    Fixture f;
    // 1. fmemopen(NULL, ...) requires '+' in mode (EINVAL otherwise).
    require(f.call("_fmemopen", {0, 64, f.string("r")}) == 0 && f.engine.read32(f.call("___error", {})) == 22,
            "fmemopen(NULL, 'r') must fail EINVAL");
    require(f.call("_fmemopen", {0, 64, f.string("w")}) == 0 && f.engine.read32(f.call("___error", {})) == 22,
            "fmemopen(NULL, 'w') must fail EINVAL");
    const auto mem_fp = f.call("_fmemopen", {0, 64, f.string("w+")});
    require(mem_fp != 0 && f.call("_fclose", {mem_fp}) == 0, "fmemopen(NULL, 'w+') must succeed");

    // 2. realpath must verify intermediate components exist before collapsing '..'.
    const auto rp_buf = f.context.allocate_guest(1024);
    require(f.call("_realpath", {f.string("/nonexistent_alchemy_dir_12345/.."), rp_buf}) == 0 &&
            f.engine.read32(f.call("___error", {})) == 2, "realpath collapsed '..' past missing dir");

    // 4. setrlimit(RLIMIT_NOFILE) stores and enforces soft limit.
    const auto lim = f.context.allocate_guest(16);
    require(f.call("_getrlimit", {8, lim}) == 0, "getrlimit(RLIMIT_NOFILE)");
    const auto saved_cur = f.engine.read64(lim), saved_max = f.engine.read64(lim + 8);
    f.engine.write64(lim, 6); f.engine.write64(lim + 8, saved_max);
    require(f.call("_setrlimit", {8, lim}) == 0, "setrlimit(RLIMIT_NOFILE, 6) failed");
    std::vector<std::uint64_t> fds;
    for (int i = 0; i < 6; ++i) {
        const auto fd = f.call("_open", {f.string("/dev/urandom"), 0});
        if (fd == UINT64_MAX) { require(f.engine.read32(f.call("___error", {})) == 24, "expected EMFILE"); break; }
        fds.push_back(fd);
    }
    require(fds.size() == 3, "RLIMIT_NOFILE=6 must allow exactly 3 descriptors beyond stdio");
    for (const auto fd : fds) static_cast<void>(f.call("_close", {fd}));
    f.engine.write64(lim, saved_cur); f.engine.write64(lim + 8, saved_max);
    require(f.call("_setrlimit", {8, lim}) == 0, "restore RLIMIT_NOFILE failed");
}

int main(int argc, char** argv) {
    try {
        memory_and_format(); printf_limits_and_callbacks(); files_stdio_syscalls();
        stdio_descriptor_modes(); stdio_file_modes(); stdio_buffering(); stdio_input_flush(); environment_clock_mapping();
        termination_wrappers(); locale_and_scanning(); guest_path_roundtrips();
        jumps_and_contexts(); blocks_runtime(); mach_and_identity(); patterns_and_directories(); libc_leftovers();
        runtime_link_renames(); volumes_lookups(); freed_large_blocks(); libc_conformance_fixes();
        if (argc == 2) compiled_fixture(argv[1]);
        variant_profiles();
        provider_registration();
        std::cout << "Alchemy Darwin services tests passed\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
}
