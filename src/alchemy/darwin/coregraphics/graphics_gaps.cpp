#include "alchemy/darwin/kit/fwgaps/fwgaps.hpp"

#include "alchemy/engine_adapter.hpp"
#include "alchemy/gui/cg_event_record.hpp"
#include "alchemy/host/ui.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <vector>

// Graphics-side gaps of the Qt WebEngine images: CoreGraphics, QuartzCore,
// CoreText, IOSurface, CoreImage, Carbon and ApplicationServices. (OpenGL
// and CGL are darwin/opengl/'s.)
//
// - CGEvent objects are real (type, location, flags, timestamp, integer
//   fields; CGEventCreate(NULL) samples the mouse location) and round-trip
//   through CGEventCreateData/CGEventCreateFromData. Seconds since the last
//   input event come from the host's last-input time.
// - Screen capture (display streams, window images, window lists) is not
//   available: creation returns NULL and the access checks answer "denied".
// - PDF documents and contexts cannot be created (NULL); the private CGS
//   window-server calls report kCGErrorInvalidConnection.
// - CATransform3D helpers, CoreText font collections, available tables,
//   character sets and system-UI-font checks are real. Font variations are
//   not modelled (NULL).
namespace alchemy::gui::fill {
namespace {

constexpr std::int32_t cg_illegal_argument = 1001, cg_invalid_connection = 1002;

struct CgEvent final : ObjectPayload {
    std::mutex mutex;
    std::uint32_t type{};
    double x{}, y{};
    std::uint64_t flags{}, timestamp{};
    std::map<std::uint32_t, std::int64_t> fields;
    std::map<std::uint32_t, double> doubles;   // fields set as doubles (CGEventSetDoubleValueField)
    std::u16string unicode;                    // CGEventKeyboardSetUnicodeString
};
// CGEventSourceRef: its state ID and the settings events made with it take.
struct CgEventSource final : ObjectPayload {
    std::mutex mutex;
    std::int32_t state_id{};
    std::uint32_t keyboard_type{40};           // kCGAnyInputEventType's ANSI keyboard (unverified)
    double pixels_per_line{10}, suppression_interval{0.25};
    std::int64_t user_data{};
};

// A font collection: its query descriptors and the descriptors it excludes (+1 CFArrays).
struct FontCollection final : ObjectPayload { Address descriptors{}, exclusions{}; };

class GraphicsGaps final : public Provider {
public:
    using Provider::Provider;
    Address event_class{}, collection_class{}, source_class{};
    std::mutex mutex;
    std::uint32_t secure_input{};

    // A non-null argument of a type Alchemy can never create is a caller error.
    static void impossible(std::uint64_t object, std::string_view what) {
        if (object) throw std::runtime_error("Alchemy: " + std::string(what) + " received an object that cannot exist under Alchemy");
    }
    std::shared_ptr<CgEvent> event(Address object) {
        const auto value = object ? objc.find_host_state<CgEvent>(object) : nullptr;
        if (!value) throw std::runtime_error("Alchemy: the object is not a CGEvent");
        return value;
    }
    Address make_event(std::shared_ptr<CgEvent> value) {
        const auto object = objc.allocate(event_class);
        static_cast<void>(objc.host_state<CgEvent>(object, [&] { return value; }));
        return object;
    }
    std::shared_ptr<CgEventSource> source(Address object) {
        return object ? objc.find_host_state<CgEventSource>(object) : nullptr;
    }
    // A new event of `type` at the mouse location now; a source gives its
    // state ID and user data.
    std::shared_ptr<CgEvent> new_event(Address source_object, std::uint32_t type) {
        auto value = std::make_shared<CgEvent>();
        value->type = type;
        const auto [x, y] = mouse_location();
        value->x = x;
        value->y = y;
        value->timestamp = call(libsystem, "_mach_absolute_time", {});
        if (const auto origin = source(source_object)) {
            std::lock_guard lock(origin->mutex);
            value->fields[cg_event_source_state_id] = origin->state_id;
            if (origin->user_data) value->fields[cg_event_source_user_data] = origin->user_data;
        }
        return value;
    }
    static constexpr std::uint32_t cg_event_source_user_data = 42, cg_event_source_state_id = 45, cg_event_target_pid = 40;
    // The main display's height in points (CGEventGetUnflippedLocation).
    double main_display_height() {
        try {
            const auto screen_type = objc.find_class("NSScreen");
            const auto screens = screen_type ? objc.send(screen_type, "screens").x0 : 0;
            if (!screens || cf.length(screens) == 0) return 0;
            return objc.send(cf.element(screens, 0), "frame").d(3);
        } catch (const std::exception&) {
            return 0;
        }
    }
    // The mouse location in global display coordinates (top-left origin).
    std::pair<double, double> mouse_location() {
        try {
            const auto event_type = objc.find_class("NSEvent");
            const auto screen_type = objc.find_class("NSScreen");
            if (!event_type || !screen_type) return {0, 0};
            const auto point = objc.send(event_type, "mouseLocation");
            const auto screens = objc.send(screen_type, "screens").x0;
            if (!screens || cf.length(screens) == 0) return {point.d(0), point.d(1)};
            const auto frame = objc.send(cf.element(screens, 0), "frame");
            return {point.d(0), frame.d(3) - point.d(1)};
        } catch (const std::exception&) {
            return {0, 0};
        }
    }

    void install();
    void install_core_graphics();
    void install_quartz_core();
    void install_core_text();
    void install_misc();
};

void GraphicsGaps::install_core_graphics() {
    event_class = objc.find_class("__AlchemyCGEvent");
    if (!event_class) event_class = objc.register_native_class("__AlchemyCGEvent", objc.find_class("NSObject"), 8);
    register_type(event_class, TypeId::cg_event);
    raw(core_graphics, "_CGEventCreate", [this](CpuState& s, GuestMemory&) {
        auto value = std::make_shared<CgEvent>();
        const auto [x, y] = mouse_location();
        value->x = x;
        value->y = y;
        value->timestamp = call(libsystem, "_mach_absolute_time", {});
        s.x[0] = make_event(value);
    });
    raw(core_graphics, "_CGEventGetLocation", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        std::lock_guard lock(value->mutex);
        return_real(s, value->x, 0);
        return_real(s, value->y, 1);
    });
    raw(core_graphics, "_CGEventGetIntegerValueField", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        std::lock_guard lock(value->mutex);
        const auto key = static_cast<std::uint32_t>(s.x[1]);
        if (const auto found = value->fields.find(key); found != value->fields.end()) { s.x[0] = static_cast<std::uint64_t>(found->second); return; }
        const auto as_double = value->doubles.find(key);
        s.x[0] = as_double == value->doubles.end() ? 0 : static_cast<std::uint64_t>(static_cast<std::int64_t>(as_double->second));
    });
    // ---- events made by the application (frameworks wave U6) ----
    // CGEventCreateKeyboardEvent(source, virtualKey, keyDown).
    raw(core_graphics, "_CGEventCreateKeyboardEvent", [this](CpuState& s, GuestMemory&) {
        auto value = new_event(s.x[0], (s.x[2] & 0xff) ? 10u : 11u);   // kCGEventKeyDown / KeyUp
        value->fields[cg_event::field::keyboard_keycode] = static_cast<std::uint16_t>(s.x[1]);
        if (const auto origin = source(s.x[0])) {
            std::lock_guard lock(origin->mutex);
            value->fields[cg_event::field::keyboard_type] = origin->keyboard_type;
        }
        s.x[0] = make_event(std::move(value));
    });
    // CGEventCreateMouseEvent(source, type, location, button).
    raw(core_graphics, "_CGEventCreateMouseEvent", [this](CpuState& s, GuestMemory&) {
        auto value = new_event(s.x[0], static_cast<std::uint32_t>(s.x[1]));
        value->x = real(s, 0);
        value->y = real(s, 1);
        value->fields[cg_event::field::mouse_button_number] = static_cast<std::int64_t>(static_cast<std::uint32_t>(s.x[2]));
        value->fields[cg_event::field::mouse_click_state] = 1;
        s.x[0] = make_event(std::move(value));
    });
    // CGEventCreateScrollWheelEvent2(source, units, wheelCount, wheel1, wheel2, wheel3):
    // line units set the line deltas, pixel units the point deltas of a
    // continuous scroll. The variadic CGEventCreateScrollWheelEvent passes
    // the extra wheels on the stack (Apple arm64).
    const auto scroll = [this](CpuState& s, std::array<std::int32_t, 3> wheels) {
        auto value = new_event(s.x[0], 22);   // kCGEventScrollWheel
        const bool pixels = static_cast<std::uint32_t>(s.x[1]) == 0;   // kCGScrollEventUnitPixel
        const auto count = std::clamp<std::uint32_t>(static_cast<std::uint32_t>(s.x[2]), 1, 3);
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto delta = wheels[i];
            if (pixels) value->fields[cg_event::field::scroll_point_delta_axis1 + i] = delta;
            else value->fields[cg_event::field::scroll_delta_axis1 + i] = delta;
        }
        if (pixels) value->fields[cg_event::field::scroll_is_continuous] = 1;
        return make_event(std::move(value));
    };
    raw(core_graphics, "_CGEventCreateScrollWheelEvent2", [scroll](CpuState& s, GuestMemory&) {
        s.x[0] = scroll(s, {static_cast<std::int32_t>(s.x[3]), static_cast<std::int32_t>(s.x[4]), static_cast<std::int32_t>(s.x[5])});
    });
    raw(core_graphics, "_CGEventCreateScrollWheelEvent", [scroll](CpuState& s, GuestMemory& m) {
        // (source, units, wheelCount, wheel1, ...): wheel1 in w3; the variadic rest in 8-byte stack slots.
        const auto count = static_cast<std::uint32_t>(s.x[2]);
        const auto second = count > 1 ? static_cast<std::int32_t>(m.read64(s.sp)) : 0;
        const auto third = count > 2 ? static_cast<std::int32_t>(m.read64(s.sp + 8)) : 0;
        s.x[0] = scroll(s, {static_cast<std::int32_t>(s.x[3]), second, third});
    });
    raw(core_graphics, "_CGEventCreateCopy", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        const auto original = event(s.x[0]);
        auto copy = std::make_shared<CgEvent>();
        {
            std::lock_guard lock(original->mutex);
            copy->type = original->type;
            copy->x = original->x;
            copy->y = original->y;
            copy->flags = original->flags;
            copy->timestamp = original->timestamp;
            copy->fields = original->fields;
            copy->doubles = original->doubles;
            copy->unicode = original->unicode;
        }
        s.x[0] = make_event(std::move(copy));
    });
    raw(core_graphics, "_CGEventGetTypeID", [this](CpuState& s, GuestMemory&) {
        s.x[0] = call("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", "_CFGetTypeID", {make_event(std::make_shared<CgEvent>())});
    });
    raw(core_graphics, "_CGEventGetType", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = value->type;
    });
    raw(core_graphics, "_CGEventSetType", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); value->type = static_cast<std::uint32_t>(s.x[1]);
    });
    raw(core_graphics, "_CGEventSetLocation", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); value->x = real(s, 0); value->y = real(s, 1);
    });
    // The location with the origin at the main display's bottom-left.
    raw(core_graphics, "_CGEventGetUnflippedLocation", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        double x{}, y{};
        { std::lock_guard lock(value->mutex); x = value->x; y = value->y; }
        return_real(s, x, 0);
        return_real(s, main_display_height() - y, 1);
    });
    raw(core_graphics, "_CGEventGetFlags", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = value->flags;
    });
    raw(core_graphics, "_CGEventSetFlags", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); value->flags = s.x[1];
    });
    raw(core_graphics, "_CGEventGetTimestamp", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = value->timestamp;
    });
    raw(core_graphics, "_CGEventSetTimestamp", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]); std::lock_guard lock(value->mutex); value->timestamp = s.x[1];
    });
    raw(core_graphics, "_CGEventSetIntegerValueField", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        std::lock_guard lock(value->mutex);
        const auto key = static_cast<std::uint32_t>(s.x[1]);
        value->doubles.erase(key);
        value->fields[key] = static_cast<std::int64_t>(s.x[2]);
    });
    raw(core_graphics, "_CGEventGetDoubleValueField", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        std::lock_guard lock(value->mutex);
        const auto key = static_cast<std::uint32_t>(s.x[1]);
        if (const auto found = value->doubles.find(key); found != value->doubles.end()) { return_real(s, found->second); return; }
        const auto as_integer = value->fields.find(key);
        return_real(s, as_integer == value->fields.end() ? 0.0 : static_cast<double>(as_integer->second));
    });
    raw(core_graphics, "_CGEventSetDoubleValueField", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[0]);
        std::lock_guard lock(value->mutex);
        const auto key = static_cast<std::uint32_t>(s.x[1]);
        value->fields.erase(key);
        value->doubles[key] = real(s, 0);
    });
    // The characters a keyboard event carries (UTF-16 units).
    raw(core_graphics, "_CGEventKeyboardSetUnicodeString", [this](CpuState& s, GuestMemory& m) {
        const auto value = event(s.x[0]);
        std::u16string text(static_cast<std::size_t>(s.x[1]), u'\0');
        for (std::size_t i = 0; i < text.size(); ++i) text[i] = static_cast<char16_t>(m.read8(s.x[2] + i * 2) | (m.read8(s.x[2] + i * 2 + 1) << 8));
        std::lock_guard lock(value->mutex);
        value->unicode = std::move(text);
    });
    raw(core_graphics, "_CGEventKeyboardGetUnicodeString", [this](CpuState& s, GuestMemory& m) {
        const auto value = event(s.x[0]);
        std::u16string text;
        { std::lock_guard lock(value->mutex); text = value->unicode; }
        const auto room = static_cast<std::size_t>(s.x[1]);
        if (s.x[2]) m.write64(s.x[2], text.size());   // UniCharCount* actualStringLength
        for (std::size_t i = 0; i < std::min(room, text.size()) && s.x[3]; ++i) {
            m.write8(s.x[3] + i * 2, static_cast<std::uint8_t>(text[i]));
            m.write8(s.x[3] + i * 2 + 1, static_cast<std::uint8_t>(text[i] >> 8));
        }
    });
    // Posting to this process delivers the event to the application's queue
    // as an NSEvent; other processes cannot be reached.
    const auto post_here = [this](Address event_object) {
        const auto ns_event = objc.find_class("NSEvent");
        const auto app_class = objc.find_class("NSApplication");
        if (!ns_event || !app_class) throw std::runtime_error("Alchemy: posting a CGEvent needs AppKit");
        CallRegs make{};
        make.x[2] = event_object;
        const auto converted = objc.send(ns_event, "eventWithCGEvent:", make).x0;
        const auto app = objc.send(app_class, "sharedApplication").x0;
        CallRegs post{};
        post.x[2] = converted;
        post.x[3] = 0;
        if (converted && app) static_cast<void>(objc.send(app, "postEvent:atStart:", post));
    };
    raw(core_graphics, "_CGEventPostToPid", [this, post_here](CpuState& s, GuestMemory&) {
        const auto pid = static_cast<std::int32_t>(s.x[0]);
        if (pid != static_cast<std::int32_t>(call(libsystem, "_getpid", {})))
            throw std::runtime_error("Alchemy: CGEventPostToPid to another process is unsupported (no system event delivery)");
        post_here(s.x[1]);
    });
    // CGEventPostToPSN(ProcessSerialNumber*, event): the current process
    // ({0, kCurrentProcess = 2}) only.
    raw(core_graphics, "_CGEventPostToPSN", [post_here](CpuState& s, GuestMemory& m) {
        if (!s.x[0] || m.read32(s.x[0]) != 0 || m.read32(s.x[0] + 4) != 2)
            throw std::runtime_error("Alchemy: CGEventPostToPSN to another process is unsupported (no system event delivery)");
        post_here(s.x[1]);
    });
    // ---- event sources ----
    source_class = objc.find_class("__AlchemyCGEventSource");
    if (!source_class) source_class = objc.register_native_class("__AlchemyCGEventSource", objc.find_class("NSObject"), 8);
    raw(core_graphics, "_CGEventSourceCreate", [this](CpuState& s, GuestMemory&) {
        auto value = std::make_shared<CgEventSource>();
        value->state_id = static_cast<std::int32_t>(s.x[0]);
        const auto object = objc.allocate(source_class);
        static_cast<void>(objc.host_state<CgEventSource>(object, [&] { return value; }));
        s.x[0] = object;
    });
    const auto with_source = [this](Address object) {
        const auto value = source(object);
        if (!value) throw std::runtime_error("Alchemy: the object is not a CGEventSource");
        return value;
    };
    raw(core_graphics, "_CGEventSourceGetSourceStateID", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = static_cast<std::uint32_t>(value->state_id);
    });
    raw(core_graphics, "_CGEventSourceGetKeyboardType", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = value->keyboard_type;
    });
    raw(core_graphics, "_CGEventSourceSetKeyboardType", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); value->keyboard_type = static_cast<std::uint32_t>(s.x[1]);
    });
    raw(core_graphics, "_CGEventSourceGetPixelsPerLine", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); return_real(s, value->pixels_per_line);
    });
    raw(core_graphics, "_CGEventSourceSetPixelsPerLine", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); value->pixels_per_line = real(s, 0);
    });
    raw(core_graphics, "_CGEventSourceGetLocalEventsSuppressionInterval", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); return_real(s, value->suppression_interval);
    });
    raw(core_graphics, "_CGEventSourceSetLocalEventsSuppressionInterval", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); value->suppression_interval = real(s, 0);
    });
    raw(core_graphics, "_CGEventSourceGetUserData", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); s.x[0] = static_cast<std::uint64_t>(value->user_data);
    });
    raw(core_graphics, "_CGEventSourceSetUserData", [with_source](CpuState& s, GuestMemory&) {
        const auto value = with_source(s.x[0]); std::lock_guard lock(value->mutex); value->user_data = static_cast<std::int64_t>(s.x[1]);
    });
    raw(core_graphics, "_CGEventSourceGetTypeID", [this](CpuState& s, GuestMemory&) {
        const auto probe = objc.allocate(source_class);
        static_cast<void>(objc.host_state<CgEventSource>(probe));
        s.x[0] = call("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", "_CFGetTypeID", {probe});
    });
    // The pointer buttons and modifier keys held now (the window server's view).
    raw(core_graphics, "_CGEventSourceButtonState", [this](CpuState& s, GuestMemory&) {
        const auto ns_event = objc.find_class("NSEvent");
        const auto pressed = ns_event ? objc.send(ns_event, "pressedMouseButtons").x0 : 0;
        s.x[0] = (pressed >> (static_cast<std::uint32_t>(s.x[1]) & 63)) & 1;
    });
    raw(core_graphics, "_CGEventSourceFlagsState", [this](CpuState& s, GuestMemory&) {
        const auto ns_event = objc.find_class("NSEvent");
        s.x[0] = ns_event ? objc.send(ns_event, "modifierFlags").x0 : 0;
    });
    // CGEventCreateData / CGEventCreateFromData: Alchemy's own serialization
    // (alchemy/gui/cg_event_record.hpp; AppKit's NSEvent bridging uses it).
    raw(core_graphics, "_CGEventCreateData", [this](CpuState& s, GuestMemory&) {
        const auto value = event(s.x[1]);
        cg_event::Record record;
        {
            std::lock_guard lock(value->mutex);
            record = {value->type, value->x, value->y, value->flags, value->timestamp, value->fields};
        }
        s.x[0] = bridge->data(cg_event::encode(record));
    });
    raw(core_graphics, "_CGEventCreateFromData", [this](CpuState& s, GuestMemory&) {
        if (!s.x[1] || !bridge->is_data(s.x[1])) { s.x[0] = 0; return; }
        const auto bytes = bridge->bytes(s.x[1]);
        const auto record = cg_event::decode(bytes);
        if (!record) { s.x[0] = 0; return; }
        auto value = std::make_shared<CgEvent>();
        value->type = record->type;
        value->x = record->x;
        value->y = record->y;
        value->flags = record->flags;
        value->timestamp = record->timestamp;
        value->fields = record->fields;
        s.x[0] = make_event(value);
    });
    // double CGEventSourceSecondsSinceLastEventType(stateID, eventType): the
    // host's last-input time (all input types share it).
    raw(core_graphics, "_CGEventSourceSecondsSinceLastEventType", [](CpuState& s, GuestMemory&) {
        double seconds = 0;
        if (const auto idle = alchemy::host::ui::idle_ms()) seconds = static_cast<double>(*idle) / 1000.0;
        return_real(s, seconds);
    });
    // uint32_t CGEventSourceCounterForEventType(stateID, eventType): no input events of the type counted yet.
    constant(core_graphics, "_CGEventSourceCounterForEventType", 0);
    // CGEventTapCreate: listen-only taps are the support kit taps (never fed);
    // filtering taps need accessibility access and are refused (NULL).
    raw(core_graphics, "_CGEventTapCreate", [this](CpuState& s, GuestMemory&) {
        if (s.x[2] != 1) { s.x[0] = 0; return; }
        s.x[0] = call(core_graphics, "_CGEventTapCreateForPid",
            {call(libsystem, "_getpid", {}), s.x[1], s.x[2], s.x[3], s.x[4], s.x[5]});
    });
    // Displays.
    raw(core_graphics, "_CGDisplayCopyColorSpace", [this](CpuState& s, GuestMemory&) {
        s.x[0] = s.x[0] ? call(core_graphics, "_CGColorSpaceCreateDeviceRGB", {}) : 0;
    });
    constant_real(core_graphics, "_CGDisplayRotation", 0.0);
    constant(core_graphics, "_CGDisplayUsesForceToGray", 0);
    constant(core_graphics, "_CGFontRenderingGetFontSmoothingDisabled", 0);
    // Screen capture is granted for the process's own content only: the
    // window lists, their images and ScreenCaptureKit show nothing else
    // (darwin/screencapturekit/install.cpp, which registers the window lists).
    // CGDisplayStream is not available.
    constant(core_graphics, "_CGPreflightScreenCaptureAccess", 1);
    constant(core_graphics, "_CGRequestScreenCaptureAccess", 1);
    constant(core_graphics, "_CGDisplayStreamCreate", 0);
    raw(core_graphics, "_CGDisplayStreamGetRunLoopSource", [](CpuState& s, GuestMemory&) { impossible(s.x[0], "CGDisplayStreamGetRunLoopSource"); s.x[0] = 0; });
    for (const auto* name : {"_CGDisplayStreamStart", "_CGDisplayStreamStop"})
        raw(core_graphics, name, [](CpuState& s, GuestMemory&) { s.x[0] = status(cg_illegal_argument); });
    raw(core_graphics, "_CGDisplayStreamUpdateGetRects", [](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        s.x[0] = 0;
    });
    constant(core_graphics, "_CGDisplayStreamCreateWithDispatchQueue", 0);
    constant(core_graphics, "_CGDisplayStreamUpdateGetDropCount", 0);
    // Listening to other applications' input (input monitoring) is not available.
    constant(core_graphics, "_CGPreflightListenEventAccess", 0);
    constant(core_graphics, "_CGRequestListenEventAccess", 0);
    // Display fades: there is no fade reservation to hand out (the display is
    // the window server's; the host's screen is never faded), so every token
    // is invalid.
    constexpr std::int32_t cg_cannot_complete = 1004, cg_none_available = 1011;
    raw(core_graphics, "_CGAcquireDisplayFadeReservation", [](CpuState& s, GuestMemory& m) {
        if (s.x[0]) m.write32(s.x[0], 0);   // (seconds in s0, token*)
        s.x[0] = status(cg_none_available);
    });
    for (const auto* name : {"_CGDisplayFade", "_CGReleaseDisplayFadeReservation"})
        raw(core_graphics, name, [](CpuState& s, GuestMemory&) { s.x[0] = status(cg_illegal_argument); });
    constant(core_graphics, "_CGDisplayUsesOpenGLAcceleration", 1);   // the GPU presents the display
    // Gamma: the display has no adjustable transfer table; it reads as the
    // identity and cannot be changed.
    raw(core_graphics, "_CGGetDisplayTransferByTable", [](CpuState& s, GuestMemory& m) {
        // (display, capacity, red*, green*, blue*, sampleCount*)
        const auto count = static_cast<std::uint32_t>(std::min<std::uint64_t>(static_cast<std::uint32_t>(s.x[1]), 256));
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto value = std::bit_cast<std::uint32_t>(count > 1 ? static_cast<float>(i) / static_cast<float>(count - 1) : 1.0f);
            for (const auto table : {s.x[2], s.x[3], s.x[4]}) if (table) m.write32(table + i * 4, value);
        }
        if (s.x[5]) m.write32(s.x[5], count);
        s.x[0] = 0;
    });
    raw(core_graphics, "_CGSetDisplayTransferByTable", [](CpuState& s, GuestMemory&) { s.x[0] = status(cg_cannot_complete); });
    // The shielding window's level: the maximum window level (unverified).
    constant(core_graphics, "_CGShieldingWindowLevel", static_cast<std::uint32_t>(std::numeric_limits<std::int32_t>::max() - 16));
    // CGFontCreateWithPlatformFont(platformFontReference): an ATS font
    // reference; there are no ATS fonts, so none maps to a CGFont (NULL, as
    // for a reference that cannot be used).
    constant(core_graphics, "_CGFontCreateWithPlatformFont", 0);
    // Font variations: see install_variations (CGFontCopyVariationAxes, CGFontCopyVariations).
    // Variant copies are not made: the host faces have no variation instances (NULL, as for a
    // font that cannot be varied).
    constant(core_graphics, "_CGFontCreateCopyWithVariations", 0);
    // CGWindowLevel CGWindowLevelForKey(CGWindowLevelKey): CGWindowLevel.h's
    // levels, which AppKit's NS*WindowLevel values equal (normal 0, floating 3,
    // modal panel 8, main menu 24, status 25, pop-up menu 101, screen saver
    // 1000). The maximum and cursor levels are unverified (INT32_MAX - 16 and
    // one less, as commonly reported).
    raw(core_graphics, "_CGWindowLevelForKey", [](CpuState& s, GuestMemory&) {
        constexpr std::int32_t base = std::numeric_limits<std::int32_t>::min(), minimum = base + 1, desktop = minimum + 20,
                               maximum = std::numeric_limits<std::int32_t>::max() - 16;
        constexpr std::array<std::int32_t, 21> levels{
            base, minimum, desktop, -20 /* backstop menu */, 0 /* normal */, 3 /* floating */, 3 /* torn-off menu */,
            20 /* dock */, 24 /* main menu */, 25 /* status */, 8 /* modal panel */, 101 /* pop-up menu */, 500 /* dragging */,
            1000 /* screen saver */, maximum, 102 /* overlay */, 200 /* help */, 19 /* utility */, desktop + 20 /* desktop icon */,
            maximum - 1 /* cursor */, 1500 /* assistive tech high */};
        const auto key = static_cast<std::uint32_t>(s.x[0]);
        s.x[0] = static_cast<std::uint32_t>(key < levels.size() ? levels[key] : 0);
    });
    // Private window-server connection calls.
    constant(core_graphics, "_CGSMainConnectionID", 0);
    constant(core_graphics, "__CGSDefaultConnection", 0);
    // There is no CGS connection (the main one is 0), so none can be changed or
    // shut down (CGSShutdownServerConnections, which Firefox's content processes
    // call, answers kCGErrorInvalidConnection).
    for (const auto* name : {"_CGSSetWindowAlpha", "_CGSSetWindowTransform", "_CGSSetWindowWarp", "_CGSSetDenyWindowServerConnections",
                             "_CGSShutdownServerConnections"})
        failure(core_graphics, name, cg_invalid_connection);
    // CGImageRef CGSCreateRegisteredCursorImage(connection, name, hotSpot*)
    // (as VLC's open-source screen module declares it): no connection, no
    // registered cursor image (NULL; the hot spot is left as it is).
    constant(core_graphics, "_CGSCreateRegisteredCursorImage", 0);
    // Keys.
    for (const auto* name : {"kCGDisplayStreamColorSpace", "kCGDisplayStreamDestinationRect", "kCGDisplayStreamMinimumFrameTime",
                             "kCGDisplayStreamPreserveAspectRatio", "kCGDisplayStreamShowCursor", "kCGWindowBounds",
                             "kCGWindowIsOnscreen", "kCGWindowLayer", "kCGWindowName", "kCGWindowNumber", "kCGWindowOwnerName",
                             "kCGWindowOwnerPID", "kCGColorSpaceITUR_2100_HLG", "kCGColorSpaceITUR_2100_PQ",
                             "kCGDisplayStreamSourceRect", "kCGDisplayStreamQueueDepth", "kCGDisplayShowDuplicateLowResolutionModes",
                             "kCGFontVariationAxisName", "kCGFontVariationAxisMinValue", "kCGFontVariationAxisMaxValue",
                             "kCGFontVariationAxisDefaultValue", "kCGColorSpaceDisplayP3_PQ", "kCGColorSpaceDisplayP3_HLG"})
        string(core_graphics, "_" + std::string(name), name);
}

void GraphicsGaps::install_quartz_core() {
    // CATransform3D: 16 doubles (m11 ... m44).
    std::array<double, 16> identity{};
    identity[0] = identity[5] = identity[10] = identity[15] = 1.0;
    std::vector<std::uint8_t> bytes(128);
    std::memcpy(bytes.data(), identity.data(), 128);
    data(quartz_core, "_CATransform3DIdentity", bytes, 8);
    string(quartz_core, "_kCATransactionDisableActions", "disableActions");
    // Remote layer hosting (CAContext, CALayerHost) is not available; EDR
    // metadata and OpenGL / transform layers are class shells. CAContext
    // declares no properties, so class_getProperty(CAContext, "contextId")
    // is NULL and Chrome's RemoteLayerAPISupported probe falls back to
    // IOSurface presentation *(design)*.
    const auto context_class = cls(quartz_core, "CAContext", "NSObject");
    for (const auto* selector : {"contextWithCGSConnection:options:", "remoteContextWithOptions:", "localContext"})
        method(context_class, selector, [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true);
    static_cast<void>(cls(quartz_core, "CAEDRMetadata", "NSObject"));
    static_cast<void>(cls(quartz_core, "CALayerHost", "CALayer"));
    // CATransformLayer is QuartzCore's (quartzcore.cpp).
}

void GraphicsGaps::install_core_text() {
    for (const auto& [symbol, value] : std::array<std::pair<const char*, const char*>, 10>{{
             {"_kCTFontCollectionRemoveDuplicatesOption", "RemoveDuplicates"},
             {"_kCTFontFeatureTypeIdentifierKey", "CTFeatureTypeIdentifier"},
             {"_kCTFontFeatureSelectorIdentifierKey", "CTFeatureSelectorIdentifier"},
             {"_kCTFontFormatAttribute", "NSCTFontFormatAttribute"},
             {"_kCTFontVariationAttribute", "NSCTFontVariationAttribute"},
             {"_kCTFontVariationAxisDefaultValueKey", "NSCTVariationAxisDefaultValue"},
             {"_kCTFontVariationAxisIdentifierKey", "NSCTVariationAxisIdentifier"},
             {"_kCTFontVariationAxisMaximumValueKey", "NSCTVariationAxisMaximumValue"},
             {"_kCTFontVariationAxisMinimumValueKey", "NSCTVariationAxisMinimumValue"},
             {"_kCTFontVariationAxisNameKey", "NSCTVariationAxisName"}}})
        string(core_text, symbol, value);
    // kCTVersionNumber14_0: the reported system is macOS 14.
    constant(core_text, "_CTGetCoreTextVersion", 0x00100000);
    // Font collections: every available family.
    collection_class = objc.find_class("__AlchemyCTFontCollection");
    if (!collection_class) collection_class = objc.register_native_class("__AlchemyCTFontCollection", objc.find_class("NSObject"), 8);
    if (!has(core_text, "_CTFontCollectionCreateFromAvailableFonts")) {
        static_cast<void>(objc.add_native_method(collection_class, "dealloc", [self = shared_from_this(), this](CpuState& s, GuestMemory&) {
            if (const auto value = objc.find_host_state<FontCollection>(s.x[0])) {
                release(std::exchange(value->descriptors, 0));
                release(std::exchange(value->exclusions, 0));
            }
            static_cast<void>(objc.send_super(s.x[0], collection_class, objc.selector("dealloc")));
        }, false, "v@:"));
    }
    raw(core_text, "_CTFontCollectionCreateFromAvailableFonts", [this](CpuState& s, GuestMemory&) {
        const auto families = call(core_text, "_CTFontManagerCopyAvailableFontFamilyNames", {});
        const auto key = bridge->constant(core_text, "_kCTFontFamilyNameAttribute");
        std::vector<Address> descriptors;
        for (const auto family : families ? cf.array_values(families) : std::vector<Address>{}) {
            const auto attributes = cf.dictionary(std::vector<std::pair<Address, Address>>{{key, family}});
            const auto descriptor = call(core_text, "_CTFontDescriptorCreateWithAttributes", {attributes});
            release(attributes);
            if (descriptor) descriptors.push_back(descriptor);
        }
        release(families);
        auto value = std::make_shared<FontCollection>();
        value->descriptors = cf.array(descriptors);
        for (const auto descriptor : descriptors) release(descriptor);
        const auto object = objc.allocate(collection_class);
        static_cast<void>(objc.host_state<FontCollection>(object, [&] { return value; }));
        s.x[0] = object;
    });
    // The matching descriptors: the normalized descriptors of the fonts each
    // query descriptor matches (CTFontDescriptorCreateMatchingFontDescriptors:
    // every face of a family, with its name, style and traits), less those an
    // exclusion descriptor names (its PostScript name, else its family). +1 each.
    const auto matching = [this](const FontCollection& value) {
        const auto attribute = [this](Address descriptor, const char* key) {
            const auto key_string = cf.string(key);
            const auto found = call(core_text, "_CTFontDescriptorCopyAttribute", {descriptor, key_string});
            release(key_string);
            std::string text = found ? cf.utf8(found) : std::string();
            if (found) release(found);
            return text;
        };
        std::vector<std::pair<std::string, std::string>> excluded;   // (attribute, value)
        for (const auto descriptor : value.exclusions ? cf.array_values(value.exclusions) : std::vector<Address>{})
            for (const auto* key : {"NSFontNameAttribute", "NSFontFamilyAttribute"})
                if (auto text = attribute(descriptor, key); !text.empty()) { excluded.emplace_back(key, std::move(text)); break; }
        std::vector<Address> kept;
        for (const auto query : value.descriptors ? cf.array_values(value.descriptors) : std::vector<Address>{}) {
            const auto matches = call(core_text, "_CTFontDescriptorCreateMatchingFontDescriptors", {query, 0});
            for (const auto descriptor : matches ? cf.array_values(matches) : std::vector<Address>{}) {
                const bool out = std::any_of(excluded.begin(), excluded.end(), [&](const auto& entry) {
                    return attribute(descriptor, entry.first.c_str()) == entry.second;
                });
                if (!out) kept.push_back(call(core_foundation, "_CFRetain", {descriptor}));
            }
            if (matches) release(matches);
        }
        return kept;
    };
    raw(core_text, "_CTFontCollectionCreateMatchingFontDescriptors", [this, matching](CpuState& s, GuestMemory&) {
        const auto value = s.x[0] ? objc.find_host_state<FontCollection>(s.x[0]) : nullptr;
        if (!value) throw std::runtime_error("Alchemy: CTFontCollectionCreateMatchingFontDescriptors needs a CTFontCollection");
        const auto kept = matching(*value);
        s.x[0] = kept.empty() ? 0 : cf.array(kept);
        for (const auto descriptor : kept) release(descriptor);
    });
    raw(core_text, "_CTFontCollectionCreateMatchingFontDescriptorsWithOptions", [this](CpuState& s, GuestMemory&) {
        s.x[0] = call(core_text, "_CTFontCollectionCreateMatchingFontDescriptors", {s.x[0]});   // (collection, options)
    });
    // Collections of given descriptors, and copies with more.
    const auto make_collection = [this](std::vector<Address> descriptors) {
        auto value = std::make_shared<FontCollection>();
        value->descriptors = cf.array(descriptors);
        const auto object = objc.allocate(collection_class);
        static_cast<void>(objc.host_state<FontCollection>(object, [&] { return value; }));
        return object;
    };
    const auto collection_of = [this](Address object, const char* api) {
        const auto value = object ? objc.find_host_state<FontCollection>(object) : nullptr;
        if (!value) throw std::runtime_error(std::string("Alchemy: ") + api + " needs a CTFontCollection");
        return value;
    };
    raw(core_text, "_CTFontCollectionCreateWithFontDescriptors", [this, make_collection](CpuState& s, GuestMemory&) {
        // (descriptors, options)
        s.x[0] = make_collection(s.x[0] ? cf.array_values(s.x[0]) : std::vector<Address>{});
    });
    raw(core_text, "_CTFontCollectionCreateCopyWithFontDescriptors", [this, make_collection, collection_of](CpuState& s, GuestMemory&) {
        // (original, descriptors, options)
        auto descriptors = cf.array_values(collection_of(s.x[0], "CTFontCollectionCreateCopyWithFontDescriptors")->descriptors);
        for (const auto descriptor : s.x[1] ? cf.array_values(s.x[1]) : std::vector<Address>{}) descriptors.push_back(descriptor);
        s.x[0] = make_collection(std::move(descriptors));
    });
    // (collection, sortCallback(first, second, refCon) -> CFComparisonResult, refCon)
    raw(core_text, "_CTFontCollectionCreateMatchingFontDescriptorsSortedWithCallback", [this, collection_of, matching](CpuState& s, GuestMemory&) {
        auto descriptors = matching(*collection_of(s.x[0], "CTFontCollectionCreateMatchingFontDescriptorsSortedWithCallback"));
        if (const auto callback = s.x[1]) {
            const auto context = s.x[2];
            std::stable_sort(descriptors.begin(), descriptors.end(), [this, callback, context](Address a, Address b) {
                CallRegs registers{};
                registers.x[0] = a;
                registers.x[1] = b;
                registers.x[2] = context;
                return static_cast<std::int64_t>(EngineAdapter(process.calling_engine()).call_regs(callback, registers).x0) < 0;
            });
        }
        s.x[0] = descriptors.empty() ? 0 : cf.array(descriptors);
        for (const auto descriptor : descriptors) release(descriptor);
    });
    raw(core_text, "_CTFontCollectionCopyQueryDescriptors", [this, collection_of](CpuState& s, GuestMemory&) {
        const auto value = collection_of(s.x[0], "CTFontCollectionCopyQueryDescriptors");
        s.x[0] = value->descriptors ? cf.copy(value->descriptors) : 0;
    });
    raw(core_text, "_CTFontCollectionCopyExclusionDescriptors", [this, collection_of](CpuState& s, GuestMemory&) {
        const auto value = collection_of(s.x[0], "CTFontCollectionCopyExclusionDescriptors");
        s.x[0] = value->exclusions ? cf.copy(value->exclusions) : 0;
    });
    raw(core_text, "_CTFontCollectionCreateMutableCopy", [this, make_collection, collection_of](CpuState& s, GuestMemory&) {
        const auto value = collection_of(s.x[0], "CTFontCollectionCreateMutableCopy");
        const auto copy = make_collection(value->descriptors ? cf.array_values(value->descriptors) : std::vector<Address>{});
        if (value->exclusions) objc.find_host_state<FontCollection>(copy)->exclusions = cf.copy(value->exclusions);
        s.x[0] = copy;
    });
    for (const auto& [symbol, exclusions] : std::initializer_list<std::pair<const char*, bool>>{
             {"_CTFontCollectionSetQueryDescriptors", false}, {"_CTFontCollectionSetExclusionDescriptors", true}}) {
        const bool set_exclusions = exclusions;
        raw(core_text, symbol, [this, collection_of, set_exclusions](CpuState& s, GuestMemory&) {
            const auto value = collection_of(s.x[0], "CTFontCollectionSet...Descriptors");
            auto& slot = set_exclusions ? value->exclusions : value->descriptors;
            release(std::exchange(slot, s.x[1] ? cf.copy(s.x[1]) : 0));
        });
    }
    // The values of one attribute (or a dictionary of several) for each matching descriptor.
    raw(core_text, "_CTFontCollectionCopyFontAttribute", [this, collection_of, matching](CpuState& s, GuestMemory&) {
        // (collection, attributeName, options)
        std::vector<Address> values;
        for (const auto descriptor : matching(*collection_of(s.x[0], "CTFontCollectionCopyFontAttribute"))) {
            const auto found = call(core_text, "_CTFontDescriptorCopyAttribute", {descriptor, s.x[1]});
            values.push_back(found ? found : call(core_foundation, "_CFRetain", {bridge->constant(core_foundation, "_kCFNull")}));
            release(descriptor);
        }
        s.x[0] = cf.array(values);
        for (const auto value : values) release(value);
    });
    raw(core_text, "_CTFontCollectionCopyFontAttributes", [this, collection_of, matching](CpuState& s, GuestMemory&) {
        // (collection, attributeNames (CFSet), options)
        std::vector<Address> names;
        if (s.x[1]) {
            const auto count = call(core_foundation, "_CFSetGetCount", {s.x[1]});
            const auto buffer = malloc(std::max<std::uint64_t>(count, 1) * 8);
            static_cast<void>(call(core_foundation, "_CFSetGetValues", {s.x[1], buffer}));
            for (std::uint64_t i = 0; i < count; ++i) names.push_back(memory().read64(buffer + i * 8));
            free(buffer);
        }
        std::vector<Address> dictionaries;
        for (const auto descriptor : matching(*collection_of(s.x[0], "CTFontCollectionCopyFontAttributes"))) {
            std::vector<std::pair<Address, Address>> pairs;
            for (const auto name : names)
                if (const auto found = call(core_text, "_CTFontDescriptorCopyAttribute", {descriptor, name})) pairs.push_back({name, found});
            dictionaries.push_back(cf.dictionary(pairs));
            for (const auto& [name, found] : pairs) release(found);
            release(descriptor);
        }
        s.x[0] = cf.array(dictionaries);
        for (const auto dictionary : dictionaries) release(dictionary);
    });
    // CFGetTypeID of a collection.
    raw(core_text, "_CTFontCollectionGetTypeID", [this, make_collection](CpuState& s, GuestMemory&) {
        const auto sample = make_collection({});
        s.x[0] = call(core_foundation, "_CFGetTypeID", {sample});
        release(sample);
    });
    // CTFontCopyAvailableTables(font, options): the tags CTFontCopyTable finds
    // (an array of CTFontTableTag values, not CF objects).
    // The tables a font has, by probing the known tags with `copy` (an array of
    // table tag values, not CF objects): CTFontCopyAvailableTables(font,
    // options) and CGFontCopyTableTags(font).
    const auto table_tags = [this](CpuState& s, GuestMemory& m, std::string_view library, const char* copy, bool options) {
        static constexpr std::array<const char*, 64> tags{
            "BASE", "CBDT", "CBLC", "CFF ", "CFF2", "COLR", "CPAL", "DSIG", "EBDT", "EBLC", "EBSC", "GDEF", "GPOS", "GSUB",
            "HVAR", "JSTF", "LTSH", "MATH", "MERG", "MVAR", "OS/2", "PCLT", "STAT", "SVG ", "VDMX", "VORG", "VVAR", "ankr",
            "avar", "bdat", "bhed", "bloc", "bsln", "cmap", "cvar", "cvt ", "feat", "fpgm", "fvar", "gasp", "glyf", "gvar",
            "hdmx", "head", "hhea", "hmtx", "just", "kern", "kerx", "lcar", "loca", "ltag", "maxp", "meta", "morx", "name",
            "opbd", "post", "prep", "prop", "sbix", "trak", "vhea", "vmtx"};
        std::vector<Address> found;
        for (const auto* tag : tags) {
            const auto code = (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[0])) << 24) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[1])) << 16) |
                (static_cast<std::uint32_t>(static_cast<unsigned char>(tag[2])) << 8) | static_cast<unsigned char>(tag[3]);
            const auto table = options ? call(library, copy, {s.x[0], code, 0}) : call(library, copy, {s.x[0], code});
            if (table) { found.push_back(code); release(table); }
        }
        const auto values = process.allocate_guest(std::max<std::size_t>(found.size(), 1) * 8);
        for (std::size_t index = 0; index < found.size(); ++index) m.write64(values + index * 8, found[index]);
        s.x[0] = call(core_foundation, "_CFArrayCreate", {0, values, found.size(), 0});
        process.release_guest(values);
    };
    raw(core_graphics, "_CGFontCopyTableTags", [table_tags](CpuState& s, GuestMemory& m) {
        table_tags(s, m, core_graphics, "_CGFontCopyTableForTag", false);
    });
    // CTFontCopyFeatures: the fonts' 'feat' feature descriptions are not read, so none are listed.
    constant(core_text, "_CTFontCopyFeatures", 0);
    raw(core_text, "_CTFontCopyAvailableTables", [table_tags](CpuState& s, GuestMemory& m) {
        table_tags(s, m, core_text, "_CTFontCopyTable", true);
    });
    // CTFontCopyCharacterSet(font): the BMP characters the font maps to glyphs.
    raw(core_text, "_CTFontCopyCharacterSet", [this](CpuState& s, GuestMemory& m) {
        const auto set = call(core_foundation, "_CFCharacterSetCreateMutable", {0});
        constexpr std::uint32_t chunk = 4096;
        const auto characters = process.allocate_guest(chunk * 2), glyphs = process.allocate_guest(chunk * 2);
        std::vector<std::uint8_t> units(chunk * 2), mapped(chunk * 2);
        for (std::uint32_t base = 0; base < 0x10000; base += chunk) {
            for (std::uint32_t i = 0; i < chunk; ++i) {
                auto c = base + i;
                if (c >= 0xd800 && c < 0xe000) c = 0;   // surrogate units are not characters
                units[i * 2] = static_cast<std::uint8_t>(c);
                units[i * 2 + 1] = static_cast<std::uint8_t>(c >> 8);
            }
            m.write_bytes(characters, units);
            m.fill_bytes(glyphs, 0, chunk * 2);
            static_cast<void>(call(core_text, "_CTFontGetGlyphsForCharacters", {s.x[0], characters, glyphs, chunk}));
            m.read_bytes(glyphs, mapped);
            std::uint32_t run = 0, start = 0;
            for (std::uint32_t i = 0; i <= chunk; ++i) {
                const auto c = base + i;
                const bool present = i < chunk && !(c >= 0xd800 && c < 0xe000) && c != 0 && (mapped[i * 2] | mapped[i * 2 + 1]);
                if (present) { if (!run) start = c; ++run; }
                else if (run) { static_cast<void>(call(core_foundation, "_CFCharacterSetAddCharactersInRange", {set, start, run})); run = 0; }
            }
        }
        process.release_guest(characters);
        process.release_guest(glyphs);
        s.x[0] = set;
    });
    // Font variations: the axes of a variable font's 'fvar' table (OpenType
    // spec), named from its 'name' table (English). A font without 'fvar' has
    // none (NULL). Faces are always at their default instance, so the current
    // variation is each axis's default.
    struct Axis {
        std::uint32_t tag{};
        double minimum{}, fallback{}, maximum{};
        std::string name;
    };
    const auto axes_of = [this](GuestMemory& m, Address font, std::string_view library, const char* copy, bool options) {
        const auto table = [&](std::uint32_t tag) {
            std::vector<std::uint8_t> bytes;
            const auto data = options ? call(library, copy, {font, tag, 0}) : call(library, copy, {font, tag});
            if (!data) return bytes;
            bytes.resize(static_cast<std::size_t>(call(core_foundation, "_CFDataGetLength", {data})));
            if (!bytes.empty()) m.read_bytes(call(core_foundation, "_CFDataGetBytePtr", {data}), bytes);
            release(data);
            return bytes;
        };
        std::vector<Axis> axes;
        if (!font) return axes;
        const auto fvar = table(0x66766172);   // 'fvar'
        const auto u16 = [](const std::vector<std::uint8_t>& b, std::size_t at) -> std::uint32_t { return at + 2 <= b.size() ? (b[at] << 8 | b[at + 1]) : 0; };
        const auto u32 = [&](const std::vector<std::uint8_t>& b, std::size_t at) { return u16(b, at) << 16 | u16(b, at + 2); };
        const auto fixed = [&](const std::vector<std::uint8_t>& b, std::size_t at) { return static_cast<std::int32_t>(u32(b, at)) / 65536.0; };
        if (fvar.size() < 16) return axes;
        const auto offset = u16(fvar, 4), count = u16(fvar, 8), size = u16(fvar, 10);
        if (size < 20) return axes;
        const auto names = table(0x6e616d65);   // 'name'
        const auto name_of = [&](std::uint32_t id) {
            // Windows English (UTF-16BE), then Macintosh English, then Unicode.
            std::string best;
            int rank = 0;
            const auto records = u16(names, 2), storage = u16(names, 4);
            for (std::uint32_t r = 0; r < records; ++r) {
                const std::size_t at = 6 + static_cast<std::size_t>(r) * 12;
                if (at + 12 > names.size() || u16(names, at + 6) != id) continue;
                const auto platform = u16(names, at), language = u16(names, at + 4), length = u16(names, at + 8);
                const std::size_t start = storage + u16(names, at + 10);
                if (start + length > names.size()) continue;
                const int this_rank = platform == 3 && language == 0x409 ? 3 : platform == 1 && language == 0 ? 2 : platform == 0 ? 1 : 0;
                if (this_rank <= rank) continue;
                std::string text;
                if (platform == 1) text.assign(names.begin() + static_cast<std::ptrdiff_t>(start), names.begin() + static_cast<std::ptrdiff_t>(start + length));
                else
                    for (std::size_t i = start; i + 1 < start + length; i += 2) {
                        const auto unit = u16(names, i);   // the axis names are ASCII in practice; others become '?'
                        text.push_back(unit < 0x80 ? static_cast<char>(unit) : '?');
                    }
                best = std::move(text);
                rank = this_rank;
            }
            return best;
        };
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::size_t at = offset + static_cast<std::size_t>(i) * size;
            if (at + 20 > fvar.size()) break;
            Axis axis{u32(fvar, at), fixed(fvar, at + 4), fixed(fvar, at + 8), fixed(fvar, at + 12), name_of(u16(fvar, at + 18))};
            if (axis.name.empty())
                for (int shift = 24; shift >= 0; shift -= 8) axis.name.push_back(static_cast<char>(axis.tag >> shift));   // its tag
            axes.push_back(std::move(axis));
        }
        return axes;
    };
    // CGFontCopyVariationAxes: dictionaries of kCGFontVariationAxisName / MinValue / MaxValue / DefaultValue.
    raw(core_graphics, "_CGFontCopyVariationAxes", [this, axes_of](CpuState& s, GuestMemory& m) {
        const auto axes = axes_of(m, s.x[0], core_graphics, "_CGFontCopyTableForTag", false);
        if (axes.empty()) { s.x[0] = 0; return; }
        const auto key = [this](const char* name) { return bridge->constant(core_graphics, name); };
        std::vector<Address> dictionaries;
        for (const auto& axis : axes) {
            const std::pair<Address, Address> entries[] = {{key("_kCGFontVariationAxisName"), cf.string(axis.name)},
                                                           {key("_kCGFontVariationAxisMinValue"), cf.real(axis.minimum)},
                                                           {key("_kCGFontVariationAxisMaxValue"), cf.real(axis.maximum)},
                                                           {key("_kCGFontVariationAxisDefaultValue"), cf.real(axis.fallback)}};
            dictionaries.push_back(cf.dictionary(entries));
            for (const auto& [name, value] : entries) release(value);
        }
        s.x[0] = cf.array(dictionaries);
        for (const auto dictionary : dictionaries) release(dictionary);
    });
    // CGFontCopyVariations: each axis's name to its (default) value.
    raw(core_graphics, "_CGFontCopyVariations", [this, axes_of](CpuState& s, GuestMemory& m) {
        const auto axes = axes_of(m, s.x[0], core_graphics, "_CGFontCopyTableForTag", false);
        if (axes.empty()) { s.x[0] = 0; return; }
        std::vector<std::pair<Address, Address>> entries;
        for (const auto& axis : axes) entries.push_back({cf.string(axis.name), cf.real(axis.fallback)});
        s.x[0] = cf.dictionary(entries);
        for (const auto& [name, value] : entries) { release(name); release(value); }
    });
    // CTFontCopyVariationAxes: dictionaries of the axis identifier (its tag as a number), minimum,
    // maximum, default and name.
    raw(core_text, "_CTFontCopyVariationAxes", [this, axes_of](CpuState& s, GuestMemory& m) {
        const auto axes = axes_of(m, s.x[0], core_text, "_CTFontCopyTable", true);
        if (axes.empty()) { s.x[0] = 0; return; }
        const auto key = [this](const char* name) { return bridge->constant(core_text, name); };
        std::vector<Address> dictionaries;
        for (const auto& axis : axes) {
            const std::pair<Address, Address> entries[] = {{key("_kCTFontVariationAxisIdentifierKey"), cf.integer(axis.tag)},
                                                           {key("_kCTFontVariationAxisMinimumValueKey"), cf.real(axis.minimum)},
                                                           {key("_kCTFontVariationAxisMaximumValueKey"), cf.real(axis.maximum)},
                                                           {key("_kCTFontVariationAxisDefaultValueKey"), cf.real(axis.fallback)},
                                                           {key("_kCTFontVariationAxisNameKey"), cf.string(axis.name)}};
            dictionaries.push_back(cf.dictionary(entries));
            for (const auto& [name, value] : entries) release(value);
        }
        s.x[0] = cf.array(dictionaries);
        for (const auto dictionary : dictionaries) release(dictionary);
    });
    // CTFontCopyVariation: each axis identifier to its (default) value.
    raw(core_text, "_CTFontCopyVariation", [this, axes_of](CpuState& s, GuestMemory& m) {
        const auto axes = axes_of(m, s.x[0], core_text, "_CTFontCopyTable", true);
        if (axes.empty()) { s.x[0] = 0; return; }
        std::vector<std::pair<Address, Address>> entries;
        for (const auto& axis : axes) entries.push_back({cf.integer(axis.tag), cf.real(axis.fallback)});
        s.x[0] = cf.dictionary(entries);
        for (const auto& [name, value] : entries) { release(name); release(value); }
    });
    // ATS font references do not exist.
    raw(core_text, "_CTFontGetPlatformFont", [](CpuState& s, GuestMemory& m) { if (s.x[1]) m.write64(s.x[1], 0); s.x[0] = 0; });
    // System UI fonts have names starting with '.' (".SFNS-Regular").
    raw(core_text, "_CTFontDescriptorIsSystemUIFont", [this](CpuState& s, GuestMemory&) {
        if (!s.x[0]) { s.x[0] = 0; return; }
        const auto name = call(core_text, "_CTFontDescriptorCopyAttribute", {s.x[0], bridge->constant(core_text, "_kCTFontNameAttribute")});
        const bool system = name && bridge->is_string(name) && cf.utf8(name).starts_with(".");
        release(name);
        s.x[0] = system;
    });
    // libhvf (/usr/lib/libhvf.dylib): Apple's HVF part renderer, as FreeType's
    // open-source HVF driver (src/hvf) calls it. No HVF renderer exists here:
    // HVF_part_renderer_storage_size answers 0, which FreeType reads as "no
    // renderer" and refuses the face (Invalid_Table), so no renderer is ever
    // opened. The calls on a renderer fail (nonzero), report no axes, and
    // closing or clearing one does nothing.
    constexpr std::string_view libhvf = "/usr/lib/libhvf.dylib";
    constant(libhvf, "_HVF_part_renderer_storage_size", 0);
    for (const auto* name : {"_HVF_open_part_renderer", "_HVF_set_render_part", "_HVF_render_current_part", "_HVF_set_axis_value"})
        constant(libhvf, name, 0xffffffffU);   // int -1
    constant(libhvf, "_HVF_render_part_axis_count", 0);
    for (const auto* name : {"_HVF_close_part_renderer", "_HVF_clear_part_cache"}) constant(libhvf, name, 0);
}

void GraphicsGaps::install_misc() {
    // (IOSurface's plane keys are QuartzCore's iosurface.cpp.)
    // CoreImage: no feature detectors are available.
    for (const auto* name : {"CIDetectorAccuracy", "CIDetectorAccuracyHigh", "CIDetectorAccuracyLow", "CIDetectorTypeFace",
                             "CIDetectorTypeQRCode", "CIDetectorTypeText"})
        string(core_image, "_" + std::string(name), name);
    const auto detector = cls(core_image, "CIDetector", "NSObject");
    method(detector, "detectorOfType:context:options:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true);
    // Carbon.
    raw(carbon, "_EnableSecureEventInput", [this](CpuState& s, GuestMemory&) { std::lock_guard lock(mutex); ++secure_input; s.x[0] = 0; });
    // Boolean IsSecureEventInputEnabled(void): this process's count (no system-wide secure input exists here).
    raw(carbon, "_IsSecureEventInputEnabled", [this](CpuState& s, GuestMemory&) { std::lock_guard lock(mutex); s.x[0] = secure_input > 0 ? 1 : 0; });
    raw(carbon, "_DisableSecureEventInput", [this](CpuState& s, GuestMemory&) {
        std::lock_guard lock(mutex);
        if (secure_input) --secure_input;
        s.x[0] = 0;
    });
    // PhysicalKeyboardLayoutType KBGetLayoutType(keyboardType): from the host keyboard.
    raw(carbon, "_KBGetLayoutType", [](CpuState& s, GuestMemory&) {
        std::uint32_t layout = fourcc("ANSI");
        if (const auto kind = alchemy::host::ui::keyboard_kind()) {
            if (*kind == alchemy::host::ui::KeyboardKind::jis) layout = fourcc("JIS ");
            else if (*kind == alchemy::host::ui::KeyboardKind::iso) layout = fourcc("ISO ");
        }
        s.x[0] = layout;
    });
    raw(carbon, "_LMGetKbdLast", [this](CpuState& s, GuestMemory&) { s.x[0] = call(carbon, "_LMGetKbdType", {}) & 0xff; });
    raw(carbon, "_TISCreateASCIICapableInputSourceList", [this](CpuState& s, GuestMemory&) {
        const auto source = call(carbon, "_TISCopyCurrentASCIICapableKeyboardInputSource", {});
        std::vector<Address> values;
        if (source) values.push_back(source);
        s.x[0] = cf.array(values);
        release(source);
    });
    // Text Services Manager documents are not modelled.
    failure(carbon, "_TSMSetDocumentProperty", -50);
    failure(carbon, "_TSMRemoveDocumentProperty", -50);
    // ApplicationServices (process manager / universal access).
    failure(application_services, "_GetProcessInformation", -600);   // procNotFound
    // No Dock exists, so every Alchemy process already behaves as a daemon (no Dock tile).
    constant(application_services, "_SetApplicationIsDaemon", 0);
    constant(application_services, "_UAZoomEnabled", 0);
}

void GraphicsGaps::install() {
    install_core_graphics();
    install_quartz_core();
    install_core_text();
    install_misc();
}

} // namespace

void install_graphics_gaps(InstallContext& context) { std::make_shared<GraphicsGaps>(context)->install(); }

} // namespace alchemy::gui::fill
