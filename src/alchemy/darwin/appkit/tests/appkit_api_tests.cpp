// AppKit public-API coverage tests (the frameworks wave): every provider
// installed as run_program does (alchemy/darwin_providers.hpp) over the fake
// window server, and the methods added for the selectors real applications
// send: responders, cells and controls, views, windows, menus, images,
// alerts and panels, pasteboards, cursors, the text view's actions, and the
// container views and controllers. Native classes stand in for guest
// subclasses, so calls go through ObjcRuntime::send.
#include "alchemy/darwin/appkit/appkit_internal.hpp"
#include "alchemy/darwin/appkit/c_functions.hpp"
#include "alchemy/darwin/appkit/tests/fake_window_server.hpp"
#include "alchemy/darwin/coregraphics/quartz2d.hpp"
#include "alchemy/gui/tests/fill_fixture.hpp"

#include <bit>
#include <chrono>
#include <optional>
#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {
namespace gui = alchemy::gui;
namespace appkit = alchemy::gui::appkit;
using Address = std::uint64_t;
using alchemy::CallRegs;
using alchemy::CallResult;
using transmute::CpuState;
using transmute::GuestMemory;
using fill_test::require;

std::vector<std::string> journal;
bool logged(const std::string& entry) { return std::find(journal.begin(), journal.end(), entry) != journal.end(); }
bool near(double a, double b) { return std::abs(a - b) < 1e-6; }

// The fake window server is AppKit's before any provider installs.
struct ServerFirst {
    gui::testing::FakeWindowServer server;
    ServerFirst() {
        appkit::set_window_server_override(&server);
        gui::quartz2d::set_screens_override([this] { return server.screens(); });
    }
    ~ServerFirst() {
        appkit::set_window_server_override(nullptr);
        gui::quartz2d::set_screens_override({});
        appkit::set_alert_presenter_override({});
    }
};

struct Fixture : ServerFirst, fill_test::Fixture {
    Address app{};
    Fixture() { app = id(cls("NSApplication"), "sharedApplication"); }
    CallResult msg(Address receiver, std::string_view selector, CallRegs registers = {}) {
        return objc.send(receiver, objc.selector(selector), std::move(registers));
    }
    Address id(Address receiver, std::string_view selector, std::initializer_list<Address> arguments = {}) {
        CallRegs registers;
        unsigned index = 2;
        for (const auto value : arguments) registers.x[index++] = value;
        return msg(receiver, selector, registers).x0;
    }
    Address str(std::string_view text) { return cf.string(text); }
    Address array(const std::vector<Address>& values) { return cf.array(values); }
    std::string text(Address object) { return object ? cf.utf8(object) : std::string("(nil)"); }
    Address alloc_init(std::string_view name) { return id(id(cls(name), "alloc"), "init"); }
    Address with_rect(Address receiver, std::string_view selector, gui::Rect rect, std::initializer_list<Address> arguments = {}) {
        CallRegs registers;
        appkit::put_rect(registers, 0, rect);
        unsigned index = 2;
        for (const auto value : arguments) registers.x[index++] = value;
        return msg(receiver, selector, registers).x0;
    }
    Address view(gui::Rect frame, std::string_view name = "NSView") { return with_rect(id(cls(name), "alloc"), "initWithFrame:", frame); }
    Address window(gui::Rect content, std::uint64_t style = 1 | 2 | 8) {   // titled, closable, resizable
        CallRegs registers;
        appkit::put_rect(registers, 0, content);
        registers.x[2] = style;
        registers.x[3] = 2;   // NSBackingStoreBuffered
        registers.x[4] = 0;
        const auto made = msg(id(cls("NSWindow"), "alloc"), "initWithContentRect:styleMask:backing:defer:", registers).x0;
        static_cast<void>(id(made, "setReleasedWhenClosed:", {0}));
        return made;
    }
    Address subclass(std::string name, std::string_view super) { return objc.register_native_class(std::move(name), cls(super), 8); }
    void add(Address target, std::string name, transmute::GuestCallHandler handler, std::string types = "v@:@", bool class_method = false) {
        static_cast<void>(objc.add_native_method(target, std::move(name), std::move(handler), class_method, std::move(types)));
    }
    gui::Rect rect(const CallResult& r) { return {{r.d(0), r.d(1)}, {r.d(2), r.d(3)}}; }
    void spin() {
        if (auto* loop = appkit::run_loop_or_null()) static_cast<void>(loop->run_once("kCFRunLoopDefaultMode", 0.05, false));
    }
};

void responders_and_cells(Fixture& f) {
    // NSResponder's menu and restorable state.
    const auto plain = f.view({{0, 0}, {10, 10}});
    const auto menu = f.alloc_init("NSMenu");
    static_cast<void>(f.id(plain, "setMenu:", {menu}));
    require(f.id(plain, "menu") == menu, "-[NSResponder setMenu:] / -menu");
    require(f.id(plain, "validRequestorForSendType:returnType:", {f.str("public.utf8-plain-text"), 0}) == 0,
            "a responder chain without services answers no requestor");
    const auto restorable = f.subclass("ApiRestorableView", "NSView");
    f.add(restorable, "restorableStateKeyPaths", [&f](CpuState& s, GuestMemory&) { s.x[0] = f.array({f.str("toolTip")}); }, "@@:", true);
    const auto coder_class = f.subclass("ApiCoder", "NSObject");
    f.add(coder_class, "encodeObject:forKey:", [&f](CpuState& s, GuestMemory&) { journal.push_back("encode " + f.text(s.x[3]) + "=" + f.text(s.x[2])); }, "v@:@@");
    f.add(coder_class, "containsValueForKey:", [](CpuState& s, GuestMemory&) { s.x[0] = 1; }, "B@:@");
    f.add(coder_class, "decodeObjectForKey:", [&f](CpuState& s, GuestMemory&) { s.x[0] = f.str("restored"); }, "@@:@");
    const auto restoring = f.view({{0, 0}, {10, 10}}, "ApiRestorableView");
    static_cast<void>(f.id(restoring, "setToolTip:", {f.str("saved")}));
    const auto coder = f.alloc_init("ApiCoder");
    static_cast<void>(f.id(restoring, "encodeRestorableStateWithCoder:", {coder}));
    require(logged("encode toolTip=saved"), "restorable key paths are encoded");
    static_cast<void>(f.id(restoring, "restoreStateWithCoder:", {coder}));
    require(f.text(f.id(restoring, "toolTip")) == "restored", "restorable key paths are restored");

    // NSCell.
    const auto a = f.id(f.id(f.cls("NSCell"), "alloc"), "initTextCell:", {f.str("apple")});
    const auto b = f.id(f.id(f.cls("NSCell"), "alloc"), "initTextCell:", {f.str("banana")});
    require(static_cast<std::int64_t>(f.id(a, "compare:", {b})) == -1, "-[NSCell compare:] orders by string value");
    static_cast<void>(f.id(a, "setMenu:", {menu}));
    require(f.id(a, "menu") == menu, "-[NSCell menu]");
    require(static_cast<std::int64_t>(f.id(a, "baseWritingDirection")) == -1, "cells start with the natural writing direction");
    static_cast<void>(f.id(a, "setBaseWritingDirection:", {1}));
    static_cast<void>(f.id(a, "setUserInterfaceLayoutDirection:", {1}));
    static_cast<void>(f.id(a, "setBackgroundStyle:", {1}));
    require(f.id(a, "baseWritingDirection") == 1 && f.id(a, "userInterfaceLayoutDirection") == 1 && f.id(a, "backgroundStyle") == 1 &&
                f.id(a, "interiorBackgroundStyle") == 1, "cell direction and background style");
    require((f.id(a, "allowsUndo") & 0xff) == 1, "cells allow undo by default");
    static_cast<void>(f.id(a, "setEditable:", {1}));
    require((f.id(a, "acceptsFirstResponder") & 0xff) == 1, "an editable cell accepts first responder");
    static_cast<void>(f.id(a, "setRefusesFirstResponder:", {1}));
    require((f.id(a, "acceptsFirstResponder") & 0xff) == 0, "a cell that refuses first responder does not accept it");

    // NSControl.
    const auto button = f.view({{0, 0}, {80, 30}}, "NSButton");
    static_cast<void>(f.id(button, "setTag:", {7}));
    require(f.id(button, "selectedTag") == 7, "-[NSControl selectedTag] is the selected cell's tag");
    static_cast<void>(f.id(button, "setBaseWritingDirection:", {1}));
    require(f.id(f.id(button, "cell"), "baseWritingDirection") == 1, "the control's writing direction is its cell's");
    const auto field = f.view({{0, 0}, {80, 22}}, "NSTextField");
    const auto delegate_class = f.subclass("ApiFieldDelegate", "NSObject");
    f.add(delegate_class, "control:textShouldBeginEditing:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:@@");
    const auto delegate = f.alloc_init("ApiFieldDelegate");
    require((f.id(field, "textShouldBeginEditing:", {0}) & 0xff) == 1, "editing begins when the delegate does not object");
    static_cast<void>(f.id(field, "setDelegate:", {delegate}));
    require((f.id(field, "textShouldBeginEditing:", {0}) & 0xff) == 0, "the delegate's -control:textShouldBeginEditing: decides");
    require((f.id(field, "textShouldEndEditing:", {0}) & 0xff) == 1, "a delegate without -control:textShouldEndEditing: agrees");
}

void views(Fixture& f) {
    const auto journaling = f.subclass("ApiHidingView", "NSView");
    for (const auto* name : {"viewDidHide", "viewDidUnhide"}) {
        const std::string selector = name;
        f.add(journaling, selector, [selector](CpuState& s, GuestMemory&) { journal.push_back(selector + " " + std::to_string(s.x[0])); }, "v@:");
    }
    const auto parent = f.view({{0, 0}, {100, 100}}, "ApiHidingView");
    const auto child = f.view({{0, 0}, {10, 10}}, "ApiHidingView");
    const auto hidden_child = f.view({{0, 0}, {10, 10}}, "ApiHidingView");
    static_cast<void>(f.id(parent, "addSubview:", {child}));
    static_cast<void>(f.id(parent, "addSubview:", {hidden_child}));
    static_cast<void>(f.id(hidden_child, "setHidden:", {1}));
    journal.clear();
    static_cast<void>(f.id(parent, "setHidden:", {1}));
    require(logged("viewDidHide " + std::to_string(parent)) && logged("viewDidHide " + std::to_string(child)),
            "-viewDidHide reaches the view and its visible descendants");
    require(!logged("viewDidHide " + std::to_string(hidden_child)), "a descendant hidden itself hears nothing");
    static_cast<void>(f.id(parent, "setHidden:", {0}));
    require(logged("viewDidUnhide " + std::to_string(child)), "-viewDidUnhide on unhiding");

    static_cast<void>(f.id(child, "setUserInterfaceLayoutDirection:", {1}));
    require(f.id(child, "userInterfaceLayoutDirection") == 1, "views keep their layout direction");
    require(f.id(child, "animationForKey:", {f.str("frameOrigin")}) == 0, "no animation by default");
    const auto animation = f.alloc_init("NSObject");
    const std::vector<std::pair<Address, Address>> entries{{f.str("frameOrigin"), animation}};
    static_cast<void>(f.id(child, "setAnimations:", {f.cf.dictionary(entries)}));
    require(f.id(child, "animationForKey:", {f.str("frameOrigin")}) == animation, "-animationForKey: answers the view's animations");

    // Safe area under the titlebar of a full-size content window.
    const auto plain_window = f.window({{100, 100}, {300, 200}});
    const auto content = f.id(plain_window, "contentView");
    auto insets = f.msg(content, "safeAreaInsets");
    require(near(insets.d(0), 0), "no safe-area inset without a full-size content view");
    const auto full = f.window({{100, 100}, {300, 200}}, 1 | 2 | 8 | (1ULL << 15));
    const auto full_content = f.id(full, "contentView");
    insets = f.msg(full_content, "safeAreaInsets");
    require(insets.d(0) >= 0 && near(insets.d(1), 0) && near(insets.d(2), 0), "safe-area insets of a full-size content view");

    // Backing alignment: inward edges at 2x.
    const auto aligned = appkit::backing_aligned({{0.3, 0.3}, {10.4, 10.4}}, 2, 0xF);   // NSAlignAllEdgesInward
    require(near(aligned.origin.x, 0.5) && near(aligned.size.width, 10.0), "inward edges at scale 2");
    const auto outward = appkit::backing_aligned({{0.3, 0.3}, {10.4, 10.4}}, 1, 0xF00);   // NSAlignAllEdgesOutward
    require(near(outward.origin.x, 0) && near(outward.size.width, 11), "outward edges at scale 1");
    const auto nearest = appkit::backing_aligned({{0.4, 0.6}, {9.2, 9.2}}, 1, (1ULL << 16) | (1ULL << 17) | (1ULL << 20) | (1ULL << 21));
    require(near(nearest.origin.x, 0) && near(nearest.origin.y, 1) && near(nearest.size.width, 9), "nearest origin and size");
    const auto in_view = f.rect(f.msg(full_content, "backingAlignedRect:options:", [] {
        CallRegs r; appkit::put_rect(r, 0, {{1.2, 1.2}, {5.5, 5.5}}); r.x[2] = 0xF00; return r; }()));
    require(in_view.size.width >= 5.5 && in_view.origin.x <= 1.2, "-[NSView backingAlignedRect:options:] covers the rect outward");
}

void windows(Fixture& f) {
    const auto target = f.window({{200, 200}, {400, 300}});
    static_cast<void>(f.id(target, "makeKeyAndOrderFront:", {0}));
    const auto kit = appkit::instance();
    const auto id = kit->window_state(target)->id;
    CallRegs ratio;
    appkit::put_size(ratio, 0, {16, 9});
    static_cast<void>(f.msg(target, "setContentAspectRatio:", ratio));
    const auto resized = kit->will_resize(id, {800, 100});
    require(near(resized.width, 800) && near(resized.height, 450), "the content aspect ratio derives the height while resizing");
    static_cast<void>(f.msg(target, "setAspectRatio:", ratio));
    const auto kept = f.msg(target, "contentAspectRatio");
    require(near(kept.d(0), 0) && near(kept.d(1), 0), "-setAspectRatio: replaces the content aspect ratio");

    // Constraining to the screen: the top edge comes down onto the visible frame.
    const auto screen = f.id(target, "screen");
    const auto visible = f.rect(f.msg(screen, "visibleFrame"));
    const gui::Rect high{{0, visible.origin.y + visible.size.height}, {100, 100}};
    const auto constrained = f.rect(f.msg(target, "constrainFrameRect:toScreen:", [&] {
        CallRegs r; appkit::put_rect(r, 0, high); r.x[2] = screen; return r; }()));
    require(near(constrained.origin.y + constrained.size.height, visible.origin.y + visible.size.height), "constrained top edge");

    // Cascading moves the window and offsets the next point.
    const gui::Point start{visible.origin.x + 50, visible.origin.y + visible.size.height - 50};
    CallRegs cascade;
    appkit::put_point(cascade, 0, start);
    const auto next = f.msg(target, "cascadeTopLeftFromPoint:", cascade);
    const auto frame = f.rect(f.msg(target, "frame"));
    require(near(frame.origin.x, start.x) && near(frame.origin.y + frame.size.height, start.y), "the window's top-left is the point");
    require(next.d(0) > start.x && next.d(1) < start.y, "the next cascade point is right and down");

    // canHide: NSApp's hide leaves the window.
    static_cast<void>(f.id(target, "setCanHide:", {0}));
    const auto other = f.window({{50, 50}, {200, 100}});
    static_cast<void>(f.id(other, "makeKeyAndOrderFront:", {0}));
    static_cast<void>(f.id(f.app, "hide:", {0}));
    require((f.id(target, "isVisible") & 0xff) == 1 && (f.id(other, "isVisible") & 0xff) == 0, "-setCanHide:NO keeps the window shown");
    static_cast<void>(f.id(f.app, "unhide:", {0}));
    require(static_cast<std::int64_t>(f.id(other, "orderedIndex")) == 0, "the last window ordered front has index 0");
    static_cast<void>(f.id(other, "setOrderedIndex:", {1}));
    require(static_cast<std::int64_t>(f.id(target, "orderedIndex")) == 0, "-setOrderedIndex: moves the window back");

    const auto taller = f.rect(f.msg(target, "frame"));
    const auto time = f.msg(target, "animationResizeTime:", [&] {
        CallRegs r; appkit::put_rect(r, 0, {taller.origin, {taller.size.width, taller.size.height + 150}}); return r; }()).d(0);
    require(near(time, 0.2), "0.2 seconds per 150 points of height change: " + std::to_string(time));
    static_cast<void>(f.id(target, "setToolbarStyle:", {3}));
    require(f.id(target, "toolbarStyle") == 3, "the toolbar style is kept");
    // SDL2/SDL3/Godot window & view compatibility hooks.
    static_cast<void>(f.id(target, "setOneShot:", {1}));
    require((f.id(target, "isOneShot") & 0xff) == 1, "-setOneShot:");
    CallRegs confine;
    appkit::put_rect(confine, 0, {{10, 20}, {100, 80}});
    static_cast<void>(f.msg(target, "setMouseConfinementRect:", confine));
    const auto confined = f.rect(f.msg(target, "mouseConfinementRect"));
    require(near(confined.origin.x, 10) && near(confined.size.width, 100), "-setMouseConfinementRect:");
    const auto std_btn = f.id(f.cls("NSWindow"), "standardWindowButton:forStyleMask:", {0, 15});
    require(std_btn != 0, "+[NSWindow standardWindowButton:forStyleMask:]");
    const auto cv = f.id(target, "contentView");
    static_cast<void>(f.id(cv, "setAcceptsTouchEvents:", {1}));
    require((f.id(cv, "acceptsTouchEvents") & 0xff) == 1, "-setAcceptsTouchEvents:");
    static_cast<void>(f.id(cv, "setWantsRestingTouches:", {1}));
    require((f.id(cv, "wantsRestingTouches") & 0xff) == 1, "-setWantsRestingTouches:");
    static_cast<void>(f.id(cv, "setLayerContentsPlacement:", {2}));
    require(f.id(cv, "layerContentsPlacement") == 2, "-setLayerContentsPlacement:");
    static_cast<void>(f.id(cv, "updateLayer"));
}

void menus(Fixture& f) {
    const auto menu = f.alloc_init("NSMenu");
    const auto target_class = f.subclass("ApiMenuTarget", "NSObject");
    f.add(target_class, "picked:", [](CpuState& s, GuestMemory&) { journal.push_back("picked " + std::to_string(s.x[2])); });
    const auto target = f.alloc_init("ApiMenuTarget");
    const auto first = f.id(menu, "addItemWithTitle:action:keyEquivalent:", {f.str("First"), f.objc.selector("picked:"), f.str("")});
    static_cast<void>(f.id(menu, "addItem:", {f.id(f.cls("NSMenuItem"), "separatorItem")}));
    const auto second = f.id(menu, "addItemWithTitle:action:keyEquivalent:", {f.str("Second"), f.objc.selector("picked:"), f.str("")});
    static_cast<void>(f.id(second, "setTarget:", {target}));
    static_cast<void>(f.id(first, "setRepresentedObject:", {f.str("one")}));
    const auto size = f.msg(menu, "size");
    require(size.d(0) > 44 && near(size.d(1), 5 + 22 + 11 + 22 + 5), "-[NSMenu size]: rows, separator and margins");
    require(f.id(menu, "indexOfItemWithRepresentedObject:", {f.str("one")}) == 0, "an equal represented object is found");
    require(f.id(menu, "indexOfItemWithTarget:andAction:", {target, f.objc.selector("picked:")}) == 2, "target and action");
    require(f.id(menu, "indexOfItemWithTarget:andAction:", {target, 0}) == 2, "a NULL action matches the target alone");
    journal.clear();
    static_cast<void>(f.id(menu, "performActionForItemAtIndex:", {2}));
    require(logged("picked " + std::to_string(second)), "-performActionForItemAtIndex: sends the item's action");
    // Submenus: parentItem and hidden ancestors.
    const auto submenu = f.alloc_init("NSMenu");
    const auto inner = f.id(submenu, "addItemWithTitle:action:keyEquivalent:", {f.str("Inner"), 0, f.str("")});
    static_cast<void>(f.id(first, "setSubmenu:", {submenu}));
    require(f.id(inner, "parentItem") == first, "-parentItem is the item holding the submenu");
    require((f.id(inner, "isHiddenOrHasHiddenAncestor") & 0xff) == 0, "visible chain");
    static_cast<void>(f.id(first, "setHidden:", {1}));
    require((f.id(inner, "isHiddenOrHasHiddenAncestor") & 0xff) == 1, "a hidden parent item hides the inner item");
    // Popup cells and buttons.
    const auto popup = f.with_rect(f.id(f.cls("NSPopUpButton"), "alloc"), "initWithFrame:pullsDown:", {{0, 0}, {120, 26}}, {0});
    static_cast<void>(f.id(popup, "addItemsWithTitles:", {f.array({f.str("A"), f.str("B")})}));
    const auto cell = f.id(popup, "cell");
    require(f.id(cell, "numberOfItems") == 2 && f.cf.length(f.id(cell, "itemArray")) == 2, "popup cell items");
    static_cast<void>(f.id(popup, "setPreferredEdge:", {3}));
    require(f.id(cell, "preferredEdge") == 3 && f.id(popup, "preferredEdge") == 3, "the preferred edge is the cell's");
    static_cast<void>(f.id(popup, "setShowsStateColumn:", {0}));
    require((f.id(f.id(popup, "menu"), "showsStateColumn") & 0xff) == 0, "the state column is the menu's");
    static_cast<void>(f.id(popup, "setAutoenablesItems:", {0}));
    require((f.id(f.id(popup, "menu"), "autoenablesItems") & 0xff) == 0, "item enabling is the menu's");
    // Private -[NSApplication setAppleMenu:] hook used by SDL2/SDL3.
    static_cast<void>(f.id(f.app, "setAppleMenu:", {menu}));
    require(f.id(f.app, "appleMenu") == menu, "-setAppleMenu: / -appleMenu");
}

void images_and_cursors(Fixture& f) {
    const auto image = f.alloc_init("NSImage");
    require(near(f.msg(f.id(image, "backgroundColor"), "alphaComponent").d(0), 0), "images draw over a clear background");
    static_cast<void>(f.id(image, "setAccessibilityDescription:", {f.str("logo")}));
    require(f.text(f.id(image, "accessibilityDescription")) == "logo", "-accessibilityDescription");
    CallRegs insets;
    for (unsigned i = 0; i < 4; ++i) insets.set_d(i, i + 1.0);
    static_cast<void>(f.msg(image, "setCapInsets:", insets));
    const auto caps = f.msg(image, "capInsets");
    require(near(caps.d(0), 1) && near(caps.d(3), 4), "-capInsets");
    static_cast<void>(f.id(image, "setResizingMode:", {1}));
    require(f.id(image, "resizingMode") == 1, "-resizingMode");
    const auto copy = f.id(image, "copyWithZone:", {0});
    require(f.text(f.id(copy, "accessibilityDescription")) == "logo" && f.id(copy, "resizingMode") == 1, "copies keep the new properties");

    // Bitmap pixels and CGImage.
    const auto rep = appkit::instance()->make_bitmap(4, 4);
    const auto samples = f.block(32);
    for (unsigned i = 0; i < 4; ++i) f.engine.write64(samples + 8 * i, 10 + i);
    static_cast<void>(f.id(rep, "setPixel:atX:y:", {samples, 2, 1}));
    const auto back = f.block(32);
    static_cast<void>(f.id(rep, "getPixel:atX:y:", {back, 2, 1}));
    require(f.engine.read64(back) == 10 && f.engine.read64(back + 24) == 13, "-setPixel:atX:y: / -getPixel:atX:y: round trip");
    require((f.id(rep, "isOpaque") & 0xff) == 0, "a bitmap with alpha is not opaque");
    static_cast<void>(f.id(rep, "setOpaque:", {1}));
    require((f.id(rep, "isOpaque") & 0xff) == 1, "-setOpaque:");
    const auto cg_image = f.id(rep, "CGImageForProposedRect:context:hints:", {0, 0, 0});
    require(cg_image && f.call("/System/Library/Frameworks/CoreGraphics.framework/Versions/A/CoreGraphics", "_CGImageGetWidth", {cg_image}) == 4,
            "a bitmap rep answers its CGImage");

    // Cursors.
    const auto cursor_class = f.cls("NSCursor");
    require(f.id(cursor_class, "columnResizeCursor") == f.id(cursor_class, "resizeLeftRightCursor"), "column resizing");
    const auto zoom = f.id(cursor_class, "zoomInCursor");
    require(zoom && zoom == f.id(cursor_class, "zoomInCursor") && zoom != f.id(cursor_class, "zoomOutCursor"), "zoom cursors are singletons");
    const auto zoom_size = f.msg(f.id(zoom, "image"), "size");
    require(near(zoom_size.d(0), 24) && near(zoom_size.d(1), 24), "the zoom cursor image");
    const auto corner = f.id(cursor_class, "frameResizeCursorFromPosition:inDirections:", {1 | 2, 3});
    const auto opposite = f.id(cursor_class, "frameResizeCursorFromPosition:inDirections:", {4 | 8, 3});
    const auto other_corner = f.id(cursor_class, "frameResizeCursorFromPosition:inDirections:", {1 | 8, 3});
    require(corner == opposite && corner != other_corner, "top-left and bottom-right share the diagonal shape");
    require(f.id(cursor_class, "frameResizeCursorFromPosition:inDirections:", {1, 2}) == f.id(cursor_class, "resizeUpCursor"),
            "outward from the top edge is up");
}

void alerts_and_panels(Fixture& f) {
    const auto alert = f.alloc_init("NSAlert");
    const auto ok = f.id(alert, "addButtonWithTitle:", {f.str("OK")});
    const auto cancel = f.id(alert, "addButtonWithTitle:", {f.str("Cancel")});
    require(ok && cancel && f.cf.length(f.id(alert, "buttons")) == 2, "-addButtonWithTitle: makes NSButtons");
    require(f.id(ok, "tag") == 1000 && f.id(cancel, "tag") == 1001, "button tags are the responses");
    require(f.text(f.id(ok, "keyEquivalent")) == "\r" && f.text(f.id(cancel, "keyEquivalent")) == "\x1b", "Return and Escape");
    static_cast<void>(f.id(cancel, "setTitle:", {f.str("Not now")}));
    std::vector<std::string> shown;
    appkit::set_alert_presenter_override([&shown](const appkit::AlertRequest& request) { shown = request.buttons; return std::size_t{1}; });
    const auto delegate_class = f.subclass("ApiAlertDelegate", "NSObject");
    f.add(delegate_class, "alertDidEnd:returnCode:contextInfo:", [](CpuState& s, GuestMemory&) {
        journal.push_back("ended " + std::to_string(s.x[3]) + " " + std::to_string(s.x[4]));
    }, "v@:@q^v");
    const auto delegate = f.alloc_init("ApiAlertDelegate");
    const auto owner = f.window({{10, 10}, {300, 200}});
    journal.clear();
    static_cast<void>(f.id(alert, "beginSheetModalForWindow:modalDelegate:didEndSelector:contextInfo:",
                           {owner, delegate, f.objc.selector("alertDidEnd:returnCode:contextInfo:"), 0x1234}));
    for (int i = 0; i < 5 && !logged("ended 1001 4660"); ++i) f.spin();
    require(logged("ended 1001 4660"), "the delegate form of the alert sheet reports the response and context");
    require(shown.size() == 2 && shown[1] == "Not now", "the task dialog shows the buttons' current titles");

    // NSApplication: ending a sheet through NSApp.
    const auto parent = f.window({{10, 10}, {400, 300}});
    static_cast<void>(f.id(parent, "makeKeyAndOrderFront:", {0}));
    const auto sheet = f.window({{0, 0}, {200, 100}});
    static_cast<void>(f.id(parent, "beginSheet:completionHandler:", {sheet, 0}));
    require(f.id(sheet, "sheetParent") == parent, "the sheet is attached");
    static_cast<void>(f.id(f.app, "endSheet:returnCode:", {sheet, 5}));
    require(f.id(parent, "attachedSheet") == 0, "-[NSApplication endSheet:returnCode:] ends it through the parent");

    // Remote notifications fail through the delegate.
    const auto app_delegate_class = f.subclass("ApiAppDelegate", "NSObject");
    f.add(app_delegate_class, "application:didFailToRegisterForRemoteNotificationsWithError:", [&f](CpuState& s, GuestMemory&) {
        journal.push_back("remote " + f.text(f.id(s.x[3], "domain")));
    }, "v@:@@");
    static_cast<void>(f.id(f.app, "setDelegate:", {f.alloc_init("ApiAppDelegate")}));
    journal.clear();
    static_cast<void>(f.id(f.app, "registerForRemoteNotifications"));
    for (int i = 0; i < 5 && !logged("remote NSCocoaErrorDomain"); ++i) f.spin();
    require(logged("remote NSCocoaErrorDomain"), "registering for remote notifications fails through the delegate");

    // NSSavePanel.
    const auto panel = f.id(f.cls("NSSavePanel"), "savePanel");
    static_cast<void>(f.id(panel, "setTagNames:", {f.array({f.str("Red")})}));
    static_cast<void>(f.id(panel, "setCanSelectHiddenExtension:", {1}));
    static_cast<void>(f.id(panel, "setShowsTagField:", {0}));
    require(f.cf.length(f.id(panel, "tagNames")) == 1 && (f.id(panel, "canSelectHiddenExtension") & 0xff) == 1 &&
                (f.id(panel, "showsTagField") & 0xff) == 0, "save panel tag and extension settings");
    static_cast<void>(f.id(panel, "cancel:", {0}));   // not running: nothing to end

    // NSFontManager target and action.
    const auto fonts = f.id(f.cls("NSFontManager"), "sharedFontManager");
    require(f.id(fonts, "action") == f.objc.selector("changeFont:"), "the font manager sends -changeFont:");
    static_cast<void>(f.id(fonts, "setTarget:", {delegate}));
    static_cast<void>(f.id(fonts, "setEnabled:", {0}));
    require(f.id(fonts, "target") == delegate && (f.id(fonts, "isEnabled") & 0xff) == 0, "font manager target and enabling");
    static_cast<void>(f.id(fonts, "setEnabled:", {1}));
}

void pasteboards_and_text(Fixture& f) {
    const auto board = f.id(f.cls("NSPasteboard"), "pasteboardWithUniqueName");
    const auto before = f.id(board, "changeCount");
    static_cast<void>(f.id(board, "prepareForNewContentsWithOptions:", {1}));
    require(f.id(board, "changeCount") > before, "-prepareForNewContentsWithOptions: starts new contents");
    const auto provider_class = f.subclass("ApiProvider", "NSObject");
    f.add(provider_class, "pasteboard:provideDataForType:", [&f](CpuState& s, GuestMemory&) {
        static_cast<void>(f.id(s.x[2], "setString:forType:", {f.str("provided"), s.x[3]}));
    }, "v@:@@");
    const auto type = f.str("public.utf8-plain-text");
    require((f.id(board, "setDataProvider:forTypes:", {f.alloc_init("ApiProvider"), f.array({type})}) & 0xff) == 1, "provider set");
    require(f.text(f.id(board, "stringForType:", {type})) == "provided", "the provider's data is on the pasteboard");
    require(f.id(board, "accessBehavior") == 2, "Windows always allows clipboard access");

    // NSTextView actions.
    const auto text_view = f.view({{0, 0}, {200, 100}}, "NSTextView");
    static_cast<void>(f.id(text_view, "setString:", {f.str("hello world")}));
    CallRegs range;
    range.x[2] = 5;
    range.x[3] = 6;
    static_cast<void>(f.msg(text_view, "setSelectedRange:", range));
    const auto copy_board = f.id(f.cls("NSPasteboard"), "pasteboardWithUniqueName");
    require((f.id(text_view, "writeSelectionToPasteboard:types:", {copy_board, f.array({type})}) & 0xff) == 1, "selection written");
    require(f.text(f.id(copy_board, "stringForType:", {type})) == " world", "the selection is on the pasteboard");
    static_cast<void>(f.id(text_view, "delete:", {0}));
    require(f.text(f.id(text_view, "string")) == "hello", "-delete: removes the selection");
    static_cast<void>(f.id(text_view, "insertTabIgnoringFieldEditor:", {0}));
    require(f.text(f.id(text_view, "string")) == "hello\t", "-insertTabIgnoringFieldEditor:");
    require((f.id(text_view, "readSelectionFromPasteboard:", {copy_board}) & 0xff) == 1 &&
                f.text(f.id(text_view, "string")) == "hello\t world", "-readSelectionFromPasteboard: inserts its text");
    const bool spelling = f.id(text_view, "isContinuousSpellCheckingEnabled") & 0xff;
    static_cast<void>(f.id(text_view, "toggleContinuousSpellChecking:", {0}));
    require(static_cast<bool>(f.id(text_view, "isContinuousSpellCheckingEnabled") & 0xff) != spelling, "the toggle flips the setting");
    static_cast<void>(f.id(text_view, "setBaseWritingDirection:", {1}));
    require(f.id(text_view, "baseWritingDirection") == 1, "text writing direction");
}

void containers_and_controllers(Fixture& f) {
    // NSTabView.
    const auto tabs = f.view({{0, 0}, {300, 200}}, "NSTabView");
    std::vector<Address> items;
    for (const auto* name : {"one", "two"}) {
        const auto item = f.id(f.id(f.cls("NSTabViewItem"), "alloc"), "initWithIdentifier:", {f.str(name)});
        items.push_back(item);
    }
    static_cast<void>(f.id(tabs, "setTabViewItems:", {f.array(items)}));
    require(f.id(tabs, "numberOfTabViewItems") == 2 && f.id(tabs, "tabViewItemAtIndex:", {1}) == items[1], "-setTabViewItems:");
    static_cast<void>(f.id(tabs, "setControlSize:", {1}));
    require(f.id(tabs, "controlSize") == 1, "tab view control size");
    // NSSplitView arranged subviews.
    const auto split = f.view({{0, 0}, {300, 100}}, "NSSplitView");
    const auto a = f.view({{0, 0}, {100, 100}}), b = f.view({{0, 0}, {100, 100}}), c = f.view({{0, 0}, {100, 100}});
    static_cast<void>(f.id(split, "addArrangedSubview:", {a}));
    static_cast<void>(f.id(split, "addArrangedSubview:", {c}));
    static_cast<void>(f.id(split, "insertArrangedSubview:atIndex:", {b, 1}));
    const auto arranged = f.id(split, "arrangedSubviews");
    require(f.cf.element(arranged, 0) == a && f.cf.element(arranged, 1) == b && f.cf.element(arranged, 2) == c, "insertion order");
    static_cast<void>(f.id(split, "removeArrangedSubview:", {b}));
    require(f.cf.length(f.id(split, "arrangedSubviews")) == 2 && f.id(b, "superview") == 0, "-removeArrangedSubview:");
    // NSGridView rows.
    const auto grid = f.id(f.cls("NSGridView"), "gridViewWithNumberOfColumns:rows:", {1, 3});
    const auto first_row = f.id(grid, "rowAtIndex:", {0});
    static_cast<void>(f.id(grid, "moveRowAtIndex:toIndex:", {0, 2}));
    require(f.id(grid, "rowAtIndex:", {2}) == first_row, "-moveRowAtIndex:toIndex:");
    // Controllers.
    const auto controller = f.id(f.id(f.cls("NSWindowController"), "alloc"), "initWithWindow:", {0});
    const auto content = f.alloc_init("NSViewController");
    static_cast<void>(f.id(content, "setView:", {f.view({{0, 0}, {50, 50}})}));
    static_cast<void>(f.id(controller, "setContentViewController:", {content}));
    require(f.id(controller, "contentViewController") == content, "pending content view controller");
    const auto shown = f.window({{0, 0}, {200, 200}});
    static_cast<void>(f.id(controller, "setWindow:", {shown}));
    require(f.id(shown, "contentViewController") == content, "the window gets the content view controller");
    static_cast<void>(f.id(controller, "setDocumentEdited:", {1}));
    require((f.id(shown, "isDocumentEdited") & 0xff) == 1, "-setDocumentEdited: reaches the window");
    static_cast<void>(f.id(content, "setIdentifier:", {f.str("main")}));
    require(f.text(f.id(content, "identifier")) == "main", "view controller identifier");
    // Controls.
    const auto box = f.view({{0, 0}, {100, 100}}, "NSBox");
    CallRegs width;
    width.set_d(0, 3);
    static_cast<void>(f.msg(box, "setBorderWidth:", width));
    require(near(f.msg(box, "borderWidth").d(0), 3), "box border width");
    // Values.
    const auto rgb = f.id(f.cls("NSColorSpace"), "sRGBColorSpace");
    const auto components = f.block(32);
    const double values[] = {0.25, 0.5, 0.75, 0.5};
    for (unsigned i = 0; i < 4; ++i) f.engine.write64(components + 8 * i, std::bit_cast<std::uint64_t>(values[i]));
    const auto made = f.id(f.cls("NSColor"), "colorWithColorSpace:components:count:", {rgb, components, 4});
    require(near(f.msg(made, "greenComponent").d(0), 0.5) && near(f.msg(made, "alphaComponent").d(0), 0.5), "colour from components");
    require(f.id(f.cls("NSColor"), "currentControlTint") == 1, "blue control tint");
    const auto alt_rows = f.id(f.cls("NSColor"), "controlAlternatingRowBackgroundColors");
    require(alt_rows != 0 && f.id(alt_rows, "count") == 2, "+[NSColor controlAlternatingRowBackgroundColors]");
    const auto win = f.alloc_init("NSWindow");
    static_cast<void>(f.id(win, "setDynamicDepthLimit:", {1}));
    static_cast<void>(f.id(win, "setDepthLimit:", {0x208}));
    require((f.id(win, "hasDynamicDepthLimit") & 0xff) == 1 && f.id(win, "depthLimit") == 0x208,
            "-[NSWindow setDynamicDepthLimit:/depthLimit]");
    const auto list = f.id(f.id(f.cls("NSColorList"), "alloc"), "initWithName:", {f.str("api")});
    static_cast<void>(f.id(list, "setColor:forKey:", {made, f.str("b")}));
    static_cast<void>(f.id(list, "insertColor:key:atIndex:", {made, f.str("a"), 0}));
    require(f.text(f.cf.element(f.id(list, "allKeys"), 0)) == "a", "-insertColor:key:atIndex:");
    const auto attachment = f.alloc_init("NSTextAttachment");
    static_cast<void>(f.with_rect(attachment, "setBounds:", {{0, -2}, {16, 16}}));
    const auto bounds = f.rect(f.msg(attachment, "bounds"));
    require(near(bounds.origin.y, -2) && near(bounds.size.width, 16), "text attachment bounds");
    // Attachment bounds for layout: the bounds set, else an image's size (frameworks wave U11).
    CallRegs bounds_query;
    const auto set_bounds = f.msg(attachment, "attachmentBoundsForTextContainer:proposedLineFragment:glyphPosition:characterIndex:", bounds_query);
    CallRegs image_size;
    image_size.set_d(0, 16);
    image_size.set_d(1, 12);
    const auto image = f.msg(f.id(f.cls("NSImage"), "alloc"), "initWithSize:", image_size).x0;
    const auto pictured = f.id(f.cls("NSTextAttachment"), "textAttachmentWithImage:", {image});
    const auto image_bounds = f.msg(pictured, "attachmentBoundsForTextContainer:proposedLineFragment:glyphPosition:characterIndex:", bounds_query);
    require(near(set_bounds.d(1), -2) && f.id(pictured, "image") == image && near(image_bounds.d(2), 16) && near(image_bounds.d(3), 12) &&
                (f.id(pictured, "allowsTextAttachmentView") & 0xff) == 1 && f.id(pictured, "imageForBounds:textContainer:characterIndex:", {0, 0}) == image,
            "attachment bounds and image for layout");
    const auto spell = f.cls("NSSpellChecker");
    const auto tag = f.id(spell, "uniqueSpellDocumentTag");
    require(f.id(spell, "uniqueSpellDocumentTag") == tag + 1, "+uniqueSpellDocumentTag counts");
    // No grammar results or text replacements (frameworks wave U11c).
    const auto checker = f.id(spell, "sharedSpellChecker");
    CallRegs grammar;
    grammar.x[2] = f.str("they is here");
    grammar.x[7] = 0;
    require(f.msg(checker, "checkGrammarOfString:startingAt:language:wrap:inSpellDocumentWithTag:details:", grammar).x0 == static_cast<Address>(INT64_MAX) &&
                f.id(f.id(checker, "userReplacementsDictionary"), "count") == 0,
            "grammar and replacements are not available");
    const auto toolbar_item = f.id(f.id(f.cls("NSToolbarItem"), "alloc"), "initWithItemIdentifier:", {f.str("item")});
    static_cast<void>(f.id(toolbar_item, "setTitle:", {f.str("Go")}));
    static_cast<void>(f.id(toolbar_item, "setHidden:", {1}));
    require(f.text(f.id(toolbar_item, "title")) == "Go" && (f.id(toolbar_item, "isHidden") & 0xff) == 1 &&
                (f.id(toolbar_item, "isVisible") & 0xff) == 0, "toolbar item title and visibility");
}

// Window toolbars and tabs (the frameworks wave, U3).
void toolbars_and_tabs(Fixture& f) {
    const auto kit = appkit::instance();
    const auto pump = [&f] {
        static_cast<void>(f.server.dispatch_messages());   // the queued events reach AppKit's queue
        while (const auto event = f.id(f.app, "nextEventMatchingMask:untilDate:inMode:dequeue:", {~0ULL, 0, 0, 1}))
            static_cast<void>(f.id(f.app, "sendEvent:", {event}));
    };
    const auto click = [&f, pump](Address window_object, gui::Point location) {
        gui::Event down;
        down.type = gui::event_type::left_mouse_down;
        down.window = f.id(window_object, "windowNumber");
        down.location = location;
        down.click_count = 1;
        down.pressed_buttons = 1;
        f.server.queue(down);
        auto up = down;
        up.type = gui::event_type::left_mouse_up;
        up.pressed_buttons = 0;
        f.server.queue(up);
        pump();
    };
    const auto target = f.window({{100, 100}, {300, 200}});
    static_cast<void>(f.id(target, "makeKeyAndOrderFront:", {0}));
    const auto number = kit->window_state(target)->id;
    const auto content_height = [&f](Address window_object) { return f.rect(f.msg(f.id(window_object, "contentView"), "frame")).size.height; };
    const auto before = f.rect(f.msg(target, "frame"));
    const auto top = [](gui::Rect r) { return r.origin.y + r.size.height; };

    // An empty toolbar (title-bar styling) takes no space.
    const auto styling = f.id(f.id(f.cls("NSToolbar"), "alloc"), "initWithIdentifier:", {f.str("styling")});
    static_cast<void>(f.id(target, "setToolbar:", {styling}));
    require(f.id(target, "toolbar") == styling && near(f.rect(f.msg(target, "frame")).size.height, before.size.height), "an empty toolbar takes no space");

    // A delegate's default items: the content keeps its size; the frame grows
    // by the toolbar row below its top edge.
    const auto delegate_class = f.subclass("U3ToolbarDelegate", "NSObject");
    f.add(delegate_class, "toolbarDefaultItemIdentifiers:", [&f](CpuState& s, GuestMemory&) {
        s.x[0] = f.array({f.str("NSToolbarFlexibleSpaceItem"), f.str("go")});
    }, "@@:@");
    f.add(delegate_class, "toolbar:itemForItemIdentifier:willBeInsertedIntoToolbar:", [&f](CpuState& s, GuestMemory&) {
        const auto item = f.id(f.id(f.cls("NSToolbarItem"), "alloc"), "initWithItemIdentifier:", {s.x[3]});
        static_cast<void>(f.id(item, "setLabel:", {f.str("Go")}));
        static_cast<void>(f.id(item, "setTarget:", {s.x[0]}));
        static_cast<void>(f.id(item, "setAction:", {f.objc.selector("go:")}));
        s.x[0] = f.id(item, "autorelease");
    }, "@@:@@B");
    f.add(delegate_class, "go:", [](CpuState&, GuestMemory&) { journal.push_back("toolbar go"); });
    const auto delegate = f.alloc_init("U3ToolbarDelegate");
    const auto toolbar = f.id(f.id(f.cls("NSToolbar"), "alloc"), "initWithIdentifier:", {f.str("main")});
    static_cast<void>(f.id(toolbar, "setDelegate:", {delegate}));
    static_cast<void>(f.id(target, "setToolbar:", {toolbar}));
    const auto items = f.id(toolbar, "items");
    require(f.id(items, "count") == 2, "the toolbar gets its delegate's default items");
    const auto with = f.rect(f.msg(target, "frame"));
    require(near(content_height(target), 200) && near(with.size.height, before.size.height + 48) && near(top(with), top(before)),
            "the toolbar row grows the frame below its top edge");
    require(near(f.server.at(number).content.size.height, 248), "the window server's content holds the toolbar row");
    require((f.id(f.id(items, "objectAtIndex:", {1}), "isVisible") & 0xff) == 1, "items of a shown toolbar are visible");
    {
        CallRegs registers;
        appkit::put_rect(registers, 0, with);
        require(near(f.rect(f.msg(target, "contentRectForFrameRect:", registers)).size.height, 200), "-contentRectForFrameRect: leaves the toolbar out");
    }
    // The item sits at the right end (after the flexible space), in the row above the content.
    journal.clear();
    click(target, {300 - 8 - 16, 200 + 24});
    require(logged("toolbar go"), "a click on the toolbar item sends its action");
    static_cast<void>(f.id(target, "toggleToolbarShown:", {0}));
    require(near(f.rect(f.msg(target, "frame")).size.height, before.size.height) && near(content_height(target), 200), "a hidden toolbar gives its row back");
    static_cast<void>(f.id(target, "toggleToolbarShown:", {0}));
    require(near(f.rect(f.msg(target, "frame")).size.height, before.size.height + 48), "shown again");

    // Tabs: the added window shows in the group's frame, the other is ordered out.
    const auto second = f.window({{400, 400}, {250, 150}});
    static_cast<void>(f.id(target, "addTabbedWindow:ordered:", {second, 1}));
    const auto group = f.id(target, "tabGroup");
    require(group && f.id(second, "tabGroup") == group && f.id(f.id(target, "tabbedWindows"), "count") == 2, "a tab group of two");
    require((f.id(second, "isVisible") & 0xff) == 1 && (f.id(target, "isVisible") & 0xff) == 0 && f.id(group, "selectedWindow") == second,
            "the added tab is selected and the other is ordered out");
    require(near(top(f.rect(f.msg(second, "frame"))), top(f.rect(f.msg(target, "frame")))) &&
                near(f.rect(f.msg(second, "frame")).size.width, f.rect(f.msg(target, "frame")).size.width),
            "tabs share the frame");
    require((f.id(group, "isTabBarVisible") & 0xff) == 1 &&
                near(content_height(second), f.server.at(kit->window_state(second)->id).content.size.height - 28),
            "the tab bar takes a row above the content");
    static_cast<void>(f.id(second, "selectPreviousTab:", {0}));
    require((f.id(target, "isVisible") & 0xff) == 1 && (f.id(second, "isVisible") & 0xff) == 0, "-selectPreviousTab: shows the other tab");
    // Closing the selected tab selects its neighbour; a group of one has no tab bar.
    static_cast<void>(f.id(target, "close"));
    require((f.id(second, "isVisible") & 0xff) == 1 && f.id(second, "tabbedWindows") == 0, "closing a tab shows its neighbour");
    require(near(content_height(second), f.server.at(kit->window_state(second)->id).content.size.height), "no tab bar with one tab");
    // -mergeAllWindows: gathers the visible windows with the same identifier; -moveTabToNewWindow: separates one.
    const auto third = f.window({{50, 50}, {200, 120}});
    static_cast<void>(f.id(third, "makeKeyAndOrderFront:", {0}));
    for (const auto value : {second, third}) static_cast<void>(f.id(value, "setTabbingIdentifier:", {f.str("documents")}));
    static_cast<void>(f.id(second, "mergeAllWindows:", {0}));
    require(f.id(f.id(third, "tabbedWindows"), "count") == 2, "-mergeAllWindows:");
    static_cast<void>(f.id(third, "moveTabToNewWindow:", {0}));
    require(f.id(third, "tabbedWindows") == 0 && (f.id(third, "isVisible") & 0xff) == 1, "-moveTabToNewWindow:");
    // NSWindowTabbingModePreferred joins a visible window with the same identifier.
    const auto fourth = f.window({{60, 60}, {200, 120}});
    static_cast<void>(f.id(fourth, "setTabbingIdentifier:", {f.str("documents")}));
    static_cast<void>(f.id(fourth, "setTabbingMode:", {1}));
    static_cast<void>(f.id(fourth, "makeKeyAndOrderFront:", {0}));
    require(f.id(f.id(fourth, "tabbedWindows"), "count") == 2, "a preferred-tabbing window joins a tab group");
    static_cast<void>(f.id(f.id(fourth, "tab"), "setTitle:", {f.str("Fourth")}));
    require(f.text(f.id(f.id(fourth, "tab"), "title")) == "Fourth", "the window tab's title");
    bool stopped{};
    try { static_cast<void>(f.id(fourth, "toggleTabOverview:", {0})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "the tab overview stops explicitly");

    // Dragging goes to the window server's move loop; NSWindowSharingNone leaves capture.
    const auto fourth_id = kit->window_state(fourth)->id;
    static_cast<void>(f.id(fourth, "performWindowDragWithEvent:", {0}));
    static_cast<void>(f.id(fourth, "setSharingType:", {0}));
    require(f.server.at(fourth_id).drags == 1 && f.server.at(fourth_id).capture_excluded && f.id(fourth, "sharingType") == 0,
            "window drag and sharing type");
    for (const auto value : {second, third, fourth}) static_cast<void>(f.id(value, "close"));
}

// AppKit's C functions (the frameworks wave, U8).
void c_functions(Fixture& f) {
    constexpr std::string_view ak = "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit";
    // Windows on screen, front to back.
    const auto back = f.window({{100, 100}, {200, 100}});
    const auto front = f.window({{150, 150}, {200, 100}});
    static_cast<void>(f.id(back, "makeKeyAndOrderFront:", {0}));
    static_cast<void>(f.id(front, "makeKeyAndOrderFront:", {0}));
    const auto count = f.block(8), list = f.block(64);
    static_cast<void>(f.call(ak, "_NSCountWindows", {count}));
    const auto on_screen = f.engine.read64(count);
    static_cast<void>(f.call(ak, "_NSWindowList", {on_screen, list}));
    require(on_screen >= 2 && f.engine.read64(list) == f.id(front, "windowNumber"), "NSCountWindows / NSWindowList, front first");
    // Depths.
    const auto exact = f.block(8);
    require(f.call(ak, "_NSBestDepth", {f.str("NSCalibratedRGBColorSpace"), 8, 24, 0, exact}) == 0x208 && (f.engine.read64(exact) & 0xff) == 1,
            "NSBestDepth");
    require(f.call(ak, "_NSBitsPerSampleFromDepth", {0x210}) == 16 && f.call(ak, "_NSPlanarFromDepth", {0x208}) == 0 &&
                f.text(f.call(ak, "_NSColorSpaceFromDepth", {0x208})) == "NSCalibratedRGBColorSpace" &&
                f.call(ak, "_NSNumberOfColorComponents", {f.str("NSDeviceCMYKColorSpace")}) == 4,
            "depth accessors");
    const auto depths = f.call(ak, "_NSAvailableWindowDepths");
    require(depths && (f.engine.read64(depths) & 0xffffffff) == 0x208, "NSAvailableWindowDepths");
    // Typed pasteboard types.
    const auto typed = f.call(ak, "_NSCreateFilenamePboardType", {f.str("txt")});
    require(f.text(typed) == "NSTypedFilenamesPboardType:txt" && f.text(f.call(ak, "_NSGetFileType", {typed})) == "txt" &&
                f.call(ak, "_NSGetFileType", {f.str("public.utf8-plain-text")}) == 0,
            "typed pasteboard types");
    require(f.call(ak, "_NSInterfaceStyleForKey", {0, 0}) == 3 && f.call(ak, "_NSTouchTypeMaskFromType", {1}) == 2, "interface style and touch mask");
    // NSRunAlertPanel: the format with its variadic arguments; the default button answers NSAlertDefaultReturn.
    appkit::AlertRequest seen;
    appkit::set_alert_presenter_override([&seen](const appkit::AlertRequest& request) { seen = request; return std::size_t{0}; });
    CallRegs panel;
    panel.x[0] = f.str("Title");
    panel.x[1] = f.str("%d items");
    panel.x[2] = f.str("Keep");
    panel.x[3] = f.str("Discard");
    panel.x[4] = 0;
    panel.push_variadic(std::int64_t{42});
    require(static_cast<std::int64_t>(f.regs(ak, "_NSRunAlertPanel", panel).x0) == 1 && seen.message == "Title" && seen.informative == "42 items" &&
                seen.buttons == std::vector<std::string>{"Keep", "Discard"},
            "NSRunAlertPanel");
    appkit::set_alert_presenter_override([](const appkit::AlertRequest&) { return std::size_t{1}; });
    panel.x[1] = f.str("plain");
    panel.stack.clear();
    require(static_cast<std::int64_t>(f.regs(ak, "_NSRunCriticalAlertPanel", panel).x0) == 0, "the alternate button answers NSAlertAlternateReturn");
    appkit::set_alert_presenter_override({});
    // Drawing into a bitmap: a gray bezel's middle is light gray; the tiled rects answer what is left.
    const auto rep = [&f] {
        CallRegs init;
        init.x[2] = 0;
        init.x[3] = 16;
        init.x[4] = 16;
        init.x[5] = 8;
        init.x[6] = 4;
        init.x[7] = 1;
        init.push_stack(std::uint8_t{0});
        init.push_stack(f.str("NSDeviceRGBColorSpace"));
        init.push_stack(std::int64_t{64});
        init.push_stack(std::int64_t{32});
        return f.msg(f.id(f.cls("NSBitmapImageRep"), "alloc"),
                     "initWithBitmapDataPlanes:pixelsWide:pixelsHigh:bitsPerSample:samplesPerPixel:hasAlpha:isPlanar:colorSpaceName:bytesPerRow:bitsPerPixel:",
                     init).x0;
    }();
    const auto context = f.id(f.cls("NSGraphicsContext"), "graphicsContextWithBitmapImageRep:", {rep});
    require(context != 0, "a bitmap graphics context");
    static_cast<void>(f.id(f.cls("NSGraphicsContext"), "saveGraphicsState", {}));
    static_cast<void>(f.id(f.cls("NSGraphicsContext"), "setCurrentContext:", {context}));
    CallRegs bezel;
    appkit::put_rect(bezel, 0, {{0, 0}, {16, 16}});
    appkit::put_rect(bezel, 4, {{0, 0}, {16, 16}});
    static_cast<void>(f.regs(ak, "_NSDrawGrayBezel", bezel));
    CallRegs at;
    at.set_d(0, 8.5);
    at.set_d(1, 8.5);
    const auto middle = f.regs(ak, "_NSReadPixel", at).x0;
    require(middle != 0, "NSReadPixel answers a color");
    const auto rgba = f.block(32);
    static_cast<void>(f.id(middle, "getRed:green:blue:alpha:", {rgba, rgba + 8, rgba + 16, rgba + 24}));
    const auto red = std::bit_cast<double>(f.engine.read64(rgba));
    require(std::abs(red - 2.0 / 3) < 0.05, "the gray bezel's middle is light gray: " + std::to_string(red));
    const auto sides = f.block(16), grays = f.block(16);
    f.engine.write64(sides, 0);   // NSMinXEdge
    f.engine.write64(sides + 8, 3);   // NSMaxYEdge
    f.engine.write64(grays, std::bit_cast<std::uint64_t>(0.0));
    f.engine.write64(grays + 8, std::bit_cast<std::uint64_t>(1.0));
    CallRegs tiles = bezel;
    tiles.x[0] = sides;
    tiles.x[1] = grays;
    tiles.x[2] = 2;
    const auto left = f.regs(ak, "_NSDrawTiledRects", tiles);
    require(near(left.d(0), 1) && near(left.d(2), 15) && near(left.d(3), 15), "NSDrawTiledRects answers the remaining rect");
    static_cast<void>(f.id(f.cls("NSGraphicsContext"), "restoreGraphicsState", {}));
    // NSShowAnimationEffect tells the delegate at once.
    const auto delegate_class = f.subclass("U8AnimationDelegate", "NSObject");
    f.add(delegate_class, "effectEnded:", [](CpuState& s, GuestMemory&) { journal.push_back("effect " + std::to_string(s.x[2])); }, "v@:^v");
    CallRegs effect;
    effect.x[0] = 0;
    effect.x[1] = f.alloc_init("U8AnimationDelegate");
    effect.x[2] = f.objc.selector("effectEnded:");
    effect.x[3] = 7;
    static_cast<void>(f.regs(ak, "_NSShowAnimationEffect", effect));
    require(logged("effect 7"), "NSShowAnimationEffect calls the delegate");
    // Screen updates nest.
    static_cast<void>(f.call(ak, "_NSDisableScreenUpdates"));
    static_cast<void>(f.call(ak, "_NSDisableScreenUpdates"));
    static_cast<void>(f.call(ak, "_NSEnableScreenUpdates"));
    require(appkit::screen_updates_disabled(), "screen updates stay disabled until the last enable");
    static_cast<void>(f.call(ak, "_NSEnableScreenUpdates"));
    require(!appkit::screen_updates_disabled(), "screen updates resume");
    for (const auto value : {back, front}) static_cast<void>(f.id(value, "close"));
}

// Status items and sounds (the frameworks wave, U9).
void status_items_and_sounds(Fixture& f) {
    const auto bar = f.id(f.cls("NSStatusBar"), "systemStatusBar");
    require(bar && bar == f.id(f.cls("NSStatusBar"), "systemStatusBar") && near(f.msg(bar, "thickness").d(0), 22), "the system status bar");
    CallRegs length;
    length.set_d(0, -1);   // NSVariableStatusItemLength
    const auto item = f.msg(bar, "statusItemWithLength:", length).x0;
    const auto button = f.id(item, "button");
    require(item && button && f.id(button, "class") == f.cls("NSStatusBarButton") && f.server.status_items.size() == 1,
            "a status item shows in the notification area");
    const auto id = f.server.status_items.begin()->first;
    static_cast<void>(f.id(button, "setTitle:", {f.str("Q")}));
    {
        const auto& [image, tip] = f.server.status_items.at(id);
        bool drawn{};
        for (std::size_t at = 3; at < image.rgba.size(); at += 4) drawn = drawn || image.rgba[at] != 0;
        require(tip == "Q" && image.width == 32 && drawn, "a title-only item draws its title into the icon");
    }
    static_cast<void>(f.id(button, "setToolTip:", {f.str("Cues")}));
    require(f.server.status_items.at(id).second == "Cues", "the tool tip");
    // Clicks: the button's action (a left click; a right click only when the button sends on right-mouse-up).
    const auto target_class = f.subclass("U9StatusTarget", "NSObject");
    f.add(target_class, "clicked:", [](CpuState&, GuestMemory&) { journal.push_back("status clicked"); });
    static_cast<void>(f.id(button, "setTarget:", {f.alloc_init("U9StatusTarget")}));
    static_cast<void>(f.id(button, "setAction:", {f.objc.selector("clicked:")}));
    static_cast<void>(f.id(f.app, "finishLaunching"));   // application events (status item clicks) reach AppKit from here on
    journal.clear();
    f.server.click_status_item(id, 1, {10, 10});
    require(journal.empty(), "a right click does not send a left-click action");
    f.server.click_status_item(id, 0, {10, 10});
    require(logged("status clicked"), "a left click sends the button's action");
    // Hidden, shown again, removed.
    static_cast<void>(f.id(item, "setVisible:", {0}));
    require(f.server.status_items.empty() && (f.id(item, "isVisible") & 0xff) == 0, "a hidden item leaves the notification area");
    static_cast<void>(f.id(item, "setVisible:", {1}));
    require(f.server.status_items.size() == 1 && f.server.status_items.begin()->second.second == "Cues", "shown again");
    bool stopped{};
    try { static_cast<void>(f.id(item, "setView:", {f.view({{0, 0}, {22, 22}})})); } catch (const std::exception&) { stopped = true; }
    require(stopped, "custom status item views stop explicitly");
    static_cast<void>(f.id(bar, "removeStatusItem:", {item}));
    require(f.server.status_items.empty(), "a removed item leaves the notification area");

    // NSSound over AVAudioPlayer: a tenth of a second of 8 kHz mono 16-bit PCM.
    std::vector<std::uint8_t> wav;
    const auto put32 = [&wav](std::uint32_t v) { for (int i = 0; i < 4; ++i) wav.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    const auto put16 = [&wav](std::uint16_t v) { wav.push_back(static_cast<std::uint8_t>(v)); wav.push_back(static_cast<std::uint8_t>(v >> 8)); };
    const std::uint32_t samples = 800;
    for (const char c : std::string("RIFF")) wav.push_back(static_cast<std::uint8_t>(c));
    put32(36 + samples * 2);
    for (const char c : std::string("WAVEfmt ")) wav.push_back(static_cast<std::uint8_t>(c));
    put32(16); put16(1); put16(1); put32(8000); put32(16000); put16(2); put16(16);
    for (const char c : std::string("data")) wav.push_back(static_cast<std::uint8_t>(c));
    put32(samples * 2);
    for (std::uint32_t i = 0; i < samples; ++i) put16(static_cast<std::uint16_t>((i % 20 < 10) ? 8000 : -8000));
    const auto bytes = f.block(wav.size());
    f.engine.write_bytes(bytes, wav);
    const auto data = f.id(f.cls("NSData"), "dataWithBytes:length:", {bytes, wav.size()});
    const auto sound = f.id(f.id(f.cls("NSSound"), "alloc"), "initWithData:", {data});
    require(sound != 0 && std::abs(f.msg(sound, "duration").d(0) - 0.1) < 0.01, "a sound of WAVE data and its duration");
    require((f.id(sound, "setName:", {f.str("u9 beep")}) & 0xff) == 1 && f.id(f.cls("NSSound"), "soundNamed:", {f.str("u9 beep")}) == sound,
            "-setName: registers the sound for +soundNamed:");
    require(f.id(f.cls("NSSound"), "soundNamed:", {f.str("Basso")}) == 0, "the system sounds are not installed");
    static_cast<void>(f.id(sound, "setLoops:", {1}));
    CallRegs volume;
    volume.set_s(0, 0.5f);
    static_cast<void>(f.msg(sound, "setVolume:", volume));
    require((f.id(sound, "loops") & 0xff) == 1 && std::abs(f.msg(sound, "volume").s(0) - 0.5f) < 1e-6, "loops and volume");
    // With an output device the sound plays until stopped; without one -play answers NO.
    const bool played = (f.id(sound, "play") & 0xff) != 0;
    require(((f.id(sound, "isPlaying") & 0xff) != 0) == played, "-isPlaying follows -play");
    require(((f.id(sound, "stop") & 0xff) != 0) == played && (f.id(sound, "isPlaying") & 0xff) == 0, "-stop");
    const auto junk = f.id(f.cls("NSData"), "dataWithBytes:length:", {bytes, 8});
    require(f.id(f.id(f.cls("NSSound"), "alloc"), "initWithData:", {junk}) == 0, "data that is no sound gives nil");
}

// The selectors the audited applications reference that were missing (the
// frameworks wave, U13): an application's own sharing service and the
// picker's menu, print panel objects, alert and image delegates, screen
// pixel alignment, display links, per-window dock tiles, image rep types and
// collection view drag masks.
Address global_block(Fixture& f, transmute::GuestCallHandler handler) {
    static int serial = 0;
    const auto invoke = f.process.install_function("_u13_test_block_" + std::to_string(serial++), std::move(handler), "/usr/lib/libu13test.dylib");
    auto isa = f.process.resolve("/usr/lib/libSystem.B.dylib", "__NSConcreteGlobalBlock");
    if (!isa) isa = f.process.resolve("/usr/lib/system/libsystem_blocks.dylib", "__NSConcreteGlobalBlock");
    require(isa.has_value(), "the global block class");
    auto& m = f.process.main_engine();
    const auto descriptor = f.process.allocate_guest(16);
    m.write64(descriptor, 0);
    m.write64(descriptor + 8, 32);
    const auto literal = f.process.allocate_guest(32);
    m.write64(literal, isa->address);
    m.write64(literal + 8, 1ULL << 28);   // BLOCK_IS_GLOBAL
    m.write64(literal + 16, invoke);
    m.write64(literal + 24, descriptor);
    return literal;
}

void app_referenced(Fixture& f) {
    const auto items = [&f](Address array) {
        std::vector<Address> values;
        const auto count = array ? f.id(array, "count") : 0;
        for (Address i = 0; i < count; ++i) values.push_back(f.id(array, "objectAtIndex:", {i}));
        return values;
    };
    // An application's own sharing service.
    std::vector<std::string> said;
    const auto handler = global_block(f, [&said](CpuState& s, GuestMemory&) { said.push_back("handler"); s.x[0] = 0; });
    const auto service = f.id(f.id(f.cls("NSSharingService"), "alloc"), "initWithTitle:image:alternateImage:handler:", {f.str("Send to Cue"), 0, 0, handler});
    require(f.text(f.id(service, "title")) == "Send to Cue" && f.text(f.id(service, "menuItemTitle")) == "Send to Cue", "the service's titles");
    static_cast<void>(f.id(service, "setMenuItemTitle:", {f.str("Share")}));
    require(f.text(f.id(service, "menuItemTitle")) == "Share" && (f.id(service, "canPerformWithItems:", {0}) & 0xff) == 1, "menu item title, can perform");
    const auto share_delegate_class = f.subclass("U13ShareDelegate", "NSObject");
    f.add(share_delegate_class, "sharingService:willShareItems:", [&said](CpuState&, GuestMemory&) { said.push_back("will"); }, "v@:@@");
    f.add(share_delegate_class, "sharingService:didShareItems:", [&said](CpuState&, GuestMemory&) { said.push_back("did"); }, "v@:@@");
    static_cast<void>(f.id(service, "setDelegate:", {f.alloc_init("U13ShareDelegate")}));
    static_cast<void>(f.id(service, "performWithItems:", {f.array({f.str("cue")})}));
    const auto joined = [&said] { std::string all; for (const auto& entry : said) all += entry + " "; return all; };
    require(said == std::vector<std::string>{"will", "handler", "did"}, "-performWithItems: tells the delegate around the handler (got: " + joined() + ")");

    // The picker: the delegate's services as a menu; nothing offered, or a dismissal, chooses nil.
    const auto window = f.window({{100, 100}, {300, 200}});
    static_cast<void>(f.id(window, "makeKeyAndOrderFront:", {0}));
    const auto content = f.id(window, "contentView");
    std::vector<Address> offered, chosen;
    const auto picker_delegate_class = f.subclass("U13PickerDelegate", "NSObject");
    f.add(picker_delegate_class, "sharingServicePicker:sharingServicesForItems:proposedSharingServices:",
          [&f, &offered](CpuState& s, GuestMemory&) { s.x[0] = f.array(offered); }, "@@:@@@");
    f.add(picker_delegate_class, "sharingServicePicker:didChooseSharingService:", [&chosen](CpuState& s, GuestMemory&) { chosen.push_back(s.x[3]); }, "v@:@@");
    const auto picker = f.id(f.id(f.cls("NSSharingServicePicker"), "alloc"), "initWithItems:", {f.array({f.str("cue")})});
    static_cast<void>(f.id(picker, "setDelegate:", {f.alloc_init("U13PickerDelegate")}));
    static_cast<void>(f.with_rect(picker, "showRelativeToRect:ofView:preferredEdge:", {{10, 10}, {40, 20}}, {content, 1}));
    require(chosen == std::vector<Address>{0}, "no services: the delegate hears nil");
    offered = {service};
    said.clear();
    const auto number = f.id(window, "windowNumber");
    for (const std::uint16_t code : {0x7d, 0x24}) {   // down to the first service, Return
        gui::Event key;
        key.type = gui::event_type::key_down;
        key.window = number;
        key.key_code = code;
        f.server.queue(key);
    }
    static_cast<void>(f.server.dispatch_messages());   // the queued keys reach AppKit's queue for the menu's tracking
    static_cast<void>(f.with_rect(picker, "showRelativeToRect:ofView:preferredEdge:", {{10, 10}, {40, 20}}, {content, 1}));
    require(chosen.size() == 2 && chosen[1] == service && said == std::vector<std::string>{"will", "handler", "did"},
            "choosing a service from the picker's menu performs it");
    static_cast<void>(f.id(window, "close"));

    // Print panel objects.
    const auto panel = f.id(f.cls("NSPrintPanel"), "printPanel");
    require(panel && f.id(panel, "options") == 3 && f.id(panel, "printInfo") == 0, "a print panel's default options");
    static_cast<void>(f.id(panel, "setOptions:", {0x23}));
    static_cast<void>(f.id(panel, "setJobStyleHint:", {f.str("NSPrintPhotoJobStyleHint")}));
    const auto accessory = f.alloc_init("NSViewController");
    static_cast<void>(f.id(panel, "addAccessoryController:", {accessory}));
    require(f.id(panel, "options") == 0x23 && f.text(f.id(panel, "jobStyleHint")) == "NSPrintPhotoJobStyleHint" &&
                items(f.id(panel, "accessoryControllers")) == std::vector<Address>{accessory},
            "print panel options, job style and accessories");
    static_cast<void>(f.id(panel, "removeAccessoryController:", {accessory}));
    require(items(f.id(panel, "accessoryControllers")).empty(), "removing an accessory");

    // Alert and image delegates; an image that cannot draw asks its delegate.
    const auto alert = f.alloc_init("NSAlert");
    const auto alert_delegate = f.alloc_init("NSObject");
    static_cast<void>(f.id(alert, "setDelegate:", {alert_delegate}));
    require(f.id(alert, "delegate") == alert_delegate, "-[NSAlert delegate]");
    int asked = 0;
    const auto image_delegate_class = f.subclass("U13ImageDelegate", "NSObject");
    f.add(image_delegate_class, "imageDidNotDraw:inRect:", [&asked](CpuState& s, GuestMemory&) { ++asked; s.x[0] = 0; }, "@@:@{CGRect={CGPoint=dd}{CGSize=dd}}");
    const auto empty = f.alloc_init("NSImage");
    const auto image_delegate = f.alloc_init("U13ImageDelegate");
    static_cast<void>(f.id(empty, "setDelegate:", {image_delegate}));
    static_cast<void>(f.with_rect(empty, "drawInRect:", {{0, 0}, {16, 16}}));
    require(f.id(empty, "delegate") == image_delegate && asked == 1, "an image without representations asks -imageDidNotDraw:inRect:");

    // Screens: pixel alignment and display links (also a window's and a view's).
    const auto screen = f.id(f.cls("NSScreen"), "mainScreen");
    const auto covered = f.rect(f.msg(screen, "backingAlignedRect:options:", [] {
        CallRegs r; appkit::put_rect(r, 0, {{1.2, 1.2}, {5.5, 5.5}}); r.x[2] = 0xF00; return r; }()));
    require(covered.origin.x <= 1.2 && covered.origin.x + covered.size.width >= 6.7, "-[NSScreen backingAlignedRect:options:] covers the rect outward");
    const auto ticker = f.alloc_init("NSObject");
    for (const auto owner : {screen, f.window({{0, 0}, {50, 50}}), f.view({{0, 0}, {10, 10}})}) {
        const auto link = f.id(owner, "displayLinkWithTarget:selector:", {ticker, f.objc.selector("description")});
        require(link && f.id(link, "isKindOfClass:", {f.cls("CADisplayLink")}) != 0, "-displayLinkWithTarget:selector: makes a CADisplayLink");
        static_cast<void>(f.id(link, "invalidate"));
    }

    // Dock tiles: the application's and each window's.
    const auto tiled = f.window({{0, 0}, {50, 50}});
    const auto app_tile = f.id(f.app, "dockTile"), window_tile = f.id(tiled, "dockTile");
    static_cast<void>(f.id(window_tile, "setBadgeLabel:", {f.str("3")}));
    require(window_tile && window_tile != app_tile && window_tile == f.id(tiled, "dockTile") && f.id(window_tile, "owner") == tiled &&
                f.text(f.id(window_tile, "badgeLabel")) == "3" && f.id(app_tile, "badgeLabel") == 0,
            "a window's own dock tile");

    // Image rep types; collection view drag masks.
    const auto types = items(f.id(f.cls("NSBitmapImageRep"), "imageTypes"));
    bool jpeg = false;
    for (const auto type : types) jpeg = jpeg || f.text(type) == "public.jpeg";
    require(types.size() == 5 && jpeg, "+[NSImageRep imageTypes] lists what the host decodes");
    const auto collection = f.view({{0, 0}, {100, 100}}, "NSCollectionView");
    static_cast<void>(f.id(collection, "setDraggingSourceOperationMask:forLocal:", {1, 0}));   // NSDragOperationCopy outside
    require(f.id(collection, "draggingSession:sourceOperationMaskForDraggingContext:", {0, 0}) == 1 &&
                f.id(collection, "draggingSession:sourceOperationMaskForDraggingContext:", {0, 1}) == ~0ULL,
            "collection view drag masks");
}

// NSToolbarItemGroup (the frameworks wave, U15b): subitems from the
// factory, shown as a segmented control, selection by mode, the action.
void toolbar_groups(Fixture& f) {
    std::vector<Address> senders;
    const auto chooser_class = f.subclass("U15GroupTarget", "NSObject");
    f.add(chooser_class, "chose:", [&senders](CpuState& s, GuestMemory&) { senders.push_back(s.x[2]); });
    const auto chooser = f.alloc_init("U15GroupTarget");
    CallRegs make;
    make.x[2] = f.str("view-mode");
    make.x[3] = f.array({f.str("List"), f.str("Grid"), f.str("Cards")});
    make.x[4] = 0;   // NSToolbarItemGroupSelectionModeSelectOne
    make.x[5] = f.array({f.str("list"), f.str("grid"), f.str("cards")});
    make.x[6] = chooser;
    make.x[7] = f.objc.selector("chose:");
    const auto group = f.msg(f.cls("NSToolbarItemGroup"), "groupWithItemIdentifier:titles:selectionMode:labels:target:action:", make).x0;
    const auto subitems = f.id(group, "subitems");
    require(group && f.id(subitems, "count") == 3 && f.text(f.id(f.id(subitems, "objectAtIndex:", {1}), "label")) == "grid" &&
                f.text(f.id(group, "itemIdentifier")) == "view-mode",
            "a group's subitems from the factory");
    const auto control = f.id(group, "view");
    require(control && (f.id(control, "isKindOfClass:", {f.cls("NSSegmentedControl")}) & 0xff) && f.id(control, "segmentCount") == 3 &&
                f.text(f.id(control, "labelForSegment:", {1})) == "Grid",
            "the group shows as a segmented control");
    static_cast<void>(f.id(group, "setSelectedIndex:", {1}));
    require(f.id(group, "selectedIndex") == 1 && f.id(control, "selectedSegment") == 1, "-setSelectedIndex: selects the segment");
    static_cast<void>(f.id(control, "setSelectedSegment:", {2}));
    static_cast<void>(f.id(control, "sendAction:to:", {f.id(control, "action"), f.id(control, "target")}));
    require(f.id(group, "selectedIndex") == 2 && (f.id(group, "isSelectedAtIndex:", {1}) & 0xff) == 0 && senders == std::vector<Address>{group},
            "choosing a segment selects its subitem and sends the group's action");
    static_cast<void>(f.id(group, "setSelectionMode:", {1}));   // select any
    static_cast<void>(f.id(group, "setSelected:atIndex:", {1, 0}));
    require((f.id(group, "isSelectedAtIndex:", {0}) & 0xff) && (f.id(group, "isSelectedAtIndex:", {2}) & 0xff), "select-any keeps several");
    static_cast<void>(f.id(group, "setSelectionMode:", {2}));   // momentary
    require(static_cast<std::int64_t>(f.id(group, "selectedIndex")) == -1, "a momentary group keeps no selection");
}

// The macOS 11 toolbar items, haptics and help (the frameworks wave, U19).
void modern_toolbar_items(Fixture& f) {
    // A search item's search field is its view.
    const auto search = f.id(f.id(f.cls("NSSearchToolbarItem"), "alloc"), "initWithItemIdentifier:", {f.str("search")});
    const auto field = f.id(search, "searchField");
    require(field && (f.id(field, "isKindOfClass:", {f.cls("NSSearchField")}) & 0xff) && f.id(search, "view") == field &&
                (f.id(search, "resignsFirstResponderWithCancel") & 0xff) == 1,
            "a search toolbar item's field");
    CallRegs width;
    width.set_d(0, 200);
    static_cast<void>(f.msg(search, "setPreferredWidthForSearchField:", width));
    require(f.rect(f.msg(field, "frame")).size.width == 200 && f.msg(search, "preferredWidthForSearchField").d(0) == 200, "the preferred search width");
    // A menu item keeps its menu; a tracking separator its split view and divider.
    const auto menu_item = f.id(f.id(f.cls("NSMenuToolbarItem"), "alloc"), "initWithItemIdentifier:", {f.str("more")});
    const auto menu = f.alloc_init("NSMenu");
    static_cast<void>(f.id(menu_item, "setMenu:", {menu}));
    require(f.id(menu_item, "menu") == menu && (f.id(menu_item, "showsIndicator") & 0xff) == 1, "a menu toolbar item");
    const auto split = f.view({{0, 0}, {300, 200}}, "NSSplitView");
    const auto separator = f.id(f.cls("NSTrackingSeparatorToolbarItem"), "trackingSeparatorToolbarItemWithIdentifier:splitView:dividerIndex:",
                                {f.str("sidebar"), split, 0});
    require(separator && f.id(separator, "splitView") == split && f.id(separator, "dividerIndex") == 0, "a tracking separator item");
    // A sharing item asks its delegate for the items when clicked in a shown toolbar.
    std::vector<Address> asked;
    const auto share_delegate_class = f.subclass("U19ShareItemDelegate", "NSObject");
    f.add(share_delegate_class, "itemsForSharingServicePickerToolbarItem:", [&f, &asked](CpuState& s, GuestMemory&) {
        asked.push_back(s.x[2]);
        s.x[0] = f.array({});
    }, "@@:@");
    const auto share = f.id(f.id(f.cls("NSSharingServicePickerToolbarItem"), "alloc"), "initWithItemIdentifier:", {f.str("share")});
    static_cast<void>(f.id(share, "setLabel:", {f.str("Share")}));
    static_cast<void>(f.id(share, "setDelegate:", {f.alloc_init("U19ShareItemDelegate")}));
    const auto toolbar = f.id(f.id(f.cls("NSToolbar"), "alloc"), "initWithIdentifier:", {f.str("u19")});
    const auto delegate_class = f.subclass("U19ToolbarDelegate", "NSObject");
    f.add(delegate_class, "toolbarDefaultItemIdentifiers:", [&f](CpuState& s, GuestMemory&) { s.x[0] = f.array({f.str("share")}); }, "@@:@");
    f.add(delegate_class, "toolbarAllowedItemIdentifiers:", [&f](CpuState& s, GuestMemory&) { s.x[0] = f.array({f.str("share")}); }, "@@:@");
    f.add(delegate_class, "toolbar:itemForItemIdentifier:willBeInsertedIntoToolbar:", [share](CpuState& s, GuestMemory&) { s.x[0] = share; }, "@@:@@B");
    static_cast<void>(f.id(toolbar, "setDelegate:", {f.alloc_init("U19ToolbarDelegate")}));
    const auto window = f.window({{100, 100}, {300, 200}});
    static_cast<void>(f.id(window, "setToolbar:", {toolbar}));
    static_cast<void>(f.id(window, "makeKeyAndOrderFront:", {0}));
    const auto strip = appkit::instance()->window_state(window)->toolbar_view;
    require(strip != 0, "the toolbar shows");
    gui::Event down;
    down.type = gui::event_type::left_mouse_down;
    down.window = f.id(window, "windowNumber");
    const auto frame = f.rect(f.msg(strip, "frame"));
    down.location = {8 + 10, frame.origin.y + frame.size.height / 2};   // the first item, after the padding
    down.click_count = 1;
    down.pressed_buttons = 1;
    f.server.queue(down);
    auto up = down;
    up.type = gui::event_type::left_mouse_up;
    up.pressed_buttons = 0;
    f.server.queue(up);
    static_cast<void>(f.server.dispatch_messages());
    while (const auto event = f.id(f.app, "nextEventMatchingMask:untilDate:inMode:dequeue:", {~0ULL, 0, 0, 1}))
        static_cast<void>(f.id(f.app, "sendEvent:", {event}));
    require(asked == std::vector<Address>{share}, "clicking a sharing item asks its delegate for the items");
    static_cast<void>(f.id(window, "close"));

    // Haptics do nothing without a Force Touch trackpad; help keeps context help, shows none.
    const auto performer = f.id(f.cls("NSHapticFeedbackManager"), "defaultPerformer");
    require(performer && performer == f.id(f.cls("NSHapticFeedbackManager"), "defaultPerformer"), "the default haptic performer");
    static_cast<void>(f.id(performer, "performFeedbackPattern:performanceTime:", {0, 0}));
    const auto help = f.id(f.cls("NSHelpManager"), "sharedHelpManager");
    const auto object = f.alloc_init("NSObject");
    const auto text = f.str("Context help");
    static_cast<void>(f.id(help, "setContextHelp:forObject:", {text, object}));
    require(f.text(f.id(help, "contextHelpForObject:", {object})) == "Context help" && (f.id(help, "registerBooksInBundle:", {0}) & 0xff) == 0,
            "context help kept; no help books");
    static_cast<void>(f.id(help, "removeContextHelpForObject:", {object}));
    require(f.id(help, "contextHelpForObject:", {object}) == 0, "context help removed");
}

// NSSpeechSynthesizer over AVFAudio and the host's voices (the frameworks
// wave, U15). Without host voices the initializer returns nil; with them, an
// utterance (at volume 0, to the silent output stream main() asks for)
// reaches the delegate's word and finish callbacks (NO when there is no
// audio output to speak to).
// NSAnimationNonblocking: -startAnimation returns at once and the run loop runs the
// frames and the delegate's -animationDidEnd: (Chrome's window-close animator closes
// its window there, after its own close call returned); -stopAnimation ends it at once.
void nonblocking_animation(Fixture& f) {
    static int ended = 0, stopped = 0;
    const auto delegate_class = f.subclass("NonblockingAnimationDelegate", "NSObject");
    f.add(delegate_class, "animationDidEnd:", [](CpuState&, GuestMemory&) { ++ended; });
    f.add(delegate_class, "animationDidStop:", [](CpuState&, GuestMemory&) { ++stopped; });
    const auto delegate = f.alloc_init("NonblockingAnimationDelegate");
    const auto make = [&] {
        CallRegs registers;
        registers.set_d(0, 0.05);
        registers.x[2] = 3;   // NSAnimationLinear
        const auto made = f.msg(f.id(f.cls("NSAnimation"), "alloc"), "initWithDuration:animationCurve:", registers).x0;
        static_cast<void>(f.id(made, "setAnimationBlockingMode:", {1}));   // NSAnimationNonblocking
        static_cast<void>(f.id(made, "setDelegate:", {delegate}));
        return made;
    };
    const auto animation = make();
    static_cast<void>(f.id(animation, "startAnimation"));
    require((f.id(animation, "isAnimating") & 0xff) && ended == 0, "a non-blocking animation runs after -startAnimation returns");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (!ended && std::chrono::steady_clock::now() < deadline) f.spin();
    require(ended == 1 && stopped == 0 && !(f.id(animation, "isAnimating") & 0xff) && f.msg(animation, "currentProgress").s(0) == 1.0f,
            "the run loop runs it to its end (-animationDidEnd:)");
    const auto second = make();
    static_cast<void>(f.id(second, "startAnimation"));
    static_cast<void>(f.id(second, "stopAnimation"));
    require(stopped == 1 && ended == 1 && !(f.id(second, "isAnimating") & 0xff), "-stopAnimation ends it at once (-animationDidStop:)");
    for (int i = 0; i < 4; ++i) f.spin();
    require(ended == 1 && stopped == 1, "nothing runs after the stop");
}

void speech(Fixture& f) {
    const auto synth_class = f.cls("NSSpeechSynthesizer");
    const auto voices = f.id(synth_class, "availableVoices");
    const auto count = f.id(voices, "count");
    if (count == 0) {
        require(f.id(f.id(synth_class, "alloc"), "init") == 0 && f.id(synth_class, "defaultVoice") == 0, "no host voices: no synthesizer");
        std::cout << "[appkit api] speech: the host has no voices\n";
        return;
    }
    const auto first = f.id(voices, "objectAtIndex:", {0});
    require(f.text(f.id(synth_class, "defaultVoice")) == f.text(first), "the host's default voice comes first");
    const auto attributes = f.id(synth_class, "attributesForVoice:", {first});
    require(!f.text(f.id(attributes, "objectForKey:", {f.str("VoiceName")})).empty() &&
                f.text(f.id(attributes, "objectForKey:", {f.str("VoiceIdentifier")})) == f.text(first),
            "a voice's attributes");
    require(f.id(f.id(synth_class, "alloc"), "initWithVoice:", {f.str("no such voice")}) == 0, "an unknown voice");
    const auto synth = f.id(f.id(synth_class, "alloc"), "init");
    require(synth && f.text(f.id(synth, "voice")) == f.text(first), "a synthesizer with the default voice");
    CallRegs silent;
    silent.set_s(0, 0.0f);
    static_cast<void>(f.msg(synth, "setVolume:", silent));
    CallRegs fast;
    fast.set_s(0, 360.0f);
    static_cast<void>(f.msg(synth, "setRate:", fast));
    require(f.msg(synth, "rate").s(0) == 360.0f && f.msg(synth, "volume").s(0) == 0.0f, "rate and volume");
    std::vector<std::string> heard;
    std::optional<bool> finished;
    const auto delegate_class = f.subclass("U15SpeechDelegate", "NSObject");
    f.add(delegate_class, "speechSynthesizer:willSpeakWord:ofString:", [&f, &heard](CpuState& s, GuestMemory&) {
        const auto text = f.text(s.x[5]);
        heard.push_back(s.x[3] + s.x[4] <= text.size() ? text.substr(s.x[3], s.x[4]) : std::string("?"));
    }, "v@:@{_NSRange=QQ}@");
    f.add(delegate_class, "speechSynthesizer:didFinishSpeaking:", [&finished](CpuState& s, GuestMemory&) { finished = (s.x[3] & 0xff) != 0; }, "v@:@B");
    static_cast<void>(f.id(synth, "setDelegate:", {f.alloc_init("U15SpeechDelegate")}));
    require((f.id(synth, "startSpeakingString:", {f.str("Alchemy speaks")}) & 0xff) == 1, "-startSpeakingString:");
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (!finished && std::chrono::steady_clock::now() < deadline) f.spin();
    require(finished.has_value(), "the delegate hears the end of the speech");
    if (*finished) require(!heard.empty() && heard.front() == "Alchemy", "the words reach the delegate as they are spoken");
    std::cout << "[appkit api] speech: " << (*finished ? "spoken" : "cancelled (no audio output)") << ", " << heard.size() << " words\n";
    require((f.id(synth, "isSpeaking") & 0xff) == 0, "not speaking afterwards");
    static_cast<void>(f.id(synth, "release"));
}

} // namespace

int main() {
#ifdef _WIN32
    _putenv_s("ALCHEMY_GUI_NO_ACTIVATE", "1");
    _putenv_s("ALCHEMY_AUDIO_OUTPUT", "null");   // the speech test plays to a silent stream, never the speakers
#endif
    try {
        Fixture f;
        for (const auto& [name, test] : std::initializer_list<std::pair<const char*, void (*)(Fixture&)>>{
                 {"responders_and_cells", responders_and_cells}, {"views", views}, {"windows", windows}, {"menus", menus},
                 {"images_and_cursors", images_and_cursors}, {"alerts_and_panels", alerts_and_panels},
                 {"pasteboards_and_text", pasteboards_and_text}, {"containers_and_controllers", containers_and_controllers},
                 {"toolbars_and_tabs", toolbars_and_tabs}, {"c_functions", c_functions},
                 {"status_items_and_sounds", status_items_and_sounds}, {"app_referenced", app_referenced}, {"toolbar_groups", toolbar_groups},
                 {"modern_toolbar_items", modern_toolbar_items}, {"nonblocking_animation", nonblocking_animation}, {"speech", speech}}) {
            std::cout << "[appkit api] " << name << std::endl;
            test(f);
        }
    } catch (const std::exception& error) {
        std::cerr << "AppKit API test failed: " << error.what() << '\n';
        return 1;
    }
    std::cout << "Alchemy AppKit API tests passed\n";
    return 0;
}
