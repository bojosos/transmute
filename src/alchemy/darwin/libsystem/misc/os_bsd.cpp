#include "alchemy/darwin/libsystem/services_impl.hpp"

#include <array>
#include <cerrno>
#include <cstdlib>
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
    const auto allocate = process.resolve(system_library, "_malloc");
    const auto release = process.resolve(system_library, "_free");
    if (!allocate || !release) throw ServiceError{enosys};
    auto& engine = process.calling_engine();
    const auto data = engine.invoke_callback(allocate->address, memory.read64(scratch.address));
    if (!data) throw ServiceError{enomem};
    try {
        query.x[2] = data;
        numeric_sysctl(query, memory);
        memory.write64(out, data);
        memory.write64(length, memory.read64(scratch.address));
    } catch (...) {
        static_cast<void>(engine.invoke_callback(release->address, data));
        throw;
    }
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
