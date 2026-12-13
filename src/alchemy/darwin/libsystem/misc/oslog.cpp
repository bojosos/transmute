#include "alchemy/darwin/kit/completion/completion_kit.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/darwin/libsystem/misc/log_store.hpp"

#include <cstdio>
#include <cstdlib>
#include <map>
#include <string>

// os_log objects as Objective-C objects. On macOS an os_log_t is an
// OS_os_log instance (an OS_object): Swift stores it as a class reference
// (os.Logger.logObject: OSLog) and retains and releases it through the
// Objective-C runtime. These objects live in guest memory with an OS_os_log
// isa; the classes implement -retain/-release themselves, so the runtime
// dispatches to them directly. The default log owns the process's store.
//   os_log_create, os_log_type_enabled, _os_log_impl, os_retain/os_release
//   (for these objects; other os objects keep their earlier provider), and the
//   OS_LOG_DEFAULT object (_os_log_default), immortal.
// Messages are recorded in the process's log store (log_store.cpp,
// read through OSLogStore with the current-process scope), composed from
// their format and arguments; there is no system-wide log. With
// ALCHEMY_OS_LOG=1 each message is also written to stderr. The older
// _os_log_create(dso, subsystem, category) and the variadic
// _os_log_internal(dso, log, type, format, ...) are provided too.
namespace alchemy::gui::completion_kit {
namespace {

constexpr std::string_view libsystem = "/usr/lib/libSystem.B.dylib";

struct Log { std::string subsystem, category; std::uint64_t references{1}; bool immortal{}; };

struct Logs {
    std::mutex mutex;
    std::map<Address, Log> objects;
    Address log_class{}, object_class{};
};

bool os_log_diagnostics() {
    static const bool enabled = [] {
        const auto value = host::process::environment("ALCHEMY_OS_LOG");
        return value && !value->empty() && *value != "0";
    }();
    return enabled;
}

std::string guest_text(GuestMemory& memory, Address address, std::size_t limit = 4096) {
    std::string text;
    if (!address) return text;
    for (std::size_t index = 0; index < limit; ++index) {
        const auto c = memory.read8(address + index);
        if (!c) break;
        text.push_back(static_cast<char>(c));
    }
    return text;
}

} // namespace

void install_os_log(Support& support) {
    auto logs = std::make_shared<Logs>();
    logs->object_class = support.declare_class("OS_object", "NSObject", libsystem);
    logs->log_class = support.declare_class("OS_os_log", "OS_object", libsystem);
    const auto make = [&support, logs](std::string subsystem, std::string category, bool immortal) {
        const auto address = support.process.allocate_guest(32, 16);
        support.memory().fill_bytes(address, 0, 32);
        support.memory().write64(address, logs->log_class);
        std::lock_guard lock(logs->mutex);
        logs->objects.emplace(address, Log{std::move(subsystem), std::move(category), 1, immortal});
        return address;
    };
    const auto retain = [logs](Address object) {
        std::lock_guard lock(logs->mutex);
        const auto found = logs->objects.find(object);
        if (found == logs->objects.end()) return false;
        if (!found->second.immortal) ++found->second.references;
        return true;
    };
    const auto release = [&support, logs](Address object) {
        {
            std::lock_guard lock(logs->mutex);
            const auto found = logs->objects.find(object);
            if (found == logs->objects.end()) return false;
            if (found->second.immortal || --found->second.references) return true;
            logs->objects.erase(found);
        }
        support.process.release_guest(object);
        return true;
    };
    // OS_LOG_DEFAULT is the address of _os_log_default itself.
    const auto default_log = make("", "", true);
    const auto store = std::make_shared<logs::Store>();
    support.process.objects().adopt(default_log, 32, logs->log_class, ObjectKind::instance, store, true);
    support.process.install_export(std::string(libsystem), "__os_log_default", {default_log, ExportKind::data});
    support.method(logs->object_class, "retain", [retain](CpuState& s, GuestMemory&) {
        if (!retain(s.x[0])) fail("-[OS_object retain] on an unknown os object");
    }, "@@:");
    support.method(logs->object_class, "release", [release](CpuState& s, GuestMemory&) {
        if (!release(s.x[0])) fail("-[OS_object release] on an unknown os object");
    }, "v@:");
    support.method(logs->object_class, "retainCount", [logs](CpuState& s, GuestMemory&) {
        std::lock_guard lock(logs->mutex);
        const auto found = logs->objects.find(s.x[0]);
        s.x[0] = found == logs->objects.end() ? 0 : found->second.immortal ? UINT64_MAX : found->second.references;
    }, "Q@:");

    support.function(libsystem, "_os_log_create", [make](CpuState& s, GuestMemory& m) {
        s.x[0] = make(guest_text(m, s.x[0], 1024), guest_text(m, s.x[1], 1024), false);
    });
    // os_log_t _os_log_create(void* dso, const char* subsystem, const char* category): the
    // first argument is the caller's image header (a Mach-O magic); without
    // one the arguments are os_log_create's.
    support.function(libsystem, "__os_log_create", [make](CpuState& s, GuestMemory& m) {
        bool image = false;
        try { image = s.x[0] && m.read32(s.x[0]) == 0xfeedfacfU; } catch (const std::exception&) {}
        s.x[0] = image ? make(guest_text(m, s.x[1], 1024), guest_text(m, s.x[2], 1024), false)
                       : make(guest_text(m, s.x[0], 1024), guest_text(m, s.x[1], 1024), false);
    });
    // OS_LOG_DISABLED (&_os_log_disabled): a log on which no type is enabled and nothing is recorded.
    const auto disabled = make("", "", true);
    support.process.install_export(std::string(libsystem), "__os_log_disabled", {disabled, ExportKind::data});
    // Darwin's default configuration records default (0x00), error (0x10)
    // and fault (0x11) messages; info (0x01) and debug (0x02) are off.
    support.function(libsystem, "_os_log_type_enabled", [disabled](CpuState& s, GuestMemory&) {
        const auto type = static_cast<std::uint8_t>(s.x[1]);
        s.x[0] = s.x[0] != disabled && (type == 0x00 || type == 0x10 || type == 0x11);
    });
    // Records one message (and echoes it with ALCHEMY_OS_LOG=1).
    const auto record = [&support, logs, store](Address dso, Address log, std::uint8_t type, std::string format, std::string message) {
        logs::Entry entry;
        entry.date = CoreFoundation::absolute_time_now();
        entry.type = type;
        entry.format = std::move(format);
        entry.message = std::move(message);
        entry.thread = support.process.current_thread()->identity;
        {
            std::lock_guard lock(logs->mutex);
            const auto found = logs->objects.find(log);
            if (found != logs->objects.end()) { entry.subsystem = found->second.subsystem; entry.category = found->second.category; }
        }
        for (const auto& image : support.process.images())
            if (image.header == dso) { entry.sender = image.name.substr(image.name.find_last_of('/') + 1); break; }
        if (os_log_diagnostics()) {
            std::string prefix = "[os_log";
            if (!entry.subsystem.empty()) prefix += " " + entry.subsystem + ":" + entry.category;
            const auto line = prefix + "] " + entry.message + "\n";
            std::fwrite(line.data(), 1, line.size(), stderr);
        }
        store->record(std::move(entry));
    };
    // Both ABIs share the same redaction rules. In particular a private
    // object must never be sent -description, even for diagnostic output.
    const auto compose = [&support](GuestMemory& m, std::string_view format,
                                    std::span<const std::uint8_t> buffer, Address args) {
        logs::ReadSlot read_slot;
        if (args) {
            // Darwin arm64 variadic arguments start on the stack and use
            // eight-byte slots, including promoted int and double values.
            read_slot = [&m, args](std::size_t index) { return m.read64(args + 8 * index); };
        }
        return logs::compose(format, buffer,
            [&m](Address pointer, std::size_t limit) { return guest_text(m, pointer, limit); },
            [&support](Address object) {
                const auto description = support.send_id(object, "description");
                return description ? support.cf.utf8(description) : std::string("(null)");
            }, read_slot);
    };
    // void _os_log_impl(void* dso, os_log_t, os_log_type_t, const char* format, uint8_t* buffer, uint32_t size),
    // and the older per-type entry points with the same arguments.
    const auto log_impl = [compose, record, disabled](CpuState& s, GuestMemory& m) {
        if (!s.x[3] || s.x[1] == disabled) return;
        auto format = guest_text(m, s.x[3]);
        std::vector<std::uint8_t> buffer(static_cast<std::size_t>(std::min<std::uint64_t>(static_cast<std::uint32_t>(s.x[5]), 65536)));
        if (s.x[4] && !buffer.empty()) m.read_bytes(s.x[4], buffer);
        auto message = compose(m, format, buffer, 0);
        record(s.x[0], s.x[1], static_cast<std::uint8_t>(s.x[2]), std::move(format), std::move(message));
    };
    for (const auto* name : {"__os_log_impl", "__os_log_error_impl", "__os_log_fault_impl", "__os_log_debug_impl"})
        support.function(libsystem, name, log_impl);
    // void os_log_with_args(os_log_t, os_log_type_t, const char* format, va_list, void* return_address)
    support.function(libsystem, "_os_log_with_args", [&support, compose, record, disabled](CpuState& s, GuestMemory& m) {
        if (!s.x[2] || s.x[0] == disabled) return;
        const auto format = guest_text(m, s.x[2]);
        Address dso{};
        for (const auto& image : support.process.images())
            if (s.x[4] >= image.begin && s.x[4] < image.end) { dso = image.header; break; }
        record(dso, s.x[0], static_cast<std::uint8_t>(s.x[1]), format, compose(m, format, {}, s.x[3]));
    });
    // void _os_log_internal(void* dso, os_log_t, os_log_type_t, const char* format, ...)
    support.function(libsystem, "__os_log_internal", [compose, record, disabled](CpuState& s, GuestMemory& m) {
        if (!s.x[3] || s.x[1] == disabled) return;
        const auto format = guest_text(m, s.x[3]);
        record(s.x[0], s.x[1], static_cast<std::uint8_t>(s.x[2]), format, compose(m, format, {}, s.sp));
    });
    // os_retain/os_release: these log objects here, os_activity objects
    // through libsystem_misc.cpp's internal retain/release.
    const auto previous_retain = support.process.resolve("alchemy.internal", "__alchemy_os_activity_retain");
    const auto previous_release = support.process.resolve("alchemy.internal", "__alchemy_os_activity_release");
    support.function(libsystem, "_os_retain", [&support, retain, previous_retain](CpuState& s, GuestMemory&) {
        if (!s.x[0] || retain(s.x[0])) return;
        if (!previous_retain) fail("os_retain on an unknown os object");
        const std::array<Address, 1> arguments{s.x[0]};
        s.x[0] = support.process.calling_engine().invoke_callback(previous_retain->address, arguments);
    });
    support.function(libsystem, "_os_release", [&support, release, previous_release](CpuState& s, GuestMemory&) {
        if (!s.x[0] || release(s.x[0])) return;
        if (!previous_release) fail("os_release on an unknown os object");
        const std::array<Address, 1> arguments{s.x[0]};
        static_cast<void>(support.process.calling_engine().invoke_callback(previous_release->address, arguments));
    });
}

} // namespace alchemy::gui::completion_kit
