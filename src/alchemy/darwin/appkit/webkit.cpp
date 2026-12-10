#include "alchemy/darwin/kit/completion/graphics/providers.hpp"
#include "alchemy/darwin/kit/completion/runtime/common.hpp"
#include "alchemy/darwin/quartzcore/graphics_support.hpp"
#include "alchemy/host/process.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <cstdio>
#include <map>

// WebKit: the framework identity (QLab's changelog window and Sparkle's
// release notes link it) with real configuration objects and views, and no
// web engine.
//   WKWebViewConfiguration, WKPreferences, WKProcessPool,
//   WKUserContentController, WKUserScript, WKWebsiteDataStore and the legacy
//   WebPreferences keep their properties (WebKit's defaults), copy and decode
//   from nibs (the keys Interface Builder archives);
//   WKWebView, WKFlippedView and the legacy WebView are NSViews (decodable,
//   placeable, drawn as empty views) with their configuration, delegates and
//   main frame (WebFrame).
// Loading or evaluating any content (-loadHTMLString:baseURL:,
// -loadData:..., -loadFileURL:..., -loadRequest:, JavaScript) fails
// explicitly: Alchemy has no HTML engine.
namespace alchemy::gui::completion_kit::graphics {
namespace {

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
};
struct WebKitViews {
    std::mutex mutex;
    std::map<Address, ViewValues> views;
};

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
    // There is no engine to apply a rule list to, so none is compiled or
    // found. The completion handlers run before the call returns, with the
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
        return rt::error(*sp, "WKErrorDomain", code, std::string(what) + ": Alchemy has no web engine, so there are no content rule lists");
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
            for (const auto object : {gone.configuration, gone.preferences, gone.main_frame, gone.back_forward_list,
                                      gone.custom_user_agent})
                sp->release(object);
            static_cast<void>(sp->objc.send_super(s.x[0], cls, sp->objc.selector("dealloc")));
        }, "v@:");
    };
    const auto view_object = [sp, views, values](Address cls, const char* getter, const char* setter, Address ViewValues::*member, bool strong) {
        if (getter)
            sp->method(cls, getter, [views, values, member](CpuState& s, GuestMemory&) {
                std::lock_guard lock(views->mutex);
                s.x[0] = values(s.x[0]).*member;
            }, "@@:");
        if (!setter) return;
        sp->method(cls, setter, [sp, views, values, member, strong](CpuState& s, GuestMemory&) {
            const auto value = strong ? sp->retain(s.x[2]) : s.x[2];
            Address old{};
            {
                std::lock_guard lock(views->mutex);
                old = std::exchange(values(s.x[0]).*member, value);
            }
            if (strong) sp->release(old);
        }, "v@:@");
    };

    const auto flipped = support.declare_class("WKFlippedView", "NSView", webkit_library);
    support.method(flipped, "isFlipped", [](CpuState& s, GuestMemory&) { s.x[0] = 1; }, "B@:");

    const auto web_view = support.declare_class("WKWebView", "NSView", webkit_library);
    view_dealloc(web_view);
    view_object(web_view, "navigationDelegate", "setNavigationDelegate:", &ViewValues::navigation_delegate, false);
    view_object(web_view, "UIDelegate", "setUIDelegate:", &ViewValues::ui_delegate, false);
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

    // Nothing is ever loaded: no URL, title, history or progress (backForwardList is a real empty list).
    for (const auto* name : {"URL", "title", "serverTrust"})
        support.method(web_view, name, [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "@@:");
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
    view_object(web_view, "customUserAgent", "setCustomUserAgent:", &ViewValues::custom_user_agent, true);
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
    for (const auto* name : {"isLoading", "canGoBack", "canGoForward", "hasOnlySecureContent"})
        support.method(web_view, name, [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, "B@:");
    support.method(web_view, "estimatedProgress", [](CpuState& s, GuestMemory&) { put_d(s, 0, 0); }, "d@:");
    support.method(web_view, "stopLoading", [](CpuState&, GuestMemory&) {}, "v@:");
    for (const auto* name : {"loadHTMLString:baseURL:", "loadData:MIMEType:characterEncodingName:baseURL:",
                             "loadFileURL:allowingReadAccessToURL:", "loadRequest:",
                             "reload", "reloadFromOrigin", "goBack", "goForward"}) {
        const std::string what = std::string("-[WKWebView ") + name + "]";
        support.method(web_view, name, [sp, views, values, what](CpuState& s, GuestMemory&) {
            maybe_strict_abort(what);
            const auto self = s.x[0];
            Address delegate{};
            {
                std::lock_guard lock(views->mutex);
                delegate = values(self).navigation_delegate;
            }
            if (delegate) {
                const auto sel = sp->objc.selector("webView:didFailProvisionalNavigation:withError:");
                if ((sp->send_id(delegate, "respondsToSelector:", {sel}) & 0xff) != 0) {
                    const auto err = rt::error(*sp, "WKErrorDomain", 1,
                                               "Alchemy WebKit: no embedded HTML engine is available");
                    static_cast<void>(sp->send_id(delegate, "webView:didFailProvisionalNavigation:withError:",
                                                  {self, 0, err}));
                }
            }
            s.x[0] = 0;
        }, "@@:@@");
    }
    support.method(web_view, "evaluateJavaScript:completionHandler:", [sp](CpuState& s, GuestMemory&) {
        maybe_strict_abort("-[WKWebView evaluateJavaScript:completionHandler:]");
        const auto handler = s.x[3];
        if (handler) {
            const auto err = rt::error(*sp, "WKErrorDomain", 1,
                                       "Alchemy WebKit: JavaScript evaluation unavailable without HTML engine");
            static_cast<void>(rt::invoke_block(*sp, handler, {0, err}));
        }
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
    view_object(legacy, "frameLoadDelegate", "setFrameLoadDelegate:", &ViewValues::frame_load_delegate, false);
    view_object(legacy, "policyDelegate", "setPolicyDelegate:", &ViewValues::policy_delegate, false);
    view_object(legacy, "UIDelegate", "setUIDelegate:", &ViewValues::ui_delegate, false);
    view_object(legacy, nullptr, "setPreferences:", &ViewValues::preferences, true);   // -preferences below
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
