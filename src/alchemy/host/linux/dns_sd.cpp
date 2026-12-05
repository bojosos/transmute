// Linux host backend, area "dns_sd" (include/alchemy/host/dns_sd.hpp).
//
// Service discovery (available, browse, browse_domains, resolve, register_service) speaks to
// avahi-daemon through libavahi-client.so.3 and libavahi-common.so.3 loaded at run time via
// dlopen, so there are no compile-time or link-time Avahi dependencies. Without the libraries or
// a running avahi-daemon, avahi_client_new(..., flags = 0, ...) fails immediately with
// AVAHI_ERR_NO_DAEMON (no hang) and every discovery call returns Failure::not_running.
//
// Callbacks are dispatched on a dedicated worker thread outside Avahi's threaded-poll lock so a
// user callback may re-entrantly start or cancel operations without deadlocking. Each callback
// runs under its Operation::State mutex; cancel() first destroys the Avahi object under the
// poll lock, then clears the callbacks under the state mutex, so no callback runs once cancel()
// returns.
//
// Address lookups (get_addr_info) go through getaddrinfo on a worker thread (".local" names
// resolve over mDNS where the host's NSS has nss-mdns), working even without avahi-daemon.
#include "alchemy/host/dns_sd.hpp"

#include <dlfcn.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace alchemy::host::dns_sd {
namespace {

// ---- Avahi C ABI (libavahi-common.so.3, libavahi-client.so.3) -------------------------------

struct AvahiPoll;
struct AvahiThreadedPoll;
struct AvahiClient;
struct AvahiServiceBrowser;
struct AvahiServiceResolver;
struct AvahiEntryGroup;
struct AvahiStringList;

constexpr int avahi_if_unspec = -1;
constexpr int avahi_proto_inet = 0;
constexpr int avahi_proto_inet6 = 1;
constexpr int avahi_proto_unspec = -1;

constexpr int avahi_client_failure = 100;

constexpr int avahi_browser_new = 0;
constexpr int avahi_browser_remove = 1;
constexpr int avahi_browser_failure = 4;

constexpr int avahi_resolver_found = 0;
constexpr int avahi_resolver_failure = 1;

constexpr int avahi_entry_group_established = 2;
constexpr int avahi_entry_group_collision = 3;
constexpr int avahi_entry_group_failure = 4;

// Error codes from avahi-common/error.h (stable ABI).
constexpr int avahi_ok = 0;
constexpr int avahi_err_invalid_host_name = -3;
constexpr int avahi_err_invalid_domain_name = -4;
constexpr int avahi_err_collision = -8;
constexpr int avahi_err_invalid_service_name = -10;
constexpr int avahi_err_invalid_service_type = -11;
constexpr int avahi_err_invalid_port = -12;
constexpr int avahi_err_invalid_key = -13;
constexpr int avahi_err_invalid_address = -14;
constexpr int avahi_err_timeout = -15;
constexpr int avahi_err_access_denied = -20;
constexpr int avahi_err_dbus_error = -22;
constexpr int avahi_err_disconnected = -23;
constexpr int avahi_err_no_memory = -24;
constexpr int avahi_err_invalid_object = -25;
constexpr int avahi_err_no_daemon = -26;
constexpr int avahi_err_invalid_interface = -27;
constexpr int avahi_err_invalid_protocol = -28;
constexpr int avahi_err_invalid_flags = -29;
constexpr int avahi_err_not_found = -30;
constexpr int avahi_err_invalid_service_subtype = -33;
constexpr int avahi_err_dns_nxdomain = -38;
constexpr int avahi_err_dns_refused = -40;
constexpr int avahi_err_dns_yxdomain = -41;
constexpr int avahi_err_dns_nxrrset = -43;
constexpr int avahi_err_not_permitted = -50;
constexpr int avahi_err_invalid_argument = -51;

struct AvahiAddress {
    int proto;
    union {
        std::uint8_t ipv6[16];
        std::uint32_t ipv4;
    } data;
};
static_assert(sizeof(AvahiAddress) == 20 && offsetof(AvahiAddress, data) == 4);

using AvahiClientCallback = void (*)(AvahiClient*, int state, void* userdata);
using AvahiServiceBrowserCallback = void (*)(AvahiServiceBrowser*, int interface_index, int protocol, int event,
                                             const char* name, const char* type, const char* domain,
                                             unsigned flags, void* userdata);
using AvahiServiceResolverCallback = void (*)(AvahiServiceResolver*, int interface_index, int protocol, int event,
                                              const char* name, const char* type, const char* domain,
                                              const char* host_name, const AvahiAddress* address, std::uint16_t port,
                                              AvahiStringList* txt, unsigned flags, void* userdata);
using AvahiEntryGroupCallback = void (*)(AvahiEntryGroup*, int state, void* userdata);

struct AvahiApi {
    AvahiThreadedPoll* (*poll_new)() = nullptr;
    const AvahiPoll* (*poll_get)(AvahiThreadedPoll*) = nullptr;
    int (*poll_start)(AvahiThreadedPoll*) = nullptr;
    int (*poll_stop)(AvahiThreadedPoll*) = nullptr;
    void (*poll_free)(AvahiThreadedPoll*) = nullptr;
    void (*poll_lock)(AvahiThreadedPoll*) = nullptr;
    void (*poll_unlock)(AvahiThreadedPoll*) = nullptr;

    AvahiStringList* (*sl_add_arbitrary)(AvahiStringList*, const std::uint8_t*, std::size_t) = nullptr;
    AvahiStringList* (*sl_reverse)(AvahiStringList*) = nullptr;
    void (*sl_free)(AvahiStringList*) = nullptr;
    AvahiStringList* (*sl_get_next)(AvahiStringList*) = nullptr;
    std::uint8_t* (*sl_get_text)(AvahiStringList*) = nullptr;
    std::size_t (*sl_get_size)(AvahiStringList*) = nullptr;
    char* (*alternative_service_name)(const char*) = nullptr;
    void (*free_mem)(void*) = nullptr;

    AvahiClient* (*client_new)(const AvahiPoll*, int flags, AvahiClientCallback, void*, int* error) = nullptr;
    void (*client_free)(AvahiClient*) = nullptr;
    int (*client_get_state)(AvahiClient*) = nullptr;
    int (*client_errno)(AvahiClient*) = nullptr;

    AvahiServiceBrowser* (*browser_new)(AvahiClient*, int interface_index, int protocol, const char* type,
                                        const char* domain, int flags, AvahiServiceBrowserCallback, void*) = nullptr;
    int (*browser_free)(AvahiServiceBrowser*) = nullptr;

    AvahiServiceResolver* (*resolver_new)(AvahiClient*, int interface_index, int protocol, const char* name,
                                          const char* type, const char* domain, int aprotocol, int flags,
                                          AvahiServiceResolverCallback, void*) = nullptr;
    int (*resolver_free)(AvahiServiceResolver*) = nullptr;

    AvahiEntryGroup* (*group_new)(AvahiClient*, AvahiEntryGroupCallback, void*) = nullptr;
    int (*group_free)(AvahiEntryGroup*) = nullptr;
    int (*group_reset)(AvahiEntryGroup*) = nullptr;
    int (*group_commit)(AvahiEntryGroup*) = nullptr;
    int (*group_add_service_strlst)(AvahiEntryGroup*, int interface_index, int protocol, int flags,
                                    const char* name, const char* type, const char* domain, const char* host,
                                    std::uint16_t port, AvahiStringList* txt) = nullptr;
};

const AvahiApi* avahi_api() {
    static const AvahiApi* const loaded = []() -> const AvahiApi* {
        void* common = dlopen("libavahi-common.so.3", RTLD_NOW | RTLD_LOCAL);
        void* client = common ? dlopen("libavahi-client.so.3", RTLD_NOW | RTLD_LOCAL) : nullptr;
        if (!common || !client) return nullptr;
        auto* api = new AvahiApi();
        const auto bind = [](void* lib, auto& slot, const char* name) {
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(dlsym(lib, name));
            return slot != nullptr;
        };
        const bool ok =
            bind(common, api->poll_new, "avahi_threaded_poll_new") &&
            bind(common, api->poll_get, "avahi_threaded_poll_get") &&
            bind(common, api->poll_start, "avahi_threaded_poll_start") &&
            bind(common, api->poll_stop, "avahi_threaded_poll_stop") &&
            bind(common, api->poll_free, "avahi_threaded_poll_free") &&
            bind(common, api->poll_lock, "avahi_threaded_poll_lock") &&
            bind(common, api->poll_unlock, "avahi_threaded_poll_unlock") &&
            bind(common, api->sl_add_arbitrary, "avahi_string_list_add_arbitrary") &&
            bind(common, api->sl_reverse, "avahi_string_list_reverse") &&
            bind(common, api->sl_free, "avahi_string_list_free") &&
            bind(common, api->sl_get_next, "avahi_string_list_get_next") &&
            bind(common, api->sl_get_text, "avahi_string_list_get_text") &&
            bind(common, api->sl_get_size, "avahi_string_list_get_size") &&
            bind(common, api->alternative_service_name, "avahi_alternative_service_name") &&
            bind(common, api->free_mem, "avahi_free") &&
            bind(client, api->client_new, "avahi_client_new") &&
            bind(client, api->client_free, "avahi_client_free") &&
            bind(client, api->client_get_state, "avahi_client_get_state") &&
            bind(client, api->client_errno, "avahi_client_errno") &&
            bind(client, api->browser_new, "avahi_service_browser_new") &&
            bind(client, api->browser_free, "avahi_service_browser_free") &&
            bind(client, api->resolver_new, "avahi_service_resolver_new") &&
            bind(client, api->resolver_free, "avahi_service_resolver_free") &&
            bind(client, api->group_new, "avahi_entry_group_new") &&
            bind(client, api->group_free, "avahi_entry_group_free") &&
            bind(client, api->group_reset, "avahi_entry_group_reset") &&
            bind(client, api->group_commit, "avahi_entry_group_commit") &&
            bind(client, api->group_add_service_strlst, "avahi_entry_group_add_service_strlst");
        if (!ok) {
            delete api;
            return nullptr;
        }
        return api;
    }();
    return loaded;
}

Failure failure_of(int code) {
    switch (code) {
    case avahi_ok: return Failure::none;
    case avahi_err_no_daemon:
    case avahi_err_disconnected:
    case avahi_err_dbus_error:
        return Failure::not_running;
    case avahi_err_not_found:
    case avahi_err_dns_nxdomain:
    case avahi_err_dns_nxrrset:
        return Failure::no_such_record;
    case avahi_err_timeout:
        return Failure::timeout;
    case avahi_err_invalid_host_name:
    case avahi_err_invalid_domain_name:
    case avahi_err_invalid_service_name:
    case avahi_err_invalid_service_type:
    case avahi_err_invalid_port:
    case avahi_err_invalid_key:
    case avahi_err_invalid_address:
    case avahi_err_invalid_object:
    case avahi_err_invalid_interface:
    case avahi_err_invalid_protocol:
    case avahi_err_invalid_flags:
    case avahi_err_invalid_service_subtype:
    case avahi_err_invalid_argument:
        return Failure::bad_param;
    case avahi_err_no_memory:
        return Failure::no_memory;
    case avahi_err_access_denied:
    case avahi_err_not_permitted:
    case avahi_err_dns_refused:
        return Failure::refused;
    case avahi_err_collision:
    case avahi_err_dns_yxdomain:
        return Failure::name_conflict;
    default:
        return Failure::unknown;
    }
}

// ---- Name & TXT helpers ---------------------------------------------------------------------

std::string without_dot(std::string_view text) {
    if (!text.empty() && text.back() == '.') text.remove_suffix(1);
    return std::string(text);
}

std::string lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string escape_label(std::string_view label) {
    std::string result;
    result.reserve(label.size());
    for (const char c : label) {
        const auto byte = static_cast<unsigned char>(c);
        if (c == '.' || c == '\\') {
            result += '\\';
            result += c;
        } else if (byte < 0x20 || byte == 0x7f) {
            result += '\\';
            result += static_cast<char>('0' + byte / 100);
            result += static_cast<char>('0' + (byte / 10) % 10);
            result += static_cast<char>('0' + byte % 10);
        } else {
            result += c;
        }
    }
    return result;
}

std::string unescape_label(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    for (std::size_t at = 0; at < text.size(); ++at) {
        if (text[at] != '\\' || at + 1 >= text.size()) {
            result += text[at];
            continue;
        }
        const auto digit = [&](std::size_t i) { return std::isdigit(static_cast<unsigned char>(text[i])) != 0; };
        if (at + 3 < text.size() && digit(at + 1) && digit(at + 2) && digit(at + 3)) {
            const int value = (text[at + 1] - '0') * 100 + (text[at + 2] - '0') * 10 + (text[at + 3] - '0');
            if (value < 256) {
                result += static_cast<char>(value);
                at += 3;
                continue;
            }
        }
        result += text[++at];
    }
    return result;
}

// Splits "<_service>.<_tcp|_udp>[.<domain>[.]]" into (type, domain).
bool split_type_domain(std::string_view query, std::string& type, std::string& domain) {
    if (!query.empty() && query.back() == '.') query.remove_suffix(1);
    const auto dot1 = query.find('.');
    if (dot1 == std::string_view::npos || dot1 < 2 || query[0] != '_') return false;
    const auto dot2 = query.find('.', dot1 + 1);
    const auto proto = lower(query.substr(dot1 + 1, dot2 == std::string_view::npos ? std::string_view::npos : dot2 - dot1 - 1));
    if (proto != "_tcp" && proto != "_udp") return false;
    type = std::string(query.substr(0, dot2));
    domain = dot2 == std::string_view::npos ? std::string("local") : std::string(query.substr(dot2 + 1));
    if (domain.empty()) domain = "local";
    return true;
}

// Splits "<escaped_instance>.<_service>.<_tcp|_udp>[.<domain>[.]]" into (unescaped_name, type, domain).
bool split_full_name(std::string_view full, std::string& name, std::string& type, std::string& domain) {
    std::size_t dot = std::string_view::npos;
    for (std::size_t i = 0; i < full.size(); ++i) {
        if (full[i] == '\\') {
            if (i + 3 < full.size() &&
                std::isdigit(static_cast<unsigned char>(full[i + 1])) &&
                std::isdigit(static_cast<unsigned char>(full[i + 2])) &&
                std::isdigit(static_cast<unsigned char>(full[i + 3]))) {
                i += 3;
            } else if (i + 1 < full.size()) {
                ++i;
            }
            continue;
        }
        if (full[i] == '.') {
            dot = i;
            break;
        }
    }
    if (dot == std::string_view::npos || dot == 0 || dot + 1 >= full.size()) return false;
    name = unescape_label(full.substr(0, dot));
    if (name.empty()) return false;
    return split_type_domain(full.substr(dot + 1), type, domain);
}

std::string join_full_name(const char* name, const char* type, const char* domain) {
    std::string full = escape_label(name ? name : "");
    full += '.';
    full += without_dot(type ? type : "");
    full += '.';
    const auto dom = without_dot(domain ? domain : "");
    full += dom.empty() ? std::string("local") : dom;
    return full;
}

Properties parse_txt(const AvahiApi& api, AvahiStringList* list) {
    Properties out;
    for (auto* node = list; node; node = api.sl_get_next(node)) {
        const auto* text = api.sl_get_text(node);
        const auto size = api.sl_get_size(node);
        if (!text || size == 0) continue;
        const std::string_view item(reinterpret_cast<const char*>(text), size);
        const auto eq = item.find('=');
        if (eq == 0) continue;
        if (eq == std::string_view::npos) {
            out.emplace_back(std::string(item), std::nullopt);
        } else {
            out.emplace_back(std::string(item.substr(0, eq)), std::string(item.substr(eq + 1)));
        }
    }
    return out;
}

AvahiStringList* build_txt(const AvahiApi& api, const Properties& properties) {
    AvahiStringList* list = nullptr;
    for (const auto& [key, value] : properties) {
        if (key.empty()) continue;
        std::string item = key;
        if (value) {
            item.push_back('=');
            item += *value;
        }
        if (item.size() > 255) continue;
        list = api.sl_add_arbitrary(list, reinterpret_cast<const std::uint8_t*>(item.data()), item.size());
    }
    if (list) list = api.sl_reverse(list);
    return list;
}

// ---- Process-wide Avahi client runtime ------------------------------------------------------

struct AvahiRuntime {
    const AvahiApi* api{};
    AvahiThreadedPoll* poll{};
    AvahiClient* client{};
    std::atomic<bool> connected{false};

    // Dedicated callback dispatch thread: never holds Avahi's poll lock while invoking user code.
    std::mutex queue_mutex;
    std::condition_variable queue_cv;
    std::deque<std::function<void()>> queue;
    std::thread dispatcher;

    void enqueue(std::function<void()> work) {
        {
            std::lock_guard lock(queue_mutex);
            queue.push_back(std::move(work));
        }
        queue_cv.notify_one();
    }

    static void on_client_state(AvahiClient*, int state, void* userdata) {
        auto* rt = static_cast<AvahiRuntime*>(userdata);
        if (state == avahi_client_failure) rt->connected.store(false, std::memory_order_release);
    }

    // Returns a connected runtime, or nullptr immediately when libavahi or avahi-daemon is absent.
    static AvahiRuntime* acquire() {
        const auto* api = avahi_api();
        if (!api) return nullptr;
        static std::mutex mutex;
        static AvahiRuntime* current = nullptr;
        std::lock_guard lock(mutex);
        if (current && current->connected.load(std::memory_order_acquire)) return current;

        auto* rt = new AvahiRuntime();
        rt->api = api;
        rt->poll = api->poll_new();
        if (!rt->poll) {
            delete rt;
            return nullptr;
        }
        rt->connected.store(true, std::memory_order_release);
        int error = 0;
        // flags = 0 (without AVAHI_CLIENT_NO_FAIL): fails immediately with AVAHI_ERR_NO_DAEMON
        // when avahi-daemon is not running, so we never hang in headless or CI environments.
        rt->client = api->client_new(api->poll_get(rt->poll), 0, &AvahiRuntime::on_client_state, rt, &error);
        if (!rt->client || !rt->connected.load(std::memory_order_acquire) ||
            api->client_get_state(rt->client) == avahi_client_failure) {
            if (rt->client) api->client_free(rt->client);
            api->poll_free(rt->poll);
            delete rt;
            return nullptr;
        }
        if (api->poll_start(rt->poll) < 0) {
            api->client_free(rt->client);
            api->poll_free(rt->poll);
            delete rt;
            return nullptr;
        }
        rt->dispatcher = std::thread([rt] {
            for (;;) {
                std::function<void()> task;
                {
                    std::unique_lock qlock(rt->queue_mutex);
                    rt->queue_cv.wait(qlock, [&] { return !rt->queue.empty(); });
                    task = std::move(rt->queue.front());
                    rt->queue.pop_front();
                }
                if (task) task();
            }
        });
        rt->dispatcher.detach();   // process-lifetime singleton (like audio's PulseAudio loop)
        current = rt;
        return current;
    }
};

struct PollLock {
    AvahiRuntime* rt;
    explicit PollLock(AvahiRuntime* runtime) : rt(runtime) { rt->api->poll_lock(rt->poll); }
    ~PollLock() { rt->api->poll_unlock(rt->poll); }
    PollLock(const PollLock&) = delete;
    PollLock& operator=(const PollLock&) = delete;
};

} // namespace

// ---- Operation state ------------------------------------------------------------------------

struct Operation::State {
    // Guards all user callbacks. Never acquired while holding Avahi's poll lock (strict lock order:
    // state->mutex -> poll_lock -> queue_mutex). Recursive so self-cancel inside a callback works.
    std::recursive_mutex mutex;
    BrowseCallback on_browse;
    ResolveCallback on_resolve;
    RegisterCallback on_register;
    std::function<void()> on_domain;
    AddressCallback on_addresses;

    // Avahi-owned handles (accessed only under runtime's poll_lock).
    AvahiRuntime* runtime{};
    AvahiServiceBrowser* browser{};
    AvahiServiceResolver* resolver{};
    AvahiEntryGroup* group{};
    std::shared_ptr<State>* avahi_ref{};

    // Browse tracking (poll_lock only): active (interface, protocol) keys per canonical full name.
    std::map<std::string, std::set<std::pair<int, int>>> browse_seen;

    // Registration parameters (poll_lock only, for collision rename retries).
    std::string reg_name;
    std::string reg_type;
    std::string reg_domain;
    std::uint16_t reg_port{};
    int reg_interface{avahi_if_unspec};
    Properties reg_properties;
    int reg_retries{};
    bool reg_reported{};
};

namespace {

using State = Operation::State;

// Adds the service to `state.group` and commits, retrying with alternative names on local collision.
// Must be called under `state.runtime`'s poll lock.
Failure add_and_commit_service(State& state) {
    const auto& api = *state.runtime->api;
    for (;;) {
        AvahiStringList* txt = build_txt(api, state.reg_properties);
        const int err = api.group_add_service_strlst(
            state.group, state.reg_interface, avahi_proto_unspec, 0,
            state.reg_name.c_str(), state.reg_type.c_str(),
            state.reg_domain.empty() ? nullptr : state.reg_domain.c_str(),
            nullptr, state.reg_port, txt);
        if (txt) api.sl_free(txt);
        if (err == avahi_err_collision) {
            if (state.reg_retries >= 16) return Failure::name_conflict;
            ++state.reg_retries;
            char* alt = api.alternative_service_name(state.reg_name.c_str());
            if (!alt) return Failure::no_memory;
            state.reg_name = alt;
            api.free_mem(alt);
            continue;
        }
        if (err < 0) return failure_of(err);
        const int commit_err = api.group_commit(state.group);
        return commit_err < 0 ? failure_of(commit_err) : Failure::none;
    }
}

void on_browse_cb(AvahiServiceBrowser*, int interface_index, int protocol, int event,
                  const char* name, const char* type, const char* domain, unsigned, void* userdata) {
    auto* ref = static_cast<std::shared_ptr<State>*>(userdata);
    if (!ref || !*ref) return;
    const auto state = *ref;
    auto* rt = state->runtime;
    const std::weak_ptr<State> weak = state;

    if (event == avahi_browser_failure) {
        const auto fail = failure_of(rt->api->client_errno(rt->client));
        rt->enqueue([weak, fail] {
            const auto alive = weak.lock();
            if (!alive) return;
            std::lock_guard lock(alive->mutex);
            if (alive->on_browse) alive->on_browse(fail, {});
        });
        return;
    }
    if (event != avahi_browser_new && event != avahi_browser_remove) return;

    const auto full = join_full_name(name, type, domain);
    const auto key = lower(full);
    const std::pair<int, int> endpoint{interface_index, protocol};
    bool emit = false;
    bool goodbye = false;
    if (event == avahi_browser_new) {
        auto& set = state->browse_seen[key];
        const bool was_empty = set.empty();
        set.insert(endpoint);
        emit = was_empty;
        goodbye = false;
    } else {
        if (const auto it = state->browse_seen.find(key); it != state->browse_seen.end()) {
            it->second.erase(endpoint);
            if (it->second.empty()) {
                state->browse_seen.erase(it);
                emit = true;
                goodbye = true;
            }
        }
    }
    if (!emit) return;
    std::vector<Pointer> pointers;
    pointers.push_back({full, goodbye});
    rt->enqueue([weak, pointers = std::move(pointers)] {
        const auto alive = weak.lock();
        if (!alive) return;
        std::lock_guard lock(alive->mutex);
        if (alive->on_browse) alive->on_browse(Failure::none, pointers);
    });
}

void on_resolve_cb(AvahiServiceResolver*, int interface_index, int, int event,
                   const char*, const char*, const char*,
                   const char* host_name, const AvahiAddress* address, std::uint16_t port,
                   AvahiStringList* txt, unsigned, void* userdata) {
    auto* ref = static_cast<std::shared_ptr<State>*>(userdata);
    if (!ref || !*ref) return;
    const auto state = *ref;
    auto* rt = state->runtime;
    const auto& api = *rt->api;
    const std::weak_ptr<State> weak = state;

    std::optional<Instance> resolved;
    Failure fail = Failure::none;
    if (event == avahi_resolver_found) {
        Instance instance;
        instance.host = host_name ? without_dot(host_name) : std::string{};
        instance.port = port;
        instance.interface_index = interface_index > 0 ? static_cast<std::uint32_t>(interface_index) : 0;
        instance.properties = parse_txt(api, txt);
        if (address) {
            if (address->proto == avahi_proto_inet) {
                std::array<std::uint8_t, 4> bytes{};
                std::memcpy(bytes.data(), &address->data.ipv4, 4);
                instance.ipv4 = bytes;
            } else if (address->proto == avahi_proto_inet6) {
                std::array<std::uint8_t, 16> bytes{};
                std::memcpy(bytes.data(), address->data.ipv6, 16);
                instance.ipv6 = bytes;
            }
        }
        resolved = std::move(instance);
    } else if (event == avahi_resolver_failure) {
        fail = failure_of(api.client_errno(rt->client));
        if (fail == Failure::none) fail = Failure::no_such_record;
    } else {
        return;
    }

    // One-shot resolve: tear down the Avahi resolver now (we already hold poll_lock).
    if (state->resolver) {
        api.resolver_free(state->resolver);
        state->resolver = nullptr;
    }
    delete std::exchange(state->avahi_ref, nullptr);

    rt->enqueue([weak, fail, resolved = std::move(resolved)] {
        const auto alive = weak.lock();
        if (!alive) return;
        std::lock_guard lock(alive->mutex);
        if (!alive->on_resolve) return;
        auto cb = std::exchange(alive->on_resolve, nullptr);
        if (resolved) cb(Failure::none, &*resolved);
        else cb(fail, nullptr);
    });
}

void on_entry_group_cb(AvahiEntryGroup*, int group_state, void* userdata) {
    auto* ref = static_cast<std::shared_ptr<State>*>(userdata);
    if (!ref || !*ref) return;
    const auto state = *ref;
    auto* rt = state->runtime;
    const auto& api = *rt->api;
    const std::weak_ptr<State> weak = state;

    if (group_state == avahi_entry_group_established) {
        if (state->reg_reported) return;
        state->reg_reported = true;
        auto registered = join_full_name(state->reg_name.c_str(), state->reg_type.c_str(), state->reg_domain.c_str());
        rt->enqueue([weak, registered = std::move(registered)] {
            const auto alive = weak.lock();
            if (!alive) return;
            std::lock_guard lock(alive->mutex);
            if (alive->on_register) alive->on_register(Failure::none, registered);
        });
        return;
    }

    if (group_state == avahi_entry_group_collision) {
        api.group_reset(state->group);
        Failure fail = Failure::name_conflict;
        if (state->reg_retries < 16) {
            ++state->reg_retries;
            if (char* alt = api.alternative_service_name(state->reg_name.c_str())) {
                state->reg_name = alt;
                api.free_mem(alt);
                fail = add_and_commit_service(*state);
            } else {
                fail = Failure::no_memory;
            }
        }
        if (fail != Failure::none) {
            rt->enqueue([weak, fail] {
                const auto alive = weak.lock();
                if (!alive) return;
                std::lock_guard lock(alive->mutex);
                if (alive->on_register) alive->on_register(fail, {});
            });
        }
        return;
    }

    if (group_state == avahi_entry_group_failure) {
        auto fail = failure_of(api.client_errno(rt->client));
        if (fail == Failure::none) fail = Failure::unknown;
        rt->enqueue([weak, fail] {
            const auto alive = weak.lock();
            if (!alive) return;
            std::lock_guard lock(alive->mutex);
            if (alive->on_register) alive->on_register(fail, {});
        });
    }
}

} // namespace

// ---- Operation ------------------------------------------------------------------------------

Operation::Operation() = default;
Operation::Operation(std::shared_ptr<State> state) noexcept : state_(std::move(state)) {}
Operation::Operation(Operation&&) noexcept = default;
Operation& Operation::operator=(Operation&& other) noexcept {
    if (this != &other) {
        cancel();
        state_ = std::move(other.state_);
    }
    return *this;
}
Operation::~Operation() { cancel(); }

void Operation::cancel() noexcept {
    const auto state = std::move(state_);
    if (!state) return;
    if (state->runtime) {
        std::shared_ptr<State>* detached = nullptr;
        {
            PollLock lock(state->runtime);
            const auto& api = *state->runtime->api;
            if (state->browser) { api.browser_free(state->browser); state->browser = nullptr; }
            if (state->resolver) { api.resolver_free(state->resolver); state->resolver = nullptr; }
            if (state->group) { api.group_free(state->group); state->group = nullptr; }
            detached = std::exchange(state->avahi_ref, nullptr);
        }
        delete detached;
    }
    std::lock_guard lock(state->mutex);
    state->on_browse = nullptr;
    state->on_resolve = nullptr;
    state->on_register = nullptr;
    state->on_domain = nullptr;
    state->on_addresses = nullptr;
}

// ---- Public API -----------------------------------------------------------------------------

Failure available() { return AvahiRuntime::acquire() ? Failure::none : Failure::not_running; }

Operation browse(std::string_view query, std::uint32_t interface_index, BrowseCallback callback, Failure& failure) {
    auto* rt = AvahiRuntime::acquire();
    if (!rt) { failure = Failure::not_running; return {}; }
    if (!callback) { failure = Failure::bad_param; return {}; }
    std::string type, domain;
    if (!split_type_domain(query, type, domain)) { failure = Failure::bad_param; return {}; }

    auto state = std::make_shared<State>();
    state->runtime = rt;
    state->on_browse = std::move(callback);
    const int if_index = interface_index == 0 ? avahi_if_unspec : static_cast<int>(interface_index);

    {
        PollLock lock(rt);
        state->avahi_ref = new std::shared_ptr<State>(state);
        state->browser = rt->api->browser_new(rt->client, if_index, avahi_proto_unspec, type.c_str(),
                                              domain.c_str(), 0, &on_browse_cb, state->avahi_ref);
        if (!state->browser) {
            auto* detached = std::exchange(state->avahi_ref, nullptr);
            failure = failure_of(rt->api->client_errno(rt->client));
            if (failure == Failure::none) failure = Failure::unknown;
            delete detached;
            return {};
        }
    }
    failure = Failure::none;
    return Operation(std::move(state));
}

Operation browse_domains(std::function<void()> callback, Failure& failure) {
    auto* rt = AvahiRuntime::acquire();
    if (!rt) { failure = Failure::not_running; return {}; }
    if (!callback) { failure = Failure::bad_param; return {}; }
    auto state = std::make_shared<State>();
    state->on_domain = std::move(callback);
    const std::weak_ptr<State> weak = state;
    rt->enqueue([weak] {
        const auto alive = weak.lock();
        if (!alive) return;
        std::lock_guard lock(alive->mutex);
        if (alive->on_domain) alive->on_domain();
    });
    failure = Failure::none;
    return Operation(std::move(state));
}

Operation resolve(std::string_view full_name, std::uint32_t interface_index, ResolveCallback callback, Failure& failure) {
    auto* rt = AvahiRuntime::acquire();
    if (!rt) { failure = Failure::not_running; return {}; }
    if (!callback) { failure = Failure::bad_param; return {}; }
    std::string name, type, domain;
    if (!split_full_name(full_name, name, type, domain)) { failure = Failure::bad_param; return {}; }

    auto state = std::make_shared<State>();
    state->runtime = rt;
    state->on_resolve = std::move(callback);
    const int if_index = interface_index == 0 ? avahi_if_unspec : static_cast<int>(interface_index);

    {
        PollLock lock(rt);
        state->avahi_ref = new std::shared_ptr<State>(state);
        state->resolver = rt->api->resolver_new(rt->client, if_index, avahi_proto_unspec,
                                                name.c_str(), type.c_str(), domain.c_str(),
                                                avahi_proto_unspec, 0, &on_resolve_cb, state->avahi_ref);
        if (!state->resolver) {
            auto* detached = std::exchange(state->avahi_ref, nullptr);
            failure = failure_of(rt->api->client_errno(rt->client));
            if (failure == Failure::none) failure = Failure::unknown;
            delete detached;
            return {};
        }
    }
    failure = Failure::none;
    return Operation(std::move(state));
}

Operation register_service(const Registration& registration, RegisterCallback callback, Failure& failure) {
    auto* rt = AvahiRuntime::acquire();
    if (!rt) { failure = Failure::not_running; return {}; }
    if (!callback) { failure = Failure::bad_param; return {}; }
    std::string name, type, domain;
    if (!split_full_name(registration.full_name, name, type, domain)) { failure = Failure::bad_param; return {}; }

    auto state = std::make_shared<State>();
    state->runtime = rt;
    state->on_register = std::move(callback);
    state->reg_name = std::move(name);
    state->reg_type = std::move(type);
    state->reg_domain = std::move(domain);
    state->reg_port = registration.port;
    state->reg_interface = registration.interface_index == 0 ? avahi_if_unspec : static_cast<int>(registration.interface_index);
    state->reg_properties = registration.properties;

    std::shared_ptr<State>* failed_ref = nullptr;
    {
        PollLock lock(rt);
        state->avahi_ref = new std::shared_ptr<State>(state);
        state->group = rt->api->group_new(rt->client, &on_entry_group_cb, state->avahi_ref);
        if (!state->group) {
            failure = failure_of(rt->api->client_errno(rt->client));
            if (failure == Failure::none) failure = Failure::unknown;
            failed_ref = std::exchange(state->avahi_ref, nullptr);
        } else {
            failure = add_and_commit_service(*state);
            if (failure != Failure::none) {
                rt->api->group_free(state->group);
                state->group = nullptr;
                failed_ref = std::exchange(state->avahi_ref, nullptr);
            }
        }
    }
    if (failed_ref) {
        delete failed_ref;
        return {};
    }
    failure = Failure::none;
    return Operation(std::move(state));
}

Operation get_addr_info(std::string_view host, std::uint32_t protocols, AddressCallback callback, Failure& failure) {
    failure = Failure::none;
    if (!callback) { failure = Failure::bad_param; return {}; }
    auto state = std::make_shared<State>();
    state->on_addresses = std::move(callback);
    const std::weak_ptr<State> weak = state;
    try {
        std::thread([weak, query = without_dot(host), protocols] {
            addrinfo hints{};
            hints.ai_family = (protocols & 3) == 1 ? AF_INET : (protocols & 3) == 2 ? AF_INET6 : AF_UNSPEC;
            hints.ai_socktype = SOCK_STREAM;
            addrinfo* list = nullptr;
            const auto error = getaddrinfo(query.c_str(), nullptr, &hints, &list);
            std::vector<net::Address> addresses;
            for (auto* item = error == 0 ? list : nullptr; item; item = item->ai_next) {
                net::Address address;
                if (item->ai_family == AF_INET) {
                    std::array<std::uint8_t, 4> bytes{};
                    std::memcpy(bytes.data(), &reinterpret_cast<const sockaddr_in*>(item->ai_addr)->sin_addr, 4);
                    address = net::Address::ipv4(bytes);
                } else if (item->ai_family == AF_INET6) {
                    const auto* v6 = reinterpret_cast<const sockaddr_in6*>(item->ai_addr);
                    std::array<std::uint8_t, 16> bytes{};
                    std::memcpy(bytes.data(), &v6->sin6_addr, 16);
                    address = net::Address::ipv6(bytes, 0, v6->sin6_scope_id);
                } else {
                    continue;
                }
                if (std::find(addresses.begin(), addresses.end(), address) == addresses.end()) addresses.push_back(std::move(address));
            }
            if (list) freeaddrinfo(list);
            const auto alive = weak.lock();
            if (!alive) return;
            std::lock_guard lock(alive->mutex);
            if (alive->on_addresses) alive->on_addresses(addresses);
        }).detach();
    } catch (const std::system_error&) {
        failure = Failure::no_memory;
        return {};
    }
    return Operation(std::move(state));
}

} // namespace alchemy::host::dns_sd
