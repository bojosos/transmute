#include "alchemy/darwin/network/http.hpp"
#include "alchemy/darwin/network/cookies.hpp"
#include "alchemy/darwin/network/websocket.hpp"
#include "alchemy/darwin/security/der.hpp"
#include "alchemy/darwin/security/tls.hpp"
#include "alchemy/host/crypto.hpp"

#include "alchemy/darwin_threads.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/path.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>

// Foundation URL loading: NSURLRequest / NSMutableURLRequest, NSURLResponse
// / NSHTTPURLResponse, NSURLSessionConfiguration, NSURLSession and its data,
// upload and download tasks, NSURLAuthenticationChallenge,
// NSURLProtectionSpace, NSURLCredential and the shared NSHTTPCookieStorage
// object. Transfers run over WinHTTP (http.hpp) on a guest dispatch worker;
// delegate messages and completion handlers run on the session's delegate
// queue (an NSOperationQueue; a private serial one when none is given), in
// order, as on macOS. Server trust goes through SecTrust and, when the
// delegate implements it, the NSURLAuthenticationMethodServerTrust
// challenge.
//
// HTTPBodyStream uploads read the stream to its end before the request is
// sent. NSURLCredentialStorage keeps credentials and default credentials per
// protection space in memory (the shared storage for default and background
// sessions, a private one for ephemeral sessions); an authentication
// challenge the delegate does not handle (or answers with default handling)
// uses the space's default credential, and a credential the delegate gives
// with session or permanent persistence becomes that default. Background
// configurations behave like default ones (the process is never suspended
// here) but, as on macOS, their tasks take no completion handlers.
// connectionProxyDictionary's HTTP and HTTPS proxies and exception list are
// used (an empty dictionary means no proxy).
// The URL cache (url_cache.cpp): a configuration's URLCache is the shared
// cache (default and background) or a private memory cache (ephemeral). GET
// data tasks look up -cachedResponseForRequest: by the request's cache policy
// (else the configuration's requestCachePolicy): a fresh response (RFC 9111:
// Cache-Control max-age / no-cache, Expires, Age, the Last-Modified
// heuristic) is served from the cache, a stale one is revalidated with
// If-None-Match / If-Modified-Since (304 serves the cached one), and
// ReturnCacheDataElseLoad / DontLoad use any cached response. Cacheable
// responses (200, 203, 300, 301, 410 without no-store) go through the
// delegate's willCacheResponse: and -storeCachedResponse:forRequest:.
// Download tasks are not cached.
// NSURLProtocol: a session consults its configuration's protocolClasses (the
// shared session: the classes given to +registerClass:, latest first) with
// +canInitWithTask:; the first that accepts loads the request, any scheme:
// +canonicalRequestForRequest:, -initWithRequest:cachedResponse:client:,
// then -startLoading on the task's worker thread, whose run loop runs while
// the protocol works. The client's calls (response with its cache storage
// policy, data, finish, failure, redirect, cachedResponseIsValid:) reach the
// delegate or completion handler like an HTTP load; -stopLoading follows on
// the same thread. Request properties (+propertyForKey:inRequest: and the
// setters) travel with request copies.
//
// Stream and WebSocket tasks run over guest TCP sockets (so the network
// policy applies; proxies are not used) with the host TLS client for TLS and
// wss:, whose server trust goes through the session's challenge as for HTTPS.
// NSURLSessionStreamTask: reads (minimum / maximum / timeout) and writes in
// order, closeRead / closeWrite (readClosed / writeClosed delegate calls),
// startSecureConnection (after the queued reads and writes). The task
// completes when cancelled, on a connection failure, or once both sides are
// closed. NSURLSessionWebSocketTask (RFC 6455, websocket.cpp): the opening
// handshake with the request's headers and protocols (the response is the
// task's NSHTTPURLResponse), text and binary messages up to
// maximumMessageSize, fragmented messages, ping / pong, the close handshake
// (cancelWithCloseCode:reason:, a server's close: didCloseWithCode:reason:,
// closeCode, closeReason).
//
// Not provided (explicit failures): stream tasks to an NSNetService,
// captureStreams, stopSecureConnection, authentication
// challenges sent by NSURLProtocol classes, proxy auto-configuration and SOCKS entries in
// connectionProxyDictionary, client certificate credentials, response
// dispositions other than allow / cancel, and resume data. Cookies: NSHTTPCookieStorage's jar (cookies.cpp) sets
// Cookie headers and stores Set-Cookie on every hop; default sessions share
// it, ephemeral ones keep their own; nothing is persisted.
namespace alchemy::gui::network {
namespace {

using security::Security;
using security::TrustOutcome;
using security::TrustPolicy;

double d_arg(const CpuState& s, unsigned index) { return std::bit_cast<double>(s.v[index][0]); }
void return_double(CpuState& s, double value) { s.v[0] = {std::bit_cast<std::uint64_t>(value), 0}; }

[[noreturn]] void stop_now(ProcessContext& process) {
    if (guest_worker_must_stop(process)) throw GuestThreadStop{};
    EngineAdapter::require("cooperative guest stop during URL loading");
}

// ---- states --------------------------------------------------------------------------------------

struct RequestState final : ObjectPayload {
    std::mutex mutex;
    Address url{};                // +1
    Address main_document{};      // +1
    std::string method{"GET"};
    Headers headers;
    std::optional<Bytes> body;
    Address body_stream{};        // +1 NSInputStream (HTTPBodyStream)
    std::map<std::string, Address> properties;   // +1 values (NSURLProtocol request properties)
    double timeout{60};
    std::uint64_t cache_policy{}, service_type{};
    bool cookies{true}, cellular{true}, pipelining{}, expensive{true}, constrained{true};
};

struct ResponseState final : ObjectPayload {
    Address url{};                // +1
    std::string mime, encoding, version;
    std::int64_t expected{-1};
    bool http{};
    std::int64_t status{};
    Headers headers;
};

struct Properties {
    std::mutex mutex;
    std::map<std::string, Address> objects;   // +1
    std::map<std::string, std::uint64_t> integers;
    std::map<std::string, double> reals;
};
struct ConfigurationState final : ObjectPayload { Properties properties; bool ephemeral{}, background{}; };

struct Decision {
    std::mutex mutex;
    std::condition_variable cv;
    bool ready{};
    std::int64_t value{};
    Address object{};             // +1 (credential / request), released by the waiter
};

// A guest TCP connection (the guest's sockets, so the network policy applies) with an optional host TLS client
// session. One thread reads while another writes; close() from any guest thread ends both.
class Channel {
public:
    explicit Channel(std::shared_ptr<Bridge> bridge) : b(std::move(bridge)) {}

    // Resolves `host` and connects (on a guest worker): 0, or the errno.
    std::int64_t connect(const std::string& host, std::uint16_t port) {
        const auto host_text = c_string(host), port_text = c_string(std::to_string(port));
        const auto hints = sys("_calloc", {1, 48}), result = sys("_calloc", {1, 8});
        b->memory().write32(hints + 8, 1);   // SOCK_STREAM
        std::int64_t code = 65;              // EHOSTUNREACH
        std::int64_t socket = -1;
        if (sys("_getaddrinfo", {host_text, port_text, hints, result}) == 0) {
            const auto list = b->memory().read64(result);
            code = 61;                       // ECONNREFUSED
            for (auto info = list; info; info = b->memory().read64(info + 40)) {
                const auto family = b->memory().read32(info + 4), socktype = b->memory().read32(info + 8),
                           protocol = b->memory().read32(info + 12), length = b->memory().read32(info + 16);
                socket = static_cast<std::int32_t>(sys("_socket", {family, socktype, protocol}));
                if (socket < 0) { code = guest_errno(); continue; }
                if (static_cast<std::int32_t>(sys("_connect", {static_cast<Address>(socket), b->memory().read64(info + 32), length})) == 0) {
                    code = 0;
                    break;
                }
                code = guest_errno();
                static_cast<void>(sys("_close", {static_cast<Address>(socket)}));
                socket = -1;
            }
            static_cast<void>(sys("_freeaddrinfo", {list}));
        }
        for (const auto block : {host_text, port_text, hints, result}) static_cast<void>(sys("_free", {block}));
        if (code == 0) {
            std::lock_guard lock(mutex);
            if (closing) { static_cast<void>(sys("_close", {static_cast<Address>(socket)})); return 89; }   // ECANCELED
            fd = static_cast<std::int32_t>(socket);
        }
        return code;
    }
    // The TLS client handshake (SNI and the certificate name: `peer`); false with `error` set.
    bool start_tls(const std::string& peer, std::string& error) {
        std::lock_guard lock(tls_mutex);
        try {
            security::TlsOptions options;
            options.peer_name = peer;
            tls = std::make_unique<security::TlsSession>(options);
        } catch (const std::exception& failure) {
            error = failure.what();
            return false;
        }
        if (tls->handshake(raw_reader(), raw_writer()) != security::TlsSession::Status::ok) {
            error = tls->error().empty() ? "the TLS handshake failed" : tls->error();
            return false;
        }
        return true;
    }
    [[nodiscard]] std::vector<security::CertificatePtr> peer_certificates() {
        std::lock_guard lock(tls_mutex);
        return tls ? tls->peer_certificates() : std::vector<security::CertificatePtr>{};
    }
    // Up to `size` bytes within `timeout` seconds (<= 0: no limit): the count, 0 at the end of the stream, -1 on a
    // failure or after close(), -2 on a timeout.
    std::int64_t read(std::uint8_t* out, std::size_t size, double timeout) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::duration<double>(timeout > 0 ? timeout : 1e9);
        for (;;) {
            bool buffered = false;
            {
                std::lock_guard lock(tls_mutex);
                buffered = tls && tls->buffered() > 0;
            }
            if (!buffered) {
                const auto ready = readable(50);
                if (ready < 0) return -1;
                if (ready == 0) {
                    if (std::chrono::steady_clock::now() >= until) return -2;
                    continue;
                }
            }
            std::lock_guard lock(tls_mutex);
            if (!tls) return raw_read(out, size);
            // TLS reads never wait on the socket while holding the session (a writer would wait behind them): records
            // that carry no data (a TLS 1.3 session ticket) leave the read would_block, and this waits again.
            std::size_t got{};
            const auto status = tls->read(nonblocking_reader(), raw_writer(), out, size, got);
            if (got) return static_cast<std::int64_t>(got);
            using Status = security::TlsSession::Status;
            if (status == Status::would_block || status == Status::ok) {
                if (std::chrono::steady_clock::now() >= until) return -2;
                continue;
            }
            return status == Status::closed || tls->close_notified() ? 0 : -1;
        }
    }
    bool write(const std::uint8_t* data, std::size_t size) {
        std::lock_guard lock(tls_mutex);
        if (!tls) return raw_write(data, size);
        std::size_t accepted{};
        return tls->write(raw_writer(), data, size, accepted) == security::TlsSession::Status::ok && accepted == size;
    }
    void shutdown_write() {
        const auto socket = current();
        if (socket < 0) return;
        {
            std::lock_guard lock(tls_mutex);
            if (tls) static_cast<void>(tls->shutdown(raw_writer()));
        }
        static_cast<void>(sys("_shutdown", {static_cast<Address>(socket), 1}));   // SHUT_WR
    }
    // Ends the connection; pending reads and writes fail. Any guest thread; idempotent.
    void close() {
        std::int32_t socket;
        {
            std::lock_guard lock(mutex);
            closing = true;
            socket = std::exchange(fd, -1);
        }
        if (socket < 0) return;
        static_cast<void>(sys("_shutdown", {static_cast<Address>(socket), 2}));   // SHUT_RDWR
        static_cast<void>(sys("_close", {static_cast<Address>(socket)}));
    }
    [[nodiscard]] bool open() { return current() >= 0; }

private:
    Address sys(std::string_view name, std::initializer_list<Address> arguments) { return b->call(security::libsystem_library, name, arguments); }
    std::int64_t guest_errno() {
        const auto location = sys("___error", {});
        return location ? static_cast<std::int32_t>(b->memory().read32(location)) : 22;
    }
    Address c_string(std::string_view text) {
        const auto address = sys("_malloc", {text.size() + 1});
        b->memory().write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        b->memory().write8(address + text.size(), 0);
        return address;
    }
    std::int32_t current() { std::lock_guard lock(mutex); return fd; }
    // poll(POLLIN) for `milliseconds`: 1 readable (or at its end), 0 not yet, -1 closed.
    int readable(int milliseconds) {
        const auto socket = current();
        if (socket < 0) return -1;
        const auto poll = sys("_calloc", {1, 8});
        b->memory().write32(poll, static_cast<std::uint32_t>(socket));
        b->memory().write32(poll + 4, 1);   // events POLLIN, revents 0
        const auto count = static_cast<std::int32_t>(sys("_poll", {poll, 1, static_cast<Address>(milliseconds)}));
        const auto events = b->memory().read32(poll + 4) >> 16;   // revents
        static_cast<void>(sys("_free", {poll}));
        if (count < 0) return current() < 0 ? -1 : 0;
        if (count == 0) return 0;
        return (events & 0x20) && !(events & 1) ? -1 : 1;   // POLLNVAL alone: closed
    }
    std::int64_t raw_read(std::uint8_t* out, std::size_t size) {
        const auto socket = current();
        if (socket < 0) return -1;
        const auto buffer = sys("_malloc", {size});
        const auto got = static_cast<std::int64_t>(sys("_recv", {static_cast<Address>(socket), buffer, size, 0}));
        if (got > 0) b->memory().read_bytes(buffer, std::span(out, static_cast<std::size_t>(got)));
        static_cast<void>(sys("_free", {buffer}));
        return got < 0 ? -1 : got;
    }
    bool raw_write(const std::uint8_t* data, std::size_t size) {
        const auto socket = current();
        if (socket < 0) return false;
        const auto buffer = sys("_malloc", {std::max<std::size_t>(size, 1)});
        b->memory().write_bytes(buffer, std::span(data, size));
        std::size_t sent = 0;
        while (sent < size) {
            const auto count = static_cast<std::int64_t>(sys("_send", {static_cast<Address>(socket), buffer + sent, size - sent, 0}));
            if (count <= 0) break;
            sent += static_cast<std::size_t>(count);
        }
        static_cast<void>(sys("_free", {buffer}));
        return sent == size;
    }
    security::TlsRead raw_reader() {
        return [this](std::uint8_t* buffer, std::size_t size) {
            const auto got = raw_read(buffer, size);
            if (got < 0) return security::IoResult{security::IoResult::Kind::error, 0};
            return security::IoResult{got == 0 ? security::IoResult::Kind::closed : security::IoResult::Kind::ok, static_cast<std::size_t>(got)};
        };
    }
    // A reader that never waits: would_block unless the socket has bytes (or its end) now.
    security::TlsRead nonblocking_reader() {
        return [this](std::uint8_t* buffer, std::size_t size) {
            const auto ready = readable(0);
            if (ready < 0) return security::IoResult{security::IoResult::Kind::error, 0};
            if (ready == 0) return security::IoResult{security::IoResult::Kind::would_block, 0};
            const auto got = raw_read(buffer, size);
            if (got < 0) return security::IoResult{security::IoResult::Kind::error, 0};
            return security::IoResult{got == 0 ? security::IoResult::Kind::closed : security::IoResult::Kind::ok, static_cast<std::size_t>(got)};
        };
    }
    security::TlsWrite raw_writer() {
        return [this](const std::uint8_t* data, std::size_t size) {
            if (!raw_write(data, size)) return security::IoResult{security::IoResult::Kind::error, 0};
            return security::IoResult{security::IoResult::Kind::ok, size};
        };
    }

    std::shared_ptr<Bridge> b;
    std::mutex mutex;              // fd, closing
    std::int32_t fd{-1};
    bool closing{};
    std::mutex tls_mutex;          // tls (and so one TLS operation at a time)
    std::unique_ptr<security::TlsSession> tls;
};

struct Transfer {
    std::mutex mutex;
    std::condition_variable cv;
    bool cancelled{}, suspended{};
    std::shared_ptr<HttpExchange> exchange;
    std::shared_ptr<Channel> channel;   // stream and WebSocket tasks
};

// A stream or WebSocket task's queues (Loading::run_stream / run_web_socket).
struct SocketTask {
    std::mutex mutex;
    std::condition_variable cv;
    bool open{}, done{};
    Address failure{};                 // +1 the error that ended the connection
    // Stream tasks.
    std::string host;
    std::uint16_t port{};
    struct Read { std::uint64_t minimum{}, maximum{}; double timeout{}; Address block{}; };   // block: a copy
    struct Write { enum class Kind { data, close_write, secure } kind{Kind::data}; Bytes data; double timeout{}; Address block{}; };
    std::deque<Read> reads;
    std::deque<Write> writes;
    Bytes unread;                      // received beyond a read's maximum
    bool eof{}, read_closed{}, write_closed{}, reading{}, securing{}, secure_first{};
    // WebSocket tasks.
    std::vector<std::string> protocols;
    std::string chosen;
    std::uint64_t maximum_message{1024 * 1024};
    struct Outgoing { websocket::Opcode opcode{}; Bytes payload; Address block{}; bool ping{}; };   // block: a copy
    std::deque<Outgoing> outgoing;
    std::deque<Address> receivers;     // copies of receive handlers
    std::deque<std::pair<bool, Bytes>> messages;   // (text, bytes) received and not yet asked for
    std::deque<Address> pong_handlers; // copies, in ping order
    std::int64_t close_code{};         // NSURLSessionWebSocketCloseCodeInvalid until closed
    Bytes close_reason;
    bool close_sent{}, close_received{};
};

enum class TaskKind { data, upload, download, stream, web_socket };
enum class TaskStatus : std::int64_t { running = 0, suspended = 1, canceling = 2, completed = 3 };

struct SessionState;
struct TaskState final : ObjectPayload {
    std::mutex mutex;
    std::weak_ptr<SessionState> session_state;
    Address session{};            // +1
    Address original{}, current{}, response{}, error{}, completion{}, description{};   // +1
    TaskKind kind{TaskKind::data};
    std::uint64_t identifier{};
    std::atomic<std::int64_t> status{static_cast<std::int64_t>(TaskStatus::suspended)};
    bool started{};
    std::atomic<std::int64_t> received{}, sent{}, expected_receive{-1}, expected_send{};
    double priority{0.5};
    std::optional<Bytes> upload;
    std::shared_ptr<Transfer> transfer = std::make_shared<Transfer>();
    std::shared_ptr<SocketTask> socket;   // stream and WebSocket tasks
};

struct SessionState final : ObjectPayload {
    std::mutex mutex;
    Address configuration{};      // +1 private copy
    Address delegate{};           // +1 until invalidated
    Address delegate_queue{};     // +1 NSOperationQueue
    Address dispatch{};           // its dispatch queue
    Address description{};        // +1
    std::shared_ptr<HttpClient> client;
    bool shared{}, invalidated{}, finishing{}, ephemeral{}, self_retained{}, background{};
    std::optional<ProxyConfiguration> proxy;   // connectionProxyDictionary (nullopt: the system settings)
    std::set<Address> tasks;      // +1 while not completed
    std::uint64_t next_identifier{1};
    double request_timeout{60}, resource_timeout{604800};
    Headers additional;
    bool cookies{true};
    // Ephemeral sessions keep their own cookies; others use the shared storage's jar.
    std::shared_ptr<CookieJar> cookie_jar;
    std::set<std::pair<std::string, Bytes>> trusted;   // (host, leaf SHA-256) accepted by the delegate
};

struct ChallengeState final : ObjectPayload {
    Address space{}, credential{}, failure{}, error{};   // +1
    std::int64_t failures{};
};
struct SpaceState final : ObjectPayload {
    std::string host, protocol, realm, method, proxy_type;
    std::int64_t port{};
    Address trust{};              // +1
    bool proxy{};
};
struct CredentialState final : ObjectPayload {
    Address trust{};              // +1
    std::string user, password;
    bool has_password{};
    std::uint64_t persistence{};
};
// NSURLCredentialStorage: per protection space, the credentials by user (+1) and the default user.
struct StorageState final : ObjectPayload {
    struct Entry {
        Address space{};          // +1
        std::map<std::string, Address> credentials;
        std::string default_user;
    };
    std::mutex mutex;
    std::map<std::tuple<std::string, std::int64_t, std::string, std::string, std::string, bool>, Entry> spaces;
};

// Calls an NSURLProtocol makes on its client, consumed in order by the task's worker (Loading::run_protocol).
struct ProtocolFeed {
    struct Event {
        enum class Kind { response, data, finished, failed, redirected, cached } kind{};
        Address object{}, extra{};   // +1: the response, error, cached response or new request (+ the redirect response)
        Bytes data;
        std::uint64_t policy{};      // a response's NSURLCacheStoragePolicy
    };
    std::mutex mutex;
    std::condition_variable cv;
    std::deque<Event> events;
    Address run_loop{};              // the worker's CFRunLoop, woken for each event
    bool closed{};                   // the load is over: later calls are dropped
};
struct ClientState final : ObjectPayload { std::shared_ptr<ProtocolFeed> feed; };
// NSURLSessionWebSocketMessage: NSURLSessionWebSocketMessageTypeData (0) or String (1).
struct MessageState final : ObjectPayload { std::uint64_t type{}; Address value{}; };   // +1 copy
struct ProtocolState final : ObjectPayload {
    Address request{}, cached{}, client{};   // +1
    Address task{};                           // not retained (the task outlives its load)
};

// ---- the provider ----------------------------------------------------------------------------------

struct Loading : std::enable_shared_from_this<Loading> {
    std::shared_ptr<Urls> urls;
    std::shared_ptr<Bridge> b;
    std::shared_ptr<Security> sec;
    Address request_class{}, mutable_request_class{}, response_class{}, http_response_class{}, configuration_class{};
    Address session_class{}, task_class{}, data_task_class{}, upload_task_class{}, download_task_class{};
    Address challenge_class{}, space_class{}, credential_class{}, cookie_storage_class{}, credential_storage_class{};
    Address shared_session{}, shared_cookie_storage{};
    Address shared_credential_storage{};      // immortal
    Address protocol_class{}, protocol_client_class{};
    Address stream_task_class{}, web_socket_task_class{}, web_socket_message_class{};
    std::vector<Address> registered_protocols;   // +registerClass:, oldest first (not retained: classes are permanent)
    std::mutex protocols_mutex;
    std::mutex storage_mutex;                 // shared_credential_storage (taken under `mutex` by sharedSession)
    std::uint64_t cookie_policy{2};           // NSHTTPCookieAcceptPolicyOnlyFromMainDocumentDomain
    std::map<std::string, Address, std::less<>> constants;
    std::mutex mutex;
    std::shared_ptr<HttpClient> default_client;
    std::string user_agent;

    Address constant(std::string_view name) {
        std::lock_guard lock(mutex);
        const auto found = constants.find(name);
        if (found == constants.end()) security::fail("URL loading constant missing: " + std::string(name));
        return found->second;
    }
    Address export_string(std::string_view name, std::string_view value) {
        const auto object = b->export_string(foundation, "_" + std::string(name), value);
        std::lock_guard lock(mutex);
        constants.emplace(std::string(name), object);
        return object;
    }
    Address autoreleased_string(const std::string& value) { return b->autorelease(b->string(value)); }

    template <class T> std::shared_ptr<T> require(Address object, const char* what) {
        auto value = object ? b->objc.find_host_state<T>(object) : nullptr;
        if (!value) security::fail(std::string("expected an initialized ") + what);
        return value;
    }

    // ---- waiting ------------------------------------------------------------------------------------
    // Waits for `ready` while polling cancellation and process stop.
    template <class Ready>
    bool wait(std::unique_lock<std::mutex>& lock, std::condition_variable& cv, Ready ready, const std::shared_ptr<Transfer>& transfer) {
        while (!ready()) {
            cv.wait_for(lock, std::chrono::milliseconds(50));
            if (transfer) {
                std::lock_guard guard(transfer->mutex);
                if (transfer->cancelled) return false;
            }
            if (guest_worker_must_stop(b->process) || engine_stop_requested(b->process.calling_engine())) {
                lock.unlock();
                stop_now(b->process);
            }
        }
        return true;
    }

    // ---- headers ------------------------------------------------------------------------------------
    Headers headers_from(Address dictionary) {
        Headers result;
        if (!dictionary) return result;
        for (const auto& [key, value] : b->cf.dictionary_entries(dictionary)) {
            const auto name = b->maybe_text(key);
            if (!name) continue;
            if (const auto text = b->maybe_text(value)) result.emplace_back(*name, *text);
            else if (const auto number = b->integer(value)) result.emplace_back(*name, std::to_string(*number));
        }
        return result;
    }
    Address dictionary_from(const Headers& headers) {
        std::vector<std::pair<Address, Address>> entries;
        std::vector<Address> owned;
        for (const auto& [name, value] : headers) {
            const auto key = b->string(name), text = b->string(value);
            owned.push_back(key); owned.push_back(text);
            entries.emplace_back(key, text);
        }
        const auto result = b->dictionary(entries);
        b->release_all(owned);
        return result;
    }
    static void set_header(Headers& headers, const std::string& name, const std::string& value, bool append) {
        for (auto& [key, existing] : headers)
            if (security::iequals(key, name)) {
                existing = append ? existing + "," + value : value;
                return;
            }
        headers.emplace_back(name, value);
    }

    // ---- requests -------------------------------------------------------------------------------------
    Address make_request(Address cls, Address url, std::uint64_t policy, double timeout) {
        const auto object = b->objc.allocate(cls);
        auto state = std::make_shared<RequestState>();
        state->url = b->retain(url);
        state->cache_policy = policy;
        state->timeout = timeout;
        static_cast<void>(b->objc.host_state<RequestState>(object, [&] { return state; }));
        return object;
    }
    void init_request(Address object, Address url, std::uint64_t policy, double timeout) {
        auto state = std::make_shared<RequestState>();
        state->url = b->retain(url);
        state->cache_policy = policy;
        state->timeout = timeout;
        const auto created = b->objc.host_state<RequestState>(object, [&] { return state; });
        if (created != state) {
            b->release(state->url);
            security::fail("NSURLRequest initialized twice");
        }
    }
    Address copy_request(Address source, Address cls) {
        const auto from = require<RequestState>(source, "NSURLRequest");
        const auto object = b->objc.allocate(cls);
        auto state = std::make_shared<RequestState>();
        {
            std::lock_guard lock(from->mutex);
            state->url = b->retain(from->url);
            state->main_document = b->retain(from->main_document);
            state->method = from->method; state->headers = from->headers; state->body = from->body;
            state->body_stream = b->retain(from->body_stream);
            for (const auto& [key, value] : from->properties) state->properties[key] = b->retain(value);
            state->timeout = from->timeout; state->cache_policy = from->cache_policy; state->service_type = from->service_type;
            state->cookies = from->cookies; state->cellular = from->cellular; state->pipelining = from->pipelining;
            state->expensive = from->expensive; state->constrained = from->constrained;
        }
        static_cast<void>(b->objc.host_state<RequestState>(object, [&] { return state; }));
        return object;
    }
    bool is_mutable_request(Address object) {
        for (auto cls = b->objc.object_class(object); cls; ) {
            if (cls == mutable_request_class) return true;
            if (cls == request_class) return false;
            const auto super = b->objc.send(cls, "superclass").x0;
            if (super == cls) break;
            cls = super;
        }
        return false;
    }

    // ---- responses --------------------------------------------------------------------------------------
    Address make_response(Address url, const HttpResponseHead* head, const std::string& mime, std::int64_t expected, const std::string& encoding) {
        const auto object = b->objc.allocate(head ? http_response_class : response_class);
        auto state = std::make_shared<ResponseState>();
        state->url = b->retain(url);
        state->mime = mime;
        state->expected = expected;
        state->encoding = encoding;
        if (head) {
            state->http = true;
            state->status = head->status;
            state->headers = head->headers;
            state->version = head->version;
        }
        static_cast<void>(b->objc.host_state<ResponseState>(object, [&] { return state; }));
        return object;
    }
    static void content_type(const Headers& headers, std::string& mime, std::string& encoding) {
        const auto type = header_value(headers, "Content-Type");
        if (!type) return;
        const auto semicolon = type->find(';');
        mime = security::lower(type->substr(0, semicolon));
        mime.erase(mime.find_last_not_of(" \t") + 1);
        if (semicolon == std::string::npos) return;
        const auto lowered = security::lower(*type);
        if (const auto at = lowered.find("charset=", semicolon); at != std::string::npos) {
            auto value = type->substr(at + 8);
            value = value.substr(0, value.find(';'));
            value.erase(std::remove(value.begin(), value.end(), '"'), value.end());
            encoding = security::lower(value);
        }
    }

    // ---- errors -----------------------------------------------------------------------------------------
    Address url_error(std::int64_t code, const std::string& description, Address url, Address trust = 0, Address underlying = 0) {
        std::vector<std::pair<std::string, Address>> info;
        std::vector<Address> owned;
        if (url) {
            info.emplace_back("NSErrorFailingURLKey", url);
            owned.push_back(b->string(urls->text(url)));
            info.emplace_back("NSErrorFailingURLStringKey", owned.back());
        }
        if (trust) info.emplace_back("NSURLErrorFailingURLPeerTrustErrorKey", trust);
        if (underlying) info.emplace_back("NSUnderlyingError", underlying);
        const auto error = b->error("NSURLErrorDomain", code, description, info);
        b->release_all(owned);
        return error;
    }

    // ---- delegate delivery --------------------------------------------------------------------------------
    // Runs `body` on the session's delegate queue.
    void deliver(const std::shared_ptr<SessionState>& session, std::function<void()> body) {
        Address queue;
        { std::lock_guard lock(session->mutex); queue = session->dispatch; }
        b->dispatch_async(queue, std::move(body));
    }
    Address delegate_of(const std::shared_ptr<SessionState>& session) {
        std::lock_guard lock(session->mutex);
        return session->delegate;
    }
    bool responds(Address delegate, std::string_view selector) {
        return delegate && b->objc.responds(delegate, b->objc.selector(selector));
    }
    // The arguments of a delegate's completion handler: an object
    // (willPerformHTTPRedirection: the request), a value and an object
    // (challenges: disposition, credential) or a value only
    // (didReceiveResponse: the disposition; x2 is then not an argument and
    // holds whatever the caller left there).
    enum class Handler { object, value_and_object, value };
    // A completion-handler block whose first call stores its arguments in `decision`.
    Address decision_block(const std::shared_ptr<Decision>& decision, Handler shape) {
        auto bridge = b;
        auto block = std::make_shared<Address>(0);
        *block = b->make_block([bridge, decision, shape, block](CpuState& s, GuestMemory&) {
            {
                std::lock_guard lock(decision->mutex);
                if (decision->ready) security::fail("URL loading completion handler called twice");
                if (shape == Handler::object) decision->object = bridge->retain(s.x[1]);
                else decision->value = static_cast<std::int64_t>(s.x[1]);
                if (shape == Handler::value_and_object) decision->object = bridge->retain(s.x[2]);
                decision->ready = true;
            }
            decision->cv.notify_all();
            bridge->forget_block(*block);
            s.x[0] = 0;
        });
        return *block;
    }
    // Waits for a delegate decision; false when the task was cancelled meanwhile.
    bool await(const std::shared_ptr<Decision>& decision, const std::shared_ptr<Transfer>& transfer) {
        std::unique_lock lock(decision->mutex);
        return wait(lock, decision->cv, [&] { return decision->ready; }, transfer);
    }

    // ---- request bodies -----------------------------------------------------------------------------------
    // The bytes of an NSInputStream read to its end (nullopt when it reports an error).
    std::optional<Bytes> drain(Address stream) {
        static_cast<void>(b->objc.send(stream, "open"));
        Bytes bytes;
        const auto buffer = b->call("/usr/lib/libSystem.B.dylib", "_malloc", {64 * 1024});
        bool failed{};
        for (;;) {
            CallRegs registers;
            registers.x[2] = buffer;
            registers.x[3] = 64 * 1024;
            const auto count = static_cast<std::int64_t>(b->objc.send(stream, "read:maxLength:", registers).x0);
            if (count < 0) { failed = true; break; }
            if (count == 0) break;
            const auto at = bytes.size();
            bytes.resize(at + static_cast<std::size_t>(count));
            b->memory().read_bytes(buffer, std::span(bytes.data() + at, static_cast<std::size_t>(count)));
        }
        static_cast<void>(b->call("/usr/lib/libSystem.B.dylib", "_free", {buffer}));
        static_cast<void>(b->objc.send(stream, "close"));
        if (failed) return std::nullopt;
        return bytes;
    }
    // ---- credential storage ---------------------------------------------------------------------------------
    using SpaceKey = std::tuple<std::string, std::int64_t, std::string, std::string, std::string, bool>;
    static SpaceKey key_of(const SpaceState& space) {
        return {space.host, space.port, space.protocol, space.realm, space.method, space.proxy};
    }
    // The session configuration's URLCredentialStorage (object, state); none when it was set to nil.
    std::pair<Address, std::shared_ptr<StorageState>> storage_for(const std::shared_ptr<SessionState>& session) {
        Address configured{};
        {
            std::lock_guard lock(session->mutex);
            if (session->configuration)
                if (const auto config = b->objc.find_host_state<ConfigurationState>(session->configuration)) {
                    std::lock_guard config_lock(config->properties.mutex);
                    if (const auto found = config->properties.objects.find("URLCredentialStorage"); found != config->properties.objects.end())
                        configured = found->second;
                }
        }
        if (!configured) return {};
        return {configured, b->objc.find_host_state<StorageState>(configured)};
    }
    // A new credential storage (+1); the shared one is immortal.
    Address make_storage(bool immortal = false) {
        const auto object = immortal ? b->process.objects().create(16, credential_storage_class, ObjectKind::instance, {}, {}, true)
                                     : b->objc.allocate(credential_storage_class);
        static_cast<void>(b->objc.host_state<StorageState>(object, [] { return std::make_shared<StorageState>(); }));
        return object;
    }
    Address shared_storage() {
        std::lock_guard lock(storage_mutex);
        if (!shared_credential_storage) shared_credential_storage = make_storage(true);
        return shared_credential_storage;
    }
    // Removes `credential` (by user) from `space`; posts the change notification when something was removed.
    void remove_credential(const std::shared_ptr<StorageState>& storage, Address storage_object, Address credential, Address space) {
        const auto value = space ? b->objc.find_host_state<SpaceState>(space) : nullptr;
        const auto user_state = credential ? b->objc.find_host_state<CredentialState>(credential) : nullptr;
        if (!storage || !value || !user_state) return;
        std::vector<Address> released;
        {
            std::lock_guard lock(storage->mutex);
            const auto entry = storage->spaces.find(key_of(*value));
            if (entry == storage->spaces.end()) return;
            const auto found = entry->second.credentials.find(user_state->user);
            if (found == entry->second.credentials.end()) return;
            released.push_back(found->second);
            entry->second.credentials.erase(found);
            if (entry->second.default_user == user_state->user) entry->second.default_user.clear();
            if (entry->second.credentials.empty()) { released.push_back(entry->second.space); storage->spaces.erase(entry); }
        }
        b->release_all(released);
        post_storage_changed(storage_object);
    }
    // credentialsForProtectionSpace: (+1 dictionary user -> credential, 0 when there are none).
    Address credentials_of(const std::shared_ptr<StorageState>& storage, Address space) {
        const auto value = space ? b->objc.find_host_state<SpaceState>(space) : nullptr;
        if (!storage || !value) return 0;
        std::vector<std::pair<Address, Address>> entries;
        {
            std::lock_guard lock(storage->mutex);
            const auto entry = storage->spaces.find(key_of(*value));
            if (entry == storage->spaces.end() || entry->second.credentials.empty()) return 0;
            for (const auto& [user, credential] : entry->second.credentials) entries.emplace_back(b->string(user), credential);
        }
        const auto result = b->dictionary(entries);
        for (const auto& [key, unused] : entries) b->release(key);
        return result;
    }
    // The default credential object of `space` (not retained; 0 when there is none).
    Address default_object(const std::shared_ptr<StorageState>& storage, Address space) {
        const auto value = space ? b->objc.find_host_state<SpaceState>(space) : nullptr;
        if (!storage || !value) return 0;
        std::lock_guard lock(storage->mutex);
        const auto entry = storage->spaces.find(key_of(*value));
        if (entry == storage->spaces.end() || entry->second.default_user.empty()) return 0;
        const auto found = entry->second.credentials.find(entry->second.default_user);
        return found == entry->second.credentials.end() ? 0 : found->second;
    }
    // The default credential of the challenge's space as user and password.
    std::optional<std::pair<std::string, std::string>> default_credential(const std::shared_ptr<StorageState>& storage, Address space) {
        const auto credential = default_object(storage, space);
        const auto state = credential ? b->objc.find_host_state<CredentialState>(credential) : nullptr;
        if (!state || !state->has_password) return std::nullopt;
        return std::make_pair(state->user, state->password);
    }
    // Stores `credential` for `space` (and as its default when `make_default`); posts the change notification.
    void store_credential(const std::shared_ptr<StorageState>& storage, Address storage_object, Address credential, Address space, bool make_default) {
        const auto value = space ? b->objc.find_host_state<SpaceState>(space) : nullptr;
        const auto user_state = credential ? b->objc.find_host_state<CredentialState>(credential) : nullptr;
        if (!storage || !value || !user_state || user_state->trust) return;
        std::vector<Address> released;
        {
            std::lock_guard lock(storage->mutex);
            auto& entry = storage->spaces[key_of(*value)];
            if (!entry.space) entry.space = b->retain(space);
            auto& slot = entry.credentials[user_state->user];
            if (slot != credential) { if (slot) released.push_back(slot); slot = b->retain(credential); }
            if (make_default) entry.default_user = user_state->user;
        }
        b->release_all(released);
        post_storage_changed(storage_object);
    }
    void post_storage_changed(Address storage_object) {
        const auto center_class = b->objc.find_class("NSNotificationCenter");
        if (!center_class || !storage_object) return;
        const auto center = b->objc.send(center_class, "defaultCenter").x0;
        CallRegs registers;
        registers.x[2] = constant("NSURLCredentialStorageChangedNotification");
        registers.x[3] = storage_object;
        static_cast<void>(b->objc.send(center, "postNotificationName:object:", registers));
    }
    // connectionProxyDictionary as a proxy configuration (nullopt: the system proxy settings).
    std::optional<ProxyConfiguration> proxies_from(Address dictionary) {
        if (!dictionary) return std::nullopt;
        ProxyConfiguration proxy;
        const auto entries = b->cf.dictionary_entries(dictionary);
        const auto value = [&](std::string_view key) -> Address {
            for (const auto& [name, item] : entries) if (b->maybe_text(name) == key) return item;
            return 0;
        };
        const auto integer = [&](std::string_view key) -> std::int64_t {
            const auto item = value(key);
            return item ? b->integer(item).value_or(0) : 0;
        };
        const auto text = [&](std::string_view key) {
            const auto item = value(key);
            return item ? b->maybe_text(item).value_or(std::string{}) : std::string{};
        };
        if (integer("ProxyAutoConfigEnable") || integer("ProxyAutoDiscoveryEnable"))
            security::unsupported("NSURLSessionConfiguration connectionProxyDictionary proxy auto-configuration");
        if (integer("SOCKSEnable")) security::unsupported("NSURLSessionConfiguration connectionProxyDictionary SOCKS proxies");
        std::string list;
        for (const auto& [scheme, prefix] : std::initializer_list<std::pair<const char*, const char*>>{{"http", "HTTP"}, {"https", "HTTPS"}}) {
            const std::string p = prefix;
            if (!integer(p + "Enable")) continue;
            const auto host = text(p + "Proxy");
            if (host.empty()) continue;
            const auto port = integer(p + "Port");
            if (!list.empty()) list += ";";
            list += std::string(scheme) + "=" + host + (port ? ":" + std::to_string(port) : std::string{});
        }
        if (!list.empty()) {
            proxy.kind = ProxyConfiguration::Kind::named;
            proxy.proxy = list;
            if (const auto exceptions = value("ExceptionsList"); exceptions && b->is_array(exceptions)) {
                for (const auto item : b->cf.array_values(exceptions))
                    if (const auto host = b->maybe_text(item)) {
                        if (!proxy.bypass.empty()) proxy.bypass += ";";
                        proxy.bypass += *host;
                    }
            }
        }
        return proxy;   // Kind::none: direct connections
    }
    // ---- the URL cache --------------------------------------------------------------------------------------
    // +1 new NSURLCache (0 when url_cache.cpp is not installed).
    Address new_cache(std::uint64_t memory, std::uint64_t disk) {
        const auto cls = b->objc.find_class("NSURLCache");
        if (!cls) return 0;
        CallRegs registers;
        registers.x[2] = memory; registers.x[3] = disk; registers.x[4] = 0;
        return b->objc.send(b->objc.send(cls, "alloc").x0, "initWithMemoryCapacity:diskCapacity:diskPath:", registers).x0;
    }
    Address shared_cache() {
        const auto cls = b->objc.find_class("NSURLCache");
        return cls ? b->objc.send(cls, "sharedURLCache").x0 : 0;
    }
    // The session configuration's URLCache (not retained; 0 when set to nil) and requestCachePolicy.
    std::pair<Address, std::uint64_t> cache_for(const std::shared_ptr<SessionState>& session) {
        std::lock_guard lock(session->mutex);
        const auto config = session->configuration ? b->objc.find_host_state<ConfigurationState>(session->configuration) : nullptr;
        if (!config) return {};
        std::lock_guard config_lock(config->properties.mutex);
        const auto found = config->properties.objects.find("URLCache");
        const auto policy = config->properties.integers.find("requestCachePolicy");
        return {found == config->properties.objects.end() ? 0 : found->second,
                policy == config->properties.integers.end() ? 0 : policy->second};
    }
    // A Cache-Control directive: "" when present without a value, its (unquoted) value, or nullopt.
    // `Pragma: no-cache` counts as Cache-Control's no-cache.
    static std::optional<std::string> directive(const Headers& headers, std::string_view name) {
        const auto trim = [](std::string_view text) {
            while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) text.remove_prefix(1);
            while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.remove_suffix(1);
            return text;
        };
        for (const auto& [key, value] : headers) {
            if (!security::iequals(key, "Cache-Control") && !(name == "no-cache" && security::iequals(key, "Pragma"))) continue;
            std::string_view rest = value;
            while (!rest.empty()) {
                const auto end = std::min(rest.find(','), rest.size());
                const auto item = trim(rest.substr(0, end));
                rest.remove_prefix(std::min(end + 1, rest.size()));
                const auto equals = item.find('=');
                if (!security::iequals(trim(item.substr(0, std::min(equals, item.size()))), name)) continue;
                if (equals == std::string_view::npos) return std::string{};
                auto argument = trim(item.substr(equals + 1));
                if (argument.size() >= 2 && argument.front() == '"' && argument.back() == '"') argument = argument.substr(1, argument.size() - 2);
                return std::string(argument);
            }
        }
        return std::nullopt;
    }
    static std::optional<double> seconds_of(const std::optional<std::string>& text) {
        if (!text || text->empty()) return std::nullopt;
        double value{};
        const auto [end, error] = std::from_chars(text->data(), text->data() + text->size(), value);
        if (error != std::errc{} || value < 0) return std::nullopt;
        return value;
    }
    // Whether a cached response may be used without revalidation (RFC 9111 freshness, as a private cache).
    bool fresh(Address cached) {
        const auto response = b->objc.send(cached, "response").x0;
        const auto value = response ? b->objc.find_host_state<ResponseState>(response) : nullptr;
        if (!value || !value->http) return false;
        const auto& headers = value->headers;
        if (directive(headers, "no-cache") || directive(headers, "no-store")) return false;
        auto stored = cached_response_time(*b, cached);
        if (std::isnan(stored)) stored = unix_now();
        const auto age = std::max(0.0, unix_now() - stored) + seconds_of(header_value(headers, "Age")).value_or(0);
        if (const auto max_age = directive(headers, "max-age")) {
            const auto lifetime = seconds_of(max_age);
            return lifetime && age < *lifetime;
        }
        const auto date_header = header_value(headers, "Date");
        const auto date = date_header ? parse_cookie_date(*date_header).value_or(stored) : stored;
        if (const auto expires = header_value(headers, "Expires")) {
            const auto until = parse_cookie_date(*expires);   // an invalid Expires is in the past
            return until && age < *until - date;
        }
        if (const auto modified_header = header_value(headers, "Last-Modified"))
            if (const auto modified = parse_cookie_date(*modified_header); modified && date > *modified) return age < 0.1 * (date - *modified);
        return false;
    }
    // Adds the cached response's validators (ETag, Last-Modified) as conditional headers; false when it has none.
    bool add_validators(Address cached, Headers& headers) {
        const auto response = b->objc.send(cached, "response").x0;
        const auto value = response ? b->objc.find_host_state<ResponseState>(response) : nullptr;
        if (!value || !value->http) return false;
        if (header_value(headers, "If-None-Match") || header_value(headers, "If-Modified-Since")) return false;   // the request's own
        bool any = false;
        if (const auto tag = header_value(value->headers, "ETag")) { headers.emplace_back("If-None-Match", *tag); any = true; }
        if (const auto modified = header_value(value->headers, "Last-Modified")) { headers.emplace_back("If-Modified-Since", *modified); any = true; }
        return any;
    }
    static bool cacheable(const HttpResponseHead& head) {
        if (head.status != 200 && head.status != 203 && head.status != 300 && head.status != 301 && head.status != 410) return false;
        if (directive(head.headers, "no-store")) return false;
        const auto vary = header_value(head.headers, "Vary");
        return !(vary && vary->find('*') != std::string::npos);
    }
    // Offers the response to the delegate (URLSession:dataTask:willCacheResponse:completionHandler:) and stores
    // what it answers with -storeCachedResponse:forRequest:.
    void store_in_cache(const std::shared_ptr<SessionState>& session, Address session_object, Address task, const std::shared_ptr<TaskState>& state,
                        Address cache, Address request, Address response, const Bytes& data, std::uint64_t storage_policy = 0) {
        const auto cls = b->objc.find_class("NSCachedURLResponse");
        if (!cls) return;
        const auto data_object = b->data(data);
        CallRegs registers;
        registers.x[2] = response; registers.x[3] = data_object; registers.x[4] = 0; registers.x[5] = storage_policy;
        auto proposed = b->objc.send(b->objc.send(cls, "alloc").x0, "initWithResponse:data:userInfo:storagePolicy:", registers).x0;
        b->release(data_object);
        const auto delegate = delegate_of(session);
        if (!state->completion && responds(delegate, "URLSession:dataTask:willCacheResponse:completionHandler:")) {
            auto decision = std::make_shared<Decision>();
            const auto block = decision_block(decision, Handler::object);
            b->retain(proposed);
            deliver(session, [this, delegate, session_object, task, proposed, block] {
                CallRegs arguments;
                arguments.x[2] = session_object; arguments.x[3] = task; arguments.x[4] = proposed; arguments.x[5] = block;
                static_cast<void>(b->objc.send(delegate, "URLSession:dataTask:willCacheResponse:completionHandler:", arguments));
                b->release(proposed);
            });
            const bool answered = await(decision, state->transfer);
            b->release(proposed);
            proposed = answered ? decision->object : 0;   // +1 or 0 (nil: not cached)
            if (!answered) b->release(decision->object);
        }
        if (!proposed) return;
        CallRegs store;
        store.x[2] = proposed; store.x[3] = request;
        static_cast<void>(b->objc.send(cache, "storeCachedResponse:forRequest:", store));
        b->release(proposed);
    }

    // ---- challenges ---------------------------------------------------------------------------------------
    Address make_space(const std::string& host, std::int64_t port, const std::string& protocol, const std::string& realm,
                       const std::string& method, Address trust, bool proxy) {
        const auto object = b->objc.allocate(space_class);
        auto state = std::make_shared<SpaceState>();
        state->host = host; state->port = port; state->protocol = protocol; state->realm = realm; state->method = method;
        state->trust = b->retain(trust); state->proxy = proxy;
        static_cast<void>(b->objc.host_state<SpaceState>(object, [&] { return state; }));
        return object;
    }
    Address make_challenge(Address space, std::int64_t failures, Address failure_response) {
        const auto object = b->objc.allocate(challenge_class);
        auto state = std::make_shared<ChallengeState>();
        state->space = b->retain(space);
        state->failures = failures;
        state->failure = b->retain(failure_response);
        static_cast<void>(b->objc.host_state<ChallengeState>(object, [&] { return state; }));
        return object;
    }
    // Sends the challenge to the delegate (session-level for server trust when
    // implemented, else task-level) and waits. nullopt: no delegate method.
    std::optional<std::pair<std::int64_t, Address>> ask_challenge(const std::shared_ptr<SessionState>& session, Address session_object,
                                                                  Address task, Address challenge, bool connection_level,
                                                                  const std::shared_ptr<Transfer>& transfer) {
        const auto delegate = delegate_of(session);
        const bool session_level = connection_level && responds(delegate, "URLSession:didReceiveChallenge:completionHandler:");
        const bool task_level = responds(delegate, "URLSession:task:didReceiveChallenge:completionHandler:");
        if (!session_level && !task_level) return std::nullopt;
        auto decision = std::make_shared<Decision>();
        const auto block = decision_block(decision, Handler::value_and_object);
        b->retain(challenge);
        deliver(session, [this, delegate, session_level, session_object, task, challenge, block] {
            CallRegs registers;
            registers.x[2] = session_object;
            if (session_level) { registers.x[3] = challenge; registers.x[4] = block; }
            else { registers.x[3] = task; registers.x[4] = challenge; registers.x[5] = block; }
            static_cast<void>(b->objc.send(delegate, session_level ? "URLSession:didReceiveChallenge:completionHandler:"
                                                                   : "URLSession:task:didReceiveChallenge:completionHandler:", registers));
            b->release(challenge);
        });
        if (!await(decision, transfer)) return std::make_pair(std::int64_t{2}, Address{0});
        return std::make_pair(decision->value, decision->object);
    }

    // Server trust for one TLS connection of `task`.
    bool server_trust(const std::shared_ptr<SessionState>& session, Address session_object, Address task, const UrlParts& url,
                      const std::vector<security::CertificatePtr>& chain, const std::shared_ptr<Transfer>& transfer,
                      std::optional<TrustOutcome>& rejected) {
        const auto host = url.host_name();
        const auto leaf = chain[0]->sha256();
        {
            std::lock_guard lock(session->mutex);
            if (session->trusted.contains({host, leaf})) return true;
        }
        const auto trust = sec->make_trust(chain, {{TrustPolicy::Kind::ssl, true, host, 0}});
        struct Release { Bridge& b; Address object; ~Release() { b.release(object); } } release_trust{*b, trust};
        const auto space = make_space(host, url.effective_port(), "https", {}, "NSURLAuthenticationMethodServerTrust", trust, false);
        const auto challenge = make_challenge(space, 0, 0);
        b->release(space);
        const auto answer = ask_challenge(session, session_object, task, challenge, true, transfer);
        b->release(challenge);
        bool default_handling = !answer;
        if (answer) {
            const auto [disposition, credential] = *answer;
            b->release(credential);
            switch (disposition) {
            case 0:   // NSURLSessionAuthChallengeUseCredential
                if (credential) {
                    std::lock_guard lock(session->mutex);
                    session->trusted.insert({host, leaf});
                    return true;
                }
                default_handling = true;
                break;
            case 2: return false;   // cancel
            default: default_handling = true; break;   // default handling / reject protection space
            }
        }
        if (default_handling) {
            const auto outcome = sec->evaluate(trust);
            if (outcome.trusted) return true;
            rejected = outcome;
        }
        return false;
    }

    // ---- task completion ------------------------------------------------------------------------------------
    void finish(const std::shared_ptr<SessionState>& session, Address session_object, Address task, const std::shared_ptr<TaskState>& state,
                Address error, Bytes data, std::filesystem::path file) {
        {
            std::lock_guard lock(state->mutex);
            if (state->error) b->release(state->error);
            state->error = error;   // +1 moved in
        }
        state->status = static_cast<std::int64_t>(TaskStatus::completed);
        deliver(session, [this, session, session_object, task, state, error, data = std::move(data), file] {
            const auto delegate = delegate_of(session);
            Address completion, response;
            {
                std::lock_guard lock(state->mutex);
                completion = std::exchange(state->completion, 0);
                response = state->response;
            }
            const auto remove_file = [&] { std::error_code ignored; if (!file.empty()) std::filesystem::remove(file, ignored); };
            if (completion) {
                if (state->kind == TaskKind::download) {
                    const auto location = !error && !file.empty() ? b->cf.file_url(guest_path_string(file), false) : 0;
                    b->invoke_block(completion, {location, response, error});
                    b->release(location);
                } else {
                    const auto body = error ? 0 : b->data(data);
                    b->invoke_block(completion, {body, response, error});
                    b->release(body);
                }
                b->block_release(completion);
                remove_file();
            } else {
                if (state->kind == TaskKind::download && !error && responds(delegate, "URLSession:downloadTask:didFinishDownloadingToURL:")) {
                    const auto location = b->cf.file_url(guest_path_string(file), false);
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = location;
                    static_cast<void>(b->objc.send(delegate, "URLSession:downloadTask:didFinishDownloadingToURL:", registers));
                    b->release(location);
                }
                remove_file();
                if (responds(delegate, "URLSession:task:didCompleteWithError:")) {
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = error;
                    static_cast<void>(b->objc.send(delegate, "URLSession:task:didCompleteWithError:", registers));
                }
            }
            bool invalidate = false;
            {
                std::lock_guard lock(session->mutex);
                session->tasks.erase(task);
                invalidate = session->finishing && session->tasks.empty() && !session->invalidated;
            }
            b->release(task);
            if (invalidate) become_invalid(session, session_object);
        });
    }

    // Delivers URLSession:didBecomeInvalidWithError: and drops the delegate.
    // Runs on the delegate queue.
    void become_invalid(const std::shared_ptr<SessionState>& session, Address session_object) {
        Address delegate;
        bool self_retained;
        {
            std::lock_guard lock(session->mutex);
            if (session->invalidated) return;
            session->invalidated = true;
            delegate = std::exchange(session->delegate, 0);
            self_retained = std::exchange(session->self_retained, false);
        }
        if (responds(delegate, "URLSession:didBecomeInvalidWithError:")) {
            CallRegs registers;
            registers.x[2] = session_object;
            static_cast<void>(b->objc.send(delegate, "URLSession:didBecomeInvalidWithError:", registers));
        }
        b->release(delegate);
        if (self_retained) b->release(session_object);   // the reference the delegate cycle held
    }

    // ---- NSURLProtocol ----------------------------------------------------------------------------------------
    // The protocol class that takes the task's current request, or 0.
    Address protocol_for(const std::shared_ptr<SessionState>& session, Address task) {
        std::vector<Address> classes;
        if (session->shared) {
            std::lock_guard lock(protocols_mutex);
            classes.assign(registered_protocols.rbegin(), registered_protocols.rend());
        } else {
            Address list{};
            {
                std::lock_guard lock(session->mutex);
                const auto config = session->configuration ? b->objc.find_host_state<ConfigurationState>(session->configuration) : nullptr;
                if (config) {
                    std::lock_guard config_lock(config->properties.mutex);
                    if (const auto found = config->properties.objects.find("protocolClasses"); found != config->properties.objects.end()) list = found->second;
                }
            }
            if (list && b->is_array(list)) classes = b->cf.array_values(list);
        }
        for (const auto cls : classes) {
            CallRegs registers;
            registers.x[2] = task;
            if (b->objc.send(cls, "canInitWithTask:", registers).x0 & 0xff) return cls;
        }
        return 0;
    }
    // Posts a client call to the load's worker (dropped once the load is over).
    void post(const std::shared_ptr<ProtocolFeed>& feed, ProtocolFeed::Event event) {
        Address loop{};
        {
            std::lock_guard lock(feed->mutex);
            if (feed->closed) { b->release_all({event.object, event.extra}); return; }
            feed->events.push_back(std::move(event));
            loop = feed->run_loop;
        }
        feed->cv.notify_all();
        if (loop) static_cast<void>(b->call(core_foundation_library, "_CFRunLoopWakeUp", {loop}));
    }
    // The next client call: runs this thread's run loop (protocols schedule their work on it) until one arrives.
    // nullopt when the task was cancelled.
    std::optional<ProtocolFeed::Event> next_event(const std::shared_ptr<ProtocolFeed>& feed, const std::shared_ptr<Transfer>& transfer) {
        const auto run_in_mode = b->symbol(core_foundation_library, "_CFRunLoopRunInMode");
        const auto mode = b->constant(core_foundation_library, "_kCFRunLoopDefaultMode");
        for (;;) {
            {
                std::lock_guard lock(feed->mutex);
                if (!feed->events.empty()) {
                    auto event = std::move(feed->events.front());
                    feed->events.pop_front();
                    return event;
                }
            }
            { std::lock_guard lock(transfer->mutex); if (transfer->cancelled) return std::nullopt; }
            if (guest_worker_must_stop(b->process) || engine_stop_requested(b->process.calling_engine())) stop_now(b->process);
            CallRegs registers;
            registers.x[0] = mode;
            registers.set_d(0, 0.05);
            registers.x[1] = 1;   // return after a source is handled
            const auto result = EngineAdapter(b->process.calling_engine()).call_regs(run_in_mode, registers);
            if (static_cast<std::int32_t>(result.x0) == 1) {   // kCFRunLoopRunFinished: nothing to run, so wait here
                std::unique_lock lock(feed->mutex);
                feed->cv.wait_for(lock, std::chrono::milliseconds(20), [&] { return !feed->events.empty(); });
            }
        }
    }
    bool run_protocol(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session, Address protocol_class);

    // ---- the transfer ------------------------------------------------------------------------------------------
    // +1 NSURLErrorDomain error for the task's current URL.
    Address task_error(const std::shared_ptr<TaskState>& state, std::int64_t code, const std::string& description, Address trust = 0, Address underlying = 0) {
        Address url{};
        {
            std::lock_guard lock(state->mutex);
            if (state->current) url = b->retain(require<RequestState>(state->current, "NSURLRequest")->url);
        }
        const auto error = url_error(code, description, url, trust, underlying);
        b->release(url);
        return error;
    }
    // A body source: up to `size` bytes into `out`, 0 at the end; on failure it sets `error` (+1) and returns 0.
    using Reader = std::function<std::size_t(std::uint8_t* out, std::size_t size, Address& error)>;
    void respond(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session, Address response,
                 std::int64_t expected, const Reader& read, const std::function<void(const Bytes&)>& keep);
    void run(Address task);
    // ---- stream and WebSocket tasks -----------------------------------------------------------------------
    Address posix_error(std::int64_t code, const std::string& description) {   // +1
        return b->error("NSPOSIXErrorDomain", code, description);
    }
    // Runs `work` on the session's delegate queue with the block, then releases the block and `owned`.
    void complete_block(const std::shared_ptr<SessionState>& session, Address block, std::function<void(Address)> work, std::vector<Address> owned = {}) {
        if (!block) { b->release_all(owned); return; }
        deliver(session, [this, block, work = std::move(work), owned] {
            work(block);
            b->block_release(block);
            b->release_all(owned);
        });
    }
    // Ends a socket task once: closes the channel, answers every queued operation with `error` (or the end of the
    // stream), and completes the task with `error` (+1, moved in; 0 for a normal end).
    void end_socket_task(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session, Address error);
    void run_stream(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session);
    void stream_writer(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session);
    void run_web_socket(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session);
    void web_socket_writer(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session);
    // Connects (and for TLS, handshakes and checks the server trust). Null with the task ended on a failure.
    std::shared_ptr<Channel> open_channel(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session,
                                          const std::string& host, std::uint16_t port, bool tls);
    bool secure_channel(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session,
                        const std::shared_ptr<Channel>& channel, const std::string& host, std::uint16_t port);
    std::shared_ptr<HttpClient> client_for(const std::shared_ptr<SessionState>& session);
    std::string default_user_agent();
    Address create_task(Address session_object, TaskKind kind, Address request, Address completion, std::optional<Bytes> upload);
};

std::string Loading::default_user_agent() {
    {
        std::lock_guard lock(mutex);
        if (!user_agent.empty()) return user_agent;
    }
    // "<CFBundleName>/<CFBundleShortVersionString> CFNetwork/1494.0.7 Darwin/23.0.0" (macOS 14).
    std::string name = "Alchemy", version;
    if (const auto bundle_class = b->objc.find_class("NSBundle")) {
        if (const auto bundle = b->objc.send(bundle_class, "mainBundle").x0) {
            const auto value = [&](std::string_view key) -> std::optional<std::string> {
                const auto key_object = b->string(key);
                CallRegs registers;
                registers.x[2] = key_object;
                const auto result = b->objc.send(bundle, "objectForInfoDictionaryKey:", registers).x0;
                b->release(key_object);
                return b->maybe_text(result);
            };
            if (const auto bundle_name = value("CFBundleName")) name = *bundle_name;
            if (const auto bundle_version = value("CFBundleShortVersionString")) version = *bundle_version;
        }
    }
    std::string agent = name;
    std::replace(agent.begin(), agent.end(), ' ', '-');
    if (!version.empty()) agent += "/" + version;
    agent += " CFNetwork/1494.0.7 Darwin/23.0.0";
    std::lock_guard lock(mutex);
    user_agent = agent;
    return agent;
}

std::shared_ptr<HttpClient> Loading::client_for(const std::shared_ptr<SessionState>& session) {
    {
        std::lock_guard lock(session->mutex);
        if (session->client) return session->client;
    }
    const auto agent = default_user_agent();
    std::shared_ptr<HttpClient> client;
    std::optional<ProxyConfiguration> proxy;
    { std::lock_guard lock(session->mutex); proxy = session->proxy; }
    if (proxy) client = HttpClient::create(agent, *proxy);
    else if (session->ephemeral) client = HttpClient::create(agent, system_proxy());
    else {
        std::lock_guard lock(mutex);
        if (!default_client) default_client = HttpClient::create(agent, system_proxy());
        client = default_client;
    }
    std::lock_guard lock(session->mutex);
    if (!session->client) session->client = client;
    return session->client;
}

Address Loading::create_task(Address session_object, TaskKind kind, Address request, Address completion, std::optional<Bytes> upload) {
    const auto session = require<SessionState>(session_object, "NSURLSession");
    {
        std::lock_guard lock(session->mutex);
        if (session->invalidated || session->finishing) security::fail("task created on an invalidated NSURLSession");
        if (session->background && completion)
            security::fail("NSGenericException: Completion handler blocks are not supported in background sessions. Use a delegate instead.");
    }
    if (kind != TaskKind::stream && (!request || !b->objc.find_host_state<RequestState>(request))) security::fail("NSURLSession task without an NSURLRequest");
    const auto cls = kind == TaskKind::download ? download_task_class : kind == TaskKind::upload ? upload_task_class
        : kind == TaskKind::stream ? stream_task_class : kind == TaskKind::web_socket ? web_socket_task_class : data_task_class;
    const auto task = b->objc.allocate(cls);
    auto state = std::make_shared<TaskState>();
    state->session_state = session;
    state->session = b->retain(session_object);
    state->kind = kind;
    state->original = request ? copy_request(request, request_class) : 0;
    state->current = b->retain(state->original);
    if (kind == TaskKind::stream || kind == TaskKind::web_socket) state->socket = std::make_shared<SocketTask>();
    state->completion = b->block_copy(completion);
    state->upload = std::move(upload);
    if (state->upload) state->expected_send = static_cast<std::int64_t>(state->upload->size());
    {
        std::lock_guard lock(session->mutex);
        state->identifier = session->next_identifier++;
    }
    static_cast<void>(b->objc.host_state<TaskState>(task, [&] { return state; }));
    return task;
}

void Loading::run(Address task) {
    const auto state = require<TaskState>(task, "NSURLSessionTask");
    const auto session = state->session_state.lock();
    if (!session) security::fail("NSURLSessionTask outlived its session");
    const auto session_object = state->session;
    const auto transfer = state->transfer;
    const auto fail_task = [&](std::int64_t code, const std::string& description, Address trust = 0, Address underlying = 0) {
        finish(session, session_object, task, state, task_error(state, code, description, trust, underlying), {}, {});
    };

    if (state->kind == TaskKind::stream) { run_stream(task, state, session); return; }
    if (state->kind == TaskKind::web_socket) { run_web_socket(task, state, session); return; }

    // Custom NSURLProtocol classes first, for any scheme; a protocol's redirect is loaded the same way.
    for (int hops = 0;; ++hops) {
        const auto protocol_class = protocol_for(session, task);
        if (!protocol_class) break;
        if (hops > 16) { fail_task(url_error::too_many_redirects, "too many redirects"); return; }
        if (!run_protocol(task, state, session, protocol_class)) return;
    }

    // Snapshot of the current request.
    Address current;
    { std::lock_guard lock(state->mutex); current = b->retain(state->current); }
    struct Holder { Bridge& b; Address& object; ~Holder() { b.release(object); } } hold_current{*b, current};
    HttpRequest request;
    std::shared_ptr<CookieJar> jar;
    Address body_stream{};
    {
        const auto source = require<RequestState>(current, "NSURLRequest");
        std::lock_guard lock(source->mutex);
        const auto parts = source->url ? urls->parts(source->url) : std::nullopt;
        if (!parts) { fail_task(url_error::bad_url, "unsupported URL"); return; }
        request.url = *parts;
        request.method = source->method;
        std::lock_guard session_lock(session->mutex);
        request.headers = session->additional;
        for (const auto& [name, value] : source->headers) set_header(request.headers, name, value, false);
        request.body = source->body.value_or(Bytes{});
        body_stream = b->retain(source->body_stream);
        request.timeout = source->timeout == 60 ? session->request_timeout : source->timeout;
        request.cookies = source->cookies && session->cookies && cookie_policy != 1;   // NSHTTPCookieAcceptPolicyNever
        if (!session->cookie_jar) session->cookie_jar = session->ephemeral ? std::make_shared<CookieJar>() : shared_cookie_jar();
        jar = session->cookie_jar;
    }
    // The request's own Cookie header wins; otherwise the jar's cookies for each hop's URL.
    const bool own_cookie_header = header_value(request.headers, "Cookie").has_value();
    if (body_stream) {
        // HTTPBodyStream: read to the end (on this worker) and send as the body.
        const auto drained = drain(body_stream);
        b->release(body_stream);
        if (!drained) { fail_task(url_error::request_body_stream_exhausted, "the HTTPBodyStream could not be read"); return; }
        request.body = *drained;
    }
    if (state->upload) request.body = *state->upload;
    if (request.url.scheme != "http" && request.url.scheme != "https") { fail_task(url_error::unsupported_url, "unsupported URL"); return; }
    if (request.url.host.empty()) { fail_task(url_error::bad_url, "unsupported URL"); return; }
    if (!header_value(request.headers, "Accept")) request.headers.emplace_back("Accept", "*/*");
    if (!header_value(request.headers, "Accept-Language")) request.headers.emplace_back("Accept-Language", "en-US,en;q=0.9");

    // The URL cache, for GET data tasks: by the request's cache policy, else the configuration's.
    const auto [cache, configured_policy] = cache_for(session);
    std::uint64_t policy;
    {
        const auto source = require<RequestState>(current, "NSURLRequest");
        std::lock_guard lock(source->mutex);
        policy = source->cache_policy ? source->cache_policy : configured_policy;
    }
    const bool cache_request = cache && state->kind == TaskKind::data && request.method == "GET" && !directive(request.headers, "no-store");
    Address cached{};   // +1 NSCachedURLResponse
    Holder hold_cached{*b, cached};
    // NSURLRequestReloadIgnoringLocalCacheData (1) and ReloadIgnoringLocalAndRemoteCacheData (4) skip the lookup.
    if (cache_request && policy != 1 && policy != 4) {
        CallRegs registers;
        registers.x[2] = current;
        cached = b->retain(b->objc.send(cache, "cachedResponseForRequest:", registers).x0);
    }
    if (policy == 3 && !cached) { fail_task(url_error::resource_unavailable, "the resource is not in the URL cache"); return; }   // ReturnCacheDataDontLoad
    bool from_cache = false, conditional = false;
    if (cached) {
        // ReturnCacheDataElseLoad (2) and DontLoad (3) take any cached response; the protocol policy (0) a fresh one;
        // otherwise (0 stale, 5 ReloadRevalidatingCacheData) the server revalidates it.
        if (policy == 2 || policy == 3 || (policy == 0 && fresh(cached))) from_cache = true;
        else conditional = add_validators(cached, request.headers);
    }

    const auto client = client_for(session);
    std::optional<TrustOutcome> rejected;
    std::vector<security::CertificatePtr> rejected_chain;
    int redirects = 0, auth_attempts = 0;
    std::shared_ptr<HttpExchange> exchange;
    HttpResponseHead head;
    while (!from_cache) {
        rejected.reset();
        if (request.cookies && !own_cookie_header) {
            std::erase_if(request.headers, [](const auto& header) { return security::iequals(header.first, "Cookie"); });
            if (const auto cookie = jar->request_header(request.url.scheme, request.url.host_name(), request.url.path.empty() ? "/" : request.url.path, unix_now()))
                request.headers.emplace_back("Cookie", *cookie);
        }
        exchange = std::make_shared<HttpExchange>(client, request, [&, url = request.url](const std::vector<security::CertificatePtr>& chain) {
            rejected_chain = chain;
            return server_trust(session, session_object, task, url, chain, transfer, rejected);
        });
        {
            std::lock_guard lock(transfer->mutex);
            if (transfer->cancelled) { fail_task(url_error::cancelled, "cancelled"); return; }
            transfer->exchange = exchange;
        }
        auto result = exchange->send();
        // Authentication challenges re-send on the same exchange.
        while (std::holds_alternative<HttpResponseHead>(result)) {
            const auto& response = std::get<HttpResponseHead>(result);
            if ((response.status != 401 && response.status != 407) || auth_attempts >= 5) break;
            const auto challenge = exchange->challenge(response.status);
            if (!challenge || challenge->schemes.empty()) break;
            std::optional<std::pair<std::string, std::string>> credentials;
            if (challenge->target == AuthTarget::server && request.url.user && auth_attempts == 0)
                credentials = std::make_pair(percent_decode(*request.url.user), percent_decode(request.url.password.value_or("")));
            if (!credentials) {
                const auto scheme = challenge->schemes[0];
                using Scheme = host::http::Scheme;
                const char* method = scheme == Scheme::basic ? "NSURLAuthenticationMethodHTTPBasic"
                    : scheme == Scheme::digest ? "NSURLAuthenticationMethodHTTPDigest"
                    : scheme == Scheme::ntlm ? "NSURLAuthenticationMethodNTLM" : "NSURLAuthenticationMethodNegotiate";
                Address url;
                { std::lock_guard lock(state->mutex); url = b->retain(require<RequestState>(current, "NSURLRequest")->url); }
                const auto failure = make_response(url, &response, {}, -1, {});
                b->release(url);
                const auto space = make_space(request.url.host_name(), request.url.effective_port(), request.url.scheme, challenge->realm,
                                              method, 0, challenge->target == AuthTarget::proxy);
                const auto object = make_challenge(space, auth_attempts, failure);
                b->release(failure);
                struct Release { Bridge& b; Address object; ~Release() { b.release(object); } } keep_space{*b, space};
                const auto answer = ask_challenge(session, session_object, task, object, false, transfer);
                b->release(object);
                const auto [storage_object, storage] = storage_for(session);
                // No answer, or NSURLSessionAuthChallengePerformDefaultHandling: the space's default credential, once.
                if (!answer || answer->first == 1) {
                    if (answer) b->release(answer->second);
                    if (auth_attempts == 0) credentials = default_credential(storage, space);
                    if (!credentials) break;
                } else {
                    const auto [disposition, credential] = *answer;
                    struct Drop { Bridge& b; Address object; ~Drop() { b.release(object); } } drop{*b, credential};
                    if (disposition == 2) { fail_task(url_error::cancelled, "cancelled"); return; }
                    if (disposition != 0 || !credential) break;
                    const auto value = b->objc.find_host_state<CredentialState>(credential);
                    if (!value || !value->has_password) break;
                    credentials = std::make_pair(value->user, value->password);
                    // Session, permanent and synchronizable persistence keep the credential as the space's default.
                    if (value->persistence != 0) store_credential(storage, storage_object, credential, space, true);
                }
            }
            ++auth_attempts;
            if (!exchange->set_credentials(challenge->target, challenge->schemes[0], credentials->first, credentials->second)) break;
            result = exchange->send();
        }
        if (std::holds_alternative<HttpFailure>(result)) {
            const auto failure = std::get<HttpFailure>(result);
            if (failure.trust && rejected) {
                const auto trust = sec->make_trust(rejected_chain, {{TrustPolicy::Kind::ssl, true, request.url.host_name(), 0}});
                const auto underlying = b->os_status_error(rejected->status, rejected->description);
                fail_task(failure.code, failure.description, trust, underlying);
                b->release_all({trust, underlying});
            } else {
                fail_task(failure.code, failure.description);
            }
            return;
        }
        head = std::get<HttpResponseHead>(result);
        state->sent = static_cast<std::int64_t>(exchange->bytes_sent());
        if (conditional && head.status == 304) { from_cache = true; break; }   // not modified: the cached response
        // Set-Cookie into the jar (every hop, as Foundation stores them during redirects).
        if (request.cookies) {
            std::vector<std::string> set_cookies;
            for (const auto& [name, value] : head.headers) if (security::iequals(name, "Set-Cookie")) set_cookies.push_back(value);
            if (!set_cookies.empty())
                jar->store_response(set_cookies, request.url.host_name(), request.url.path.empty() ? "/" : request.url.path, unix_now());
        }
        // Redirects.
        const auto location = header_value(head.headers, "Location");
        if (location && (head.status == 301 || head.status == 302 || head.status == 303 || head.status == 307 || head.status == 308)) {
            if (++redirects > 16) { fail_task(url_error::too_many_redirects, "too many HTTP redirects"); return; }
            const auto target = resolve_url(request.url, *location);
            if (!target) break;
            HttpRequest next = request;
            next.url = *target;
            if (conditional) {   // the validators were for the cached response of the first URL
                std::erase_if(next.headers, [](const auto& header) {
                    return security::iequals(header.first, "If-None-Match") || security::iequals(header.first, "If-Modified-Since");
                });
                conditional = false;
            }
            next.url.fragment.reset();
            if (head.status == 303 || ((head.status == 301 || head.status == 302) && request.method == "POST")) {
                if (next.method != "HEAD") next.method = "GET";
                next.body.clear();
                std::erase_if(next.headers, [](const auto& header) {
                    return security::iequals(header.first, "Content-Type") || security::iequals(header.first, "Content-Length");
                });
            }
            // The new NSURLRequest (a copy of the current one with the new URL / method).
            const auto new_url = urls->make(next.url);
            const auto proposed = copy_request(current, mutable_request_class);
            {
                const auto value = require<RequestState>(proposed, "NSURLRequest");
                std::lock_guard lock(value->mutex);
                b->release(std::exchange(value->url, new_url));
                value->method = next.method;
                if (next.body.empty()) value->body.reset();
            }
            const auto delegate = delegate_of(session);
            Address follow = proposed;
            if (!state->completion && responds(delegate, "URLSession:task:willPerformHTTPRedirection:newRequest:completionHandler:")) {
                std::string mime, encoding;
                content_type(head.headers, mime, encoding);
                Address url;
                { std::lock_guard lock(state->mutex); url = b->retain(require<RequestState>(current, "NSURLRequest")->url); }
                const auto redirect_response = make_response(url, &head, mime, -1, encoding);
                b->release(url);
                auto decision = std::make_shared<Decision>();
                const auto block = decision_block(decision, Handler::object);
                deliver(session, [this, delegate, session_object, task, redirect_response, proposed, block] {
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = redirect_response;
                    registers.x[5] = proposed; registers.x[6] = block;
                    static_cast<void>(b->objc.send(delegate, "URLSession:task:willPerformHTTPRedirection:newRequest:completionHandler:", registers));
                    b->release(redirect_response);
                });
                if (!await(decision, transfer)) { b->release(proposed); fail_task(url_error::cancelled, "cancelled"); return; }
                follow = decision->object;   // +1 or 0
                b->release(proposed);
                if (follow) {
                    const auto value = b->objc.find_host_state<RequestState>(follow);
                    const auto parts = value && value->url ? urls->parts(value->url) : std::nullopt;
                    if (!parts) { b->release(follow); fail_task(url_error::bad_url, "unsupported URL"); return; }
                    std::lock_guard lock(value->mutex);
                    next.url = *parts;
                    next.method = value->method;
                    next.body = value->body.value_or(Bytes{});
                }
            }
            if (follow) {
                {
                    std::lock_guard lock(state->mutex);
                    b->release(std::exchange(state->current, follow));
                }
                b->release(std::exchange(current, b->retain(follow)));
                request = std::move(next);
                continue;
            }
        }
        break;
    }

    // The response: the cached one, or the exchange's.
    Address response{};
    std::int64_t expected = -1;
    std::optional<Bytes> cached_body;
    if (from_cache) {
        response = b->retain(b->objc.send(cached, "response").x0);
        cached_body = b->bytes(b->objc.send(cached, "data").x0);
        expected = static_cast<std::int64_t>(cached_body->size());
    } else {
        std::string mime, encoding;
        content_type(head.headers, mime, encoding);
        if (const auto length = header_value(head.headers, "Content-Length"); length && !header_value(head.headers, "Content-Encoding")) {
            try { expected = std::stoll(*length); } catch (...) {}
        }
        if (mime.empty()) mime = "application/octet-stream";
        Address response_url;
        { std::lock_guard lock(state->mutex); response_url = b->retain(require<RequestState>(state->current, "NSURLRequest")->url); }
        response = make_response(response_url, &head, mime, expected, encoding);
        b->release(response_url);
    }
    const bool store = !from_cache && cache_request && cacheable(head);
    std::size_t served = 0;   // of cached_body
    const Reader read = [&](std::uint8_t* out, std::size_t size, Address& error) -> std::size_t {
        if (cached_body) {
            const auto count = std::min(size, cached_body->size() - served);
            std::copy_n(cached_body->begin() + static_cast<std::ptrdiff_t>(served), count, out);
            served += count;
            return count;
        }
        std::optional<HttpFailure> failure;
        const auto count = exchange->read(out, size, failure);
        if (failure) error = task_error(state, failure->code, failure->description);
        return failure ? 0 : count;
    };
    const Address cache_object = cache;
    std::function<void(const Bytes&)> keep;
    if (store) keep = [&, cache_object](const Bytes& data) { store_in_cache(session, session_object, task, state, cache_object, current, response, data); };
    respond(task, state, session, response, expected, read, keep);
}

// Hands `response` (+1) to the task and delivers it and the body `read` yields to the delegate or the completion
// handler, then completes the task. `keep` (when set) receives the whole body, for the URL cache, before the completion.
void Loading::respond(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session, Address response,
                      std::int64_t expected, const Reader& read, const std::function<void(const Bytes&)>& keep) {
    const auto session_object = state->session;
    const auto transfer = state->transfer;
    const auto fail_task = [&](std::int64_t code, const std::string& description) {
        finish(session, session_object, task, state, task_error(state, code, description), {}, {});
    };
    Bytes kept;   // the body for the cache
    {
        std::lock_guard lock(state->mutex);
        b->release(std::exchange(state->response, response));
    }
    state->expected_receive = expected;
    const auto delegate = delegate_of(session);
    if (state->kind != TaskKind::download && !state->completion && responds(delegate, "URLSession:dataTask:didReceiveResponse:completionHandler:")) {
        auto decision = std::make_shared<Decision>();
        const auto block = decision_block(decision, Handler::value);
        b->retain(response);
        deliver(session, [this, delegate, session_object, task, response, block] {
            CallRegs registers;
            registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = response; registers.x[5] = block;
            static_cast<void>(b->objc.send(delegate, "URLSession:dataTask:didReceiveResponse:completionHandler:", registers));
            b->release(response);
        });
        if (!await(decision, transfer)) { fail_task(url_error::cancelled, "cancelled"); return; }
        b->release(decision->object);
        if (decision->value == 0) { fail_task(url_error::cancelled, "cancelled"); return; }   // NSURLSessionResponseCancel
        if (decision->value != 1) {
            fail_task(url_error::unknown, "unsupported NSURLSessionResponseDisposition " + std::to_string(decision->value) +
                      " (only allow and cancel are provided)");
            return;
        }
    }
    if (state->upload && responds(delegate, "URLSession:task:didSendBodyData:totalBytesSent:totalBytesExpectedToSend:") && !state->completion) {
        const auto total = state->sent.load();
        deliver(session, [this, delegate, session_object, task, total] {
            CallRegs registers;
            registers.x[2] = session_object; registers.x[3] = task;
            registers.x[4] = static_cast<Address>(total); registers.x[5] = static_cast<Address>(total); registers.x[6] = static_cast<Address>(total);
            static_cast<void>(b->objc.send(delegate, "URLSession:task:didSendBodyData:totalBytesSent:totalBytesExpectedToSend:", registers));
        });
    }

    // The body.
    Bytes body;
    std::filesystem::path file;
    std::ofstream output;
    if (state->kind == TaskKind::download) {
        const auto name = host::files::create_temporary("CFN");
        if (!name) { fail_task(url_error::cannot_create_file, "cannot create the download file"); return; }
        file = utf8_path(*name);
        output.open(file, std::ios::binary | std::ios::trunc);
        if (!output) { fail_task(url_error::cannot_create_file, "cannot create the download file"); return; }
    }
    const bool stream_data = state->kind != TaskKind::download && !state->completion &&
        responds(delegate, "URLSession:dataTask:didReceiveData:");
    const bool progress = state->kind == TaskKind::download && !state->completion &&
        responds(delegate, "URLSession:downloadTask:didWriteData:totalBytesWritten:totalBytesExpectedToWrite:");
    std::vector<std::uint8_t> buffer(64 * 1024);
    for (;;) {
        {
            std::unique_lock lock(transfer->mutex);
            wait(lock, transfer->cv, [&] { return !transfer->suspended || transfer->cancelled; }, nullptr);
            if (transfer->cancelled) {
                lock.unlock();
                output.close();
                std::error_code ignored;
                if (!file.empty()) std::filesystem::remove(file, ignored);
                fail_task(url_error::cancelled, "cancelled");
                return;
            }
        }
        Address error{};
        const auto count = read(buffer.data(), buffer.size(), error);
        if (error) {
            output.close();
            std::error_code ignored;
            if (!file.empty()) std::filesystem::remove(file, ignored);
            finish(session, session_object, task, state, error, {}, {});
            return;
        }
        if (count == 0) break;
        state->received += static_cast<std::int64_t>(count);
        if (keep) kept.insert(kept.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(count));
        if (state->kind == TaskKind::download) {
            output.write(reinterpret_cast<const char*>(buffer.data()), static_cast<std::streamsize>(count));
            if (!output) { fail_task(url_error::cannot_write_file, "cannot write the download file"); return; }
            if (progress) {
                const auto written = static_cast<Address>(state->received.load()), expected_total = static_cast<Address>(state->expected_receive.load());
                deliver(session, [this, delegate, session_object, task, count, written, expected_total] {
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = count;
                    registers.x[5] = written; registers.x[6] = expected_total;
                    static_cast<void>(b->objc.send(delegate, "URLSession:downloadTask:didWriteData:totalBytesWritten:totalBytesExpectedToWrite:", registers));
                });
            }
        } else if (stream_data) {
            Bytes chunk(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(count));
            deliver(session, [this, delegate, session_object, task, chunk = std::move(chunk)] {
                const auto data = b->data(chunk);
                CallRegs registers;
                registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = data;
                static_cast<void>(b->objc.send(delegate, "URLSession:dataTask:didReceiveData:", registers));
                b->release(data);
            });
        } else {
            body.insert(body.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(count));
        }
    }
    output.close();
    {
        std::lock_guard lock(transfer->mutex);
        transfer->exchange.reset();
    }
    if (keep) keep(kept);
    finish(session, session_object, task, state, 0, std::move(body), file);
}

// ---- stream and WebSocket tasks ------------------------------------------------------------------------------

void Loading::end_socket_task(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session, Address error) {
    const auto socket = state->socket;
    std::deque<SocketTask::Read> reads;
    std::deque<SocketTask::Write> writes;
    std::deque<SocketTask::Outgoing> outgoing;
    std::deque<Address> receivers, pongs;
    {
        std::lock_guard lock(socket->mutex);
        if (socket->done) { b->release(error); return; }
        socket->done = true;
        reads.swap(socket->reads);
        writes.swap(socket->writes);
        outgoing.swap(socket->outgoing);
        receivers.swap(socket->receivers);
        pongs.swap(socket->pong_handlers);
    }
    socket->cv.notify_all();
    std::shared_ptr<Channel> channel;
    { std::lock_guard lock(state->transfer->mutex); channel = state->transfer->channel; }
    if (channel) channel->close();
    // Queued operations: the error, or (no error) the end of the stream / not connected.
    const auto operation_error = [&] { return error ? b->retain(error) : posix_error(57, "Socket is not connected"); };
    for (const auto& read : reads) {
        const auto value = error ? b->retain(error) : 0;
        complete_block(session, read.block, [this, value](Address block) { static_cast<void>(b->invoke_block(block, {0, 1, value})); }, {value});
    }
    for (const auto& write : writes) {
        const auto value = operation_error();
        complete_block(session, write.block, [this, value](Address block) { static_cast<void>(b->invoke_block(block, {value})); }, {value});
    }
    for (const auto& message : outgoing) {
        const auto value = operation_error();
        complete_block(session, message.block, [this, value](Address block) { static_cast<void>(b->invoke_block(block, {value})); }, {value});
    }
    for (const auto handler : receivers) {
        const auto value = operation_error();
        complete_block(session, handler, [this, value](Address block) { static_cast<void>(b->invoke_block(block, {0, value})); }, {value});
    }
    for (const auto handler : pongs) {
        const auto value = operation_error();
        complete_block(session, handler, [this, value](Address block) { static_cast<void>(b->invoke_block(block, {value})); }, {value});
    }
    finish(session, state->session, task, state, error, {}, {});
}

std::shared_ptr<Channel> Loading::open_channel(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session,
                                               const std::string& host, std::uint16_t port, bool tls) {
    auto channel = std::make_shared<Channel>(b);
    {
        std::lock_guard lock(state->transfer->mutex);
        if (state->transfer->cancelled) { end_socket_task(task, state, session, task_error(state, url_error::cancelled, "cancelled")); return nullptr; }
        state->transfer->channel = channel;
    }
    const auto code = channel->connect(host, port);
    if (code != 0) {
        bool cancelled;
        { std::lock_guard lock(state->transfer->mutex); cancelled = state->transfer->cancelled; }
        end_socket_task(task, state, session, cancelled ? task_error(state, url_error::cancelled, "cancelled")
                                                        : task_error(state, code == 65 || code == 8 ? url_error::cannot_find_host : url_error::cannot_connect,
                                                                     "Could not connect to the server.", 0, posix_error(code, "connect failed")));
        return nullptr;
    }
    if (tls && !secure_channel(task, state, session, channel, host, port)) return nullptr;
    return channel;
}

bool Loading::secure_channel(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session,
                             const std::shared_ptr<Channel>& channel, const std::string& host, std::uint16_t port) {
    std::string failure;
    if (!channel->start_tls(host, failure)) {
        end_socket_task(task, state, session, task_error(state, url_error::secure_connection_failed, "An SSL error has occurred: " + failure));
        return false;
    }
    UrlParts url;
    url.scheme = "https";
    url.has_authority = true;
    url.host = host;
    url.port = port;
    const auto chain = channel->peer_certificates();
    std::optional<TrustOutcome> rejected;
    if (chain.empty() || !server_trust(session, state->session, task, url, chain, state->transfer, rejected)) {
        const auto trust = chain.empty() ? 0 : sec->make_trust(chain, {{TrustPolicy::Kind::ssl, true, host, 0}});
        const auto underlying = rejected ? b->os_status_error(rejected->status, rejected->description) : 0;
        end_socket_task(task, state, session, task_error(state, url_error::certificate_untrusted,
                                                          "The certificate for this server is invalid.", trust, underlying));
        b->release_all({trust, underlying});
        return false;
    }
    return true;
}

void Loading::run_stream(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session) {
    const auto socket = state->socket;
    std::string host;
    std::uint16_t port;
    bool secure_first;
    { std::lock_guard lock(socket->mutex); host = socket->host; port = socket->port; secure_first = socket->secure_first; }
    const auto channel = open_channel(task, state, session, host, port, secure_first);
    if (!channel) return;
    { std::lock_guard lock(socket->mutex); socket->open = true; }
    socket->cv.notify_all();
    b->retain(task);
    b->dispatch_async(b->call(security::libsystem_library, "_dispatch_get_global_queue", {0, 0}), [this, task, state, session] {
        stream_writer(task, state, session);
        b->release(task);
    });
    // The reader: queued reads in order.
    const auto delegate = delegate_of(session);
    bool told_closed = false;
    for (;;) {
        SocketTask::Read read;
        {
            std::unique_lock lock(socket->mutex);
            if (!wait(lock, socket->cv, [&] { return socket->done || (!socket->reads.empty() && !socket->securing); }, state->transfer)) {
                lock.unlock();
                end_socket_task(task, state, session, task_error(state, url_error::cancelled, "cancelled"));
                return;
            }
            if (socket->done) return;
            read = socket->reads.front();
            socket->reads.pop_front();
            socket->reading = true;
        }
        Bytes data;
        Address error{};
        bool at_end = false, fatal = false;
        {
            std::lock_guard lock(socket->mutex);
            const auto take = std::min<std::size_t>(socket->unread.size(), read.maximum);
            data.assign(socket->unread.begin(), socket->unread.begin() + static_cast<std::ptrdiff_t>(take));
            socket->unread.erase(socket->unread.begin(), socket->unread.begin() + static_cast<std::ptrdiff_t>(take));
            at_end = socket->eof || socket->read_closed;
        }
        std::vector<std::uint8_t> buffer(64 * 1024);
        while (!at_end && (data.size() < std::max<std::uint64_t>(read.minimum, 1)) && data.size() < read.maximum) {
            const auto got = channel->read(buffer.data(), buffer.size(), read.timeout);
            if (got == -2) { error = task_error(state, url_error::timed_out, "The request timed out."); break; }
            if (got < 0) {
                bool cancelled;
                { std::lock_guard lock(state->transfer->mutex); cancelled = state->transfer->cancelled; }
                error = cancelled ? task_error(state, url_error::cancelled, "cancelled")
                                  : task_error(state, url_error::connection_lost, "The network connection was lost.");
                at_end = fatal = true;
                break;
            }
            if (got == 0) { at_end = true; break; }
            const auto room = static_cast<std::size_t>(read.maximum - data.size());
            const auto keep = std::min<std::size_t>(room, static_cast<std::size_t>(got));
            data.insert(data.end(), buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(keep));
            if (keep < static_cast<std::size_t>(got)) {
                std::lock_guard lock(socket->mutex);
                socket->unread.insert(socket->unread.end(), buffer.begin() + static_cast<std::ptrdiff_t>(keep), buffer.begin() + got);
            }
        }
        bool closed_both;
        {
            std::lock_guard lock(socket->mutex);
            socket->reading = false;
            if (at_end && !error) socket->eof = true;
            closed_both = socket->eof && socket->write_closed && socket->writes.empty();
        }
        socket->cv.notify_all();
        const auto data_object = data.empty() ? 0 : b->data(data);
        const bool end = at_end && data.empty();
        const auto task_failure = fatal ? b->retain(error) : 0;   // before the delivery releases `error`
        complete_block(session, read.block, [this, data_object, end, error](Address block) {
            static_cast<void>(b->invoke_block(block, {data_object, Address{end ? 1u : 0u}, error}));
        }, {data_object, error});
        if (at_end && !told_closed && !error) {
            told_closed = true;
            if (responds(delegate, "URLSession:readClosedForStreamTask:")) {
                const auto session_object = state->session;
                b->retain(task);
                deliver(session, [this, delegate, session_object, task] {
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task;
                    static_cast<void>(b->objc.send(delegate, "URLSession:readClosedForStreamTask:", registers));
                    b->release(task);
                });
            }
        }
        if (task_failure) { end_socket_task(task, state, session, task_failure); return; }
        if (closed_both) { end_socket_task(task, state, session, 0); return; }
    }
}

void Loading::stream_writer(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session) {
    const auto socket = state->socket;
    std::shared_ptr<Channel> channel;
    { std::lock_guard lock(state->transfer->mutex); channel = state->transfer->channel; }
    const auto delegate = delegate_of(session);
    for (;;) {
        SocketTask::Write write;
        {
            std::unique_lock lock(socket->mutex);
            if (!wait(lock, socket->cv, [&] { return socket->done || !socket->writes.empty(); }, state->transfer)) return;   // the reader ends it
            if (socket->done) return;
            write = std::move(socket->writes.front());
            socket->writes.pop_front();
        }
        using Kind = SocketTask::Write::Kind;
        if (write.kind == Kind::secure) {
            // After the reads queued before it: no read may run during the handshake.
            {
                std::unique_lock lock(socket->mutex);
                socket->securing = true;
                if (!wait(lock, socket->cv, [&] { return socket->done || (socket->reads.empty() && !socket->reading); }, state->transfer)) return;
                if (socket->done) return;
            }
            std::string host;
            std::uint16_t port;
            { std::lock_guard lock(socket->mutex); host = socket->host; port = socket->port; }
            if (!secure_channel(task, state, session, channel, host, port)) return;
            { std::lock_guard lock(socket->mutex); socket->securing = false; }
            socket->cv.notify_all();
            continue;
        }
        if (write.kind == Kind::close_write) {
            channel->shutdown_write();
            bool closed_both;
            {
                std::lock_guard lock(socket->mutex);
                socket->write_closed = true;
                closed_both = socket->eof && socket->writes.empty();
            }
            socket->cv.notify_all();
            if (responds(delegate, "URLSession:writeClosedForStreamTask:")) {
                const auto session_object = state->session;
                b->retain(task);
                deliver(session, [this, delegate, session_object, task] {
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task;
                    static_cast<void>(b->objc.send(delegate, "URLSession:writeClosedForStreamTask:", registers));
                    b->release(task);
                });
            }
            if (closed_both) { end_socket_task(task, state, session, 0); return; }
            continue;
        }
        const bool sent = channel->write(write.data.data(), write.data.size());
        if (sent) state->sent += static_cast<std::int64_t>(write.data.size());
        const auto error = sent ? 0 : task_error(state, url_error::connection_lost, "The network connection was lost.");
        complete_block(session, write.block, [this, error](Address block) { static_cast<void>(b->invoke_block(block, {error})); }, {error});
        if (!sent) { channel->close(); return; }   // the reader sees the closed channel and ends the task
    }
}

void Loading::run_web_socket(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session) {
    const auto socket = state->socket;
    const auto session_object = state->session;
    // The URL and the opening handshake request.
    UrlParts url;
    Headers headers;
    double timeout;
    {
        const auto request = require<RequestState>(state->current, "NSURLRequest");
        std::lock_guard lock(request->mutex);
        const auto parts = request->url ? urls->parts(request->url) : std::nullopt;
        if (!parts) { end_socket_task(task, state, session, task_error(state, url_error::bad_url, "unsupported URL")); return; }
        url = *parts;
        std::lock_guard session_lock(session->mutex);
        headers = session->additional;
        for (const auto& [name, value] : request->headers) set_header(headers, name, value, false);
        timeout = request->timeout == 60 ? session->request_timeout : request->timeout;
    }
    const bool tls = url.scheme == "wss" || url.scheme == "https";
    if (!tls && url.scheme != "ws" && url.scheme != "http") {
        end_socket_task(task, state, session, task_error(state, url_error::unsupported_url, "unsupported URL"));
        return;
    }
    const auto port = static_cast<std::uint16_t>(url.port.value_or(tls ? 443 : 80));
    const auto host = url.host_name();
    const auto channel = open_channel(task, state, session, host, port, tls);
    if (!channel) return;

    std::array<std::byte, 16> nonce{};
    if (!host::crypto::random(nonce)) {
        end_socket_task(task, state, session, task_error(state, url_error::unknown, "no random numbers for the WebSocket key"));
        return;
    }
    const auto key = security::base64_encode(std::span(reinterpret_cast<const std::uint8_t*>(nonce.data()), nonce.size()));
    std::string handshake = "GET " + url.path_and_query() + " HTTP/1.1\r\nHost: " + url.host +
        (url.port ? ":" + std::to_string(*url.port) : std::string{}) +
        "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + key + "\r\nSec-WebSocket-Version: 13\r\n";
    std::vector<std::string> protocols;
    { std::lock_guard lock(socket->mutex); protocols = socket->protocols; }
    if (!protocols.empty()) {
        std::string list;
        for (const auto& name : protocols) list += (list.empty() ? "" : ", ") + name;
        handshake += "Sec-WebSocket-Protocol: " + list + "\r\n";
    }
    for (const auto& [name, value] : headers) {
        if (security::iequals(name, "Host") || security::iequals(name, "Upgrade") || security::iequals(name, "Connection") ||
            security::iequals(name, "Sec-WebSocket-Key") || security::iequals(name, "Sec-WebSocket-Version")) continue;
        handshake += name + ": " + value + "\r\n";
    }
    handshake += "\r\n";
    if (!channel->write(reinterpret_cast<const std::uint8_t*>(handshake.data()), handshake.size())) {
        end_socket_task(task, state, session, task_error(state, url_error::connection_lost, "The network connection was lost."));
        return;
    }
    // The response head.
    std::string head_text;
    std::vector<std::uint8_t> buffer(16 * 1024);
    websocket::Decoder decoder;
    for (;;) {
        const auto end = head_text.find("\r\n\r\n");
        if (end != std::string::npos) {
            const auto rest = head_text.substr(end + 4);
            decoder.feed(reinterpret_cast<const std::uint8_t*>(rest.data()), rest.size());
            head_text.resize(end);
            break;
        }
        if (head_text.size() > 64 * 1024) {
            end_socket_task(task, state, session, task_error(state, url_error::bad_server_response, "The WebSocket handshake response is too large."));
            return;
        }
        const auto got = channel->read(buffer.data(), buffer.size(), timeout);
        if (got <= 0) {
            bool cancelled;
            { std::lock_guard lock(state->transfer->mutex); cancelled = state->transfer->cancelled; }
            end_socket_task(task, state, session, cancelled ? task_error(state, url_error::cancelled, "cancelled")
                : got == -2 ? task_error(state, url_error::timed_out, "The request timed out.")
                            : task_error(state, url_error::bad_server_response, "The server closed the connection during the WebSocket handshake."));
            return;
        }
        head_text.append(reinterpret_cast<const char*>(buffer.data()), static_cast<std::size_t>(got));
    }
    HttpResponseHead head;
    {
        std::size_t at = 0;
        const auto line_end = head_text.find("\r\n");
        const auto status_line = head_text.substr(0, line_end);
        head.version = status_line.substr(0, status_line.find(' '));
        const auto space = status_line.find(' ');
        if (space != std::string::npos) {
            int status{};
            const auto text = status_line.substr(space + 1, 3);
            static_cast<void>(std::from_chars(text.data(), text.data() + text.size(), status));
            head.status = status;
        }
        at = line_end == std::string::npos ? head_text.size() : line_end + 2;
        while (at < head_text.size()) {
            auto next = head_text.find("\r\n", at);
            if (next == std::string::npos) next = head_text.size();
            const auto line = head_text.substr(at, next - at);
            if (const auto colon = line.find(':'); colon != std::string::npos) {
                auto value = line.substr(colon + 1);
                while (!value.empty() && value.front() == ' ') value.erase(value.begin());
                head.headers.emplace_back(line.substr(0, colon), value);
            }
            at = next + 2;
        }
    }
    {
        const auto response = make_response(b->objc.find_host_state<RequestState>(state->current)->url, &head, "", -1, "");
        std::lock_guard lock(state->mutex);
        b->release(std::exchange(state->response, response));
    }
    const auto upgrade = header_value(head.headers, "Upgrade"), connection = header_value(head.headers, "Connection"),
               accept = header_value(head.headers, "Sec-WebSocket-Accept");
    const auto lower = [](std::string text) { for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return text; };
    if (head.status != 101 || !upgrade || lower(*upgrade) != "websocket" || !connection || lower(*connection).find("upgrade") == std::string::npos ||
        !accept || *accept != websocket::accept_for(key)) {
        end_socket_task(task, state, session, task_error(state, url_error::bad_server_response, "There was a bad response from the server."));
        return;
    }
    std::string chosen;
    if (const auto protocol = header_value(head.headers, "Sec-WebSocket-Protocol")) chosen = *protocol;
    {
        std::lock_guard lock(socket->mutex);
        socket->open = true;
        socket->chosen = chosen;
    }
    socket->cv.notify_all();
    const auto delegate = delegate_of(session);
    if (responds(delegate, "URLSession:webSocketTask:didOpenWithProtocol:")) {
        b->retain(task);
        deliver(session, [this, delegate, session_object, task, chosen] {
            const auto protocol = chosen.empty() ? 0 : b->string(chosen);
            CallRegs registers;
            registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = protocol;
            static_cast<void>(b->objc.send(delegate, "URLSession:webSocketTask:didOpenWithProtocol:", registers));
            b->release_all({protocol, task});
        });
    }
    b->retain(task);
    b->dispatch_async(b->call(security::libsystem_library, "_dispatch_get_global_queue", {0, 0}), [this, task, state, session] {
        web_socket_writer(task, state, session);
        b->release(task);
    });

    // The reader: frames into messages, control frames answered.
    const auto deliver_messages = [&] {
        for (;;) {
            Address handler{};
            std::pair<bool, Bytes> message;
            {
                std::lock_guard lock(socket->mutex);
                if (socket->receivers.empty() || socket->messages.empty()) return;
                handler = socket->receivers.front();
                socket->receivers.pop_front();
                message = std::move(socket->messages.front());
                socket->messages.pop_front();
            }
            auto value = std::make_shared<MessageState>();
            value->type = message.first ? 1 : 0;
            value->value = message.first ? b->string(std::string(message.second.begin(), message.second.end())) : b->data(message.second);
            const auto object = b->objc.allocate(web_socket_message_class);
            static_cast<void>(b->objc.host_state<MessageState>(object, [&] { return value; }));
            complete_block(session, handler, [this, object](Address block) { static_cast<void>(b->invoke_block(block, {object, 0})); }, {object});
        }
    };
    const auto send_close = [&](std::uint16_t code, std::string_view reason) {
        {
            std::lock_guard lock(socket->mutex);
            if (socket->close_sent) return;
            socket->close_sent = true;
            socket->outgoing.push_back({websocket::Opcode::close, websocket::close_payload(code, reason), 0, false});
        }
        socket->cv.notify_all();
    };
    std::optional<websocket::Opcode> partial_kind;
    Bytes partial;
    std::uint64_t maximum;
    { std::lock_guard lock(socket->mutex); maximum = socket->maximum_message; }
    for (;;) {
        std::optional<websocket::Frame> frame;
        try {
            frame = decoder.next(maximum);
        } catch (const websocket::ProtocolError& failure) {
            send_close(failure.code, failure.what());
            std::this_thread::sleep_for(std::chrono::milliseconds(100));   // let the close frame go out
            end_socket_task(task, state, session, posix_error(failure.code == 1009 ? 40 : 100, failure.what()));   // EMSGSIZE / EPROTO
            return;
        }
        if (!frame) {
            const auto got = channel->read(buffer.data(), buffer.size(), 0);
            if (got <= 0) {
                bool cancelled, clean;
                { std::lock_guard lock(state->transfer->mutex); cancelled = state->transfer->cancelled; }
                { std::lock_guard lock(socket->mutex); clean = socket->close_sent && socket->close_received; }
                if (clean) { end_socket_task(task, state, session, 0); return; }
                end_socket_task(task, state, session, cancelled ? task_error(state, url_error::cancelled, "cancelled")
                                                                : posix_error(57, "Socket is not connected"));
                return;
            }
            decoder.feed(buffer.data(), static_cast<std::size_t>(got));
            continue;
        }
        using Opcode = websocket::Opcode;
        switch (frame->opcode) {
        case Opcode::text:
        case Opcode::binary:
        case Opcode::continuation: {
            if (frame->opcode != Opcode::continuation) {
                if (partial_kind) { send_close(1002, "an unfinished fragmented message"); break; }
                partial_kind = frame->opcode;
                partial.clear();
            } else if (!partial_kind) {
                send_close(1002, "a continuation without a message");
                break;
            }
            partial.insert(partial.end(), frame->payload.begin(), frame->payload.end());
            if (partial.size() > maximum) {
                send_close(1009, "message too big");
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
                end_socket_task(task, state, session, posix_error(40, "Message too long"));
                return;
            }
            if (frame->fin) {
                state->received += static_cast<std::int64_t>(partial.size());
                {
                    std::lock_guard lock(socket->mutex);
                    socket->messages.emplace_back(*partial_kind == Opcode::text, std::move(partial));
                }
                partial_kind.reset();
                partial.clear();
                deliver_messages();
            }
            break;
        }
        case Opcode::ping: {
            {
                std::lock_guard lock(socket->mutex);
                if (!socket->close_sent) socket->outgoing.push_front({Opcode::pong, frame->payload, 0, false});
            }
            socket->cv.notify_all();
            break;
        }
        case Opcode::pong: {
            Address handler{};
            {
                std::lock_guard lock(socket->mutex);
                if (!socket->pong_handlers.empty()) { handler = socket->pong_handlers.front(); socket->pong_handlers.pop_front(); }
            }
            complete_block(session, handler, [this](Address block) { static_cast<void>(b->invoke_block(block, {0})); });
            break;
        }
        case Opcode::close: {
            std::uint16_t code = 1005;   // no status received
            Bytes reason;
            if (frame->payload.size() >= 2) {
                code = static_cast<std::uint16_t>((frame->payload[0] << 8) | frame->payload[1]);
                reason.assign(frame->payload.begin() + 2, frame->payload.end());
            }
            bool initiated_here;
            {
                std::lock_guard lock(socket->mutex);
                socket->close_received = true;
                initiated_here = socket->close_sent;
                if (!initiated_here) { socket->close_code = code; socket->close_reason = reason; }
            }
            if (!initiated_here) send_close(code == 1005 ? 1000 : code, {});
            if (responds(delegate, "URLSession:webSocketTask:didCloseWithCode:reason:")) {
                b->retain(task);
                deliver(session, [this, delegate, session_object, task, code, reason] {
                    const auto reason_object = reason.empty() ? 0 : b->data(reason);
                    CallRegs registers;
                    registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = code; registers.x[5] = reason_object;
                    static_cast<void>(b->objc.send(delegate, "URLSession:webSocketTask:didCloseWithCode:reason:", registers));
                    b->release_all({reason_object, task});
                });
            }
            // The writer sends our close; then the connection ends.
            {
                std::unique_lock lock(socket->mutex);
                static_cast<void>(wait(lock, socket->cv, [&] { return socket->done || socket->outgoing.empty(); }, nullptr));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
            end_socket_task(task, state, session, 0);
            return;
        }
        }
    }
}

void Loading::web_socket_writer(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session) {
    const auto socket = state->socket;
    std::shared_ptr<Channel> channel;
    { std::lock_guard lock(state->transfer->mutex); channel = state->transfer->channel; }
    for (;;) {
        SocketTask::Outgoing message;
        {
            std::unique_lock lock(socket->mutex);
            if (!wait(lock, socket->cv, [&] { return socket->done || !socket->outgoing.empty(); }, state->transfer)) return;
            if (socket->done) return;
            message = std::move(socket->outgoing.front());
            socket->outgoing.pop_front();
            if (message.ping) socket->pong_handlers.push_back(std::exchange(message.block, 0));
        }
        socket->cv.notify_all();
        std::array<std::uint8_t, 4> mask{};
        static_cast<void>(host::crypto::random(std::as_writable_bytes(std::span(mask))));
        websocket::Frame frame;
        frame.opcode = message.opcode;
        frame.payload = std::move(message.payload);
        const auto bytes = websocket::encode(frame, mask);
        const bool sent = channel->write(bytes.data(), bytes.size());
        if (sent && (message.opcode == websocket::Opcode::text || message.opcode == websocket::Opcode::binary))
            state->sent += static_cast<std::int64_t>(frame.payload.size());
        const auto error = sent ? 0 : posix_error(57, "Socket is not connected");
        complete_block(session, message.block, [this, error](Address block) { static_cast<void>(b->invoke_block(block, {error})); }, {error});
        socket->cv.notify_all();
        if (!sent) { channel->close(); return; }
    }
}

// Loads the task's current request with `protocol_class`. True when the protocol redirected the task (state->current is
// the new request, for the caller to load); false when the task has completed.
bool Loading::run_protocol(Address task, const std::shared_ptr<TaskState>& state, const std::shared_ptr<SessionState>& session,
                           Address protocol_class) {
    const auto session_object = state->session;
    const auto transfer = state->transfer;
    const auto fail_task = [&](std::int64_t code, const std::string& description) {
        finish(session, session_object, task, state, task_error(state, code, description), {}, {});
        return false;
    };
    struct Holder { Bridge& b; Address& object; ~Holder() { b.release(object); } };
    Address current;
    { std::lock_guard lock(state->mutex); current = b->retain(state->current); }
    Holder hold_current{*b, current};
    CallRegs canonical;
    canonical.x[2] = current;
    Address request = b->retain(b->objc.send(protocol_class, "canonicalRequestForRequest:", canonical).x0);
    if (!request) request = b->retain(current);
    Holder hold_request{*b, request};
    // The cached response the protocol may use (as the cache policy allows).
    const auto [cache, configured_policy] = cache_for(session);
    const auto source = require<RequestState>(request, "NSURLRequest");
    std::uint64_t policy;
    std::string method;
    { std::lock_guard lock(source->mutex); policy = source->cache_policy ? source->cache_policy : configured_policy; method = source->method; }
    Address cached{};
    Holder hold_cached{*b, cached};
    if (cache && policy != 1 && policy != 4) {
        CallRegs registers;
        registers.x[2] = request;
        cached = b->retain(b->objc.send(cache, "cachedResponseForRequest:", registers).x0);
    }

    // The client and the protocol.
    auto feed = std::make_shared<ProtocolFeed>();
    feed->run_loop = b->call(core_foundation_library, "_CFRunLoopGetCurrent", {});
    const auto client = b->objc.allocate(protocol_client_class);
    static_cast<void>(b->objc.host_state<ClientState>(client, [&] { auto value = std::make_shared<ClientState>(); value->feed = feed; return value; }));
    CallRegs init;
    init.x[2] = request; init.x[3] = cached; init.x[4] = client;
    Address protocol = b->objc.send(b->objc.send(protocol_class, "alloc").x0, "initWithRequest:cachedResponse:client:", init).x0;
    b->release(client);   // the protocol holds it
    Holder hold_protocol{*b, protocol};
    // Over: later client calls are dropped, queued ones released.
    struct Close {
        Bridge& b;
        std::shared_ptr<ProtocolFeed> feed;
        ~Close() {
            std::deque<ProtocolFeed::Event> left;
            { std::lock_guard lock(feed->mutex); feed->closed = true; left.swap(feed->events); }
            for (auto& event : left) b.release_all({event.object, event.extra});
        }
    } close{*b, feed};
    if (!protocol) return fail_task(url_error::unknown, "the NSURLProtocol did not initialize");
    if (const auto value = b->objc.find_host_state<ProtocolState>(protocol)) value->task = task;
    static_cast<void>(b->objc.send(protocol, "startLoading"));
    bool stopped = false;
    const auto stop = [&] { if (!stopped) { stopped = true; static_cast<void>(b->objc.send(protocol, "stopLoading")); } };

    auto event = next_event(feed, transfer);
    if (!event) { stop(); return fail_task(url_error::cancelled, "cancelled"); }
    using Kind = ProtocolFeed::Event::Kind;
    switch (event->kind) {
    case Kind::failed:
        stop();
        finish(session, session_object, task, state, event->object, {}, {});   // the protocol's error, moved in
        b->release(event->extra);
        return false;
    case Kind::finished:
    case Kind::data:
        stop();
        return fail_task(url_error::bad_server_response, "the NSURLProtocol finished or sent data before a response");
    case Kind::redirected: {
        // As an HTTP redirect: the delegate may change or refuse the new request.
        stop();
        const auto new_request = event->object, redirect_response = event->extra;   // +1
        Address follow = new_request;
        const auto delegate = delegate_of(session);
        if (!state->completion && responds(delegate, "URLSession:task:willPerformHTTPRedirection:newRequest:completionHandler:")) {
            auto decision = std::make_shared<Decision>();
            const auto block = decision_block(decision, Handler::object);
            b->retain(redirect_response);
            deliver(session, [this, delegate, session_object, task, redirect_response, new_request, block] {
                CallRegs registers;
                registers.x[2] = session_object; registers.x[3] = task; registers.x[4] = redirect_response;
                registers.x[5] = new_request; registers.x[6] = block;
                static_cast<void>(b->objc.send(delegate, "URLSession:task:willPerformHTTPRedirection:newRequest:completionHandler:", registers));
                b->release(redirect_response);
            });
            if (!await(decision, transfer)) { b->release_all({new_request, redirect_response}); return fail_task(url_error::cancelled, "cancelled"); }
            b->release(new_request);
            follow = decision->object;   // +1 or 0
        }
        if (!follow) {
            // Refused: the redirect response is the response (without a body).
            respond(task, state, session, redirect_response, 0, [](std::uint8_t*, std::size_t, Address&) { return std::size_t{0}; }, {});
            return false;
        }
        b->release(redirect_response);
        { std::lock_guard lock(state->mutex); b->release(std::exchange(state->current, follow)); }
        return true;
    }
    case Kind::cached: {
        // URLProtocol:cachedResponseIsValid: the cached response and its data.
        stop();
        const auto value = event->object;   // +1 NSCachedURLResponse
        const auto response = b->retain(b->objc.send(value, "response").x0);
        const auto body = b->bytes(b->objc.send(value, "data").x0);
        b->release(value);
        std::size_t served = 0;
        respond(task, state, session, response, static_cast<std::int64_t>(body.size()), [&](std::uint8_t* out, std::size_t size, Address&) {
            const auto count = std::min(size, body.size() - served);
            std::copy_n(body.begin() + static_cast<std::ptrdiff_t>(served), count, out);
            served += count;
            return count;
        }, {});
        return false;
    }
    case Kind::response:
        break;
    }

    // The response, then data until the protocol finishes or fails.
    const auto response = event->object;   // +1, handed to respond()
    const auto storage_policy = event->policy;
    std::int64_t expected = -1;
    if (const auto value = b->objc.find_host_state<ResponseState>(response)) expected = value->expected;
    Bytes chunk;
    std::size_t offset = 0;
    bool ended = false;
    const Reader read = [&](std::uint8_t* out, std::size_t size, Address& error) -> std::size_t {
        while (offset >= chunk.size()) {
            if (ended) return 0;
            auto next = next_event(feed, transfer);
            if (!next) { error = task_error(state, url_error::cancelled, "cancelled"); ended = true; return 0; }
            switch (next->kind) {
            case Kind::data: chunk = std::move(next->data); offset = 0; break;
            case Kind::finished: ended = true; break;
            case Kind::failed: error = next->object; b->release(next->extra); ended = true; return 0;
            default: b->release_all({next->object, next->extra}); break;   // a second response or a late redirect: ignored, as Foundation
            }
        }
        const auto count = std::min(size, chunk.size() - offset);
        std::copy_n(chunk.begin() + static_cast<std::ptrdiff_t>(offset), count, out);
        offset += count;
        return count;
    };
    const bool store = cache && storage_policy != 2 && method == "GET" && state->kind == TaskKind::data;   // NSURLCacheStorageNotAllowed
    const Address cache_object = cache;
    std::function<void(const Bytes&)> keep;
    if (store)
        keep = [&, cache_object](const Bytes& data) {
            store_in_cache(session, session_object, task, state, cache_object, request, response, data, storage_policy);
        };
    respond(task, state, session, response, expected, read, keep);
    stop();
    return false;
}

} // namespace

// ---- installation --------------------------------------------------------------------------------------

void install_url_loading(const std::shared_ptr<Urls>& urls) {
    auto self = std::make_shared<Loading>();
    self->urls = urls;
    self->b = urls->b;
    self->sec = security::security();
    auto& b = *self->b;
    const auto object = b.object_class;
    const auto define = [&](const char* name, Address super) { return b.define_class(name, super, foundation); };
    self->request_class = define("NSURLRequest", object);
    self->mutable_request_class = define("NSMutableURLRequest", self->request_class);
    self->response_class = define("NSURLResponse", object);
    self->http_response_class = define("NSHTTPURLResponse", self->response_class);
    self->configuration_class = define("NSURLSessionConfiguration", object);
    self->session_class = define("NSURLSession", object);
    self->task_class = define("NSURLSessionTask", object);
    self->data_task_class = define("NSURLSessionDataTask", self->task_class);
    self->upload_task_class = define("NSURLSessionUploadTask", self->data_task_class);
    self->download_task_class = define("NSURLSessionDownloadTask", self->task_class);
    self->challenge_class = define("NSURLAuthenticationChallenge", object);
    self->space_class = define("NSURLProtectionSpace", object);
    self->credential_class = define("NSURLCredential", object);
    self->cookie_storage_class = define("NSHTTPCookieStorage", object);
    self->credential_storage_class = define("NSURLCredentialStorage", object);
    self->protocol_class = define("NSURLProtocol", object);
    self->stream_task_class = define("NSURLSessionStreamTask", self->task_class);
    self->web_socket_task_class = define("NSURLSessionWebSocketTask", self->task_class);
    self->web_socket_message_class = define("NSURLSessionWebSocketMessage", object);
    self->protocol_client_class = define("AlchemyURLProtocolClient", object);

    // Constants.
    const std::pair<const char*, const char*> strings[] = {
        {"NSURLErrorDomain", "NSURLErrorDomain"}, {"NSURLErrorFailingURLErrorKey", "NSErrorFailingURLKey"},
        {"NSURLErrorFailingURLStringErrorKey", "NSErrorFailingURLStringKey"}, {"NSErrorFailingURLStringKey", "NSErrorFailingURLStringKey"},
        {"NSURLErrorFailingURLPeerTrustErrorKey", "NSURLErrorFailingURLPeerTrustErrorKey"},
        {"NSURLErrorBackgroundTaskCancelledReasonKey", "NSURLErrorBackgroundTaskCancelledReasonKey"},
        {"NSURLSessionDownloadTaskResumeData", "NSURLSessionDownloadTaskResumeData"},
        {"NSURLAuthenticationMethodDefault", "NSURLAuthenticationMethodDefault"},
        {"NSURLAuthenticationMethodHTTPBasic", "NSURLAuthenticationMethodHTTPBasic"},
        {"NSURLAuthenticationMethodHTTPDigest", "NSURLAuthenticationMethodHTTPDigest"},
        {"NSURLAuthenticationMethodHTMLForm", "NSURLAuthenticationMethodHTMLForm"},
        {"NSURLAuthenticationMethodNTLM", "NSURLAuthenticationMethodNTLM"},
        {"NSURLAuthenticationMethodNegotiate", "NSURLAuthenticationMethodNegotiate"},
        {"NSURLAuthenticationMethodClientCertificate", "NSURLAuthenticationMethodClientCertificate"},
        {"NSURLAuthenticationMethodServerTrust", "NSURLAuthenticationMethodServerTrust"},
        {"NSURLProtectionSpaceHTTP", "http"}, {"NSURLProtectionSpaceHTTPS", "https"}, {"NSURLProtectionSpaceFTP", "ftp"},
        {"NSURLProtectionSpaceHTTPProxy", "http"}, {"NSURLProtectionSpaceHTTPSProxy", "https"},
        {"NSURLProtectionSpaceFTPProxy", "ftp"}, {"NSURLProtectionSpaceSOCKSProxy", "SOCKS"},
        {"NSURLCredentialStorageChangedNotification", "NSURLCredentialStorageChangedNotification"},
        {"NSURLCredentialStorageRemoveSynchronizableCredentials", "NSURLCredentialStorageRemoveSynchronizableCredentials"}};
    for (const auto& [name, value] : strings) self->export_string(name, value);
    b.export_value(foundation, "_NSURLSessionTransferSizeUnknown", static_cast<std::uint64_t>(-1));
    for (const auto& [name, value] : {std::pair{"_NSURLSessionTaskPriorityDefault", 0.5f}, std::pair{"_NSURLSessionTaskPriorityLow", 0.0f},
                                      std::pair{"_NSURLSessionTaskPriorityHigh", 1.0f}})
        b.export_value(foundation, name, std::bit_cast<std::uint32_t>(value));

    // ---- NSURLRequest / NSMutableURLRequest -------------------------------------------------------------
    const auto rq = self->request_class, mrq = self->mutable_request_class;
    const auto request = [self](Address object) { return self->require<RequestState>(object, "NSURLRequest"); };
    b.method(rq, "requestWithURL:", [self](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(self->make_request(s.x[0], s.x[2], 0, 60));
    }, true);
    b.method(rq, "requestWithURL:cachePolicy:timeoutInterval:", [self](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(self->make_request(s.x[0], s.x[2], s.x[3], d_arg(s, 0)));
    }, true, "@@:@Qd");
    b.method(rq, "init", [self](CpuState& s, GuestMemory&) { self->init_request(s.x[0], 0, 0, 60); });
    b.method(rq, "initWithURL:", [self](CpuState& s, GuestMemory&) { self->init_request(s.x[0], s.x[2], 0, 60); });
    b.method(rq, "initWithURL:cachePolicy:timeoutInterval:", [self](CpuState& s, GuestMemory&) {
        self->init_request(s.x[0], s.x[2], s.x[3], d_arg(s, 0));
    }, false, "@@:@Qd");
    b.method(rq, "dealloc", [self, rq](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<RequestState>(s.x[0])) {
            self->b->release(std::exchange(state->url, 0));
            self->b->release(std::exchange(state->main_document, 0));
            self->b->release(std::exchange(state->body_stream, 0));
            std::vector<Address> values;
            for (auto& [key, value] : state->properties) values.push_back(value);
            state->properties.clear();
            self->b->release_all(values);
        }
        static_cast<void>(self->b->objc.send_super(s.x[0], rq, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(rq, "URL", [request](CpuState& s, GuestMemory&) { const auto r = request(s.x[0]); std::lock_guard lock(r->mutex); s.x[0] = r->url; });
    b.method(rq, "mainDocumentURL", [request](CpuState& s, GuestMemory&) { const auto r = request(s.x[0]); std::lock_guard lock(r->mutex); s.x[0] = r->main_document; });
    b.method(rq, "HTTPMethod", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        std::lock_guard lock(r->mutex);
        s.x[0] = self->autoreleased_string(r->method);
    });
    b.method(rq, "allHTTPHeaderFields", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        Headers headers;
        { std::lock_guard lock(r->mutex); headers = r->headers; }
        s.x[0] = headers.empty() ? 0 : self->b->autorelease(self->dictionary_from(headers));
    });
    b.method(rq, "valueForHTTPHeaderField:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        const auto name = self->b->text(s.x[2]);
        std::lock_guard lock(r->mutex);
        const auto value = header_value(r->headers, name);
        s.x[0] = value ? self->autoreleased_string(*value) : 0;
    });
    b.method(rq, "HTTPBody", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        std::optional<Bytes> body;
        { std::lock_guard lock(r->mutex); body = r->body; }
        s.x[0] = body ? self->b->autorelease(self->b->data(*body)) : 0;
    });
    b.method(rq, "HTTPBodyStream", [request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        std::lock_guard lock(r->mutex);
        s.x[0] = r->body_stream;
    });
    b.method(rq, "timeoutInterval", [request](CpuState& s, GuestMemory&) { return_double(s, request(s.x[0])->timeout); }, false, "d@:");
    b.method(rq, "cachePolicy", [request](CpuState& s, GuestMemory&) { s.x[0] = request(s.x[0])->cache_policy; }, false, "Q@:");
    b.method(rq, "networkServiceType", [request](CpuState& s, GuestMemory&) { s.x[0] = request(s.x[0])->service_type; }, false, "Q@:");
    const std::pair<const char*, bool RequestState::*> flags[] = {
        {"HTTPShouldHandleCookies", &RequestState::cookies}, {"allowsCellularAccess", &RequestState::cellular},
        {"HTTPShouldUsePipelining", &RequestState::pipelining}, {"allowsExpensiveNetworkAccess", &RequestState::expensive},
        {"allowsConstrainedNetworkAccess", &RequestState::constrained}};
    for (const auto& [name, member] : flags) {
        b.method(rq, name, [request, member](CpuState& s, GuestMemory&) { s.x[0] = (*request(s.x[0])).*member; }, false, "B@:");
        std::string setter = std::string("set") + static_cast<char>(std::toupper(name[0])) + (name + 1) + ":";
        b.method(mrq, setter, [request, member](CpuState& s, GuestMemory&) {
            const auto r = request(s.x[0]);
            std::lock_guard lock(r->mutex);
            (*r).*member = (s.x[2] & 0xff) != 0;
        }, false, "v@:B");
    }
    b.method(rq, "copyWithZone:", [self](CpuState& s, GuestMemory&) {
        s.x[0] = self->is_mutable_request(s.x[0]) ? self->copy_request(s.x[0], self->request_class) : self->b->retain(s.x[0]);
    }, false, "@@:^v");
    b.method(rq, "mutableCopyWithZone:", [self](CpuState& s, GuestMemory&) {
        s.x[0] = self->copy_request(s.x[0], self->mutable_request_class);
    }, false, "@@:^v");
    b.method(rq, "description", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        Address url;
        { std::lock_guard lock(r->mutex); url = r->url; }
        s.x[0] = self->autoreleased_string("<NSURLRequest> { URL: " + (url ? self->urls->text(url) : std::string("(null)")) + " }");
    });
    b.method(mrq, "setURL:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        const auto value = self->b->retain(s.x[2]);
        std::lock_guard lock(r->mutex);
        self->b->release(std::exchange(r->url, value));
    }, false, "v@:@");
    b.method(mrq, "setMainDocumentURL:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        const auto value = self->b->retain(s.x[2]);
        std::lock_guard lock(r->mutex);
        self->b->release(std::exchange(r->main_document, value));
    }, false, "v@:@");
    b.method(mrq, "setHTTPMethod:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        auto method = s.x[2] ? self->b->text(s.x[2]) : std::string("GET");
        std::lock_guard lock(r->mutex);
        r->method = method.empty() ? "GET" : method;
    }, false, "v@:@");
    b.method(mrq, "setAllHTTPHeaderFields:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        auto headers = self->headers_from(s.x[2]);
        std::lock_guard lock(r->mutex);
        r->headers.clear();
        for (const auto& [name, value] : headers) Loading::set_header(r->headers, name, value, false);
    }, false, "v@:@");
    for (const auto append : {false, true})
        b.method(mrq, append ? "addValue:forHTTPHeaderField:" : "setValue:forHTTPHeaderField:", [self, request, append](CpuState& s, GuestMemory&) {
            const auto r = request(s.x[0]);
            const auto name = self->b->text(s.x[3]);
            const auto value = self->b->maybe_text(s.x[2]);
            std::lock_guard lock(r->mutex);
            if (!value) {
                if (!append) std::erase_if(r->headers, [&](const auto& header) { return security::iequals(header.first, name); });
                return;
            }
            Loading::set_header(r->headers, name, *value, append);
        }, false, "v@:@@");
    b.method(mrq, "setHTTPBody:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        std::optional<Bytes> body;
        if (s.x[2]) body = self->b->bytes(s.x[2]);
        Address stream{};
        {
            std::lock_guard lock(r->mutex);
            r->body = std::move(body);
            stream = std::exchange(r->body_stream, 0);   // a body replaces the stream
        }
        self->b->release(stream);
    }, false, "v@:@");
    b.method(mrq, "setHTTPBodyStream:", [self, request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        const auto stream = self->b->retain(s.x[2]);
        Address previous{};
        {
            std::lock_guard lock(r->mutex);
            previous = std::exchange(r->body_stream, stream);
            if (stream) r->body.reset();   // a stream replaces the body
        }
        self->b->release(previous);
    }, false, "v@:@");
    b.method(mrq, "setTimeoutInterval:", [request](CpuState& s, GuestMemory&) {
        const auto r = request(s.x[0]);
        std::lock_guard lock(r->mutex);
        r->timeout = d_arg(s, 0);
    }, false, "v@:d");
    b.method(mrq, "setCachePolicy:", [request](CpuState& s, GuestMemory&) { request(s.x[0])->cache_policy = s.x[2]; }, false, "v@:Q");
    b.method(mrq, "setNetworkServiceType:", [request](CpuState& s, GuestMemory&) { request(s.x[0])->service_type = s.x[2]; }, false, "v@:Q");

    // ---- NSURLResponse / NSHTTPURLResponse -----------------------------------------------------------------
    const auto rs = self->response_class, hrs = self->http_response_class;
    const auto response = [self](Address object) { return self->require<ResponseState>(object, "NSURLResponse"); };
    b.method(rs, "initWithURL:MIMEType:expectedContentLength:textEncodingName:", [self](CpuState& s, GuestMemory&) {
        auto state = std::make_shared<ResponseState>();
        state->url = self->b->retain(s.x[2]);
        state->mime = s.x[3] ? self->b->text(s.x[3]) : std::string{};
        state->expected = static_cast<std::int64_t>(s.x[4]);
        state->encoding = s.x[5] ? self->b->text(s.x[5]) : std::string{};
        static_cast<void>(self->b->objc.host_state<ResponseState>(s.x[0], [&] { return state; }));
    }, false, "@@:@@q@");
    b.method(hrs, "initWithURL:statusCode:HTTPVersion:headerFields:", [self](CpuState& s, GuestMemory&) {
        auto state = std::make_shared<ResponseState>();
        state->url = self->b->retain(s.x[2]);
        state->http = true;
        state->status = static_cast<std::int64_t>(s.x[3]);
        state->version = s.x[4] ? self->b->text(s.x[4]) : std::string("HTTP/1.1");
        state->headers = self->headers_from(s.x[5]);
        Loading::content_type(state->headers, state->mime, state->encoding);
        if (const auto length = header_value(state->headers, "Content-Length")) try { state->expected = std::stoll(*length); } catch (...) {}
        static_cast<void>(self->b->objc.host_state<ResponseState>(s.x[0], [&] { return state; }));
    }, false, "@@:@q@@");
    b.method(rs, "dealloc", [self, rs](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<ResponseState>(s.x[0])) self->b->release(std::exchange(state->url, 0));
        static_cast<void>(self->b->objc.send_super(s.x[0], rs, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(rs, "URL", [response](CpuState& s, GuestMemory&) { s.x[0] = response(s.x[0])->url; });
    b.method(rs, "MIMEType", [self, response](CpuState& s, GuestMemory&) {
        const auto r = response(s.x[0]);
        s.x[0] = r->mime.empty() ? 0 : self->autoreleased_string(r->mime);
    });
    b.method(rs, "textEncodingName", [self, response](CpuState& s, GuestMemory&) {
        const auto r = response(s.x[0]);
        s.x[0] = r->encoding.empty() ? 0 : self->autoreleased_string(r->encoding);
    });
    b.method(rs, "expectedContentLength", [response](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(response(s.x[0])->expected); }, false, "q@:");
    b.method(rs, "suggestedFilename", [self, response](CpuState& s, GuestMemory&) {
        const auto r = response(s.x[0]);
        std::string name;
        if (const auto disposition = header_value(r->headers, "Content-Disposition")) {
            const auto lowered = security::lower(*disposition);
            if (const auto at = lowered.find("filename="); at != std::string::npos) {
                name = disposition->substr(at + 9);
                name = name.substr(0, name.find(';'));
                name.erase(std::remove(name.begin(), name.end(), '"'), name.end());
            }
        }
        if (name.empty() && r->url) {
            if (const auto parts = self->urls->parts(r->url)) {
                auto path = percent_decode(parts->path);
                while (!path.empty() && path.back() == '/') path.pop_back();
                name = path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1);
            }
        }
        if (name.empty()) name = "Unknown";
        s.x[0] = self->autoreleased_string(name);
    });
    b.method(rs, "copyWithZone:", [self](CpuState& s, GuestMemory&) { s.x[0] = self->b->retain(s.x[0]); }, false, "@@:^v");
    b.method(hrs, "statusCode", [response](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(response(s.x[0])->status); }, false, "q@:");
    b.method(hrs, "allHeaderFields", [self, response](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(self->dictionary_from(response(s.x[0])->headers));
    });
    b.method(hrs, "valueForHTTPHeaderField:", [self, response](CpuState& s, GuestMemory&) {
        const auto value = header_value(response(s.x[0])->headers, self->b->text(s.x[2]));
        s.x[0] = value ? self->autoreleased_string(*value) : 0;
    });
    b.method(hrs, "localizedStringForStatusCode:", [self](CpuState& s, GuestMemory&) {
        static const std::map<std::int64_t, const char*> names{
            {200, "no error"}, {201, "created"}, {202, "accepted"}, {204, "no content"}, {206, "partial content"},
            {301, "moved permanently"}, {302, "found"}, {303, "see other"}, {304, "not modified"}, {307, "temporarily redirected"},
            {308, "permanent redirect"}, {400, "bad request"}, {401, "unauthorized"}, {403, "forbidden"}, {404, "not found"},
            {405, "method not allowed"}, {408, "request timed out"}, {409, "conflict"}, {410, "no longer exists"},
            {429, "too many requests"}, {500, "internal server error"}, {501, "unimplemented"}, {502, "bad gateway"},
            {503, "service unavailable"}, {504, "gateway timed out"}};
        const auto code = static_cast<std::int64_t>(s.x[2]);
        const auto found = names.find(code);
        const char* text = found != names.end() ? found->second : code < 200 ? "informational" : code < 300 ? "success"
            : code < 400 ? "redirected" : code < 500 ? "client error" : "server error";
        s.x[0] = self->autoreleased_string(text);
    }, true, "@@:q");

    // ---- NSURLSessionConfiguration ---------------------------------------------------------------------------
    const auto cfg = self->configuration_class;
    const auto configuration = [self](Address object) { return self->require<ConfigurationState>(object, "NSURLSessionConfiguration"); };
    const auto make_configuration = [self](bool ephemeral) {
        const auto object = self->b->objc.allocate(self->configuration_class);
        auto state = std::make_shared<ConfigurationState>();
        state->ephemeral = ephemeral;
        auto& p = state->properties;
        // Ephemeral sessions keep credentials in a private storage; the others share sharedCredentialStorage.
        p.objects["URLCredentialStorage"] = ephemeral ? self->make_storage() : self->b->retain(self->shared_storage());
        // Ephemeral sessions cache in a private memory cache; the others share sharedURLCache.
        p.objects["URLCache"] = ephemeral ? self->new_cache(4 * 1024 * 1024, 0) : self->b->retain(self->shared_cache());
        p.reals["timeoutIntervalForRequest"] = 60;
        p.reals["timeoutIntervalForResource"] = 604800;
        p.integers["HTTPShouldSetCookies"] = 1;
        p.integers["HTTPCookieAcceptPolicy"] = 2;
        p.integers["allowsCellularAccess"] = 1;
        p.integers["allowsExpensiveNetworkAccess"] = 1;
        p.integers["allowsConstrainedNetworkAccess"] = 1;
        p.integers["HTTPMaximumConnectionsPerHost"] = 6;
        p.integers["TLSMinimumSupportedProtocolVersion"] = 769;   // tls_protocol_version_TLSv10
        p.integers["TLSMaximumSupportedProtocolVersion"] = 772;   // TLSv13
        static_cast<void>(self->b->objc.host_state<ConfigurationState>(object, [&] { return state; }));
        return object;
    };
    b.method(cfg, "defaultSessionConfiguration", [self, make_configuration](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(make_configuration(false));
    }, true);
    b.method(cfg, "ephemeralSessionConfiguration", [self, make_configuration](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(make_configuration(true));
    }, true);
    // Background configurations: the process is never suspended here, so their sessions run like default ones, except
    // that (as on macOS) tasks take no completion handlers.
    for (const auto* name : {"backgroundSessionConfigurationWithIdentifier:", "backgroundSessionConfiguration:"})
        b.method(cfg, name, [self, make_configuration, configuration](CpuState& s, GuestMemory&) {
            if (!s.x[2]) security::fail("NSInvalidArgumentException: a background NSURLSessionConfiguration needs an identifier");
            const auto object = make_configuration(false);
            const auto state = configuration(object);
            state->background = true;
            {
                std::lock_guard lock(state->properties.mutex);
                state->properties.objects["identifier"] = self->b->objc.send(s.x[2], "copy").x0;
                state->properties.integers["sessionSendsLaunchEvents"] = 1;
            }
            s.x[0] = self->b->autorelease(object);
        }, true);
    b.method(cfg, "dealloc", [self, cfg](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<ConfigurationState>(s.x[0])) {
            std::vector<Address> objects;
            { std::lock_guard lock(state->properties.mutex); for (auto& [name, value] : state->properties.objects) objects.push_back(value); state->properties.objects.clear(); }
            self->b->release_all(objects);
        }
        static_cast<void>(self->b->objc.send_super(s.x[0], cfg, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(cfg, "copyWithZone:", [self, configuration](CpuState& s, GuestMemory&) {
        const auto from = configuration(s.x[0]);
        const auto object = self->b->objc.allocate(self->configuration_class);
        auto state = std::make_shared<ConfigurationState>();
        {
            std::lock_guard lock(from->properties.mutex);
            state->ephemeral = from->ephemeral;
            state->background = from->background;
            state->properties.integers = from->properties.integers;
            state->properties.reals = from->properties.reals;
            for (const auto& [name, value] : from->properties.objects) state->properties.objects[name] = self->b->retain(value);
        }
        static_cast<void>(self->b->objc.host_state<ConfigurationState>(object, [&] { return state; }));
        s.x[0] = object;
    }, false, "@@:^v");
    const auto setter_name = [](std::string_view name) {
        return "set" + std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])))) + std::string(name.substr(1)) + ":";
    };
    for (const auto* name : {"HTTPAdditionalHeaders", "HTTPCookieStorage", "URLCache", "URLCredentialStorage", "connectionProxyDictionary",
                             "identifier", "sharedContainerIdentifier", "protocolClasses"}) {
        const std::string key(name);
        b.method(cfg, name, [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            const auto found = state->properties.objects.find(key);
            s.x[0] = found == state->properties.objects.end() ? 0 : found->second;
        });
        b.method(cfg, setter_name(name), [self, configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            const auto value = s.x[2] ? self->b->retain(s.x[2]) : 0;
            std::lock_guard lock(state->properties.mutex);
            auto& slot = state->properties.objects[key];
            self->b->release(std::exchange(slot, value));
        }, false, "v@:@");
    }
    for (const auto* name : {"HTTPShouldSetCookies", "allowsCellularAccess", "allowsExpensiveNetworkAccess", "allowsConstrainedNetworkAccess",
                             "waitsForConnectivity", "HTTPShouldUsePipelining", "sessionSendsLaunchEvents", "isDiscretionary"}) {
        const std::string key(name);
        b.method(cfg, name, [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            s.x[0] = state->properties.integers[key] != 0;
        }, false, "B@:");
        const auto setter = key == "isDiscretionary" ? std::string("setDiscretionary:") : setter_name(name);
        b.method(cfg, setter, [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            state->properties.integers[key] = s.x[2] & 0xff;
        }, false, "v@:B");
    }
    for (const auto* name : {"requestCachePolicy", "HTTPCookieAcceptPolicy", "HTTPMaximumConnectionsPerHost", "networkServiceType",
                             "TLSMinimumSupportedProtocolVersion", "TLSMaximumSupportedProtocolVersion", "TLSMinimumSupportedProtocol",
                             "TLSMaximumSupportedProtocol", "multipathServiceType"}) {
        const std::string key(name);
        b.method(cfg, name, [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            s.x[0] = state->properties.integers[key];
        }, false, "Q@:");
        b.method(cfg, setter_name(name), [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            state->properties.integers[key] = s.x[2];
        }, false, "v@:Q");
    }
    for (const auto* name : {"timeoutIntervalForRequest", "timeoutIntervalForResource"}) {
        const std::string key(name);
        b.method(cfg, name, [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            return_double(s, state->properties.reals[key]);
        }, false, "d@:");
        b.method(cfg, setter_name(name), [configuration, key](CpuState& s, GuestMemory&) {
            const auto state = configuration(s.x[0]);
            std::lock_guard lock(state->properties.mutex);
            state->properties.reals[key] = d_arg(s, 0);
        }, false, "v@:d");
    }

    // ---- NSURLSession ----------------------------------------------------------------------------------------
    const auto ss = self->session_class;
    const auto make_session = [self, configuration](Address config, Address delegate, Address queue, bool shared) {
        const auto object = shared ? self->b->process.objects().create(16, self->session_class, ObjectKind::instance, {}, {}, true)
                                   : self->b->objc.allocate(self->session_class);
        auto state = std::make_shared<SessionState>();
        state->shared = shared;
        state->configuration = self->b->objc.send(config, "copy").x0;
        const auto cs = configuration(state->configuration);
        {
            std::lock_guard lock(cs->properties.mutex);
            state->ephemeral = cs->ephemeral;
            state->request_timeout = cs->properties.reals["timeoutIntervalForRequest"];
            state->resource_timeout = cs->properties.reals["timeoutIntervalForResource"];
            state->cookies = cs->properties.integers["HTTPShouldSetCookies"] != 0;
            if (const auto found = cs->properties.objects.find("HTTPAdditionalHeaders"); found != cs->properties.objects.end())
                state->additional = self->headers_from(found->second);
            state->background = cs->background;
            if (const auto found = cs->properties.objects.find("connectionProxyDictionary"); found != cs->properties.objects.end() && found->second)
                state->proxy = self->proxies_from(found->second);
        }
        state->delegate = self->b->retain(delegate);
        state->delegate_queue = queue ? self->b->retain(queue) : make_serial_operation_queue(*self->b, "NSURLSession delegate queue");
        state->dispatch = dispatch_queue_of(*self->b, state->delegate_queue);
        if (!state->dispatch) security::unsupported("NSURLSession delegate queues that are not NSOperationQueue / dispatch backed");
        static_cast<void>(self->b->objc.host_state<SessionState>(object, [&] { return state; }));
        // A session with a delegate keeps itself alive until it is invalidated (as on macOS).
        if (delegate && !shared) { self->b->retain(object); state->self_retained = true; }
        return object;
    };
    b.method(ss, "sharedSession", [self, make_session](CpuState& s, GuestMemory&) {
        std::lock_guard lock(self->mutex);
        if (!self->shared_session) {
            const auto config = self->b->objc.send(self->configuration_class, "defaultSessionConfiguration").x0;
            self->shared_session = make_session(config, 0, 0, true);
        }
        s.x[0] = self->shared_session;
    }, true);
    b.method(ss, "sessionWithConfiguration:", [self, make_session](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(make_session(s.x[2], 0, 0, false));
    }, true);
    b.method(ss, "sessionWithConfiguration:delegate:delegateQueue:", [self, make_session](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(make_session(s.x[2], s.x[3], s.x[4], false));
    }, true, "@@:@@@");
    const auto session = [self](Address object) { return self->require<SessionState>(object, "NSURLSession"); };
    b.method(ss, "dealloc", [self, ss](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<SessionState>(s.x[0])) {
            std::vector<Address> objects;
            {
                std::lock_guard lock(state->mutex);
                objects = {std::exchange(state->configuration, 0), std::exchange(state->delegate, 0),
                           std::exchange(state->delegate_queue, 0), std::exchange(state->description, 0)};
            }
            self->b->release_all(objects);
        }
        static_cast<void>(self->b->objc.send_super(s.x[0], ss, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(ss, "configuration", [self, session](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(self->b->objc.send(session(s.x[0])->configuration, "copy").x0);
    });
    b.method(ss, "delegate", [session](CpuState& s, GuestMemory&) { const auto v = session(s.x[0]); std::lock_guard lock(v->mutex); s.x[0] = v->delegate; });
    b.method(ss, "delegateQueue", [session](CpuState& s, GuestMemory&) { s.x[0] = session(s.x[0])->delegate_queue; });
    b.method(ss, "sessionDescription", [session](CpuState& s, GuestMemory&) { s.x[0] = session(s.x[0])->description; });
    b.method(ss, "setSessionDescription:", [self, session](CpuState& s, GuestMemory&) {
        const auto v = session(s.x[0]);
        const auto copy = s.x[2] ? self->b->cf.copy(s.x[2]) : 0;
        std::lock_guard lock(v->mutex);
        self->b->release(std::exchange(v->description, copy));
    }, false, "v@:@");
    // Task factories: (url or request [, data / file] [, completionHandler]).
    struct Factory { const char* selector; TaskKind kind; bool url; int body; bool completion; const char* types; };
    const Factory factories[] = {
        {"dataTaskWithURL:", TaskKind::data, true, 0, false, "@@:@"},
        {"dataTaskWithRequest:", TaskKind::data, false, 0, false, "@@:@"},
        {"dataTaskWithURL:completionHandler:", TaskKind::data, true, 0, true, "@@:@@?"},
        {"dataTaskWithRequest:completionHandler:", TaskKind::data, false, 0, true, "@@:@@?"},
        {"uploadTaskWithRequest:fromData:", TaskKind::upload, false, 1, false, "@@:@@"},
        {"uploadTaskWithRequest:fromData:completionHandler:", TaskKind::upload, false, 1, true, "@@:@@@?"},
        {"uploadTaskWithRequest:fromFile:", TaskKind::upload, false, 2, false, "@@:@@"},
        {"uploadTaskWithRequest:fromFile:completionHandler:", TaskKind::upload, false, 2, true, "@@:@@@?"},
        {"downloadTaskWithURL:", TaskKind::download, true, 0, false, "@@:@"},
        {"downloadTaskWithRequest:", TaskKind::download, false, 0, false, "@@:@"},
        {"downloadTaskWithURL:completionHandler:", TaskKind::download, true, 0, true, "@@:@@?"},
        {"downloadTaskWithRequest:completionHandler:", TaskKind::download, false, 0, true, "@@:@@?"}};
    for (const auto& factory : factories) {
        b.method(ss, factory.selector, [self, factory](CpuState& s, GuestMemory&) {
            Address request = s.x[2];
            Address temporary = 0;
            if (factory.url) {
                if (!s.x[2]) security::fail("NSURLSession task with a nil URL");
                temporary = request = self->make_request(self->request_class, s.x[2], 0, 60);
            }
            std::optional<Bytes> upload;
            if (factory.body == 1) upload = s.x[3] ? self->b->bytes(s.x[3]) : Bytes{};
            if (factory.body == 2) {
                const auto path = self->b->cf.url_path(s.x[3]);
                const auto host = self->b->process.map_guest_path ? self->b->process.map_guest_path(path) : utf8_path(path);
                std::ifstream file(host, std::ios::binary);
                if (!file) security::fail("cannot read the upload file " + path);
                upload = Bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            }
            const auto completion = factory.completion ? s.x[factory.body ? 4 : 3] : 0;
            Address task;
            try { task = self->create_task(s.x[0], factory.kind, request, completion, std::move(upload)); }
            catch (...) { self->b->release(temporary); throw; }
            self->b->release(temporary);
            s.x[0] = self->b->autorelease(task);
        }, false, factory.types);
    }
    const auto cancel_task = [self](Address task) {
        const auto state = self->require<TaskState>(task, "NSURLSessionTask");
        std::shared_ptr<HttpExchange> exchange;
        std::shared_ptr<Channel> channel;
        bool started;
        {
            std::lock_guard lock(state->transfer->mutex);
            if (state->transfer->cancelled) return;
            state->transfer->cancelled = true;
            exchange = state->transfer->exchange;
            channel = state->transfer->channel;
        }
        state->transfer->cv.notify_all();
        if (state->socket) state->socket->cv.notify_all();
        if (channel) channel->close();
        { std::lock_guard lock(state->mutex); started = state->started; }
        if (state->status.load() == static_cast<std::int64_t>(TaskStatus::completed)) return;
        state->status = static_cast<std::int64_t>(TaskStatus::canceling);
        if (exchange) exchange->cancel();
        if (!started) {
            // Never resumed: complete right away with NSURLErrorCancelled.
            const auto session = state->session_state.lock();
            if (!session) return;
            {
                std::lock_guard lock(session->mutex);
                if (!session->tasks.insert(task).second) return;
            }
            self->b->retain(task);
            if (state->socket) { std::lock_guard lock(state->socket->mutex); state->socket->done = true; }
            self->finish(session, state->session, task, state, self->task_error(state, url_error::cancelled, "cancelled"), {}, {});
        }
    };
    b.method(ss, "invalidateAndCancel", [self, session, cancel_task](CpuState& s, GuestMemory&) {
        const auto state = session(s.x[0]);
        if (state->shared) return;   // the shared session cannot be invalidated
        std::vector<Address> tasks;
        bool idle;
        {
            std::lock_guard lock(state->mutex);
            if (state->finishing || state->invalidated) return;
            state->finishing = true;
            tasks.assign(state->tasks.begin(), state->tasks.end());
            idle = tasks.empty();
        }
        for (const auto task : tasks) cancel_task(task);
        if (idle) {
            const auto object = s.x[0];
            self->deliver(state, [self, state, object] { self->become_invalid(state, object); });
        }
    }, false, "v@:");
    b.method(ss, "finishTasksAndInvalidate", [self, session](CpuState& s, GuestMemory&) {
        const auto state = session(s.x[0]);
        if (state->shared) return;
        bool idle;
        {
            std::lock_guard lock(state->mutex);
            if (state->finishing || state->invalidated) return;
            state->finishing = true;
            idle = state->tasks.empty();
        }
        if (idle) {
            const auto object = s.x[0];
            self->deliver(state, [self, state, object] { self->become_invalid(state, object); });
        }
    }, false, "v@:");
    b.method(ss, "getTasksWithCompletionHandler:", [self, session](CpuState& s, GuestMemory&) {
        const auto state = session(s.x[0]);
        std::vector<Address> data, upload, download;
        {
            std::lock_guard lock(state->mutex);
            for (const auto task : state->tasks) {
                const auto value = self->b->objc.find_host_state<TaskState>(task);
                (value->kind == TaskKind::download ? download : value->kind == TaskKind::upload ? upload : data).push_back(task);
            }
        }
        const auto block = self->b->block_copy(s.x[2]);
        const auto arrays = std::vector<Address>{self->b->array(data), self->b->array(upload), self->b->array(download)};
        self->deliver(state, [self, block, arrays] {
            self->b->invoke_block(block, {arrays[0], arrays[1], arrays[2]});
            self->b->block_release(block);
            self->b->release_all(arrays);
        });
    }, false, "v@:@?");

    // ---- tasks -------------------------------------------------------------------------------------------------
    const auto tk = self->task_class;
    const auto task_state = [self](Address object) { return self->require<TaskState>(object, "NSURLSessionTask"); };
    b.method(tk, "dealloc", [self, tk](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<TaskState>(s.x[0])) {
            std::vector<Address> objects;
            {
                std::lock_guard lock(state->mutex);
                objects = {std::exchange(state->session, 0), std::exchange(state->original, 0), std::exchange(state->current, 0),
                           std::exchange(state->response, 0), std::exchange(state->error, 0), std::exchange(state->description, 0)};
            }
            if (const auto completion = std::exchange(state->completion, 0)) self->b->block_release(completion);
            self->b->release_all(objects);
        }
        static_cast<void>(self->b->objc.send_super(s.x[0], tk, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(tk, "resume", [self, task_state](CpuState& s, GuestMemory&) {
        const auto state = task_state(s.x[0]);
        if (state->status.load() >= static_cast<std::int64_t>(TaskStatus::canceling)) return;
        {
            std::lock_guard lock(state->transfer->mutex);
            state->transfer->suspended = false;
        }
        state->transfer->cv.notify_all();
        bool start = false;
        {
            std::lock_guard lock(state->mutex);
            if (!state->started) { state->started = true; start = true; }
        }
        state->status = static_cast<std::int64_t>(TaskStatus::running);
        if (!start) return;
        const auto session = state->session_state.lock();
        if (!session) security::fail("NSURLSessionTask outlived its session");
        {
            std::lock_guard lock(session->mutex);
            session->tasks.insert(s.x[0]);
        }
        const auto task = self->b->retain(s.x[0]);   // released when the completion has been delivered
        const auto worker = self->b->call(security::libsystem_library, "_dispatch_get_global_queue", {0, 0});
        self->b->dispatch_async(worker, [self, task] { self->run(task); });
    }, false, "v@:");
    b.method(tk, "suspend", [task_state](CpuState& s, GuestMemory&) {
        const auto state = task_state(s.x[0]);
        if (state->status.load() >= static_cast<std::int64_t>(TaskStatus::canceling)) return;
        {
            std::lock_guard lock(state->transfer->mutex);
            state->transfer->suspended = true;
        }
        state->status = static_cast<std::int64_t>(TaskStatus::suspended);
    }, false, "v@:");
    b.method(tk, "cancel", [cancel_task](CpuState& s, GuestMemory&) { cancel_task(s.x[0]); }, false, "v@:");
    b.method(tk, "state", [task_state](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(task_state(s.x[0])->status.load()); }, false, "q@:");
    b.method(tk, "taskIdentifier", [task_state](CpuState& s, GuestMemory&) { s.x[0] = task_state(s.x[0])->identifier; }, false, "Q@:");
    const std::pair<const char*, Address TaskState::*> objects[] = {
        {"originalRequest", &TaskState::original}, {"currentRequest", &TaskState::current}, {"response", &TaskState::response},
        {"error", &TaskState::error}, {"taskDescription", &TaskState::description}};
    for (const auto& [name, member] : objects)
        b.method(tk, name, [task_state, member](CpuState& s, GuestMemory&) {
            const auto state = task_state(s.x[0]);
            std::lock_guard lock(state->mutex);
            s.x[0] = (*state).*member;
        });
    b.method(tk, "setTaskDescription:", [self, task_state](CpuState& s, GuestMemory&) {
        const auto state = task_state(s.x[0]);
        const auto copy = s.x[2] ? self->b->cf.copy(s.x[2]) : 0;
        std::lock_guard lock(state->mutex);
        self->b->release(std::exchange(state->description, copy));
    }, false, "v@:@");
    const std::pair<const char*, std::atomic<std::int64_t> TaskState::*> counts[] = {
        {"countOfBytesReceived", &TaskState::received}, {"countOfBytesSent", &TaskState::sent},
        {"countOfBytesExpectedToReceive", &TaskState::expected_receive}, {"countOfBytesExpectedToSend", &TaskState::expected_send}};
    for (const auto& [name, member] : counts)
        b.method(tk, name, [task_state, member](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(((*task_state(s.x[0])).*member).load()); }, false, "q@:");
    b.method(tk, "priority", [task_state](CpuState& s, GuestMemory&) {
        s.v[0] = {std::bit_cast<std::uint32_t>(static_cast<float>(task_state(s.x[0])->priority)), 0};
    }, false, "f@:");
    b.method(tk, "setPriority:", [task_state](CpuState& s, GuestMemory&) {
        task_state(s.x[0])->priority = std::bit_cast<float>(static_cast<std::uint32_t>(s.v[0][0]));
    }, false, "v@:f");

    // ---- challenges, protection spaces and credentials --------------------------------------------------------------
    const auto ch = self->challenge_class, sp = self->space_class, cr = self->credential_class;
    const auto challenge = [self](Address object) { return self->require<ChallengeState>(object, "NSURLAuthenticationChallenge"); };
    b.method(ch, "dealloc", [self, ch](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<ChallengeState>(s.x[0]))
            self->b->release_all({std::exchange(state->space, 0), std::exchange(state->credential, 0), std::exchange(state->failure, 0),
                                  std::exchange(state->error, 0)});
        static_cast<void>(self->b->objc.send_super(s.x[0], ch, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(ch, "protectionSpace", [challenge](CpuState& s, GuestMemory&) { s.x[0] = challenge(s.x[0])->space; });
    b.method(ch, "proposedCredential", [challenge](CpuState& s, GuestMemory&) { s.x[0] = challenge(s.x[0])->credential; });
    b.method(ch, "previousFailureCount", [challenge](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(challenge(s.x[0])->failures); }, false, "q@:");
    b.method(ch, "failureResponse", [challenge](CpuState& s, GuestMemory&) { s.x[0] = challenge(s.x[0])->failure; });
    b.method(ch, "error", [challenge](CpuState& s, GuestMemory&) { s.x[0] = challenge(s.x[0])->error; });
    b.method(ch, "sender", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });

    const auto space = [self](Address object) { return self->require<SpaceState>(object, "NSURLProtectionSpace"); };
    b.method(sp, "initWithHost:port:protocol:realm:authenticationMethod:", [self](CpuState& s, GuestMemory&) {
        auto state = std::make_shared<SpaceState>();
        state->host = self->b->text(s.x[2]);
        state->port = static_cast<std::int64_t>(s.x[3]);
        state->protocol = s.x[4] ? self->b->text(s.x[4]) : std::string{};
        state->realm = s.x[5] ? self->b->text(s.x[5]) : std::string{};
        state->method = s.x[6] ? self->b->text(s.x[6]) : std::string("NSURLAuthenticationMethodDefault");
        static_cast<void>(self->b->objc.host_state<SpaceState>(s.x[0], [&] { return state; }));
    }, false, "@@:@q@@@");
    b.method(sp, "dealloc", [self, sp](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<SpaceState>(s.x[0])) self->b->release(std::exchange(state->trust, 0));
        static_cast<void>(self->b->objc.send_super(s.x[0], sp, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    const auto space_text = [self, space](const char* name, std::string SpaceState::*member, bool nil_when_empty) {
        self->b->method(self->space_class, name, [self, space, member, nil_when_empty](CpuState& s, GuestMemory&) {
            const auto value = (*space(s.x[0])).*member;
            s.x[0] = nil_when_empty && value.empty() ? 0 : self->autoreleased_string(value);
        });
    };
    space_text("host", &SpaceState::host, false);
    space_text("protocol", &SpaceState::protocol, true);
    space_text("realm", &SpaceState::realm, true);
    space_text("authenticationMethod", &SpaceState::method, false);
    space_text("proxyType", &SpaceState::proxy_type, true);
    b.method(sp, "port", [space](CpuState& s, GuestMemory&) { s.x[0] = static_cast<Address>(space(s.x[0])->port); }, false, "q@:");
    b.method(sp, "serverTrust", [space](CpuState& s, GuestMemory&) { s.x[0] = space(s.x[0])->trust; });
    b.method(sp, "isProxy", [space](CpuState& s, GuestMemory&) { s.x[0] = space(s.x[0])->proxy; }, false, "B@:");
    b.method(sp, "receivesCredentialSecurely", [space](CpuState& s, GuestMemory&) {
        const auto v = space(s.x[0]);
        s.x[0] = v->protocol == "https" || v->method == "NSURLAuthenticationMethodHTTPDigest" || v->method == "NSURLAuthenticationMethodNTLM" ||
            v->method == "NSURLAuthenticationMethodNegotiate" || v->method == "NSURLAuthenticationMethodServerTrust";
    }, false, "B@:");
    b.method(sp, "distinguishedNames", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    b.method(sp, "isEqual:", [self](CpuState& s, GuestMemory&) {
        const auto left = self->b->objc.find_host_state<SpaceState>(s.x[0]);
        const auto right = s.x[2] ? self->b->objc.find_host_state<SpaceState>(s.x[2]) : nullptr;
        s.x[0] = s.x[0] == s.x[2] || (left && right && Loading::key_of(*left) == Loading::key_of(*right));
    }, false, "B@:@");
    b.method(sp, "hash", [space](CpuState& s, GuestMemory&) {
        const auto v = space(s.x[0]);
        s.x[0] = std::hash<std::string>{}(v->host) ^ (static_cast<Address>(v->port) << 1) ^ std::hash<std::string>{}(v->realm);
    }, false, "Q@:");
    b.method(sp, "copyWithZone:", [self](CpuState& s, GuestMemory&) { s.x[0] = self->b->retain(s.x[0]); }, false, "@@:^v");

    const auto credential = [self](Address object) { return self->require<CredentialState>(object, "NSURLCredential"); };
    const auto trust_credential = [self](Address object, Address trust) {
        auto state = std::make_shared<CredentialState>();
        state->trust = self->b->retain(trust);
        static_cast<void>(self->b->objc.host_state<CredentialState>(object, [&] { return state; }));
    };
    const auto user_credential = [self](Address object, Address user, Address password, std::uint64_t persistence) {
        auto state = std::make_shared<CredentialState>();
        state->user = user ? self->b->text(user) : std::string{};
        state->has_password = password != 0;
        state->password = password ? self->b->text(password) : std::string{};
        state->persistence = persistence;
        static_cast<void>(self->b->objc.host_state<CredentialState>(object, [&] { return state; }));
    };
    b.method(cr, "credentialForTrust:", [self, trust_credential](CpuState& s, GuestMemory&) {
        const auto object = self->b->objc.allocate(self->credential_class);
        trust_credential(object, s.x[2]);
        s.x[0] = self->b->autorelease(object);
    }, true);
    b.method(cr, "initWithTrust:", [trust_credential](CpuState& s, GuestMemory&) { trust_credential(s.x[0], s.x[2]); });
    b.method(cr, "credentialWithUser:password:persistence:", [self, user_credential](CpuState& s, GuestMemory&) {
        const auto object = self->b->objc.allocate(self->credential_class);
        user_credential(object, s.x[2], s.x[3], s.x[4]);
        s.x[0] = self->b->autorelease(object);
    }, true, "@@:@@Q");
    b.method(cr, "initWithUser:password:persistence:", [user_credential](CpuState& s, GuestMemory&) {
        user_credential(s.x[0], s.x[2], s.x[3], s.x[4]);
    }, false, "@@:@@Q");
    for (const auto* name : {"credentialWithIdentity:certificates:persistence:", "initWithIdentity:certificates:persistence:"})
        b.method(cr, name, [](CpuState&, GuestMemory&) { security::unsupported("client certificate (identity) URL credentials"); },
                 std::string_view(name).starts_with("credential"));
    b.method(cr, "dealloc", [self, cr](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<CredentialState>(s.x[0])) self->b->release(std::exchange(state->trust, 0));
        static_cast<void>(self->b->objc.send_super(s.x[0], cr, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(cr, "user", [self, credential](CpuState& s, GuestMemory&) {
        const auto v = credential(s.x[0]);
        s.x[0] = v->trust ? 0 : self->autoreleased_string(v->user);
    });
    b.method(cr, "password", [self, credential](CpuState& s, GuestMemory&) {
        const auto v = credential(s.x[0]);
        s.x[0] = v->has_password ? self->autoreleased_string(v->password) : 0;
    });
    b.method(cr, "hasPassword", [credential](CpuState& s, GuestMemory&) { s.x[0] = credential(s.x[0])->has_password; }, false, "B@:");
    b.method(cr, "persistence", [credential](CpuState& s, GuestMemory&) { s.x[0] = credential(s.x[0])->persistence; }, false, "Q@:");
    b.method(cr, "identity", [](CpuState& s, GuestMemory&) { s.x[0] = 0; });
    b.method(cr, "certificates", [self](CpuState& s, GuestMemory&) { s.x[0] = self->b->autorelease(self->b->array({})); });
    b.method(cr, "copyWithZone:", [self](CpuState& s, GuestMemory&) { s.x[0] = self->b->retain(s.x[0]); }, false, "@@:^v");

    // ---- stream and WebSocket tasks -----------------------------------------------------------------------------
    const auto socket_of = [self](Address task) {
        const auto state = self->require<TaskState>(task, "NSURLSessionTask");
        if (!state->socket) security::fail("not a stream or WebSocket task");
        return state;
    };
    b.method(ss, "streamTaskWithHostName:port:", [self](CpuState& s, GuestMemory&) {
        const auto host = s.x[2] ? self->b->maybe_text(s.x[2]) : std::nullopt;
        if (!host || host->empty() || s.x[3] == 0 || s.x[3] > 65535) security::fail("NSInvalidArgumentException: streamTaskWithHostName:port: needs a host and a port");
        const auto task = self->create_task(s.x[0], TaskKind::stream, 0, 0, std::nullopt);
        const auto state = self->require<TaskState>(task, "NSURLSessionTask");
        state->socket->host = *host;
        state->socket->port = static_cast<std::uint16_t>(s.x[3]);
        s.x[0] = self->b->autorelease(task);
    }, false, "@@:@q");
    b.method(ss, "streamTaskWithNetService:", [](CpuState&, GuestMemory&) { security::unsupported("NSURLSessionStreamTask to an NSNetService"); });
    const auto web_socket_task = [self](Address session_object, Address request, Address protocols) {
        const auto task = self->create_task(session_object, TaskKind::web_socket, request, 0, std::nullopt);
        const auto state = self->require<TaskState>(task, "NSURLSessionTask");
        if (protocols && self->b->is_array(protocols))
            for (const auto item : self->b->cf.array_values(protocols))
                if (const auto name = self->b->maybe_text(item)) state->socket->protocols.push_back(*name);
        return self->b->autorelease(task);
    };
    b.method(ss, "webSocketTaskWithURL:", [self, web_socket_task](CpuState& s, GuestMemory&) {
        const auto request = self->make_request(self->request_class, s.x[2], 0, 60);
        s.x[0] = web_socket_task(s.x[0], request, 0);
        self->b->release(request);
    });
    b.method(ss, "webSocketTaskWithURL:protocols:", [self, web_socket_task](CpuState& s, GuestMemory&) {
        const auto request = self->make_request(self->request_class, s.x[2], 0, 60);
        s.x[0] = web_socket_task(s.x[0], request, s.x[3]);
        self->b->release(request);
    }, false, "@@:@@");
    b.method(ss, "webSocketTaskWithRequest:", [web_socket_task](CpuState& s, GuestMemory&) { s.x[0] = web_socket_task(s.x[0], s.x[2], 0); });

    const auto st_class = self->stream_task_class, ws = self->web_socket_task_class;
    b.method(st_class, "readDataOfMinLength:maxLength:timeout:completionHandler:", [self, socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        if (!s.x[4]) security::fail("NSInvalidArgumentException: readDataOfMinLength:maxLength:timeout:completionHandler: needs a handler");
        if (s.x[3] == 0 || s.x[2] > s.x[3]) security::fail("NSInvalidArgumentException: readDataOfMinLength: over maxLength:");
        SocketTask::Read read{s.x[2], s.x[3], d_arg(s, 0), self->b->block_copy(s.x[4])};
        bool done;
        { std::lock_guard lock(state->socket->mutex); done = state->socket->done; if (!done) state->socket->reads.push_back(read); }
        state->socket->cv.notify_all();
        if (done) {
            const auto session = state->session_state.lock();
            const auto error = self->posix_error(57, "Socket is not connected");
            if (session) self->complete_block(session, read.block, [self, error](Address block) { static_cast<void>(self->b->invoke_block(block, {0, 1, error})); }, {error});
        }
    }, false, "v@:QQd@?");
    b.method(st_class, "writeData:timeout:completionHandler:", [self, socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        if (!s.x[2] || !s.x[3]) security::fail("NSInvalidArgumentException: writeData:timeout:completionHandler: needs data and a handler");
        SocketTask::Write write{SocketTask::Write::Kind::data, self->b->bytes(s.x[2]), d_arg(s, 0), self->b->block_copy(s.x[3])};
        bool refused;
        { std::lock_guard lock(state->socket->mutex); refused = state->socket->done || state->socket->write_closed; if (!refused) state->socket->writes.push_back(write); }
        state->socket->cv.notify_all();
        if (refused) {
            const auto session = state->session_state.lock();
            const auto error = self->posix_error(57, "Socket is not connected");
            if (session) self->complete_block(session, write.block, [self, error](Address block) { static_cast<void>(self->b->invoke_block(block, {error})); }, {error});
        }
    }, false, "v@:@d@?");
    b.method(st_class, "closeWrite", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        { std::lock_guard lock(state->socket->mutex); state->socket->writes.push_back({SocketTask::Write::Kind::close_write, {}, 0, 0}); }
        state->socket->cv.notify_all();
    }, false, "v@:");
    b.method(st_class, "closeRead", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        { std::lock_guard lock(state->socket->mutex); state->socket->read_closed = true; }
        state->socket->cv.notify_all();
    }, false, "v@:");
    b.method(st_class, "startSecureConnection", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        {
            std::lock_guard lock(state->socket->mutex);
            if (!state->socket->open && state->socket->writes.empty() && state->socket->reads.empty()) state->socket->secure_first = true;
            else state->socket->writes.push_back({SocketTask::Write::Kind::secure, {}, 0, 0});
        }
        state->socket->cv.notify_all();
    }, false, "v@:");
    b.method(st_class, "stopSecureConnection", [](CpuState&, GuestMemory&) { security::unsupported("-[NSURLSessionStreamTask stopSecureConnection]"); }, false, "v@:");
    b.method(st_class, "captureStreams", [](CpuState&, GuestMemory&) { security::unsupported("-[NSURLSessionStreamTask captureStreams]"); }, false, "v@:");

    // WebSocket messages.
    const auto wm = self->web_socket_message_class;
    const auto message_state = [self](Address object) { return self->require<MessageState>(object, "NSURLSessionWebSocketMessage"); };
    b.method(wm, "initWithData:", [self](CpuState& s, GuestMemory&) {
        if (!s.x[2]) security::fail("NSInvalidArgumentException: -[NSURLSessionWebSocketMessage initWithData:] needs data");
        auto state = std::make_shared<MessageState>();
        state->type = 0;
        state->value = self->b->objc.send(s.x[2], "copy").x0;
        static_cast<void>(self->b->objc.host_state<MessageState>(s.x[0], [&] { return state; }));
    });
    b.method(wm, "initWithString:", [self](CpuState& s, GuestMemory&) {
        if (!s.x[2]) security::fail("NSInvalidArgumentException: -[NSURLSessionWebSocketMessage initWithString:] needs a string");
        auto state = std::make_shared<MessageState>();
        state->type = 1;
        state->value = self->b->objc.send(s.x[2], "copy").x0;
        static_cast<void>(self->b->objc.host_state<MessageState>(s.x[0], [&] { return state; }));
    });
    b.method(wm, "type", [message_state](CpuState& s, GuestMemory&) { s.x[0] = message_state(s.x[0])->type; }, false, "q@:");
    b.method(wm, "data", [message_state](CpuState& s, GuestMemory&) { const auto v = message_state(s.x[0]); s.x[0] = v->type == 0 ? v->value : 0; });
    b.method(wm, "string", [message_state](CpuState& s, GuestMemory&) { const auto v = message_state(s.x[0]); s.x[0] = v->type == 1 ? v->value : 0; });
    b.method(wm, "dealloc", [self, wm](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<MessageState>(s.x[0])) self->b->release(std::exchange(state->value, 0));
        static_cast<void>(self->b->objc.send_super(s.x[0], wm, self->b->objc.selector("dealloc")));
    }, false, "v@:");

    // WebSocket tasks.
    const auto queue_outgoing = [self](const std::shared_ptr<TaskState>& state, SocketTask::Outgoing outgoing) {
        bool refused;
        {
            std::lock_guard lock(state->socket->mutex);
            refused = state->socket->done || state->socket->close_sent;
            if (!refused) state->socket->outgoing.push_back(outgoing);
        }
        state->socket->cv.notify_all();
        if (refused) {
            const auto session = state->session_state.lock();
            const auto error = self->posix_error(57, "Socket is not connected");
            if (session) self->complete_block(session, outgoing.block, [self, error](Address block) { static_cast<void>(self->b->invoke_block(block, {error})); }, {error});
        }
    };
    b.method(ws, "sendMessage:completionHandler:", [self, socket_of, message_state, queue_outgoing](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        const auto message = message_state(s.x[2]);
        SocketTask::Outgoing outgoing;
        if (message->type == 1) {
            const auto text = self->b->text(message->value);
            outgoing.opcode = websocket::Opcode::text;
            outgoing.payload.assign(text.begin(), text.end());
        } else {
            outgoing.opcode = websocket::Opcode::binary;
            outgoing.payload = self->b->bytes(message->value);
        }
        outgoing.block = s.x[3] ? self->b->block_copy(s.x[3]) : 0;
        queue_outgoing(state, std::move(outgoing));
    }, false, "v@:@@?");
    b.method(ws, "sendPingWithPongReceiveHandler:", [self, socket_of, queue_outgoing](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        queue_outgoing(state, {websocket::Opcode::ping, {}, s.x[2] ? self->b->block_copy(s.x[2]) : 0, true});
    }, false, "v@:@?");
    b.method(ws, "receiveMessageWithCompletionHandler:", [self, socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        if (!s.x[2]) security::fail("NSInvalidArgumentException: receiveMessageWithCompletionHandler: needs a handler");
        const auto handler = self->b->block_copy(s.x[2]);
        Address message_handler{};
        std::pair<bool, Bytes> message;
        bool done;
        {
            std::lock_guard lock(state->socket->mutex);
            done = state->socket->done;
            if (!done) {
                if (!state->socket->messages.empty()) {
                    message = std::move(state->socket->messages.front());
                    state->socket->messages.pop_front();
                    message_handler = handler;
                } else {
                    state->socket->receivers.push_back(handler);
                }
            }
        }
        const auto session = state->session_state.lock();
        if (!session) return;
        if (done) {
            const auto error = self->posix_error(57, "Socket is not connected");
            self->complete_block(session, handler, [self, error](Address block) { static_cast<void>(self->b->invoke_block(block, {0, error})); }, {error});
        } else if (message_handler) {
            auto value = std::make_shared<MessageState>();
            value->type = message.first ? 1 : 0;
            value->value = message.first ? self->b->string(std::string(message.second.begin(), message.second.end())) : self->b->data(message.second);
            const auto object = self->b->objc.allocate(self->web_socket_message_class);
            static_cast<void>(self->b->objc.host_state<MessageState>(object, [&] { return value; }));
            self->complete_block(session, message_handler, [self, object](Address block) { static_cast<void>(self->b->invoke_block(block, {object, 0})); }, {object});
        }
    }, false, "v@:@?");
    b.method(ws, "cancelWithCloseCode:reason:", [self, socket_of, cancel_task](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        const auto code = static_cast<std::uint16_t>(s.x[2]);
        const auto reason = s.x[3] ? self->b->bytes(s.x[3]) : Bytes{};
        bool open;
        {
            std::lock_guard lock(state->socket->mutex);
            open = state->socket->open && !state->socket->done && !state->socket->close_sent;
            state->socket->close_code = code;
            state->socket->close_reason = reason;
            if (open) {
                state->socket->close_sent = true;
                state->socket->outgoing.push_back({websocket::Opcode::close,
                    websocket::close_payload(code, std::string_view(reinterpret_cast<const char*>(reason.data()), reason.size())), 0, false});
            }
        }
        state->socket->cv.notify_all();
        if (!open) { cancel_task(s.x[0]); return; }
        // The server's close ends the task; if it does not answer within 5 s, the connection is cut.
        const auto task = self->b->retain(s.x[0]);
        self->b->dispatch_async(self->b->call(security::libsystem_library, "_dispatch_get_global_queue", {0, 0}), [self, task, state] {
            {
                std::unique_lock lock(state->socket->mutex);
                state->socket->cv.wait_for(lock, std::chrono::seconds(5), [&] { return state->socket->done; });
            }
            std::shared_ptr<Channel> channel;
            { std::lock_guard lock(state->transfer->mutex); channel = state->transfer->channel; }
            bool done;
            { std::lock_guard lock(state->socket->mutex); done = state->socket->done; state->socket->close_received = true; }
            if (!done && channel) channel->close();   // the reader ends the task (a clean close)
            self->b->release(task);
        });
    }, false, "v@:q@");
    b.method(ws, "maximumMessageSize", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        std::lock_guard lock(state->socket->mutex);
        s.x[0] = state->socket->maximum_message;
    }, false, "q@:");
    b.method(ws, "setMaximumMessageSize:", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        std::lock_guard lock(state->socket->mutex);
        if (state->socket->open) security::fail("NSInternalInconsistencyException: maximumMessageSize is set before the task resumes");
        state->socket->maximum_message = s.x[2];
    }, false, "v@:q");
    b.method(ws, "closeCode", [socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        std::lock_guard lock(state->socket->mutex);
        s.x[0] = static_cast<Address>(state->socket->close_code);
    }, false, "q@:");
    b.method(ws, "closeReason", [self, socket_of](CpuState& s, GuestMemory&) {
        const auto state = socket_of(s.x[0]);
        Bytes reason;
        { std::lock_guard lock(state->socket->mutex); reason = state->socket->close_reason; }
        s.x[0] = reason.empty() ? 0 : self->b->autorelease(self->b->data(reason));
    });

    // ---- NSURLProtocol ----------------------------------------------------------------------------------------
    const auto pr = self->protocol_class, pc = self->protocol_client_class;
    const auto protocol_state = [self](Address object) { return self->require<ProtocolState>(object, "NSURLProtocol"); };
    b.method(pr, "registerClass:", [self](CpuState& s, GuestMemory&) {
        CallRegs registers;
        registers.x[2] = self->protocol_class;
        if (!s.x[2] || !(self->b->objc.send(s.x[2], "isSubclassOfClass:", registers).x0 & 0xff)) { s.x[0] = 0; return; }
        std::lock_guard lock(self->protocols_mutex);
        if (std::find(self->registered_protocols.begin(), self->registered_protocols.end(), s.x[2]) == self->registered_protocols.end())
            self->registered_protocols.push_back(s.x[2]);
        s.x[0] = 1;
    }, true, "B@:#");
    b.method(pr, "unregisterClass:", [self](CpuState& s, GuestMemory&) {
        std::lock_guard lock(self->protocols_mutex);
        std::erase(self->registered_protocols, s.x[2]);
    }, true, "v@:#");
    b.method(pr, "canInitWithRequest:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true, "B@:@");
    b.method(pr, "canInitWithTask:", [self](CpuState& s, GuestMemory&) {
        CallRegs registers;
        registers.x[2] = s.x[2] ? self->b->objc.send(s.x[2], "currentRequest").x0 : 0;
        s.x[0] = self->b->objc.send(s.x[0], "canInitWithRequest:", registers).x0 & 0xff;
    }, true, "B@:@");
    b.method(pr, "canonicalRequestForRequest:", [](CpuState& s, GuestMemory&) { s.x[0] = s.x[2]; }, true);
    b.method(pr, "requestIsCacheEquivalent:toRequest:", [self](CpuState& s, GuestMemory&) {
        const auto key = [self](Address request) -> std::optional<std::pair<std::string, std::string>> {
            const auto value = request ? self->b->objc.find_host_state<RequestState>(request) : nullptr;
            if (!value) return std::nullopt;
            std::lock_guard lock(value->mutex);
            const auto text = value->url ? self->b->maybe_text(self->b->objc.send(value->url, "absoluteString").x0) : std::nullopt;
            return std::make_pair(text.value_or(""), value->method);
        };
        const auto left = key(s.x[2]), right = key(s.x[3]);
        s.x[0] = left && right && *left == *right;
    }, true, "B@:@@");
    const auto property_name = [self](Address key) {
        const auto text = key ? self->b->maybe_text(key) : std::nullopt;
        if (!text) security::fail("NSInvalidArgumentException: NSURLProtocol request properties need an NSString key");
        return *text;
    };
    b.method(pr, "propertyForKey:inRequest:", [self, property_name](CpuState& s, GuestMemory&) {
        const auto value = self->require<RequestState>(s.x[3], "NSURLRequest");
        const auto name = property_name(s.x[2]);
        std::lock_guard lock(value->mutex);
        const auto found = value->properties.find(name);
        s.x[0] = found == value->properties.end() ? 0 : found->second;
    }, true, "@@:@@");
    b.method(pr, "setProperty:forKey:inRequest:", [self, property_name](CpuState& s, GuestMemory&) {
        if (!self->is_mutable_request(s.x[4])) security::fail("NSInvalidArgumentException: +[NSURLProtocol setProperty:forKey:inRequest:] needs an NSMutableURLRequest");
        const auto value = self->require<RequestState>(s.x[4], "NSURLRequest");
        const auto name = property_name(s.x[3]);
        const auto object = s.x[2] ? self->b->objc.send(s.x[2], "copy").x0 : 0;
        Address previous{};
        {
            std::lock_guard lock(value->mutex);
            auto& slot = value->properties[name];
            previous = std::exchange(slot, object);
            if (!object) value->properties.erase(name);
        }
        self->b->release(previous);
    }, true, "v@:@@@");
    b.method(pr, "removePropertyForKey:inRequest:", [self, property_name](CpuState& s, GuestMemory&) {
        if (!self->is_mutable_request(s.x[3])) security::fail("NSInvalidArgumentException: +[NSURLProtocol removePropertyForKey:inRequest:] needs an NSMutableURLRequest");
        const auto value = self->require<RequestState>(s.x[3], "NSURLRequest");
        const auto name = property_name(s.x[2]);
        Address previous{};
        {
            std::lock_guard lock(value->mutex);
            if (const auto found = value->properties.find(name); found != value->properties.end()) {
                previous = found->second;
                value->properties.erase(found);
            }
        }
        self->b->release(previous);
    }, true, "v@:@@");
    const auto init_protocol = [self](Address object, Address request, Address cached, Address client, Address task) {
        auto state = std::make_shared<ProtocolState>();
        state->request = self->b->objc.send(request, "copy").x0;
        state->cached = self->b->retain(cached);
        state->client = self->b->retain(client);
        state->task = task;
        static_cast<void>(self->b->objc.host_state<ProtocolState>(object, [&] { return state; }));
    };
    b.method(pr, "initWithRequest:cachedResponse:client:", [init_protocol](CpuState& s, GuestMemory&) {
        if (!s.x[2]) security::fail("NSInvalidArgumentException: -[NSURLProtocol initWithRequest:cachedResponse:client:] needs a request");
        init_protocol(s.x[0], s.x[2], s.x[3], s.x[4], 0);
    }, false, "@@:@@@");
    b.method(pr, "initWithTask:cachedResponse:client:", [self](CpuState& s, GuestMemory&) {
        const auto task = s.x[2];
        CallRegs registers;
        registers.x[2] = task ? self->b->objc.send(task, "currentRequest").x0 : 0;
        registers.x[3] = s.x[3]; registers.x[4] = s.x[4];
        const auto object = self->b->objc.send(s.x[0], "initWithRequest:cachedResponse:client:", registers).x0;
        if (const auto state = object ? self->b->objc.find_host_state<ProtocolState>(object) : nullptr) state->task = task;
        s.x[0] = object;
    }, false, "@@:@@@");
    b.method(pr, "dealloc", [self, pr](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<ProtocolState>(s.x[0]))
            self->b->release_all({std::exchange(state->request, 0), std::exchange(state->cached, 0), std::exchange(state->client, 0)});
        static_cast<void>(self->b->objc.send_super(s.x[0], pr, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(pr, "request", [protocol_state](CpuState& s, GuestMemory&) { s.x[0] = protocol_state(s.x[0])->request; });
    b.method(pr, "cachedResponse", [protocol_state](CpuState& s, GuestMemory&) { s.x[0] = protocol_state(s.x[0])->cached; });
    b.method(pr, "client", [protocol_state](CpuState& s, GuestMemory&) { s.x[0] = protocol_state(s.x[0])->client; });
    b.method(pr, "task", [protocol_state](CpuState& s, GuestMemory&) { s.x[0] = protocol_state(s.x[0])->task; });
    b.method(pr, "startLoading", [](CpuState&, GuestMemory&) {
        security::fail("NSInternalInconsistencyException: an NSURLProtocol subclass must override -startLoading");
    }, false, "v@:");
    b.method(pr, "stopLoading", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "v@:");

    // The client (NSURLProtocolClient): each call becomes an event for the load's worker.
    const auto feed_of = [self](Address client) {
        const auto state = self->require<ClientState>(client, "NSURLProtocolClient");
        return state->feed;
    };
    using Kind = ProtocolFeed::Event::Kind;
    b.method(pc, "URLProtocol:didReceiveResponse:cacheStoragePolicy:", [self, feed_of](CpuState& s, GuestMemory&) {
        if (!s.x[3]) security::fail("NSInvalidArgumentException: URLProtocol:didReceiveResponse:cacheStoragePolicy: needs a response");
        self->post(feed_of(s.x[0]), {Kind::response, self->b->retain(s.x[3]), 0, {}, s.x[4]});
    }, false, "v@:@@Q");
    b.method(pc, "URLProtocol:didLoadData:", [self, feed_of](CpuState& s, GuestMemory&) {
        self->post(feed_of(s.x[0]), {Kind::data, 0, 0, s.x[3] ? self->b->bytes(s.x[3]) : Bytes{}, 0});
    }, false, "v@:@@");
    b.method(pc, "URLProtocolDidFinishLoading:", [self, feed_of](CpuState& s, GuestMemory&) {
        self->post(feed_of(s.x[0]), {Kind::finished, 0, 0, {}, 0});
    }, false, "v@:@");
    b.method(pc, "URLProtocol:didFailWithError:", [self, feed_of](CpuState& s, GuestMemory&) {
        const auto error = s.x[3] ? self->b->retain(s.x[3]) : self->url_error(url_error::unknown, "the NSURLProtocol failed", 0);
        self->post(feed_of(s.x[0]), {Kind::failed, error, 0, {}, 0});
    }, false, "v@:@@");
    b.method(pc, "URLProtocol:wasRedirectedToRequest:redirectResponse:", [self, feed_of](CpuState& s, GuestMemory&) {
        if (!s.x[3]) security::fail("NSInvalidArgumentException: URLProtocol:wasRedirectedToRequest:redirectResponse: needs a request");
        const auto request = self->copy_request(s.x[3], self->mutable_request_class);
        self->post(feed_of(s.x[0]), {Kind::redirected, request, self->b->retain(s.x[4]), {}, 0});
    }, false, "v@:@@@");
    b.method(pc, "URLProtocol:cachedResponseIsValid:", [self, feed_of](CpuState& s, GuestMemory&) {
        if (!s.x[3]) security::fail("NSInvalidArgumentException: URLProtocol:cachedResponseIsValid: needs a cached response");
        self->post(feed_of(s.x[0]), {Kind::cached, self->b->retain(s.x[3]), 0, {}, 0});
    }, false, "v@:@@");
    b.method(pc, "URLProtocol:didReceiveAuthenticationChallenge:", [](CpuState&, GuestMemory&) {
        security::unsupported("authentication challenges from NSURLProtocol classes");
    }, false, "v@:@@");
    b.method(pc, "URLProtocol:didCancelAuthenticationChallenge:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, false, "v@:@@");

    // ---- NSURLCredentialStorage ---------------------------------------------------------------------------------
    const auto st = self->credential_storage_class;
    const auto storage = [self](Address object) { return self->require<StorageState>(object, "NSURLCredentialStorage"); };
    b.method(st, "sharedCredentialStorage", [self](CpuState& s, GuestMemory&) { s.x[0] = self->shared_storage(); }, true);
    b.method(st, "init", [self](CpuState& s, GuestMemory&) {
        static_cast<void>(self->b->objc.host_state<StorageState>(s.x[0], [] { return std::make_shared<StorageState>(); }));
    });
    b.method(st, "dealloc", [self, st](CpuState& s, GuestMemory&) {
        if (const auto state = self->b->objc.find_host_state<StorageState>(s.x[0])) {
            std::vector<Address> objects;
            {
                std::lock_guard lock(state->mutex);
                for (auto& [key, entry] : state->spaces) {
                    objects.push_back(entry.space);
                    for (auto& [user, credential] : entry.credentials) objects.push_back(credential);
                }
                state->spaces.clear();
            }
            self->b->release_all(objects);
        }
        static_cast<void>(self->b->objc.send_super(s.x[0], st, self->b->objc.selector("dealloc")));
    }, false, "v@:");
    b.method(st, "credentialsForProtectionSpace:", [self, storage](CpuState& s, GuestMemory&) {
        s.x[0] = self->b->autorelease(self->credentials_of(storage(s.x[0]), s.x[2]));
    });
    b.method(st, "allCredentials", [self, storage](CpuState& s, GuestMemory&) {
        const auto state = storage(s.x[0]);
        std::vector<Address> spaces;
        { std::lock_guard lock(state->mutex); for (const auto& [key, entry] : state->spaces) spaces.push_back(self->b->retain(entry.space)); }
        std::vector<std::pair<Address, Address>> entries;
        for (const auto space_object : spaces)
            if (const auto credentials = self->credentials_of(state, space_object)) entries.emplace_back(space_object, credentials);
        const auto result = self->b->dictionary(entries);
        for (const auto& [key, value] : entries) self->b->release(value);
        self->b->release_all(spaces);
        s.x[0] = self->b->autorelease(result);
    });
    const auto set_credential = [self, storage](Address object, Address credential, Address space_object, bool make_default) {
        const auto value = credential ? self->b->objc.find_host_state<CredentialState>(credential) : nullptr;
        // Credentials that persist for no time are not kept (NSURLCredentialPersistenceNone).
        if (!value || value->persistence == 0) return;
        self->store_credential(storage(object), object, credential, space_object, make_default);
    };
    b.method(st, "setCredential:forProtectionSpace:", [set_credential](CpuState& s, GuestMemory&) {
        set_credential(s.x[0], s.x[2], s.x[3], false);
    }, false, "v@:@@");
    b.method(st, "setCredential:forProtectionSpace:task:", [set_credential](CpuState& s, GuestMemory&) {
        set_credential(s.x[0], s.x[2], s.x[3], false);
    }, false, "v@:@@@");
    b.method(st, "setDefaultCredential:forProtectionSpace:", [set_credential](CpuState& s, GuestMemory&) {
        set_credential(s.x[0], s.x[2], s.x[3], true);
    }, false, "v@:@@");
    b.method(st, "setDefaultCredential:forProtectionSpace:task:", [set_credential](CpuState& s, GuestMemory&) {
        set_credential(s.x[0], s.x[2], s.x[3], true);
    }, false, "v@:@@@");
    for (const auto* name : {"removeCredential:forProtectionSpace:", "removeCredential:forProtectionSpace:options:",
                             "removeCredential:forProtectionSpace:options:task:"})
        b.method(st, name, [self, storage](CpuState& s, GuestMemory&) {
            self->remove_credential(storage(s.x[0]), s.x[0], s.x[2], s.x[3]);
        }, false, "v@:@@");
    b.method(st, "defaultCredentialForProtectionSpace:", [self, storage](CpuState& s, GuestMemory&) {
        s.x[0] = self->default_object(storage(s.x[0]), s.x[2]);
    });
    // The task variants answer through the completion handler at once.
    b.method(st, "getCredentialsForProtectionSpace:task:completionHandler:", [self, storage](CpuState& s, GuestMemory&) {
        const auto credentials = self->credentials_of(storage(s.x[0]), s.x[2]);
        if (s.x[4]) static_cast<void>(self->b->invoke_block(s.x[4], {credentials}));
        self->b->release(credentials);
    }, false, "v@:@@@?");
    b.method(st, "getDefaultCredentialForProtectionSpace:task:completionHandler:", [self, storage](CpuState& s, GuestMemory&) {
        const auto credential = self->b->retain(self->default_object(storage(s.x[0]), s.x[2]));
        if (s.x[4]) static_cast<void>(self->b->invoke_block(s.x[4], {credential}));
        self->b->release(credential);
    }, false, "v@:@@@?");

    // ---- NSHTTPCookieStorage (the shared object and its accept policy) -----------------------------------------------
    b.method(self->cookie_storage_class, "sharedHTTPCookieStorage", [self](CpuState& s, GuestMemory&) {
        std::lock_guard lock(self->mutex);
        if (!self->shared_cookie_storage)
            self->shared_cookie_storage = self->b->process.objects().create(16, self->cookie_storage_class, ObjectKind::instance, {}, {}, true);
        s.x[0] = self->shared_cookie_storage;
    }, true);
    b.method(self->cookie_storage_class, "cookieAcceptPolicy", [self](CpuState& s, GuestMemory&) { s.x[0] = self->cookie_policy; }, false, "Q@:");
    b.method(self->cookie_storage_class, "setCookieAcceptPolicy:", [self](CpuState& s, GuestMemory&) {
        if (s.x[2] > 2) security::fail("invalid NSHTTPCookieAcceptPolicy");
        self->cookie_policy = s.x[2];
    }, false, "v@:Q");

    // The provider lives as long as the process.
    static std::shared_ptr<Loading> keep;
    keep = self;
}

} // namespace alchemy::gui::network
