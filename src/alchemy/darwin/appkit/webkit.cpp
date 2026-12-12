#include "alchemy/darwin/kit/completion/graphics/providers.hpp"
#include "alchemy/darwin/kit/completion/runtime/common.hpp"
#include "alchemy/darwin/quartzcore/graphics_support.hpp"
#include "alchemy/gui/runloop.hpp"
#include "alchemy/host/network_policy.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/webview.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <map>

// WebKit: the optional WKWebView engine renders offscreen. A main-loop
// timer transfers the browser's events and captured frames into AppKit.
//   WKWebViewConfiguration, WKPreferences, WKProcessPool,
//   WKUserContentController, WKUserScript, WKWebsiteDataStore and the legacy
//   WebPreferences keep their properties (WebKit's defaults), copy and decode
//   from nibs (the keys Interface Builder archives);
//   WKWebView, WKFlippedView and the legacy WebView are NSViews (decodable,
//   placeable) with their configuration, delegates and
//   main frame (WebFrame).
namespace alchemy::gui::completion_kit::graphics {
namespace {

using WebEvent = host::webview::Event;
struct PageRun {
    host::webview::Request request;
    std::shared_ptr<host::webview::Page> browser;
    TimerId timer{};
    Address navigation{}, image{};
    std::map<std::uint64_t, Address> blocks;
    std::uint64_t next_token{};
    std::string url, title, source_url;
    bool started{}, loaded{};
    double deadline{};
};

// Host state of the WebKit views. NSView instances already carry AppKit's
// host state, so the views' own values live in this side table, keyed by
// the view and dropped in -dealloc.
struct ViewValues {
    Address configuration{}, preferences{}, main_frame{}, back_forward_list{}, custom_user_agent{};   // +1
    Address navigation_delegate{}, ui_delegate{}, frame_load_delegate{}, policy_delegate{};           // weak
    bool draws_background{true};
    bool allows_back_forward_gestures{};
    bool allows_magnification{};
    double magnification{1.0};
    double page_zoom{1.0};
    std::shared_ptr<PageRun> page;
};

bool browser_allowed() {
    // A native browser handles redirects and subresources outside the
    // guest socket layer. It cannot inherit partial network permissions.
    return host::process::environment("ALCHEMY_WEBKIT").value_or("") == "1" &&
           !network_policy::loopback_only() && host::process::environment("ALCHEMY_NETWORK_DENY").value_or("").empty();
}

bool web_url(std::string_view url) {
    return (url.starts_with("https://") || url.starts_with("http://")) &&
           url.find_first_of("\r\n\t") == url.npos && url.find('\0') == url.npos;
}

std::pair<int, int> viewport(Support& support, Address view) {
    const auto bounds = support.send(view, "bounds");
    const auto dimension = [](double n) { return std::isfinite(n) ? static_cast<int>(std::clamp(n, 1., 4096.)) : 1; };
    return {dimension(bounds.d(2)), dimension(bounds.d(3))};
}

Address guest_data(Support& support, std::string_view bytes) {
    rt::GuestBlock buffer(support, bytes);
    return support.send_id(support.objc.find_class("NSData"), "dataWithBytes:length:", {buffer, bytes.size()});
}

std::string script_string(std::string_view source) {
    std::string script = "\"";
    constexpr char digits[] = "0123456789abcdef";
    for (const unsigned char c : source) {
        if (c < 32 || c == '"' || c == '\\') {
            script += "\\x";
            script += digits[c >> 4];
            script += digits[c & 15];
        } else script += static_cast<char>(c);
    }
    return script + "\"";
}

// An array keeps primitive results valid JSON and distinguishes script
// exceptions (WebView2 returns null) from a successful null result.
std::string script_source(std::string_view source) {
    return "(()=>{const v=(0,eval)(" + script_string(source) + ");return v===undefined?[]:[v]})()";
}

// NSRange offsets and DOM text selections are both measured in UTF-16.
// Text from the window server is a string argument, never script source.
void edit(PageRun& page, std::string_view type, std::string_view text, Address start = INT64_MAX, Address length = 0) {
    constexpr std::string_view apply = R"js(
((kind,text,start,length)=>{
  const field = document.activeElement;
  if (!(field instanceof HTMLInputElement || field instanceof HTMLTextAreaElement) ||
      field.disabled || field.readOnly || field.selectionStart === null) return [];
  let a = field.selectionStart, b = field.selectionEnd;
  if (start !== null) {
    if (start > field.value.length || length > field.value.length - start) return [];
    a = start; b = start + length;
  }
  const deleting = kind.startsWith('delete');
  if (deleting && a === b) {
    const back = kind === 'deleteContentBackward';
    const offset = back ? a - 1 : a;
    if (offset < 0 || offset >= field.value.length) return [];
    const part = new Intl.Segmenter(undefined,{granularity:'grapheme'}).segment(field.value).containing(offset);
    a = part.index; b = a + part.segment.length;
  }
  if (!deleting && field.maxLength >= 0 && field.value.length - (b-a) + text.length > field.maxLength) return [];
  const info = {bubbles:true,composed:true,inputType:kind,data:deleting?null:text};
  if (!field.dispatchEvent(new InputEvent('beforeinput',{...info,cancelable:true}))) return [];
  field.setRangeText(text,a,b,'end');
  field.dispatchEvent(new InputEvent('input',info));
  return [];
}))js";
    const auto offset = start == INT64_MAX ? "null" : std::to_string(start);
    host::webview::evaluate(*page.browser, 0, std::string(apply) + "(" + script_string(type) + "," +
                            script_string(text) + "," + offset + "," + std::to_string(length) + ")");
}

void complete_script(Support& support, Address block, Address result, Address error) {
    if (!block) return;
    try { static_cast<void>(rt::invoke_block(support, block, {result, error})); }
    catch (...) { rt::block_release(support, block); throw; }
    rt::block_release(support, block);
}

void close_page(Support& support, const std::shared_ptr<PageRun>& page, bool notify) {
    if (!page) return;
    if (page->timer && main_run_loop_available()) main_run_loop().cancel_timer(page->timer);
    page->timer = 0;
    page->browser.reset();
    support.release(std::exchange(page->navigation, 0));
    support.release(std::exchange(page->image, 0));
    const auto blocks = std::exchange(page->blocks, {});
    for (const auto& [token, block] : blocks) {
        if (notify) complete_script(support, block, 0, rt::error(support, "WKErrorDomain", 3, "Web page closed"));
        else rt::block_release(support, block);
    }
}
struct WebKitViews {
    std::mutex mutex;
    std::map<Address, ViewValues> views;
};

std::shared_ptr<PageRun> current(WebKitViews& views, Address view) {
    std::lock_guard lock(views.mutex);
    const auto it = views.views.find(view);
    return it == views.views.end() ? nullptr : it->second.page;
}

void delegate_event(Support& support, WebKitViews& views, Address view, Address nav, const char* selector, Address error = 0) {
    Address delegate{};
    {
        std::lock_guard lock(views.mutex);
        const auto it = views.views.find(view);
        if (it != views.views.end()) delegate = it->second.navigation_delegate;
    }
    if (!delegate || !support.process.objects().try_retain(delegate)) return;
    try {
        if (support.send_id(delegate, "respondsToSelector:", {support.objc.selector(selector)}) & 0xff) {
            if (error) support.send_id(delegate, selector, {view, nav, error});
            else support.send_id(delegate, selector, {view, nav});
        }
    } catch (...) { support.release(delegate); throw; }
    support.release(delegate);
}

// Callbacks can synchronously deallocate the view or begin a different
// navigation. Recheck the page before processing each subsequent event.
void pump(Support& support, WebKitViews& views, Address view, TimerId timer) {
    const auto page = current(views, view);
    if (!page || page->timer != timer) { main_run_loop().cancel_timer(timer); return; }
    if (!std::exchange(page->started, true)) {
        delegate_event(support, views, view, page->navigation, "webView:didStartProvisionalNavigation:");
        if (current(views, view) != page) return;
    }
    const auto [width, height] = viewport(support, view);
    if (width != page->request.width || height != page->request.height)
        host::webview::resize(*page->browser, page->request.width = width, page->request.height = height);
    auto events = host::webview::poll(*page->browser);
    if (!page->loaded && monotonic_seconds() > page->deadline)
        events.push_back({WebEvent::Kind::failed, "WebKit navigation timed out", {}});
    for (const auto& event : events) {
        if (current(views, view) != page) return;
        switch (event.kind) {
        case WebEvent::Kind::loaded:
            page->title = event.text;
            page->url = event.url == "about:blank" && !page->source_url.empty() ? page->source_url : event.url;
            page->loaded = true;
            delegate_event(support, views, view, page->navigation, "webView:didFinishNavigation:");
            break;
        case WebEvent::Kind::failed: {
            const auto error = rt::error(support, "WKErrorDomain", 1, event.text);
            {
                std::lock_guard lock(views.mutex);
                views.views.at(view).page.reset();
            }
            if (!page->loaded) delegate_event(support, views, view, page->navigation, "webView:didFailProvisionalNavigation:withError:", error);
            else std::fprintf(stderr, "[alchemy webkit] %s\n", event.text.c_str());
            close_page(support, page, true);
            return;
        }
        case WebEvent::Kind::image: {
            const auto image = support.send_id(support.send_id(support.objc.find_class("NSImage"), "alloc"),
                                               "initWithData:", {guest_data(support, event.text)});
            support.release(std::exchange(page->image, image));
            support.send_id(view, "setNeedsDisplay:", {1});
            break;
        }
        case WebEvent::Kind::result:
        case WebEvent::Kind::exception: {
            const auto entry = page->blocks.extract(event.token);
            if (entry.empty()) break;
            Address result{}, error{};
            if (event.kind == WebEvent::Kind::result) {
                const auto array = support.send_id(support.objc.find_class("NSJSONSerialization"),
                    "JSONObjectWithData:options:error:", {guest_data(support, event.text), 0, 0});
                if (!array) error = rt::error(support, "WKErrorDomain", 5, "Script result cannot be represented");
                else if (support.send_id(array, "count")) result = support.send_id(array, "objectAtIndex:", {0});
            } else error = rt::error(support, "WKErrorDomain", 4, event.text);
            complete_script(support, entry.mapped(), result, error);
            break;
        }
        }
    }
}

void log_no_engine_once(std::string_view what) {
    static std::atomic<bool> logged{false};
    if (!logged.exchange(true) || host::process::environment("ALCHEMY_TRACE_WEBKIT").value_or("") == "1") {
        std::fprintf(stderr, "[alchemy webkit] %.*s: no embedded HTML engine; reporting WKErrorUnknown\n",
                     static_cast<int>(what.size()), what.data());
        std::fflush(stderr);
    }
}

void maybe_strict_abort(std::string_view what) {
    if (host::process::environment("ALCHEMY_WEBKIT_STRICT").value_or("") == "1") {
        unsupported("WebKit " + std::string(what) +
                    ": Alchemy has no HTML engine, so web content cannot be loaded or shown");
    }
    log_no_engine_once(what);
}

} // namespace

void install_webkit(Support& support) {
    ProcessContext::add_provider_library(std::string(webkit_library));
    auto* sp = &support;
    const auto key = [sp](const char* name) { return sp->cf.constant_string(name); };
    // -initWithCoder: helpers for nib / keyed decoding.
    const auto decode_object = [sp, key](Address coder, const char* name) { return sp->send_id(coder, "decodeObjectForKey:", {key(name)}); };
    const auto has = [sp, key](Address coder, const char* name) {
        return (sp->send_id(coder, "containsValueForKey:", {key(name)}) & 0xff) != 0;
    };
    const auto decode_bool = [sp, key](Address coder, const char* name) {
        return (sp->send_id(coder, "decodeBoolForKey:", {key(name)}) & 0xff) != 0;
    };
    const auto decode_double = [sp, key](Address coder, const char* name) {
        CallRegs registers;
        registers.x[2] = key(name);
        return sp->send(coder, "decodeDoubleForKey:", registers).d(0);
    };
    const auto make = [sp](const char* class_name) {
        return sp->send_id(sp->send_id(sp->objc.find_class(class_name), "alloc"), "init");   // +1
    };

    // ---- WKPreferences -------------------------------------------------------------------------
    const auto preferences = support.declare_class("WKPreferences", "NSObject", webkit_library);
    Props(support, preferences)
        .lifecycle()
        .real("minimumFontSize", "setMinimumFontSize:")
        .boolean("javaScriptEnabled", "setJavaScriptEnabled:", true)
        .boolean("javaScriptCanOpenWindowsAutomatically", "setJavaScriptCanOpenWindowsAutomatically:", false)
        .boolean("tabFocusesLinks", "setTabFocusesLinks:", false)
        .boolean("shouldPrintBackgrounds", "setShouldPrintBackgrounds:", false)
        .boolean("isTextInteractionEnabled", "setTextInteractionEnabled:", true)
        .boolean("isFraudulentWebsiteWarningEnabled", "setFraudulentWebsiteWarningEnabled:", true)
        .boolean("isElementFullscreenEnabled", "setElementFullscreenEnabled:", false)
        .boolean("javaEnabled", "setJavaEnabled:", false)
        .boolean("plugInsEnabled", "setPlugInsEnabled:", false);
    support.method(preferences, "initWithCoder:", [sp, has, decode_bool, decode_double](CpuState& s, GuestMemory&) {
        const auto self = s.x[0], coder = s.x[2];
        for (const auto* name : {"javaScriptEnabled", "javaScriptCanOpenWindowsAutomatically", "tabFocusesLinks",
                                 "shouldPrintBackgrounds"})
            if (has(coder, name)) bag_set_raw(*sp, self, name, {decode_bool(coder, name) ? 1ULL : 0ULL, 0, 0, 0});
        if (has(coder, "textInteractionEnabled"))
            bag_set_raw(*sp, self, "isTextInteractionEnabled", {decode_bool(coder, "textInteractionEnabled") ? 1ULL : 0ULL, 0, 0, 0});
        if (has(coder, "minimumFontSize"))
            bag_set_raw(*sp, self, "minimumFontSize", {std::bit_cast<std::uint64_t>(decode_double(coder, "minimumFontSize")), 0, 0, 0});
        s.x[0] = self;
    }, "@@:@");

    // ---- WKProcessPool, WKWebsiteDataStore --------------------------------------------------------
    const auto pool = support.declare_class("WKProcessPool", "NSObject", webkit_library);
    Props(support, pool).lifecycle();
    support.method(pool, "initWithCoder:", [](CpuState&, GuestMemory&) {}, "@@:@");   // no archived state
    const auto store = support.declare_class("WKWebsiteDataStore", "NSObject", webkit_library);
    Props(support, store).lifecycle().boolean("isPersistent", nullptr, true);
    struct Stores { Address persistent{}, ephemeral{}; };
    auto stores = std::make_shared<Stores>();
    const auto shared_store = [sp, store, stores](bool persistent) {
        auto& slot = persistent ? stores->persistent : stores->ephemeral;
        if (!slot) {
            slot = sp->send_id(sp->send_id(store, "alloc"), "init");
            if (const auto record = sp->process.objects().find(slot)) record->immortal = true;
            bag_set_raw(*sp, slot, "isPersistent", {persistent ? 1ULL : 0ULL, 0, 0, 0});
        }
        return slot;
    };
    support.method(store, "defaultDataStore", [shared_store](CpuState& s, GuestMemory&) { s.x[0] = shared_store(true); }, "@@:", true);
    support.method(store, "nonPersistentDataStore", [sp, store](CpuState& s, GuestMemory&) {
        const auto made = sp->send_id(sp->send_id(store, "alloc"), "init");
        bag_set_raw(*sp, made, "isPersistent", {0, 0, 0, 0});
        s.x[0] = sp->send_id(made, "autorelease");
    }, "@@:", true);
    // A decoded store is the default (persistent) store or a non-persistent one.
    support.method(store, "initWithCoder:", [sp, has, decode_bool, shared_store](CpuState& s, GuestMemory&) {
        const bool is_default = !has(s.x[2], "isDefaultDataStore") || decode_bool(s.x[2], "isDefaultDataStore");
        if (is_default) {
            sp->release(s.x[0]);
            s.x[0] = sp->retain(shared_store(true));
        } else {
            bag_set_raw(*sp, s.x[0], "isPersistent", {0, 0, 0, 0});
        }
    }, "@@:@");

    // ---- WKContentRuleListStore: no content rule lists (OBS) ---------------------------------
    // Neither native engine accepts WebKit content rule lists. The
    // completion handlers run before the call returns, with the
    // WKErrorDomain errors WKErrorContentRuleListStoreCompileFailed (6),
    // ...LookUpFailed (7) and ...RemoveFailed (8); the identifier list is empty.
    const auto rule_store = support.declare_class("WKContentRuleListStore", "NSObject", webkit_library);
    auto default_rule_store = std::make_shared<Address>(0);
    support.method(rule_store, "defaultStore", [sp, rule_store, default_rule_store](CpuState& s, GuestMemory&) {
        if (!*default_rule_store) {
            *default_rule_store = sp->send_id(sp->send_id(rule_store, "alloc"), "init");
            if (const auto record = sp->process.objects().find(*default_rule_store)) record->immortal = true;
        }
        s.x[0] = *default_rule_store;
    }, "@@:", true);
    support.method(rule_store, "storeWithURL:", [sp, rule_store](CpuState& s, GuestMemory&) {
        s.x[0] = sp->send_id(sp->send_id(sp->send_id(rule_store, "alloc"), "init"), "autorelease");
    }, "@@:@", true);
    const auto rule_error = [sp](std::int64_t code, std::string_view what) {
        return rt::error(*sp, "WKErrorDomain", code, std::string(what) + ": content rule lists are unavailable");
    };
    // (identifier, encodedContentRuleList, completionHandler(WKContentRuleList *, NSError *))
    support.method(rule_store, "compileContentRuleListForIdentifier:encodedContentRuleList:completionHandler:", [sp, rule_error](CpuState& s, GuestMemory&) {
        if (s.x[4]) static_cast<void>(rt::invoke_block(*sp, s.x[4], {0, rule_error(6, "compiling a content rule list")}));
    }, "v@:@@@?");
    support.method(rule_store, "lookUpContentRuleListForIdentifier:completionHandler:", [sp, rule_error](CpuState& s, GuestMemory&) {
        if (s.x[3]) static_cast<void>(rt::invoke_block(*sp, s.x[3], {0, rule_error(7, "looking up a content rule list")}));
    }, "v@:@@?");
    support.method(rule_store, "removeContentRuleListForIdentifier:completionHandler:", [sp, rule_error](CpuState& s, GuestMemory&) {
        if (s.x[3]) static_cast<void>(rt::invoke_block(*sp, s.x[3], {rule_error(8, "removing a content rule list")}));
    }, "v@:@@?");
    support.method(rule_store, "getAvailableContentRuleListIdentifiers:", [sp](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(rt::invoke_block(*sp, s.x[2], {rt::array(*sp, std::span<const Address>{})}));
    }, "v@:@?");

    // ---- WKUserScript, WKUserContentController ------------------------------------------------
    const auto script = support.declare_class("WKUserScript", "NSObject", webkit_library);
    Props(support, script)
        .lifecycle()
        .object("source", nullptr)
        .integer("injectionTime", nullptr)
        .boolean("isForMainFrameOnly", nullptr, true);
    support.method(script, "initWithSource:injectionTime:forMainFrameOnly:", [sp](CpuState& s, GuestMemory&) {
        bag_set_object(*sp, s.x[0], "source", s.x[2], true);
        bag_set_raw(*sp, s.x[0], "injectionTime", {s.x[3], 0, 0, 0});
        bag_set_raw(*sp, s.x[0], "isForMainFrameOnly", {flag(s, 4) ? 1ULL : 0ULL, 0, 0, 0});
    }, "@@:@qB");
    const auto controller = support.declare_class("WKUserContentController", "NSObject", webkit_library);
    Props(support, controller).lifecycle();
    const auto mutable_list = [sp](Address self, const char* name) {
        auto list = bag_object(*sp, self, name);
        if (!list) {
            const auto made = sp->cf.array({}, true);
            bag_set_object(*sp, self, name, made);
            sp->release(made);
            list = bag_object(*sp, self, name);
        }
        return list;
    };
    support.method(controller, "userScripts", [sp](CpuState& s, GuestMemory&) {
        const auto list = bag_object(*sp, s.x[0], "userScripts");
        s.x[0] = list ? sp->send_id(sp->send_id(list, "copy"), "autorelease") : sp->send_id(sp->cf.array({}), "autorelease");
    }, "@@:");
    support.method(controller, "addUserScript:", [sp, mutable_list](CpuState& s, GuestMemory&) {
        if (!s.x[2]) fail("-[WKUserContentController addUserScript:] with nil");
        sp->send_id(mutable_list(s.x[0], "userScripts"), "addObject:", {s.x[2]});
    }, "v@:@");
    support.method(controller, "removeAllUserScripts", [sp](CpuState& s, GuestMemory&) {
        bag_set_object(*sp, s.x[0], "userScripts", 0);
    }, "v@:");
    // Script message handlers: recorded by name (no page ever posts one).
    support.method(controller, "addScriptMessageHandler:name:", [sp](CpuState& s, GuestMemory&) {
        const auto name = sp->cf.utf8(s.x[3]);
        if (bag_object(*sp, s.x[0], "handler:" + name))
            fail("-[WKUserContentController addScriptMessageHandler:name:] a handler named '" + name + "' already exists");
        bag_set_object(*sp, s.x[0], "handler:" + name, s.x[2]);
    }, "v@:@@");
    support.method(controller, "removeScriptMessageHandlerForName:", [sp](CpuState& s, GuestMemory&) {
        bag_set_object(*sp, s.x[0], "handler:" + sp->cf.utf8(s.x[2]), 0);
    }, "v@:@");
    support.method(controller, "initWithCoder:", [](CpuState&, GuestMemory&) {}, "@@:@");

    // ---- WKWebViewConfiguration ------------------------------------------------------------------
    const auto configuration = support.declare_class("WKWebViewConfiguration", "NSObject", webkit_library);
    // Lazily made defaults, as WebKit creates them on first access.
    const auto lazy = [sp, make](const char* name, const char* class_name) {
        return [sp, make, name, class_name](CpuState& s, GuestMemory&) {
            auto value = bag_object(*sp, s.x[0], name);
            if (!value) {
                const auto made = make(class_name);
                bag_set_object(*sp, s.x[0], name, made);
                sp->release(made);
                value = made;
            }
            s.x[0] = value;
        };
    };
    Props(support, configuration)
        .lifecycle()
        // The getters (lazily made defaults) are below.
        .object_setter("preferences", "setPreferences:")
        .object_setter("userContentController", "setUserContentController:")
        .object_setter("processPool", "setProcessPool:")
        .object_setter("websiteDataStore", "setWebsiteDataStore:")
        .object("applicationNameForUserAgent", "setApplicationNameForUserAgent:", true)
        .boolean("suppressesIncrementalRendering", "setSuppressesIncrementalRendering:", false)
        .boolean("allowsAirPlayForMediaPlayback", "setAllowsAirPlayForMediaPlayback:", true)
        .integer("userInterfaceDirectionPolicy", "setUserInterfaceDirectionPolicy:", 0)
        .boolean("_drawsBackground", "_setDrawsBackground:", true);
    support.method(configuration, "preferences", lazy("preferences", "WKPreferences"), "@@:");
    support.method(configuration, "userContentController", lazy("userContentController", "WKUserContentController"), "@@:");
    support.method(configuration, "processPool", lazy("processPool", "WKProcessPool"), "@@:");
    support.method(configuration, "websiteDataStore", [sp, shared_store](CpuState& s, GuestMemory&) {
        const auto value = bag_object(*sp, s.x[0], "websiteDataStore");
        s.x[0] = value ? value : shared_store(true);
    }, "@@:");
    support.method(configuration, "initWithCoder:", [sp, has, decode_object, decode_bool](CpuState& s, GuestMemory&) {
        const auto self = s.x[0], coder = s.x[2];
        for (const auto* name : {"preferences", "userContentController", "processPool", "websiteDataStore", "applicationNameForUserAgent"})
            if (has(coder, name)) bag_set_object(*sp, self, name, decode_object(coder, name));
        for (const auto* name : {"suppressesIncrementalRendering", "allowsAirPlayForMediaPlayback"})
            if (has(coder, name)) bag_set_raw(*sp, self, name, {decode_bool(coder, name) ? 1ULL : 0ULL, 0, 0, 0});
        if (has(coder, "drawsBackground"))
            bag_set_raw(*sp, self, "_drawsBackground", {decode_bool(coder, "drawsBackground") ? 1ULL : 0ULL, 0, 0, 0});
    }, "@@:@");

    // ---- views -----------------------------------------------------------------------------------------
    auto views = std::make_shared<WebKitViews>();
    const auto values = [views](Address view) -> ViewValues& { return views->views[view]; };
    const auto view_dealloc = [sp, views](Address cls) {
        sp->method(cls, "dealloc", [sp, views, cls](CpuState& s, GuestMemory&) {
            ViewValues gone;
            {
                std::lock_guard lock(views->mutex);
                if (const auto it = views->views.find(s.x[0]); it != views->views.end()) { gone = it->second; views->views.erase(it); }
            }
            close_page(*sp, gone.page, false);
            for (const auto object : {gone.configuration, gone.preferences, gone.main_frame, gone.back_forward_list,
                                      gone.custom_user_agent})
                sp->release(object);
            static_cast<void>(sp->objc.send_super(s.x[0], cls, sp->objc.selector("dealloc")));
        }, "v@:");
    };
    enum class Storage { weak, retain, copy };
    const auto view_object = [sp, views, values](Address cls, const char* getter, const char* setter, Address ViewValues::*member, Storage storage) {
        if (getter)
            sp->method(cls, getter, [views, values, member](CpuState& s, GuestMemory&) {
                std::lock_guard lock(views->mutex);
                s.x[0] = values(s.x[0]).*member;
            }, "@@:");
        if (!setter) return;
        sp->method(cls, setter, [sp, views, values, member, storage](CpuState& s, GuestMemory&) {
            auto value = s.x[2];
            // NSString's copy also adopts guest literals before the object store sees them.
            if (value && storage == Storage::copy) value = sp->send_id(value, "copy");
            else if (storage == Storage::retain) value = sp->retain(value);
            Address old{};
            {
                std::lock_guard lock(views->mutex);
                old = std::exchange(values(s.x[0]).*member, value);
            }
            if (storage != Storage::weak) sp->release(old);
        }, "v@:@");
    };

    const auto flipped = support.declare_class("WKFlippedView", "NSView", webkit_library);
    support.method(flipped, "isFlipped", [](CpuState& s, GuestMemory&) { s.x[0] = 1; }, "B@:");

    const auto web_view = support.declare_class("WKWebView", "NSView", webkit_library);
    view_dealloc(web_view);
    view_object(web_view, "navigationDelegate", "setNavigationDelegate:", &ViewValues::navigation_delegate, Storage::weak);
    view_object(web_view, "UIDelegate", "setUIDelegate:", &ViewValues::ui_delegate, Storage::weak);
    // The configuration is copied, as WebKit does.
    const auto adopt_configuration = [sp, views, values, make](Address self, Address given) {
        const auto copy = given ? sp->send_id(given, "copy") : make("WKWebViewConfiguration");
        Address old{};
        {
            std::lock_guard lock(views->mutex);
            old = std::exchange(values(self).configuration, copy);
        }
        sp->release(old);
    };
    support.method(web_view, "configuration", [sp, views, values](CpuState& s, GuestMemory&) {
        Address value{};
        { std::lock_guard lock(views->mutex); value = values(s.x[0]).configuration; }
        s.x[0] = value ? sp->send_id(sp->send_id(value, "copy"), "autorelease") : 0;
    }, "@@:");
    support.method(web_view, "initWithFrame:configuration:", [sp, web_view, adopt_configuration](CpuState& s, GuestMemory&) {
        const auto configuration = s.x[2];
        CallRegs registers;
        for (unsigned i = 0; i < 4; ++i) registers.v[i] = s.v[i];
        const auto self = sp->objc.send_super(s.x[0], web_view, sp->objc.selector("initWithFrame:"), registers).x0;
        if (self) adopt_configuration(self, configuration);
        s.x[0] = self;
    }, "@@:{CGRect={CGPoint=dd}{CGSize=dd}}@");
    support.method(web_view, "initWithFrame:", [sp, web_view, adopt_configuration](CpuState& s, GuestMemory&) {
        CallRegs registers;
        for (unsigned i = 0; i < 4; ++i) registers.v[i] = s.v[i];
        const auto self = sp->objc.send_super(s.x[0], web_view, sp->objc.selector("initWithFrame:"), registers).x0;
        if (self) adopt_configuration(self, 0);
        s.x[0] = self;
    }, "@@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    support.method(web_view, "initWithCoder:", [sp, web_view, adopt_configuration, decode_object](CpuState& s, GuestMemory&) {
        const auto coder = s.x[2];
        CallRegs registers;
        registers.x[2] = coder;
        const auto self = sp->objc.send_super(s.x[0], web_view, sp->objc.selector("initWithCoder:"), registers).x0;
        if (self) adopt_configuration(self, decode_object(coder, "configuration"));
        s.x[0] = self;
    }, "@@:@");
    support.method(web_view, "_setDrawsBackground:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).draws_background = flag(s, 2);
    }, "v@:B");
    support.method(web_view, "_drawsBackground", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_bool(s, values(s.x[0]).draws_background);
    }, "B@:");
    // Modern WebKit model classes (navigation, security origin, frames, script messages, history, cookies).
    const auto wk_navigation = support.declare_class("WKNavigation", "NSObject", webkit_library);
    Props(support, wk_navigation).lifecycle().integer("effectiveContentMode", nullptr, 0);

    const auto wk_origin = support.declare_class("WKSecurityOrigin", "NSObject", webkit_library);
    Props(support, wk_origin).lifecycle().object("protocol", nullptr).object("host", nullptr).integer("port", nullptr, 0);

    const auto wk_frame_info = support.declare_class("WKFrameInfo", "NSObject", webkit_library);
    Props(support, wk_frame_info)
        .lifecycle()
        .boolean("isMainFrame", nullptr, true)
        .object("request", nullptr)
        .object("securityOrigin", nullptr)
        .object("webView", nullptr);

    const auto wk_nav_action = support.declare_class("WKNavigationAction", "NSObject", webkit_library);
    Props(support, wk_nav_action)
        .lifecycle()
        .object("sourceFrame", nullptr)
        .object("targetFrame", nullptr)
        .integer("navigationType", nullptr, -1)
        .object("request", nullptr)
        .integer("modifierFlags", nullptr, 0)
        .integer("buttonNumber", nullptr, 0);

    const auto wk_nav_response = support.declare_class("WKNavigationResponse", "NSObject", webkit_library);
    Props(support, wk_nav_response)
        .lifecycle()
        .boolean("isForMainFrame", nullptr, true)
        .object("response", nullptr)
        .boolean("canShowMIMEType", nullptr, true);

    const auto wk_script_msg = support.declare_class("WKScriptMessage", "NSObject", webkit_library);
    Props(support, wk_script_msg)
        .lifecycle()
        .object("body", nullptr)
        .object("webView", nullptr)
        .object("frameInfo", nullptr)
        .object("name", nullptr);

    const auto wk_bf_item = support.declare_class("WKBackForwardListItem", "NSObject", webkit_library);
    Props(support, wk_bf_item).lifecycle().object("URL", nullptr).object("title", nullptr).object("initialURL", nullptr);

    const auto wk_bf_list = support.declare_class("WKBackForwardList", "NSObject", webkit_library);
    Props(support, wk_bf_list).lifecycle();
    for (const auto* name : {"currentItem", "backItem", "forwardItem"})
        support.method(wk_bf_list, name, [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");
    for (const auto* name : {"backList", "forwardList"})
        support.method(wk_bf_list, name, [sp](CpuState& s, GuestMemory&) { s.x[0] = sp->send_id(sp->cf.array({}), "autorelease"); }, "@@:");
    support.method(wk_bf_list, "itemAtIndex:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:q");

    const auto wk_webpage_prefs = support.declare_class("WKWebpagePreferences", "NSObject", webkit_library);
    Props(support, wk_webpage_prefs)
        .lifecycle()
        .integer("preferredContentMode", "setPreferredContentMode:", 0)
        .boolean("allowsContentJavaScript", "setAllowsContentJavaScript:", true);

    const auto wk_cookie_store = support.declare_class("WKHTTPCookieStore", "NSObject", webkit_library);
    Props(support, wk_cookie_store).lifecycle();
    support.method(wk_cookie_store, "getAllCookies:", [sp](CpuState& s, GuestMemory&) {
        if (s.x[2]) static_cast<void>(rt::invoke_block(*sp, s.x[2], {rt::array(*sp, std::span<const Address>{})}));
    }, "v@:@?");
    for (const auto* name : {"setCookie:completionHandler:", "deleteCookie:completionHandler:"}) {
        support.method(wk_cookie_store, name, [sp](CpuState& s, GuestMemory&) {
            if (s.x[3]) static_cast<void>(rt::invoke_block(*sp, s.x[3], {}));
        }, "v@:@@?");
    }
    for (const auto* name : {"addObserver:", "removeObserver:"})
        support.method(wk_cookie_store, name, [](CpuState&, GuestMemory&) {}, "v@:@");

    const auto data_store_cls = support.objc.find_class("WKWebsiteDataStore");
    if (data_store_cls) {
        support.method(data_store_cls, "httpCookieStore", [sp, make](CpuState& s, GuestMemory&) {
            auto store = bag_object(*sp, s.x[0], "httpCookieStore");
            if (!store) {
                store = make("WKHTTPCookieStore");
                bag_set_object(*sp, s.x[0], "httpCookieStore", store);
                sp->release(store);
                store = bag_object(*sp, s.x[0], "httpCookieStore");
            }
            s.x[0] = store;
        }, "@@:");
    }

    support.method(web_view, "serverTrust", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");
    support.method(web_view, "title", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        s.x[0] = page && page->loaded ? rt::string(*sp, page->title) : 0;
    }, "@@:");
    support.method(web_view, "URL", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        s.x[0] = page && !page->url.empty() ? sp->send_id(sp->objc.find_class("NSURL"), "URLWithString:", {rt::string(*sp, page->url)}) : 0;
    }, "@@:");
    support.method(web_view, "drawRect:", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        if (!page || !page->image) return;
        const auto bounds = sp->send(s.x[0], "bounds");
        CallRegs draw;
        for (unsigned i = 0; i < 4; ++i) draw.set_d(i, bounds.d(i));
        static_cast<void>(sp->send(page->image, "drawInRect:", draw));
    }, "v@:{CGRect={CGPoint=dd}{CGSize=dd}}");
    // The browser is offscreen. Route AppKit point coordinates to the DOM
    // without activating or exposing a host window.
    support.method(web_view, "mouseDown:", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        if (!page || !page->loaded || !page->request.javascript) return;
        const auto point = sp->send(s.x[2], "locationInWindow");
        CallRegs from;
        from.set_d(0, point.d(0));
        from.set_d(1, point.d(1));
        const auto local = sp->send(s.x[0], "convertPoint:fromView:", from);
        const auto rect = sp->send(s.x[0], "bounds");
        const auto x = local.d(0) - rect.d(0);
        auto y = local.d(1) - rect.d(1);
        if (!(sp->send_id(s.x[0], "isFlipped") & 0xff)) y = rect.d(3) - y;
        if (!(x >= 0 && x < rect.d(2) && y >= 0 && y < rect.d(3))) return;
        const auto window = sp->send_id(s.x[0], "window");
        if (window) sp->send_id(window, "makeFirstResponder:", {s.x[0]});
        if (current(*views, s.x[0]) != page) return;
        host::webview::evaluate(*page->browser, 0,
            "(()=>{const e=document.elementFromPoint(" + std::to_string(x) + "," + std::to_string(y) +
            ");e?.focus?.();e?.click?.();return []})()");
    }, "v@:@");
    support.method(web_view, "acceptsFirstResponder", [](CpuState& s, GuestMemory&) { put_bool(s, true); }, "B@:");
    support.method(web_view, "keyDown:", [sp](CpuState& s, GuestMemory&) {
        const std::array<Address, 1> event{s.x[2]};
        sp->send_id(s.x[0], "interpretKeyEvents:", {rt::array(*sp, event)});
    }, "v@:@");
    for (const bool range : {false, true}) {
        support.method(web_view, range ? "insertText:replacementRange:" : "insertText:", [sp, views, range](CpuState& s, GuestMemory&) {
            const auto page = current(*views, s.x[0]);
            if (!page || !page->loaded || !page->request.javascript) return;
            auto string = s.x[2];
            if (sp->send_id(string, "isKindOfClass:", {sp->objc.find_class("NSAttributedString")}) & 0xff)
                string = sp->send_id(string, "string");
            const auto text = rt::text(*sp, string);
            if (!text.empty() && page->browser)
                edit(*page, "insertText", text, range ? s.x[3] : INT64_MAX, range ? s.x[4] : 0);
        }, range ? "v@:@{_NSRange=QQ}" : "v@:@");
    }
    for (const bool backward : {false, true}) {
        support.method(web_view, backward ? "deleteBackward:" : "deleteForward:", [views, backward](CpuState& s, GuestMemory&) {
            const auto page = current(*views, s.x[0]);
            if (page && page->loaded && page->request.javascript)
                edit(*page, backward ? "deleteContentBackward" : "deleteContentForward", "");
        }, "v@:@");
    }
    support.method(web_view, "scrollWheel:", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        if (!page || !page->loaded || !page->request.javascript) return;
        const auto x = sp->send(s.x[2], "scrollingDeltaX").d(0);
        const auto y = sp->send(s.x[2], "scrollingDeltaY").d(0);
        if (std::isfinite(x) && std::isfinite(y))
            host::webview::evaluate(*page->browser, 0, "[window.scrollBy(" + std::to_string(-x) + "," + std::to_string(-y) + ")]");
    }, "v@:@");
    support.method(web_view, "backForwardList", [sp, views, values, make](CpuState& s, GuestMemory&) {
        Address list{};
        {
            std::lock_guard lock(views->mutex);
            list = values(s.x[0]).back_forward_list;
        }
        if (!list) {
            list = make("WKBackForwardList");
            std::lock_guard lock(views->mutex);
            values(s.x[0]).back_forward_list = list;
        }
        s.x[0] = list;
    }, "@@:");
    view_object(web_view, "customUserAgent", "setCustomUserAgent:", &ViewValues::custom_user_agent, Storage::copy);
    support.method(web_view, "allowsBackForwardNavigationGestures", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_bool(s, values(s.x[0]).allows_back_forward_gestures);
    }, "B@:");
    support.method(web_view, "setAllowsBackForwardNavigationGestures:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).allows_back_forward_gestures = flag(s, 2);
    }, "v@:B");
    support.method(web_view, "allowsMagnification", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_bool(s, values(s.x[0]).allows_magnification);
    }, "B@:");
    support.method(web_view, "setAllowsMagnification:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).allows_magnification = flag(s, 2);
    }, "v@:B");
    support.method(web_view, "magnification", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_d(s, 0, values(s.x[0]).magnification);
    }, "d@:");
    support.method(web_view, "setMagnification:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).magnification = std::bit_cast<double>(s.v[0][0]);
    }, "v@:d");
    support.method(web_view, "pageZoom", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_d(s, 0, values(s.x[0]).page_zoom);
    }, "d@:");
    support.method(web_view, "setPageZoom:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).page_zoom = std::bit_cast<double>(s.v[0][0]);
    }, "v@:d");
    for (const auto* name : {"canGoBack", "canGoForward", "hasOnlySecureContent"})
        support.method(web_view, name, [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    support.method(web_view, "isLoading", [views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        put_bool(s, page && !page->loaded);
    }, "B@:");
    support.method(web_view, "estimatedProgress", [views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        put_d(s, 0, page ? (page->loaded ? 1.0 : 0.1) : 0.0);
    }, "d@:");
    support.method(web_view, "stopLoading", [sp, views, values](CpuState& s, GuestMemory&) {
        const auto view = s.x[0];
        const auto page = current(*views, view);
        if (!page || page->loaded) return;
        { std::lock_guard lock(views->mutex); values(view).page.reset(); }
        delegate_event(*sp, *views, view, page->navigation, "webView:didFailProvisionalNavigation:withError:",
                       rt::error(*sp, "NSURLErrorDomain", -999, "Navigation cancelled"));
        close_page(*sp, page, true);
    }, "v@:");
    for (const auto* name : {"loadHTMLString:baseURL:", "loadData:MIMEType:characterEncodingName:baseURL:",
                             "loadFileURL:allowingReadAccessToURL:", "loadRequest:",
                             "reload", "reloadFromOrigin", "goBack", "goForward"}) {
        const std::string what = std::string("-[WKWebView ") + name + "]";
        const std::string_view selector(name);
        const char* types = selector.starts_with("loadData:") ? "@@:@@@@" : selector == "loadRequest:" ? "@@:@" :
                            selector.starts_with("load") ? "@@:@@" : "@@:";
        support.method(web_view, name, [sp, views, values, make, what, selector](CpuState& s, GuestMemory&) {
            const auto self = s.x[0];
            const auto prior = current(*views, self);
            const auto reject = [&](std::string_view reason) {
                if (host::process::environment("ALCHEMY_WEBKIT_STRICT").value_or("") == "1")
                    unsupported(what + ": " + std::string(reason));
                delegate_event(*sp, *views, self, 0, "webView:didFailProvisionalNavigation:withError:",
                               rt::error(*sp, "WKErrorDomain", 1, reason));
                s.x[0] = 0;
            };
            if (!browser_allowed() || !main_run_loop_available() || !sp->on_main_thread())
                return reject("Embedded browser disabled, network restricted or no main run loop");
            auto page = std::make_shared<PageRun>();
            auto& request = page->request;
            const auto absolute = [sp](Address url) { return rt::text(*sp, sp->send_id(url, "absoluteString")); };
            if (selector == "loadHTMLString:baseURL:") {
                request.html = rt::text(*sp, s.x[2]);
                request.base_url = absolute(s.x[3]);
            } else if (selector.starts_with("loadData:") || selector.starts_with("loadFileURL:")) {
                Address data = s.x[2];
                if (selector.starts_with("loadFileURL:")) {
                    // Resolve only the requested HTML through guest Foundation.
                    // Never give the host engine a file URL or directory grant.
                    if (!(sp->send_id(s.x[2], "isFileURL") & 0xff) || !(sp->send_id(s.x[3], "isFileURL") & 0xff))
                        return reject("File navigation requires two local file URLs");
                    const auto path = sp->cf.url_path(s.x[2]);
                    auto root = sp->cf.url_path(s.x[3]);
                    if (root.size() > 1 && root.back() == '/') root.pop_back();
                    if (path.empty() || root.empty() || !path.starts_with('/') || path.find("/../") != path.npos ||
                        (path != root && root != "/" && !path.starts_with(root + "/")) ||
                        (!path.ends_with(".html") && !path.ends_with(".htm"))) return reject("Expected an HTML file within the read scope");
                    data = sp->send_id(sp->objc.find_class("NSData"), "dataWithContentsOfURL:", {s.x[2]});
                    if (!data) return reject("Guest HTML file unavailable");
                    page->source_url = absolute(s.x[2]);
                } else {
                    const auto mime = rt::text(*sp, s.x[3]);
                    const auto encoding = rt::text(*sp, s.x[4]);
                    if (mime != "text/html" || (encoding != "utf-8" && encoding != "UTF-8"))
                        return reject("Only UTF-8 HTML data is supported");
                    request.base_url = absolute(s.x[5]);
                }
                const auto size = sp->send_id(data, "length");
                if (size > 2 * 1024 * 1024) return reject("HTML document too large");
                request.html.resize(size);
                if (size) sp->memory().read_bytes(sp->send_id(data, "bytes"),
                    std::span(reinterpret_cast<std::uint8_t*>(request.html.data()), size));
            } else if (selector == "loadRequest:") {
                const auto method = rt::text(*sp, sp->send_id(s.x[2], "HTTPMethod"));
                if ((!method.empty() && method != "GET") || sp->send_id(s.x[2], "HTTPBody") ||
                    sp->send_id(sp->send_id(s.x[2], "allHTTPHeaderFields"), "count"))
                    return reject("Only plain GET requests are supported");
                request.url = absolute(sp->send_id(s.x[2], "URL"));
                if (!web_url(request.url)) return reject("Unsupported navigation URL");
            } else if (selector.starts_with("reload") && prior) {
                request = prior->request;
                page->source_url = prior->source_url;
            } else return reject("No navigation history available");
            if ((!request.base_url.empty() && !web_url(request.base_url)) || request.html.find('\0') != std::string::npos)
                return reject("Unsupported base URL or embedded NUL in HTML");
            if (page->source_url.empty()) page->source_url = request.url.empty() ? request.base_url : request.url;
            Address configuration_object{};
            { std::lock_guard lock(views->mutex); configuration_object = values(self).configuration; }
            if (configuration_object)
                request.javascript = (sp->send_id(sp->send_id(configuration_object, "preferences"), "javaScriptEnabled") & 0xff) != 0;
            std::tie(request.width, request.height) = viewport(*sp, self);
            page->browser = host::webview::open(request);
            if (!page->browser) return reject("No compatible native browser engine on this host");
            page->navigation = make("WKNavigation");
            page->url = page->source_url;
            page->deadline = monotonic_seconds() + 60.0;
            page->timer = main_run_loop().add_timer(monotonic_seconds(), 0.033, common_modes,
                [sp, weak = std::weak_ptr(views), self](TimerId timer) {
                    if (const auto live = weak.lock()) pump(*sp, *live, self, timer);
                    else main_run_loop().cancel_timer(timer);
                });
            {
                std::lock_guard lock(views->mutex);
                values(self).page = page;
            }
            s.x[0] = rt::autoreleased(*sp, sp->retain(page->navigation));
            if (prior && !prior->loaded)
                delegate_event(*sp, *views, self, prior->navigation, "webView:didFailProvisionalNavigation:withError:",
                               rt::error(*sp, "NSURLErrorDomain", -999, "Navigation replaced"));
            close_page(*sp, prior, true);
        }, types);
    }
    support.method(web_view, "evaluateJavaScript:completionHandler:", [sp, views](CpuState& s, GuestMemory&) {
        const auto page = current(*views, s.x[0]);
        const auto handler = s.x[3];
        if (!page || !page->loaded || !page->request.javascript) {
            if (handler) static_cast<void>(rt::invoke_block(*sp, handler,
                {0, rt::error(*sp, "WKErrorDomain", 4, "No loaded page with JavaScript enabled")}));
            return;
        }
        const auto token = ++page->next_token;
        if (handler) page->blocks.emplace(token, rt::block_copy(*sp, handler));
        host::webview::evaluate(*page->browser, token, script_source(rt::text(*sp, s.x[2])));
    }, "v@:@@?");

    // ---- legacy WebKit: WebPreferences, WebView, WebFrame -----------------------------------------
    const auto web_preferences = support.declare_class("WebPreferences", "NSObject", webkit_library);
    Props(support, web_preferences)
        .lifecycle()
        .object("identifier", nullptr)
        .object("standardFontFamily", "setStandardFontFamily:", true, [key] { return key("Times"); })
        .object("userStyleSheetLocation", "setUserStyleSheetLocation:", true)
        .integer("defaultFontSize", "setDefaultFontSize:", 16)
        .boolean("allowsAnimatedImageLooping", "setAllowsAnimatedImageLooping:", true)
        .boolean("allowsAnimatedImages", "setAllowsAnimatedImages:", true)
        .boolean("isJavaEnabled", "setJavaEnabled:", false)
        .boolean("isJavaScriptEnabled", "setJavaScriptEnabled:", true)
        .boolean("javaScriptCanOpenWindowsAutomatically", "setJavaScriptCanOpenWindowsAutomatically:", true)
        .boolean("loadsImagesAutomatically", "setLoadsImagesAutomatically:", true)
        .boolean("arePlugInsEnabled", "setPlugInsEnabled:", false)
        .boolean("userStyleSheetEnabled", "setUserStyleSheetEnabled:", false)
        .boolean("autosaves", "setAutosaves:", false);
    auto standard = std::make_shared<Address>(0);
    support.method(web_preferences, "standardPreferences", [sp, web_preferences, standard](CpuState& s, GuestMemory&) {
        if (!*standard) {
            *standard = sp->send_id(sp->send_id(web_preferences, "alloc"), "init");
            if (const auto record = sp->process.objects().find(*standard)) record->immortal = true;
        }
        s.x[0] = *standard;
    }, "@@:", true);
    support.method(web_preferences, "initWithIdentifier:", [sp](CpuState& s, GuestMemory&) {
        bag_set_object(*sp, s.x[0], "identifier", s.x[2], true);
    }, "@@:@");

    const auto frame = support.declare_class("WebFrame", "NSObject", webkit_library);
    Props(support, frame).lifecycle();
    support.method(frame, "webView", [sp](CpuState& s, GuestMemory&) { s.x[0] = bag_integer(*sp, s.x[0], "webView").value_or(0); }, "@@:");
    support.method(frame, "parentFrame", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");   // the main frame
    support.method(frame, "name", [sp](CpuState& s, GuestMemory&) { s.x[0] = sp->cf.constant_string(""); }, "@@:");
    support.method(frame, "dataSource", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");
    support.method(frame, "stopLoading", [](CpuState&, GuestMemory&) {}, "v@:");
    for (const auto* name : {"loadData:MIMEType:textEncodingName:baseURL:", "loadHTMLString:baseURL:", "loadRequest:",
                             "loadAlternateHTMLString:baseURL:forUnreachableURL:", "reload"}) {
        const std::string what = std::string("-[WebFrame ") + name + "]";
        support.method(frame, name, [sp, views, values, what](CpuState& s, GuestMemory&) {
            maybe_strict_abort(what);
            const auto self = s.x[0];
            const auto view = static_cast<Address>(bag_integer(*sp, self, "webView").value_or(0));
            if (view) {
                Address delegate{};
                {
                    std::lock_guard lock(views->mutex);
                    delegate = values(view).frame_load_delegate;
                }
                if (delegate) {
                    const auto sel = sp->objc.selector("webView:didFailProvisionalLoadWithError:forFrame:");
                    if ((sp->send_id(delegate, "respondsToSelector:", {sel}) & 0xff) != 0) {
                        const auto err = rt::error(*sp, "WebKitErrorDomain", 101,
                                                   "Alchemy WebKit: no embedded HTML engine is available");
                        static_cast<void>(sp->send_id(delegate, "webView:didFailProvisionalLoadWithError:forFrame:",
                                                      {view, err, self}));
                    }
                }
            }
        }, "v@:@@@@");
    }

    const auto legacy = support.declare_class("WebView", "NSView", webkit_library);
    view_dealloc(legacy);
    view_object(legacy, "frameLoadDelegate", "setFrameLoadDelegate:", &ViewValues::frame_load_delegate, Storage::weak);
    view_object(legacy, "policyDelegate", "setPolicyDelegate:", &ViewValues::policy_delegate, Storage::weak);
    view_object(legacy, "UIDelegate", "setUIDelegate:", &ViewValues::ui_delegate, Storage::weak);
    view_object(legacy, nullptr, "setPreferences:", &ViewValues::preferences, Storage::retain);   // -preferences below
    support.method(legacy, "preferences", [sp, views, values](CpuState& s, GuestMemory&) {
        Address value{};
        { std::lock_guard lock(views->mutex); value = values(s.x[0]).preferences; }
        s.x[0] = value ? value : sp->send_id(sp->objc.find_class("WebPreferences"), "standardPreferences");
    }, "@@:");
    support.method(legacy, "mainFrame", [sp, views, values, frame](CpuState& s, GuestMemory&) {
        const auto self = s.x[0];
        Address value{};
        { std::lock_guard lock(views->mutex); value = values(self).main_frame; }
        if (!value) {
            value = sp->send_id(sp->send_id(frame, "alloc"), "init");
            bag_set_raw(*sp, value, "webView", {self, 0, 0, 0});   // the frame does not retain its view
            std::lock_guard lock(views->mutex);
            values(self).main_frame = value;
        }
        s.x[0] = value;
    }, "@@:");
    support.method(legacy, "initWithFrame:frameName:groupName:", [sp, legacy](CpuState& s, GuestMemory&) {
        CallRegs registers;
        for (unsigned i = 0; i < 4; ++i) registers.v[i] = s.v[i];
        s.x[0] = sp->objc.send_super(s.x[0], legacy, sp->objc.selector("initWithFrame:"), registers).x0;
    }, "@@:{CGRect={CGPoint=dd}{CGSize=dd}}@@");
    support.method(legacy, "_setDrawsTransparentBackground:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).draws_background = !flag(s, 2);
    }, "v@:B");
    support.method(legacy, "setDrawsBackground:", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        values(s.x[0]).draws_background = flag(s, 2);
    }, "v@:B");
    support.method(legacy, "drawsBackground", [views, values](CpuState& s, GuestMemory&) {
        std::lock_guard lock(views->mutex);
        put_bool(s, values(s.x[0]).draws_background);
    }, "B@:");
    support.method(legacy, "stopLoading:", [](CpuState&, GuestMemory&) {}, "v@:@");
    support.method(legacy, "isLoading", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    support.method(legacy, "mainFrameURL", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");
    support.method(legacy, "setMainFrameURL:", [sp, views, values](CpuState& s, GuestMemory&) {
        maybe_strict_abort("-[WebView setMainFrameURL:]");
        const auto self = s.x[0];
        Address delegate{}, main_frame{};
        {
            std::lock_guard lock(views->mutex);
            const auto& v = values(self);
            delegate = v.frame_load_delegate;
            main_frame = v.main_frame;
        }
        if (delegate) {
            const auto sel = sp->objc.selector("webView:didFailProvisionalLoadWithError:forFrame:");
            if ((sp->send_id(delegate, "respondsToSelector:", {sel}) & 0xff) != 0) {
                const auto err = rt::error(*sp, "WebKitErrorDomain", 101,
                                           "Alchemy WebKit: no embedded HTML engine is available");
                static_cast<void>(sp->send_id(delegate, "webView:didFailProvisionalLoadWithError:forFrame:",
                                              {self, err, main_frame}));
            }
        }
    }, "v@:@");

    // String constants Sparkle, QLab, and modern WKWebView clients bind.
    for (const auto* name : {"WKErrorDomain", "WebActionNavigationTypeKey", "WebActionElementKey", "WebActionButtonKey",
                             "WebActionModifierFlagsKey", "WebActionOriginalURLKey", "WebElementLinkURLKey"}) {
        const auto symbol = "_" + std::string(name);
        if (!support.process.resolve(webkit_library, symbol)) support.string_constant(webkit_library, symbol, name);
    }
}

} // namespace alchemy::gui::completion_kit::graphics
