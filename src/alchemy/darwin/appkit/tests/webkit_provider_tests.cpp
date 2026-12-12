#include "alchemy/darwin/appkit/appkit_internal.hpp"
#include "alchemy/darwin/appkit/tests/fake_window_server.hpp"
#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/gui/runloop.hpp"
#include "alchemy/gui/tests/fill_fixture.hpp"
#include "alchemy/host/network_policy.hpp"
#include "alchemy/host/process.hpp"

namespace {
using namespace fill_test;
namespace gui = alchemy::gui;
gui::testing::FakeWindowServer server;

void navigation(Fixture& f) {
    alchemy::CallRegs frame{};
    frame.set_d(2, 160);
    frame.set_d(3, 90);
    const auto view = f.objc.send(f.send(f.cls("WKWebView"), "alloc"), "initWithFrame:", frame).x0;
    const auto listener = f.objc.register_native_class("AlchemyWebTestDelegate", f.cls("NSObject"), 8);
    Address started{}, finished{}, failed{}, failure{};
    const auto observe = [&](const char* selector, Address& value, bool error) {
        static_cast<void>(f.objc.add_native_method(listener, selector, [&, error](transmute::CpuState& s, transmute::GuestMemory&) {
            require(s.x[2] == view, "delegate received wrong view");
            value = s.x[3];
            if (error) failure = f.send(s.x[4], "code");
        }, false, error ? "v@:@@@" : "v@:@@"));
    };
    observe("webView:didStartProvisionalNavigation:", started, false);
    observe("webView:didFinishNavigation:", finished, false);
    observe("webView:didFailProvisionalNavigation:withError:", failed, true);
    const auto delegate = f.send(f.send(listener, "alloc"), "init");
    f.send(view, "setNavigationDelegate:", {delegate});
    const auto html = f.cf.string("<title>Alchemy</title><body style='margin:0;height:100vh;background:blue'"
                                  " onclick=\"this.style.background='red'\"><p id='p'>content</p>"
                                  "<input id='q' style='position:fixed;inset:0;width:100%;height:100%;"
                                  "background:transparent;border:0' onbeforeinput=\"return event.data!=='!'\""
                                  " oninput='this.dataset.edit=event.inputType'></body>");
    alchemy::network_policy::set_mode_for_testing(alchemy::network_policy::Mode::loopback);
    require(!f.send(view, "loadHTMLString:baseURL:", {html, 0}) && failure == 1, "restricted web content is denied");
    alchemy::network_policy::set_mode_for_testing(std::nullopt);
    require(!f.send(view, "isLoading") && !f.send(view, "title"), "failed load left no page");
    if (alchemy::host::process::environment("ALCHEMY_WEBKIT").value_or("") == "1") {
        const auto app = f.send(f.cls("NSApplication"), "sharedApplication");
        f.send(app, "finishLaunching");
        frame.x[2] = 1;
        frame.x[3] = 2;
        const auto window = f.objc.send(f.send(f.cls("NSWindow"), "alloc"),
            "initWithContentRect:styleMask:backing:defer:", frame).x0;
        f.send(window, "setContentView:", {view});
        f.send(window, "makeKeyAndOrderFront:", {0});
        failure = 0;
        const auto cancelled = f.send(view, "loadHTMLString:baseURL:", {html, 0});
        require(cancelled && f.send(view, "isLoading"), "accepted navigation");
        f.send(view, "stopLoading");
        require(failed == cancelled && static_cast<std::int64_t>(failure) == -999 && !f.send(view, "isLoading"),
                "stopLoading cancels the pending navigation");
        failure = failed = 0;
        const auto nav = f.send(view, "loadHTMLString:baseURL:", {html, 0});
        const auto deadline = gui::monotonic_seconds() + 30;
        auto tick = [] { static_cast<void>(gui::main_run_loop().run_once(gui::default_mode, 0.02, true)); };
        while (!finished && !failure && gui::monotonic_seconds() < deadline) tick();
        require(nav && started == nav && finished == nav && !failure && !f.send(view, "isLoading"), "navigation callback identity");
        const auto bridge = gui::security::bridge();
        std::string result;
        const auto callback = bridge->make_block([&](transmute::CpuState& s, transmute::GuestMemory&) {
            require(!s.x[2] && s.x[1], "JavaScript result");
            result = f.cf.utf8(s.x[1]);
        });
        f.send(view, "evaluateJavaScript:completionHandler:",
               {f.cf.string("document.title + document.getElementById('p').textContent"), callback});
        while (result.empty() && gui::monotonic_seconds() < deadline) tick();
        require(result == "Alchemycontent", "guest JavaScript callback saw the document");
        const auto window_id = f.send(window, "windowNumber");
        bool blue{};
        while (!blue && gui::monotonic_seconds() < deadline) {
            tick();
            f.send(view, "display");
            if (server.screens_by_window.contains(window_id)) {
                const auto pixel = server.pixel(window_id, 100, 25);
                blue = pixel[0] > 230 && pixel[1] < 25 && pixel[2] < 25;
            }
        }
        require(blue, "browser pixels were presented by the WKWebView");
        static_cast<void>(f.objc.add_native_method(listener, "locationInWindow", [](transmute::CpuState& s, transmute::GuestMemory&) {
            s.v[0][0] = std::bit_cast<std::uint64_t>(100.);
            s.v[1][0] = std::bit_cast<std::uint64_t>(25.);
        }, false, "{CGPoint=dd}@:"));
        f.send(view, "mouseDown:", {delegate});
        bool red{};
        while (!red && gui::monotonic_seconds() < deadline) {
            tick();
            f.send(view, "display");
            const auto pixel = server.pixel(window_id, 100, 25);
            red = pixel[0] < 25 && pixel[1] < 25 && pixel[2] > 230;
        }
        require(red, "AppKit input changed the rendered DOM");
        require(f.send(window, "firstResponder") == view, "click makes the web view first responder");
        const auto press = [&](std::uint16_t code, std::string text) {
            gui::Event event;
            event.type = gui::event_type::key_down;
            event.window = window_id;
            event.key_code = code;
            event.characters = event.characters_ignoring_modifiers = text;
            server.queue(event);
            // The real CFRunLoop pumps host messages. Deliver the fake
            // server's pending queue to AppKit before draining NSEvents.
            static_cast<void>(server.dispatch_messages());
            bool delivered{};
            while (const auto next = f.send(app, "nextEventMatchingMask:untilDate:inMode:dequeue:", {~0ULL, 0, 0, 1})) {
                if (f.send(next, "type") == gui::event_type::key_down) delivered = true;
                f.send(app, "sendEvent:", {next});
            }
            require(delivered, "fake server delivered key event");
        };
        f.send(view, "insertText:", {f.cf.string("prefix")});
        press(0, "a");
        press(0x27, "\"");
        press(0x12, "!"); // cancelled by beforeinput
        press(0x0b, "b");
        press(0x33, "\x7f"); // delete backward
        result.clear();
        f.send(view, "evaluateJavaScript:completionHandler:",
               {f.cf.string("document.activeElement.value + ':' + document.activeElement.dataset.edit"), callback});
        while (result.empty() && gui::monotonic_seconds() < deadline) tick();
        bridge->forget_block(callback);
        require(result == "prefixa\":deleteContentBackward", "typed value, literal quote, cancelled insertion and backspace: " + result);
        f.send(window, "close");
    }
    f.send(view, "release");
    f.send(delegate, "release");
}
} // namespace

int main() {
    gui::appkit::set_window_server_override(&server);
    const auto code = fill_test::run("WebKit", {{"navigation", navigation}});
    gui::appkit::set_window_server_override(nullptr);
    return code;
}
