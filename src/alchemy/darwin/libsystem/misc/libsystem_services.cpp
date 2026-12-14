#include "alchemy/engine_adapter.hpp"
#include "alchemy/darwin/kit/export_fill/export_fill.hpp"

#include "alchemy/object_store.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>
#include <string>
#include <vector>

// libSystem calls a license service, an asset-browser service and a login
// token library import beyond the ones in the other export-fill files:
//   ptrace            PT_DENY_ATTACH succeeds (no Darwin debugger can attach to
//                     an Alchemy process); every other request is ENOTSUP.
//   fsctl             ENOTTY: no file-system control requests exist.
//   mach_vm_region    VM_REGION_BASIC_INFO(_64) for the guest region at or
//                     above an address (mapped regions, loaded images).
//   proc_regionfilename  the image file mapped at an address.
namespace alchemy::export_fill {
namespace {

constexpr std::uint64_t kern_success = 0, kern_invalid_address = 1, kern_invalid_argument = 4;

} // namespace

void install_libsystem_services(Provider& p, ObjcRuntime&) {
    auto& process = p.process();

    // int ptrace(int request, pid_t, caddr_t, int)
    p.libsystem("_ptrace", [](CpuState& s, GuestMemory&) -> std::uint64_t {
        if (static_cast<std::int32_t>(s.x[0]) == 31) return 0; // PT_DENY_ATTACH
        throw Errno{enotsup};
    });

    // int fsctl(const char* path, unsigned long request, void* data, unsigned int options)
    p.libsystem("_fsctl", [&process](CpuState& s, GuestMemory& m) -> std::uint64_t {
        std::error_code error;
        if (!std::filesystem::exists(process.map_guest_path(guest_string(m, s.x[0], 1024)), error)) throw Errno{enoent};
        throw Errno{enotty};
    });

    // kern_return_t mach_vm_region(vm_map_t, mach_vm_address_t* address, mach_vm_size_t* size,
    //     vm_region_flavor_t, vm_region_info_t info, mach_msg_type_number_t* count, mach_port_t* object_name)
    p.libsystem("_mach_vm_region", [&process](CpuState& s, GuestMemory& m) -> std::uint64_t {
        const auto flavor = static_cast<std::uint32_t>(s.x[3]);
        if (!s.x[1] || !s.x[2] || !s.x[4] || !s.x[5]) return kern_invalid_argument;
        // VM_REGION_BASIC_INFO_64 (9, 9 words) or VM_REGION_BASIC_INFO (10, 8 words).
        const std::uint32_t words = flavor == 9 ? 9 : flavor == 10 ? 8 : 0;
        if (!words || m.read32(s.x[5]) < words) return kern_invalid_argument;
        const auto address = m.read64(s.x[1]);
        // The run of pages with one protection containing the address, or the
        // next one above it (vm/mach_vm.cpp's region walk); bookkeeping-only
        // ranges (__PAGEZERO) are skipped to the next image segment as before.
        auto region = engine_region_from(process.calling_engine(), address);
        if (region && !region->mapped && !(region->readable || region->writable || region->executable)) region.reset();
        if (!region || !(region->readable || region->writable || region->executable || region->mapped)) {
            // The next loaded image segment above the address.
            std::optional<std::uint64_t> next;
            for (const auto& image : process.images())
                for (const auto& section : image.sections)
                    if (section.address > address && (!next || section.address < *next)) next = section.address;
            region = next ? m.query_region(*next) : std::nullopt;
        }
        if (!region || region->base + region->size <= address) return kern_invalid_address;
        const std::uint32_t protection = (region->readable ? 1U : 0U) | (region->writable ? 2U : 0U) | (region->executable ? 4U : 0U);
        m.write64(s.x[1], region->base);
        m.write64(s.x[2], region->size);
        std::vector<std::uint8_t> info(words * 4, 0);
        const auto put32 = [&info](std::size_t offset, std::uint32_t value) {
            for (int index = 0; index < 4; ++index) info[offset + index] = static_cast<std::uint8_t>(value >> (index * 8));
        };
        put32(0, protection);
        put32(4, 7);           // max_protection: rwx
        put32(8, 1);           // inheritance: VM_INHERIT_COPY
        // shared, reserved, offset (0), behavior (VM_BEHAVIOR_DEFAULT), user_wired_count stay 0.
        m.write_bytes(s.x[4], info);
        m.write32(s.x[5], words);
        if (s.x[6]) m.write32(s.x[6], 0);
        return kern_success;
    }, kern_invalid_argument);

    // int proc_regionfilename(int pid, uint64_t address, void* buffer, uint32_t size)
    p.libsystem("_proc_regionfilename", [p, &process](CpuState& s, GuestMemory& m) -> std::uint64_t {
        if (static_cast<std::uint32_t>(s.x[0]) != static_cast<std::uint32_t>(p.call(libsystem_library, "_getpid", {}))) throw Errno{esrch};
        for (const auto& image : process.images()) {
            if (s.x[1] < image.begin || s.x[1] >= image.end) continue;
            const auto length = std::min<std::uint64_t>(image.name.size(), static_cast<std::uint32_t>(s.x[3]));
            if (length) m.write_bytes(s.x[2], std::span(reinterpret_cast<const std::uint8_t*>(image.name.data()), static_cast<std::size_t>(length)));
            return length;
        }
        return 0;
    }, 0);
}

} // namespace alchemy::export_fill
