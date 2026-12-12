// The G3 controls (src/alchemy/darwin/kit/completion/controls/) over AppKit and the
// fake window server: their API, drawing (pixels of the presented backing
// store), mouse and keyboard handling through window-server events, and nib
// decoding from project-authored NIBArchives (nib_archive.cpp encodes
// them). Native classes stand in for guest subclasses and targets, so every
// call goes through ObjcRuntime::send. Headless: no host windows.
#include "alchemy/darwin/appkit/controls_internal.hpp"
#include "alchemy/darwin/appkit/nib_archive.hpp"
#include "alchemy/darwin_frameworks.hpp"
#include "alchemy/darwin_numeric.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/foundation_bridge.hpp"
#include "alchemy/darwin/kit/completion/completion_kit.hpp"
#include "alchemy/darwin/kit/completion/runtime/common.hpp"
#include "alchemy/darwin/appkit/controls/layout.hpp"
#include "alchemy/darwin/appkit/drawing.hpp"
#include "alchemy/darwin/coregraphics/quartz2d.hpp"
#include "alchemy/darwin/quartzcore/quartzcore.hpp"
#include "alchemy/darwin/appkit/tests/fake_window_server.hpp"
#include "alchemy/darwin/foundation/date_format.hpp"

#include <algorithm>
#include <cctype>
#include <bit>
#include <cmath>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
namespace gui = alchemy::gui;
namespace nib = alchemy::gui::nib;
using Address = std::uint64_t;
using alchemy::CallRegs;
using alchemy::CallResult;
using transmute::CpuState;
using transmute::GuestMemory;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
std::vector<std::string> journal;
bool log_has(const std::string& entry) { return std::find(journal.begin(), journal.end(), entry) != journal.end(); }
std::string joined() {
    std::string out;
    for (const auto& entry : journal) out += (out.empty() ? "" : ", ") + entry;
    return out;
}

struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process{engine, [](unsigned, std::span<const std::uint8_t> bytes) {
        return alchemy::OutputResult{bytes.size(), 0}; }};
    alchemy::DarwinServices darwin{process};
    alchemy::ObjcRuntime objc{process};
    alchemy::CoreFoundation cf{process};
    std::unique_ptr<alchemy::FoundationBridge> foundation;
    gui::testing::FakeWindowServer server;
    std::shared_ptr<gui::completion_kit::Support> support;
    Address app{};

    Fixture() {
        alchemy::install_darwin_numeric(process);
        foundation = std::make_unique<alchemy::FoundationBridge>(process, objc, cf);
        alchemy::install_darwin_frameworks(process, objc, cf);
        gui::appkit::set_window_server_override(&server);
        gui::InstallContext context{process, objc, cf};
        gui::install_appkit_gui(context);
        gui::install_quartzcore(context);
        gui::install_quartz2d(context);   // the CoreText layer (NSAttributedString, NSParagraphStyle) the text system builds on
        gui::install_support_kit(context); // libobjc gap fillers (associated objects) installed before the QLab groups
        support = std::make_shared<gui::completion_kit::Support>(process, objc, cf);
        // Bindings and the controllers, with the KVC / KVO they build on (the runtime group's, installed before the controls).
        gui::completion_kit::install_key_value_coding(*support);
        gui::completion_kit::install_collections(*support);
        gui::completion_kit::install_key_value_observing(*support);
        gui::completion_kit::install_bindings(*support);
        gui::completion_kit::install_kvc_collections(*support);
        gui::completion_kit::install_group_controls(*support);
        app = id(cls("NSApplication"), "sharedApplication");
        static_cast<void>(id(app, "finishLaunching"));
        static_cast<void>(id(app, "setAppearance:", {id(cls("NSAppearance"), "appearanceNamed:", {str("NSAppearanceNameAqua")})}));
    }
    ~Fixture() { gui::appkit::set_window_server_override(nullptr); }

    Address cls(std::string_view name) {
        const auto value = objc.find_class(name);
        require(value != 0, "missing class " + std::string(name));
        return value;
    }
    CallResult send(Address receiver, std::string_view selector, CallRegs registers = {}) {
        return objc.send(receiver, objc.selector(selector), std::move(registers));
    }
    Address id(Address receiver, std::string_view selector, std::initializer_list<Address> arguments = {}) {
        CallRegs registers;
        std::size_t index = 2;
        for (const auto value : arguments) registers.x[index++] = value;
        return send(receiver, selector, registers).x0;
    }
    bool yes(Address receiver, std::string_view selector, std::initializer_list<Address> arguments = {}) {
        return (id(receiver, selector, arguments) & 0xff) != 0;
    }
    std::int64_t integer(Address receiver, std::string_view selector, std::initializer_list<Address> arguments = {}) {
        return static_cast<std::int64_t>(id(receiver, selector, arguments));
    }
    Address str(std::string_view text) { return cf.string(text); }
    std::string text(Address object) { return object ? cf.utf8(object) : std::string("(nil)"); }
    Address subclass(std::string name, std::string_view super) {
        if (const auto existing = objc.find_class(name)) return existing;
        return objc.register_native_class(std::move(name), cls(super), 8);
    }
    void add(Address target, std::string name, transmute::GuestCallHandler handler, std::string types = "v@:@") {
        static_cast<void>(objc.add_native_method(target, std::move(name), std::move(handler), false, std::move(types)));
    }
    Address next_event() { return id(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", {~0ULL, 0, 0, 1}); }
    void pump() { while (const auto event = next_event()) static_cast<void>(id(app, "sendEvent:", {event})); }
    Address with_rect(Address receiver, std::string_view selector, gui::Rect rect) {
        CallRegs registers;
        gui::appkit::put_rect(registers, 0, rect);
        return send(receiver, selector, registers).x0;
    }
    Address make_window(gui::Rect content) {
        CallRegs init;
        gui::appkit::put_rect(init, 0, content);
        init.x[2] = gui::style::titled | gui::style::closable;
        init.x[3] = 2;
        init.x[4] = 0;
        const auto made = send(id(cls("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:", init).x0;
        static_cast<void>(id(made, "setReleasedWhenClosed:", {0}));
        static_cast<void>(id(made, "setBackgroundColor:", {id(cls("NSColor"), "whiteColor")}));
        return made;
    }
    void show(Address window) {
        static_cast<void>(id(window, "makeKeyAndOrderFront:", {0}));
        static_cast<void>(next_event());
    }
    void click(Address window, gui::Point location, std::int64_t clicks = 1) {
        gui::Event down;
        down.type = gui::event_type::left_mouse_down;
        down.window = id(window, "windowNumber");
        down.location = location;
        down.click_count = clicks;
        down.pressed_buttons = 1;
        server.queue(down);
        auto up = down;
        up.type = gui::event_type::left_mouse_up;
        up.pressed_buttons = 0;
        server.queue(up);
        pump();
    }
    void key(Address window, std::uint16_t code, std::string characters) {
        gui::Event press;
        press.type = gui::event_type::key_down;
        press.window = id(window, "windowNumber");
        press.key_code = code;
        press.characters = characters;
        press.characters_ignoring_modifiers = characters;
        server.queue(press);
        pump();
    }
    std::array<std::uint8_t, 4> pixel(Address window, double x, double y) {
        static_cast<void>(next_event());   // display pending changes
        return server.pixel(id(window, "windowNumber"), x, y);
    }
    // A target object recording its action messages in the journal.
    Address target(std::string name) {
        const auto made_class = subclass("TestG3Target_" + name, "NSObject");
        add(made_class, "acted:", [this, name](CpuState& s, GuestMemory&) { journal.push_back(name + ":" + describe(s.x[2])); });
        add(made_class, "doubleActed:", [name](CpuState&, GuestMemory&) { journal.push_back(name + ":double"); });
        return id(id(made_class, "alloc"), "init");
    }
    std::function<std::string(Address)> describe = [](Address) { return std::string(); };
    // A compiler-emitted (global) block whose invoke runs `handler`.
    Address block(std::string name, transmute::GuestCallHandler handler) {
        const auto invoke = process.install_function(std::move(name), std::move(handler), "alchemy.test");
        const auto value = process.allocate_guest(32), descriptor = process.allocate_guest(16);
        engine.write64(descriptor, 0);
        engine.write64(descriptor + 8, 32);
        engine.write64(value, process.resolve("/usr/lib/libSystem.B.dylib", "__NSConcreteGlobalBlock")->address);
        engine.write32(value + 8, 1U << 28);
        engine.write32(value + 12, 0);
        engine.write64(value + 16, invoke);
        engine.write64(value + 24, descriptor);
        return value;
    }
    Address with_double(Address receiver, std::string_view selector, double value, std::initializer_list<Address> arguments = {}) {
        CallRegs registers;
        registers.set_d(0, value);
        std::size_t index = 2;
        for (const auto argument : arguments) registers.x[index++] = argument;
        return send(receiver, selector, registers).x0;
    }
    Address date(double reference) { return with_double(cls("NSDate"), "dateWithTimeIntervalSinceReferenceDate:", reference); }
    double seconds(Address date_object) { return send(date_object, "timeIntervalSinceReferenceDate").d(0); }
};

// Pixels that are not near white (marks, text, tints) in a window rectangle.
std::size_t marked(Fixture& f, Address window, gui::Rect rect) {
    static_cast<void>(f.next_event());   // display pending changes
    std::size_t count = 0;
    for (double y = rect.origin.y; y < rect.origin.y + rect.size.height; y += 0.5)
        for (double x = rect.origin.x; x < rect.origin.x + rect.size.width; x += 0.5) {
            const auto v = f.server.pixel(f.id(window, "windowNumber"), x, y);
            if (v[0] < 200 || v[1] < 200 || v[2] < 200) ++count;
        }
    return count;
}

bool is_accent(std::array<std::uint8_t, 4> bgra) { return bgra[0] > 180 && bgra[2] < 80; }
bool is_light(std::array<std::uint8_t, 4> bgra) { return bgra[0] > 225 && bgra[1] > 225 && bgra[2] > 225; }
std::string bgra_text(std::array<std::uint8_t, 4> v) {
    return "bgra(" + std::to_string(v[0]) + "," + std::to_string(v[1]) + "," + std::to_string(v[2]) + "," + std::to_string(v[3]) + ")";
}
// Dark (text) pixels in a window rectangle (points, y up).
std::size_t inked(Fixture& f, Address window, gui::Rect rect) {
    static_cast<void>(f.next_event());   // display pending changes
    std::size_t count = 0;
    for (double y = rect.origin.y; y < rect.origin.y + rect.size.height; y += 0.5)
        for (double x = rect.origin.x; x < rect.origin.x + rect.size.width; x += 0.5) {
            const auto v = f.server.pixel(f.id(window, "windowNumber"), x, y);
            if (v[0] < 110 && v[1] < 110 && v[2] < 110) ++count;
        }
    return count;
}

// ---- NSSegmentedControl ----------------------------------------------------------------------
void segmented_controls(Fixture& f) {
    journal.clear();
    f.describe = [&f](Address sender) { return std::to_string(f.integer(sender, "selectedSegment")); };
    const auto target = f.target("segments");
    const auto labels = f.cf.array(std::vector<Address>{f.str("One"), f.str("Two"), f.str("Three")});
    const auto control = f.id(f.cls("NSSegmentedControl"), "segmentedControlWithLabels:trackingMode:target:action:",
                              {labels, 0, target, f.objc.selector("acted:")});
    require(f.integer(control, "segmentCount") == 3 && f.text(f.id(control, "labelForSegment:", {1})) == "Two", "segments from labels");
    require(f.integer(control, "selectedSegment") == -1 && f.id(f.id(control, "cell"), "class") == f.cls("NSSegmentedCell"), "initial state");
    const auto fitting = f.send(control, "frame").d(2);
    require(fitting >= 3 * 20 && fitting < 400, "-sizeToFit width " + std::to_string(fitting));
    // Selection API (select one).
    static_cast<void>(f.id(control, "setSelectedSegment:", {1}));
    require(f.yes(control, "isSelectedForSegment:", {1}) && !f.yes(control, "isSelectedForSegment:", {0}), "-setSelectedSegment:");
    for (Address i = 0; i < 3; ++i) static_cast<void>(f.id(control, "setTag:forSegment:", {10 + i, i}));
    require(f.yes(control, "selectSegmentWithTag:", {12}) && f.integer(control, "selectedSegment") == 2 && !f.yes(control, "isSelectedForSegment:", {1}),
            "-selectSegmentWithTag:");
    require(!f.yes(control, "selectSegmentWithTag:", {99}) && f.integer(control, "selectedSegment") == 2, "an unknown tag selects nothing");
    static_cast<void>(f.id(control, "setSelectedSegment:", {static_cast<Address>(-1)}));
    require(f.integer(control, "selectedSegment") == -1 && !f.yes(control, "isSelectedForSegment:", {2}), "deselection");

    // In a window: equal 80-point segments at x 20..260.
    const auto window = f.make_window({{0, 0}, {300, 100}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {control}));
    CallRegs frame;
    gui::appkit::put_rect(frame, 0, {{20, 20}, {240, 24}});
    static_cast<void>(f.send(control, "setFrame:", frame));
    static_cast<void>(f.id(control, "setSegmentDistribution:", {2}));
    f.show(window);
    f.click(window, {230, 32});
    require(log_has("segments:2") && f.integer(control, "selectedSegment") == 2, "a click selects the third segment: " + joined());
    const auto lit = f.pixel(window, 185, 25), plain = f.pixel(window, 25, 25);
    require(is_accent(lit), "the selected segment is drawn in the accent color: " + bgra_text(lit));
    require(is_light(plain), "an unselected segment is drawn as the control face: " + bgra_text(plain));
    require(inked(f, window, {{20, 20}, {80, 24}}) > 10, "the first segment's label was drawn");
    // A release on another segment does not click.
    journal.clear();
    gui::Event down;
    down.type = gui::event_type::left_mouse_down;
    down.window = f.id(window, "windowNumber");
    down.location = {30, 32};
    down.click_count = 1;
    down.pressed_buttons = 1;
    f.server.queue(down);
    auto away = down;
    away.type = gui::event_type::left_mouse_up;
    away.location = {150, 32};
    away.pressed_buttons = 0;
    f.server.queue(away);
    f.pump();
    require(journal.empty() && f.integer(control, "selectedSegment") == 2, "a release on another segment clicked: " + joined());
    // Disabled segments ignore clicks.
    static_cast<void>(f.id(control, "setEnabled:forSegment:", {0, 0}));
    f.click(window, {30, 32});
    require(journal.empty() && !f.yes(control, "isEnabledForSegment:", {0}), "a disabled segment clicked");
    static_cast<void>(f.id(control, "setEnabled:forSegment:", {1, 0}));
    // Select any: clicks toggle segments.
    static_cast<void>(f.id(control, "setTrackingMode:", {1}));
    f.click(window, {30, 32});
    f.click(window, {110, 32});
    require(f.yes(control, "isSelectedForSegment:", {0}) && f.yes(control, "isSelectedForSegment:", {1}) &&
                f.yes(control, "isSelectedForSegment:", {2}), "select any keeps several selected");
    f.click(window, {110, 32});
    require(!f.yes(control, "isSelectedForSegment:", {1}) && log_has("segments:1"), "select any toggles");
    // Momentary: selected only while the action runs.
    journal.clear();
    static_cast<void>(f.id(control, "setTrackingMode:", {2}));
    f.click(window, {110, 32});
    require(log_has("segments:1") && f.integer(control, "selectedSegment") == -1, "momentary tracking: " + joined());
    // Fixed widths and the cell's segment hit testing.
    static_cast<void>(f.id(control, "setSegmentDistribution:", {0}));
    CallRegs width;
    width.set_d(0, 100);
    width.x[2] = 0;
    static_cast<void>(f.send(control, "setWidth:forSegment:", width));
    require(f.send(control, "widthForSegment:", [] { CallRegs r; r.x[2] = 0; return r; }()).d(0) == 100, "-widthForSegment:");
    CallRegs probe;
    gui::appkit::put_point(probe, 0, {105, 10});
    gui::appkit::put_rect(probe, 2, {{0, 0}, {240, 24}});
    require(f.send(f.id(control, "cell"), "_alchemySegmentAtPoint:inFrame:", probe).x0 == 1, "the second segment starts after the fixed 100");
    // Out-of-range segment indexes fail explicitly.
    bool threw = false;
    try { static_cast<void>(f.id(control, "labelForSegment:", {7})); } catch (const std::exception&) { threw = true; }
    require(threw, "an out-of-range segment did not fail");
    static_cast<void>(f.id(window, "close"));
}

// ---- NSPathControl ---------------------------------------------------------------------------
void path_controls(Fixture& f) {
    journal.clear();
    f.describe = [&f](Address sender) {
        const auto clicked = f.id(sender, "clickedPathComponentCell");
        return clicked ? f.text(f.id(clicked, "stringValue")) : std::string("none");
    };
    const auto target = f.target("path");
    const auto control = f.with_rect(f.id(f.cls("NSPathControl"), "alloc"), "initWithFrame:", {{10, 30}, {380, 22}});
    require(f.id(f.id(control, "cell"), "class") == f.cls("NSPathCell"), "path cell class");
    const auto url = f.id(f.cls("NSURL"), "URLWithString:", {f.str("file:///Users/bob/Music/song.wav")});
    static_cast<void>(f.id(control, "setURL:", {url}));
    const auto components = f.id(control, "pathComponentCells");
    // The URL's path as Foundation reports it here (a host test maps guest
    // paths onto a volume): the components are its split (layout.cpp).
    const auto path = f.text(f.id(url, "path"));
    const auto parts = alchemy::gui::completion_kit::controls::layout::split_path(path, "Macintosh HD");
    require(f.integer(components, "count") == static_cast<std::int64_t>(parts.size()) && parts.size() >= 5,
            "component cells: " + std::to_string(f.integer(components, "count")) + " for " + path);
    const auto title = [&](Address i) { return f.text(f.id(f.id(components, "objectAtIndex:", {i}), "stringValue")); };
    for (std::size_t i = 0; i < parts.size(); ++i) {
        require(title(i) == parts[i].title, "component title " + std::to_string(i) + ": " + title(i));
        require(f.text(f.id(f.id(f.id(components, "objectAtIndex:", {i}), "URL"), "path")) == parts[i].path, "component URL " + std::to_string(i));
    }
    require(parts.back().title == "song.wav" && parts[parts.size() - 2].title == "Music", "the deepest components");
    require(f.text(f.id(f.id(control, "URL"), "path")) == path, "-URL");
    static_cast<void>(f.id(control, "setTarget:", {target}));
    static_cast<void>(f.id(control, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(control, "setDoubleAction:", {f.objc.selector("doubleActed:")}));
    const auto window = f.make_window({{0, 0}, {400, 80}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {control}));
    f.show(window);
    // The third component's rectangle, then a click in it (view coordinates are flipped).
    CallRegs rect;
    rect.x[2] = f.id(components, "objectAtIndex:", {2});
    gui::appkit::put_rect(rect, 0, {{0, 0}, {380, 22}});
    rect.x[3] = control;
    const auto area = gui::appkit::result_rect(f.send(f.id(control, "cell"), "rectOfPathComponentCell:withFrame:inView:", rect));
    require(area.size.width > 10 && area.origin.x > 40, "component rectangle");
    f.click(window, {10 + area.origin.x + area.size.width / 2, 41});
    require(log_has("path:bob"), "a click on a component: " + joined());
    require(inked(f, window, {{10, 30}, {380, 22}}) > 30, "the path components were drawn");
    journal.clear();
    f.click(window, {10 + area.origin.x + area.size.width / 2, 41}, 2);
    require(log_has("path:double"), "a double click sends the double action: " + joined());
    // A short control keeps the last component readable.
    CallRegs narrow;
    gui::appkit::put_rect(narrow, 0, {{10, 30}, {120, 22}});
    static_cast<void>(f.send(control, "setFrame:", narrow));
    rect.x[2] = f.id(components, "objectAtIndex:", {4});
    gui::appkit::put_rect(rect, 0, {{0, 0}, {120, 22}});
    const auto last = gui::appkit::result_rect(f.send(f.id(control, "cell"), "rectOfPathComponentCell:withFrame:inView:", rect));
    require(last.origin.x + last.size.width <= 116 && last.size.width > 20, "the last component fits the short control");
    // Pop-up style: the last component fills the control.
    static_cast<void>(f.id(control, "setPathStyle:", {2}));
    rect.x[2] = f.id(components, "objectAtIndex:", {static_cast<Address>(parts.size() - 1)});
    gui::appkit::put_rect(rect, 0, {{0, 0}, {120, 22}});
    const auto whole = gui::appkit::result_rect(f.send(f.id(control, "cell"), "rectOfPathComponentCell:withFrame:inView:", rect));
    require(f.integer(control, "pathStyle") == 2 && whole.size.width == 120, "pop-up style");
    static_cast<void>(f.id(window, "close"));
}

// ---- nib decoding --------------------------------------------------------------------------------
struct NibBuilder {
    nib::Archive archive;
    std::vector<std::vector<nib::Value>> pending;
    std::uint32_t class_index(const std::string& name) {
        const auto found = std::find(archive.class_names.begin(), archive.class_names.end(), name);
        if (found != archive.class_names.end()) return static_cast<std::uint32_t>(found - archive.class_names.begin());
        archive.class_names.push_back(name);
        return static_cast<std::uint32_t>(archive.class_names.size() - 1);
    }
    std::uint32_t key(const std::string& name) {
        const auto found = std::find(archive.keys.begin(), archive.keys.end(), name);
        if (found != archive.keys.end()) return static_cast<std::uint32_t>(found - archive.keys.begin());
        archive.keys.push_back(name);
        return static_cast<std::uint32_t>(archive.keys.size() - 1);
    }
    std::uint32_t declare(const std::string& cls) {
        archive.objects.push_back({class_index(cls), 0, 0});
        pending.emplace_back();
        return static_cast<std::uint32_t>(archive.objects.size() - 1);
    }
    void put(std::uint32_t object, const std::string& name, nib::Value value) {
        value.key = key(name);
        pending.at(object).push_back(std::move(value));
    }
    void ref(std::uint32_t object, const std::string& name, std::uint32_t target) {
        nib::Value v; v.type = nib::ValueType::object; v.integer = target; put(object, name, v);
    }
    void integer(std::uint32_t object, const std::string& name, std::int64_t value) {
        nib::Value v; v.type = nib::ValueType::int32; v.integer = value; put(object, name, v);
    }
    void real(std::uint32_t object, const std::string& name, double value) {
        nib::Value v; v.type = nib::ValueType::float64; v.real = value; put(object, name, v);
    }
    void boolean(std::uint32_t object, const std::string& name, bool value) {
        nib::Value v; v.type = value ? nib::ValueType::true_ : nib::ValueType::false_; v.integer = value; put(object, name, v);
    }
    std::uint32_t string(const std::string& text) {
        const auto object = declare("NSString");
        nib::Value v; v.type = nib::ValueType::data; v.data.assign(text.begin(), text.end()); put(object, "NS.bytes", v);
        return object;
    }
    std::uint32_t array(const std::string& cls, const std::vector<std::uint32_t>& elements) {
        const auto object = declare(cls);
        boolean(object, "NSInlinedValue", false);
        for (const auto element : elements) ref(object, "UINibEncoderEmptyKey", element);
        return object;
    }
    std::uint32_t view(const std::string& cls, std::uint32_t superview, const std::string& frame) {
        const auto object = declare(cls);
        integer(object, "NSvFlags", 268);
        ref(object, "NSFrame", string(frame));
        ref(object, "NSSuperview", superview);
        return object;
    }
    nib::Archive finish() {
        archive.values.clear();
        for (std::size_t i = 0; i < archive.objects.size(); ++i) {
            archive.objects[i].first_value = static_cast<std::uint32_t>(archive.values.size());
            archive.objects[i].value_count = static_cast<std::uint32_t>(pending[i].size());
            archive.values.insert(archive.values.end(), pending[i].begin(), pending[i].end());
        }
        archive.coder_version = 10;
        return archive;
    }
};

// A window holding every G3 control, its outlets connected to the owner.
struct ControlsNib {
    NibBuilder b;
    std::uint32_t root{}, data{}, owner{}, window_template{}, content{};
    std::vector<std::uint32_t> subviews, connections, objects;
    ControlsNib() {
        root = b.declare("NSObject");
        data = b.declare("NSIBObjectData");
        owner = b.declare("NSCustomObject");
        window_template = b.declare("NSWindowTemplate");
        content = b.declare("NSView");
        b.ref(root, "IB.objectdata", data);
        b.ref(owner, "NSClassName", b.string("TestG3NibOwner"));
        b.integer(window_template, "NSWindowStyleMask", 7);
        b.ref(window_template, "NSWindowRect", b.string("{{100, 100}, {500, 300}}"));
        b.ref(window_template, "NSWindowTitle", b.string("Controls"));
        b.ref(window_template, "NSWindowClass", b.string("NSWindow"));
        b.ref(window_template, "NSWindowView", content);
        b.integer(content, "NSvFlags", 256);
        b.ref(content, "NSFrameSize", b.string("{500, 300}"));
    }
    void outlet(std::uint32_t destination, const std::string& label) {
        const auto connector = b.declare("NSNibOutletConnector");
        b.ref(connector, "NSSource", owner);
        b.ref(connector, "NSDestination", destination);
        b.ref(connector, "NSLabel", b.string(label));
        connections.push_back(connector);
    }
    std::vector<std::uint8_t> encode() {
        b.ref(content, "NSSubviews", b.array("NSMutableArray", subviews));
        b.ref(data, "NSRoot", owner);
        b.ref(data, "NSVisibleWindows", b.array("NSMutableSet", {window_template}));
        b.ref(data, "NSConnections", b.array("NSMutableArray", connections));
        std::vector<std::uint32_t> keys{window_template, content}, values{owner, window_template};
        for (const auto view : subviews) { keys.push_back(view); values.push_back(content); }
        for (const auto object : objects) { keys.push_back(object); values.push_back(owner); }
        b.ref(data, "NSObjectsKeys", b.array("NSArray", keys));
        b.ref(data, "NSObjectsValues", b.array("NSArray", values));
        return b.finish().encode();
    }
};

std::map<std::string, Address> load_controls_nib(Fixture& f, std::vector<std::uint8_t> bytes, const std::vector<std::string>& outlets) {
    static std::map<std::string, Address> found;
    found.clear();
    const auto owner_class = f.subclass("TestG3NibOwner", "NSObject");
    for (const auto& name : outlets) {
        std::string setter = "set" + name + ":";
        setter[3] = static_cast<char>(std::toupper(static_cast<unsigned char>(setter[3])));
        f.add(owner_class, setter, [name](CpuState& s, GuestMemory&) { found[name] = s.x[2]; });
    }
    const auto owner = f.id(f.id(owner_class, "alloc"), "init");
    const auto block = f.process.allocate_guest(bytes.size());
    f.engine.write_bytes(block, bytes);
    const auto data = f.id(f.cls("NSData"), "dataWithBytes:length:", {block, bytes.size()});
    const auto loaded = f.id(f.id(f.cls("NSNib"), "alloc"), "initWithNibData:bundle:", {data, 0});
    const auto slot = f.process.allocate_guest(8);
    require((f.id(loaded, "instantiateWithOwner:topLevelObjects:", {owner, slot}) & 0xff) == 1, "-instantiateWithOwner:topLevelObjects:");
    for (const auto& name : outlets) require(found.contains(name) && found[name], "nib outlet " + name + " was not connected");
    return found;
}

void nib_decoding(Fixture& f) {
    ControlsNib n;
    auto& b = n.b;
    // NSSegmentedControl (as Workspace.nib archives it).
    const auto segmented = b.view("NSSegmentedControl", n.content, "{{8, 7}, {82, 21}}");
    const auto segmented_cell = b.declare("NSSegmentedCell");
    const auto item_a = b.declare("NSSegmentItem"), item_b = b.declare("NSSegmentItem");
    b.ref(segmented, "NSCell", segmented_cell);
    b.boolean(segmented, "NSEnabled", true);
    b.integer(segmented_cell, "NSCellFlags", 75497472);
    b.integer(segmented_cell, "NSCellFlags2", 131072);
    b.integer(segmented_cell, "NSControlSize2", 1);
    b.ref(segmented_cell, "NSControlView", segmented);
    b.ref(segmented_cell, "NSSegmentImages", b.array("NSMutableArray", {item_a, item_b}));
    b.integer(segmented_cell, "NSSegmentStyle", 1);
    b.integer(segmented_cell, "NSSegmentDistribution", 2);
    b.ref(item_a, "NSSegmentItemLabel", b.string("Cues"));
    b.boolean(item_a, "NSSegmentItemSelected", true);
    b.integer(item_a, "NSSegmentItemImageScaling", 0);
    b.ref(item_b, "NSSegmentItemLabel", b.string("Carts"));
    b.integer(item_b, "NSSegmentItemTag", 1);
    b.real(item_b, "NSSegmentItemWidth", 0);
    n.subviews.push_back(segmented);
    n.outlet(segmented, "segments");
    // NSPathControl (as Inspector.nib archives it, without the NSURL).
    const auto path = b.view("NSPathControl", n.content, "{{0, 200}, {446, 20}}");
    const auto path_cell = b.declare("NSPathCell");
    b.ref(path, "NSCell", path_cell);
    b.boolean(path, "NSEnabled", true);
    b.integer(path_cell, "NSCellFlags", 337641473);
    b.integer(path_cell, "NSCellFlags2", 131072);
    b.ref(path_cell, "NSControlView", path);
    b.ref(path_cell, "NSDelegate", path);
    std::vector<std::uint32_t> component_cells;
    for (const auto* title : {"Macintosh HD", "Applications"}) {
        const auto component = b.declare("NSPathComponentCell");
        b.integer(component, "NSCellFlags", 67108928);
        b.integer(component, "NSCellFlags2", 268567552);
        b.ref(component, "NSContents", b.string(title));
        component_cells.push_back(component);
    }
    b.ref(path_cell, "NSPathComponentCells", b.array("NSMutableArray", component_cells));
    n.subviews.push_back(path);
    n.outlet(path, "path");
    // NSSearchField (as StatusWindow.nib archives it).
    const auto search = b.view("NSSearchField", n.content, "{{0, 230}, {200, 22}}");
    const auto search_cell = b.declare("NSSearchFieldCell");
    b.ref(search, "NSCell", search_cell);
    b.boolean(search, "NSEnabled", true);
    b.integer(search_cell, "NSCellFlags", 347078721);
    b.integer(search_cell, "NSCellFlags2", 268436544);
    b.ref(search_cell, "NSContents", b.string(""));
    b.ref(search_cell, "NSPlaceholderString", b.string("Search"));
    b.ref(search_cell, "NSControlView", search);
    b.boolean(search_cell, "NSDrawsBackground", true);
    for (const auto* key : {"NSSearchButtonCell", "NSCancelButtonCell"}) {
        const auto button_cell = b.declare("NSButtonCell");
        b.integer(button_cell, "NSCellFlags", 0);
        b.integer(button_cell, "NSButtonFlags", 138428416);
        b.ref(button_cell, "NSControlView", search);
        b.ref(search_cell, key, button_cell);
    }
    b.integer(search_cell, "NSMaximumRecents", 255);
    n.subviews.push_back(search);
    n.outlet(search, "search");
    // NSDatePicker (as F53LicenseController.nib archives it; the current date).
    const auto picker = b.view("NSDatePicker", n.content, "{{220, 230}, {106, 27}}");
    const auto picker_cell = b.declare("NSDatePickerCell");
    b.ref(picker, "NSCell", picker_cell);
    b.boolean(picker, "NSEnabled", true);
    b.integer(picker_cell, "NSCellFlags", 71303168);
    b.integer(picker_cell, "NSCellFlags2", 0);
    b.ref(picker_cell, "NSControlView", picker);
    b.real(picker_cell, "NSTimeInterval", 0);
    b.integer(picker_cell, "NSDatePickerElements", 224);
    b.boolean(picker_cell, "NSDatePickerUseCurrentDateDuringDecoding", true);
    n.subviews.push_back(picker);
    n.outlet(picker, "picker");
    // An NSTextView network (as Inspector.nib archives the notes view).
    const auto text = b.view("NSTextView", n.content, "{{0, 100}, {300, 60}}");
    const auto container = b.declare("NSTextContainer");
    const auto manager = b.declare("NSLayoutManager");
    const auto storage = b.declare("NSTextStorage");
    const auto shared = b.declare("NSTextViewSharedData");
    const auto font = b.declare("NSFont");
    b.ref(font, "NSName", b.string("Helvetica"));
    b.real(font, "NSSize", 15);
    const auto attributes = b.declare("NSDictionary");
    b.boolean(attributes, "NSInlinedValue", true);
    b.ref(attributes, "UINibEncoderEmptyKey", b.string("NSFont"));
    b.ref(attributes, "UINibEncoderEmptyKey", font);
    b.ref(text, "NSTextContainer", container);
    b.ref(text, "NSSharedData", shared);
    b.integer(text, "NSTVFlags", 134);
    b.ref(text, "NSMaxSize", b.string("{909, 10000000}"));
    b.ref(container, "NSLayoutManager", manager);
    b.ref(container, "NSTextView", text);
    b.integer(container, "NSTCFlags", 1);
    b.ref(manager, "NSTextStorage", storage);
    b.ref(manager, "NSTextContainers", b.array("NSMutableArray", {container}));
    b.integer(manager, "NSLMFlags", 102);
    b.ref(storage, "NSString", b.string("Notes go here"));
    b.ref(storage, "NSAttributes", attributes);
    b.integer(shared, "NSFlags", 0x4044F2F);   // selectable, editable, rich text, draws background ...
    b.integer(shared, "NSTextCheckingTypes", 0);
    n.subviews.push_back(text);
    n.outlet(text, "text");
    // NSCollectionView with its _NSCollectionViewCore and flow layout (as QLabTemplateChooser.nib).
    const auto collection = b.view("NSCollectionView", n.content, "{{320, 0}, {180, 90}}");
    const auto core = b.declare("_NSCollectionViewCore");
    const auto flow = b.declare("NSCollectionViewFlowLayout");
    b.ref(collection, "NSCollectionViewCore", core);
    b.boolean(collection, "NSSelectable", true);
    b.ref(core, "UICollectionLayout", flow);
    n.subviews.push_back(collection);
    n.outlet(collection, "collection");
    // NSComboTableView (an NSTableView in the archive).
    const auto combo_table = b.view("NSComboTableView", n.content, "{{360, 100}, {100, 60}}");
    b.ref(combo_table, "NSTableColumns", b.array("NSMutableArray", {}));
    n.subviews.push_back(combo_table);
    n.outlet(combo_table, "combo");
    // A pan gesture recognizer and a text tab as top-level objects.
    const auto pan = b.declare("NSPanGestureRecognizer");
    b.integer(pan, "NSGestureRecognizer.allowedTouchTypes", 1);
    b.ref(pan, "NSGestureRecognizer.action", b.string("panned:"));
    b.ref(pan, "NSGestureRecognizer.target", n.owner);
    b.integer(pan, "NSPanGestureRecognizer.buttonMask", 2);
    b.integer(pan, "NSPanGestureRecognizer.numberOfTouchesRequired", 1);
    n.objects.push_back(pan);
    n.outlet(pan, "pan");
    const auto tab = b.declare("NSTextTab");
    b.real(tab, "NSLocation", 56);
    n.objects.push_back(tab);
    n.outlet(tab, "tab");
    // Keys real applications archive (the frameworks wave, U4).
    // A push-on-push-off button: NSAuxButtonType, periodic delay and interval
    // (milliseconds), and the control's copies of the cell settings.
    const auto toggle = b.view("NSButton", n.content, "{{300, 10}, {80, 24}}");
    const auto toggle_cell = b.declare("NSButtonCell");
    b.ref(toggle, "NSCell", toggle_cell);
    b.boolean(toggle, "NSEnabled", true);
    b.integer(toggle, "NSControlSendActionMask", 2);
    b.integer(toggle, "NSControlLineBreakMode", 4);
    b.boolean(toggle, "NSControlRefusesFirstResponder", true);
    b.boolean(toggle, "NSControlContinuous", true);   // the complement of the cell's flag
    b.integer(toggle_cell, "NSCellFlags", 0x04000000);
    b.ref(toggle_cell, "NSContents", b.string("Toggle"));
    b.integer(toggle_cell, "NSAuxButtonType", 1);
    b.integer(toggle_cell, "NSPeriodicDelay", 300);
    b.integer(toggle_cell, "NSPeriodicInterval", 50);
    b.ref(toggle_cell, "NSControlView", toggle);
    n.subviews.push_back(toggle);
    n.outlet(toggle, "toggle");
    // A continuous stepper (NSCellFlags 0x40000); the control's range keys are zeros.
    const auto stepper = b.view("NSStepper", n.content, "{{390, 10}, {19, 28}}");
    const auto stepper_cell = b.declare("NSStepperCell");
    b.ref(stepper, "NSCell", stepper_cell);
    b.boolean(stepper, "NSControlContinuous", false);
    b.real(stepper, "NSStepperMaxValue", 0);
    b.integer(stepper_cell, "NSCellFlags", 0x04040000);
    b.real(stepper_cell, "NSMaxValue", 10);
    b.ref(stepper_cell, "NSControlView", stepper);
    n.subviews.push_back(stepper);
    n.outlet(stepper, "stepper");
    // A pop-up button that leaves item states alone.
    const auto popup = b.view("NSPopUpButton", n.content, "{{300, 40}, {120, 26}}");
    const auto popup_cell = b.declare("NSPopUpButtonCell");
    b.ref(popup, "NSCell", popup_cell);
    b.integer(popup_cell, "NSCellFlags", 0x04000000);
    b.boolean(popup_cell, "NSAltersState", false);
    b.boolean(popup_cell, "NSUsesItemFromMenu", false);
    b.integer(popup_cell, "NSArrowPosition", 1);
    b.integer(popup_cell, "NSPreferredEdge", 3);
    b.ref(popup_cell, "NSControlView", popup);
    n.subviews.push_back(popup);
    n.outlet(popup, "popup");
    // An image view aligned right, scaled to fill.
    const auto image_view = b.view("NSImageView", n.content, "{{300, 70}, {48, 48}}");
    const auto image_cell = b.declare("NSImageCell");
    b.ref(image_view, "NSCell", image_cell);
    b.integer(image_cell, "NSCellFlags", 0x08000000);
    b.integer(image_cell, "NSAlign", 8);
    b.integer(image_cell, "NSScale", 1);
    b.integer(image_cell, "NSStyle", 0);
    b.ref(image_cell, "NSControlView", image_view);
    n.subviews.push_back(image_view);
    n.outlet(image_view, "imageView");
    // A transparent box with its content margins.
    const auto box = b.view("NSBox", n.content, "{{360, 70}, {100, 60}}");
    b.boolean(box, "NSTransparent", true);
    b.ref(box, "NSOffsets", b.string("{3, 4}"));
    n.subviews.push_back(box);
    n.outlet(box, "box");
    // A text field's preferred layout width.
    const auto field = b.view("NSTextField", n.content, "{{300, 130}, {120, 22}}");
    const auto field_cell = b.declare("NSTextFieldCell");
    b.ref(field, "NSCell", field_cell);
    b.real(field, "NSPreferredMaxLayoutWidth", 250);
    b.integer(field_cell, "NSCellFlags", 0x04000000);
    b.ref(field_cell, "NSContents", b.string("Label"));
    b.ref(field_cell, "NSControlView", field);
    n.subviews.push_back(field);
    n.outlet(field, "field");
    // A table: grid, style, row heights, type-select, highlight style, the
    // control's action, and a column with a header tool tip from before NSResizingMask.
    const auto table = b.view("NSTableView", n.content, "{{300, 160}, {150, 80}}");
    const auto column = b.declare("NSTableColumn");
    b.ref(column, "NSIdentifier", b.string("name"));
    b.ref(column, "NSHeaderToolTip", b.string("The cue name"));
    b.boolean(column, "NSIsResizeable", false);
    b.ref(table, "NSTableColumns", b.array("NSMutableArray", {column}));
    const auto grid = b.declare("NSColor");
    b.integer(grid, "NSColorSpace", 1);
    {
        nib::Value rgb;
        rgb.type = nib::ValueType::data;
        const std::string components = "1 0 0";
        rgb.data.assign(components.begin(), components.end());
        rgb.data.push_back(0);
        b.put(grid, "NSRGB", rgb);
    }
    b.ref(table, "NSGridColor", grid);
    b.integer(table, "NSGridStyleMask", 2);
    b.integer(table, "NSTableViewStyle", 4);
    b.boolean(table, "NSTableViewUseARH", true);
    b.boolean(table, "NSAllowsTypeSelect", false);
    b.integer(table, "NSTableViewSelectionHighlightStyle", -1);
    b.ref(table, "NSControlAction", b.string("tableClicked:"));
    n.subviews.push_back(table);
    n.outlet(table, "table");
    n.objects.push_back(column);
    n.outlet(column, "column");
    // A scroll view's content insets and magnification bounds, a scroller's value.
    const auto scroll = b.view("NSScrollView", n.content, "{{10, 200}, {120, 80}}");
    b.ref(scroll, "NSContentInsets", b.string("{1, 2, 3, 4}"));
    b.real(scroll, "NSMaxMagnification", 8);
    b.real(scroll, "NSMagnification", 1);
    n.subviews.push_back(scroll);
    n.outlet(scroll, "scroll");
    const auto bar = b.view("NSScroller", n.content, "{{140, 200}, {15, 80}}");
    b.real(bar, "NSCurValue", 0.5);
    b.real(bar, "NSPercent", 0.25);
    n.subviews.push_back(bar);
    n.outlet(bar, "scroller");
    // A menu without a state column, an item with an identifier.
    const auto menu = b.declare("NSMenu");
    const auto item = b.declare("NSMenuItem");
    b.ref(menu, "NSTitle", b.string("Actions"));
    b.boolean(menu, "NSMenuExcludeMarkColumn", true);
    b.ref(item, "NSTitle", b.string("Start"));
    b.ref(item, "NSMenuItemIdentifier", b.string("Start"));
    b.ref(menu, "NSMenuItems", b.array("NSMutableArray", {item}));
    n.objects.push_back(menu);
    n.outlet(menu, "menu");
    const auto bytes = n.encode();
    auto outlets = std::vector<std::string>{"segments", "path", "search", "picker", "text", "collection", "combo", "pan", "tab", "toggle", "stepper", "popup", "imageView",
                                             "box", "field", "table", "column", "scroll", "scroller", "menu"};
    const auto made = load_controls_nib(f, bytes, outlets);
    // Keys real applications archive (U4).
    const auto toggle_control = made.at("toggle");
    const auto toggle_button_cell = f.id(toggle_control, "cell");
    require(f.id(toggle_button_cell, "_buttonType") == 1 && f.id(toggle_button_cell, "showsStateBy") == 12 &&
                f.integer(toggle_button_cell, "lineBreakMode") == 4 && !f.yes(toggle_button_cell, "isContinuous") &&
                !f.yes(toggle_control, "acceptsFirstResponder"),
            "decoded button type and control settings");
    {
        const auto delay = f.process.allocate_guest(8);
        static_cast<void>(f.id(toggle_button_cell, "getPeriodicDelay:interval:", {delay, delay + 4}));
        const auto as_float = [&](Address at) { return std::bit_cast<float>(static_cast<std::uint32_t>(f.engine.read64(at) & 0xffffffff)); };
        require(std::abs(as_float(delay) - 0.3f) < 1e-6 && std::abs(as_float(delay + 4) - 0.05f) < 1e-6, "decoded periodic delay and interval");
    }
    require(f.yes(f.id(made.at("stepper"), "cell"), "isContinuous") && f.send(made.at("stepper"), "maxValue").d(0) == 10,
            "decoded continuous stepper (the cell's range)");
    const auto popup_control = f.id(made.at("popup"), "cell");
    require(!f.yes(popup_control, "altersStateOfSelectedItem") && !f.yes(popup_control, "usesItemFromMenu") &&
                f.integer(popup_control, "arrowPosition") == 1 && f.integer(popup_control, "preferredEdge") == 3,
            "decoded pop-up settings");
    require(f.integer(made.at("imageView"), "imageAlignment") == 8 && f.integer(made.at("imageView"), "imageScaling") == 1, "decoded image cell");
    {
        const auto margins = f.send(made.at("box"), "contentViewMargins");
        require(f.yes(made.at("box"), "isTransparent") && margins.d(0) == 3 && margins.d(1) == 4, "decoded transparent box and margins");
    }
    require(f.send(made.at("field"), "preferredMaxLayoutWidth").d(0) == 250, "decoded preferred layout width");
    const auto table_view = made.at("table");
    require(f.integer(table_view, "gridStyleMask") == 2 && f.integer(table_view, "style") == 4 && f.yes(table_view, "usesAutomaticRowHeights") &&
                !f.yes(table_view, "allowsTypeSelect") && f.integer(table_view, "selectionHighlightStyle") == -1 &&
                f.id(table_view, "action") == f.objc.selector("tableClicked:"),
            "decoded table settings");
    {
        const auto rgba = f.process.allocate_guest(32);
        static_cast<void>(f.id(f.id(table_view, "gridColor"), "getRed:green:blue:alpha:", {rgba, rgba + 8, rgba + 16, rgba + 24}));
        require(std::bit_cast<double>(f.engine.read64(rgba)) > 0.99 && std::bit_cast<double>(f.engine.read64(rgba + 8)) < 0.01, "decoded grid color");
    }
    require(f.text(f.id(made.at("column"), "headerToolTip")) == "The cue name" && f.integer(made.at("column"), "resizingMask") == 0,
            "decoded column tool tip and NSIsResizeable");
    {
        const auto insets = f.send(made.at("scroll"), "contentInsets");
        require(insets.d(0) == 1 && insets.d(1) == 2 && insets.d(2) == 3 && insets.d(3) == 4 && f.send(made.at("scroll"), "maxMagnification").d(0) == 8,
                "decoded content insets and magnification bounds");
    }
    require(f.send(made.at("scroller"), "doubleValue").d(0) == 0.5 && f.send(made.at("scroller"), "knobProportion").d(0) == 0.25, "decoded scroller");
    require(!f.yes(made.at("menu"), "showsStateColumn"), "decoded menu without a state column");
    // A pop-up that alters item states marks the selected item on and the previous one off.
    {
        const auto chooser = f.with_rect(f.id(f.cls("NSPopUpButton"), "alloc"), "initWithFrame:", {{0, 0}, {120, 26}});
        for (const auto* title : {"One", "Two", "Three"}) static_cast<void>(f.id(chooser, "addItemWithTitle:", {f.str(title)}));
        static_cast<void>(f.id(chooser, "selectItemAtIndex:", {1}));
        static_cast<void>(f.id(chooser, "selectItemAtIndex:", {2}));
        const auto state_of = [&](Address index) { return f.integer(f.id(chooser, "itemAtIndex:", {index}), "state"); };
        require(state_of(1) == 0 && state_of(2) == 1, "a pop-up alters the selected item's state");
        static_cast<void>(f.id(f.id(chooser, "cell"), "setAltersStateOfSelectedItem:", {0}));
        static_cast<void>(f.id(chooser, "selectItemAtIndex:", {0}));
        require(state_of(0) == 0 && state_of(2) == 1, "without -altersStateOfSelectedItem item states stay");
    }
    // Search field.
    const auto search_field = made.at("search");
    require(f.id(f.id(search_field, "cell"), "class") == f.cls("NSSearchFieldCell") && f.integer(search_field, "maximumRecents") == 255 &&
                f.text(f.id(search_field, "placeholderString")) == "Search" && f.id(f.id(search_field, "cell"), "cancelButtonCell") != 0,
            "decoded search field");
    // Date picker: the current date, year-month-day elements.
    const auto date_picker = made.at("picker");
    const auto now = alchemy::CoreFoundation::absolute_time_now();
    const auto shown = f.send(f.id(date_picker, "dateValue"), "timeIntervalSinceReferenceDate").d(0);
    require(std::abs(shown - now) < 60 && f.id(date_picker, "datePickerElements") == 224, "decoded date picker");
    // Text view: the storage's text and font, the shared data's flags, the network.
    const auto text_view = made.at("text");
    const auto text_storage = f.id(text_view, "textStorage");
    require(f.text(f.id(text_view, "string")) == "Notes go here" && text_storage && f.text(f.id(text_storage, "string")) == "Notes go here",
            "decoded text view text");
    require(f.id(text_storage, "class") == f.cls("NSTextStorage") && f.id(f.id(text_view, "layoutManager"), "textStorage") == text_storage &&
                f.id(f.id(text_view, "textContainer"), "textView") == text_view, "decoded text network");
    require(f.yes(text_view, "isEditable") && f.yes(text_view, "isRichText") && f.send(f.id(text_view, "font"), "pointSize").d(0) == 15,
            "decoded text view settings");
    // Collection view: the archived layout.
    const auto collection_view = made.at("collection");
    require(f.id(f.id(collection_view, "collectionViewLayout"), "class") == f.cls("NSCollectionViewFlowLayout") && f.yes(collection_view, "isSelectable"),
            "decoded collection view");
    require(f.id(made.at("combo"), "class") == f.cls("NSComboTableView"), "decoded combo table view");
    // Gesture recognizer and text tab.
    const auto recognizer = made.at("pan");
    require(f.id(recognizer, "action") == f.objc.selector("panned:") && f.id(recognizer, "buttonMask") == 2 && f.id(recognizer, "target") != 0,
            "decoded pan gesture recognizer");
    require(f.send(made.at("tab"), "location").d(0) == 56 && f.integer(made.at("tab"), "alignment") == 0, "decoded text tab");
    const auto control = made.at("segments");
    require(f.integer(control, "segmentCount") == 2 && f.text(f.id(control, "labelForSegment:", {1})) == "Carts", "decoded segments");
    require(f.integer(control, "selectedSegment") == 0 && f.integer(control, "tagForSegment:", {1}) == 1 &&
                f.integer(control, "segmentDistribution") == 2 && f.integer(control, "segmentStyle") == 1, "decoded segment state");
    require(f.integer(f.id(control, "cell"), "controlSize") == 1, "decoded control size");
    const auto path_control = made.at("path");
    const auto components = f.id(path_control, "pathComponentCells");
    require(f.integer(components, "count") == 2 && f.text(f.id(f.id(components, "objectAtIndex:", {1}), "stringValue")) == "Applications",
            "decoded path components");
    require(f.id(f.id(path_control, "cell"), "delegate") == path_control, "decoded path cell delegate");
    // The decoded window draws (the selected segment in the accent color).
    const auto window = f.id(control, "window");
    require(window != 0, "the decoded controls are in the nib's window");
    static_cast<void>(f.next_event());
    // Sample the accent fill near the segment corner, away from the centred white "Cues" label.
    const auto lit = f.server.pixel(f.id(window, "windowNumber"), 8 + 5, 7 + 5);
    require(is_accent(lit), "the decoded selected segment is drawn in the accent color: " + bgra_text(lit));
    static_cast<void>(f.id(window, "close"));
}

// ---- NSSearchField -------------------------------------------------------------------------
void search_fields(Fixture& f) {
    journal.clear();
    f.describe = [&f](Address sender) { return f.text(f.id(sender, "stringValue")); };
    const auto target = f.target("search");
    const auto field = f.with_rect(f.id(f.cls("NSSearchField"), "alloc"), "initWithFrame:", {{20, 20}, {200, 22}});
    require(f.id(f.id(field, "cell"), "class") == f.cls("NSSearchFieldCell"), "search field cell class");
    static_cast<void>(f.id(field, "setTarget:", {target}));
    static_cast<void>(f.id(field, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(field, "setPlaceholderString:", {f.str("Filter")}));
    static_cast<void>(f.id(field, "setSendsSearchStringImmediately:", {1}));
    require(f.yes(field, "sendsSearchStringImmediately") && !f.yes(field, "sendsWholeSearchString"), "search modes");
    const auto window = f.make_window({{0, 0}, {260, 60}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {field}));
    f.show(window);
    require(marked(f, window, {{24, 23}, {18, 16}}) > 6, "the search button (magnifier) was drawn");
    require(marked(f, window, {{204, 27}, {8, 8}}) < 4, "no cancel button without text");
    // Typing searches at once.
    f.click(window, {120, 31});
    const auto editor = f.id(field, "currentEditor");
    require(editor != 0, "clicking the text area starts editing");
    const auto editor_frame = f.send(editor, "frame");
    require(editor_frame.d(0) >= 20, "the field editor sits beside the search button");
    static_cast<void>(f.id(editor, "insertText:", {f.str("ab")}));
    require(log_has("search:ab"), "the immediate search: " + joined());
    const auto recents = f.id(field, "recentSearches");
    require(f.integer(recents, "count") == 1 && f.text(f.id(recents, "objectAtIndex:", {0})) == "ab", "recent searches");
    require(marked(f, window, {{204, 27}, {8, 8}}) > 6, "the cancel button appears with text");
    // The cancel button clears the field and searches again.
    journal.clear();
    f.click(window, {208, 31});
    require(log_has("search:") && f.text(f.id(field, "stringValue")).empty(), "the cancel button: " + joined());
    // Whole-string searches wait for Return.
    journal.clear();
    static_cast<void>(f.id(field, "setSendsSearchStringImmediately:", {0}));
    static_cast<void>(f.id(field, "setSendsWholeSearchString:", {1}));
    const auto editing = f.id(field, "currentEditor");
    require(editing != 0, "still editing");
    static_cast<void>(f.id(editing, "insertText:", {f.str("cd")}));
    require(journal.empty(), "a whole-string search was sent while typing");
    static_cast<void>(f.id(editing, "insertNewline:", {0}));
    require(log_has("search:cd"), "Return sends the whole search string: " + joined());
    static_cast<void>(f.id(window, "close"));
}

// ---- NSDatePicker --------------------------------------------------------------------------
void date_pickers(Fixture& f) {
    journal.clear();
    f.describe = [&f](Address sender) { return std::to_string(std::llround(f.seconds(f.id(sender, "dateValue")))); };
    const auto target = f.target("date");
    const auto picker = f.with_rect(f.id(f.cls("NSDatePicker"), "alloc"), "initWithFrame:", {{20, 20}, {160, 24}});
    static_cast<void>(f.id(picker, "setDatePickerElements:", {0xe0}));
    static_cast<void>(f.id(picker, "setTarget:", {target}));
    static_cast<void>(f.id(picker, "setAction:", {f.objc.selector("acted:")}));
    // 2026-10-14 12:00 UTC: the 14th in any zone within 12 hours of GMT.
    const double noon = alchemy::gui::completion_kit::dates::reference_seconds({2026, 10, 14, 12, 0, 0}, 0);
    static_cast<void>(f.id(picker, "setDateValue:", {f.date(noon)}));
    require(f.seconds(f.id(picker, "dateValue")) == noon, "-dateValue");
    const auto window = f.make_window({{0, 0}, {240, 60}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {picker}));
    f.show(window);
    require(inked(f, window, {{20, 20}, {140, 24}}) > 20, "the date was drawn");
    // A click on the day field (after "10/"), then the up arrow: one day later.
    alchemy::gui::appkit::drawing::FontSpec font;
    const auto day_x = 20 + 4 + alchemy::gui::appkit::drawing::text_width(font, u"10/1");
    f.click(window, {day_x, 32});
    require(f.id(window, "firstResponder") == picker, "a click makes the picker first responder");
    f.key(window, 0x7e, "");
    require(f.seconds(f.id(picker, "dateValue")) == noon + 86400 && log_has("date:" + std::to_string(std::llround(noon + 86400))),
            "the up arrow steps the day: " + joined());
    // Typed digits replace the field: the 20th.
    f.key(window, 0x13, "2");
    f.key(window, 0x1d, "0");
    require(f.seconds(f.id(picker, "dateValue")) == noon + 6 * 86400, "typed day 20");
    // The maximum date holds.
    static_cast<void>(f.id(picker, "setMaxDate:", {f.date(noon + 6 * 86400)}));
    f.key(window, 0x7e, "");
    require(f.seconds(f.id(picker, "dateValue")) == noon + 6 * 86400, "the maximum date clamps");
    // The graphical style is not provided.
    bool threw = false;
    try { static_cast<void>(f.id(picker, "setDatePickerStyle:", {1})); } catch (const std::exception&) { threw = true; }
    require(threw, "the calendar style did not fail explicitly");
    static_cast<void>(f.id(window, "close"));
}

// ---- NSColorWell ---------------------------------------------------------------------------
void color_wells(Fixture& f) {
    const auto well = f.with_rect(f.id(f.cls("NSColorWell"), "alloc"), "initWithFrame:", {{20, 20}, {44, 24}});
    static_cast<void>(f.id(well, "setColor:", {f.id(f.cls("NSColor"), "redColor")}));
    const auto window = f.make_window({{0, 0}, {100, 60}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {well}));
    f.show(window);
    const auto inside = f.pixel(window, 42, 32);
    require(inside[2] > 200 && inside[1] < 60 && inside[0] < 60, "the well shows its colour: " + bgra_text(inside));
    const auto other = f.with_rect(f.id(f.cls("NSColorWell"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}});
    static_cast<void>(f.id(other, "setColor:", {f.id(f.cls("NSColor"), "blueColor")}));
    static_cast<void>(f.id(well, "takeColorFrom:", {other}));
    static_cast<void>(f.id(well, "setBordered:", {0}));
    const auto corner = f.pixel(window, 21, 21);
    require(corner[0] > 200 && corner[2] < 60, "a borderless well fills its bounds with the colour: " + bgra_text(corner));
    require(!f.yes(well, "isActive"), "inactive well");

    // Activating the well shows the shared colour panel with the well's
    // colour (frameworks wave U14); the panel's slider changes reach the
    // well and its action, the panel's target and the notification.
    journal.clear();
    f.describe = [](Address) { return std::string(); };   // senders here are the well, the panel and a notification
    const auto acted = f.objc.selector("acted:");
    static_cast<void>(f.id(well, "setTarget:", {f.target("well")}));
    static_cast<void>(f.id(well, "setAction:", {acted}));
    const auto panel_class = f.cls("NSColorPanel");
    require(!f.yes(panel_class, "sharedColorPanelExists"), "no colour panel before it is asked for");
    static_cast<void>(f.id(well, "activate:", {1}));
    const auto panel = f.id(panel_class, "sharedColorPanel");
    require(panel && f.yes(panel_class, "sharedColorPanelExists") && f.yes(well, "isActive") && f.yes(panel, "isVisible"),
            "activating a well shows the shared colour panel");
    require(f.send(f.id(panel, "color"), "blueComponent").d(0) > 0.99 && f.send(f.id(panel, "color"), "redComponent").d(0) < 0.01,
            "the panel shows the well's colour");
    static_cast<void>(f.id(panel, "setTarget:", {f.target("panel")}));
    static_cast<void>(f.id(panel, "setAction:", {acted}));
    CallRegs observe;
    observe.x[2] = f.target("note");
    observe.x[3] = acted;
    observe.x[4] = f.str("NSColorPanelColorDidChangeNotification");
    observe.x[5] = panel;
    static_cast<void>(f.send(f.id(f.cls("NSNotificationCenter"), "defaultCenter"), "addObserver:selector:name:object:", observe));
    const auto sliders = [&f, panel] {
        std::vector<Address> found;
        const auto views = f.id(f.id(panel, "contentView"), "subviews");
        const auto count = f.id(views, "count");
        for (Address i = 0; i < count; ++i)
            if (const auto view = f.id(views, "objectAtIndex:", {i}); f.yes(view, "isKindOfClass:", {f.cls("NSSlider")})) found.push_back(view);
        return found;
    };
    const auto panel_height = [&f, panel] { return f.send(panel, "frame").d(3); };
    const auto move = [&f](Address slider, double value) {
        static_cast<void>(f.with_double(slider, "setDoubleValue:", value));
        static_cast<void>(f.id(slider, "sendAction:to:", {f.id(slider, "action"), f.id(slider, "target")}));
    };
    auto rgb = sliders();
    require(f.id(panel, "mode") == 1 && rgb.size() == 4 && f.send(rgb[2], "doubleValue").d(0) > 254, "RGB sliders and opacity");
    move(rgb[0], 255);   // red up: blue becomes magenta
    const auto magenta = f.id(well, "color");
    require(f.send(magenta, "redComponent").d(0) > 0.99 && f.send(magenta, "blueComponent").d(0) > 0.99, "the active well follows the panel");
    require(std::count(journal.begin(), journal.end(), "well:") == 1 && std::count(journal.begin(), journal.end(), "panel:") == 1 &&
                std::count(journal.begin(), journal.end(), "note:") == 1,
            "one change: the well's action, the panel's action and the notification");
    // HSB: magenta's hue is 300; a hue change keeps saturation and brightness.
    static_cast<void>(f.id(panel, "setMode:", {3}));
    auto hsb = sliders();
    require(hsb.size() == 4 && std::abs(f.send(hsb[0], "doubleValue").d(0) - 300) < 0.5 && f.send(hsb[1], "doubleValue").d(0) > 99,
            "HSB sliders show magenta's hue");
    move(hsb[0], 120);   // green
    const auto green = f.id(panel, "color");
    require(f.send(green, "greenComponent").d(0) > 0.99 && f.send(green, "redComponent").d(0) < 0.01, "a hue of 120 is green");
    // Opacity, the alpha row and the accessory view.
    move(hsb[3], 50);
    require(std::abs(f.send(panel, "alpha").d(0) - 0.5) < 0.01, "the opacity slider sets the alpha");
    static_cast<void>(f.id(panel, "setShowsAlpha:", {0}));
    require(sliders().size() == 3 && f.send(panel, "alpha").d(0) == 1, "without the alpha row the alpha is 1");
    const auto before = panel_height();
    const auto accessory = f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {120, 40}});
    static_cast<void>(f.id(panel, "setAccessoryView:", {accessory}));
    require(f.id(accessory, "superview") == f.id(panel, "contentView") && panel_height() >= before + 40,
            "the accessory view sits in the panel, which grows for it");
    // -setColor: posts the notification without sending the action; closing deactivates the well.
    journal.clear();
    static_cast<void>(f.id(panel, "setColor:", {f.id(f.cls("NSColor"), "redColor")}));
    require(journal == std::vector<std::string>{"note:"}, "-setColor: only posts the notification");
    static_cast<void>(f.id(panel, "setContinuous:", {0}));
    require(!f.yes(panel, "isContinuous") && !f.yes(sliders()[0], "isContinuous"), "a non-continuous panel's sliders act on release");
    static_cast<void>(f.id(panel, "close"));
    require(!f.yes(well, "isActive") && !f.yes(panel, "isVisible"), "closing the panel deactivates the well");
    static_cast<void>(f.id(panel, "setAccessoryView:", {0}));
    static_cast<void>(f.id(panel, "setShowsAlpha:", {1}));
    static_cast<void>(f.id(panel, "setMode:", {1}));
    static_cast<void>(f.id(window, "close"));
}

// ---- NSSwitch, NSLevelIndicator (frameworks wave U14b) ---------------------------------------
void switches_and_levels(Fixture& f) {
    journal.clear();
    f.describe = [](Address) { return std::string(); };
    const auto window = f.make_window({{0, 0}, {240, 120}});
    const auto content = f.id(window, "contentView");
    // A switch toggles on a click and sends its action; the accent fills it while on.
    const auto toggle = f.with_rect(f.id(f.cls("NSSwitch"), "alloc"), "initWithFrame:", {{10, 80}, {38, 22}});
    static_cast<void>(f.id(toggle, "setTarget:", {f.target("switch")}));
    static_cast<void>(f.id(toggle, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(content, "addSubview:", {toggle}));
    f.show(window);
    require(f.id(toggle, "state") == 0 && !is_accent(f.pixel(window, 18, 91)), "a new switch is off");
    f.click(window, {29, 91});
    require(f.id(toggle, "state") == 1 && journal == std::vector<std::string>{"switch:"}, "a click turns the switch on and acts");
    require(is_accent(f.pixel(window, 18, 91)) && is_light(f.pixel(window, 38, 91)), "on: the accent track, the knob at the right");
    static_cast<void>(f.id(toggle, "setEnabled:", {0}));
    f.click(window, {29, 91});
    require(f.id(toggle, "state") == 1 && journal.size() == 1, "a disabled switch ignores clicks");

    // A continuous capacity indicator fills to its value, warning and critical colours past those levels.
    const auto meter = f.with_rect(f.id(f.cls("NSLevelIndicator"), "alloc"), "initWithFrame:", {{10, 40}, {200, 18}});
    require(f.yes(f.id(meter, "cell"), "isKindOfClass:", {f.cls("NSLevelIndicatorCell")}), "the indicator's cell");
    static_cast<void>(f.id(meter, "setLevelIndicatorStyle:", {1}));
    static_cast<void>(f.with_double(meter, "setMaxValue:", 10));
    static_cast<void>(f.with_double(meter, "setWarningValue:", 7));
    static_cast<void>(f.with_double(meter, "setCriticalValue:", 9));
    static_cast<void>(f.with_double(meter, "setDoubleValue:", 5));
    static_cast<void>(f.id(content, "addSubview:", {meter}));
    const auto filled = f.pixel(window, 60, 49), empty = f.pixel(window, 170, 49);
    require(filled[1] > 150 && filled[2] < 120 && filled[0] < 120 && !(empty[1] > 150 && empty[2] < 120), "half filled in the normal colour: " + bgra_text(filled));
    static_cast<void>(f.with_double(meter, "setDoubleValue:", 9.5));
    const auto critical = f.pixel(window, 60, 49);
    require(critical[2] > 200 && critical[1] < 120, "past the critical value the fill is red: " + bgra_text(critical));
    static_cast<void>(f.id(meter, "setNumberOfTickMarks:", {3}));
    require(std::abs(f.send(meter, "tickMarkValueAtIndex:", [] { CallRegs r; r.x[2] = 1; return r; }()).d(0) - 5) < 1e-9, "the middle tick's value");

    // An editable rating takes its value from a click.
    const auto rating = f.with_rect(f.id(f.cls("NSLevelIndicator"), "alloc"), "initWithFrame:", {{10, 10}, {100, 20}});
    static_cast<void>(f.id(rating, "setLevelIndicatorStyle:", {3}));
    static_cast<void>(f.with_double(rating, "setMaxValue:", 5));
    static_cast<void>(f.id(rating, "setEditable:", {1}));
    static_cast<void>(f.id(rating, "setTarget:", {f.target("rating")}));
    static_cast<void>(f.id(rating, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(content, "addSubview:", {rating}));
    f.click(window, {80, 20});   // 70% across: the fourth star
    require(std::abs(f.send(rating, "doubleValue").d(0) - 4) < 1e-9 && journal.back() == "rating:", "a click on the fourth star rates 4");
    require(f.send(rating, "intrinsicContentSize").d(0) == 65, "a five-star rating is 65 points wide");
    static_cast<void>(f.id(window, "close"));
}

// ---- NSTokenField (frameworks wave U16a) ------------------------------------------------------------
void token_fields(Fixture& f) {
    journal.clear();
    f.describe = [](Address) { return std::string(); };
    const auto window = f.make_window({{0, 0}, {300, 80}});
    const auto field = f.with_rect(f.id(f.cls("NSTokenField"), "alloc"), "initWithFrame:", {{10, 30}, {280, 26}});
    require(f.yes(f.id(field, "cell"), "isKindOfClass:", {f.cls("NSTokenFieldCell")}), "the token field's cell");
    // A delegate that upper-cases display strings and refuses the token "no".
    const auto delegate_class = f.subclass("U16TokenDelegate", "NSObject");
    f.add(delegate_class, "tokenField:displayStringForRepresentedObject:", [&f](CpuState& s, GuestMemory&) {
        auto text = f.text(s.x[3]);
        for (auto& c : text) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        s.x[0] = f.str(text);
    }, "@@:@@");
    f.add(delegate_class, "tokenField:shouldAddObjects:atIndex:", [&f](CpuState& s, GuestMemory&) {
        const auto first = f.id(s.x[3], "objectAtIndex:", {0});
        journal.push_back("add:" + f.text(first) + "@" + std::to_string(s.x[4]));
        s.x[0] = f.text(first) == "no" ? f.id(f.cls("NSArray"), "array") : s.x[3];
    }, "@@:@@Q");
    static_cast<void>(f.id(field, "setDelegate:", {f.id(f.id(delegate_class, "alloc"), "init")}));
    static_cast<void>(f.id(field, "setStringValue:", {f.str("alpha, beta,, no ,gamma")}));
    const auto tokens = f.id(field, "objectValue");
    require(f.integer(tokens, "count") == 3 && f.text(f.id(tokens, "objectAtIndex:", {2})) == "gamma", "tokenized, trimmed, empty and refused pieces dropped");
    require(f.text(f.id(field, "stringValue")) == "alpha, beta, gamma", "the string value joins the tokens");
    require(journal == std::vector<std::string>{"add:alpha@0", "add:beta@1", "add:no@2", "add:gamma@2"}, "new tokens are offered: " + joined());
    // Tokens that are already there are not offered again.
    journal.clear();
    static_cast<void>(f.id(field, "setStringValue:", {f.str("gamma,alpha,delta")}));
    require(journal == std::vector<std::string>{"add:delta@2"} && f.text(f.id(field, "stringValue")) == "gamma, alpha, delta", "existing tokens kept: " + joined());
    // Drawn as pills.
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {field}));
    f.show(window);
    require(marked(f, window, {{14, 34}, {60, 18}}) > 50, "the first token's pill and text are drawn");
    // Editing: the text is the tokens' editing strings; ending it tokenizes again.
    static_cast<void>(f.id(window, "makeFirstResponder:", {field}));
    const auto editor = f.id(window, "firstResponder");
    require(f.text(f.id(editor, "string")) == "gamma, alpha, delta", "the field editor edits the tokens' text");
    static_cast<void>(f.id(editor, "setString:", {f.str("gamma, omega")}));
    static_cast<void>(f.id(window, "makeFirstResponder:", {0}));
    const auto edited = f.id(field, "objectValue");
    require(f.integer(edited, "count") == 2 && f.text(f.id(edited, "objectAtIndex:", {1})) == "omega", "ending editing tokenizes the text");
    static_cast<void>(f.id(window, "close"));
}

// ---- NSBrowser (frameworks wave U16b) ----------------------------------------------------------------
void browsers(Fixture& f) {
    journal.clear();
    f.describe = [](Address) { return std::string(); };
    // An item-based delegate over a small tree: root -> Music (Jazz, Rock), Notes.
    struct Node { std::string name; std::vector<int> children; };
    static const std::vector<Node> tree{{"root", {1, 4}}, {"Music", {2, 3}}, {"Jazz", {}}, {"Rock", {}}, {"Notes", {}}};
    static std::vector<Address> items;
    items.clear();
    for (const auto& node : tree) items.push_back(f.str(node.name));
    const auto index_of = [](Address item) {
        for (std::size_t i = 0; i < items.size(); ++i) if (items[i] == item) return static_cast<int>(i);
        return 0;   // nil: the root
    };
    const auto delegate_class = f.subclass("U16BrowserDelegate", "NSObject");
    f.add(delegate_class, "rootItemForBrowser:", [](CpuState& s, GuestMemory&) { s.x[0] = items[0]; });
    f.add(delegate_class, "browser:numberOfChildrenOfItem:", [index_of](CpuState& s, GuestMemory&) {
        s.x[0] = tree[static_cast<std::size_t>(index_of(s.x[3]))].children.size();
    }, "q@:@@");
    f.add(delegate_class, "browser:child:ofItem:", [index_of](CpuState& s, GuestMemory&) {
        s.x[0] = items[static_cast<std::size_t>(tree[static_cast<std::size_t>(index_of(s.x[4]))].children[s.x[3]])];
    }, "@@:@q@");
    f.add(delegate_class, "browser:isLeafItem:", [index_of](CpuState& s, GuestMemory&) {
        s.x[0] = tree[static_cast<std::size_t>(index_of(s.x[3]))].children.empty() ? 1 : 0;
    }, "B@:@@");
    f.add(delegate_class, "browser:objectValueForItem:", [](CpuState& s, GuestMemory&) { s.x[0] = s.x[3]; }, "@@:@@");
    const auto window = f.make_window({{0, 0}, {450, 200}});
    const auto browser = f.with_rect(f.id(f.cls("NSBrowser"), "alloc"), "initWithFrame:", {{0, 0}, {450, 200}});
    static_cast<void>(f.id(browser, "setDelegate:", {f.id(f.id(delegate_class, "alloc"), "init")}));
    static_cast<void>(f.id(browser, "setTarget:", {f.target("browser")}));
    static_cast<void>(f.id(browser, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(browser, "setDoubleAction:", {f.objc.selector("doubleActed:")}));
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {browser}));
    static_cast<void>(f.id(browser, "loadColumnZero"));
    require(f.integer(browser, "lastColumn") == 0 && f.text(f.id(f.id(browser, "loadedCellAtRow:column:", {1, 0}), "stringValue")) == "Notes",
            "column zero holds the root's children");
    // A branch loads the next column; the path follows the selection.
    static_cast<void>(f.id(browser, "selectRow:inColumn:", {0, 0}));
    require(f.integer(browser, "lastColumn") == 1 && f.text(f.id(browser, "path")) == "/Music" &&
                f.id(browser, "parentForItemsInColumn:", {1}) == items[1],
            "selecting Music loads its children");
    require(f.yes(browser, "setPath:", {f.str("/Music/Rock")}) && f.integer(browser, "selectedRowInColumn:", {1}) == 1 &&
                f.integer(browser, "selectedColumn") == 1 && f.id(browser, "itemAtRow:inColumn:", {1, 1}) == items[3],
            "-setPath: selects along the path");
    const auto path = f.id(browser, "selectionIndexPath");
    require(f.integer(path, "length") == 2 && f.integer(path, "indexAtPosition:", {1}) == 1, "-selectionIndexPath");
    require(!f.yes(browser, "setPath:", {f.str("/Music/Blues")}), "a path that is not there");
    // A click on Notes (column 0, row 1) selects it, drops column 1 and acts; a double click double-acts.
    f.show(window);
    f.click(window, {75, 200 - 27});
    require(f.integer(browser, "selectedRowInColumn:", {0}) == 1 && f.integer(browser, "lastColumn") == 0 && journal == std::vector<std::string>{"browser:"},
            "a click selects a row and sends the action: " + joined() + " row " + std::to_string(f.integer(browser, "selectedRowInColumn:", {0})));
    f.click(window, {75, 200 - 27}, 2);
    require(log_has("browser:double"), "a double click sends the double action");
    // The arrow keys: up to Music (loading its column), right into Jazz.
    f.key(window, 0x7e, "");
    f.key(window, 0x7c, "");
    require(f.text(f.id(browser, "path")) == "/Music/Jazz", "the arrow keys move the selection: " + f.text(f.id(browser, "path")));
    require(marked(f, window, {{6, 200 - 18}, {60, 18}}) > 20, "the rows are drawn");
    static_cast<void>(f.id(window, "close"));

    // A passive delegate fills the cells.
    const auto passive_class = f.subclass("U16PassiveBrowserDelegate", "NSObject");
    f.add(passive_class, "browser:numberOfRowsInColumn:", [](CpuState& s, GuestMemory&) { s.x[0] = 3; }, "q@:@q");
    f.add(passive_class, "browser:willDisplayCell:atRow:column:", [&f](CpuState& s, GuestMemory&) {
        static_cast<void>(f.id(s.x[3], "setStringValue:", {f.str("row " + std::to_string(s.x[4]))}));
        static_cast<void>(f.id(s.x[3], "setLeaf:", {1}));
    }, "v@:@@qq");
    const auto plain = f.with_rect(f.id(f.cls("NSBrowser"), "alloc"), "initWithFrame:", {{0, 0}, {300, 100}});
    static_cast<void>(f.id(plain, "setDelegate:", {f.id(f.id(passive_class, "alloc"), "init")}));
    static_cast<void>(f.id(plain, "loadColumnZero"));
    static_cast<void>(f.id(plain, "selectRow:inColumn:", {2, 0}));
    require(f.text(f.id(f.id(plain, "selectedCell"), "stringValue")) == "row 2" && f.integer(plain, "lastColumn") == 0, "a passive delegate's leaf rows");
}

// ---- NSMatrix (the frameworks wave, U22) -------------------------------------------------------
Address make_matrix(Fixture& f, gui::Rect frame, Address mode, Address cell_class, Address rows, Address columns) {
    CallRegs init;
    gui::appkit::put_rect(init, 0, frame);
    init.x[2] = mode;
    init.x[3] = cell_class;
    init.x[4] = rows;
    init.x[5] = columns;
    return f.send(f.id(f.cls("NSMatrix"), "alloc"), "initWithFrame:mode:cellClass:numberOfRows:numberOfColumns:", init).x0;
}

void drag(Fixture& f, Address window, gui::Point from, gui::Point to) {
    gui::Event down;
    down.type = gui::event_type::left_mouse_down;
    down.window = f.id(window, "windowNumber");
    down.location = from;
    down.click_count = 1;
    down.pressed_buttons = 1;
    f.server.queue(down);
    auto moved = down;
    moved.type = gui::event_type::left_mouse_dragged;
    moved.location = to;
    f.server.queue(moved);
    auto up = moved;
    up.type = gui::event_type::left_mouse_up;
    up.pressed_buttons = 0;
    f.server.queue(up);
    f.pump();
}

void matrices(Fixture& f) {
    journal.clear();
    const auto window = f.make_window({{0, 0}, {300, 200}});
    const auto content = f.id(window, "contentView");
    // A radio matrix of three button cells, 20 points high ((62 - 2 x 1) / 3), tagged 10-12.
    const auto radio = make_matrix(f, {{10, 100}, {120, 62}}, 0, f.cls("NSButtonCell"), 3, 1);
    for (Address i = 0; i < 3; ++i) {
        const auto cell = f.id(radio, "cellAtRow:column:", {i, 0});
        static_cast<void>(f.id(cell, "setButtonType:", {4}));   // NSButtonTypeRadio
        static_cast<void>(f.id(cell, "setTitle:", {f.str("Option " + std::to_string(i))}));
        static_cast<void>(f.id(cell, "setTag:", {10 + i}));
    }
    const auto size = f.send(radio, "cellSize");
    require(f.integer(radio, "numberOfRows") == 3 && f.integer(radio, "numberOfColumns") == 1 && size.d(0) == 120 && size.d(1) == 20 &&
                f.id(f.id(radio, "cellAtRow:column:", {1, 0}), "class") == f.cls("NSButtonCell"),
            "a 3 x 1 radio matrix sized from its frame: " + std::to_string(size.d(0)) + " x " + std::to_string(size.d(1)));
    const auto state_of = [&f, radio](Address row) { return f.integer(f.id(radio, "cellAtRow:column:", {row, 0}), "state"); };
    require(f.integer(radio, "selectedRow") == 0 && state_of(0) == 1, "a radio matrix starts with its first cell selected");
    static_cast<void>(f.id(radio, "selectCellAtRow:column:", {1, 0}));
    require(f.integer(radio, "selectedTag") == 11 && state_of(0) == 0 && state_of(1) == 1, "selecting a radio cell turns the others off");
    require(f.yes(radio, "selectCellWithTag:", {12}) && f.integer(radio, "selectedRow") == 2 && !f.yes(radio, "selectCellWithTag:", {99}),
            "-selectCellWithTag:");
    static_cast<void>(f.id(radio, "deselectAllCells"));
    require(f.integer(radio, "selectedRow") == 2, "no empty radio selection unless allowed");
    static_cast<void>(f.id(radio, "setAllowsEmptySelection:", {1}));
    static_cast<void>(f.id(radio, "deselectAllCells"));
    require(f.integer(radio, "selectedRow") == -1 && state_of(2) == 0 && f.integer(f.id(radio, "selectedCells"), "count") == 0, "an empty selection");
    // A click selects a row and sends the matrix's action with the matrix as sender (rows from the top: the matrix is flipped).
    f.describe = [radio](Address sender) { return sender == radio ? std::string("M") : std::string("?"); };
    static_cast<void>(f.id(radio, "setTarget:", {f.target("radio")}));
    static_cast<void>(f.id(radio, "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(radio, "setDoubleAction:", {f.objc.selector("doubleActed:")}));
    static_cast<void>(f.id(content, "addSubview:", {radio}));
    f.show(window);
    f.click(window, {40, 131});   // row 1: window y 121-141
    require(f.integer(radio, "selectedRow") == 1 && journal == std::vector<std::string>{"radio:M"},
            "a click selects row 1 and acts: " + joined() + " row " + std::to_string(f.integer(radio, "selectedRow")));
    require(is_accent(f.pixel(window, 14.5, 131)) && !is_accent(f.pixel(window, 14.5, 152)), "the selected radio cell is drawn on: " + bgra_text(f.pixel(window, 14.5, 131)));
    f.click(window, {40, 131}, 2);
    require(log_has("radio:double"), "a double click sends the double action: " + joined());
    journal.clear();
    f.key(window, 0x7d, "");   // down
    require(f.integer(radio, "selectedRow") == 2 && journal == std::vector<std::string>{"radio:M"}, "the down arrow selects the next radio cell: " + joined());
    static_cast<void>(f.id(f.id(radio, "cellAtRow:column:", {0, 0}), "setKeyEquivalent:", {f.str("a")}));
    f.key(window, 0x00, "a");
    require(f.integer(radio, "selectedRow") == 0, "a cell's key equivalent clicks it");
    // The cell's own action wins over the matrix's.
    journal.clear();
    const auto own = f.target("cell");
    static_cast<void>(f.id(f.id(radio, "cellAtRow:column:", {1, 0}), "setTarget:", {own}));
    static_cast<void>(f.id(f.id(radio, "cellAtRow:column:", {1, 0}), "setAction:", {f.objc.selector("acted:")}));
    static_cast<void>(f.id(radio, "selectCellAtRow:column:", {1, 0}));
    require(f.yes(radio, "sendAction") && journal == std::vector<std::string>{"cell:M"}, "-sendAction prefers the selected cell's action: " + joined());
    static_cast<void>(f.id(radio, "setEnabled:", {0}));
    require(!f.yes(f.id(radio, "cellAtRow:column:", {2, 0}), "isEnabled") && !f.yes(radio, "sendAction"), "-setEnabled: reaches every cell");
    static_cast<void>(f.id(radio, "setEnabled:", {1}));

    // Geometry and the grid, with a prototype cell.
    const auto grid = f.with_rect(f.id(f.cls("NSMatrix"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}});
    require(f.integer(grid, "numberOfRows") == 0 && f.integer(grid, "mode") == 0 && f.id(grid, "cellClass") == f.cls("NSActionCell"), "an empty matrix");
    const auto prototype = f.id(f.id(f.cls("NSCell"), "alloc"), "initTextCell:", {f.str("p")});
    static_cast<void>(f.id(grid, "setPrototype:", {prototype}));
    static_cast<void>(f.id(grid, "renewRows:columns:", {2, 3}));
    CallRegs registers;
    registers.set_d(0, 40);
    registers.set_d(1, 20);
    static_cast<void>(f.send(grid, "setCellSize:", registers));
    registers.set_d(0, 2);
    registers.set_d(1, 3);
    static_cast<void>(f.send(grid, "setIntercellSpacing:", registers));
    const auto corner = f.id(grid, "cellAtRow:column:", {1, 2});
    require(corner && corner != prototype && f.text(f.id(corner, "stringValue")) == "p", "cells are copies of the prototype");
    const auto frame = f.send(grid, "cellFrameAtRow:column:", [] { CallRegs r; r.x[2] = 1; r.x[3] = 2; return r; }());
    require(frame.d(0) == 84 && frame.d(1) == 23 && frame.d(2) == 40 && frame.d(3) == 20, "-cellFrameAtRow:column:");
    static_cast<void>(f.id(grid, "sizeToCells"));
    const auto bounds = f.send(grid, "frame");
    require(bounds.d(2) == 124 && bounds.d(3) == 43, "-sizeToCells: " + std::to_string(bounds.d(2)) + " x " + std::to_string(bounds.d(3)));
    const auto slots = f.process.allocate_guest(16);
    const auto hit = [&f, grid, slots](double x, double y) {
        CallRegs r;
        r.x[2] = slots;
        r.x[3] = slots + 8;
        r.set_d(0, x);
        r.set_d(1, y);
        return (f.send(grid, "getRow:column:forPoint:", r).x0 & 0xff) != 0;
    };
    require(hit(85, 24) && f.engine.read64(slots) == 1 && f.engine.read64(slots + 8) == 2 && !hit(41, 5), "-getRow:column:forPoint: (and a point in the spacing)");
    const auto first = f.id(grid, "cellAtRow:column:", {0, 0});
    static_cast<void>(f.id(grid, "insertColumn:", {0}));
    static_cast<void>(f.id(grid, "addRow"));
    require(f.integer(grid, "numberOfColumns") == 4 && f.integer(grid, "numberOfRows") == 3 && f.id(grid, "cellAtRow:column:", {0, 1}) == first,
            "an inserted column moves the cells right");
    static_cast<void>(f.id(grid, "removeRow:", {0}));
    require(f.integer(grid, "numberOfRows") == 2 && f.integer(f.id(grid, "cells"), "count") == 8, "-removeRow:");
    // Shrinking keeps the cells for growing again.
    std::vector<Address> before;
    for (const auto cell : f.cf.array_values(f.id(grid, "cells"))) before.push_back(cell);
    static_cast<void>(f.id(grid, "renewRows:columns:", {1, 1}));
    static_cast<void>(f.id(grid, "renewRows:columns:", {2, 4}));
    bool reused = true;
    for (const auto cell : f.cf.array_values(f.id(grid, "cells"))) reused = reused && std::find(before.begin(), before.end(), cell) != before.end();
    require(reused, "-renewRows:columns: reuses its cells");
    // Rows from cells into an empty matrix; sorting by a comparison method.
    const auto sorted_class = f.subclass("U22TitleCell", "NSCell");
    f.add(sorted_class, "compareTitle:", [&f](CpuState& s, GuestMemory&) {
        const auto a = f.text(f.id(s.x[0], "stringValue")), b = f.text(f.id(s.x[2], "stringValue"));
        s.x[0] = static_cast<Address>(a < b ? -1 : a > b ? 1 : 0);
    }, "q@:@");
    std::vector<Address> titled;
    for (const auto* title : {"c", "a", "b"}) titled.push_back(f.id(f.id(sorted_class, "alloc"), "initTextCell:", {f.str(title)}));
    const auto row = f.with_rect(f.id(f.cls("NSMatrix"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}});
    static_cast<void>(f.id(row, "insertRow:withCells:", {0, f.cf.array(titled)}));
    require(f.integer(row, "numberOfRows") == 1 && f.integer(row, "numberOfColumns") == 3, "an empty matrix takes a row of cells");
    static_cast<void>(f.id(row, "sortUsingSelector:", {f.objc.selector("compareTitle:")}));
    std::string order;
    for (const auto cell : f.cf.array_values(f.id(row, "cells"))) order += f.text(f.id(cell, "stringValue"));
    require(order == "abc", "-sortUsingSelector: " + order);
    // -sendAction:to:forAllCells: stops at the first NO unless told to visit all.
    static int visits = 0;
    const auto visitor_class = f.subclass("U22Visitor", "NSObject");
    f.add(visitor_class, "visit:", [](CpuState& s, GuestMemory&) { ++visits; s.x[0] = 0; }, "B@:@");
    const auto visitor = f.id(f.id(visitor_class, "alloc"), "init");
    visits = 0;
    static_cast<void>(f.id(row, "sendAction:to:forAllCells:", {f.objc.selector("visit:"), visitor, 0}));
    const auto stopped = visits;
    static_cast<void>(f.id(row, "sendAction:to:forAllCells:", {f.objc.selector("visit:"), visitor, 1}));
    require(stopped == 1 && visits == 4, "-sendAction:to:forAllCells:");
    static_cast<void>(f.id(row, "setToolTip:forCell:", {f.str("tip"), titled[0]}));
    require(f.text(f.id(row, "toolTipForCell:", {titled[0]})) == "tip" && f.id(row, "selectTextAtRow:column:", {0, 0}) == 0,
            "tooltips are kept; a cell that is not editable has no text to select");

    // A list matrix: dragging selects a range; -selectAll:, -setSelectionFrom:to:anchor:highlight:.
    const auto list = make_matrix(f, {{150, 20}, {100, 83}}, 2, f.cls("NSCell"), 4, 1);   // rows 20 high
    for (Address i = 0; i < 4; ++i) static_cast<void>(f.id(f.id(list, "cellAtRow:column:", {i, 0}), "setStringValue:", {f.str("item " + std::to_string(i))}));
    static_cast<void>(f.id(content, "addSubview:", {list}));
    static_cast<void>(f.id(list, "setTarget:", {f.target("list")}));
    static_cast<void>(f.id(list, "setAction:", {f.objc.selector("acted:")}));
    journal.clear();
    drag(f, window, {200, 93}, {200, 52});   // row 0 (window y 83-103) to row 2 (y 41-61)
    require(f.integer(f.id(list, "selectedCells"), "count") == 3 && f.integer(list, "selectedRow") == 2 && journal.size() == 1,
            "a drag selects rows 0-2: " + std::to_string(f.integer(f.id(list, "selectedCells"), "count")) + " cells, " + joined());
    require(!is_light(f.pixel(window, 240, 72)) && is_light(f.pixel(window, 240, 31)), "selected list rows are drawn highlighted");
    f.click(window, {200, 31});   // row 3 alone
    require(f.integer(f.id(list, "selectedCells"), "count") == 1 && f.integer(list, "selectedRow") == 3, "a plain click starts a new selection");
    static_cast<void>(f.id(list, "selectAll:", {0}));
    require(f.integer(f.id(list, "selectedCells"), "count") == 4, "-selectAll:");
    static_cast<void>(f.id(list, "setSelectionFrom:to:anchor:highlight:", {1, 2, 1, 0}));
    require(f.integer(f.id(list, "selectedCells"), "count") == 2 && f.integer(list, "selectedRow") == 3, "-setSelectionFrom:...highlight:NO deselects 1-2");
    static_cast<void>(f.id(list, "deselectAllCells"));
    require(f.integer(f.id(list, "selectedCells"), "count") == 0 && f.integer(list, "selectedRow") == -1, "-deselectAllCells");
    require(!f.yes(list, "acceptsFirstMouse:", {0}) && f.yes(radio, "acceptsFirstMouse:", {0}), "list matrices do not accept the first mouse");

    // A highlight matrix of switches: a click moves the cell to its next state.
    const auto switches = make_matrix(f, {{10, 20}, {120, 20}}, 1, f.cls("NSButtonCell"), 1, 2);
    for (Address i = 0; i < 2; ++i) static_cast<void>(f.id(f.id(switches, "cellAtRow:column:", {0, i}), "setButtonType:", {3}));   // NSButtonTypeSwitch
    static_cast<void>(f.id(content, "addSubview:", {switches}));
    f.click(window, {80, 30});   // column 1 (x 70.5-130)
    const auto second = f.id(switches, "cellAtRow:column:", {0, 1});
    require(f.integer(second, "state") == 1 && f.integer(switches, "selectedColumn") == 1, "a highlight-mode click turns the switch on");
    f.click(window, {80, 30});
    require(f.integer(second, "state") == 0, "and off again");
    static_cast<void>(f.id(window, "close"));

    // An active NSBrowser delegate fills a matrix per column.
    const auto active_class = f.subclass("U22ActiveBrowserDelegate", "NSObject");
    f.add(active_class, "browser:createRowsForColumn:inMatrix:", [&f](CpuState& s, GuestMemory&) {
        const auto matrix = s.x[4];
        static_cast<void>(f.id(matrix, "renewRows:columns:", {2, 1}));
        for (Address i = 0; i < 2; ++i) {
            const auto cell = f.id(matrix, "cellAtRow:column:", {i, 0});
            static_cast<void>(f.id(cell, "setStringValue:", {f.str("B" + std::to_string(i))}));
            static_cast<void>(f.id(cell, "setLeaf:", {1}));
        }
    }, "v@:@q@");
    const auto browser = f.with_rect(f.id(f.cls("NSBrowser"), "alloc"), "initWithFrame:", {{0, 0}, {300, 100}});
    static_cast<void>(f.id(browser, "setDelegate:", {f.id(f.id(active_class, "alloc"), "init")}));
    static_cast<void>(f.id(browser, "loadColumnZero"));
    const auto loaded = f.id(browser, "loadedCellAtRow:column:", {1, 0});
    require(loaded && f.text(f.id(loaded, "stringValue")) == "B1" && f.id(loaded, "class") == f.cls("NSBrowserCell"),
            "an active delegate's rows become the column");
}

// ---- the text system ------------------------------------------------------------------------
void text_system(Fixture& f) {
    const auto view = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {300, 100}});
    static_cast<void>(f.id(view, "setString:", {f.str("hello world")}));
    const auto storage = f.id(view, "textStorage");
    require(storage && f.id(storage, "class") == f.cls("NSTextStorage") && f.text(f.id(storage, "string")) == "hello world", "the view's storage");
    const auto manager = f.id(view, "layoutManager");
    require(f.id(manager, "textStorage") == storage && f.integer(f.id(manager, "textContainers"), "count") == 1 &&
                f.id(f.id(view, "textContainer"), "layoutManager") == manager && f.id(manager, "firstTextView") == view,
            "the text network");
    // Storage edits reach the view; view edits reach the storage.
    static_cast<void>(f.id(storage, "replaceCharactersInRange:withString:", {0, 5, f.str("HELLO")}));
    require(f.text(f.id(view, "string")) == "HELLO world", "a storage edit shows in the view");
    static_cast<void>(f.id(view, "setSelectedRange:", {11, 0}));
    static_cast<void>(f.id(view, "insertText:", {f.str("!")}));
    require(f.text(f.id(storage, "string")) == "HELLO world!", "a typed character reaches the storage");
    // The storage's first font is the view's.
    const auto big = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 20);
    static_cast<void>(f.id(storage, "addAttribute:value:range:", {f.str("NSFont"), big, 0, 12}));
    require(f.send(f.id(view, "font"), "pointSize").d(0) == 20, "the view follows the storage's font");
    // Temporary attributes follow edits.
    const auto yellow = f.id(f.cls("NSColor"), "yellowColor");
    static_cast<void>(f.id(manager, "addTemporaryAttribute:value:forCharacterRange:", {f.str("NSBackgroundColor"), yellow, 6, 5}));
    const auto range = f.process.allocate_guest(16);
    auto attributes = f.id(manager, "temporaryAttributesAtCharacterIndex:effectiveRange:", {7, range});
    require(f.integer(attributes, "count") == 1 && f.engine.read64(range) == 6 && f.engine.read64(range + 8) == 5, "a temporary attribute run");
    static_cast<void>(f.id(storage, "replaceCharactersInRange:withString:", {0, 0, f.str("Oh ")}));
    attributes = f.id(manager, "temporaryAttributesAtCharacterIndex:effectiveRange:", {10, range});
    require(f.integer(attributes, "count") == 1 && f.engine.read64(range) == 9 && f.engine.read64(range + 8) == 5, "the run moved with the edit");
    static_cast<void>(f.id(manager, "removeTemporaryAttribute:forCharacterRange:", {f.str("NSBackgroundColor"), 0, 15}));
    require(f.integer(f.id(manager, "temporaryAttributesAtCharacterIndex:effectiveRange:", {10, range}), "count") == 0, "removed temporary attribute");
    // Word and paragraph selection.
    auto chosen = f.send(view, "selectionRangeForProposedRange:granularity:", [] { CallRegs r; r.x[2] = 9; r.x[3] = 0; r.x[4] = 1; return r; }());
    require(chosen.x0 == 9 && chosen.x1 == 5, "word granularity: " + std::to_string(chosen.x0) + "+" + std::to_string(chosen.x1));
    static_cast<void>(f.id(view, "setString:", {f.str("line one\nline two")}));
    chosen = f.send(view, "selectionRangeForProposedRange:granularity:", [] { CallRegs r; r.x[2] = 12; r.x[3] = 0; r.x[4] = 2; return r; }());
    require(chosen.x0 == 9 && chosen.x1 == 8, "paragraph granularity");
    // Line breaks.
    static_cast<void>(f.id(view, "setString:", {f.str("ab")}));
    static_cast<void>(f.id(view, "setSelectedRange:", {1, 0}));
    static_cast<void>(f.id(view, "insertLineBreak:", {0}));
    const auto units = f.cf.units(f.id(view, "string"));
    require(units.size() == 3 && units[1] == 0x2028, "-insertLineBreak: puts a line separator");
    // Typing attributes colour the typed text.
    const auto red = f.id(f.cls("NSColor"), "redColor");
    const auto typing = f.cf.dictionary(std::vector<std::pair<Address, Address>>{{f.str("NSColor"), red}});
    static_cast<void>(f.id(view, "setTypingAttributes:", {typing}));
    require(f.id(f.id(view, "typingAttributes"), "objectForKey:", {f.str("NSColor")}) == red, "-typingAttributes");
    static_cast<void>(f.id(view, "setSelectedRange:", {3, 0}));
    static_cast<void>(f.id(view, "insertText:", {f.str("x")}));
    require(f.id(storage, "attribute:atIndex:effectiveRange:", {f.str("NSColor"), 3, 0}) == red, "typed text takes the typing attributes");
    // Settings kept for the view.
    static_cast<void>(f.id(view, "setInsertionPointColor:", {red}));
    static_cast<void>(f.id(view, "setEnabledTextCheckingTypes:", {4}));
    static_cast<void>(f.id(view, "setSelectedTextAttributes:", {typing}));
    require(f.id(view, "insertionPointColor") == red && f.id(view, "enabledTextCheckingTypes") == 4 &&
                f.id(f.id(view, "selectedTextAttributes"), "objectForKey:", {f.str("NSColor")}) == red, "text view settings");
    // Selected ranges (with NSValue ranges when Foundation has them).
    if (f.objc.responds(f.cls("NSValue"), f.objc.selector("valueWithRange:"))) {
        const auto first = f.id(f.cls("NSValue"), "valueWithRange:", {0, 1});
        const auto second = f.id(f.cls("NSValue"), "valueWithRange:", {2, 2});
        static_cast<void>(f.id(view, "setSelectedRanges:", {f.cf.array(std::vector<Address>{first, second})}));
        const auto ranges = f.id(view, "selectedRanges");
        require(f.integer(ranges, "count") == 2 && f.send(view, "selectedRange").x0 == 0 && f.send(view, "selectedRange").x1 == 1, "selected ranges");
    }
}

// ---- NSLayoutManager over CoreText and the TextKit long tail (frameworks wave U11) ------------
void text_layout(Fixture& f) {
    const auto rect_of = [](const CallResult& r) { return gui::Rect{{r.d(0), r.d(1)}, {r.d(2), r.d(3)}}; };
    const auto glyph_query = [&f](Address manager, std::string_view selector, std::uint64_t index, Address range = 0) {
        CallRegs r;
        r.x[2] = index;
        r.x[3] = range;
        r.x[4] = 0;
        return f.send(manager, selector, r);
    };
    // A storage in two fonts, laid out by a manager in one container without a view.
    const auto storage = f.id(f.id(f.cls("NSTextStorage"), "alloc"), "initWithString:", {f.str("Hello world\nSecond line")});
    const auto small = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 12), large = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 24);
    static_cast<void>(f.id(storage, "addAttribute:value:range:", {f.str("NSFont"), small, 0, 12}));
    static_cast<void>(f.id(storage, "addAttribute:value:range:", {f.str("NSFont"), large, 12, 11}));
    const auto manager = f.id(f.id(f.cls("NSLayoutManager"), "alloc"), "init");
    CallRegs size;
    gui::appkit::put_size(size, 0, {200, 1e7});
    const auto container = f.send(f.id(f.cls("NSTextContainer"), "alloc"), "initWithSize:", size).x0;
    static_cast<void>(f.id(manager, "addTextContainer:", {container}));
    static_cast<void>(f.id(storage, "addLayoutManager:", {manager}));
    require(f.integer(manager, "numberOfGlyphs") == 23, "a glyph per character: " + std::to_string(f.integer(manager, "numberOfGlyphs")));
    require(static_cast<std::uint32_t>(f.integer(manager, "glyphAtIndex:", {11})) == 0x00FFFFFF && f.integer(manager, "glyphAtIndex:", {0}) != 0,
            "the line separator is a control glyph, letters are glyphs");
    require(f.integer(manager, "characterIndexForGlyphAtIndex:", {5}) == 5 && f.integer(manager, "glyphIndexForCharacterAtIndex:", {12}) == 12,
            "glyph <-> character");
    const auto range = f.process.allocate_guest(16);
    const auto first = rect_of(glyph_query(manager, "lineFragmentRectForGlyphAtIndex:effectiveRange:", 0, range));
    require(first.origin.y == 0 && first.size.width == 200 && f.engine.read64(range) == 0 && f.engine.read64(range + 8) == 12,
            "the first line fragment spans the container and holds 'Hello world\\n'");
    const auto second = rect_of(glyph_query(manager, "lineFragmentRectForGlyphAtIndex:effectiveRange:", 12, range));
    const auto second_start = f.engine.read64(range);
    const auto first_used = rect_of(glyph_query(manager, "lineFragmentUsedRectForGlyphAtIndex:effectiveRange:", 0, 0));
    const auto second_used = rect_of(glyph_query(manager, "lineFragmentUsedRectForGlyphAtIndex:effectiveRange:", 12, 0));
    require(second.origin.y >= first.origin.y + first.size.height - 0.01 && second_used.size.height > first_used.size.height && second_start == 12,
            "the second line, in the larger font, is below and taller: first used h " + std::to_string(first_used.size.height) + " fragment h " +
                std::to_string(first.size.height) + ", second y " + std::to_string(second.origin.y) + " used h " + std::to_string(second_used.size.height));
    const auto used = rect_of(f.send(manager, "usedRectForTextContainer:", [&] { CallRegs r; r.x[2] = container; return r; }()));
    require(used.size.width > 20 && used.size.width < 200 && std::abs(used.size.height - (second.origin.y + second.size.height)) < 0.01,
            "the used rectangle is the text's");
    const auto location = f.send(manager, "locationForGlyphAtIndex:", [] { CallRegs r; r.x[2] = 1; return r; }());
    require(location.d(0) > 5 && location.d(1) > 0, "a glyph's location is after the padding and the first letter, on the baseline");
    const auto word = rect_of(f.send(manager, "boundingRectForGlyphRange:inTextContainer:", [&] { CallRegs r; r.x[2] = 6; r.x[3] = 5; r.x[4] = container; return r; }()));
    require(word.origin.x > location.d(0) && word.size.width > 10 && word.origin.y == 0, "the bounding rectangle of 'world'");
    CallRegs point;
    point.set_d(0, word.origin.x + 1);
    point.set_d(1, 5);
    point.x[2] = container;
    require(f.send(manager, "glyphIndexForPoint:inTextContainer:", point).x0 == 6, "the glyph under a point");
    point.x[3] = 0;
    require(f.send(manager, "characterIndexForPoint:inTextContainer:fractionOfDistanceBetweenInsertionPoints:", point).x0 == 6, "the character under a point");
    require(rect_of(f.send(manager, "extraLineFragmentRect")).size.height == 0, "no extra line fragment after text");
    static_cast<void>(f.id(storage, "replaceCharactersInRange:withString:", {23, 0, f.str("\n")}));
    const auto extra = rect_of(f.send(manager, "extraLineFragmentRect"));
    require(extra.size.height > 0 && std::abs(extra.origin.y - (second.origin.y + second.size.height)) < 0.5 && f.id(manager, "extraLineFragmentTextContainer") == container,
            "text ending in a newline has an extra line fragment below: y " + std::to_string(extra.origin.y) + " h " + std::to_string(extra.size.height) +
                " second bottom " + std::to_string(second.origin.y + second.size.height) + " glyphs " + std::to_string(f.integer(manager, "numberOfGlyphs")) +
                " unlaid " + std::to_string(f.integer(manager, "firstUnlaidCharacterIndex")));
    // Glyph arrays.
    const auto glyphs = f.process.allocate_guest(64), characters = f.process.allocate_guest(128);
    CallRegs get;
    get.x[2] = 10; get.x[3] = 4; get.x[4] = glyphs; get.x[5] = 0; get.x[6] = characters; get.x[7] = 0;
    require(f.send(manager, "getGlyphsInRange:glyphs:properties:characterIndexes:bidiLevels:", get).x0 == 4 && f.engine.read64(characters + 8) == 11 &&
                f.engine.read64(characters + 16) == 12,
            "-getGlyphsInRange:... characters");
    // Wrapping, enumeration and the line limit.
    static_cast<void>(f.send(container, "setSize:", [] { CallRegs r; gui::appkit::put_size(r, 0, {50, 1e7}); return r; }()));
    std::vector<std::pair<std::uint64_t, std::uint64_t>> fragments;
    const auto each_line = f.block("u11_lines", [&f, &fragments](CpuState& s, GuestMemory&) { fragments.emplace_back(s.x[2], s.x[3]); static_cast<void>(f); });
    static_cast<void>(f.id(manager, "enumerateLineFragmentsForGlyphRange:usingBlock:", {0, 24, each_line}));
    require(fragments.size() >= 4 && fragments.front().first == 0, "a narrow container wraps the text into more lines");
    static_cast<void>(f.id(container, "setMaximumNumberOfLines:", {1}));
    require(f.integer(manager, "firstUnlaidCharacterIndex") < 12 && f.integer(container, "maximumNumberOfLines") == 1, "a line limit leaves text unlaid");
    static_cast<void>(f.id(container, "setMaximumNumberOfLines:", {0}));
    // A second container takes the text the first cannot hold.
    static_cast<void>(f.send(container, "setSize:", [&] { CallRegs r; gui::appkit::put_size(r, 0, {200, first.size.height}); return r; }()));
    const auto overflow = f.send(f.id(f.cls("NSTextContainer"), "alloc"), "initWithSize:", size).x0;
    static_cast<void>(f.id(manager, "addTextContainer:", {overflow}));
    const auto second_range = f.send(manager, "glyphRangeForTextContainer:", [&] { CallRegs r; r.x[2] = overflow; return r; }());
    require(second_range.x0 == 12 && f.id(manager, "textContainerForGlyphAtIndex:effectiveRange:", {13, 0}) == overflow,
            "the second container continues the text");
    // Containers and the explicit stops.
    point.set_d(0, 10);
    point.set_d(1, 1);
    require((f.send(container, "containsPoint:", point).x0 & 0xff) != 0, "a point inside the container");
    bool stopped{};
    try { static_cast<void>(f.id(manager, "setTypesetter:", {0})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "custom typesetters stop explicitly");
    static_cast<void>(f.id(container, "setExclusionPaths:", {f.cf.array(std::vector<Address>{f.str("not a path")})}));
    stopped = false;
    try { static_cast<void>(f.integer(manager, "numberOfGlyphs")); } catch (const std::exception&) { stopped = true; }
    require(stopped, "exclusion paths stop explicitly");
    static_cast<void>(f.id(container, "setExclusionPaths:", {0}));

    // Drawing: a view that draws the glyphs through the manager.
    const auto drawn = f.id(f.id(f.cls("NSTextStorage"), "alloc"), "initWithString:", {f.str("MMMM")});
    static_cast<void>(f.id(drawn, "addAttribute:value:range:", {f.str("NSFont"), large, 0, 4}));
    const auto painter = f.id(f.id(f.cls("NSLayoutManager"), "alloc"), "init");
    const auto box = f.send(f.id(f.cls("NSTextContainer"), "alloc"), "initWithSize:", size).x0;
    static_cast<void>(f.id(painter, "addTextContainer:", {box}));
    static_cast<void>(f.id(drawn, "addLayoutManager:", {painter}));
    const auto canvas_class = f.subclass("U11GlyphView", "NSView");
    f.add(canvas_class, "isFlipped", [](CpuState& s, GuestMemory&) { s.x[0] = 1; }, "B@:");
    f.add(canvas_class, "drawRect:", [&f, painter](CpuState&, GuestMemory&) {
        CallRegs r;
        r.x[2] = 0;
        r.x[3] = 4;
        r.set_d(0, 10);
        r.set_d(1, 10);
        static_cast<void>(f.send(painter, "drawGlyphsForGlyphRange:atPoint:", r));
    }, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    const auto window = f.make_window({{100, 100}, {200, 80}});
    const auto canvas = f.with_rect(f.id(canvas_class, "alloc"), "initWithFrame:", {{0, 0}, {200, 80}});
    static_cast<void>(f.id(window, "setContentView:", {canvas}));
    f.show(window);
    // Pixels are y up: the flipped view's text 10 points below the top is at y 40..70.
    require(inked(f, window, {{12, 40}, {60, 30}}) > 20 && inked(f, window, {{120, 2}, {60, 25}}) == 0,
            "the glyphs are drawn at the container origin");
    static_cast<void>(f.id(window, "close"));

    // NSTextStorage's views of its text and its font / colour.
    const auto text = f.id(f.id(f.cls("NSTextStorage"), "alloc"), "initWithString:", {f.str("one two\nthree")});
    static_cast<void>(f.id(text, "addAttribute:value:range:", {f.str("NSFont"), large, 4, 3}));
    require(f.integer(f.id(text, "paragraphs"), "count") == 2 && f.integer(f.id(text, "words"), "count") == 3 &&
                f.integer(f.id(text, "attributeRuns"), "count") == 3 && f.integer(f.id(text, "characters"), "count") == 13,
            "paragraphs, words, attribute runs and characters");
    require(f.text(f.id(f.id(f.id(text, "words"), "objectAtIndex:", {1}), "string")) == "two", "the second word");
    static_cast<void>(f.id(text, "setFont:", {small}));
    const auto red = f.id(f.cls("NSColor"), "redColor");
    static_cast<void>(f.id(text, "setForegroundColor:", {red}));
    require(f.id(text, "font") == small && f.id(text, "foregroundColor") == red && f.integer(f.id(text, "attributeRuns"), "count") == 1,
            "-setFont: and -setForegroundColor: cover the text");

    // Paragraph style additions and text lists.
    const auto list = f.id(f.id(f.cls("NSTextList"), "alloc"), "initWithMarkerFormat:options:", {f.str("{decimal}."), 0});
    require(f.text(f.id(list, "markerForItemNumber:", {3})) == "3." && f.yes(list, "isOrdered") && f.integer(list, "startingItemNumber") == 1,
            "a decimal list");
    const auto roman = f.id(f.id(f.cls("NSTextList"), "alloc"), "initWithMarkerFormat:options:startingItemNumber:", {f.str("({upper-roman})"), 0, 4});
    const auto alpha = f.id(f.id(f.cls("NSTextList"), "alloc"), "initWithMarkerFormat:options:", {f.str("{lower-alpha}"), 0});
    const auto disc = f.id(f.id(f.cls("NSTextList"), "alloc"), "initWithMarkerFormat:options:", {f.str("{disc}"), 0});
    require(f.text(f.id(roman, "markerForItemNumber:", {14})) == "(XIV)" && f.integer(roman, "startingItemNumber") == 4 &&
                f.text(f.id(alpha, "markerForItemNumber:", {28})) == "ab" && f.text(f.id(disc, "markerForItemNumber:", {1})) == "\xE2\x80\xA2" &&
                !f.yes(disc, "isOrdered"),
            "roman, alphabetic and bullet markers");
    const auto paragraph = f.id(f.id(f.cls("NSMutableParagraphStyle"), "alloc"), "init");
    static_cast<void>(f.id(paragraph, "setHeaderLevel:", {2}));
    static_cast<void>(f.id(paragraph, "setTextLists:", {f.cf.array(std::vector<Address>{list})}));
    static_cast<void>(f.id(paragraph, "setUsesDefaultHyphenation:", {1}));
    const auto copy = f.id(paragraph, "copy");
    require(f.integer(copy, "headerLevel") == 2 && f.integer(f.id(copy, "textLists"), "count") == 1 && f.yes(copy, "usesDefaultHyphenation") &&
                std::abs(f.send(paragraph, "tighteningFactorForTruncation").s(0) - 0.05f) < 1e-6 && f.integer(f.id(copy, "textBlocks"), "count") == 0,
            "header level, text lists and hyphenation travel with a copy");
    stopped = false;
    try { static_cast<void>(f.id(paragraph, "setTextBlocks:", {f.cf.array(std::vector<Address>{list})})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "text blocks stop explicitly");

}

// ---- NSText / NSTextView actions, RTF, find (frameworks wave U11b) ------------------------------
void text_actions(Fixture& f) {
    const auto view = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {300, 100}});
    static_cast<void>(f.id(view, "setString:", {f.str("Hello world")}));
    const auto storage = f.id(view, "textStorage");
    const auto at = [&f, storage](std::string_view key, Address index) { return f.id(storage, "attribute:atIndex:effectiveRange:", {f.str(key), index, 0}); };
    const auto number = [&f](Address value) { return value ? f.cf.number_value(value).value_or(0) : 0.0; };
    // Paragraph alignment over the selected paragraph; the view follows its first paragraph.
    static_cast<void>(f.id(view, "setSelectedRange:", {0, 5}));
    static_cast<void>(f.id(view, "alignCenter:", {0}));
    require(f.integer(at("NSParagraphStyle", 8), "alignment") == 1 && f.integer(view, "alignment") == 1, "-alignCenter: aligns the paragraph");
    // Underline toggles; super- and subscript step the baseline level.
    static_cast<void>(f.id(view, "underline:", {0}));
    require(number(at("NSUnderline", 0)) == 1 && at("NSUnderline", 6) == 0, "-underline: underlines the selection");
    static_cast<void>(f.id(view, "underline:", {0}));
    require(at("NSUnderline", 0) == 0, "and takes it away again");
    static_cast<void>(f.id(view, "superscript:", {0}));
    require(number(at("NSSuperScript", 1)) == 1, "-superscript:");
    static_cast<void>(f.id(view, "subscript:", {0}));
    static_cast<void>(f.id(view, "subscript:", {0}));
    require(number(at("NSSuperScript", 1)) == -1, "-subscript: below the baseline");
    static_cast<void>(f.id(view, "unscript:", {0}));
    require(at("NSSuperScript", 1) == 0, "-unscript:");
    // -changeFont: and -changeColor: ask the sender.
    const auto big = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 20);
    const auto red = f.id(f.cls("NSColor"), "redColor");
    const auto sender_class = f.subclass("U11FontSender", "NSObject");
    f.add(sender_class, "convertFont:", [big](CpuState& s, GuestMemory&) { s.x[0] = big; }, "@@:@");
    f.add(sender_class, "color", [red](CpuState& s, GuestMemory&) { s.x[0] = red; }, "@@:");
    f.add(sender_class, "tag", [](CpuState& s, GuestMemory&) { s.x[0] = 2; }, "q@:");
    const auto sender = f.id(f.id(sender_class, "alloc"), "init");
    static_cast<void>(f.id(view, "changeFont:", {sender}));
    static_cast<void>(f.id(view, "changeColor:", {sender}));
    require(f.send(at("NSFont", 0), "pointSize").d(0) == 20 && at("NSColor", 4) == red && f.send(at("NSFont", 6), "pointSize").d(0) != 20,
            "-changeFont: and -changeColor: change the selection");
    // With nothing selected the typing attributes change.
    static_cast<void>(f.id(view, "setSelectedRange:", {11, 0}));
    static_cast<void>(f.id(view, "underline:", {0}));
    require(number(f.id(f.id(view, "typingAttributes"), "objectForKey:", {f.str("NSUnderline")})) == 1, "an empty selection changes the typing attributes");
    // The font pasteboard carries the selection's character formatting.
    static_cast<void>(f.id(view, "setSelectedRange:", {0, 5}));
    static_cast<void>(f.id(view, "copyFont:", {0}));
    static_cast<void>(f.id(view, "setSelectedRange:", {6, 5}));
    static_cast<void>(f.id(view, "pasteFont:", {0}));
    require(f.send(at("NSFont", 7), "pointSize").d(0) == 20 && at("NSColor", 7) != 0, "-copyFont: / -pasteFont:");
    // RTF out and back in keeps the formatting.
    const auto rtf_data = f.id(view, "RTFFromRange:", {0, 11});
    const auto bytes = f.id(rtf_data, "bytes");
    require(f.integer(rtf_data, "length") > 20 && static_cast<GuestMemory&>(f.engine).read8(bytes) == '{' && static_cast<GuestMemory&>(f.engine).read8(bytes + 1) == '\\', "-RTFFromRange: is RTF");
    static_cast<void>(f.id(view, "replaceCharactersInRange:withRTF:", {0, 11, rtf_data}));
    require(f.text(f.id(view, "string")) == "Hello world" && f.send(at("NSFont", 0), "pointSize").d(0) == 20 && at("NSColor", 0) != 0,
            "-replaceCharactersInRange:withRTF: keeps the formatting");
    // A delegate that refuses changes; -didChangeText tells it of the others.
    std::vector<std::string> told;
    const auto delegate_class = f.subclass("U11TextDelegate", "NSObject");
    bool allow = false;
    f.add(delegate_class, "textView:shouldChangeTextInRange:replacementString:", [&allow](CpuState& s, GuestMemory&) { s.x[0] = allow ? 1 : 0; }, "B@:@{_NSRange=QQ}@");
    f.add(delegate_class, "textDidChange:", [&told](CpuState&, GuestMemory&) { told.push_back("changed"); });
    const auto delegate = f.id(f.id(delegate_class, "alloc"), "init");
    static_cast<void>(f.id(view, "setDelegate:", {delegate}));
    static_cast<void>(f.id(view, "setSelectedRange:", {0, 5}));
    static_cast<void>(f.id(view, "alignRight:", {0}));
    require(f.integer(at("NSParagraphStyle", 0), "alignment") == 1 && told.empty(), "a refused change changes nothing");
    allow = true;
    static_cast<void>(f.id(view, "alignRight:", {0}));
    require(f.integer(at("NSParagraphStyle", 0), "alignment") == 2 && told.size() == 1, "an allowed change ends with -didChangeText");
    static_cast<void>(f.id(view, "setDelegate:", {0}));
    // Find: the find pasteboard's string, next match and the search string.
    const auto find_board = f.id(f.cls("NSPasteboard"), "pasteboardWithName:", {f.str("Apple CFPasteboard find")});
    static_cast<void>(f.id(find_board, "clearContents"));
    static_cast<void>(f.id(find_board, "setString:forType:", {f.str("WORLD"), f.str("public.utf8-plain-text")}));
    static_cast<void>(f.id(view, "setSelectedRange:", {0, 0}));
    static_cast<void>(f.id(view, "performFindPanelAction:", {sender}));
    auto selection = f.send(view, "selectedRange");
    require(selection.x0 == 6 && selection.x1 == 5, "the next match is selected (case-insensitive)");
    const auto finder = f.id(f.id(f.cls("NSTextFinder"), "alloc"), "init");
    static_cast<void>(f.id(finder, "setClient:", {view}));
    require(!f.yes(finder, "validateAction:", {1}) && f.yes(finder, "validateAction:", {2}) && !f.yes(finder, "validateAction:", {4}),
            "the find bar and replacing are not available, finding is");
    static_cast<void>(f.id(view, "setSelectedRange:", {0, 5}));
    static_cast<void>(f.id(finder, "performAction:", {7}));
    require(f.text(f.id(find_board, "stringForType:", {f.str("public.utf8-plain-text")})) == "Hello", "-performAction: sets the search string");
    bool stopped{};
    try { static_cast<void>(f.id(finder, "performAction:", {1})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "showing the find bar stops explicitly");
    // Pasteboard types, user-change ranges.
    require(f.integer(f.id(view, "readablePasteboardTypes"), "count") == 2, "a rich text view reads RTF and plain text");
    static_cast<void>(f.id(view, "setEditable:", {0}));
    require(f.send(view, "rangeForUserTextChange").x0 == static_cast<Address>(INT64_MAX) && f.integer(f.id(view, "acceptableDragTypes"), "count") == 0,
            "a read-only view takes no user changes or drops");
    static_cast<void>(f.id(view, "setEditable:", {1}));
    // Class methods.
    const auto scroll = f.id(f.cls("NSTextView"), "scrollableTextView");
    require(f.id(f.id(scroll, "documentView"), "class") == f.cls("NSTextView") && f.yes(f.id(f.cls("NSTextView"), "fieldEditor"), "isFieldEditor") &&
                f.id(f.id(f.cls("NSTextView"), "textViewUsingTextLayoutManager:", {0}), "textLayoutManager") == 0,
            "+scrollableTextView, +fieldEditor, a TextKit 1 view");
    // Explicit stops.
    for (const auto& [selector, argument] : {std::pair{"setLayoutOrientation:", Address{1}}, std::pair{"orderFrontTablePanel:", Address{0}},
                                             std::pair{"showGuessPanel:", Address{0}}}) {
        stopped = false;
        try { static_cast<void>(f.id(view, selector, {argument})); } catch (const std::exception&) { stopped = true; }
        require(stopped, std::string(selector) + " stops explicitly");
    }
    stopped = false;
    try { static_cast<void>(f.id(f.cls("NSTextView"), "textViewUsingTextLayoutManager:", {1})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "TextKit 2 text views stop explicitly");
}

// ---- Fonts, the font manager, text fields (frameworks wave U11c) --------------------------------
void fonts_and_fields(Fixture& f) {
    const auto font = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 20);
    // A glyph of the font: the layout of "A".
    const auto storage = f.id(f.id(f.cls("NSTextStorage"), "alloc"), "initWithString:", {f.str("A")});
    static_cast<void>(f.id(storage, "addAttribute:value:range:", {f.str("NSFont"), font, 0, 1}));
    const auto manager = f.id(f.id(f.cls("NSLayoutManager"), "alloc"), "init");
    CallRegs size;
    gui::appkit::put_size(size, 0, {200, 100});
    static_cast<void>(f.id(manager, "addTextContainer:", {f.send(f.id(f.cls("NSTextContainer"), "alloc"), "initWithSize:", size).x0}));
    static_cast<void>(f.id(storage, "addLayoutManager:", {manager}));
    const auto glyph = f.integer(manager, "CGGlyphAtIndex:", {0}) & 0xffff;
    require(glyph != 0, "a glyph for A");
    const auto advance = f.send(font, "advancementForCGGlyph:", [glyph] { CallRegs r; r.x[2] = static_cast<Address>(glyph); return r; }()).d(0);
    const auto glyphs = f.process.allocate_guest(8), advances = f.process.allocate_guest(16);
    static_cast<GuestMemory&>(f.engine).write8(glyphs, static_cast<std::uint8_t>(glyph & 0xff));
    static_cast<GuestMemory&>(f.engine).write8(glyphs + 1, static_cast<std::uint8_t>(glyph >> 8));
    static_cast<void>(f.id(font, "getAdvancements:forCGGlyphs:count:", {advances, glyphs, 1}));
    const auto bounds = f.send(font, "boundingRectForCGGlyph:", [glyph] { CallRegs r; r.x[2] = static_cast<Address>(glyph); return r; }());
    require(advance > 5 && std::bit_cast<double>(f.engine.read64(advances)) == advance && bounds.d(3) > 5, "CGGlyph advances and bounds");
    // The covered character set needs Foundation's NSCharacterSet (this fixture has none: an explicit stop).
    if (f.objc.find_class("NSCharacterSet")) {
        const auto covered = f.id(font, "coveredCharacterSet");
        require(covered && f.yes(covered, "characterIsMember:", {u'A'}), "the covered character set");
    } else {
        bool missing{};
        try { static_cast<void>(f.id(font, "coveredCharacterSet")); } catch (const std::exception&) { missing = true; }
        require(missing, "the covered character set stops without NSCharacterSet");
    }
    const auto matrix = f.id(font, "matrix");
    require(std::bit_cast<double>(f.engine.read64(matrix)) == 20 && std::bit_cast<double>(f.engine.read64(matrix + 24)) == 20 &&
                std::bit_cast<double>(f.engine.read64(matrix + 8)) == 0,
            "the font matrix holds the size");
    const auto values = f.process.allocate_guest(48);
    for (std::size_t i = 0; i < 6; ++i) f.engine.write64(values + i * 8, std::bit_cast<std::uint64_t>(i == 0 || i == 3 ? 30.0 : 0.0));
    const auto name = f.id(font, "fontName");
    const auto scaled = f.id(f.cls("NSFont"), "fontWithName:matrix:", {name, values});
    const auto identity = f.id(f.cls("NSFont"), "fontWithName:matrix:", {name, f.process.resolve("/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit", "_NSFontIdentityMatrix")->address});
    require(f.send(scaled, "pointSize").d(0) == 30 && f.send(identity, "pointSize").d(0) == 12, "+fontWithName:matrix:");
    static_cast<void>(f.id(f.cls("NSFont"), "setUserFont:", {font}));
    require(f.send(f.with_double(f.cls("NSFont"), "userFontOfSize:", 15), "pointSize").d(0) == 15 &&
                f.text(f.id(f.with_double(f.cls("NSFont"), "userFontOfSize:", 0), "familyName")) == f.text(f.id(font, "familyName")),
            "+setUserFont:");
    static_cast<void>(f.id(f.cls("NSFont"), "setUserFont:", {0}));
    bool stopped{};
    try {
        CallRegs r;
        r.set_d(0, 12); r.set_d(1, 0); r.set_d(2, 0.2);
        static_cast<void>(f.send(f.cls("NSFont"), "systemFontOfSize:weight:width:", r));
    } catch (const std::exception&) { stopped = true; }
    require(stopped, "system font widths stop explicitly");

    // Font descriptors.
    const auto descriptor = f.id(font, "fontDescriptor");
    const auto by_family = f.id(descriptor, "fontDescriptorWithFamily:", {f.id(font, "familyName")});
    const auto from_family = f.send(f.cls("NSFont"), "fontWithDescriptor:size:", [by_family] { CallRegs r; r.x[2] = by_family; r.set_d(0, 14); return r; }()).x0;
    require(f.text(f.id(from_family, "familyName")) == f.text(f.id(font, "familyName")) && f.send(from_family, "pointSize").d(0) == 14,
            "a descriptor by family");
    const auto keys = f.id(f.cls("NSSet"), "setWithObject:", {f.str("NSFontFamilyAttribute")});
    require(f.integer(f.id(by_family, "matchingFontDescriptorsWithMandatoryKeys:", {keys}), "count") >= 1 &&
                f.id(by_family, "matchingFontDescriptorWithMandatoryKeys:", {keys}) != 0 && !f.yes(descriptor, "requiresFontAssetRequest"),
            "matching descriptors");
    require(f.id(descriptor, "fontDescriptorWithDesign:", {f.str("NSCTFontUIFontDesignRounded")}) == 0 &&
                f.id(descriptor, "fontDescriptorWithDesign:", {f.str("NSCTFontUIFontDesignMonospaced")}) != 0 && f.id(descriptor, "matrix") == 0,
            "system designs");

    // The font manager: Font menu actions convert the target's fonts.
    const auto fonts = f.id(f.cls("NSFontManager"), "sharedFontManager");
    const auto small = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 12);
    Address converted{};
    const auto target_class = f.subclass("U11FontTarget", "NSObject");
    f.add(target_class, "changeFont:", [&f, &converted, small](CpuState& s, GuestMemory&) { converted = f.id(s.x[2], "convertFont:", {small}); });
    const auto target = f.id(f.id(target_class, "alloc"), "init");
    static_cast<void>(f.id(fonts, "setTarget:", {target}));
    const auto sender_class = f.subclass("U11TagSender", "NSObject");
    Address tag_value = 3;
    f.add(sender_class, "tag", [&tag_value](CpuState& s, GuestMemory&) { s.x[0] = tag_value; }, "q@:");
    const auto sender = f.id(f.id(sender_class, "alloc"), "init");
    static_cast<void>(f.id(fonts, "modifyFont:", {sender}));
    require(converted && f.send(converted, "pointSize").d(0) == 13 && f.integer(fonts, "currentFontAction") == 3, "Bigger converts to the next size");
    tag_value = 2;
    static_cast<void>(f.id(fonts, "addFontTrait:", {sender}));
    require(converted && (f.integer(fonts, "traitsOfFont:", {converted}) & 2) != 0 && f.yes(fonts, "fontNamed:hasTraits:", {f.id(converted, "fontName"), 2}),
            "Bold converts to the bold face");
    const auto attributes = f.cf.dictionary(std::vector<std::pair<Address, Address>>{{f.str("NSFont"), small}});
    require((f.integer(fonts, "traitsOfFont:", {f.id(f.id(fonts, "convertAttributes:", {attributes}), "objectForKey:", {f.str("NSFont")})}) & 2) != 0,
            "-convertAttributes: converts the font");
    static_cast<void>(f.id(fonts, "setTarget:", {0}));
    require(f.text(f.id(fonts, "localizedNameForFamily:face:", {f.str("Helvetica"), f.str("Bold")})) == "Helvetica Bold" &&
                f.integer(f.id(fonts, "collectionNames"), "count") == 0,
            "family names and collections");
    const auto menu = f.id(fonts, "fontMenu:", {1});
    require(menu && f.id(fonts, "fontMenu:", {0}) == menu && f.integer(menu, "numberOfItems") == 7, "the Font menu");
    // The font panel: ordered front, it shows a font; only the choices made in it convert fonts.
    static_cast<void>(f.id(fonts, "orderFrontFontPanel:", {0}));
    const auto font_panel = f.id(fonts, "fontPanel:", {0});
    require(font_panel && f.yes(f.cls("NSFontPanel"), "sharedFontPanelExists") && f.yes(font_panel, "isVisible"), "the font panel is shown");
    static_cast<void>(f.id(font_panel, "setPanelFont:isMultiple:", {small, 0}));
    require(f.id(font_panel, "panelConvertFont:", {small}) == small, "with no choice the font is unchanged");
    const auto size_sender = f.with_rect(f.id(f.cls("NSTextField"), "alloc"), "initWithFrame:", {{0, 0}, {40, 20}});
    static_cast<void>(f.with_double(size_sender, "setDoubleValue:", 24));
    static_cast<void>(f.id(font_panel, "_alchemySizeChosen:", {size_sender}));
    const auto resized = f.id(font_panel, "panelConvertFont:", {small});
    require(resized && f.send(resized, "pointSize").d(0) == 24 && f.text(f.id(resized, "familyName")) == f.text(f.id(small, "familyName")),
            "a size chosen in the panel converts the size only");
    static_cast<void>(f.id(font_panel, "orderOut:", {0}));
    stopped = false;
    try { static_cast<void>(f.id(fonts, "orderFrontStylesPanel:", {0})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "the styles panel stops explicitly");

    // Text fields and their cells.
    const auto field = f.with_rect(f.id(f.cls("NSTextField"), "alloc"), "initWithFrame:", {{0, 0}, {100, 22}});
    static_cast<void>(f.id(field, "setAllowsDefaultTighteningForTruncation:", {1}));
    static_cast<void>(f.id(field, "setContentType:", {f.str("username")}));
    static_cast<void>(f.id(field, "setLineBreakStrategy:", {1}));
    const auto placeholder = f.id(f.id(f.cls("NSAttributedString"), "alloc"), "initWithString:", {f.str("Name")});
    static_cast<void>(f.id(field, "setPlaceholderAttributedString:", {placeholder}));
    require(f.yes(field, "allowsDefaultTighteningForTruncation") && f.text(f.id(field, "contentType")) == "username" && f.integer(field, "lineBreakStrategy") == 1 &&
                f.text(f.id(field, "placeholderString")) == "Name" && f.text(f.id(f.id(field, "placeholderAttributedString"), "string")) == "Name" &&
                f.yes(field, "allowsWritingTools"),
            "text field settings and the attributed placeholder");
    const auto editor = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {100, 22}});
    static_cast<void>(f.id(f.id(field, "cell"), "setFont:", {font}));
    require(f.id(f.id(field, "cell"), "setUpFieldEditorAttributes:", {editor}) == editor && f.send(f.id(editor, "font"), "pointSize").d(0) == 20,
            "-setUpFieldEditorAttributes:");
    // Input sources: the one current layout.
    const auto context = f.id(f.id(f.cls("NSTextInputContext"), "alloc"), "initWithClient:", {editor});
    const auto source = f.id(context, "selectedKeyboardInputSource");
    require(f.id(f.cls("NSTextInputContext"), "localizedNameForInputSource:", {source}) != 0 &&
                f.id(f.cls("NSTextInputContext"), "localizedNameForInputSource:", {f.str("com.example.none")}) == 0,
            "the current input source's name");
}

// ---- NSTextTab and paragraph styles -----------------------------------------------------------
void text_tabs(Fixture& f) {
    const auto tab_class = f.cls("NSTextTab");
    CallRegs centered;
    centered.x[2] = 1;   // NSTextAlignmentCenter
    centered.set_d(0, 100);
    centered.x[3] = f.cf.dictionary(std::vector<std::pair<Address, Address>>{});
    const auto center = f.send(f.id(tab_class, "alloc"), "initWithTextAlignment:location:options:", centered).x0;
    require(f.integer(center, "alignment") == 1 && f.send(center, "location").d(0) == 100 && f.integer(center, "tabStopType") == 2, "a centre tab");
    const auto left = f.with_double(f.id(tab_class, "alloc"), "initWithType:location:", 200, {0});
    require(f.integer(left, "alignment") == 0 && f.integer(left, "tabStopType") == 0, "a left tab");
    const auto style = f.id(f.id(f.cls("NSMutableParagraphStyle"), "alloc"), "init");
    auto stops = f.id(style, "tabStops");
    require(f.integer(stops, "count") == 12 && f.send(f.id(stops, "objectAtIndex:", {0}), "location").d(0) == 28, "AppKit's default tab stops");
    static_cast<void>(f.id(style, "setTabStops:", {f.cf.array(std::vector<Address>{left, center})}));
    stops = f.id(style, "tabStops");
    require(f.integer(stops, "count") == 2 && f.send(f.id(stops, "objectAtIndex:", {0}), "location").d(0) == 100, "tab stops sorted by location");
    const auto copy = f.id(style, "copy");
    require(f.yes(copy, "isEqual:", {style}) && f.integer(f.id(copy, "tabStops"), "count") == 2, "a copied style keeps its tabs");
    static_cast<void>(f.id(style, "removeTabStop:", {center}));
    require(f.integer(f.id(style, "tabStops"), "count") == 1 && !f.yes(copy, "isEqual:", {style}), "-removeTabStop:");
    static_cast<void>(f.id(style, "addTabStop:", {center}));
    require(f.send(f.id(f.id(style, "tabStops"), "objectAtIndex:", {0}), "location").d(0) == 100, "-addTabStop: keeps the order");
    require(f.yes(center, "isEqual:", {f.id(center, "copy")}), "tab equality");
}

// ---- tables and outlines -------------------------------------------------------------------------
void tables(Fixture& f) {
    journal.clear();
    static std::int64_t rows = 5;
    const auto source_class = f.subclass("TestG3TableSource", "NSObject");
    f.add(source_class, "numberOfRowsInTableView:", [](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(rows); }, "q@:@");
    f.add(source_class, "tableView:viewForTableColumn:row:", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(f.cls("NSTextField"), "labelWithString:", {f.str("row " + std::to_string(s.x[4]))});
    }, "@@:@@q");
    f.add(source_class, "tableView:didAddRowView:forRow:", [](CpuState& s, GuestMemory&) { journal.push_back("added:" + std::to_string(s.x[4])); }, "v@:@@q");
    const auto source = f.id(f.id(source_class, "alloc"), "init");
    const auto table = f.with_rect(f.id(f.cls("NSTableView"), "alloc"), "initWithFrame:", {{0, 0}, {200, 120}});
    const auto column = f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("c")});
    static_cast<void>(f.with_double(column, "setWidth:", 200));
    static_cast<void>(f.id(table, "addTableColumn:", {column}));
    static_cast<void>(f.id(table, "setDataSource:", {source}));
    static_cast<void>(f.id(table, "setDelegate:", {source}));
    const auto window = f.make_window({{0, 0}, {200, 120}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {table}));
    static_cast<void>(f.id(table, "reloadData"));
    f.show(window);
    const auto row_view = f.id(table, "rowViewAtRow:makeIfNecessary:", {2, 0});
    require(row_view && f.id(row_view, "class") == f.cls("NSTableRowView") && log_has("added:2"), "row views: " + joined());
    const auto visible_rows = [&](double y, double height) {
        CallRegs rect;
        rect.set_d(0, 0);
        rect.set_d(1, y);
        rect.set_d(2, 20);
        rect.set_d(3, height);
        return f.send(table, "rowsInRect:", rect);
    };
    const auto partial = visible_rows(37.875, 0.25);
    const auto clipped = visible_rows(-8, 27);
    require(partial.x0 == 1 && partial.x1 == 2 && clipped.x0 == 0 && clipped.x1 == 1,
            "row intersection includes fractional overlaps but excludes a touching edge");
    require(visible_rows(10, 0).x1 == 0 && visible_rows(95, 10).x1 == 0, "empty and out-of-table rectangles");
    CallRegs missing;
    missing.x[2] = 5;
    require(f.send(table, "rectOfRow:", missing).d(3) == 0, "a missing row has no height");
    const auto cell = f.id(table, "viewAtColumn:row:makeIfNecessary:", {0, 2, 0});
    require(cell && f.id(cell, "superview") == row_view && f.integer(table, "rowForView:", {cell}) == 2 && f.integer(table, "rowForView:", {row_view}) == 2,
            "cell views live in their row views");
    static std::vector<std::pair<Address, std::int64_t>> enumerated;
    enumerated.clear();
    const auto block = f.block("test_g3_row_views", [](CpuState& s, GuestMemory&) { enumerated.emplace_back(s.x[1], static_cast<std::int64_t>(s.x[2])); });
    static_cast<void>(f.id(table, "enumerateAvailableRowViewsUsingBlock:", {block}));
    require(enumerated.size() == 5 && enumerated[2].first == row_view && enumerated[2].second == 2, "row view enumeration");
    // Selection reaches the row views; moved rows keep it.
    static_cast<void>(f.id(table, "selectRowIndexes:byExtendingSelection:", {f.id(f.cls("NSIndexSet"), "indexSetWithIndex:", {2}), 0}));
    require(f.yes(f.id(table, "rowViewAtRow:makeIfNecessary:", {2, 0}), "isSelected"), "a selected row view");
    static_cast<void>(f.id(table, "moveRowAtIndex:toIndex:", {2, 4}));
    require(f.integer(table, "selectedRow") == 4 && f.yes(f.id(table, "rowViewAtRow:makeIfNecessary:", {4, 0}), "isSelected"), "the selection moves with its row");
    static_cast<void>(f.id(table, "setDropRow:dropOperation:", {1, 0}));
    require(f.yes(f.id(table, "rowViewAtRow:makeIfNecessary:", {1, 0}), "isTargetForDropOperation"), "the drop target row");
    require(f.integer(table, "editedColumn") == -1 && f.integer(table, "editedRow") == -1, "no cell is edited");
    require(f.integer(f.id(table, "accessibilityVisibleRows"), "count") == 5 && f.integer(f.id(table, "accessibilityVisibleColumns"), "count") == 1 &&
                f.integer(f.id(table, "accessibilitySelectedCells"), "count") == 1, "table accessibility");
    // The selected row draws (the row view's selection) in the selection colour.
    static_cast<void>(f.id(window, "makeFirstResponder:", {table}));
    const auto table_frame = f.send(table, "frame");
    const auto selected = f.pixel(window, 190, table_frame.d(1) + table_frame.d(3) - (4 * 19 + 9));
    require(selected[0] > 180 && selected[2] < 140, "the selected row's colour: " + bgra_text(selected));
    const auto second = f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("second")});
    static_cast<void>(f.id(table, "addTableColumn:", {second}));
    static_cast<void>(f.id(column, "setHidden:", {1}));
    const auto sparse = f.id(table, "rowViewAtRow:makeIfNecessary:", {1, 0});
    const auto visible_cell = f.id(table, "viewAtColumn:row:makeIfNecessary:", {1, 1, 0});
    require(visible_cell && !f.id(sparse, "viewAtColumn:", {0}) && f.id(sparse, "viewAtColumn:", {1}) == visible_cell,
            "a hidden first column does not shift the row view's cell indexes");
    static_cast<void>(f.id(sparse, "retain"));
    static_cast<void>(f.id(table, "setDelegate:", {0}));
    static_cast<void>(f.id(table, "reloadData"));
    require(!f.id(sparse, "viewAtColumn:", {1}) && f.integer(table, "rowForView:", {sparse}) == -1,
            "a removed row view cannot address replacement cells");
    static_cast<void>(f.id(sparse, "release"));
    static_cast<void>(f.id(window, "close"));

    // NSOutlineView: item-level updates keep the selected items.
    static std::vector<Address> roots, children;
    roots = {f.str("A"), f.str("B")};
    children = {f.str("a1"), f.str("a2")};
    const auto outline_source = f.subclass("TestG3OutlineSource", "NSObject");
    f.add(outline_source, "outlineView:numberOfChildrenOfItem:", [](CpuState& s, GuestMemory&) {
        s.x[0] = s.x[3] == 0 ? roots.size() : s.x[3] == roots[0] ? children.size() : 0;
    }, "q@:@@");
    f.add(outline_source, "outlineView:child:ofItem:", [](CpuState& s, GuestMemory&) {
        s.x[0] = s.x[4] == 0 ? roots[s.x[3]] : children[s.x[3]];
    }, "@@:@q@");
    f.add(outline_source, "outlineView:isItemExpandable:", [](CpuState& s, GuestMemory&) { s.x[0] = s.x[3] == roots[0]; }, "B@:@@");
    f.add(outline_source, "outlineView:objectValueForTableColumn:byItem:", [](CpuState& s, GuestMemory&) { s.x[0] = s.x[4]; }, "@@:@@@");
    const auto tree = f.with_rect(f.id(f.cls("NSOutlineView"), "alloc"), "initWithFrame:", {{0, 0}, {200, 120}});
    static_cast<void>(f.id(tree, "addTableColumn:", {f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("t")})}));
    static_cast<void>(f.id(tree, "setDataSource:", {f.id(f.id(outline_source, "alloc"), "init")}));
    static_cast<void>(f.id(tree, "reloadData"));
    static_cast<void>(f.id(tree, "expandItem:", {roots[0]}));
    require(f.integer(tree, "numberOfChildrenOfItem:", {0}) == 2 && f.integer(tree, "childIndexForItem:", {children[1]}) == 1 &&
                f.id(tree, "child:ofItem:", {1, roots[0]}) == children[1], "outline children");
    static_cast<void>(f.id(tree, "selectRowIndexes:byExtendingSelection:", {f.id(f.cls("NSIndexSet"), "indexSetWithIndex:", {3}), 0}));
    require(f.id(tree, "itemAtRow:", {3}) == roots[1], "B is row 3");
    children.push_back(f.str("a3"));
    static_cast<void>(f.id(tree, "insertItemsAtIndexes:inParent:withAnimation:", {f.id(f.cls("NSIndexSet"), "indexSetWithIndex:", {2}), roots[0], 0}));
    require(f.integer(tree, "selectedRow") == 4 && f.id(tree, "itemAtRow:", {4}) == roots[1], "the selected item stays selected after an insert");
}

// ---- NSCollectionView ----------------------------------------------------------------------------
void collection_views(Fixture& f) {
    journal.clear();
    const auto item_class = f.subclass("TestG3CollectionItem", "NSCollectionViewItem");
    f.add(item_class, "loadView", [&f](CpuState& s, GuestMemory&) {
        const auto made = f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}});
        static_cast<void>(f.id(s.x[0], "setView:", {made}));
    }, "v@:");
    const auto source_class = f.subclass("TestG3CollectionSource", "NSObject");
    f.add(source_class, "collectionView:numberOfItemsInSection:", [](CpuState& s, GuestMemory&) { s.x[0] = 7; }, "q@:@q");
    f.add(source_class, "collectionView:itemForRepresentedObjectAtIndexPath:", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(s.x[2], "makeItemWithIdentifier:forIndexPath:", {f.str("cell"), s.x[3]});
    }, "@@:@@");
    f.add(source_class, "collectionView:didSelectItemsAtIndexPaths:", [&f](CpuState& s, GuestMemory&) {
        journal.push_back("selected:" + std::to_string(f.id(s.x[3], "count")));
    }, "v@:@@");
    const auto source = f.id(f.id(source_class, "alloc"), "init");
    const auto layout = f.id(f.id(f.cls("NSCollectionViewFlowLayout"), "alloc"), "init");
    CallRegs item_size;
    gui::appkit::put_size(item_size, 0, {100, 80});
    static_cast<void>(f.send(layout, "setItemSize:", item_size));
    static_cast<void>(f.with_double(layout, "setMinimumInteritemSpacing:", 10));
    static_cast<void>(f.with_double(layout, "setMinimumLineSpacing:", 12));
    CallRegs insets;
    for (unsigned i = 0; i < 4; ++i) insets.set_d(i, 20);
    static_cast<void>(f.send(layout, "setSectionInset:", insets));
    const auto view = f.with_rect(f.id(f.cls("NSCollectionView"), "alloc"), "initWithFrame:", {{0, 0}, {470, 300}});
    static_cast<void>(f.id(view, "setCollectionViewLayout:", {layout}));
    static_cast<void>(f.id(view, "registerClass:forItemWithIdentifier:", {item_class, f.str("cell")}));
    static_cast<void>(f.id(view, "setDataSource:", {source}));
    static_cast<void>(f.id(view, "setDelegate:", {source}));
    static_cast<void>(f.id(view, "setSelectable:", {1}));
    const auto window = f.make_window({{0, 0}, {470, 300}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {view}));
    static_cast<void>(f.id(view, "reloadData"));
    require(f.integer(view, "numberOfItemsInSection:", {0}) == 7, "item count");
    const auto frame_of = [&](Address index) { return f.send(view, "frameForItemAtIndex:", [&] { CallRegs r; r.x[2] = index; return r; }()); };
    require(frame_of(3).d(0) == 350 && frame_of(3).d(1) == 20 && frame_of(4).d(0) == 20 && frame_of(4).d(1) == 112 && frame_of(4).d(2) == 100,
            "flow layout frames");
    CallRegs point;
    gui::appkit::put_point(point, 0, {25, 25});
    const auto path = f.send(view, "indexPathForItemAtPoint:", point).x0;
    require(path && f.id(path, "item") == 0 && f.id(path, "section") == 0, "-indexPathForItemAtPoint:");
    f.show(window);
    // A click on item 5 (second row, second column) selects it.
    const auto view_frame = f.send(view, "frame");
    const auto height = view_frame.d(3);
    f.click(window, {view_frame.d(0) + 180, view_frame.d(1) + height - 152});
    const auto selection = f.id(view, "selectionIndexPaths");
    require(f.integer(selection, "count") == 1 && f.id(f.id(selection, "anyObject"), "item") == 5 && log_has("selected:1"), "click selection: " + joined());
    require(f.yes(f.id(view, "itemAtIndex:", {5}), "isSelected"), "the item knows it is selected");
    f.key(window, 0x7c, "");
    require(f.id(f.id(f.id(view, "selectionIndexPaths"), "anyObject"), "item") == 6 && !f.yes(f.id(view, "itemAtIndex:", {5}), "isSelected"),
            "the right arrow moves the selection");
    // A grid layout (the frameworks wave, U15c): at most three columns of at
    // least 100, widened to share the row; one row, so items 3-6 are hidden.
    const auto grid = f.id(f.id(f.cls("NSCollectionViewGridLayout"), "alloc"), "init");
    CallRegs minimum;
    gui::appkit::put_size(minimum, 0, {100, 50});
    static_cast<void>(f.send(grid, "setMinimumItemSize:", minimum));
    static_cast<void>(f.id(grid, "setMaximumNumberOfColumns:", {3}));
    static_cast<void>(f.id(grid, "setMaximumNumberOfRows:", {1}));
    static_cast<void>(f.with_double(grid, "setMinimumInteritemSpacing:", 10));
    static_cast<void>(f.id(view, "setCollectionViewLayout:", {grid}));
    require(frame_of(1).d(0) == 160 && frame_of(1).d(2) == 150 && frame_of(1).d(3) == 50, "grid layout frames: " + std::to_string(frame_of(1).d(0)));
    require(f.yes(f.id(f.id(view, "itemAtIndex:", {4}), "view"), "isHidden") && !f.yes(f.id(f.id(view, "itemAtIndex:", {2}), "view"), "isHidden"),
            "items past the row limit are hidden");
    static_cast<void>(f.id(window, "close"));
}

// ---- diffable data sources and sectioned collection views (the frameworks wave, U27a) -----------
void diffable_sources(Fixture& f) {
    const auto strings = [&f](std::initializer_list<const char*> values) {
        std::vector<Address> made;
        for (const auto* value : values) made.push_back(f.str(value));
        return f.cf.array(made);
    };
    const auto texts = [&f](Address array) {
        std::string out;
        for (const auto item : f.cf.array_values(array)) out += (out.empty() ? "" : ",") + f.text(item);
        return out;
    };
    // Snapshots.
    const auto snapshot = f.id(f.id(f.cls("NSDiffableDataSourceSnapshot"), "alloc"), "init");
    static_cast<void>(f.id(snapshot, "appendSectionsWithIdentifiers:", {strings({"A", "B"})}));
    static_cast<void>(f.id(snapshot, "appendItemsWithIdentifiers:intoSectionWithIdentifier:", {strings({"a1", "a2"}), f.str("A")}));
    static_cast<void>(f.id(snapshot, "appendItemsWithIdentifiers:", {strings({"b1"})}));
    static_cast<void>(f.id(snapshot, "insertItemsWithIdentifiers:beforeItemWithIdentifier:", {strings({"a0"}), f.str("a1")}));
    require(f.integer(snapshot, "numberOfItems") == 4 && f.integer(snapshot, "numberOfSections") == 2 &&
                f.integer(snapshot, "indexOfItemIdentifier:", {f.str("b1")}) == 3 &&
                f.text(f.id(snapshot, "sectionIdentifierForSectionContainingItemIdentifier:", {f.str("a2")})) == "A" &&
                f.integer(snapshot, "numberOfItemsInSection:", {f.str("B")}) == 1,
            "a snapshot's sections and items");
    static_cast<void>(f.id(snapshot, "moveItemWithIdentifier:afterItemWithIdentifier:", {f.str("b1"), f.str("a2")}));
    static_cast<void>(f.id(snapshot, "deleteItemsWithIdentifiers:", {strings({"a1"})}));
    require(texts(f.id(snapshot, "itemIdentifiers")) == "a0,a2,b1" && f.integer(snapshot, "numberOfItemsInSection:", {f.str("B")}) == 0,
            "moves and deletes: " + texts(f.id(snapshot, "itemIdentifiers")));
    const auto copy = f.id(snapshot, "copy");
    static_cast<void>(f.id(copy, "deleteAllItems"));
    require(f.integer(copy, "numberOfSections") == 0 && f.integer(snapshot, "numberOfItems") == 3, "copies are independent");

    // A collection view over a diffable data source: two sections, laid out one after the other.
    static std::vector<std::string> provided;
    provided.clear();
    const auto item_class = f.subclass("TestU27CollectionItem", "NSCollectionViewItem");
    f.add(item_class, "loadView", [&f](CpuState& s, GuestMemory&) {
        static_cast<void>(f.id(s.x[0], "setView:", {f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}})}));
    }, "v@:");
    const auto layout = f.id(f.id(f.cls("NSCollectionViewFlowLayout"), "alloc"), "init");
    CallRegs item_size;
    gui::appkit::put_size(item_size, 0, {100, 50});
    static_cast<void>(f.send(layout, "setItemSize:", item_size));
    const auto view = f.with_rect(f.id(f.cls("NSCollectionView"), "alloc"), "initWithFrame:", {{0, 0}, {470, 300}});
    static_cast<void>(f.id(view, "setCollectionViewLayout:", {layout}));
    static_cast<void>(f.id(view, "registerClass:forItemWithIdentifier:", {item_class, f.str("cell")}));
    const auto provider = f.block("u27_item_provider", [&f](CpuState& s, GuestMemory&) {
        provided.push_back(f.text(s.x[3]));
        s.x[0] = f.id(s.x[1], "makeItemWithIdentifier:forIndexPath:", {f.str("cell"), s.x[2]});
    });
    const auto source = f.id(f.id(f.cls("NSCollectionViewDiffableDataSource"), "alloc"), "initWithCollectionView:itemProvider:", {view, provider});
    require(f.id(view, "dataSource") == source, "the diffable data source is the collection view's data source");
    const auto shown = f.id(f.id(f.cls("NSDiffableDataSourceSnapshot"), "alloc"), "init");
    static_cast<void>(f.id(shown, "appendSectionsWithIdentifiers:", {strings({"S1", "S2"})}));
    static_cast<void>(f.id(shown, "appendItemsWithIdentifiers:intoSectionWithIdentifier:", {strings({"x1", "x2", "x3"}), f.str("S1")}));
    static_cast<void>(f.id(shown, "appendItemsWithIdentifiers:intoSectionWithIdentifier:", {strings({"y1"}), f.str("S2")}));
    static_cast<void>(f.id(source, "applySnapshot:animatingDifferences:", {shown, 1}));
    require(f.integer(view, "numberOfSections") == 2 && f.integer(view, "numberOfItemsInSection:", {1}) == 1 && provided.size() == 4 && provided[3] == "y1",
            "applying a snapshot loads its sections and items");
    const auto path = [&f](Address item, Address section) { return f.id(f.cls("NSIndexPath"), "indexPathForItem:inSection:", {item, section}); };
    const auto second = f.id(f.id(view, "itemAtIndexPath:", {path(0, 1)}), "view");
    const auto frame = f.send(second, "frame");
    require(frame.d(1) >= 50 && frame.d(0) == 0, "the second section lies below the first: y " + std::to_string(frame.d(1)));
    require(f.text(f.id(source, "itemIdentifierForIndexPath:", {path(0, 1)})) == "y1" &&
                f.integer(f.id(source, "indexPathForItemIdentifier:", {f.str("x3")}), "item") == 2,
            "identifiers and index paths");
    require(f.integer(f.id(source, "snapshot"), "numberOfItems") == 4, "-snapshot copies the applied one");

    // Same snapshot, now in columns. Distinct insets and reference sizes
    // expose mixing up the scrolling axis with the axis along each line.
    CallRegs dimensions;
    gui::appkit::put_size(dimensions, 0, {13, 23});
    static_cast<void>(f.send(layout, "setHeaderReferenceSize:", dimensions));
    gui::appkit::put_size(dimensions, 0, {17, 27});
    static_cast<void>(f.send(layout, "setFooterReferenceSize:", dimensions));
    CallRegs margins;
    margins.set_d(0, 3); margins.set_d(1, 5); margins.set_d(2, 7); margins.set_d(3, 9);
    static_cast<void>(f.send(layout, "setSectionInset:", margins));
    static_cast<void>(f.id(layout, "setScrollDirection:", {1}));
    require(f.integer(layout, "scrollDirection") == 1 && f.send(layout, "headerReferenceSize").d(0) == 13 &&
            f.send(layout, "headerReferenceSize").d(1) == 23, "horizontal flow retains both reference dimensions");
    gui::appkit::put_size(dimensions, 0, {200, 120});
    static_cast<void>(f.send(view, "setFrameSize:", dimensions));
    const auto item_frame = [&](Address i) {
        return f.send(f.id(layout, "layoutAttributesForItemAtIndexPath:", {path(i, 0)}), "frame");
    };
    const auto lower = item_frame(1), next_column = item_frame(2);
    require(lower.d(0) == 18 && lower.d(1) == 63 && lower.d(2) == 100 && lower.d(3) == 50 &&
            next_column.d(0) == 128 && next_column.d(1) == 3, "horizontal flow wraps into a second column");
    const auto header = f.id(layout, "layoutAttributesForSupplementaryViewOfKind:atIndexPath:",
                             {f.str("UICollectionElementKindSectionHeader"), path(0, 1)});
    const auto header_frame = f.send(header, "frame");
    require(header_frame.d(0) == 254 && header_frame.d(1) == 0 && header_frame.d(2) == 13 && header_frame.d(3) == 120 &&
            f.send(second, "frame").d(0) == 272 && f.send(view, "frame").d(2) == 398,
            "horizontal sections and supplementary views advance along x");
    const auto footer = f.id(layout, "layoutAttributesForSupplementaryViewOfKind:atIndexPath:",
                             {f.str("UICollectionElementKindSectionFooter"), path(0, 0)});
    require(f.send(footer, "frame").d(0) == 237 && f.send(footer, "frame").d(2) == 17, "horizontal footer ends its section");
    static_cast<void>(f.id(view, "setSelectable:", {1}));
    static_cast<void>(f.id(view, "moveDown:", {0}));
    static_cast<void>(f.id(view, "moveRight:", {0}));
    require(f.yes(f.id(view, "itemAtIndex:", {2}), "isSelected"), "right arrow advances one column");
    static_cast<void>(f.id(view, "moveLeft:", {0}));
    static_cast<void>(f.id(view, "moveDown:", {0}));
    require(f.yes(f.id(view, "itemAtIndex:", {1}), "isSelected"), "down arrow advances within a column");
    gui::appkit::put_size(dimensions, 0, {398, 180});
    static_cast<void>(f.send(view, "setFrameSize:", dimensions));
    require(item_frame(2).d(0) == 18 && item_frame(2).d(1) == 123 && f.send(view, "frame").d(2) == 288,
            "height change reflows horizontal items and shrinks content width");

    // A table view over a diffable data source, then with section header rows.
    const auto table = f.with_rect(f.id(f.cls("NSTableView"), "alloc"), "initWithFrame:", {{0, 0}, {200, 120}});
    const auto column = f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("c")});
    static_cast<void>(f.with_double(column, "setWidth:", 200));
    static_cast<void>(f.id(table, "addTableColumn:", {column}));
    const auto cells = f.block("u27_cell_provider", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(f.cls("NSTextField"), "labelWithString:", {s.x[4]});
    });
    const auto rows = f.id(f.id(f.cls("NSTableViewDiffableDataSource"), "alloc"), "initWithTableView:cellProvider:", {table, cells});
    const auto listed = f.id(f.id(f.cls("NSDiffableDataSourceSnapshot"), "alloc"), "init");
    static_cast<void>(f.id(listed, "appendSectionsWithIdentifiers:", {strings({"T"})}));
    static_cast<void>(f.id(listed, "appendItemsWithIdentifiers:", {strings({"r1", "r2"})}));
    static_cast<void>(f.id(rows, "applySnapshot:animatingDifferences:", {listed, 0}));
    require(f.integer(table, "numberOfRows") == 2, "the table's rows are the snapshot's items");
    const auto window = f.make_window({{0, 0}, {200, 120}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {table}));
    f.show(window);
    const auto cell = f.id(table, "viewAtColumn:row:makeIfNecessary:", {0, 1, 1});
    require(cell && f.text(f.id(cell, "stringValue")) == "r2", "the cell provider makes the views");
    const auto headers = f.block("u27_header_provider", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(f.cls("NSTextField"), "labelWithString:", {s.x[3]});
    });
    static_cast<void>(f.id(rows, "setSectionHeaderViewProvider:", {headers}));
    static_cast<void>(f.id(rows, "applySnapshot:animatingDifferences:", {listed, 0}));
    require(f.integer(table, "numberOfRows") == 3 && f.integer(rows, "rowForItemIdentifier:", {f.str("r1")}) == 1 &&
                f.text(f.id(rows, "sectionIdentifierForRow:", {0})) == "T" && f.id(rows, "itemIdentifierForRow:", {0}) == 0,
            "section header rows");
    static_cast<void>(f.id(window, "close"));
}

// ---- NSCollectionViewCompositionalLayout -------------------------------------------------------
void compositional(Fixture& f) {
    const auto dimension = [&f](const char* kind, double value) { return f.with_double(f.cls("NSCollectionLayoutDimension"), kind, value); };
    const auto size = [&f](Address width, Address height) { return f.id(f.cls("NSCollectionLayoutSize"), "sizeWithWidthDimension:heightDimension:", {width, height}); };
    const auto list = [&f](std::vector<Address> values) { return f.cf.array(values); };
    const auto absolute = [&dimension](double value) { return dimension("absoluteDimension:", value); };
    const auto fraction_w = [&dimension](double value) { return dimension("fractionalWidthDimension:", value); };
    const auto fraction_h = [&dimension](double value) { return dimension("fractionalHeightDimension:", value); };
    require(f.integer(fraction_w(0.5), "isFractionalWidth") == 1 && f.send(absolute(7), "dimension").d(0) == 7, "dimensions");

    // Section 0: a header, two items per row with a badge on each, a background decoration.
    const auto anchor = f.id(f.cls("NSCollectionLayoutAnchor"), "layoutAnchorWithEdges:", {1 | 8});
    const auto badge = f.id(f.cls("NSCollectionLayoutSupplementaryItem"), "supplementaryItemWithLayoutSize:elementKind:containerAnchor:",
                            {size(absolute(10), absolute(10)), f.str("badge"), anchor});
    const auto tile = f.id(f.cls("NSCollectionLayoutItem"), "itemWithLayoutSize:supplementaryItems:", {size(fraction_w(0.5), fraction_h(1)), list({badge})});
    const auto row = f.id(f.cls("NSCollectionLayoutGroup"), "horizontalGroupWithLayoutSize:subitem:count:", {size(fraction_w(1), absolute(50)), tile, 2});
    require(f.text(f.id(row, "visualDescription")) == "horizontal group of 2 items", "a group's description");
    const auto first = f.id(f.id(f.cls("NSCollectionLayoutSection"), "sectionWithGroup:", {row}), "retain");
    CallRegs insets;
    insets.set_d(0, 10); insets.set_d(1, 0); insets.set_d(2, 0); insets.set_d(3, 0);
    static_cast<void>(f.send(first, "setContentInsets:", insets));
    static_cast<void>(f.with_double(first, "setInterGroupSpacing:", 5));
    const auto header = f.id(f.cls("NSCollectionLayoutBoundarySupplementaryItem"), "boundarySupplementaryItemWithLayoutSize:elementKind:alignment:",
                             {size(fraction_w(1), absolute(20)), f.str("header"), 1});
    static_cast<void>(f.id(first, "setBoundarySupplementaryItems:", {list({header})}));
    const auto background = f.id(f.cls("NSCollectionLayoutDecorationItem"), "backgroundDecorationItemWithElementKind:", {f.str("bg")});
    static_cast<void>(f.id(first, "setDecorationItems:", {list({background})}));
    // Section 1: a nested group, a column of two items beside a tall one.
    const auto half = f.id(f.cls("NSCollectionLayoutItem"), "itemWithLayoutSize:", {size(fraction_w(1), fraction_h(0.5))});
    const auto column = f.id(f.cls("NSCollectionLayoutGroup"), "verticalGroupWithLayoutSize:subitems:", {size(absolute(100), fraction_h(1)), list({half, half})});
    const auto tall = f.id(f.cls("NSCollectionLayoutItem"), "itemWithLayoutSize:", {size(absolute(100), fraction_h(1))});
    const auto nested = f.id(f.cls("NSCollectionLayoutGroup"), "horizontalGroupWithLayoutSize:subitems:", {size(fraction_w(1), absolute(60)), list({column, tall})});
    const auto second = f.id(f.id(f.cls("NSCollectionLayoutSection"), "sectionWithGroup:", {nested}), "retain");

    static Address sections[2];
    static double container_width;
    sections[0] = first;
    sections[1] = second;
    container_width = 0;
    const auto provider = f.block("u27_section_provider", [&f](CpuState& s, GuestMemory&) {
        container_width = f.send(f.id(s.x[2], "container"), "contentSize").d(0);
        s.x[0] = sections[s.x[1] & 1];
    });
    const auto configuration = f.id(f.id(f.cls("NSCollectionViewCompositionalLayoutConfiguration"), "alloc"), "init");
    static_cast<void>(f.with_double(configuration, "setInterSectionSpacing:", 8));
    bool threw = false;
    try { static_cast<void>(f.id(configuration, "setScrollDirection:", {1})); } catch (const std::exception&) { threw = true; }
    require(threw, "horizontal scrolling did not fail");
    const auto layout = f.id(f.id(f.cls("NSCollectionViewCompositionalLayout"), "alloc"), "initWithSectionProvider:configuration:", {provider, configuration});
    const auto decoration_class = f.subclass("TestU27Background", "NSView");
    static_cast<void>(f.id(layout, "registerClass:forDecorationViewOfKind:", {decoration_class, f.str("bg")}));

    const auto item_class = f.subclass("TestU27CompositionalItem", "NSCollectionViewItem");
    f.add(item_class, "loadView", [&f](CpuState& s, GuestMemory&) {
        static_cast<void>(f.id(s.x[0], "setView:", {f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}})}));
    }, "v@:");
    const auto view = f.with_rect(f.id(f.cls("NSCollectionView"), "alloc"), "initWithFrame:", {{0, 0}, {400, 300}});
    static_cast<void>(f.id(view, "setCollectionViewLayout:", {layout}));
    static_cast<void>(f.id(view, "registerClass:forItemWithIdentifier:", {item_class, f.str("cell")}));
    const auto items = f.block("u27b_item_provider", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(s.x[1], "makeItemWithIdentifier:forIndexPath:", {f.str("cell"), s.x[2]});
    });
    const auto source = f.id(f.id(f.cls("NSCollectionViewDiffableDataSource"), "alloc"), "initWithCollectionView:itemProvider:", {view, items});
    const auto snapshot = f.id(f.id(f.cls("NSDiffableDataSourceSnapshot"), "alloc"), "init");
    static_cast<void>(f.id(snapshot, "appendSectionsWithIdentifiers:", {list({f.str("A"), f.str("B")})}));
    static_cast<void>(f.id(snapshot, "appendItemsWithIdentifiers:intoSectionWithIdentifier:", {list({f.str("a0"), f.str("a1"), f.str("a2"), f.str("a3")}), f.str("A")}));
    static_cast<void>(f.id(snapshot, "appendItemsWithIdentifiers:intoSectionWithIdentifier:", {list({f.str("b0"), f.str("b1"), f.str("b2")}), f.str("B")}));
    static_cast<void>(f.id(source, "applySnapshot:animatingDifferences:", {snapshot, 0}));
    require(container_width == 400, "the section provider container: " + std::to_string(container_width));

    const auto frame_text = [](const CallResult& r) {
        return std::to_string(r.d(0)) + "," + std::to_string(r.d(1)) + " " + std::to_string(r.d(2)) + "x" + std::to_string(r.d(3));
    };
    const auto is_frame = [](const CallResult& r, double x, double y, double w, double h) { return r.d(0) == x && r.d(1) == y && r.d(2) == w && r.d(3) == h; };
    const auto path = [&f](Address item, Address section) { return f.id(f.cls("NSIndexPath"), "indexPathForItem:inSection:", {item, section}); };
    const auto item_frame = [&](Address item, Address section) { return f.send(f.id(layout, "layoutAttributesForItemAtIndexPath:", {path(item, section)}), "frame"); };
    // Header 0..20, insets 10, rows at 30 and 85 (spacing 5), section end 135; then 8 apart, section 1 at 143.
    require(is_frame(item_frame(1, 0), 200, 30, 200, 50), "the second tile: " + frame_text(item_frame(1, 0)));
    require(is_frame(item_frame(2, 0), 0, 85, 200, 50), "the second row: " + frame_text(item_frame(2, 0)));
    require(is_frame(item_frame(0, 1), 0, 143, 100, 30) && is_frame(item_frame(1, 1), 0, 173, 100, 30) && is_frame(item_frame(2, 1), 100, 143, 100, 60),
            "the nested group: " + frame_text(item_frame(1, 1)) + " / " + frame_text(item_frame(2, 1)));
    const auto supplementary = [&](const char* kind, Address item) {
        return f.send(f.id(layout, "layoutAttributesForSupplementaryViewOfKind:atIndexPath:", {f.str(kind), path(item, 0)}), "frame");
    };
    require(is_frame(supplementary("header", 0), 0, 0, 400, 20), "the header: " + frame_text(supplementary("header", 0)));
    require(is_frame(supplementary("badge", 1), 390, 30, 10, 10), "the badge on the top trailing corner: " + frame_text(supplementary("badge", 1)));
    require(f.send(layout, "collectionViewContentSize").d(1) == 203, "the content height: " + std::to_string(f.send(layout, "collectionViewContentSize").d(1)));
    CallRegs everything;
    gui::appkit::put_rect(everything, 0, {{0, 0}, {400, 300}});
    Address decoration = 0;
    for (const auto attributes : f.cf.array_values(f.send(layout, "layoutAttributesForElementsInRect:", everything).x0))
        if (f.integer(attributes, "representedElementCategory") == 2) decoration = attributes;
    require(decoration && is_frame(f.send(decoration, "frame"), 0, 20, 400, 115) && static_cast<std::int64_t>(f.integer(decoration, "zIndex")) == -1,
            "the background decoration");
    Address made = 0;
    for (const auto subview : f.cf.array_values(f.id(view, "subviews")))
        if (f.id(subview, "class") == decoration_class) made = subview;
    require(made && is_frame(f.send(made, "frame"), 0, 20, 400, 115), "the decoration view behind the items");
    require(is_frame(f.send(f.id(f.id(view, "itemAtIndexPath:", {path(2, 1)}), "view"), "frame"), 100, 143, 100, 60), "item views follow the layout");
}

// ---- NSTableView / NSOutlineView content bindings -------------------------------------------------
void table_bindings(Fixture& f) {
    struct Model { std::map<Address, Address> name, items; };
    static Model model;
    model = {};
    const auto item_class = f.subclass("TestU30Item", "NSObject");
    f.add(item_class, "name", [](CpuState& s, GuestMemory&) { s.x[0] = model.name[s.x[0]]; }, "@@:");
    f.add(item_class, "setName:", [](CpuState& s, GuestMemory&) { model.name[s.x[0]] = s.x[2]; }, "v@:@");
    f.add(item_class, "items", [](CpuState& s, GuestMemory&) { s.x[0] = model.items[s.x[0]]; }, "@@:");
    f.add(item_class, "setItems:", [&f](CpuState& s, GuestMemory&) { model.items[s.x[0]] = s.x[2] ? f.id(s.x[2], "copy") : 0; }, "v@:@");
    const auto item = [&](const char* name, std::vector<Address> children) {
        const auto made = f.id(f.id(item_class, "alloc"), "init");
        static_cast<void>(f.id(made, "setName:", {f.str(name)}));
        static_cast<void>(f.id(made, "setItems:", {f.cf.array(children)}));
        return made;
    };
    const auto bind = [&](Address receiver, const char* name, Address observed, const char* path) {
        static_cast<void>(f.id(receiver, "bind:toObject:withKeyPath:options:", {f.str(name), observed, f.str(path), 0}));
    };
    const auto indexes = [&](Address set) {
        std::string out;
        for (auto index = f.id(set, "firstIndex"); index != ~0ull >> 1; index = f.id(set, "indexGreaterThanIndex:", {index}))
            out += (out.empty() ? "" : ",") + std::to_string(index);
        return out;
    };

    // A table over an array controller: content, a column's value, the selection both ways, edits.
    const auto x = item("x", {}), y = item("y", {}), z = item("z", {});
    const auto controller = f.id(f.id(f.cls("NSArrayController"), "alloc"), "init");
    static_cast<void>(f.id(controller, "setContent:", {f.cf.array(std::vector<Address>{x, y, z}, true)}));
    const auto table = f.with_rect(f.id(f.cls("NSTableView"), "alloc"), "initWithFrame:", {{0, 0}, {200, 120}});
    const auto column = f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("name")});
    static_cast<void>(f.id(table, "addTableColumn:", {column}));
    static_cast<void>(f.id(table, "setAllowsMultipleSelection:", {1}));
    bind(table, "content", controller, "arrangedObjects");
    bind(table, "selectionIndexes", controller, "selectionIndexes");
    bind(column, "value", controller, "arrangedObjects.name");
    require(f.integer(table, "numberOfRows") == 3, "the bound table's rows: " + std::to_string(f.integer(table, "numberOfRows")));
    const auto value = [&](Address row) { return f.text(f.id(table, "_alchemyObjectValue:row:", {column, row})); };
    require(value(1) == "y", "a column's value binding per row: " + value(1));
    require(indexes(f.id(table, "selectedRowIndexes")) == "0", "the controller's selection reaches the table");
    static_cast<void>(f.id(table, "selectRowIndexes:byExtendingSelection:", {f.id(f.cls("NSIndexSet"), "indexSetWithIndex:", {2}), 0}));
    require(indexes(f.id(controller, "selectionIndexes")) == "2" && f.text(model.name[f.id(f.id(controller, "selectedObjects"), "objectAtIndex:", {0})]) == "z",
            "the table's selection reaches the controller");
    static_cast<void>(f.id(f.id(table, "dataSource"), "tableView:setObjectValue:forTableColumn:row:", {table, f.str("w"), column, 0}));
    require(f.id(table, "dataSource") == 0 && f.text(model.name[x]) == "x", "-dataSource is the application's (none)");
    static_cast<void>(f.id(f.id(table, "_alchemyBindingSource"), "tableView:setObjectValue:forTableColumn:row:", {table, f.str("w"), column, 0}));
    require(f.text(model.name[x]) == "w", "an edit goes back through the column's binding");
    // New content: rows and the selection follow the controller.
    const auto v = item("v", {});
    static_cast<void>(f.id(controller, "insertObject:atArrangedObjectIndex:", {v, 0}));
    require(f.integer(table, "numberOfRows") == 4 && value(0) == "v" && indexes(f.id(table, "selectedRowIndexes")) == "0",
            "inserted content reloads the table: " + indexes(f.id(table, "selectedRowIndexes")));

    // An outline view over a tree controller.
    const auto a1 = item("a1", {}), a2 = item("a2", {});
    const auto a = item("a", {a1, a2}), b = item("b", {});
    const auto tree = f.id(f.id(f.cls("NSTreeController"), "alloc"), "init");
    static_cast<void>(f.id(tree, "setChildrenKeyPath:", {f.str("items")}));
    static_cast<void>(f.id(tree, "setContent:", {f.cf.array(std::vector<Address>{a, b}, true)}));
    const auto outline = f.with_rect(f.id(f.cls("NSOutlineView"), "alloc"), "initWithFrame:", {{0, 0}, {200, 120}});
    const auto outline_column = f.id(f.id(f.cls("NSTableColumn"), "alloc"), "initWithIdentifier:", {f.str("name")});
    static_cast<void>(f.id(outline, "addTableColumn:", {outline_column}));
    static_cast<void>(f.id(outline, "setOutlineTableColumn:", {outline_column}));
    bind(outline, "content", tree, "arrangedObjects");
    bind(outline, "selectionIndexPaths", tree, "selectionIndexPaths");
    bind(outline_column, "value", tree, "arrangedObjects.name");
    const auto outline_value = [&](Address row) { return f.text(f.id(outline, "_alchemyObjectValue:row:", {outline_column, row})); };
    require(f.integer(outline, "numberOfRows") == 2 && outline_value(1) == "b" && f.integer(outline, "isExpandable:", {f.id(outline, "itemAtRow:", {0})}) == 1,
            "the bound outline's top level");
    // Selecting a nested index path in the controller expands its parent.
    const auto path = f.id(f.id(f.cls("NSIndexPath"), "indexPathWithIndex:", {0}), "indexPathByAddingIndex:", {1});
    static_cast<void>(f.id(tree, "setSelectionIndexPath:", {path}));
    require(f.integer(outline, "numberOfRows") == 4 && outline_value(2) == "a2" && indexes(f.id(outline, "selectedRowIndexes")) == "2",
            "the tree's selection expands and selects: " + indexes(f.id(outline, "selectedRowIndexes")));
    // The user's selection goes back as index paths.
    static_cast<void>(f.id(outline, "selectRowIndexes:byExtendingSelection:", {f.id(f.cls("NSIndexSet"), "indexSetWithIndex:", {3}), 0}));
    require(f.text(model.name[f.id(f.id(tree, "selectedObjects"), "objectAtIndex:", {0})]) == "b", "the outline's selection reaches the tree controller");
    // A model change rebuilds the tree; expanded items stay expanded.
    const auto a3 = item("a3", {});
    static_cast<void>(f.id(a, "setItems:", {f.cf.array(std::vector<Address>{a1, a2, a3})}));
    require(f.integer(outline, "numberOfRows") == 5 && outline_value(3) == "a3" && indexes(f.id(outline, "selectedRowIndexes")) == "4",
            "the outline follows its tree: " + std::to_string(f.integer(outline, "numberOfRows")));
    for (const auto* name : {"value"}) static_cast<void>(f.id(column, "unbind:", {f.str(name)}));
    for (const auto* name : {"content", "selectionIndexes"}) static_cast<void>(f.id(table, "unbind:", {f.str(name)}));
    for (const auto* name : {"content", "selectionIndexPaths"}) static_cast<void>(f.id(outline, "unbind:", {f.str(name)}));
}

// ---- NSSecureTextField, NSTextAttachmentCell, NSPathControlItem, NSCollectionViewTransitionLayout --------
void qlab_classes(Fixture& f) {
    // A secure field: bullets by default, nothing at all without echoing; secure input recorded while edited.
    const auto secure = f.with_rect(f.id(f.cls("NSSecureTextField"), "alloc"), "initWithFrame:", {{10, 10}, {150, 22}});
    const auto other = f.with_rect(f.id(f.cls("NSSecureTextField"), "alloc"), "initWithFrame:", {{10, 50}, {150, 22}});
    for (const auto field : {secure, other}) {
        static_cast<void>(f.id(field, "setStringValue:", {f.str("hunter2hunter2")}));
        static_cast<void>(f.id(field, "setBezeled:", {0}));
        static_cast<void>(f.id(field, "setDrawsBackground:", {0}));
    }
    require(f.yes(f.id(secure, "cell"), "echosBullets"), "bullets by default");
    static_cast<void>(f.id(f.id(other, "cell"), "setEchosBullets:", {0}));
    require(!f.yes(f.id(other, "cell"), "echosBullets") && f.text(f.id(other, "stringValue")) == "hunter2hunter2", "echosBullets NO keeps the value");
    const auto window = f.make_window({{0, 0}, {300, 200}});
    // A plain field first takes the window's initial focus, so neither secure field is being edited.
    const auto focus = f.with_rect(f.id(f.cls("NSTextField"), "alloc"), "initWithFrame:", {{10, 130}, {150, 22}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {focus}));
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {secure}));
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {other}));
    f.show(window);
    static_cast<void>(f.id(window, "makeFirstResponder:", {focus}));
    const auto bullets = marked(f, window, {{14, 12}, {140, 18}}), nothing = marked(f, window, {{14, 52}, {140, 18}});
    require(f.id(secure, "currentEditor") == 0 && bullets > 40 && nothing < 5,
            "bullets shown (" + std::to_string(bullets) + "), nothing echoed (" + std::to_string(nothing) + ")");
    constexpr std::string_view carbon = "/System/Library/Frameworks/Carbon.framework/Versions/A/Carbon";
    const auto secure_enabled = [&f, carbon]() -> std::optional<bool> {
        const auto found = f.process.resolve(carbon, "_IsSecureEventInputEnabled");
        if (!found) return std::nullopt;
        return (f.engine.invoke_callback(found->address, {}) & 0xff) != 0;
    };
    const auto before = secure_enabled();
    f.click(window, {50, 21});
    require(f.id(secure, "currentEditor") != 0, "editing the secure field");
    require(marked(f, window, {{14, 12}, {140, 18}}) > 40, "the field editor shows bullets too");
    if (before) require(*secure_enabled(), "secure event input while a secure field is edited");
    static_cast<void>(f.id(window, "makeFirstResponder:", {0}));
    if (before) require(!*secure_enabled(), "and not after");
    static_cast<void>(f.id(window, "close"));

    // A text attachment cell: its image's size, on the baseline.
    CallRegs image_size;
    gui::appkit::put_size(image_size, 0, {20, 10});
    const auto sized = f.send(f.id(f.cls("NSImage"), "alloc"), "initWithSize:", image_size).x0;
    const auto cell = f.id(f.id(f.cls("NSTextAttachmentCell"), "alloc"), "initImageCell:", {sized});
    // (NSTextAttachment is the values kit's, not installed here: any object stands for it.)
    const auto attachment = f.id(f.id(f.cls("NSObject"), "alloc"), "init");
    static_cast<void>(f.id(cell, "setAttachment:", {attachment}));
    CallRegs frame_request;
    gui::appkit::put_rect(frame_request, 0, {{0, 0}, {300, 20}});
    frame_request.set_d(4, 7); frame_request.set_d(5, 0);
    frame_request.x[3] = 3;
    const auto cell_frame = f.send(cell, "cellFrameForTextContainer:proposedLineFragment:glyphPosition:characterIndex:", frame_request);
    require(f.id(cell, "attachment") == attachment && f.send(cell, "cellSize").d(0) == 20 && cell_frame.d(2) == 20 && cell_frame.d(3) == 10 &&
                cell_frame.d(0) == 0 && f.yes(cell, "wantsToTrackMouse"),
            "NSTextAttachmentCell size and frame");

    // Path control items: views of the component cells; setting items makes components.
    const auto control = f.with_rect(f.id(f.cls("NSPathControl"), "alloc"), "initWithFrame:", {{10, 30}, {380, 22}});
    static_cast<void>(f.id(control, "setURL:", {f.id(f.cls("NSURL"), "URLWithString:", {f.str("file:///Users/bob/Music/song.wav")})}));
    const auto items = f.id(control, "pathItems");
    const auto count = f.integer(items, "count");
    const auto last = f.id(items, "objectAtIndex:", {static_cast<Address>(count - 1)});
    require(count >= 5 && f.text(f.id(last, "title")) == "song.wav" && f.text(f.id(f.id(last, "URL"), "lastPathComponent")) == "song.wav", "pathItems");
    static_cast<void>(f.id(last, "setTitle:", {f.str("Song")}));
    const auto cells = f.id(control, "pathComponentCells");
    require(f.text(f.id(f.id(cells, "objectAtIndex:", {static_cast<Address>(count - 1)}), "stringValue")) == "Song", "an item's title changes its component");
    const auto first_item = f.id(f.id(f.cls("NSPathControlItem"), "alloc"), "init");
    const auto second_item = f.id(f.id(f.cls("NSPathControlItem"), "alloc"), "init");
    static_cast<void>(f.id(first_item, "setTitle:", {f.str("Show")}));
    static_cast<void>(f.id(second_item, "setTitle:", {f.str("Cue 1")}));
    require(f.text(f.id(first_item, "title")) == "Show" && f.id(first_item, "URL") == 0, "an item of its own");
    static_cast<void>(f.id(control, "setPathItems:", {f.cf.array(std::vector<Address>{first_item, second_item})}));
    const auto made = f.id(control, "pathComponentCells");
    require(f.integer(made, "count") == 2 && f.text(f.id(f.id(made, "objectAtIndex:", {1}), "stringValue")) == "Cue 1" &&
                f.text(f.id(f.id(f.id(control, "pathItems"), "objectAtIndex:", {0}), "title")) == "Show",
            "setPathItems: makes the components");

    // A transition layout halfway between item sizes 100x50 and 50x50.
    const auto item_class = f.subclass("TestU35Item", "NSCollectionViewItem");
    f.add(item_class, "loadView", [&f](CpuState& s, GuestMemory&) {
        static_cast<void>(f.id(s.x[0], "setView:", {f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {10, 10}})}));
    }, "v@:");
    const auto flow = [&f](double width, double height) {
        const auto layout = f.id(f.id(f.cls("NSCollectionViewFlowLayout"), "alloc"), "init");
        CallRegs size;
        gui::appkit::put_size(size, 0, {width, height});
        static_cast<void>(f.send(layout, "setItemSize:", size));
        return layout;
    };
    const auto wide = flow(100, 50), square = flow(50, 50);
    const auto transition = f.id(f.id(f.cls("NSCollectionViewTransitionLayout"), "alloc"), "initWithCurrentLayout:nextLayout:", {wide, square});
    require(f.id(transition, "currentLayout") == wide && f.id(transition, "nextLayout") == square, "the two layouts");
    const auto view = f.with_rect(f.id(f.cls("NSCollectionView"), "alloc"), "initWithFrame:", {{0, 0}, {400, 300}});
    static_cast<void>(f.id(view, "registerClass:forItemWithIdentifier:", {item_class, f.str("cell")}));
    const auto provider = f.block("u35_item_provider", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.id(s.x[1], "makeItemWithIdentifier:forIndexPath:", {f.str("cell"), s.x[2]});
    });
    static_cast<void>(f.id(view, "setCollectionViewLayout:", {transition}));
    const auto source = f.id(f.id(f.cls("NSCollectionViewDiffableDataSource"), "alloc"), "initWithCollectionView:itemProvider:", {view, provider});
    const auto snapshot = f.id(f.id(f.cls("NSDiffableDataSourceSnapshot"), "alloc"), "init");
    static_cast<void>(f.id(snapshot, "appendSectionsWithIdentifiers:", {f.cf.array(std::vector<Address>{f.str("S")})}));
    static_cast<void>(f.id(snapshot, "appendItemsWithIdentifiers:", {f.cf.array(std::vector<Address>{f.str("a"), f.str("b")})}));
    static_cast<void>(f.with_double(transition, "setTransitionProgress:", 0.5));
    static_cast<void>(f.id(source, "applySnapshot:animatingDifferences:", {snapshot, 0}));
    const auto path = f.id(f.cls("NSIndexPath"), "indexPathForItem:inSection:", {0, 0});
    const auto halfway = f.send(f.id(transition, "layoutAttributesForItemAtIndexPath:", {path}), "frame");
    require(halfway.d(2) == 75 && halfway.d(3) == 50 && f.send(transition, "transitionProgress").d(0) == 0.5,
            "items halfway between the layouts: " + std::to_string(halfway.d(2)));
    CallRegs spin;
    spin.set_d(0, 0.25);
    spin.x[2] = f.str("spin");
    static_cast<void>(f.send(transition, "updateValue:forAnimatedKey:", spin));
    require(f.send(transition, "valueForAnimatedKey:", [&] { CallRegs r; r.x[2] = f.str("spin"); return r; }()).d(0) == 0.25, "animated keys");
}

// ---- NSRulerView and NSScrollView rulers / insets -------------------------------------------------
void rulers(Fixture& f) {
    const auto scroll = f.with_rect(f.id(f.cls("NSScrollView"), "alloc"), "initWithFrame:", {{0, 0}, {300, 200}});
    const auto document = f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {600, 600}});
    static_cast<void>(f.id(scroll, "setDocumentView:", {document}));
    static_cast<void>(f.id(scroll, "setHasHorizontalRuler:", {1}));
    static_cast<void>(f.id(scroll, "setRulersVisible:", {1}));
    const auto ruler = f.id(scroll, "horizontalRulerView");
    require(ruler && f.id(ruler, "class") == f.cls("NSRulerView") && f.id(ruler, "scrollView") == scroll && f.id(ruler, "orientation") == 0, "the ruler");
    const auto thickness = f.send(ruler, "requiredThickness").d(0);
    const auto clip = f.id(scroll, "contentView");
    require(thickness == 31 && f.send(ruler, "frame").d(1) == 0 && f.send(clip, "frame").d(1) == 31, "the ruler sits above the clip view");
    require(f.text(f.id(ruler, "measurementUnits")) == "Inches", "default units");
    bool threw = false;
    try { static_cast<void>(f.id(ruler, "setMeasurementUnits:", {f.str("Furlongs")})); } catch (const std::exception&) { threw = true; }
    require(threw, "unregistered units did not fail");
    CallRegs unit;
    unit.x[2] = f.str("Furlongs");
    unit.x[3] = f.str("fur");
    unit.set_d(0, 14256);
    unit.x[4] = f.cf.array(std::vector<Address>{f.cf.integer(2)});
    unit.x[5] = f.cf.array(std::vector<Address>{f.cf.real(0.5)});
    static_cast<void>(f.send(f.cls("NSRulerView"), "registerUnitWithName:abbreviation:unitToPointsConversionFactor:stepUpCycle:stepDownCycle:", unit));
    static_cast<void>(f.id(ruler, "setMeasurementUnits:", {f.str("Points")}));
    static_cast<void>(f.id(ruler, "setMeasurementUnits:", {f.str("Furlongs")}));
    static_cast<void>(f.id(ruler, "setMeasurementUnits:", {f.str("Points")}));
    static_cast<void>(f.id(ruler, "setClientView:", {document}));
    // Content insets push the clip view in.
    CallRegs insets;
    insets.set_d(0, 10); insets.set_d(1, 0); insets.set_d(2, 0); insets.set_d(3, 0);
    static_cast<void>(f.send(scroll, "setContentInsets:", insets));
    require(f.send(clip, "frame").d(1) == 41 && f.send(scroll, "contentInsets").d(0) == 10, "content insets");
    const auto window = f.make_window({{0, 0}, {300, 200}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {scroll}));
    f.show(window);
    require(marked(f, window, {{0, 200 - 31}, {300, 31}}) > 60, "the ruler's marks were drawn");
    static_cast<void>(f.id(scroll, "setRulersVisible:", {0}));
    require(f.id(ruler, "superview") == 0 && f.send(clip, "frame").d(1) == 10, "hidden rulers leave the scroll view");
    static_cast<void>(f.id(window, "close"));
}

// ---- accessibility ------------------------------------------------------------------------------
void accessibility(Fixture& f) {
    const auto view = f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{0, 0}, {100, 50}});
    static_cast<void>(f.id(view, "setAccessibilityLabel:", {f.str("Cue list")}));
    static_cast<void>(f.id(view, "setAccessibilityIdentifier:", {f.str("cues")}));
    static_cast<void>(f.id(view, "setAccessibilityRole:", {f.str("AXTable")}));
    static_cast<void>(f.id(view, "setAccessibilityIndex:", {3}));
    require(f.text(f.id(view, "accessibilityLabel")) == "Cue list" && f.text(f.id(view, "accessibilityIdentifier")) == "cues" &&
                f.text(f.id(view, "accessibilityRole")) == "AXTable" && f.integer(view, "accessibilityIndex") == 3, "view accessibility properties");
    CallRegs rect;
    gui::appkit::put_rect(rect, 0, {{1, 2}, {3, 4}});
    rect.x[2] = f.str("AXRow");
    rect.x[3] = f.str("Row");
    rect.x[4] = view;
    const auto element = f.send(f.cls("NSAccessibilityElement"), "accessibilityElementWithRole:frame:label:parent:", rect).x0;
    const auto frame = f.send(element, "accessibilityFrame");
    require(f.text(f.id(element, "accessibilityRole")) == "AXRow" && f.text(f.id(element, "accessibilityLabel")) == "Row" &&
                f.id(element, "accessibilityParent") == view && frame.d(0) == 1 && frame.d(3) == 4 && f.yes(element, "isAccessibilityElement"),
            "accessibility element");
    static_cast<void>(f.id(element, "setAccessibilityIdentifier:", {f.str("row-1")}));
    require(f.text(f.id(element, "accessibilityIdentifier")) == "row-1", "element identifier");
}

// ---- the accessibility client (applicationservices/ax_client.cpp) ------------------------------------
void ax_client(Fixture& f) {
    journal.clear();
    constexpr std::string_view services = "/System/Library/Frameworks/ApplicationServices.framework/Versions/A/ApplicationServices";
    const auto call = [&f](std::string_view library, std::string_view symbol, std::vector<Address> arguments) -> Address {
        const auto found = f.process.resolve(library, symbol);
        require(found.has_value(), "missing " + std::string(symbol));
        return f.engine.invoke_callback(found->address, arguments);
    };
    const auto ax = [&](std::string_view symbol, std::vector<Address> arguments) {
        return static_cast<std::int32_t>(call(services, symbol, std::move(arguments)));
    };
    const auto out = f.process.allocate_guest(16);
    // The value of an attribute (0 when the call fails).
    const auto value = [&](Address element, std::string_view attribute) -> Address {
        const auto status = ax("_AXUIElementCopyAttributeValue", {element, f.str(attribute), out});
        return status == 0 ? f.engine.read64(out) : 0;
    };
    const auto role = [&](Address element) { return f.text(value(element, "AXRole")); };
    const auto elements = [&](Address array) {
        std::vector<Address> items;
        for (std::int64_t i = 0, n = array ? f.integer(array, "count") : 0; i < n; ++i) items.push_back(f.id(array, "objectAtIndex:", {static_cast<Address>(i)}));
        return items;
    };
    const auto names = [&](std::string_view symbol, Address element) {
        std::vector<std::string> list;
        if (ax(symbol, {element, out}) != 0) return list;
        for (const auto name : elements(f.engine.read64(out))) list.push_back(f.text(name));
        return list;
    };
    const auto has = [](const std::vector<std::string>& list, const char* name) { return std::find(list.begin(), list.end(), name) != list.end(); };

    // A window: an editable field, a button, a slider and, inside a plain view, a label.
    const auto window = f.make_window({{100, 100}, {320, 200}});
    static_cast<void>(f.id(window, "setTitle:", {f.str("Cues")}));
    const auto content = f.id(window, "contentView");
    const auto field = f.with_rect(f.id(f.cls("NSTextField"), "alloc"), "initWithFrame:", {{10, 150}, {150, 22}});
    const auto button = f.with_rect(f.id(f.cls("NSButton"), "alloc"), "initWithFrame:", {{10, 110}, {80, 24}});
    static_cast<void>(f.id(button, "setTitle:", {f.str("Go")}));
    static_cast<void>(f.id(button, "setTarget:", {f.target("ax")}));
    static_cast<void>(f.id(button, "setAction:", {f.objc.selector("acted:")}));
    const auto slider = f.with_rect(f.id(f.cls("NSSlider"), "alloc"), "initWithFrame:", {{10, 70}, {150, 22}});
    const auto group = f.with_rect(f.id(f.cls("NSView"), "alloc"), "initWithFrame:", {{10, 10}, {200, 40}});
    const auto label = f.id(f.cls("NSTextField"), "labelWithString:", {f.str("Status")});
    static_cast<void>(f.id(group, "addSubview:", {label}));
    for (const auto view : {field, button, slider, group}) static_cast<void>(f.id(content, "addSubview:", {view}));
    f.show(window);

    // This process's application element.
    const auto pid = static_cast<std::int32_t>(call("/usr/lib/libSystem.B.dylib", "_getpid", {}));
    const auto app = call(services, "_AXUIElementCreateApplication", {static_cast<Address>(pid)});
    require(app != 0 && role(app) == "AXApplication", "the application element: " + role(app));
    require(ax("_AXUIElementGetPid", {app, out}) == 0 && static_cast<std::int32_t>(f.engine.read32(out)) == pid, "AXUIElementGetPid");
    const auto focused_window = value(app, "AXFocusedWindow");
    require(focused_window && role(focused_window) == "AXWindow" && f.text(value(focused_window, "AXTitle")) == "Cues", "the focused window");
    bool listed = false;
    for (const auto item : elements(value(app, "AXWindows"))) listed = listed || f.yes(item, "isEqual:", {focused_window});
    require(listed, "AXWindows lists the window");
    require(has(names("_AXUIElementCopyAttributeNames", focused_window), "AXChildren") && has(names("_AXUIElementCopyActionNames", focused_window), "AXRaise"),
            "the window's attribute and action names");

    // Children skip the plain view; parents skip it too.
    const auto children = elements(value(focused_window, "AXChildren"));
    std::string roles;
    for (const auto child : children) roles += role(child) + " ";
    require(roles == "AXTextField AXButton AXSlider AXStaticText ", "the window's children: " + roles);
    const auto field_element = children[0], button_element = children[1], slider_element = children[2], label_element = children[3];
    require(f.yes(value(label_element, "AXParent"), "isEqual:", {focused_window}) && f.yes(value(button_element, "AXWindow"), "isEqual:", {focused_window}),
            "AXParent and AXWindow");
    require(f.text(value(button_element, "AXTitle")) == "Go" && f.text(value(label_element, "AXValue")) == "Status" &&
                f.yes(value(button_element, "AXEnabled"), "boolValue"),
            "titles, values and the enabled state");
    if (f.process.resolve(services, "_AXValueGetValue")) {
        const auto size = value(button_element, "AXSize");
        require(size && call(services, "_AXValueGetValue", {size, 2, out}) == 1 &&
                    std::bit_cast<double>(f.engine.read64(out)) == 80 && std::bit_cast<double>(f.engine.read64(out + 8)) == 24,
                "AXSize");
    }

    // Actions and settable values.
    require(has(names("_AXUIElementCopyActionNames", button_element), "AXPress"), "a button presses");
    require(ax("_AXUIElementPerformAction", {button_element, f.str("AXPress")}) == 0, "AXPress");
    f.pump();
    require(journal.size() == 1 && journal[0].starts_with("ax:"), "AXPress clicks the button: " + joined());
    require(ax("_AXUIElementPerformAction", {label_element, f.str("AXPress")}) == -25206, "a label has no AXPress");
    require(ax("_AXUIElementSetAttributeValue", {field_element, f.str("AXValue"), f.str("Q1")}) == 0 && f.text(f.id(field, "stringValue")) == "Q1",
            "AXValue sets a field's string");
    require(ax("_AXUIElementSetAttributeValue", {slider_element, f.str("AXValue"), f.cf.real(0.75)}) == 0 && f.send(slider, "doubleValue").d(0) == 0.75,
            "AXValue sets a slider's number");
    require(ax("_AXUIElementCopyAttributeValue", {button_element, f.str("AXNoSuchThing"), out}) == -25205, "an unsupported attribute");

    // Another process: no accessibility server answers.
    const auto stranger = call(services, "_AXUIElementCreateApplication", {static_cast<Address>(pid + 1)});
    require(ax("_AXUIElementCopyAttributeValue", {stranger, f.str("AXRole"), out}) == -25204 && f.engine.read64(out) == 0 &&
                ax("_AXUIElementPerformAction", {stranger, f.str("AXRaise")}) == -25204,
            "another process's element cannot complete");
    require(ax("_AXObserverCreate", {static_cast<Address>(pid + 1), 1, out}) == -25204, "no observer of another process");

    // An observer of the field's value changes.
    // (The element and the notification are the callback's only while it runs.)
    std::vector<Address> delivered;
    Address expected_element{};
    bool element_matched{};
    std::string delivered_name;
    const auto callback = f.process.install_function("ax_client_test_callback", [&](CpuState& s, GuestMemory&) {
        delivered = {s.x[0], s.x[1], s.x[2], s.x[3]};
        element_matched = expected_element && f.yes(s.x[1], "isEqual:", {expected_element});
        delivered_name = f.text(s.x[2]);
    }, "alchemy.test");
    require(ax("_AXObserverCreate", {static_cast<Address>(pid), callback, out}) == 0, "AXObserverCreate");
    const auto observer = f.engine.read64(out);
    if (f.process.resolve("/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation", "_CFRunLoopSourceCreate"))
        require(call(services, "_AXObserverGetRunLoopSource", {observer}) != 0, "the observer's run loop source");
    const auto changed = f.str("AXValueChanged");
    expected_element = field_element;
    require(ax("_AXObserverAddNotification", {observer, field_element, changed, 0x1234}) == 0 &&
                ax("_AXObserverAddNotification", {observer, field_element, changed, 0x1234}) == -25209,
            "AXObserverAddNotification");
    constexpr std::string_view appkit_library = "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit";
    static_cast<void>(call(appkit_library, "_NSAccessibilityPostNotification", {button, changed}));   // not observed
    static_cast<void>(f.next_event());
    require(delivered.empty(), "a notification for another element is not delivered");
    static_cast<void>(call(appkit_library, "_NSAccessibilityPostNotification", {field, changed}));
    static_cast<void>(f.next_event());
    require(delivered.size() == 4 && delivered[0] == observer && element_matched && delivered_name == "AXValueChanged" &&
                delivered[3] == 0x1234,
            "the observer's callback");
    require(ax("_AXObserverRemoveNotification", {observer, field_element, changed}) == 0 &&
                ax("_AXObserverRemoveNotification", {observer, field_element, changed}) == -25210,
            "AXObserverRemoveNotification");
    delivered.clear();
    static_cast<void>(call(appkit_library, "_NSAccessibilityPostNotification", {field, changed}));
    static_cast<void>(f.next_event());
    require(delivered.empty(), "nothing delivered after removal");

    // The system-wide element answers this process's focus.
    const auto system_wide = call(services, "_AXUIElementCreateSystemWide", {});
    const auto focused = value(system_wide, "AXFocusedUIElement");
    require(focused && !role(focused).empty(), "the system-wide focused element");
    static_cast<void>(f.id(window, "close"));
}

// ---- adaptive image glyphs (controls/adaptive_image_glyph.cpp, coretext/font_exports.cpp) ------------
void adaptive_image_glyphs(Fixture& f) {
    constexpr std::string_view cg = "/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics";
    constexpr std::string_view image_io = "/System/Library/Frameworks/ImageIO.framework/Versions/A/ImageIO";
    constexpr std::string_view cf_library = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";
    constexpr std::string_view ct = "/System/Library/Frameworks/CoreText.framework/Versions/A/CoreText";
    const auto call = [&f](std::string_view library, std::string_view symbol, std::vector<Address> arguments) -> Address {
        const auto found = f.process.resolve(library, symbol);
        require(found.has_value(), "missing " + std::string(symbol));
        return f.engine.invoke_callback(found->address, arguments);
    };
    const auto regs = [&f](std::string_view library, std::string_view symbol, const CallRegs& registers) {
        return alchemy::engine_call_regs(f.engine, f.process.resolve(library, symbol)->address, registers);
    };
    // A 32 x 32 opaque red image, as PNG content.
    const auto space = call(cg, "_CGColorSpaceCreateDeviceRGB", {});
    const auto bitmap = call(cg, "_CGBitmapContextCreate", {0, 32, 32, 8, 128, space, 2 | 0x2000});
    CallRegs red;
    red.x[0] = bitmap;
    red.set_d(0, 1); red.set_d(1, 0); red.set_d(2, 0); red.set_d(3, 1);
    static_cast<void>(regs(cg, "_CGContextSetRGBFillColor", red));
    CallRegs fill;
    fill.x[0] = bitmap;
    fill.set_d(0, 0); fill.set_d(1, 0); fill.set_d(2, 32); fill.set_d(3, 32);
    static_cast<void>(regs(cg, "_CGContextFillRect", fill));
    const auto image = call(cg, "_CGBitmapContextCreateImage", {bitmap});
    const auto png = call(cf_library, "_CFDataCreateMutable", {0, 0});
    const auto destination = call(image_io, "_CGImageDestinationCreateWithData", {png, f.str("public.png"), 1, 0});
    require(destination != 0, "a PNG destination");
    static_cast<void>(call(image_io, "_CGImageDestinationAddImage", {destination, image, 0}));
    require((call(image_io, "_CGImageDestinationFinalize", {destination}) & 0xff) != 0, "PNG content");

    const auto glyph = f.id(f.id(f.cls("NSAdaptiveImageGlyph"), "alloc"), "initWithImageContent:", {png});
    const auto twin = f.id(f.id(f.cls("NSAdaptiveImageGlyph"), "alloc"), "initWithImageContent:", {png});
    require(glyph && f.text(f.id(glyph, "contentIdentifier")).size() == 64 && f.yes(glyph, "isEqual:", {twin}) &&
                f.integer(f.id(glyph, "imageContent"), "length") == f.integer(png, "length") && f.text(f.id(glyph, "contentDescription")).empty(),
            "the glyph's content and identifier");
    // The provider's image for a 16-point square at 2x: the 32-pixel image, fitted to 16 x 16.
    const auto placed = f.process.allocate_guest(32);
    CallRegs request;
    request.set_d(0, 16); request.set_d(1, 16); request.set_d(2, 2);
    request.x[2] = placed; request.x[3] = placed + 16;
    const auto provided = f.send(glyph, "imageForProposedSize:scaleFactor:imageOffset:imageSize:", request).x0;
    const auto at = [&f, placed](unsigned i) { return std::bit_cast<double>(f.engine.read64(placed + i * 8)); };
    require(provided && call(cg, "_CGImageGetWidth", {provided}) == 32 && at(2) == 16 && at(3) == 16 && at(0) == 0, "imageForProposedSize:...");

    // CoreText: the glyph's square on the baseline, and its pixels where it is drawn.
    CallRegs size;
    size.set_d(0, 20);
    const auto font = f.send(f.cls("NSFont"), "systemFontOfSize:", size).x0;
    CallRegs bounds_query;
    bounds_query.x[0] = font; bounds_query.x[1] = glyph;
    const auto bounds = regs(ct, "_CTFontGetTypographicBoundsForAdaptiveImageProvider", bounds_query);
    const double ascent = std::abs(f.send(font, "ascender").d(0)), descent = std::abs(f.send(font, "descender").d(0));
    require(std::abs(bounds.d(2) - (ascent + descent)) < 0.01 && bounds.d(2) == bounds.d(3) && std::abs(bounds.d(1) + descent) < 0.01,
            "CTFontGetTypographicBoundsForAdaptiveImageProvider");
    const auto canvas = call(cg, "_CGBitmapContextCreate", {0, 64, 64, 8, 256, space, 2 | 0x2000});
    CallRegs draw;
    draw.x[0] = font; draw.x[1] = glyph; draw.x[2] = canvas;
    draw.set_d(0, 10); draw.set_d(1, 20);
    static_cast<void>(regs(ct, "_CTFontDrawImageFromAdaptiveImageProviderAtPoint", draw));
    const auto data = call(cg, "_CGBitmapContextGetData", {canvas});
    // Bottom-left origin: the square spans x 10..10+side, y 20-descent..20+ascent; row 0 is the top.
    const auto pixel = [&](int x, int y_up) { return f.engine.read32(data + static_cast<Address>((63 - y_up) * 256 + x * 4)); };
    const auto inside = pixel(10 + static_cast<int>(bounds.d(2) / 2), 20 + static_cast<int>(ascent / 2));
    require(((inside >> 16) & 0xff) > 200 && (inside & 0xff) < 40, "the glyph drawn red");
    require(pixel(4, 4) == 0, "nothing drawn outside it");

    const auto text_view = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {100, 50}});
    static_cast<void>(f.id(text_view, "setSupportsAdaptiveImageFormat:", {1}));
    require(f.yes(text_view, "supportsAdaptiveImageFormat"), "-supportsAdaptiveImageFormat");
}

// ---- small additions -------------------------------------------------------------------------------
void small_additions(Fixture& f) {
    journal.clear();
    const auto picture = f.id(f.id(f.cls("NSImage"), "alloc"), "initWithSize:", {});
    const auto target = f.target("small");
    const auto image_button = f.id(f.cls("NSButton"), "buttonWithImage:target:action:", {picture, target, f.objc.selector("acted:")});
    require(f.id(image_button, "image") == picture && f.id(image_button, "imagePosition") == 1 && f.id(image_button, "target") == target, "+buttonWithImage:target:action:");
    const auto red = f.id(f.cls("NSColor"), "redColor");
    static_cast<void>(f.id(image_button, "setContentTintColor:", {red}));
    require(f.id(image_button, "contentTintColor") == red, "-contentTintColor");
    const auto cell = f.id(image_button, "cell");
    require(f.id(cell, "highlightsBy") == 6 && f.id(cell, "showsStateBy") == 0, "push button masks");
    static_cast<void>(f.id(image_button, "setButtonType:", {3}));
    require(f.id(cell, "highlightsBy") == 1 && f.id(cell, "showsStateBy") == 1, "switch masks");
    static_cast<void>(f.id(cell, "setHighlightsBy:", {0}));
    require(f.id(cell, "highlightsBy") == 0, "-setHighlightsBy:");
    // NSMenu.
    const auto menu = f.id(f.id(f.cls("NSMenu"), "alloc"), "initWithTitle:", {f.str("M")});
    static_cast<void>(f.id(menu, "addItemWithTitle:action:keyEquivalent:", {f.str("Last"), 0, f.str("")}));
    const auto inserted = f.id(menu, "insertItemWithTitle:action:keyEquivalent:atIndex:", {f.str("First"), 0, f.str("f"), 0});
    require(f.text(f.id(inserted, "title")) == "First" && f.id(menu, "itemAtIndex:", {0}) == inserted && f.integer(menu, "numberOfItems") == 2, "menu insertion");
    // NSProgress file-operation properties.
    const auto progress = f.id(f.cls("NSProgress"), "progressWithTotalUnitCount:", {10});
    static_cast<void>(f.id(progress, "setKind:", {f.str("NSProgressKindFile")}));
    static_cast<void>(f.id(progress, "setFileOperationKind:", {f.str("NSProgressFileOperationKindCopying")}));
    static_cast<void>(f.id(progress, "setFileTotalCount:", {f.cf.integer(5)}));
    static_cast<void>(f.id(progress, "setFileCompletedCount:", {f.cf.integer(2)}));
    static_cast<void>(f.id(progress, "setCancellable:", {0}));
    require(f.text(f.id(progress, "kind")) == "NSProgressKindFile" && f.text(f.id(progress, "fileOperationKind")) == "NSProgressFileOperationKindCopying" &&
                f.cf.number_value(f.id(progress, "fileTotalCount")).value_or(0) == 5 &&
                f.cf.number_value(f.id(f.id(progress, "userInfo"), "objectForKey:", {f.str("NSProgressFileCompletedCountKey")})).value_or(0) == 2,
            "NSProgress file properties");
    static_cast<void>(f.id(progress, "cancel"));
    require(!f.yes(progress, "isCancellable") && !f.yes(progress, "isCancelled"), "a progress that cannot be cancelled");
    // NSScroller parts and the slider's bar.
    const auto bar = f.with_rect(f.id(f.cls("NSScroller"), "alloc"), "initWithFrame:", {{0, 0}, {15, 100}});
    static_cast<void>(f.with_double(bar, "setKnobProportion:", 0.5));
    static_cast<void>(f.with_double(bar, "setDoubleValue:", 1.0));
    const auto knob = f.send(bar, "rectForPart:", [] { CallRegs r; r.x[2] = 2; return r; }());
    const auto slot = f.send(bar, "rectForPart:", [] { CallRegs r; r.x[2] = 6; return r; }());
    require(slot.d(1) == 3 && slot.d(3) == 94 && knob.d(3) == 47 && knob.d(1) == 50, "scroller parts");
    const auto slider = f.with_rect(f.id(f.cls("NSSlider"), "alloc"), "initWithFrame:", {{0, 0}, {100, 24}});
    const auto bar_rect = f.send(f.id(slider, "cell"), "barRectFlipped:", [] { CallRegs r; r.x[2] = 1; return r; }());
    require(bar_rect.d(0) == 10 && bar_rect.d(2) == 80, "-barRectFlipped:");
    // A text field that sends its action when editing ends otherwise than by Return.
    f.describe = [&f](Address sender) { return f.text(f.id(sender, "stringValue")); };
    const auto field = f.with_rect(f.id(f.cls("NSTextField"), "alloc"), "initWithFrame:", {{10, 10}, {150, 22}});
    static_cast<void>(f.id(f.id(field, "cell"), "setSendsActionOnEndEditing:", {1}));
    static_cast<void>(f.id(field, "setTarget:", {target}));
    static_cast<void>(f.id(field, "setAction:", {f.objc.selector("acted:")}));
    const auto window = f.make_window({{0, 0}, {200, 50}});
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {field}));
    f.show(window);
    f.click(window, {50, 21});
    const auto editor = f.id(field, "currentEditor");
    require(editor != 0, "editing");
    static_cast<void>(f.id(editor, "insertText:", {f.str("typed")}));
    static_cast<void>(f.id(editor, "insertTab:", {0}));
    require(log_has("small:typed"), "the action on end editing: " + joined());
    journal.clear();
    f.click(window, {50, 21});
    static_cast<void>(f.id(f.id(field, "currentEditor"), "cancelOperation:", {0}));
    require(journal.empty(), "a cancelled edit sent the action");
    static_cast<void>(f.id(window, "close"));
    // Font family members and the font manager's selection.
    const auto fonts = f.id(f.cls("NSFontManager"), "sharedFontManager");
    const auto members = f.id(fonts, "availableMembersOfFontFamily:", {f.str("Helvetica")});
    require(members && f.integer(members, "count") >= 1 && f.integer(f.id(members, "objectAtIndex:", {0}), "count") == 4,
            "-availableMembersOfFontFamily:");
    require(f.id(fonts, "availableMembersOfFontFamily:", {f.str("No Such Family Here")}) == 0, "an unknown family has no members");
    const auto chosen = f.with_double(f.cls("NSFont"), "systemFontOfSize:", 17);
    static_cast<void>(f.id(fonts, "setSelectedFont:isMultiple:", {chosen, 0}));
    require(f.id(fonts, "selectedFont") == chosen, "the font manager's selected font");
    // NSTouch answers its API (no touches are delivered).
    require(f.objc.responds(f.id(f.cls("NSTouch"), "alloc"), f.objc.selector("normalizedPosition")), "NSTouch");
}

// ---- appearance: push buttons in dark-aqua and aqua windows -------------------------------------
// Pixels of the title area brighter / darker than a threshold.
std::pair<std::size_t, std::size_t> light_and_dark(Fixture& f, Address window, gui::Rect rect) {
    static_cast<void>(f.next_event());
    std::size_t light = 0, dark = 0;
    for (double y = rect.origin.y; y < rect.origin.y + rect.size.height; y += 0.5)
        for (double x = rect.origin.x; x < rect.origin.x + rect.size.width; x += 0.5) {
            const auto v = f.server.pixel(f.id(window, "windowNumber"), x, y);
            const auto luma = (v[0] + v[1] + v[2]) / 3;
            if (luma > 200) ++light;
            if (luma < 60) ++dark;
        }
    return {light, dark};
}

void appearances(Fixture& f) {
    const auto dark_aqua = f.id(f.cls("NSAppearance"), "appearanceNamed:", {f.str("NSAppearanceNameDarkAqua")});
    const auto aqua = f.id(f.cls("NSAppearance"), "appearanceNamed:", {f.str("NSAppearanceNameAqua")});
    const auto make = [&](Address appearance, Address background) {
        const auto window = f.make_window({{0, 0}, {300, 80}});
        static_cast<void>(f.id(window, "setAppearance:", {appearance}));
        static_cast<void>(f.id(window, "setBackgroundColor:", {background}));
        const auto plain = f.with_rect(f.id(f.cls("NSButton"), "alloc"), "initWithFrame:", {{10, 40}, {280, 32}});
        static_cast<void>(f.id(plain, "setTitle:", {f.str("MMMMMMMMMMMMMMMMMMMM")}));
        // A title coloured with the semantic control text colour (taken
        // outside drawing, as applications do when they build titles).
        const auto semantic = f.with_rect(f.id(f.cls("NSButton"), "alloc"), "initWithFrame:", {{10, 4}, {280, 32}});
        const auto attributes = f.cf.dictionary(std::vector<std::pair<Address, Address>>{{f.str("NSColor"), f.id(f.cls("NSColor"), "controlTextColor")}});
        const auto title = f.id(f.id(f.cls("NSAttributedString"), "alloc"), "initWithString:attributes:", {f.str("MMMMMMMMMMMMMMMMMMMM"), attributes});
        static_cast<void>(f.id(semantic, "setAttributedTitle:", {title}));
        static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {plain}));
        static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {semantic}));
        f.show(window);
        return window;
    };
    // The text band of each button (inside the bezel, around the title).
    const gui::Rect top_title{{60, 50}, {180, 10}}, bottom_title{{60, 14}, {180, 10}};
    const auto black = f.id(f.cls("NSColor"), "blackColor"), white = f.id(f.cls("NSColor"), "whiteColor");
    const auto dark_window = make(dark_aqua, black);
    for (const auto& band : {top_title, bottom_title}) {
        const auto [light, dark] = light_and_dark(f, dark_window, band);
        require(light > 150 && dark < light, "dark appearance: light title text on the dark bezel (light " + std::to_string(light) +
                                                ", dark " + std::to_string(dark) + ")");
    }
    // The bezel is a dark face, not the light one.
    const auto face = f.pixel(dark_window, 20, 56);
    require(face[0] < 120 && face[1] < 120 && face[2] < 120, "dark appearance: a dark bezel face " + bgra_text(face));
    const auto light_window = make(aqua, white);
    for (const auto& band : {top_title, bottom_title}) {
        const auto [light, dark] = light_and_dark(f, light_window, band);
        require(dark > 150, "aqua appearance: dark title text (dark " + std::to_string(dark) + ", light " + std::to_string(light) + ")");
    }
    // The same semantic colour drew light in one window and dark in the other.
    require(f.id(f.cls("NSColor"), "controlTextColor") == f.id(f.cls("NSColor"), "controlTextColor"), "one shared dynamic colour");
    static_cast<void>(f.id(dark_window, "close"));
    static_cast<void>(f.id(light_window, "close"));

    // A text view with default colours in a scroll view of a dark window: a
    // dark background, light text.
    const auto text_window = f.make_window({{0, 0}, {300, 120}});
    static_cast<void>(f.id(text_window, "setAppearance:", {dark_aqua}));
    static_cast<void>(f.id(text_window, "setBackgroundColor:", {black}));
    const auto scroll = f.with_rect(f.id(f.cls("NSScrollView"), "alloc"), "initWithFrame:", {{10, 10}, {280, 100}});
    static_cast<void>(f.id(scroll, "setHasVerticalScroller:", {1}));
    const auto text = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {265, 100}});
    static_cast<void>(f.id(text, "setString:", {f.str("MMMMMMMMMMMMMMMMMMMM MMMMMMMMMM\nMMMMMMMMMMMMMMMMMMMM MMMMMMMMMM")}));
    static_cast<void>(f.id(scroll, "setDocumentView:", {text}));
    static_cast<void>(f.id(f.id(text_window, "contentView"), "addSubview:", {scroll}));
    f.show(text_window);
    const auto background = f.pixel(text_window, 200, 30);
    require(background[0] < 80 && background[1] < 80 && background[2] < 80, "dark text view background " + bgra_text(background));
    {
        const auto [light, dark] = light_and_dark(f, text_window, {{14, 92}, {200, 14}});
        require(light > 150 && dark > light, "light text on the dark text view (light " + std::to_string(light) + ", dark " + std::to_string(dark) + ")");
    }
    // Semantic background colours given to the text view and its clip view
    // follow the dark window too.
    static_cast<void>(f.id(text, "setBackgroundColor:", {f.id(f.cls("NSColor"), "textBackgroundColor")}));
    static_cast<void>(f.id(text, "setTextColor:", {f.id(f.cls("NSColor"), "textColor")}));
    static_cast<void>(f.id(f.id(scroll, "contentView"), "setBackgroundColor:", {f.id(f.cls("NSColor"), "textBackgroundColor")}));
    static_cast<void>(f.id(text, "setNeedsDisplay:", {1}));
    const auto semantic_background = f.pixel(text_window, 200, 30);
    require(semantic_background[0] < 80 && semantic_background[2] < 80, "textBackgroundColor in the dark window " + bgra_text(semantic_background));
    {
        const auto [light, dark] = light_and_dark(f, text_window, {{14, 92}, {200, 14}});
        require(light > 150, "textColor in the dark window (light " + std::to_string(light) + ")");
    }
    // A colour taken outside drawing resolves for the application's
    // appearance, whatever window drew last (the nib loader copies archived
    // catalog colours this way).
    static_cast<void>(f.id(f.app, "setAppearance:", {dark_aqua}));
    const auto light_again = make(aqua, white);   // an aqua window draws last
    const auto taken = f.send(f.id(f.cls("NSColor"), "textBackgroundColor"), "redComponent").d(0);
    require(taken < 0.3, "textBackgroundColor taken outside drawing follows the dark application: " + std::to_string(taken));
    static_cast<void>(f.id(f.app, "setAppearance:", {aqua}));
    require(f.send(f.id(f.cls("NSColor"), "textBackgroundColor"), "redComponent").d(0) > 0.9, "and the aqua application");
    static_cast<void>(f.id(light_again, "close"));
    static_cast<void>(f.id(text_window, "close"));
}

// ---- a text view in a scroll view: width, wrapping, scroller -----------------------------------
void scrolling_text(Fixture& f) {
    // As QLab.nib's license box: a bezel-bordered scroll view with a legacy
    // vertical scroller; the text view sized to the clip view, width and
    // height sizable.
    const auto window = f.make_window({{0, 0}, {720, 200}});
    // On a 1x display, as the integrator's capture: text is hinted at 13 pixels.
    f.server.change_backing_scale(f.id(window, "windowNumber"), 1);
    const auto scroll = f.with_rect(f.id(f.cls("NSScrollView"), "alloc"), "initWithFrame:", {{20, 20}, {678, 146}});
    static_cast<void>(f.id(scroll, "setBorderType:", {2}));
    static_cast<void>(f.id(scroll, "setHasVerticalScroller:", {1}));
    static_cast<void>(f.id(scroll, "setAutohidesScrollers:", {0}));
    const auto text = f.with_rect(f.id(f.cls("NSTextView"), "alloc"), "initWithFrame:", {{0, 0}, {676, 144}});
    static_cast<void>(f.id(text, "setAutoresizingMask:", {0x12}));
    static_cast<void>(f.id(scroll, "setDocumentView:", {text}));
    static_cast<void>(f.id(f.id(window, "contentView"), "addSubview:", {scroll}));
    // The text arrives through the storage (as an RTF document would).
    // The first paragraph is one line of short words whose hinted advances
    // at 13 pixels (Segoe UI's space, E and M round up by 0.3 to 0.45) are
    // wider than their measured outline widths: drawn as one run, the line
    // would end some 30 points past its laid-out end.
    std::string first;
#ifdef _WIN32
    constexpr int first_words = 28;
#else
    constexpr int first_words = 26;
#endif
    for (int i = 0; i < first_words; ++i) first += i ? " ME" : "ME";
    std::string body = first + "\n";
    const char* const sentences[] = {"NOTICE TO USER: PLEASE READ THIS AGREEMENT CAREFULLY. ",
                                     "BY COPYING, INSTALLING, OR USING ALL OR ANY PORTION OF THE SOFTWARE, ",
                                     "YOU ACCEPT ALL THE TERMS AND CONDITIONS OF THIS AGREEMENT. ",
                                     "IF YOU DO NOT AGREE TO THE TERMS OF THIS AGREEMENT, DO NOT INSTALL, COPY OR USE THE SOFTWARE. ",
                                     "THIS AGREEMENT IS ENFORCEABLE AGAINST YOU AND ANY LEGAL ENTITY THAT OBTAINED THE SOFTWARE. "};
    for (int i = 0; i < 60; ++i) body += sentences[(i * 3) % 5];
    const auto attributed = f.id(f.id(f.cls("NSAttributedString"), "alloc"), "initWithString:", {f.str(body)});
    static_cast<void>(f.id(f.id(text, "textStorage"), "setAttributedString:", {attributed}));
    static_cast<void>(f.id(text, "setFont:", {f.with_double(f.cls("NSFont"), "systemFontOfSize:", 13)}));
    f.show(window);
    const auto clip = f.id(scroll, "contentView");
    const auto clip_frame = f.send(clip, "frame");
    const auto text_frame = f.send(text, "frame");
    const auto content = f.send(scroll, "contentSize");
    require(clip_frame.d(2) == 661 && content.d(0) == 661, "the clip view excludes the border and the scroller: " + std::to_string(clip_frame.d(2)));
    require(text_frame.d(2) <= clip_frame.d(2), "the text view fits the clip view: " + std::to_string(text_frame.d(2)));
    require(text_frame.d(3) > clip_frame.d(3) * 2, "the text view grew to its text: " + std::to_string(text_frame.d(3)));
    // The container follows the text view's width (widthTracksTextView).
    const auto container = f.id(text, "textContainer");
    require(f.yes(container, "widthTracksTextView"), "the container tracks the text view's width");
    // Nothing is drawn under the scroller: its column shows the scroller.
    const auto scroller = f.id(scroll, "verticalScroller");
    require(f.send(scroller, "knobProportion").d(0) < 0.5 && !f.yes(scroller, "isHidden"), "the scroller knob reflects the overflow");
    const auto knob = f.send(scroller, "rectForPart:", [] { CallRegs r; r.x[2] = 2; return r; }());
    require(knob.d(3) > 10 && knob.d(3) < 70, "a knob of the visible part: " + std::to_string(knob.d(3)));
    // Pixels: the scroller's track and knob in its column, no text there.
    const auto scroller_frame = f.send(scroller, "frame");
    const double column_x = 20 + scroller_frame.d(0) + scroller_frame.d(2) / 2;
    const auto track = f.pixel(window, column_x, 20 + 10);                     // the bottom of the track (flipped scroll view)
    const auto knob_pixel = f.pixel(window, column_x, 20 + 146 - 1 - 3 - knob.d(3) / 2);   // the knob at the top
    require(track != knob_pixel && knob_pixel[0] < 220, "the knob is drawn over the track: " + bgra_text(track) + " " + bgra_text(knob_pixel));
    const auto edge = f.pixel(window, 20 + scroller_frame.d(0) + 0.25, 20 + 10);   // the track's separator line
    require(edge[0] < 240, "the scroller track's edge is drawn: " + bgra_text(edge));
    // No text runs into the scroller column.
    const gui::Rect column{{20 + scroller_frame.d(0) + 2, 20 + 4}, {scroller_frame.d(2) - 4, 140}};
    const auto [light_column, dark_column] = light_and_dark(f, window, column);
    require(dark_column == 0, "text drawn under the scroller: " + std::to_string(dark_column));
    static_cast<void>(light_column);
    // Lines sit inside the line fragment padding (5 points) on both sides:
    // ink in the body, none in the leading or trailing padding of the clip.
    require(f.send(container, "lineFragmentPadding").d(0) == 5, "the default line fragment padding");
    const double clip_left = 20 + 1;   // the bezel border
    const auto [light_body, dark_body] = light_and_dark(f, window, {{clip_left + 40, 20 + 4}, {500, 130}});
    require(dark_body > 100, "the text is drawn: " + std::to_string(dark_body));
    static_cast<void>(light_body);
    // Glyphs stay where the layout puts them: the first line's ink ends at
    // the caret position after its last character (its top 13 points).
    {
        CallRegs registers;
        registers.x[2] = first.size();
        const auto caret = f.send(text, "_alchemyCaretRect:", registers);
        const auto number = f.id(window, "windowNumber");
        const double top = 20 + 146 - 1;   // the clip's top edge (window coordinates grow upward)
        double ink_end = 0;
        for (double y = top - 15; y < top - 2; y += 0.5)
            for (double x = clip_left; x < clip_left + clip_frame.d(2); x += 0.5) {
                const auto v = f.server.pixel(number, x, y);
                if ((v[0] + v[1] + v[2]) / 3 < 160) ink_end = std::max(ink_end, x - clip_left);
            }
        require(caret.d(0) > 500 && caret.d(0) < 651, "the first line is long: " + std::to_string(caret.d(0)));
        // (Within a word the drawn glyphs may run a little past their
        // measured advances; the line's padding absorbs that.)
        require(ink_end <= caret.d(0) + 2, "the line's glyphs run past its laid-out end: ink to " + std::to_string(ink_end) +
                                                 ", line end " + std::to_string(caret.d(0)));
    }
    // Every sample of a 4-point band in each padding is the plain background
    // (8 x 260 samples at half-point steps).
    const auto [light_lead, dark_lead] = light_and_dark(f, window, {{clip_left, 20 + 4}, {4, 130}});
    require(light_lead == 8 * 260, "text drawn in the leading padding: " + std::to_string(8 * 260 - light_lead));
    static_cast<void>(dark_lead);
    const auto [light_trail, dark_trail] = light_and_dark(f, window, {{clip_left + clip_frame.d(2) - 4, 20 + 4}, {4, 130}});
    require(light_trail == 8 * 260, "text drawn in the trailing padding, toward the scroller: " + std::to_string(8 * 260 - light_trail));
    static_cast<void>(dark_trail);
    static_cast<void>(f.id(window, "close"));
}

} // namespace

int main() {
    try {
        Fixture f;
        segmented_controls(f);
        path_controls(f);
        search_fields(f);
        date_pickers(f);
        color_wells(f);
        switches_and_levels(f);
        token_fields(f);
        browsers(f);
        matrices(f);
        text_system(f);
        text_layout(f);
        text_actions(f);
        fonts_and_fields(f);
        text_tabs(f);
        tables(f);
        collection_views(f);
        diffable_sources(f);
        compositional(f);
        table_bindings(f);
        qlab_classes(f);
        rulers(f);
        accessibility(f);
        ax_client(f);
        adaptive_image_glyphs(f);
        small_additions(f);
        appearances(f);
        scrolling_text(f);
        nib_decoding(f);
    } catch (const std::exception& error) {
        std::cerr << "alchemy_gui_appkit_controls_behaviour: " << error.what() << '\n';
        return 1;
    }
    std::cout << "alchemy_gui_appkit_controls_behaviour: passed\n";
    return 0;
}
