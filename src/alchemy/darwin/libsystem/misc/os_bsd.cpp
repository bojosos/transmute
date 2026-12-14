#include "alchemy/darwin/libsystem/services_impl.hpp"
#include "alchemy/darwin/corefoundation/cf_plist.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>

namespace alchemy {
namespace {

using Word = std::uint64_t;
using Memory = transmute::GuestMemory;

struct Scratch {
    ProcessContext& process;
    Word address;
    ~Scratch() { process.release_guest(address); }
};

// kern.osvariant_status has two bits per check (unknown 0, no 2, yes 3).
// Use the low bit to test a positive result and the high bit for availability.
constexpr Word internal_content = 1ULL << 0, internal_policy = 1ULL << 2, diagnostics_profile = 1ULL << 6,
    factory_content = 1ULL << 8, ephemeral_storage = 1ULL << 14, base_system = 1ULL << 18,
    darwin_content = 1ULL << 22, full_logging = 1ULL << 24;
constexpr Word disable_content = 1ULL << 32, disable_diagnostics = 1ULL << 33,
    disable_ui = 1ULL << 34, disable_policy = 1ULL << 35;
constexpr Word normal_boot = 1ULL << 48;

struct Variant {
    std::string_view name;
    const char* symbol;
    Word positive, disabled{};
    bool enabled(Word status) const { return (status & positive) && !(status & disabled); }
};

// Keep names in description order. Full logging is a named query only.
constexpr Variant variants[]{
    {"AllowsInternalSecurityPolicies", "_os_variant_allows_internal_security_policies", internal_policy, disable_policy},
    {"AllowsSecurityResearch", "_os_variant_allows_security_research", 0}, // mobile-only
    {"HasFactoryContent", "_os_variant_has_factory_content", factory_content},
    {"HasFullLogging", nullptr, full_logging},
    {"HasInternalContent", "_os_variant_has_internal_content", internal_content, disable_content},
    {"HasInternalDiagnostics", "_os_variant_has_internal_diagnostics", internal_content | diagnostics_profile, disable_diagnostics},
    {"HasInternalUI", "_os_variant_has_internal_ui", internal_content, disable_ui},
    {"IsBaseSystem", "_os_variant_is_basesystem", base_system},
    {"IsDarwinOS", "_os_variant_is_darwinos", darwin_content},
    {"IsRecovery", "_os_variant_is_recovery", base_system},
    {"UsesEphemeralStorage", "_os_variant_uses_ephemeral_storage", ephemeral_storage},
};

// Read only the configured guest's /var/db. A missing file differs from an
// empty or unreadable override, which requests all internal switches off.
std::optional<std::string> variant_file(std::string_view guest, std::size_t limit) {
    const auto path = guest_root_host_path(guest);
    if (!path) return std::nullopt;
    namespace fs = std::filesystem;
    std::error_code error;
    const auto root = fs::canonical(utf8_path(guest_root_mapping().host_generic), error);
    if (error) return std::nullopt;
    const auto canonical = fs::canonical(*path, error);
    if (error) return std::nullopt;
    const auto relative = canonical.lexically_relative(root);
    if (relative.empty() || *relative.begin() == ".." || !fs::is_regular_file(canonical, error)) return std::nullopt;
    const auto size = fs::file_size(canonical, error);
    if (error || !size || size > limit) return std::string{};
    std::string result(static_cast<std::size_t>(size), '\0');
    std::ifstream input(canonical, std::ios::binary);
    if (!input.read(result.data(), static_cast<std::streamsize>(size))) return std::string{};
    return result;
}

Word read_variant_profile() {
    // The virtual /System is a normal desktop image, with no AppleInternal,
    // factory, Darwin or BaseSystem markers. Storage is persistent. No host
    // kernel settings or directories participate in the guest profile.
    constexpr Word known = internal_content | internal_policy | diagnostics_profile | factory_content |
                           ephemeral_storage | base_system | darwin_content | full_logging;
    Word status = 0x70000000f0000000ULL | (known << 1) | normal_boot | full_logging;
    const auto profile = variant_file("/var/db/ConfigurationProfiles/Settings/com.apple.InternalDiagnostics.plist", 16384);
    if (profile && !profile->empty()) {
        const auto parsed = export_fill::plist_parse_xpc(
            std::span(reinterpret_cast<const std::uint8_t*>(profile->data()), profile->size()), 1024 * 1024);
        const auto* enabled = parsed ? parsed->find("AppleInternal") : nullptr;
        if (enabled && enabled->kind == export_fill::Plist::Kind::boolean && enabled->boolean)
            status |= diagnostics_profile;
    }
    const auto overrides = variant_file("/var/db/os_variant_override", 1024);
    if (variant_file("/var/db/disableAppleInternal", 0) || (overrides && overrides->empty()))
        return status | disable_content | disable_diagnostics | disable_ui | disable_policy;
    if (overrides) {
        std::string_view rest(overrides->c_str());
        while (!rest.empty()) {
            const auto end = rest.find_first_of(",\n");
            const auto token = rest.substr(0, end);
            if (token == "content") status |= disable_content;
            if (token == "diagnostics") status |= disable_diagnostics;
            if (token == "ui") status |= disable_ui;
            if (token == "security") status |= disable_policy;
            if (end == rest.npos) break;
            rest.remove_prefix(end + 1);
        }
    }
    return status;
}

template<class Fill>
Word malloc_output(ProcessContext& process, Word size, Fill fill) {
    const auto allocate = process.resolve(system_library, "_malloc");
    const auto release = process.resolve(system_library, "_free");
    if (!allocate || !release) throw ServiceError{enosys};
    auto& engine = process.calling_engine();
    const auto data = engine.invoke_callback(allocate->address, size);
    if (!data) throw ServiceError{enomem};
    try { fill(data); }
    catch (...) {
        static_cast<void>(engine.invoke_callback(release->address, data));
        throw;
    }
    return data;
}

// Use the numeric sysctl interface for both forms. Its width for a given
// MIB can differ from a direct sysctlbyname query (for example hw.pagesize).
Word sysctl_data(ProcessContext& process, Memory& memory, const transmute::CpuState& state, bool named) {
    const auto out = state.x[named ? 1 : 2], length = state.x[named ? 2 : 3];
    validate(memory, out, 8, true);
    validate(memory, length, 8, true);
    const Scratch scratch{process, process.allocate_guest(8 + 12 * 4)};
    transmute::CpuState query{};
    query.x[3] = scratch.address;
    if (named) {
        query.x[0] = scratch.address + 8;
        memory.write64(scratch.address, 12);
        sysctl_name_to_mib(memory, text(memory, state.x[0]), query.x[0], scratch.address);
        query.x[1] = memory.read64(scratch.address);
    } else {
        query.x[0] = state.x[0];
        query.x[1] = state.x[1];
    }
    memory.write64(scratch.address, 0);
    numeric_sysctl(query, memory);
    malloc_output(process, memory.read64(scratch.address), [&](Word data) {
        query.x[2] = data;
        numeric_sysctl(query, memory);
        memory.write64(out, data);
        memory.write64(length, memory.read64(scratch.address));
    });
    return 0;
}

std::string arguments(Memory& memory, bool supplied, Word buffer) {
    if (supplied) return text(memory, buffer);
    // Only the guest sysctl provider is authoritative for the live query.
    const auto value = sysctl_named("kern.bootargs");
    if (!value) throw ServiceError{enoent};
    const auto& bytes = value->bytes;
    return {bytes.begin(), std::find(bytes.begin(), bytes.end(), 0)};
}

// Keep views into a single immutable snapshot across reentrant callbacks.
// A leading '-' makes the entire token a flag, even if it contains '='.
template<class Visitor>
void fields(std::string_view input, Visitor visit) {
    for (;;) {
        const auto end = input.find_first_of(" \t");
        const auto field = input.substr(0, end);
        const auto flag = field.starts_with('-');
        const auto split = flag ? std::string_view::npos : field.find('=');
        std::optional<std::string_view> value;
        if (split != std::string_view::npos) value = field.substr(split + 1);
        if (!visit(field.substr(0, split), value, flag) || end == std::string_view::npos) return;
        input.remove_prefix(end + 1);
    }
}

bool integer(ProcessContext& process, Memory& memory, std::string_view value, Word out) {
    const std::string copy(value);
    char* end{};
    errno = 0;
    const auto number = std::strtoll(copy.c_str(), &end, 0);
    if (errno == ERANGE) process.set_errno(erange);
    if (end != copy.c_str() + copy.size()) return false;
    validate(memory, out, 8, true);
    memory.write64(out, static_cast<Word>(number));
    return true;
}

Word lookup(ProcessContext& process, Memory& memory, const transmute::CpuState& state, bool supplied, bool number) {
    const auto args = arguments(memory, supplied, state.x[0]);
    const auto offset = supplied ? 1U : 0U;
    const auto which = text(memory, state.x[offset]);
    const auto out = state.x[offset + 1], capacity = state.x[offset + 2];
    bool found = false;
    fields(args, [&](std::string_view key, std::optional<std::string_view> value, bool flag) {
        if (key != which) return true;
        found = true; // NULL outputs are existence queries, even for non-numeric values.
        if (out && number) {
            // Darwin's integer lookup has a 24-byte temporary including NUL.
            found = integer(process, memory, value.value_or("1").substr(0, 23), out);
        } else if (out && capacity) {
            const auto part = value.value_or(flag ? "" : "1").substr(0, static_cast<std::size_t>(capacity - 1));
            validate(memory, out, part.size() + 1, true);
            put_text(memory, out, part);
        }
        return false;
    });
    return static_cast<Word>(found);
}

Word enumerate(ProcessContext& process, Memory& memory, const transmute::CpuState& state, bool supplied, bool block) {
    const auto args = arguments(memory, supplied, state.x[0]);
    const auto offset = supplied ? 1U : 0U;
    const auto context = state.x[offset];
    if (block) validate(memory, context, 24, false);
    const auto invoke = block ? memory.read64(context + 16) : state.x[offset + 1];
    if (!invoke) throw ServiceError{einval};
    const Scratch scratch{process, process.allocate_guest(args.size() + 3)};
    put_text(memory, scratch.address, args);
    const auto one = scratch.address + args.size() + 1;
    put_text(memory, one, "1");
    fields(args, [&](std::string_view key, std::optional<std::string_view> value, bool flag) {
        const auto name = scratch.address + static_cast<Word>(key.data() - args.data());
        memory.write8(name + key.size(), 0);
        Word data = flag ? 0 : one;
        if (value) {
            data = name + key.size() + 1;
            memory.write8(data + value->size(), 0);
        }
        // A block receives itself where a function receives the caller's context.
        const std::array<Word, 4> params{context, name, data, static_cast<Word>(flag)};
        return (process.calling_engine().invoke_callback(invoke, params) & 1) != 0;
    });
    return 0;
}

} // namespace

std::uint64_t services_detail::os_variant_status() {
    // The guest root is selected before execution. Preserve the boot profile
    // until the embedding process switches to another guest installation.
    static std::mutex mutex;
    static std::string root;
    static Word status{};
    std::lock_guard lock(mutex);
    if (!status || root != guest_root_mapping().host_generic) {
        const auto next = read_variant_profile();
        root = guest_root_mapping().host_generic;
        status = next;
    }
    return status;
}

void install_darwin_os_bsd(ProcessContext& context) {
    const auto add = [&context](std::string name, auto run, bool returns_errno = false) {
        static_cast<void>(context.install_function(std::move(name),
            [&context, run, returns_errno](transmute::CpuState& state, Memory& memory) {
                std::uint32_t error{};
                try { state.x[0] = run(state, memory); return; }
                catch (const ServiceError& failure) { error = failure.value; }
                catch (const std::bad_alloc&) { error = enomem; }
                context.set_errno(error);
                state.x[0] = returns_errno ? error : 0;
            }));
    };
    for (bool named : {false, true}) {
        add(named ? "_sysctlbyname_get_data_np" : "_sysctl_get_data_np",
            [&context, named](auto& s, auto& m) { return sysctl_data(context, m, s, named); }, true);
    }
    // The guest desktop profile is a normal installation, outside an XBS
    // build root and with no internal configuration flags. These queries
    // describe the same profile as kern.osvariant_status, never the host.
    const auto xbs_chrooted = context.allocate_guest(1);
    static_cast<Memory&>(context.main_engine()).write8(xbs_chrooted, 0);
    context.install_export(std::string(system_library), "__os_xbs_chrooted", {xbs_chrooted, ExportKind::data});
    static_cast<void>(context.install_function("_csr_check", [&context](auto& state, auto&) {
        if (static_cast<std::uint32_t>(state.x[0])) {
            context.set_errno(eperm);
            state.x[0] = UINT64_MAX;
        } else state.x[0] = 0;
    }));
    static_cast<void>(context.install_function("_csr_get_active_config", [&context](auto& state, auto& memory) {
        try {
            validate(memory, state.x[0], 4, true);
            memory.write32(state.x[0], 0);
            state.x[0] = 0;
        } catch (const ServiceError& failure) {
            context.set_errno(failure.value);
            state.x[0] = UINT64_MAX;
        }
    }));
    // The single-argument os_assert macro passes ownership of this text
    // to the caller, which can report it via the usual crash callback.
    add("__os_assert_log", [&context](auto& s, auto& m) {
        const auto message = "assertion failed (code " + std::to_string(s.x[0]) + ")";
        return malloc_output(context, message.size() + 1, [&](Word address) { put_text(m, address, message); });
    });
    for (const auto& variant : variants) {
        if (variant.symbol) add(variant.symbol, [variant](auto&, auto&) { return variant.enabled(os_variant_status()); });
    }
    add("_os_variant_check", [](auto& s, auto& m) {
        if (!s.x[1]) return false;
        // Darwin compares case-insensitively up to the end of the known name.
        constexpr auto longest = [] {
            std::size_t length{};
            for (const auto& item : variants) length = std::max(length, item.name.size());
            return length;
        }();
        std::vector<std::uint8_t> bytes;
        try { bytes = m.read_string(s.x[1], 1, longest); }
        catch (const std::runtime_error&) { throw ServiceError{efault}; }
        if (bytes.empty()) return false;
        const std::string_view name(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        for (const auto& variant : variants) {
            if (path_detail::same_ascii_ci(name, variant.name)) return variant.enabled(os_variant_status());
        }
        return false;
    });
    add("_os_variant_copy_description", [&context](auto&, auto& m) {
        std::string result;
        const auto status = os_variant_status();
        for (const auto& variant : variants) {
            if (!variant.enabled(status)) continue;
            if (!result.empty()) result += ' ';
            result += variant.name;
        }
        return malloc_output(context, result.size() + 1, [&](Word address) { put_text(m, address, result); });
    });
    add("_os_boot_mode_query", [](auto& s, auto& m) {
        if (!(os_variant_status() & normal_boot) || !s.x[0]) return false;
        validate(m, s.x[0], 8, true);
        m.write64(s.x[0], 0);
        return true;
    });
    add("_os_boot_arg_string_to_int", [&context](auto& s, auto& m) {
        return static_cast<Word>(integer(context, m, text(m, s.x[0]), s.x[1]));
    });
    for (bool supplied : {false, true}) {
        const std::string parse = supplied ? "_os_parse_boot_arg_from_buffer" : "_os_parse_boot_arg";
        const std::string visit = supplied ? "_os_enumerate_boot_args_from_buffer" : "_os_enumerate_boot_args";
        for (bool number : {false, true})
            add(parse + (number ? "_int" : "_string"),
                [&context, supplied, number](auto& s, auto& m) { return lookup(context, m, s, supplied, number); });
        for (bool block : {false, true})
            add(visit + (block ? "_b" : ""),
                [&context, supplied, block](auto& s, auto& m) { return enumerate(context, m, s, supplied, block); });
    }
}

} // namespace alchemy
