#include "alchemy/gui/fill_provider.hpp"
#include "exception_handlers.hpp"

#include <algorithm>
#include <array>
#include <limits>
#include <stdexcept>

// libobjc: the Objective-C exception personality (Objective-C exceptions are
// C++ ABI exceptions; objc_runtime.cpp throws them and owns their type info).
// The Qt WebEngine images first imported them (moved from
// darwin/identities/system_gaps.cpp); installed by the fill-only kit
// (kit/fwgaps/install.cpp) at the old position.
namespace alchemy::gui::fill {
namespace {

// A single stack frame can contain several @try scopes. Check the landing
// pad covering the registration call before firing a same-frame handler.
// Clang's arm64 Mach-O LSDA uses the function as its landing-pad base.
bool covers_landing_pad(GuestMemory& memory, Address table, Address region, Address pc, Address landing) {
    if (!table || !region || pc <= region || landing <= region) return false;
    constexpr Address limit = 1U << 20;
    if (table > std::numeric_limits<Address>::max() - limit)
        throw std::runtime_error("Objective-C exception table address overflow");
    auto end = table + limit;
    const auto byte = [&]() {
        if (table >= end) throw std::runtime_error("truncated Objective-C exception table");
        return memory.read8(table++);
    };
    const auto uleb = [&]() -> Address {
        Address value = 0;
        for (unsigned shift = 0; shift < 64; shift += 7) {
            const auto part = byte();
            if (shift == 63 && part > 1) break;
            value |= static_cast<Address>(part & 0x7f) << shift;
            if (!(part & 0x80)) return value;
        }
        throw std::runtime_error("invalid Objective-C exception table integer");
    };
    if (byte() != 0xff) throw std::runtime_error("unsupported Objective-C landing-pad base");
    if (byte() != 0xff) static_cast<void>(uleb()); // displacement to the type table
    const auto encoding = byte();
    const auto size = uleb();
    if (size > end - table) throw std::runtime_error("oversized Objective-C exception table");
    end = table + size;
    const auto field = [&]() -> Address {
        if (encoding == 1) return uleb();
        if (encoding != 3) throw std::runtime_error("unsupported Objective-C call-site encoding");
        if (end - table < 4) throw std::runtime_error("truncated Objective-C call site");
        const auto value = memory.read32(table);
        table += 4;
        return value;
    };
    const auto offset = pc - region - 1; // LR points just after the call
    while (table < end) {
        const auto start = field(), length = field(), pad = field();
        static_cast<void>(uleb()); // action
        if (offset < start) break;
        if (offset - start < length) return pad == landing - region;
    }
    return false;
}

class ExceptionTypes final : public Provider {
public:
    using Provider::Provider;
    void install();
};

void ExceptionTypes::install() {
    // method_exchangeImplementations, class_getProperty, _objc_ehtype_vtable and OBJC_EHTYPE_id
    // are the Objective-C runtime's (objc_runtime.cpp).
    // __objc_personality_v0: Objective-C exceptions are C++ ABI exceptions, so
    // the personality is the C++ one (as in objc4).
    raw(libobjc, "___objc_personality_v0", [this](CpuState& s, GuestMemory& memory) {
        const auto found = objc.cxx_runtime("___gxx_personality_v0");
        if (!found) throw std::runtime_error("Alchemy: __objc_personality_v0 needs libc++abi's __gxx_personality_v0");
        const std::array<Address, 5> arguments{s.x[0], s.x[1], s.x[2], s.x[3], s.x[4]};
        constexpr unsigned cleanup = 2, install_context = 7, continue_unwind = 8;
        const auto thread = process.current_thread();
        const auto& handlers = thread->objc_exception_handlers;
        if (!(arguments[1] & cleanup) || handlers.empty()) {
            s.x[0] = bridge->call_address(found, arguments);
            return;
        }
        const auto query = [&](const char* name) {
            const auto function = objc.cxx_runtime(name);
            if (!function) throw std::runtime_error(std::string("Objective-C exception handlers need ") + name);
            return bridge->call_address(function, std::array<Address, 1>{arguments[4]});
        };
        const auto frame = query("__Unwind_GetCFA");
        const auto same_frame = std::any_of(handlers.begin(), handlers.end(),
            [frame](const auto& entry) { return entry.sp == frame; });
        const auto region = same_frame ? query("__Unwind_GetRegionStart") : 0;
        const auto table = same_frame ? query("__Unwind_GetLanguageSpecificData") : 0;
        const auto result = bridge->call_address(found, arguments);
        if (result == continue_unwind || result == install_context) {
            const auto landing = same_frame && result == install_context ? query("__Unwind_GetIP") : 0;
            unwind_objc_handlers(*thread, [&](const auto& entry) {
                if (entry.sp != frame) return entry.sp < frame;
                return result == continue_unwind || covers_landing_pad(memory, table, region, entry.return_pc, landing);
            }, [&](Address fn, Address context) {
                static_cast<void>(bridge->call_address(fn, std::array<Address, 2>{0, context}));
            });
        }
        s.x[0] = result;
    });
}

} // namespace

void install_objc_exception_types(InstallContext& context) { std::make_shared<ExceptionTypes>(context)->install(); }

} // namespace alchemy::gui::fill
