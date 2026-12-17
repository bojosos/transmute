// Networking provider tests (owner: v-netsec): network NSURLs and CFURL
// access, NSOperationQueue blocks, CFHTTPMessage, and NSURLSession against a
// local HTTPS server started in-test (SChannel, self-signed certificate):
// trust rejection without a delegate (no request bytes reach the server),
// trust override through the server-trust challenge, redirects, uploads,
// downloads, delegate streaming, HTTP Basic authentication challenges and
// cancellation; HTTPBodyStream uploads, NSURLCredentialStorage (credentials kept
// from challenges, default credentials for challenges the delegate leaves to
// default handling), background configurations, and connectionProxyDictionary
// through an in-test loopback HTTP proxy; NSURLCache (fresh responses served
// from the cache, ETag revalidation, no-store, cache policies, the delegate's
// willCacheResponse:); NSURLProtocol subclasses (a custom scheme loaded on the
// worker and from another thread, failure, a redirect into HTTPS, caching,
// registerClass: for the shared session, request properties); stream tasks
// (a loopback echo server, TLS through startSecureConnection) and WebSocket
// tasks against an in-test server (messages, fragments, ping, both closes),
// and the WebSocket framing. When the
// network is reachable, a real HTTPS request to
// https://example.com is evaluated against the Windows root store.
// CFSocket: accept, data, write and end-of-stream callbacks through the
// run loop against host Winsock peers. Bonjour: dns_sd and NSNetService over
// the Windows DNS-SD client (see test_bonjour).
#include "http.hpp"
#include "websocket.hpp"
#include "mdns.hpp"
#include "tls.hpp"

#include "alchemy/darwin/security/der.hpp"
#include "alchemy/darwin/systemconfiguration/system_configuration.hpp"
#include "alchemy/darwin_dispatch.hpp"
#include "alchemy/darwin_frameworks.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/darwin_threads.hpp"
#include "alchemy/foundation_bridge.hpp"
#include "alchemy/gui/install.hpp"
#include "alchemy/gui/runloop.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/network_policy.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <array>
#include <algorithm>
#include <atomic>
#include <bit>
#include <chrono>
#include <filesystem>
#include <functional>
#include <optional>
#include <iostream>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace alchemy::gui::network {
void set_unicast_servers_for_testing(std::optional<std::vector<host::net::Address>> servers);   // resolver.cpp
} // namespace alchemy::gui::network

namespace {
using Address = std::uint64_t;
using Bytes = std::vector<std::uint8_t>;
namespace sec = alchemy::gui::security;
namespace net = alchemy::gui::network;
using transmute::CpuState;
using transmute::GuestMemory;

void require(bool value, std::string_view message) {
    if (!value) throw std::runtime_error(std::string(message));
}

template <class Predicate>
void eventually(Predicate done, std::string_view message, int seconds = 15) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
    while (!done()) {
        require(std::chrono::steady_clock::now() < until, std::string("timed out: ") + std::string(message));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
}

// ---- the local HTTPS server -------------------------------------------------------------------------

class HttpsServer {
public:
    explicit HttpsServer(const alchemy::host::crypto::Identity* certificate) : certificate_(certificate) {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 16) == 0, "listen failed");
        int size = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] { accept_loop(); });
    }
    ~HttpsServer() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        for (auto& connection : connections_) if (connection.joinable()) connection.join();
        closesocket(listener_);
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    [[nodiscard]] std::string base() const { return "https://localhost:" + std::to_string(port_); }
    std::vector<std::string> requests() { std::lock_guard lock(mutex_); return requests_; }
    std::size_t handshakes() { std::lock_guard lock(mutex_); return handshakes_; }
    int hits(const std::string& request) { std::lock_guard lock(mutex_); return hits_[request]; }
    std::string error() { std::lock_guard lock(mutex_); return error_; }

private:
    void accept_loop() {
        while (!stop_) {
            fd_set set;
            FD_ZERO(&set);
            FD_SET(listener_, &set);
            timeval timeout{0, 50'000};
            if (select(0, &set, nullptr, nullptr, &timeout) <= 0) continue;
            const auto client = accept(listener_, nullptr, nullptr);
            if (client == INVALID_SOCKET) continue;
            std::lock_guard lock(mutex_);
            connections_.emplace_back([this, client] { serve(client); });
        }
    }
    void serve(SOCKET client) {
        struct Close { SOCKET s; ~Close() { closesocket(s); } } close{client};
        try {
            sec::TlsOptions options;
            options.server = true;
            options.certificate = certificate_;
            sec::TlsSession tls(options);
            const sec::TlsRead read = [client](std::uint8_t* buffer, std::size_t size) {
                const auto got = recv(client, reinterpret_cast<char*>(buffer), static_cast<int>(size), 0);
                if (got < 0) return sec::IoResult{sec::IoResult::Kind::error, 0};
                return sec::IoResult{got == 0 ? sec::IoResult::Kind::closed : sec::IoResult::Kind::ok, static_cast<std::size_t>(got)};
            };
            const sec::TlsWrite write = [client](const std::uint8_t* data, std::size_t size) {
                const auto sent = send(client, reinterpret_cast<const char*>(data), static_cast<int>(size), 0);
                if (sent < 0) return sec::IoResult{sec::IoResult::Kind::error, 0};
                return sec::IoResult{sec::IoResult::Kind::ok, static_cast<std::size_t>(sent)};
            };
            if (tls.handshake(read, write) != sec::TlsSession::Status::ok) return;
            { std::lock_guard lock(mutex_); ++handshakes_; }
            // One request per connection (responses carry Connection: close).
            std::string data;
            std::uint8_t buffer[16384];
            std::size_t header_end;
            while ((header_end = data.find("\r\n\r\n")) == std::string::npos) {
                std::size_t got{};
                if (tls.read(read, write, buffer, sizeof(buffer), got) != sec::TlsSession::Status::ok || !got) return;
                data.append(reinterpret_cast<char*>(buffer), got);
            }
            const auto head = data.substr(0, header_end);
            std::string body = data.substr(header_end + 4);
            const auto line_end = head.find("\r\n");
            const auto request_line = head.substr(0, line_end);
            const auto method = request_line.substr(0, request_line.find(' '));
            const auto path = request_line.substr(method.size() + 1, request_line.rfind(' ') - method.size() - 1);
            std::map<std::string, std::string> headers;
            for (std::size_t at = line_end + 2; at < head.size();) {
                auto next = head.find("\r\n", at);
                if (next == std::string::npos) next = head.size();
                const auto line = head.substr(at, next - at);
                const auto colon = line.find(':');
                if (colon != std::string::npos) headers[sec::lower(line.substr(0, colon))] = line.substr(line.find_first_not_of(' ', colon + 1));
                at = next + 2;
            }
            const auto length = headers.contains("content-length") ? std::stoul(headers["content-length"]) : 0UL;
            while (body.size() < length) {
                std::size_t got{};
                if (tls.read(read, write, buffer, sizeof(buffer), got) != sec::TlsSession::Status::ok || !got) return;
                body.append(reinterpret_cast<char*>(buffer), got);
            }
            int hits = 0;   // requests for this method and path so far, this one included
            {
                std::lock_guard lock(mutex_);
                requests_.push_back(method + " " + path + (body.empty() ? "" : " " + body));
                hits = ++hits_[method + " " + path];
            }
            int status = 200;
            std::string reason = "OK", content_type = "text/plain; charset=utf-8", payload, extra;
            if (path == "/hello") payload = "hello world";
            else if (path == "/redirect") { status = 302; reason = "Found"; extra = "Location: /hello\r\n"; }
            else if (path == "/echo") { content_type = "application/octet-stream"; payload = body; }
            else if (path == "/download") {
                content_type = "application/octet-stream";
                extra = "Content-Disposition: attachment; filename=\"payload.bin\"\r\n";
                payload.resize(100000);
                for (std::size_t index = 0; index < payload.size(); ++index) payload[index] = static_cast<char>(index & 0xff);
            } else if (path == "/auth") {
                if (headers["authorization"] == "Basic " + sec::base64_encode(Bytes{'a', 'r', 't', 'i', 's', 't', ':', 's', 'e', 'c', 'r', 'e', 't'}))
                    payload = "authorized";
                else { status = 401; reason = "Unauthorized"; extra = "WWW-Authenticate: Basic realm=\"alchemy\"\r\n"; payload = "denied"; }
            } else if (path == "/auth-stored") {
                if (headers["authorization"] == "Basic " + sec::base64_encode(Bytes{'k', 'e', 'e', 'p', 'e', 'r', ':', 'v', 'a', 'u', 'l', 't'}))
                    payload = "stored ok";
                else { status = 401; reason = "Unauthorized"; extra = "WWW-Authenticate: Basic realm=\"stored\"\r\n"; payload = "denied"; }
            } else if (path == "/cached") {
                extra = "Cache-Control: max-age=600\r\n";
                payload = "cached " + std::to_string(hits);
            } else if (path == "/validated") {
                extra = "Cache-Control: no-cache\r\nETag: \"v1\"\r\n";
                if (headers["if-none-match"] == "\"v1\"") { status = 304; reason = "Not Modified"; }
                else payload = "validated " + std::to_string(hits);
            } else if (path == "/no-store") {
                extra = "Cache-Control: no-store, max-age=600\r\n";
                payload = "no-store " + std::to_string(hits);
            } else if (path == "/slow") {
                for (int index = 0; index < 60 && !stop_; ++index) std::this_thread::sleep_for(std::chrono::milliseconds(50));
                payload = "slow";
            } else { status = 404; reason = "Not Found"; payload = "missing"; }
            const auto response = "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\nContent-Type: " + content_type +
                "\r\nContent-Length: " + std::to_string(payload.size()) + "\r\nConnection: close\r\n" + extra + "\r\n" + payload;
            std::size_t accepted{};
            static_cast<void>(tls.write(write, reinterpret_cast<const std::uint8_t*>(response.data()), response.size(), accepted));
            static_cast<void>(tls.shutdown(write));
        } catch (const std::exception& e) {
            std::lock_guard lock(mutex_);
            error_ = e.what();
        }
    }

    const alchemy::host::crypto::Identity* certificate_;
    SOCKET listener_{INVALID_SOCKET};
    std::uint16_t port_{};
    std::thread thread_;
    std::vector<std::thread> connections_;
    std::atomic<bool> stop_{};
    std::mutex mutex_;
    std::vector<std::string> requests_;
    std::map<std::string, int> hits_;
    std::size_t handshakes_{};
    std::string error_;
};

// ---- the guest side -----------------------------------------------------------------------------------

struct Fixture {
    transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
    alchemy::ProcessContext process{engine, [](unsigned, std::span<const std::uint8_t> bytes) {
        return alchemy::OutputResult{bytes.size(), 0}; }};
    alchemy::DarwinServices services{process};
    alchemy::DarwinThreads threads{(alchemy::install_darwin_dispatch(process), process)};
    alchemy::ObjcRuntime objc{process};
    alchemy::CoreFoundation cf{process};
    alchemy::FoundationBridge foundation{process, objc, cf};

    Fixture() {
        alchemy::install_darwin_frameworks(process, objc, cf);
        alchemy::gui::InstallContext context{process, objc, cf};
        alchemy::gui::install_runloop(context);
        alchemy::gui::install_system_configuration(context);
        alchemy::gui::install_security(context);
        alchemy::gui::install_network(context);
    }
    ~Fixture() {
        try { process.request_exit(0); threads.join_workers(); } catch (...) {}
    }
    Address symbol(std::string_view library, std::string_view name) {
        const auto found = process.resolve(library, name);
        require(found.has_value(), "missing symbol " + std::string(name));
        return found->address;
    }
    Address call(std::string_view library, std::string_view name, std::initializer_list<Address> arguments = {}) {
        return engine.invoke_callback(symbol(library, name), std::span(arguments.begin(), arguments.size()));
    }
    Address core(std::string_view name, std::initializer_list<Address> arguments = {}) { return call(alchemy::core_foundation_library, name, arguments); }
    Address cls(std::string_view name) { const auto value = objc.find_class(name); require(value != 0, "missing class " + std::string(name)); return value; }
    Address send(Address receiver, std::string_view selector, std::initializer_list<Address> arguments = {}) {
        alchemy::CallRegs registers;
        std::size_t index = 2;
        for (const auto argument : arguments) registers.x[index++] = argument;
        return objc.send(receiver, selector, registers).x0;
    }
    Address string(std::string_view text) { return cf.string(text); }
    // A guest call with a double in d0 (the reference engine keeps vector registers across invoke_callback, fx takes a full register image).
    template <class Engine>
    static Address call_d0(Engine& engine, Address function, std::initializer_list<Address> arguments, double d0) {
        if constexpr (requires { engine.set_initial_vector(0, {}); }) {
            engine.set_initial_vector(0, {std::bit_cast<std::uint64_t>(d0), 0});
            return engine.invoke_callback(function, std::span(arguments.begin(), arguments.size()));
        } else {
            alchemy::CallRegs registers;
            std::copy(arguments.begin(), arguments.end(), registers.x.begin());
            registers.set_d(0, d0);
            return engine.invoke_callback_regs(function, registers).x0;
        }
    }
    Address call_d0(std::string_view library, std::string_view name, std::initializer_list<Address> arguments, double d0) {
        return call_d0(engine, symbol(library, name), arguments, d0);
    }
    std::string text(Address object) { return object ? cf.utf8(object) : std::string("(nil)"); }
    Address url(std::string_view text) { const auto value = string(text); const auto result = send(cls("NSURL"), "URLWithString:", {value}); return result; }
    // A compiler-emitted (global) block whose invoke is `invoke`.
    Address block(Address invoke) {
        const auto value = process.allocate_guest(32), descriptor = process.allocate_guest(16);
        engine.write64(descriptor, 0); engine.write64(descriptor + 8, 32);
        engine.write64(value, symbol("/usr/lib/libSystem.B.dylib", "__NSConcreteGlobalBlock"));
        engine.write32(value + 8, 1U << 28); engine.write32(value + 12, 0);
        engine.write64(value + 16, invoke); engine.write64(value + 24, descriptor);
        return value;
    }
};

std::filesystem::path host_path(const std::string& guest) {
    if (guest.starts_with("/Volumes/") && guest.size() > 10) return std::filesystem::path(guest.substr(9, 1) + ":" + guest.substr(10));
    return std::filesystem::path(guest);
}

// Results recorded by completion handlers and the test delegate.
struct Record {
    std::mutex mutex;
    bool done{};
    std::int64_t status{}, error{}, challenges{}, responses{}, invalidated{}, will_cache{};
    Bytes data;
    std::string location_name, response_name;
    std::uintmax_t file_size{};
    void reset() { std::lock_guard lock(mutex); done = false; status = error = challenges = responses = invalidated = will_cache = 0; data.clear(); file_size = 0; }
};

struct Harness {
    Fixture& f;
    Record record;
    bool accept_trust{true};
    bool refuse_cache{};   // willCacheResponse: answers nil
    Address completion{}, download_completion{}, delegate_class{};

    explicit Harness(Fixture& fixture) : f(fixture) {
        const auto b = sec::bridge();
        // (data, response, error)
        completion = f.block(f.process.install_function("test_completion", [this, b](CpuState& s, GuestMemory&) {
            std::lock_guard lock(record.mutex);
            if (s.x[1]) record.data = b->bytes(s.x[1]);
            if (s.x[2] && f.objc.responds(s.x[2], f.objc.selector("statusCode"))) record.status = static_cast<std::int64_t>(f.objc.send(s.x[2], "statusCode").x0);
            if (s.x[3]) record.error = static_cast<std::int64_t>(f.objc.send(s.x[3], "code").x0);
            record.done = true;
            s.x[0] = 0;
        }, "alchemy.test"));
        // (location, response, error)
        download_completion = f.block(f.process.install_function("test_download_completion", [this](CpuState& s, GuestMemory&) {
            std::lock_guard lock(record.mutex);
            if (s.x[1]) {
                std::error_code error;
                record.file_size = std::filesystem::file_size(host_path(f.cf.url_path(s.x[1])), error);
            }
            if (s.x[2]) {
                record.status = static_cast<std::int64_t>(f.objc.send(s.x[2], "statusCode").x0);
                record.response_name = f.text(f.objc.send(s.x[2], "suggestedFilename").x0);
            }
            if (s.x[3]) record.error = static_cast<std::int64_t>(f.objc.send(s.x[3], "code").x0);
            record.done = true;
            s.x[0] = 0;
        }, "alchemy.test"));
        // The delegate: a guest-visible class with host methods.
        delegate_class = f.objc.register_native_class("AlchemyTestURLDelegate", f.cls("NSObject"), 8);
        const auto method = [this](std::string_view selector, transmute::GuestCallHandler handler) {
            static_cast<void>(f.objc.add_native_method(delegate_class, std::string(selector), std::move(handler), false, "v@:@@@@"));
        };
        method("URLSession:didReceiveChallenge:completionHandler:", [this, b](CpuState& s, GuestMemory&) {
            const auto challenge = s.x[3], handler = s.x[4];
            { std::lock_guard lock(record.mutex); ++record.challenges; }
            const auto space = f.objc.send(challenge, "protectionSpace").x0;
            const auto method_name = f.text(f.objc.send(space, "authenticationMethod").x0);
            if (method_name == "NSURLAuthenticationMethodServerTrust" && accept_trust) {
                alchemy::CallRegs registers;
                registers.x[2] = f.objc.send(space, "serverTrust").x0;
                const auto credential = f.objc.send(f.cls("NSURLCredential"), "credentialForTrust:", registers).x0;
                b->invoke_block(handler, {0, credential});
            } else {
                b->invoke_block(handler, {1, 0});   // default handling
            }
            s.x[0] = 0;
        });
        method("URLSession:task:didReceiveChallenge:completionHandler:", [this, b](CpuState& s, GuestMemory&) {
            const auto challenge = s.x[4], handler = s.x[5];
            { std::lock_guard lock(record.mutex); ++record.challenges; }
            const auto space = f.objc.send(challenge, "protectionSpace").x0;
            if (f.text(f.objc.send(space, "authenticationMethod").x0) == "NSURLAuthenticationMethodHTTPBasic" &&
                f.text(f.objc.send(space, "realm").x0) == "alchemy") {
                alchemy::CallRegs registers;
                registers.x[2] = f.string("artist"); registers.x[3] = f.string("secret"); registers.x[4] = 1;
                const auto credential = f.objc.send(f.cls("NSURLCredential"), "credentialWithUser:password:persistence:", registers).x0;
                b->invoke_block(handler, {0, credential});
            } else {
                b->invoke_block(handler, {1, 0});
            }
            s.x[0] = 0;
        });
        method("URLSession:dataTask:didReceiveResponse:completionHandler:", [this, b](CpuState& s, GuestMemory&) {
            {
                std::lock_guard lock(record.mutex);
                ++record.responses;
                if (f.objc.responds(s.x[4], f.objc.selector("statusCode"))) record.status = static_cast<std::int64_t>(f.objc.send(s.x[4], "statusCode").x0);
            }
            // NSURLSessionResponseAllow; the handler takes one argument, so x2
            // is junk the caller left behind (a guest leaves anything there).
            b->invoke_block(s.x[5], {1, 0x18});
            s.x[0] = 0;
        });
        method("URLSession:dataTask:didReceiveData:", [this, b](CpuState& s, GuestMemory&) {
            const auto bytes = b->bytes(s.x[4]);
            std::lock_guard lock(record.mutex);
            record.data.insert(record.data.end(), bytes.begin(), bytes.end());
            s.x[0] = 0;
        });
        method("URLSession:downloadTask:didFinishDownloadingToURL:", [this](CpuState& s, GuestMemory&) {
            std::error_code error;
            std::lock_guard lock(record.mutex);
            record.file_size = std::filesystem::file_size(host_path(f.cf.url_path(s.x[4])), error);
            s.x[0] = 0;
        });
        method("URLSession:dataTask:willCacheResponse:completionHandler:", [this, b](CpuState& s, GuestMemory&) {
            { std::lock_guard lock(record.mutex); ++record.will_cache; }
            b->invoke_block(s.x[5], {refuse_cache ? 0 : s.x[4]});
            s.x[0] = 0;
        });
        method("URLSession:task:didCompleteWithError:", [this](CpuState& s, GuestMemory&) {
            std::lock_guard lock(record.mutex);
            record.error = s.x[4] ? static_cast<std::int64_t>(f.objc.send(s.x[4], "code").x0) : 0;
            record.done = true;
            s.x[0] = 0;
        });
        method("URLSession:didBecomeInvalidWithError:", [this](CpuState& s, GuestMemory&) {
            std::lock_guard lock(record.mutex);
            ++record.invalidated;
            s.x[0] = 0;
        });
    }
    void wait(std::string_view what, int seconds = 15) {
        eventually([&] { std::lock_guard lock(record.mutex); return record.done; }, what, seconds);
    }
    Address delegate() { return f.send(f.send(delegate_class, "alloc"), "init"); }
    Address session(Address delegate) {
        const auto configuration = f.send(f.cls("NSURLSessionConfiguration"), "ephemeralSessionConfiguration");
        return f.send(f.cls("NSURLSession"), "sessionWithConfiguration:delegate:delegateQueue:", {configuration, delegate, 0});
    }
};

void test_urls(Fixture& f) {
    const auto url = f.url("https://user:pw@example.com:8443/a/b%20c.txt?q=1&r=2#frag");
    require(url != 0, "URLWithString: returned nil for an https URL");
    require(f.text(f.send(url, "scheme")) == "https" && f.text(f.send(url, "host")) == "example.com", "scheme / host");
    require(f.core("_CFNumberGetTypeID") && f.send(f.send(url, "port"), "integerValue") == 8443, "port");
    require(f.text(f.send(url, "path")) == "/a/b c.txt" && f.text(f.send(url, "query")) == "q=1&r=2" && f.text(f.send(url, "fragment")) == "frag",
            "path / query / fragment");
    require(f.text(f.send(url, "user")) == "user" && f.text(f.send(url, "password")) == "pw", "user / password");
    require(f.text(f.send(url, "lastPathComponent")) == "b c.txt" && f.text(f.send(url, "pathExtension")) == "txt", "path components");
    require((f.send(url, "isFileURL") & 0xff) == 0, "network URL claims to be a file URL");
    const auto relative = f.string("../d/e?x=1");
    const auto resolved = f.send(f.cls("NSURL"), "URLWithString:relativeToURL:", {relative, url});
    require(f.text(f.send(resolved, "absoluteString")) == "https://user:pw@example.com:8443/d/e?x=1", "relative resolution: " +
            f.text(f.send(resolved, "absoluteString")));
    const auto spaced = f.url("http://example.com/a b");
    require(f.text(f.send(spaced, "absoluteString")) == "http://example.com/a%20b", "invalid characters are percent-encoded");
    const auto appended = f.send(f.url("https://example.com/api"), "URLByAppendingPathComponent:", {f.string("v1 x")});
    require(f.text(f.send(appended, "absoluteString")) == "https://example.com/api/v1%20x", "URLByAppendingPathComponent:");
    // File URLs stay Foundation's.
    const auto file = f.url("file:///tmp/alchemy.txt");
    require(file != 0, "file URL is nil");
    require((f.send(file, "isFileURL") & 0xff) == 1 && f.text(f.send(file, "path")).ends_with("/alchemy.txt"),
            "file URL: " + f.text(f.send(file, "path")));
    // CFURL access.
    const auto text = f.string("http://[fd00::1]:8080/x");
    const auto cfurl = f.core("_CFURLCreateWithString", {0, text, 0});
    const auto host = f.core("_CFURLCopyHostName", {cfurl});
    require(f.text(host) == "fd00::1" && f.core("_CFURLGetPortNumber", {cfurl}) == 8080, "CFURL host / port");
    require(f.text(f.core("_CFURLGetString", {cfurl})) == "http://[fd00::1]:8080/x", "CFURLGetString");
    const auto reference = f.core("_CFURLCreateWithString", {0, f.string("notes/item?view=1#title"), 0});
    require(reference && !f.core("_CFURLCopyScheme", {reference}) && !f.send(reference, "scheme") &&
            f.text(f.core("_CFURLGetString", {reference})) == "notes/item?view=1#title" &&
            f.text(f.send(reference, "path")) == "notes/item", "scheme-less URL reference without a base");
    static_cast<void>(f.core("_CFRelease", {reference}));
    require(f.core("_CFURLCreateWithString", {0, f.string("no scheme here"), 0}) == 0, "unescaped spaces in a CFURL");
    for (const auto object : {host, cfurl, text}) static_cast<void>(f.core("_CFRelease", {object}));
}

void test_operation_queue(Fixture& f) {
    std::atomic<int> ran{};
    std::atomic<std::uint64_t> observed_queue{};
    const auto queue_cls = f.cls("NSOperationQueue");
    const auto main_queue = f.send(queue_cls, "mainQueue");
    require(main_queue != 0, "+[NSOperationQueue mainQueue]");
    require(f.send(queue_cls, "currentQueue") == main_queue, "+[NSOperationQueue currentQueue] on main thread");
    const auto block = f.block(f.process.install_function("test_operation", [&](CpuState& s, GuestMemory&) {
        observed_queue.store(f.objc.send(queue_cls, "currentQueue").x0);
        ++ran;
        s.x[0] = 0;
    }, "alchemy.test"));
    const auto queue = f.send(f.send(queue_cls, "alloc"), "init");
    alchemy::CallRegs one;
    one.x[2] = 1;
    static_cast<void>(f.objc.send(queue, "setMaxConcurrentOperationCount:", one));
    for (int index = 0; index < 3; ++index) static_cast<void>(f.send(queue, "addOperationWithBlock:", {block}));
    static_cast<void>(f.send(queue, "waitUntilAllOperationsAreFinished"));
    require(ran == 3, "NSOperationQueue blocks did not run");
    require(observed_queue.load() == queue, "+[NSOperationQueue currentQueue] inside operation block");
    require(f.send(queue_cls, "currentQueue") == main_queue, "+[NSOperationQueue currentQueue] restored on main thread");
}

// The NSURLError codes of an exchange that never sent (the old WinHTTP values).
void test_unsent_exchange() {
    using namespace alchemy::gui::network;
    const auto client = HttpClient::create("Alchemy test", ProxyConfiguration{});
    HttpRequest request;
    request.url = *parse_url("https://example.invalid/");
    std::uint8_t buffer[16];
    std::optional<HttpFailure> failure;
    HttpExchange unsent(client, request, [](const auto&) { return true; });
    require(unsent.read(buffer, sizeof(buffer), failure) == 0 && failure && failure->code == url_error::unknown,
            "reading an unsent exchange: NSURLErrorUnknown");
    HttpExchange cancelled(client, request, [](const auto&) { return true; });
    cancelled.cancel();
    failure.reset();
    require(cancelled.read(buffer, sizeof(buffer), failure) == 0 && failure && failure->code == url_error::cancelled,
            "reading a cancelled exchange: NSURLErrorCancelled");
    const auto outcome = cancelled.send();
    require(std::holds_alternative<HttpFailure>(outcome) && std::get<HttpFailure>(outcome).code == url_error::cancelled,
            "sending a cancelled exchange: NSURLErrorCancelled");
}

void test_http_message(Fixture& f) {
    const auto lib = sec::cfnetwork_library;
    const auto method = f.string("POST");
    const auto url = f.url("https://example.com/upload?x=1");
    const auto version = f.engine.read64(f.symbol(lib, "_kCFHTTPVersion1_1"));
    const auto message = f.call(lib, "_CFHTTPMessageCreateRequest", {0, method, url, version});
    static_cast<void>(f.call(lib, "_CFHTTPMessageSetHeaderFieldValue", {message, f.string("Content-Type"), f.string("text/plain")}));
    static_cast<void>(f.call(lib, "_CFHTTPMessageSetBody", {message, sec::bridge()->data(Bytes{'h', 'i'})}));
    const auto serialized = sec::bridge()->bytes(f.call(lib, "_CFHTTPMessageCopySerializedMessage", {message}));
    const std::string text(serialized.begin(), serialized.end());
    require(text.starts_with("POST /upload?x=1 HTTP/1.1\r\n") && text.find("Host: example.com\r\n") != std::string::npos &&
            text.find("Content-Type: text/plain\r\n") != std::string::npos && text.ends_with("\r\n\r\nhi"), "serialized request: " + text);
    const auto response = f.call(lib, "_CFHTTPMessageCreateEmpty", {0, 0});
    const std::string raw = "HTTP/1.1 404 Not Found\r\nX-Test: yes\r\n\r\nbody";
    const auto bytes = f.process.allocate_guest(raw.size());
    f.engine.write_bytes(bytes, {reinterpret_cast<const std::uint8_t*>(raw.data()), raw.size()});
    require((f.call(lib, "_CFHTTPMessageAppendBytes", {response, bytes, 10}) & 0xff) == 1 &&
            (f.call(lib, "_CFHTTPMessageIsHeaderComplete", {response}) & 0xff) == 0, "partial header");
    require((f.call(lib, "_CFHTTPMessageAppendBytes", {response, bytes + 10, raw.size() - 10}) & 0xff) == 1 &&
            (f.call(lib, "_CFHTTPMessageIsHeaderComplete", {response}) & 0xff) == 1, "complete header");
    require(f.call(lib, "_CFHTTPMessageGetResponseStatusCode", {response}) == 404, "parsed status");
    require(f.text(f.call(lib, "_CFHTTPMessageCopyHeaderFieldValue", {response, f.string("x-test")})) == "yes", "parsed header");
    require(sec::bridge()->bytes(f.call(lib, "_CFHTTPMessageCopyBody", {response})) == Bytes{'b', 'o', 'd', 'y'}, "parsed body");
    // Proxies for a URL from an explicit settings dictionary.
    const auto key = [&](std::string_view name) { return f.engine.read64(f.symbol(lib, "_kCFNetworkProxies" + std::string(name))); };
    const auto settings = f.cf.dictionary(std::vector<std::pair<Address, Address>>{
        {key("HTTPSEnable"), f.cf.integer(1, 4)}, {key("HTTPSProxy"), f.string("proxy.example")}, {key("HTTPSPort"), f.cf.integer(3128, 4)}});
    const auto proxies = f.call(lib, "_CFNetworkCopyProxiesForURL", {url, settings});
    const auto first = f.core("_CFArrayGetValueAtIndex", {proxies, 0});
    require(f.text(f.core("_CFDictionaryGetValue", {first, f.engine.read64(f.symbol(lib, "_kCFProxyTypeKey"))})) == "kCFProxyTypeHTTPS" &&
            f.text(f.core("_CFDictionaryGetValue", {first, f.engine.read64(f.symbol(lib, "_kCFProxyHostNameKey"))})) == "proxy.example",
            "CFNetworkCopyProxiesForURL");
    const auto system = f.call(lib, "_CFNetworkCopySystemProxySettings");
    require(system != 0, "CFNetworkCopySystemProxySettings");
}

void test_sockets(Fixture& f) {
    struct Event { std::uint64_t type; Bytes data; std::int32_t fd{-1}; };
    std::vector<Event> events;
    const auto b = sec::bridge();
    const auto callout = f.process.install_function("test_socket_callout", [&](CpuState& s, GuestMemory& m) {
        // (socket, type, address, data, info)
        Event event{s.x[1], {}, -1};
        if (s.x[1] == 2 && s.x[3]) event.fd = static_cast<std::int32_t>(m.read32(s.x[3]));
        if (s.x[1] == 3 && s.x[3]) event.data = b->bytes(s.x[3]);
        events.push_back(std::move(event));
        s.x[0] = 0;
    }, "alchemy.test");
    const auto core = alchemy::core_foundation_library;
    const auto mode = f.engine.read64(f.symbol(core, "_kCFRunLoopDefaultMode"));
    const auto loop = f.core("_CFRunLoopGetCurrent");
    const auto run_until = [&](auto done, std::string_view what) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (!done()) {
            require(std::chrono::steady_clock::now() < until, "timed out: " + std::string(what));
            static_cast<void>(f.call_d0(core, "_CFRunLoopRunInMode", {mode, 1}, 0.1));
        }
    };
    const auto count = [&](std::uint64_t type) { return std::count_if(events.begin(), events.end(), [&](const Event& e) { return e.type == type; }); };

    // Listener: CFSocketCreate + CFSocketSetAddress(127.0.0.1:0) with an accept callback.
    const auto listener = f.core("_CFSocketCreate", {0, 2, 1, 6, 2, callout, 0});
    require(listener != 0, "CFSocketCreate");
    require(f.core("_CFSocketGetTypeID") == f.core("_CFGetTypeID", {listener}), "CFSocket type id");
    require(f.core("_CFSocketGetSocketFlags", {listener}) == 131, "default CFSocket flags");
    const Bytes any{16, 2, 0, 0, 127, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0};   // sockaddr_in 127.0.0.1:0
    require(f.core("_CFSocketSetAddress", {listener, b->data(any)}) == 0, "CFSocketSetAddress");
    const auto bound = b->bytes(f.core("_CFSocketCopyAddress", {listener}));
    require(bound.size() >= 8 && bound[1] == 2, "CFSocketCopyAddress");
    const auto port = static_cast<std::uint16_t>((bound[2] << 8) | bound[3]);
    const auto listen_source = f.core("_CFSocketCreateRunLoopSource", {0, listener, 0});
    require(listen_source != 0 && f.core("_CFSocketCreateRunLoopSource", {0, listener, 0}) == listen_source, "one run-loop source per socket");
    static_cast<void>(f.core("_CFRunLoopAddSource", {loop, listen_source, mode}));

    // A host peer connects: the accept callback carries the new descriptor.
    const auto peer = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in target{};
    target.sin_family = AF_INET; target.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &target.sin_addr);
    require(connect(peer, reinterpret_cast<sockaddr*>(&target), sizeof(target)) == 0, "host connect to the CFSocket listener");
    run_until([&] { return count(2) == 1; }, "accept callback");
    const auto accepted = events.back().fd;
    require(accepted >= 0, "accepted descriptor");

    // The accepted descriptor with data + write callbacks.
    const auto connection = f.core("_CFSocketCreateWithNative", {0, static_cast<Address>(accepted), 3 | 8, callout, 0});
    require(f.core("_CFSocketGetNative", {connection}) == static_cast<Address>(accepted), "CFSocketGetNative");
    const auto source = f.core("_CFSocketCreateRunLoopSource", {0, connection, 0});
    static_cast<void>(f.core("_CFRunLoopAddSource", {loop, source, mode}));
    run_until([&] { return count(8) == 1; }, "write callback");
    require(send(peer, "ping", 4, 0) == 4, "host send");
    run_until([&] { Bytes all; for (const auto& e : events) if (e.type == 3) all.insert(all.end(), e.data.begin(), e.data.end()); return all.size() >= 4; },
              "data callback");
    {
        Bytes all;
        for (const auto& e : events) if (e.type == 3) all.insert(all.end(), e.data.begin(), e.data.end());
        require(all == Bytes{'p', 'i', 'n', 'g'}, "data callback bytes");
    }
    require(count(8) == 1, "the write callback is not re-enabled by default");
    // End of stream: a zero-length CFData.
    closesocket(peer);
    run_until([&] { return std::any_of(events.begin(), events.end(), [](const Event& e) { return e.type == 3 && e.data.empty(); }); }, "end of stream");

    for (const auto object : {connection, listener}) {
        static_cast<void>(f.core("_CFSocketInvalidate", {object}));
        require(f.core("_CFSocketIsValid", {object}) == 0, "CFSocketInvalidate");
    }
    require(f.core("_CFRunLoopSourceIsValid", {source}) == 0, "invalidating the socket invalidates its source");
    for (const auto object : {source, listen_source, listen_source, connection, listener}) static_cast<void>(f.core("_CFRelease", {object}));
}

// A plain HTTP server for a proxy auto-configuration script.
class PacServer {
public:
    explicit PacServer(std::string script) : script_(std::move(script)) {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        inet_pton(AF_INET, "127.0.0.1", &address.sin_addr);
        require(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 16) == 0, "PAC listen failed");
        int length = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &length);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            for (;;) {
                const auto client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) return;
                std::string request;
                char buffer[2048];
                while (request.find("\r\n\r\n") == std::string::npos) {
                    const auto got = recv(client, buffer, sizeof(buffer), 0);
                    if (got <= 0) break;
                    request.append(buffer, static_cast<std::size_t>(got));
                }
                ++requests_;
                const auto response = "HTTP/1.1 200 OK\r\nContent-Type: application/x-ns-proxy-autoconfig\r\nContent-Length: " +
                    std::to_string(script_.size()) + "\r\nConnection: close\r\n\r\n" + script_;
                send(client, response.data(), static_cast<int>(response.size()), 0);
                shutdown(client, SD_SEND);
                closesocket(client);
            }
        });
    }
    ~PacServer() { closesocket(listener_); if (thread_.joinable()) thread_.join(); }
    std::string url() const { return "http://127.0.0.1:" + std::to_string(port_) + "/proxy.pac"; }
    int requests() const { return requests_; }
private:
    std::string script_;
    SOCKET listener_{INVALID_SOCKET};
    std::uint16_t port_{};
    std::thread thread_;
    std::atomic<int> requests_{};
};

void test_proxy_auto_configuration(Fixture& f) {
    PacServer server("function FindProxyForURL(url, host) {\n"
                     "  if (host == \"direct.example\") return \"DIRECT\";\n"
                     "  return \"PROXY proxy.example:3128; PROXY backup.example:8080\";\n}\n");
    const auto lib = sec::cfnetwork_library;
    const auto core = alchemy::core_foundation_library;
    struct Result { bool done{}; std::vector<std::string> entries; std::int64_t error{}; };
    Result result;
    const auto b = sec::bridge();
    const auto key = [&](std::string_view name) { return f.engine.read64(f.symbol(lib, "_" + std::string(name))); };
    const auto callback = f.process.install_function("test_pac_callback", [&](CpuState& s, GuestMemory&) {
        // (client, proxyList, error)
        result.done = true;
        if (s.x[2]) result.error = static_cast<std::int64_t>(f.core("_CFErrorGetCode", {s.x[2]}));
        if (s.x[1]) for (const auto entry : f.cf.array_values(s.x[1])) {
            std::string text = f.text(f.core("_CFDictionaryGetValue", {entry, key("kCFProxyTypeKey")}));
            if (const auto host = f.core("_CFDictionaryGetValue", {entry, key("kCFProxyHostNameKey")})) {
                text += " " + f.text(host) + ":" + std::to_string(f.send(f.core("_CFDictionaryGetValue", {entry, key("kCFProxyPortNumberKey")}), "integerValue"));
            }
            result.entries.push_back(text);
        }
        s.x[0] = 0;
    }, "alchemy.test");
    const auto mode = f.engine.read64(f.symbol(core, "_kCFRunLoopDefaultMode"));
    const auto loop = f.core("_CFRunLoopGetCurrent");
    const auto run = [&](std::string_view script, std::string_view target) {
        result = {};
        const auto source = f.call(lib, "_CFNetworkExecuteProxyAutoConfigurationURL", {f.url(script), f.url(target), callback, 0});
        require(source != 0, "CFNetworkExecuteProxyAutoConfigurationURL");
        static_cast<void>(f.core("_CFRunLoopAddSource", {loop, source, mode}));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (!result.done) {
            require(std::chrono::steady_clock::now() < until, "timed out waiting for the PAC callback");
            static_cast<void>(f.call_d0(core, "_CFRunLoopRunInMode", {mode, 1}, 0.2));
        }
        static_cast<void>(f.core("_CFRunLoopRemoveSource", {loop, source, mode}));
        static_cast<void>(f.core("_CFRelease", {source}));
    };
    run(server.url(), "https://www.example.com/x");
    const std::vector<std::string> expected{"kCFProxyTypeHTTPS proxy.example:3128", "kCFProxyTypeHTTPS backup.example:8080"};
    if (result.error != 0 && result.entries.empty()) {
        // WinHTTP's autoproxy service may be disabled by policy on this host.
        std::cout << "PAC evaluation unavailable (CFNetwork error " << result.error << "), skipped\n";
        return;
    }
    require(result.entries == expected, "PAC proxies: " + (result.entries.empty() ? std::string("(none)") : result.entries.front()));
    require(server.requests() >= 1, "the PAC script was not fetched");
    run(server.url(), "http://direct.example/");
    require(result.entries == std::vector<std::string>{"kCFProxyTypeNone"}, "PAC DIRECT");
    run("http://127.0.0.1:1/missing.pac", "http://example.com/");
    require(result.error == 2 && result.entries.empty(), "an unreachable PAC script reports kCFErrorPACFileError");
}

void test_system_configuration(Fixture& f) {
    const std::string lib = "/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration";
    const auto store = f.call(lib, "_SCDynamicStoreCreate", {0, f.string("alchemy.test"), 0, 0});
    require(store != 0, "SCDynamicStoreCreate");
    wchar_t host[256]{};
    DWORD host_size = 256;
    require(GetComputerNameExW(ComputerNamePhysicalDnsHostname, host, &host_size) != 0, "host computer name");
    const auto encoding = f.process.allocate_guest(8);
    const auto name = f.call(lib, "_SCDynamicStoreCopyComputerName", {store, encoding});
    require(sec::wide(f.text(name)) == std::wstring(host, host_size) && f.engine.read32(encoding) == 0x08000100, "SCDynamicStoreCopyComputerName");
    const auto ids = f.process.allocate_guest(8);
    require(!f.text(f.call(lib, "_SCDynamicStoreCopyConsoleUser", {store, ids, ids + 4})).empty() && f.engine.read32(ids) == 1000,
            "SCDynamicStoreCopyConsoleUser");
    const auto system = f.call(lib, "_SCDynamicStoreCopyValue", {store, f.string("Setup:/System")});
    require(system && f.text(f.core("_CFDictionaryGetValue", {system, f.string("ComputerName")})) == f.text(name), "Setup:/System");
    const auto interfaces = f.call(lib, "_SCDynamicStoreCopyValue", {store, f.string("State:/Network/Interface")});
    require(interfaces && f.core("_CFDictionaryGetValue", {interfaces, f.string("Interfaces")}) != 0, "State:/Network/Interface");
    require(f.call(lib, "_SCDynamicStoreCopyValue", {store, f.string("State:/No/Such/Key")}) == 0, "an unknown key is absent");
    const auto keys = f.call(lib, "_SCDynamicStoreCopyKeyList", {store, f.string("State:/Network/Interface/[^/]+/IPv4")});
    require(f.core("_CFArrayGetCount", {keys}) >= 1, "SCDynamicStoreCopyKeyList (loopback IPv4)");
    const auto global = f.call(lib, "_SCDynamicStoreKeyCreateNetworkGlobalEntity",
                               {0, f.engine.read64(f.symbol(lib, "_kSCDynamicStoreDomainState")), f.engine.read64(f.symbol(lib, "_kSCEntNetIPv4"))});
    require(f.text(global) == "State:/Network/Global/IPv4", "SCDynamicStoreKeyCreateNetworkGlobalEntity");
    // Notifications: registration on a queue and its removal.
    require(f.call(lib, "_SCDynamicStoreSetNotificationKeys", {store, f.cf.array(std::vector<Address>{global}), 0}) == 1,
            "SCDynamicStoreSetNotificationKeys");
    const auto queue = sec::bridge()->create_serial_queue("alchemy.test.sc");
    require(f.call(lib, "_SCDynamicStoreSetDispatchQueue", {store, queue}) == 1, "SCDynamicStoreSetDispatchQueue");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));
    require(f.call(lib, "_SCDynamicStoreSetDispatchQueue", {store, 0}) == 1, "SCDynamicStoreSetDispatchQueue(NULL)");

    // Reachability.
    const auto cstring = [&](std::string_view text) {
        const auto address = f.process.allocate_guest(text.size() + 1);
        f.engine.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        f.engine.fill_bytes(address + text.size(), 0, 1);
        return address;
    };
    const auto flags = f.process.allocate_guest(4);
    const auto local = f.call(lib, "_SCNetworkReachabilityCreateWithName", {0, cstring("localhost")});
    require(f.call(lib, "_SCNetworkReachabilityGetFlags", {local, flags}) == 1 && (f.engine.read32(flags) & ((1U << 1) | (1U << 16))) == ((1U << 1) | (1U << 16)),
            "localhost is reachable and local");
    const auto missing = f.call(lib, "_SCNetworkReachabilityCreateWithName", {0, cstring("alchemy-no-such-host.invalid")});
    require(f.call(lib, "_SCNetworkReachabilityGetFlags", {missing, flags}) == 1 && f.engine.read32(flags) == 0, "an unresolvable name is not reachable");
    const auto address = f.process.allocate_guest(16);
    const std::array<std::uint8_t, 16> loopback{16, 2, 0, 0, 127, 0, 0, 1};
    f.engine.write_bytes(address, loopback);
    const auto by_address = f.call(lib, "_SCNetworkReachabilityCreateWithAddress", {0, address});
    require(f.call(lib, "_SCNetworkReachabilityGetFlags", {by_address, flags}) == 1 && (f.engine.read32(flags) & (1U << 1)), "127.0.0.1 is reachable");
    // Change callbacks on a dispatch queue and through a run loop (the change
    // comes from the test hook: the host's network does not change here).
    std::atomic<std::uint64_t> seen_target{}, seen_flags{}, seen_info{};
    std::atomic<int> callbacks{};
    const auto callout = f.process.install_function("test_reachability_callout", [&](CpuState& s, GuestMemory&) {
        seen_target = s.x[0]; seen_flags = s.x[1] & 0xffffffff; seen_info = s.x[2];
        ++callbacks;
    }, "alchemy.test");
    const auto context = f.process.allocate_guest(40);
    f.engine.fill_bytes(context, 0, 40);
    f.engine.write64(context + 8, 0x5ca1ab1e);
    require(f.call(lib, "_SCNetworkReachabilitySetCallback", {by_address, callout, context}) == 1, "SCNetworkReachabilitySetCallback");
    const auto inject = f.process.resolve("alchemy.internal", "__alchemy_sc_reachability_inject")->address;
    require(f.call(lib, "_SCNetworkReachabilitySetDispatchQueue", {by_address, queue}) == 1, "SCNetworkReachabilitySetDispatchQueue");
    static_cast<void>(f.engine.invoke_callback(inject, std::array<Address, 2>{by_address, (1U << 1) | (1U << 18)}));
    eventually([&] { return callbacks.load() == 1; }, "reachability callback on the queue");
    require(seen_target == by_address && seen_flags == ((1U << 1) | (1U << 18)) && seen_info == 0x5ca1ab1e, "reachability callback arguments");
    require(f.call(lib, "_SCNetworkReachabilitySetDispatchQueue", {by_address, 0}) == 1, "SCNetworkReachabilitySetDispatchQueue(NULL)");
    const auto core = alchemy::core_foundation_library;
    const auto mode = f.engine.read64(f.symbol(core, "_kCFRunLoopDefaultMode"));
    const auto loop = f.core("_CFRunLoopGetCurrent");
    require(f.call(lib, "_SCNetworkReachabilityScheduleWithRunLoop", {by_address, loop, mode}) == 1, "SCNetworkReachabilityScheduleWithRunLoop");
    static_cast<void>(f.engine.invoke_callback(inject, std::array<Address, 2>{by_address, 1U << 1}));
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (callbacks.load() < 2) {
        require(std::chrono::steady_clock::now() < until, "timed out: reachability callback through the run loop");
        static_cast<void>(f.call_d0(core, "_CFRunLoopRunInMode", {mode, 1}, 0.1));
    }
    require(seen_flags == (1U << 1) && callbacks.load() == 2, "reachability callback through the run loop");
    require(f.call(lib, "_SCNetworkReachabilityUnscheduleFromRunLoop", {by_address, loop, mode}) == 1, "SCNetworkReachabilityUnscheduleFromRunLoop");
    require(f.call(lib, "_SCNetworkReachabilityUnscheduleFromRunLoop", {by_address, loop, mode}) == 0, "not scheduled any more");
    std::this_thread::sleep_for(std::chrono::milliseconds(1200));   // the watcher ends and drops its reference

    // A watcher holding the last reference deallocates the object when it
    // ends (its release took the object's lock while holding it: "resource
    // deadlock would occur" before). The contexts' release callbacks count.
    static std::atomic<int> released_infos{};
    const auto release_info = f.process.install_function("test_sc_release_info", [](CpuState&, GuestMemory&) { ++released_infos; }, "alchemy.test");
    const auto info_context = f.process.allocate_guest(40);
    f.engine.fill_bytes(info_context, 0, 40);
    f.engine.write64(info_context + 8, 0x1234);
    f.engine.write64(info_context + 24, release_info);
    const auto last_store = f.call(lib, "_SCDynamicStoreCreate", {0, f.string("alchemy.test.last"), callout, info_context});
    require(f.call(lib, "_SCDynamicStoreSetDispatchQueue", {last_store, queue}) == 1, "store watcher started");
    require(f.call(lib, "_SCDynamicStoreSetDispatchQueue", {last_store, 0}) == 1, "store watcher stopped");
    static_cast<void>(f.core("_CFRelease", {last_store}));   // the watcher now holds the last reference
    const auto last_target = f.call(lib, "_SCNetworkReachabilityCreateWithAddress", {0, address});
    require(f.call(lib, "_SCNetworkReachabilitySetCallback", {last_target, callout, info_context}) == 1, "reachability callback");
    require(f.call(lib, "_SCNetworkReachabilitySetDispatchQueue", {last_target, queue}) == 1, "reachability watcher started");
    require(f.call(lib, "_SCNetworkReachabilitySetDispatchQueue", {last_target, 0}) == 1, "reachability watcher stopped");
    static_cast<void>(f.core("_CFRelease", {last_target}));
    eventually([&] { return released_infos.load() == 2; }, "watchers deallocate the store and the target they held last");
    for (const auto object : {local, missing, by_address, store}) static_cast<void>(f.core("_CFRelease", {object}));
}

// The store's writes, service keys and notified keys; SCPreferences and the
// network configuration objects; SCCopyLastError.
void test_system_configuration_network(Fixture& f) {
    namespace sysconfig = alchemy::gui::sysconfig;
    const std::string lib = "/System/Library/Frameworks/SystemConfiguration.framework/Versions/A/SystemConfiguration";
    const auto constant = [&](std::string_view name) { return f.engine.read64(f.symbol(lib, "_" + std::string(name))); };
    const auto get = [&](Address dictionary, std::string_view key) { return f.core("_CFDictionaryGetValue", {dictionary, f.string(key)}); };
    const auto store = f.call(lib, "_SCDynamicStoreCreate", {0, f.string("alchemy.test.network"), 0, 0});
    require(f.core("_CFGetTypeID", {store}) == f.call(lib, "_SCDynamicStoreGetTypeID"), "SCDynamicStoreGetTypeID");
    // Writes need configd's write access.
    sysconfig::set_last_status(0);
    require(f.call(lib, "_SCDynamicStoreSetValue", {store, f.string("State:/Alchemy/Test"), f.string("value")}) == 0 &&
            sysconfig::last_status() == sysconfig::status_access_error, "SCDynamicStoreSetValue is refused");
    const auto error = f.call(lib, "_SCCopyLastError");
    require(error && f.core("_CFErrorGetCode", {error}) == 1003 &&
            f.text(f.core("_CFErrorGetDomain", {error})) == "com.apple.SystemConfiguration", "SCCopyLastError");
    require(f.call(lib, "_SCDynamicStoreRemoveValue", {store, f.string("State:/Alchemy/Test")}) == 0, "SCDynamicStoreRemoveValue is refused");
    require(f.call(lib, "_SCDynamicStoreNotifyValue", {store, f.string("State:/Alchemy/Test")}) == 0, "SCDynamicStoreNotifyValue is refused");
    // Keys.
    const auto state = constant("kSCDynamicStoreDomainState");
    require(f.text(f.call(lib, "_SCDynamicStoreKeyCreateNetworkServiceEntity", {0, state, f.string("ABC"), constant("kSCEntNetDNS")})) ==
            "State:/Network/Service/ABC/DNS", "SCDynamicStoreKeyCreateNetworkServiceEntity");
    require(f.text(f.call(lib, "_SCDynamicStoreKeyCreateNetworkInterface", {0, state})) == "State:/Network/Interface",
            "SCDynamicStoreKeyCreateNetworkInterface");
    // Notified keys: nothing has changed since the keys were set.
    const auto pattern = f.string("State:/Network/Interface/[^/]+/IPv4");
    require(f.call(lib, "_SCDynamicStoreSetNotificationKeys", {store, 0, f.cf.array(std::vector<Address>{pattern})}) == 1, "notification keys");
    const auto notified = f.call(lib, "_SCDynamicStoreCopyNotifiedKeys", {store});
    require(notified && f.core("_CFArrayGetCount", {notified}) == 0, "SCDynamicStoreCopyNotifiedKeys");
    // The primary service's entities, when this host has an IPv4 route.
    std::string primary_service;
    if (const auto global = f.call(lib, "_SCDynamicStoreCopyValue", {store, f.string("State:/Network/Global/IPv4")})) {
        primary_service = f.text(get(global, "PrimaryService"));
        require(primary_service.find('{') == std::string::npos, "service IDs have no braces");
        const auto key = f.call(lib, "_SCDynamicStoreKeyCreateNetworkServiceEntity", {0, state, f.string(primary_service), constant("kSCEntNetIPv4")});
        const auto ipv4 = f.call(lib, "_SCDynamicStoreCopyValue", {store, key});
        require(ipv4 && f.text(get(ipv4, "InterfaceName")) == f.text(get(global, "PrimaryInterface")), "State:/Network/Service/<primary>/IPv4");
    }

    // SCPreferences over the host's adapters.
    const auto prefs = f.call(lib, "_SCPreferencesCreate", {0, f.string("alchemy.test"), 0});
    require(prefs && f.core("_CFGetTypeID", {prefs}) == f.call(lib, "_SCPreferencesGetTypeID"), "SCPreferencesCreate");
    std::vector<std::string> keys;
    for (const auto key : f.cf.array_values(f.call(lib, "_SCPreferencesCopyKeyList", {prefs}))) keys.push_back(f.text(key));
    std::sort(keys.begin(), keys.end());
    require(keys == std::vector<std::string>{"CurrentSet", "NetworkServices", "Sets", "System"}, "SCPreferencesCopyKeyList");
    require(f.call(lib, "_SCPreferencesGetValue", {prefs, constant("kSCPrefCurrentSet")}) != 0, "SCPreferencesGetValue(CurrentSet)");
    const auto services = f.call(lib, "_SCNetworkServiceCopyAll", {prefs});
    std::vector<std::string> ids;
    for (const auto service : f.cf.array_values(services)) {
        ids.push_back(f.text(f.call(lib, "_SCNetworkServiceGetServiceID", {service})));
        require(f.call(lib, "_SCNetworkServiceGetName", {service}) != 0 && f.call(lib, "_SCNetworkServiceGetEnabled", {service}) == 1, "service name");
        const auto interface = f.call(lib, "_SCNetworkServiceGetInterface", {service});
        require(interface && f.core("_CFGetTypeID", {interface}) == f.call(lib, "_SCNetworkInterfaceGetTypeID"), "SCNetworkServiceGetInterface");
        const auto bsd = f.text(f.call(lib, "_SCNetworkInterfaceGetBSDName", {interface}));
        require(bsd.starts_with("en"), "service interface name " + bsd);
        require(f.call(lib, "_SCNetworkInterfaceGetInterfaceType", {interface}) != 0 &&
                f.call(lib, "_SCNetworkInterfaceGetLocalizedDisplayName", {interface}) != 0, "interface type and display name");
        const auto protocol = f.call(lib, "_SCNetworkServiceCopyProtocol", {service, constant("kSCNetworkProtocolTypeIPv4")});
        require(protocol && f.call(lib, "_SCNetworkProtocolGetEnabled", {protocol}) == 1, "SCNetworkServiceCopyProtocol(IPv4)");
        const auto method = f.text(get(f.call(lib, "_SCNetworkProtocolGetConfiguration", {protocol}), "ConfigMethod"));
        require(method == "DHCP" || method == "Manual", "IPv4 ConfigMethod " + method);
        require(f.call(lib, "_SCNetworkServiceCopyProtocol", {service, f.string("NoSuchProtocol")}) == 0, "an absent protocol");
        static_cast<void>(f.core("_CFRelease", {protocol}));
    }
    if (!primary_service.empty())
        require(std::find(ids.begin(), ids.end(), primary_service) != ids.end(), "the store's primary service is a preferences service");
    const auto set = f.call(lib, "_SCNetworkSetCopyCurrent", {prefs});
    require(set && f.text(f.call(lib, "_SCNetworkSetGetName", {set})) == "Automatic", "SCNetworkSetCopyCurrent");
    require(f.core("_CFArrayGetCount", {f.call(lib, "_SCNetworkSetCopyServices", {set})}) == ids.size(), "SCNetworkSetCopyServices");
    const auto order = f.call(lib, "_SCPreferencesPathGetValue",
                              {prefs, f.string("/Sets/" + f.text(f.call(lib, "_SCNetworkSetGetSetID", {set})) + "/Network/Global/IPv4")});
    require(order && f.core("_CFArrayGetCount", {get(order, "ServiceOrder")}) == ids.size(), "SCPreferencesPathGetValue(ServiceOrder)");
    // Changes stay in the session: committing and locking need write access.
    require(f.call(lib, "_SCPreferencesCommitChanges", {prefs}) == 1, "committing no changes");
    require(f.call(lib, "_SCPreferencesSetValue", {prefs, f.string("AlchemyTest"), f.string("value")}) == 1 &&
            f.text(f.call(lib, "_SCPreferencesGetValue", {prefs, f.string("AlchemyTest")})) == "value", "SCPreferencesSetValue");
    require(f.call(lib, "_SCPreferencesCommitChanges", {prefs}) == 0 && sysconfig::last_status() == sysconfig::status_access_error,
            "SCPreferencesCommitChanges is refused");
    require(f.call(lib, "_SCPreferencesLock", {prefs, 0}) == 0 && f.call(lib, "_SCPreferencesUnlock", {prefs}) == 0, "SCPreferencesLock");
    static_cast<void>(f.call(lib, "_SCPreferencesSynchronize", {prefs}));
    require(f.call(lib, "_SCPreferencesGetValue", {prefs, f.string("AlchemyTest")}) == 0 && f.call(lib, "_SCPreferencesCommitChanges", {prefs}) == 1,
            "SCPreferencesSynchronize drops the changes");
    const auto other = f.call(lib, "_SCPreferencesCreate", {0, f.string("alchemy.test"), f.string("com.alchemy.none.plist")});
    require(f.core("_CFArrayGetCount", {f.call(lib, "_SCPreferencesCopyKeyList", {other})}) == 0, "another prefsID reads as empty");
    // SCNetworkInterfaceCopyAll: getifaddrs names, types.
    for (const auto interface : f.cf.array_values(f.call(lib, "_SCNetworkInterfaceCopyAll"))) {
        const auto bsd = f.text(f.call(lib, "_SCNetworkInterfaceGetBSDName", {interface}));
        const auto type = f.text(f.call(lib, "_SCNetworkInterfaceGetInterfaceType", {interface}));
        require(bsd.starts_with("en") && (type == "Ethernet" || type == "IEEE80211" || type == "PPP" || type == "WWAN"), "interface " + bsd + " " + type);
    }
    for (const auto object : {other, set, services, prefs, notified, error, store}) static_cast<void>(f.core("_CFRelease", {object}));
}

// libresolv: res_ninit / res_nsearch / res_getservers against the Windows DNS servers.
void test_resolver(Fixture& f, bool online) {
    const std::string lib = "/usr/lib/libresolv.9.dylib";
    const auto state = f.process.allocate_guest(552);
    require(f.call(lib, "_res_9_ninit", {state}) == 0 && (f.engine.read32(state + 8) & 1), "res_ninit");
    const auto servers = f.process.allocate_guest(128 * 3);
    const auto count = static_cast<std::int32_t>(f.call(lib, "_res_9_getservers", {state, servers, 3}));
    require(count >= 0 && count <= 3, "res_getservers");
    const auto cstring = [&](std::string_view text) {
        const auto address = f.process.allocate_guest(text.size() + 1);
        f.engine.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        f.engine.fill_bytes(address + text.size(), 0, 1);
        return address;
    };
    const auto answer = f.process.allocate_guest(4096);
    // An NXDOMAIN (or, offline, a failure) sets h_errno in the res_state.
    const auto missing = static_cast<std::int64_t>(f.call(lib, "_res_9_nsearch", {state, cstring("alchemy-no-such-host.invalid."), 1, 1, answer, 4096}));
    const auto h_errno_value = f.engine.read32(state + 496);
    require(missing == -1 && (h_errno_value == 1 || h_errno_value == 2), "res_nsearch for an invalid name: h_errno " + std::to_string(h_errno_value));
    if (online && count > 0) {
        const auto length = static_cast<std::int64_t>(f.call(lib, "_res_9_nsearch", {state, cstring("example.com"), 1, 1, answer, 4096}));
        if (length < 0) {
            std::cout << "res_nsearch example.com: DNS unavailable (h_errno " << f.engine.read32(state + 496) << "), skipped\n";
        } else {
            Bytes header(12);
            f.engine.read_bytes(answer, header);
            require(length >= 12 && (header[2] & 0x80) && ((header[6] << 8) | header[7]) >= 1, "res_nsearch answer message");
            std::cout << "res_nsearch example.com: " << length << "-byte answer, " << ((header[6] << 8) | header[7]) << " records\n";
        }
    }

    auto& memory = static_cast<GuestMemory&>(f.engine);
    // dn_expand: labels, a compression pointer, escapes, the root, a pointer loop, a short buffer.
    const Bytes message_bytes{0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
        3, 'w', 'w', 'w', 7, 'e', 'x', 'a', 'm', 'p', 'l', 'e', 3, 'c', 'o', 'm', 0,   // 12: www.example.com
        4, 'a', '.', 'b', 1, 0xc0, 12,                                              // 29: "a.b\001" -> 12
        0,                                                                          // 36: the root
        0xc0, 37};                                                                  // 37: points at itself
    const auto message = f.process.allocate_guest(message_bytes.size());
    f.engine.write_bytes(message, message_bytes);
    const auto end = message + message_bytes.size();
    const auto expanded = f.process.allocate_guest(256);
    const auto expand = [&](std::uint64_t at, std::int32_t size) {
        return static_cast<std::int64_t>(f.call(lib, "_res_9_dn_expand", {message, end, message + at, expanded, static_cast<Address>(size)}));
    };
    const auto text = [&] {
        std::string value;
        for (auto at = expanded; memory.read8(at); ++at) value.push_back(static_cast<char>(memory.read8(at)));
        return value;
    };
    require(expand(12, 256) == 17 && text() == "www.example.com", "dn_expand labels");
    require(expand(29, 256) == 7 && text() == "a\\.b\\001.www.example.com", "dn_expand pointer and escapes: " + text());
    require(expand(36, 256) == 1 && text().empty(), "dn_expand root");
    require(expand(37, 256) == -1, "dn_expand pointer loop");
    require(expand(12, 15) == -1 && expand(12, 16) == 17, "dn_expand buffer size");

    // res_nmkquery: buf and buflen are its 9th and 10th arguments, on the callee's stack.
    const auto query = f.process.allocate_guest(512);
    const auto mkquery = [&](Address op, std::string_view name, std::int32_t capacity) {
        const auto sp = (f.engine.state().sp - 256) & ~15ULL;
        f.engine.write64(sp, query);
        f.engine.write32(sp + 8, static_cast<std::uint32_t>(capacity));
        return static_cast<std::int64_t>(f.call(lib, "_res_9_nmkquery", {state, op, cstring(name), 1, 28, 0, 0, 0}));
    };
    require(mkquery(0, "www.example.com", 512) == 33, "res_nmkquery length");
    Bytes built(33);
    f.engine.read_bytes(query, built);
    require(built[0] == memory.read8(state + 65) && built[1] == memory.read8(state + 64) && built[2] == 0x01 && built[5] == 1 &&
        built[12] == 3 && built[29] == 0 && built[30] == 28 && built[32] == 1, "res_nmkquery message (id, RD, QDCOUNT, AAAA IN)");
    require(mkquery(1, "www.example.com", 512) == -1 && mkquery(0, "www.example.com", 32) == -1 && mkquery(0, "a..b", 512) == -1,
        "res_nmkquery refuses IQUERY, a short buffer and an empty label");

    // res_setservers / res_getservers, and res_nsend refused when no server may be asked.
    const auto set = f.process.allocate_guest(256);
    f.engine.fill_bytes(set, 0, 256);
    memory.write8(set, 16); memory.write8(set + 1, 2); memory.write8(set + 2, 0x14); memory.write8(set + 3, 0xe9);   // 5353
    f.engine.write_bytes(set + 4, Bytes{192, 0, 2, 1});
    memory.write8(set + 128, 28); memory.write8(set + 129, 30); memory.write8(set + 128 + 23, 1);   // [::1]:53
    static_cast<void>(f.call(lib, "_res_9_setservers", {state, set, 2}));
    require(f.engine.read32(state + 12) == 1 && memory.read8(state + 16 + 4) == 192, "res_setservers fills nsaddr_list");
    const auto listed = f.process.allocate_guest(128 * 4);
    require(f.call(lib, "_res_9_getservers", {state, listed, 4}) == 2 && memory.read8(listed + 3) == 0xe9 &&
        memory.read8(listed + 129) == 30 && memory.read8(listed + 128 + 3) == 53, "res_getservers returns the set list");
    alchemy::network_policy::set_mode_for_testing(alchemy::network_policy::Mode::loopback);
    f.engine.write_bytes(set + 128 + 8, Bytes{0x20, 0x01, 0x0d, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1});   // 2001:db8::1
    static_cast<void>(f.call(lib, "_res_9_setservers", {state, set, 2}));
    require(static_cast<std::int64_t>(f.call(lib, "_res_9_nsend", {state, query, 33, answer, 4096})) == -1,
        "res_nsend asks no external server under loopback");
    alchemy::network_policy::set_mode_for_testing(std::nullopt);
    static_cast<void>(f.call(lib, "_res_9_ndestroy", {state}));
}

// A loopback UDP DNS server: `answer` builds the reply to each query.
class LoopbackDns {
public:
    explicit LoopbackDns(std::function<Bytes(const Bytes&)> answer) : answer_(std::move(answer)) {
        socket_ = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(socket_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0, "DNS server bind");
        int size = sizeof(address);
        getsockname(socket_, reinterpret_cast<sockaddr*>(&address), &size);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            while (!stop_) {
                fd_set set;
                FD_ZERO(&set);
                FD_SET(socket_, &set);
                timeval timeout{0, 50'000};
                if (select(0, &set, nullptr, nullptr, &timeout) <= 0) continue;
                std::array<char, 512> buffer{};
                sockaddr_in from{};
                int length = sizeof(from);
                const auto got = recvfrom(socket_, buffer.data(), static_cast<int>(buffer.size()), 0, reinterpret_cast<sockaddr*>(&from), &length);
                if (got < 12) continue;
                const auto reply = answer_(Bytes(buffer.begin(), buffer.begin() + got));
                sendto(socket_, reinterpret_cast<const char*>(reply.data()), static_cast<int>(reply.size()), 0, reinterpret_cast<sockaddr*>(&from), length);
            }
        });
    }
    ~LoopbackDns() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        closesocket(socket_);
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }

private:
    std::function<Bytes(const Bytes&)> answer_;
    SOCKET socket_{INVALID_SOCKET};
    std::uint16_t port_{};
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// dns_sd's DNSServiceQueryRecord against a loopback DNS server: a TXT answer behind a CNAME (the CNAME
// skipped), an MX whose exchange name is compressed (handed over uncompressed), two A records (MoreComing
// on the first), NXDOMAIN, a ".local" name (unsupported) and the loopback policy with no loopback server.
void test_query_record(Fixture& f) {
    const std::string lib = "/usr/lib/libSystem.B.dylib";
    auto& guest = static_cast<GuestMemory&>(f.engine);
    const auto cstring = [&](std::string_view text) {
        const auto address = f.process.allocate_guest(text.size() + 1);
        f.engine.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        f.engine.fill_bytes(address + text.size(), 0, 1);
        return address;
    };
    const auto read_text = [&](Address at) {
        std::string text;
        for (; at; ++at) { const auto c = guest.read8(at); if (!c) break; text.push_back(static_cast<char>(c)); }
        return text;
    };
    const auto wire = [](std::string_view name) {
        Bytes out;
        while (!name.empty()) {
            const auto dot = name.find('.');
            const auto label = name.substr(0, dot);
            out.push_back(static_cast<std::uint8_t>(label.size()));
            out.insert(out.end(), label.begin(), label.end());
            name = dot == std::string_view::npos ? std::string_view{} : name.substr(dot + 1);
        }
        out.push_back(0);
        return out;
    };
    LoopbackDns server([&](const Bytes& query) {
        std::string name;
        std::size_t at = 12;
        while (at < query.size() && query[at]) {
            if (!name.empty()) name.push_back('.');
            name.append(reinterpret_cast<const char*>(query.data() + at + 1), query[at]);
            at += 1 + query[at];
        }
        Bytes reply(query.begin(), query.begin() + static_cast<std::ptrdiff_t>(at + 5));
        reply[2] = 0x81;   // QR, RD
        reply[3] = 0x80;   // RA, NOERROR
        std::uint16_t count = 0;
        const auto record = [&](Bytes owner, std::uint16_t type, std::uint32_t ttl, const Bytes& rdata) {
            reply.insert(reply.end(), owner.begin(), owner.end());
            for (const auto value : {type, std::uint16_t{1}}) { reply.push_back(static_cast<std::uint8_t>(value >> 8)); reply.push_back(static_cast<std::uint8_t>(value)); }
            for (int shift = 24; shift >= 0; shift -= 8) reply.push_back(static_cast<std::uint8_t>(ttl >> shift));
            reply.push_back(static_cast<std::uint8_t>(rdata.size() >> 8));
            reply.push_back(static_cast<std::uint8_t>(rdata.size()));
            reply.insert(reply.end(), rdata.begin(), rdata.end());
            ++count;
        };
        const Bytes question{0xc0, 0x0c};
        if (name == "txt.example.test") {
            const auto target = static_cast<std::uint8_t>(reply.size() + 12);   // the CNAME's rdata
            record(question, 5, 60, wire("target.example.test"));
            record(Bytes{0xc0, target}, 16, 300, Bytes{3, 'v', '=', '1'});
        } else if (name == "mx.example.test") {
            record(question, 15, 120, Bytes{0, 10, 0xc0, 0x0c});
        } else if (name == "two.example.test") {
            record(question, 1, 30, Bytes{192, 0, 2, 1});
            record(question, 1, 30, Bytes{192, 0, 2, 2});
        } else {
            reply[3] = 0x83;   // NXDOMAIN
        }
        reply[6] = static_cast<std::uint8_t>(count >> 8);
        reply[7] = static_cast<std::uint8_t>(count);
        return reply;
    });
    alchemy::gui::network::set_unicast_servers_for_testing(
        std::vector{alchemy::host::net::Address::ipv4({127, 0, 0, 1}, server.port())});

    struct Seen { std::int32_t error; std::uint64_t flags; std::string name; std::uint64_t type, klass; Bytes rdata; std::uint32_t ttl; Address context; };
    static std::vector<Seen>* seen_list = nullptr;
    std::vector<Seen> seen;
    seen_list = &seen;
    const auto reply = f.process.install_function("test_dnssd_query", [&](CpuState& s, GuestMemory& m) {
        // (sdRef, flags, interfaceIndex, errorCode, fullname, rrtype, rrclass, rdlen, rdata, ttl, context)
        Seen item{static_cast<std::int32_t>(s.x[3]), s.x[1], read_text(s.x[4]), s.x[5], s.x[6], {}, m.read32(s.sp + 8), m.read64(s.sp + 16)};
        item.rdata.resize(static_cast<std::uint16_t>(s.x[7]));
        if (!item.rdata.empty()) f.engine.read_bytes(m.read64(s.sp), item.rdata);
        seen_list->push_back(std::move(item));
        s.x[0] = 0;
    }, "alchemy.test");
    const auto cell = f.process.allocate_guest(8), pollfd = f.process.allocate_guest(8);
    const auto query = [&](std::string_view name, std::uint16_t type, std::size_t expected) {
        seen.clear();
        const auto status = static_cast<std::int32_t>(f.call(lib, "_DNSServiceQueryRecord", {cell, 0, 0, cstring(name), type, 1, reply, 0x1234}));
        require(status == 0, "DNSServiceQueryRecord " + std::string(name) + ": " + std::to_string(status));
        const auto ref = f.engine.read64(cell);
        const auto fd = static_cast<std::int32_t>(f.call(lib, "_DNSServiceRefSockFD", {ref}));
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (seen.size() < expected) {
            require(std::chrono::steady_clock::now() < until, "timed out: DNSServiceQueryRecord " + std::string(name));
            f.engine.write32(pollfd, static_cast<std::uint32_t>(fd));
            f.engine.write32(pollfd + 4, 1);   // POLLIN
            if (static_cast<std::int32_t>(f.call(lib, "_poll", {pollfd, 1, 100})) == 1)
                require(f.call(lib, "_DNSServiceProcessResult", {ref}) == 0, "DNSServiceProcessResult");
        }
        static_cast<void>(f.call(lib, "_DNSServiceRefDeallocate", {ref}));
        require(seen.size() == expected, "DNSServiceQueryRecord " + std::string(name) + " callbacks");
    };

    query("txt.example.test", 16, 1);
    require(seen[0].error == 0 && seen[0].flags == 2 && seen[0].name == "txt.example.test." && seen[0].type == 16 && seen[0].klass == 1 &&
            seen[0].rdata == Bytes{3, 'v', '=', '1'} && seen[0].ttl == 300 && seen[0].context == 0x1234,
            "the TXT record behind the CNAME (kDNSServiceFlagsAdd)");
    query("mx.example.test.", 15, 1);
    auto mx = Bytes{0, 10};
    const auto exchange = wire("mx.example.test");
    mx.insert(mx.end(), exchange.begin(), exchange.end());
    require(seen[0].error == 0 && seen[0].type == 15 && seen[0].rdata == mx && seen[0].ttl == 120, "the MX exchange name uncompressed");
    query("two.example.test", 1, 2);
    require(seen[0].flags == 3 && seen[1].flags == 2 && seen[0].rdata == Bytes({192, 0, 2, 1}) && seen[1].rdata == Bytes({192, 0, 2, 2}),
            "two A records, kDNSServiceFlagsMoreComing on the first");
    query("missing.example.test", 1, 1);
    require(seen[0].error == -65538 && seen[0].rdata.empty() && seen[0].type == 1, "NXDOMAIN: kDNSServiceErr_NoSuchName");
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceQueryRecord", {cell, 0, 0, cstring("printer.local."), 16, 1, reply, 0})) == -65544,
            "a multicast (.local) record query is unsupported");
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceQueryRecord", {cell, 0, 0, 0, 16, 1, reply, 0})) == -65540, "no name: BadParam");
    alchemy::gui::network::set_unicast_servers_for_testing(std::vector{alchemy::host::net::Address::ipv4({192, 0, 2, 53}, 53)});
    alchemy::network_policy::set_mode_for_testing(alchemy::network_policy::Mode::loopback);
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceQueryRecord", {cell, 0, 0, cstring("txt.example.test"), 16, 1, reply, 0})) == -65538,
            "ALCHEMY_NETWORK=loopback with no loopback server: refused");
    alchemy::network_policy::set_mode_for_testing(std::nullopt);
    alchemy::gui::network::set_unicast_servers_for_testing(std::nullopt);
    seen_list = nullptr;
}

void test_sessions(Fixture& f, Harness& h, HttpsServer& server) {
    const auto data_task = [&](Address session, const std::string& path, Address handler) {
        const auto task = f.send(session, "dataTaskWithURL:completionHandler:", {f.url(server.base() + path), handler});
        require(task != 0, "dataTaskWithURL:completionHandler:");
        static_cast<void>(f.send(task, "resume"));
        return task;
    };

    // 1. No delegate: the self-signed server is rejected before any request byte is sent.
    const auto shared = f.send(f.cls("NSURLSession"), "sharedSession");
    h.record.reset();
    static_cast<void>(data_task(shared, "/hello-untrusted", h.completion));
    h.wait("untrusted request");
    require(h.record.error == net::url_error::certificate_untrusted, "untrusted server gave error " + std::to_string(h.record.error));
    for (const auto& request : server.requests())
        require(request.find("/hello-untrusted") == std::string::npos, "the untrusted server received the request");

    // 2. A delegate accepts the server trust: completion handler with data.
    const auto delegate = h.delegate();
    const auto session = h.session(delegate);
    h.record.reset();
    const auto task = data_task(session, "/hello", h.completion);
    h.wait("trusted request");
    {
        std::lock_guard lock(h.record.mutex);
        require(h.record.error == 0 && h.record.status == 200 && std::string(h.record.data.begin(), h.record.data.end()) == "hello world",
                "trusted request: error " + std::to_string(h.record.error) + " status " + std::to_string(h.record.status));
        require(h.record.challenges >= 1, "the server-trust challenge was not delivered");
    }
    const auto response = f.send(task, "response");
    require(f.text(f.send(response, "MIMEType")) == "text/plain" && f.text(f.send(response, "textEncodingName")) == "utf-8", "MIME type / encoding");
    require(f.send(task, "state") == 3, "NSURLSessionTaskStateCompleted");

    // 3. Redirects are followed.
    h.record.reset();
    const auto redirected = data_task(session, "/redirect", h.completion);
    h.wait("redirect");
    require(h.record.status == 200 && std::string(h.record.data.begin(), h.record.data.end()) == "hello world", "redirect not followed");
    require(f.text(f.send(f.send(f.send(redirected, "currentRequest"), "URL"), "path")) == "/hello", "currentRequest after the redirect");

    // 4. Upload with a body.
    h.record.reset();
    const auto request = f.send(f.cls("NSMutableURLRequest"), "requestWithURL:", {f.url(server.base() + "/echo")});
    static_cast<void>(f.send(request, "setHTTPMethod:", {f.string("POST")}));
    static_cast<void>(f.send(request, "setValue:forHTTPHeaderField:", {f.string("application/json"), f.string("Content-Type")}));
    require(f.text(f.send(request, "valueForHTTPHeaderField:", {f.string("content-type")})) == "application/json", "header lookup is case-insensitive");
    const auto body = sec::bridge()->data(Bytes{'{', '"', 'a', '"', ':', '1', '}'});
    const auto upload = f.send(session, "uploadTaskWithRequest:fromData:completionHandler:", {request, body, h.completion});
    static_cast<void>(f.send(upload, "resume"));
    h.wait("upload");
    require(std::string(h.record.data.begin(), h.record.data.end()) == "{\"a\":1}", "echoed upload body");

    // 5. Download to a file.
    h.record.reset();
    const auto download = f.send(session, "downloadTaskWithURL:completionHandler:", {f.url(server.base() + "/download"), h.download_completion});
    static_cast<void>(f.send(download, "resume"));
    h.wait("download");
    require(h.record.file_size == 100000 && h.record.response_name == "payload.bin", "download size " + std::to_string(h.record.file_size));

    // 6. Delegate-driven data task (response disposition, streamed data, completion).
    h.record.reset();
    const auto streamed = f.send(session, "dataTaskWithURL:", {f.url(server.base() + "/download")});
    static_cast<void>(f.send(streamed, "resume"));
    h.wait("delegate data task");
    require(h.record.responses == 1 && h.record.status == 200 && h.record.data.size() == 100000 && h.record.error == 0, "delegate data task");
    require(f.send(streamed, "countOfBytesReceived") == 100000, "countOfBytesReceived");

    // 7. HTTP Basic authentication through the task challenge.
    h.record.reset();
    static_cast<void>(data_task(session, "/auth", h.completion));
    h.wait("authentication");
    require(h.record.status == 200 && std::string(h.record.data.begin(), h.record.data.end()) == "authorized", "Basic authentication");

    // 8. Cancellation.
    h.record.reset();
    const auto slow = data_task(session, "/slow", h.completion);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    static_cast<void>(f.send(slow, "cancel"));
    h.wait("cancellation");
    require(h.record.error == net::url_error::cancelled, "cancelled task error " + std::to_string(h.record.error));

    // 9. Invalidation reaches the delegate.
    static_cast<void>(f.send(session, "finishTasksAndInvalidate"));
    eventually([&] { std::lock_guard lock(h.record.mutex); return h.record.invalidated == 1; }, "didBecomeInvalidWithError:");
    require(server.error().empty(), "server error: " + server.error());
}

// NSURLCache and NSCachedURLResponse, directly and through a session's cache.
void test_url_cache(Fixture& f, Harness& h, HttpsServer& server) {
    const auto b = sec::bridge();
    const auto text_of = [&] { std::lock_guard lock(h.record.mutex); return std::string(h.record.data.begin(), h.record.data.end()); };

    // 1. The cache's own API.
    alchemy::CallRegs sizes;
    sizes.x[2] = 1024 * 1024; sizes.x[3] = 0; sizes.x[4] = 0;
    const auto cache = f.objc.send(f.send(f.cls("NSURLCache"), "alloc"), "initWithMemoryCapacity:diskCapacity:diskPath:", sizes).x0;
    require(f.send(cache, "memoryCapacity") == 1024 * 1024 && f.send(cache, "currentMemoryUsage") == 0, "a new cache");
    const auto request = f.send(f.cls("NSURLRequest"), "requestWithURL:", {f.url("https://cache.example/item#part")});
    const auto other = f.send(f.cls("NSURLRequest"), "requestWithURL:", {f.url("https://cache.example/item")});
    alchemy::CallRegs fields;
    fields.x[2] = f.url("https://cache.example/item"); fields.x[3] = f.string("text/plain"); fields.x[4] = 5; fields.x[5] = 0;
    const auto response = f.objc.send(f.send(f.cls("NSURLResponse"), "alloc"), "initWithURL:MIMEType:expectedContentLength:textEncodingName:", fields).x0;
    const auto cached_with = [&](Bytes data, std::uint64_t policy) {
        alchemy::CallRegs registers;
        registers.x[2] = response; registers.x[3] = b->data(data); registers.x[4] = 0; registers.x[5] = policy;
        return f.objc.send(f.send(f.cls("NSCachedURLResponse"), "alloc"), "initWithResponse:data:userInfo:storagePolicy:", registers).x0;
    };
    const auto entry = cached_with(Bytes{'h', 'e', 'l', 'l', 'o'}, 0);
    require(f.send(entry, "response") == response && f.send(entry, "storagePolicy") == 0 && f.cf.length(f.send(entry, "data")) == 5,
            "NSCachedURLResponse accessors");
    static_cast<void>(f.send(cache, "storeCachedResponse:forRequest:", {entry, request}));
    require(f.send(cache, "cachedResponseForRequest:", {other}) == entry, "the fragment is not part of the key");
    require(f.send(cache, "currentMemoryUsage") > 5 && f.send(cache, "currentDiskUsage") == 0, "memory usage");
    static_cast<void>(f.send(cache, "removeCachedResponseForRequest:", {other}));
    require(f.send(cache, "cachedResponseForRequest:", {request}) == 0 && f.send(cache, "currentMemoryUsage") == 0, "removeCachedResponseForRequest:");
    static_cast<void>(f.send(cache, "storeCachedResponse:forRequest:", {cached_with(Bytes{'x'}, 2), request}));
    require(f.send(cache, "cachedResponseForRequest:", {request}) == 0, "NSURLCacheStorageNotAllowed is not stored");
    static_cast<void>(f.send(cache, "storeCachedResponse:forRequest:", {cached_with(Bytes(60 * 1024, 'x'), 0), request}));
    require(f.send(cache, "cachedResponseForRequest:", {request}) == 0, "a response over 5 % of the cache is not stored");
    static_cast<void>(f.send(cache, "storeCachedResponse:forRequest:", {entry, request}));
    static_cast<void>(f.send(cache, "removeAllCachedResponses"));
    require(f.send(cache, "cachedResponseForRequest:", {request}) == 0, "removeAllCachedResponses");
    const auto shared = f.send(f.cls("NSURLCache"), "sharedURLCache");
    require(shared != 0 && f.send(shared, "memoryCapacity") == 4 * 1024 * 1024, "the shared cache");

    // 2. A session's cache: an ephemeral configuration has a private one.
    const auto delegate = h.delegate();
    const auto session = h.session(delegate);
    const auto session_cache = f.send(f.send(session, "configuration"), "URLCache");
    require(session_cache != 0 && session_cache != shared, "an ephemeral session's private cache");
    const auto fetch = [&](const std::string& path, std::uint64_t policy = 0, bool with_completion = true) {
        alchemy::CallRegs registers;
        registers.x[2] = f.url(server.base() + path); registers.x[3] = policy; registers.v[0][0] = std::bit_cast<std::uint64_t>(60.0);
        const auto value = f.objc.send(f.cls("NSURLRequest"), "requestWithURL:cachePolicy:timeoutInterval:", registers).x0;
        h.record.reset();
        const auto task = with_completion ? f.send(session, "dataTaskWithRequest:completionHandler:", {value, h.completion})
                                          : f.send(session, "dataTaskWithRequest:", {value});
        static_cast<void>(f.send(task, "resume"));
        h.wait("GET " + path);
        return text_of();
    };
    // A fresh response (max-age) is served from the cache: one request reaches the server.
    require(fetch("/cached") == "cached 1" && fetch("/cached") == "cached 1" && server.hits("GET /cached") == 1, "max-age: served from the cache");
    require(h.record.status == 200, "the cached response's status");
    // NSURLRequestReloadIgnoringLocalCacheData goes to the server (and stores the new response).
    require(fetch("/cached", 1) == "cached 2" && fetch("/cached") == "cached 2" && server.hits("GET /cached") == 2, "ReloadIgnoringLocalCacheData");
    // no-cache with an ETag: revalidated each time; 304 serves the cached body.
    require(fetch("/validated") == "validated 1" && fetch("/validated") == "validated 1" && server.hits("GET /validated") == 2, "ETag revalidation");
    // no-store is never cached.
    require(fetch("/no-store") == "no-store 1" && fetch("/no-store") == "no-store 2", "no-store");
    // ReturnCacheDataDontLoad: a cached response, or NSURLErrorResourceUnavailable without a network request.
    require(fetch("/cached", 3) == "cached 2" && server.hits("GET /cached") == 2, "ReturnCacheDataDontLoad with a cached response");
    static_cast<void>(fetch("/hello-uncached", 3));
    require(h.record.error == net::url_error::resource_unavailable && server.hits("GET /hello-uncached") == 0, "ReturnCacheDataDontLoad without one");
    // The delegate's willCacheResponse: decides; nil keeps the response out of the cache.
    static_cast<void>(f.send(session_cache, "removeAllCachedResponses"));
    h.refuse_cache = true;
    static_cast<void>(fetch("/cached", 0, false));
    require(h.record.will_cache == 1 && f.send(session_cache, "cachedResponseForRequest:", {f.send(f.cls("NSURLRequest"), "requestWithURL:",
            {f.url(server.base() + "/cached")})}) == 0, "willCacheResponse: answered nil");
    h.refuse_cache = false;
    static_cast<void>(fetch("/cached", 0, false));
    require(h.record.will_cache == 1 && text_of() == "cached 4" && fetch("/cached") == "cached 4" && server.hits("GET /cached") == 4,
            "willCacheResponse: passed the response through");
    static_cast<void>(f.send(session, "invalidateAndCancel"));
    require(server.error().empty(), "server error: " + server.error());
    std::cout << "URL cache: storage, freshness, revalidation, policies and willCacheResponse:\n";
}

// A loopback TCP server: `serve` runs for each accepted connection on its own thread.
class LoopbackServer {
public:
    explicit LoopbackServer(std::function<void(SOCKET)> serve) : serve_(std::move(serve)) {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 8) == 0, "listen failed");
        int size = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            while (!stop_) {
                fd_set set;
                FD_ZERO(&set);
                FD_SET(listener_, &set);
                timeval timeout{0, 50'000};
                if (select(0, &set, nullptr, nullptr, &timeout) <= 0) continue;
                const auto client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) continue;
                connections_.emplace_back([this, client] { serve_(client); closesocket(client); });
            }
        });
    }
    ~LoopbackServer() {
        stop_ = true;
        if (thread_.joinable()) thread_.join();
        for (auto& connection : connections_) if (connection.joinable()) connection.join();
        closesocket(listener_);
    }
    [[nodiscard]] std::uint16_t port() const { return port_; }

private:
    std::function<void(SOCKET)> serve_;
    SOCKET listener_{};
    std::uint16_t port_{};
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::vector<std::thread> connections_;
};

void send_all(SOCKET client, const net::websocket::Bytes& bytes) {
    std::size_t sent = 0;
    while (sent < bytes.size()) {
        const auto count = send(client, reinterpret_cast<const char*>(bytes.data() + sent), static_cast<int>(bytes.size() - sent), 0);
        if (count <= 0) return;
        sent += static_cast<std::size_t>(count);
    }
}

// The WebSocket framing on its own.
void test_websocket_framing() {
    namespace ws = net::websocket;
    require(ws::accept_for("dGhlIHNhbXBsZSBub25jZQ==") == "s3pPLMBiTxaQ9kYGzzhZRbK+xOo=", "the RFC 6455 accept sample");
    for (const std::size_t size : {std::size_t{0}, std::size_t{125}, std::size_t{126}, std::size_t{65535}, std::size_t{65536}}) {
        ws::Frame frame;
        frame.opcode = ws::Opcode::binary;
        frame.payload.resize(size);
        for (std::size_t index = 0; index < size; ++index) frame.payload[index] = static_cast<std::uint8_t>(index * 7);
        const auto bytes = ws::encode(frame, std::array<std::uint8_t, 4>{1, 2, 3, 4});
        ws::Decoder decoder;
        decoder.feed(bytes.data(), bytes.size() / 2);
        require(!decoder.next(1 << 20) || size == 0, "half a frame is not a frame");
        decoder.feed(bytes.data() + bytes.size() / 2, bytes.size() - bytes.size() / 2);
        auto decoded = decoder.next(1 << 20);
        if (size == 0 && !decoded) decoded = decoder.next(1 << 20);
        require(decoded && decoded->masked && decoded->fin && decoded->payload == frame.payload, "a masked frame round-trips: " + std::to_string(size));
    }
    const ws::Bytes reserved{0xc1, 0x00};
    ws::Decoder decoder;
    decoder.feed(reserved.data(), reserved.size());
    bool threw = false;
    try { static_cast<void>(decoder.next(100)); } catch (const ws::ProtocolError& error) { threw = error.code == 1002; }
    require(threw, "reserved bits are a protocol error");
    const auto big = ws::encode({true, ws::Opcode::text, false, ws::Bytes(200, 'x')}, std::nullopt);
    ws::Decoder limited;
    limited.feed(big.data(), big.size());
    threw = false;
    try { static_cast<void>(limited.next(100)); } catch (const ws::ProtocolError& error) { threw = error.code == 1009; }
    require(threw, "a frame over the limit is 1009");
}

// NSURLSessionStreamTask and NSURLSessionWebSocketTask.
void test_socket_tasks(Fixture& f, Harness& h, HttpsServer& https) {
    namespace ws = net::websocket;
    const auto b = sec::bridge();
    struct Results {
        std::mutex mutex;
        std::vector<std::string> reads, messages;
        std::vector<bool> eofs;
        int writes{}, write_errors{}, pongs{}, receive_errors{};
    } results;
    static Results* live = nullptr;
    live = &results;
    static Address read_block = 0, write_block = 0, receive_block = 0, pong_block = 0;
    if (!read_block) {
        // (data, atEOF, error)
        read_block = f.block(f.process.install_function("test_stream_read", [&f](CpuState& s, GuestMemory&) {
            std::lock_guard lock(live->mutex);
            const auto bytes = s.x[1] ? sec::bridge()->bytes(s.x[1]) : Bytes{};
            live->reads.emplace_back(s.x[3] ? "error " + std::to_string(f.objc.send(s.x[3], "code").x0) : std::string(bytes.begin(), bytes.end()));
            live->eofs.push_back((s.x[2] & 0xff) != 0);
            s.x[0] = 0;
        }, "alchemy.test"));
        // (error)
        write_block = f.block(f.process.install_function("test_stream_write", [](CpuState& s, GuestMemory&) {
            std::lock_guard lock(live->mutex);
            ++(s.x[1] ? live->write_errors : live->writes);
            s.x[0] = 0;
        }, "alchemy.test"));
        // (message, error)
        receive_block = f.block(f.process.install_function("test_ws_receive", [&f](CpuState& s, GuestMemory&) {
            std::lock_guard lock(live->mutex);
            if (s.x[2]) { ++live->receive_errors; s.x[0] = 0; return; }
            const auto type = f.objc.send(s.x[1], "type").x0;
            if (type == 1) live->messages.push_back("text:" + f.cf.utf8(f.objc.send(s.x[1], "string").x0));
            else {
                const auto bytes = sec::bridge()->bytes(f.objc.send(s.x[1], "data").x0);
                live->messages.push_back("data:" + std::string(bytes.begin(), bytes.end()));
            }
            s.x[0] = 0;
        }, "alchemy.test"));
        pong_block = f.block(f.process.install_function("test_ws_pong", [](CpuState& s, GuestMemory&) {
            std::lock_guard lock(live->mutex);
            if (!s.x[1]) ++live->pongs;
            s.x[0] = 0;
        }, "alchemy.test"));
    }
    const auto count_of = [&](auto member) { std::lock_guard lock(results.mutex); return member(results); };
    const auto session = h.session(h.delegate());

    std::cout << "[network] 1. A stream task to an echo server: write, read back, clo" << std::endl;
    // 1. A stream task to an echo server: write, read back, closeWrite, the end of the stream, completion.
    LoopbackServer echo([](SOCKET client) {
        char buffer[4096];
        for (;;) {
            const auto got = recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) break;
            send(client, buffer, got, 0);
        }
        shutdown(client, SD_SEND);
    });
    alchemy::CallRegs target;
    target.x[2] = f.string("127.0.0.1"); target.x[3] = echo.port();
    const auto stream = f.objc.send(session, "streamTaskWithHostName:port:", target).x0;
    require(stream != 0 && f.objc.send(stream, "isKindOfClass:", alchemy::CallRegs{{0, 0, f.cls("NSURLSessionStreamTask")}}).x0 == 1, "a stream task");
    h.record.reset();
    static_cast<void>(f.send(stream, "resume"));
    const auto write = [&](Address task, const std::string& text) {
        alchemy::CallRegs registers;
        registers.x[2] = b->data(Bytes(text.begin(), text.end())); registers.x[3] = write_block; registers.set_d(0, 10);
        static_cast<void>(f.objc.send(task, "writeData:timeout:completionHandler:", registers));
    };
    const auto read = [&](Address task, std::uint64_t minimum, std::uint64_t maximum) {
        alchemy::CallRegs registers;
        registers.x[2] = minimum; registers.x[3] = maximum; registers.x[4] = read_block; registers.set_d(0, 10);
        static_cast<void>(f.objc.send(task, "readDataOfMinLength:maxLength:timeout:completionHandler:", registers));
    };
    write(stream, "stream one");
    read(stream, 10, 64);
    eventually([&] { return count_of([](Results& r) { return r.reads.size(); }) == 1; }, "the stream read");
    require(count_of([](Results& r) { return r.reads[0]; }) == "stream one" && count_of([](Results& r) { return r.writes; }) == 1, "echoed: " +
            count_of([](Results& r) { return r.reads[0]; }));
    // maximumLength splits what arrived; the rest waits for the next read.
    write(stream, "abcdefgh");
    read(stream, 4, 4);
    read(stream, 4, 4);
    eventually([&] { return count_of([](Results& r) { return r.reads.size(); }) == 3; }, "split reads");
    require(count_of([](Results& r) { return r.reads[1] + "|" + r.reads[2]; }) == "abcd|efgh", "reads bounded by maxLength");
    static_cast<void>(f.send(stream, "closeWrite"));
    read(stream, 1, 64);
    eventually([&] { return count_of([](Results& r) { return r.reads.size(); }) == 4; }, "the end of the stream");
    require(count_of([](Results& r) { return r.eofs[3] && r.reads[3].empty(); }), "atEOF after the server's close");
    h.wait("the stream task completes");
    require(h.record.error == 0, "a stream task closed on both sides completes without an error: " + std::to_string(h.record.error));

    std::cout << "[network] 2. TLS on a stream task (startSecureConnection before res" << std::endl;
    // 2. TLS on a stream task (startSecureConnection before resume), against the HTTPS server; trust through the delegate.
    alchemy::CallRegs secure_target;
    secure_target.x[2] = f.string("localhost"); secure_target.x[3] = https.port();
    const auto secure = f.objc.send(session, "streamTaskWithHostName:port:", secure_target).x0;
    static_cast<void>(f.send(secure, "startSecureConnection"));
    h.record.reset();
    static_cast<void>(f.send(secure, "resume"));
    write(secure, "GET /hello HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
    std::string reply;
    for (int round = 0; round < 8 && reply.find("hello world") == std::string::npos; ++round) {
        const auto before = count_of([](Results& r) { return r.reads.size(); });
        read(secure, 1, 4096);
        eventually([&] { return count_of([](Results& r) { return r.reads.size(); }) > before; }, "a TLS stream read");
        reply += count_of([](Results& r) { return r.reads.back(); });
    }
    require(reply.find("HTTP/1.1 200 OK") == 0 && reply.find("hello world") != std::string::npos, "an HTTPS request over a TLS stream task: " + reply);
    static_cast<void>(f.send(secure, "cancel"));
    h.wait("the TLS stream task is cancelled");
    require(h.record.error == net::url_error::cancelled, "cancel completes a stream task with NSURLErrorCancelled");

    std::cout << "[network] 3. WebSockets against an in-test server: it echoes, fragm" << std::endl;
    // 3. WebSockets against an in-test server: it echoes, fragments "fragment", answers pings, closes on "close-me"
    //    with 4000 "bye", and answers a client close.
    std::atomic<int> server_closes{0};
    LoopbackServer server([&server_closes](SOCKET client) {
        std::string head;
        char buffer[4096];
        while (head.find("\r\n\r\n") == std::string::npos) {
            const auto got = recv(client, buffer, sizeof(buffer), 0);
            if (got <= 0) return;
            head.append(buffer, static_cast<std::size_t>(got));
        }
        std::string key, protocols;
        for (std::size_t at = 0; at < head.size();) {
            auto next = head.find("\r\n", at);
            if (next == std::string::npos) break;
            const auto line = head.substr(at, next - at);
            const auto lower = sec::lower(line);
            if (lower.starts_with("sec-websocket-key:")) key = line.substr(line.find(':') + 2);
            if (lower.starts_with("sec-websocket-protocol:")) protocols = line.substr(line.find(':') + 2);
            at = next + 2;
        }
        std::string response = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: " +
            ws::accept_for(key) + "\r\n";
        if (protocols.find("chat") != std::string::npos) response += "Sec-WebSocket-Protocol: chat\r\n";
        response += "\r\n";
        send(client, response.data(), static_cast<int>(response.size()), 0);
        ws::Decoder decoder;
        const auto rest = head.substr(head.find("\r\n\r\n") + 4);
        decoder.feed(reinterpret_cast<const std::uint8_t*>(rest.data()), rest.size());
        for (;;) {
            auto frame = decoder.next(1 << 20);
            if (!frame) {
                const auto got = recv(client, buffer, sizeof(buffer), 0);
                if (got <= 0) return;
                decoder.feed(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(got));
                continue;
            }
            if (!frame->masked) return;   // client frames are masked
            if (frame->opcode == ws::Opcode::ping) {
                send_all(client, ws::encode({true, ws::Opcode::pong, false, frame->payload}, std::nullopt));
            } else if (frame->opcode == ws::Opcode::close) {
                ++server_closes;
                send_all(client, ws::encode({true, ws::Opcode::close, false, frame->payload}, std::nullopt));
                return;
            } else if (std::string(frame->payload.begin(), frame->payload.end()) == "fragment") {
                send_all(client, ws::encode({false, ws::Opcode::text, false, {'f', 'r'}}, std::nullopt));
                send_all(client, ws::encode({true, ws::Opcode::continuation, false, {'a', 'g'}}, std::nullopt));
            } else if (std::string(frame->payload.begin(), frame->payload.end()) == "close-me") {
                send_all(client, ws::encode({true, ws::Opcode::close, false, ws::close_payload(4000, "bye")}, std::nullopt));
                // the client's answering close, then the end
                for (int round = 0; round < 50; ++round) {
                    auto answer = decoder.next(1 << 20);
                    if (answer && answer->opcode == ws::Opcode::close) break;
                    const auto got = recv(client, buffer, sizeof(buffer), 0);
                    if (got <= 0) break;
                    decoder.feed(reinterpret_cast<const std::uint8_t*>(buffer), static_cast<std::size_t>(got));
                }
                return;
            } else {
                send_all(client, ws::encode({true, frame->opcode, false, frame->payload}, std::nullopt));
            }
        }
    });
    const auto ws_url = "ws://127.0.0.1:" + std::to_string(server.port()) + "/chat";
    const auto socket_task = f.send(session, "webSocketTaskWithURL:protocols:", {f.url(ws_url), b->array({f.string("chat"), f.string("other")})});
    require(f.send(socket_task, "maximumMessageSize") == 1024 * 1024, "the default maximumMessageSize");
    h.record.reset();
    static_cast<void>(f.send(socket_task, "resume"));
    const auto message = [&](bool text, const std::string& value) {
        const auto object = f.send(f.cls("NSURLSessionWebSocketMessage"), "alloc");
        return text ? f.send(object, "initWithString:", {f.string(value)}) : f.send(object, "initWithData:", {b->data(Bytes(value.begin(), value.end()))});
    };
    const auto send_message = [&](bool text, const std::string& value) {
        static_cast<void>(f.send(socket_task, "sendMessage:completionHandler:", {message(text, value), write_block}));
    };
    const auto receive = [&] { static_cast<void>(f.send(socket_task, "receiveMessageWithCompletionHandler:", {receive_block})); };
    const auto messages = [&] { return count_of([](Results& r) { return r.messages.size(); }); };
    send_message(true, "hello");
    receive();
    eventually([&] { return messages() == 1; }, "a text message echoed");
    send_message(false, "bytes");
    receive();
    eventually([&] { return messages() == 2; }, "a data message echoed");
    send_message(true, "fragment");
    receive();
    eventually([&] { return messages() == 3; }, "a fragmented message");
    require(count_of([](Results& r) { return r.messages[0] + "," + r.messages[1] + "," + r.messages[2]; }) == "text:hello,data:bytes,text:frag",
            "WebSocket messages: " + count_of([](Results& r) { return r.messages[0] + "," + r.messages[1] + "," + r.messages[2]; }));
    static_cast<void>(f.send(socket_task, "sendPingWithPongReceiveHandler:", {pong_block}));
    eventually([&] { return count_of([](Results& r) { return r.pongs; }) == 1; }, "the pong");
    const auto response = f.send(socket_task, "response");
    require(response && f.send(response, "statusCode") == 101, "the handshake response");
    alchemy::CallRegs close;
    close.x[2] = 1000; close.x[3] = b->data(Bytes{'d', 'o', 'n', 'e'});
    static_cast<void>(f.objc.send(socket_task, "cancelWithCloseCode:reason:", close));
    h.wait("the WebSocket closes");
    require(h.record.error == 0 && server_closes == 1 && f.send(socket_task, "closeCode") == 1000, "a client close: error " +
            std::to_string(h.record.error));

    std::cout << "[network] 4. The server closes: a pending receive fails; closeCode " << std::endl;
    // 4. The server closes: a pending receive fails; closeCode and closeReason are the server's.
    const auto closing = f.send(session, "webSocketTaskWithURL:", {f.url(ws_url)});
    h.record.reset();
    static_cast<void>(f.send(closing, "resume"));
    static_cast<void>(f.send(closing, "sendMessage:completionHandler:", {message(true, "close-me"), write_block}));
    static_cast<void>(f.send(closing, "receiveMessageWithCompletionHandler:", {receive_block}));
    h.wait("the server's close");
    eventually([&] { return count_of([](Results& r) { return r.receive_errors; }) == 1; }, "the pending receive fails");
    const auto reason = f.send(closing, "closeReason");
    require(f.send(closing, "closeCode") == 4000 && reason && f.cf.length(reason) == 3, "the server's close code and reason");
    static_cast<void>(f.send(session, "invalidateAndCancel"));
    std::cout << "Stream tasks (echo, TLS) and WebSocket tasks (messages, fragments, ping, closes)\n";
}

// NSURLProtocol: a guest-visible subclass for alchemy-test: URLs, by path.
void test_url_protocols(Fixture& f, Harness& h, HttpsServer& server) {
    const auto b = sec::bridge();
    const auto text_of = [&] { std::lock_guard lock(h.record.mutex); return std::string(h.record.data.begin(), h.record.data.end()); };
    struct Counts { std::atomic<int> started{}, stopped{}; } counts;
    static Counts* live = nullptr;
    static Address test_class = 0;
    static std::string redirect_target;
    live = &counts;
    redirect_target = server.base() + "/hello";
    // Class objects in CF collections (protocolClasses), as Foundation's class_objects.cpp provides in apps.
    f.cf.set_foreign_adopter([&f](std::uint64_t address) {
        if (!address || !(f.call(alchemy::objc_library, "_object_isClass", {address}) & 0xff)) return false;
        f.process.objects().adopt(address, 40, f.engine.read64(address), alchemy::ObjectKind::instance, nullptr, true);
        return true;
    });
    const auto path_of = [&f](Address request) { return f.text(f.send(f.send(request, "URL"), "path")); };
    if (!test_class) {
        test_class = f.objc.register_native_class("AlchemyTestURLProtocol", f.cls("NSURLProtocol"), 16);
        static_cast<void>(f.objc.add_native_method(test_class, "canInitWithRequest:", [&f](CpuState& s, GuestMemory&) {
            const auto url = s.x[2] ? f.objc.send(s.x[2], "URL").x0 : 0;
            s.x[0] = url && f.cf.utf8(f.objc.send(url, "scheme").x0) == "alchemy-test";
        }, true, "B@:@"));
        static_cast<void>(f.objc.add_native_method(test_class, "stopLoading", [](CpuState& s, GuestMemory&) {
            ++live->stopped; s.x[0] = 0; }, false, "v@:"));
        static_cast<void>(f.objc.add_native_method(test_class, "startLoading", [&f, path_of](CpuState& s, GuestMemory&) {
            ++live->started;
            const auto bridge = sec::bridge();
            const auto self = s.x[0];
            const auto client = f.objc.send(self, "client").x0;
            const auto request = f.objc.send(self, "request").x0;
            const auto path = path_of(request);
            const auto respond = [&f, bridge, self, client, request](const std::string& body, std::uint64_t policy) {
                alchemy::CallRegs fields;
                fields.x[2] = f.objc.send(request, "URL").x0; fields.x[3] = f.cf.string("text/plain");
                fields.x[4] = body.size(); fields.x[5] = 0;
                const auto response = f.objc.send(f.objc.send(f.cls("NSURLResponse"), "alloc").x0,
                                                  "initWithURL:MIMEType:expectedContentLength:textEncodingName:", fields).x0;
                alchemy::CallRegs registers;
                registers.x[2] = self; registers.x[3] = response; registers.x[4] = policy;
                static_cast<void>(f.objc.send(client, "URLProtocol:didReceiveResponse:cacheStoragePolicy:", registers));
                bridge->release(response);
                for (std::size_t at = 0; at < body.size(); at += 5) {   // in 5-byte pieces
                    const auto piece = bridge->data(Bytes(body.begin() + static_cast<std::ptrdiff_t>(at),
                                                          body.begin() + static_cast<std::ptrdiff_t>(std::min(body.size(), at + 5))));
                    alchemy::CallRegs data;
                    data.x[2] = self; data.x[3] = piece;
                    static_cast<void>(f.objc.send(client, "URLProtocol:didLoadData:", data));
                    bridge->release(piece);
                }
                alchemy::CallRegs done;
                done.x[2] = self;
                static_cast<void>(f.objc.send(client, "URLProtocolDidFinishLoading:", done));
            };
            if (path == "/hello") {
                respond("protocol hello", 2);
            } else if (path == "/cache") {
                respond("protocol cached", 0);
            } else if (path == "/async") {
                bridge->retain(self);
                bridge->dispatch_async(bridge->call(sec::libsystem_library, "_dispatch_get_global_queue", {0, 0}), [respond, bridge, self] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    respond("from another thread", 2);
                    bridge->release(self);
                });
            } else if (path == "/fail") {
                const auto error = bridge->error("AlchemyTest", 42, "the test protocol failed");
                alchemy::CallRegs registers;
                registers.x[2] = self; registers.x[3] = error;
                static_cast<void>(f.objc.send(client, "URLProtocol:didFailWithError:", registers));
                bridge->release(error);
            } else if (path == "/redirect") {
                const auto target = f.objc.send(f.cls("NSURLRequest"), "requestWithURL:", alchemy::CallRegs{{0, 0, f.objc.send(f.cls("NSURL"),
                    "URLWithString:", alchemy::CallRegs{{0, 0, f.cf.string(redirect_target)}}).x0}}).x0;
                alchemy::CallRegs registers;
                registers.x[2] = self; registers.x[3] = target; registers.x[4] = 0;
                static_cast<void>(f.objc.send(client, "URLProtocol:wasRedirectedToRequest:redirectResponse:", registers));
            }
            s.x[0] = 0;
        }, false, "v@:"));
    }

    // The base class and request properties.
    require(f.send(f.cls("NSURLProtocol"), "canInitWithRequest:", {f.send(f.cls("NSURLRequest"), "requestWithURL:", {f.url("alchemy-test://x/hello")})}) == 0,
            "NSURLProtocol takes no request itself");
    const auto marked = f.send(f.cls("NSMutableURLRequest"), "requestWithURL:", {f.url("https://example.com/")});
    static_cast<void>(f.send(f.cls("NSURLProtocol"), "setProperty:forKey:inRequest:", {f.string("yes"), f.string("AlchemySeen"), marked}));
    require(f.text(f.send(f.cls("NSURLProtocol"), "propertyForKey:inRequest:", {f.string("AlchemySeen"), f.send(marked, "copy")})) == "yes",
            "a request property travels with copies");
    static_cast<void>(f.send(f.cls("NSURLProtocol"), "removePropertyForKey:inRequest:", {f.string("AlchemySeen"), marked}));
    require(f.send(f.cls("NSURLProtocol"), "propertyForKey:inRequest:", {f.string("AlchemySeen"), marked}) == 0, "removePropertyForKey:inRequest:");

    std::cout << "[network] A session with the class in protocolClasses." << std::endl;
    // A session with the class in protocolClasses.
    const auto configuration = f.send(f.cls("NSURLSessionConfiguration"), "ephemeralSessionConfiguration");
    static_cast<void>(f.send(configuration, "setProtocolClasses:", {b->array({test_class})}));
    const auto session = f.send(f.cls("NSURLSession"), "sessionWithConfiguration:delegate:delegateQueue:", {configuration, h.delegate(), 0});
    const auto fetch = [&](Address in, const std::string& url, bool with_completion = true) {
        h.record.reset();
        const auto task = with_completion ? f.send(in, "dataTaskWithURL:completionHandler:", {f.url(url), h.completion})
                                          : f.send(in, "dataTaskWithURL:", {f.url(url)});
        static_cast<void>(f.send(task, "resume"));
        h.wait(url);
        return text_of();
    };
    require(fetch(session, "alchemy-test://x/hello") == "protocol hello" && h.record.error == 0, "a protocol's load: " + text_of());
    eventually([&] { return counts.stopped.load() == 1; }, "stopLoading after the load");
    require(counts.started == 1 && counts.stopped == 1, "startLoading and stopLoading once each");
    require(fetch(session, "alchemy-test://x/hello", false) == "protocol hello" && h.record.responses == 1, "a delegate-driven protocol load");
    require(fetch(session, "alchemy-test://x/async") == "from another thread", "client calls from another thread");
    static_cast<void>(fetch(session, "alchemy-test://x/fail"));
    require(h.record.error == 42 && text_of().empty(), "the protocol's error reaches the task");
    // A redirect out of the custom scheme continues on the HTTP stack.
    require(fetch(session, "alchemy-test://x/redirect") == "hello world" && h.record.status == 200, "a protocol redirect into HTTPS: " + text_of());
    // The storage policy decides caching (NSURLCacheStorageAllowed here, NotAllowed for /hello).
    const auto cache = f.send(configuration, "URLCache");
    static_cast<void>(fetch(session, "alchemy-test://x/cache"));
    const auto cached_request = f.send(f.cls("NSURLRequest"), "requestWithURL:", {f.url("alchemy-test://x/cache")});
    const auto session_cache = f.send(f.send(session, "configuration"), "URLCache");
    require(cache != 0 && session_cache != 0 && f.send(session_cache, "cachedResponseForRequest:", {cached_request}) != 0, "the protocol's response was cached");
    require(f.send(session_cache, "cachedResponseForRequest:", {f.send(f.cls("NSURLRequest"), "requestWithURL:", {f.url("alchemy-test://x/hello")})}) == 0,
            "NSURLCacheStorageNotAllowed was not cached");
    static_cast<void>(f.send(session, "invalidateAndCancel"));

    std::cout << "[network] The shared session uses +registerClass: (latest first); w" << std::endl;
    // The shared session uses +registerClass: (latest first); without it the scheme is unsupported.
    const auto shared = f.send(f.cls("NSURLSession"), "sharedSession");
    static_cast<void>(fetch(shared, "alchemy-test://x/hello"));
    require(h.record.error == net::url_error::unsupported_url, "no registered class: unsupported URL " + std::to_string(h.record.error));
    require(f.send(f.cls("NSURLProtocol"), "registerClass:", {test_class}) == 1, "registerClass:");
    require(fetch(shared, "alchemy-test://x/hello") == "protocol hello", "the shared session uses registered classes");
    static_cast<void>(f.send(f.cls("NSURLProtocol"), "unregisterClass:", {test_class}));
    static_cast<void>(fetch(shared, "alchemy-test://x/hello"));
    require(h.record.error == net::url_error::unsupported_url, "unregisterClass:");
    require(f.send(f.cls("NSURLProtocol"), "registerClass:", {f.cls("NSObject")}) == 0, "only NSURLProtocol subclasses register");
    std::cout << "NSURLProtocol: custom scheme loads, threads, failure, redirect, caching and registration\n";
}

// A plain HTTP forward proxy on loopback: every request gets "via proxy"; the request lines are kept.
class LoopbackProxy {
public:
    LoopbackProxy() {
        listener_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        require(bind(listener_, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == 0 && listen(listener_, 8) == 0, "proxy listen failed");
        int size = sizeof(address);
        getsockname(listener_, reinterpret_cast<sockaddr*>(&address), &size);
        port_ = ntohs(address.sin_port);
        thread_ = std::thread([this] {
            while (!stop_) {
                fd_set set;
                FD_ZERO(&set);
                FD_SET(listener_, &set);
                timeval timeout{0, 50'000};
                if (select(0, &set, nullptr, nullptr, &timeout) <= 0) continue;
                const auto client = accept(listener_, nullptr, nullptr);
                if (client == INVALID_SOCKET) continue;
                std::string data;
                char buffer[4096];
                while (data.find("\r\n\r\n") == std::string::npos) {
                    const auto got = recv(client, buffer, sizeof(buffer), 0);
                    if (got <= 0) break;
                    data.append(buffer, static_cast<std::size_t>(got));
                }
                { std::lock_guard lock(mutex_); lines_.push_back(data.substr(0, data.find("\r\n"))); }
                const std::string response = "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 9\r\nConnection: close\r\n\r\nvia proxy";
                send(client, response.data(), static_cast<int>(response.size()), 0);
                shutdown(client, SD_SEND);
                closesocket(client);
            }
        });
    }
    ~LoopbackProxy() { stop_ = true; if (thread_.joinable()) thread_.join(); closesocket(listener_); }
    [[nodiscard]] std::uint16_t port() const { return port_; }
    std::vector<std::string> lines() { std::lock_guard lock(mutex_); return lines_; }

private:
    SOCKET listener_{};
    std::uint16_t port_{};
    std::atomic<bool> stop_{false};
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::string> lines_;
};

// HTTPBodyStream uploads, NSURLCredentialStorage, background configurations and connectionProxyDictionary.
void test_session_extras(Fixture& f, Harness& h, HttpsServer& server) {
    const auto b = sec::bridge();
    const auto text_of = [&] { std::lock_guard lock(h.record.mutex); return std::string(h.record.data.begin(), h.record.data.end()); };
    const auto fails = [&](auto action) {
        try { action(); } catch (const std::exception&) { return true; }
        return false;
    };
    const auto delegate = h.delegate();
    const auto session = h.session(delegate);

    // 1. HTTPBodyStream: the stream is opened, read to its end (here 5 bytes per read) and closed, and its bytes
    //    are the body; a stream that reports an error fails the task; a body replaces the stream. (This fixture
    //    has no Foundation streams, so the stream is a guest-visible class with the NSInputStream calls used.)
    struct StreamState { std::mutex mutex; std::string data; std::size_t at{}; bool opened{}, closed{}, broken{}; } source;
    static Address stream_class = 0;
    static StreamState* current = nullptr;
    current = &source;
    if (!stream_class) {
        stream_class = f.objc.register_native_class("AlchemyTestBodyStream", f.cls("NSObject"), 8);
        static_cast<void>(f.objc.add_native_method(stream_class, "open", [](CpuState& s, GuestMemory&) {
            std::lock_guard lock(current->mutex); current->opened = true; s.x[0] = 0; }, false, "v@:"));
        static_cast<void>(f.objc.add_native_method(stream_class, "close", [](CpuState& s, GuestMemory&) {
            std::lock_guard lock(current->mutex); current->closed = true; s.x[0] = 0; }, false, "v@:"));
        static_cast<void>(f.objc.add_native_method(stream_class, "read:maxLength:", [](CpuState& s, GuestMemory& m) {
            std::lock_guard lock(current->mutex);
            if (current->broken) { s.x[0] = static_cast<Address>(-1); return; }
            const auto count = std::min<std::size_t>({5, static_cast<std::size_t>(s.x[3]), current->data.size() - current->at});
            m.write_bytes(s.x[2], std::span(reinterpret_cast<const std::uint8_t*>(current->data.data() + current->at), count));
            current->at += count;
            s.x[0] = count;
        }, false, "q@:^CQ"));
    }
    const auto request = f.send(f.cls("NSMutableURLRequest"), "requestWithURL:", {f.url(server.base() + "/echo")});
    static_cast<void>(f.send(request, "setHTTPMethod:", {f.string("POST")}));
    const std::string streamed = "a body read from an NSInputStream";
    source.data = streamed;
    const auto stream = f.send(f.send(stream_class, "alloc"), "init");
    static_cast<void>(f.send(request, "setHTTPBodyStream:", {stream}));
    require(f.send(request, "HTTPBodyStream") == stream && f.send(request, "HTTPBody") == 0, "HTTPBodyStream replaces HTTPBody");
    h.record.reset();
    static_cast<void>(f.send(f.send(session, "dataTaskWithRequest:completionHandler:", {request, h.completion}), "resume"));
    h.wait("HTTPBodyStream upload");
    require(h.record.error == 0 && text_of() == streamed, "the streamed body was echoed: " + text_of());
    { std::lock_guard lock(source.mutex); require(source.opened && source.closed && source.at == streamed.size(), "the stream was opened, read and closed"); }
    {
        std::lock_guard lock(source.mutex);
        source.broken = true;
        source.opened = source.closed = false;
    }
    h.record.reset();
    static_cast<void>(f.send(f.send(session, "dataTaskWithRequest:completionHandler:", {request, h.completion}), "resume"));
    h.wait("a broken HTTPBodyStream");
    require(h.record.error == net::url_error::request_body_stream_exhausted, "a stream error fails the task: " + std::to_string(h.record.error));
    static_cast<void>(f.send(request, "setHTTPBody:", {b->data(Bytes{'x'})}));
    require(f.send(request, "HTTPBodyStream") == 0, "HTTPBody replaces HTTPBodyStream");

    // 2. Credential storage: ephemeral sessions have a private one, default configurations the shared one.
    const auto shared_storage = f.send(f.cls("NSURLCredentialStorage"), "sharedCredentialStorage");
    const auto storage = f.send(f.send(session, "configuration"), "URLCredentialStorage");
    require(shared_storage != 0 && storage != 0 && storage != shared_storage, "an ephemeral session's private credential storage");
    require(f.send(f.send(f.cls("NSURLSessionConfiguration"), "defaultSessionConfiguration"), "URLCredentialStorage") == shared_storage,
            "the default configuration's credential storage is the shared one");
    const auto space_for = [&](std::string_view realm) {
        alchemy::CallRegs registers;
        registers.x[2] = f.string("localhost");
        registers.x[3] = server.port();
        registers.x[4] = f.string("https");
        registers.x[5] = f.string(realm);
        registers.x[6] = f.string("NSURLAuthenticationMethodHTTPBasic");
        return f.objc.send(f.send(f.cls("NSURLProtectionSpace"), "alloc"), "initWithHost:port:protocol:realm:authenticationMethod:", registers).x0;
    };
    const auto alchemy_space = space_for("alchemy"), stored_space = space_for("stored");
    require(f.send(alchemy_space, "isEqual:", {space_for("alchemy")}) == 1 && f.send(alchemy_space, "isEqual:", {stored_space}) == 0,
            "protection space equality");
    // The delegate answers realm "alchemy" with a session credential: the storage keeps it as the space's default.
    h.record.reset();
    static_cast<void>(f.send(f.send(session, "dataTaskWithURL:completionHandler:", {f.url(server.base() + "/auth"), h.completion}), "resume"));
    h.wait("authentication");
    require(h.record.status == 200 && text_of() == "authorized", "Basic authentication");
    const auto kept = f.send(storage, "credentialsForProtectionSpace:", {alchemy_space});
    require(kept != 0 && f.text(f.send(f.send(kept, "objectForKey:", {f.string("artist")}), "password")) == "secret", "the given credential was kept");
    require(f.text(f.send(f.send(storage, "defaultCredentialForProtectionSpace:", {alchemy_space}), "user")) == "artist", "and became the default");
    require(f.send(shared_storage, "credentialsForProtectionSpace:", {alchemy_space}) == 0, "the shared storage is untouched");
    // Realm "stored" is left to default handling: 401 without a default credential, 200 with one.
    h.record.reset();
    static_cast<void>(f.send(f.send(session, "dataTaskWithURL:completionHandler:", {f.url(server.base() + "/auth-stored"), h.completion}), "resume"));
    h.wait("authentication without a stored credential");
    require(h.record.status == 401 && text_of() == "denied", "no default credential: the 401 response is delivered");
    alchemy::CallRegs keeper;
    keeper.x[2] = f.string("keeper"); keeper.x[3] = f.string("vault"); keeper.x[4] = 1;
    const auto keeper_credential = f.objc.send(f.cls("NSURLCredential"), "credentialWithUser:password:persistence:", keeper).x0;
    static_cast<void>(f.send(storage, "setDefaultCredential:forProtectionSpace:", {keeper_credential, stored_space}));
    require(f.send(f.send(storage, "allCredentials"), "count") == 2, "allCredentials has both spaces");
    h.record.reset();
    static_cast<void>(f.send(f.send(session, "dataTaskWithURL:completionHandler:", {f.url(server.base() + "/auth-stored"), h.completion}), "resume"));
    h.wait("authentication with the stored default credential");
    require(h.record.status == 200 && text_of() == "stored ok", "the default credential answers the challenge: " + text_of());
    static_cast<void>(f.send(storage, "removeCredential:forProtectionSpace:", {keeper_credential, stored_space}));
    require(f.send(storage, "defaultCredentialForProtectionSpace:", {stored_space}) == 0 &&
                f.send(storage, "credentialsForProtectionSpace:", {stored_space}) == 0, "removeCredential:forProtectionSpace:");
    // A credential that persists for no time is not kept.
    keeper.x[4] = 0;
    const auto passing = f.objc.send(f.cls("NSURLCredential"), "credentialWithUser:password:persistence:", keeper).x0;
    static_cast<void>(f.send(storage, "setCredential:forProtectionSpace:", {passing, stored_space}));
    require(f.send(storage, "credentialsForProtectionSpace:", {stored_space}) == 0, "NSURLCredentialPersistenceNone is not stored");
    static_cast<void>(f.send(session, "invalidateAndCancel"));

    // 3. Background configurations: delegate-driven tasks run; completion handlers fail as on macOS.
    const auto background = f.send(f.cls("NSURLSessionConfiguration"), "backgroundSessionConfigurationWithIdentifier:", {f.string("com.alchemy.test.bg")});
    require(f.text(f.send(background, "identifier")) == "com.alchemy.test.bg", "the background identifier");
    require(f.send(background, "URLCredentialStorage") == shared_storage, "a background configuration shares the credential storage");
    const auto background_session = f.send(f.cls("NSURLSession"), "sessionWithConfiguration:delegate:delegateQueue:", {background, h.delegate(), 0});
    require(fails([&] { f.send(background_session, "dataTaskWithURL:completionHandler:", {f.url(server.base() + "/hello"), h.completion}); }),
            "a completion handler in a background session fails explicitly");
    h.record.reset();
    static_cast<void>(f.send(f.send(background_session, "dataTaskWithURL:", {f.url(server.base() + "/hello")}), "resume"));
    h.wait("background delegate task");
    require(h.record.error == 0 && text_of() == "hello world", "a background session's delegate task");
    static_cast<void>(f.send(background_session, "invalidateAndCancel"));

    // 4. connectionProxyDictionary: an HTTP proxy (on loopback, so allowed under ALCHEMY_NETWORK=loopback) carries
    //    http:// requests; the exception list bypasses it; an empty dictionary means direct; PAC fails explicitly.
    LoopbackProxy proxy;
    const auto proxied_session = [&](std::vector<std::pair<Address, Address>> entries) {
        const auto configuration = f.send(f.cls("NSURLSessionConfiguration"), "ephemeralSessionConfiguration");
        static_cast<void>(f.send(configuration, "setConnectionProxyDictionary:", {b->dictionary(entries)}));
        return f.send(f.cls("NSURLSession"), "sessionWithConfiguration:delegate:delegateQueue:", {configuration, h.delegate(), 0});
    };
    const std::vector<std::pair<Address, Address>> http_proxy{
        {f.string("HTTPEnable"), b->number(1)}, {f.string("HTTPProxy"), f.string("127.0.0.1")}, {f.string("HTTPPort"), b->number(proxy.port())}};
    const auto via = proxied_session(http_proxy);
    h.record.reset();
    static_cast<void>(f.send(f.send(via, "dataTaskWithURL:completionHandler:", {f.url("http://proxied.localhost/through"), h.completion}), "resume"));
    h.wait("a request through the proxy");
    require(h.record.status == 200 && text_of() == "via proxy", "the proxy answered: " + text_of() + " error " + std::to_string(h.record.error));
    const auto lines = proxy.lines();
    require(!lines.empty() && lines.back() == "GET http://proxied.localhost/through HTTP/1.1", "the proxy saw the absolute URI: " +
            (lines.empty() ? std::string("(none)") : lines.back()));
    static_cast<void>(f.send(via, "invalidateAndCancel"));
    auto bypassing = http_proxy;
    bypassing.emplace_back(f.string("ExceptionsList"), b->array({f.string("bypassed.localhost")}));
    const auto around = proxied_session(bypassing);
    h.record.reset();
    static_cast<void>(f.send(f.send(around, "dataTaskWithURL:completionHandler:", {f.url("http://bypassed.localhost/direct"), h.completion}), "resume"));
    h.wait("a request on the exception list");
    require(proxy.lines().size() == lines.size(), "the exception list bypasses the proxy");
    static_cast<void>(f.send(around, "invalidateAndCancel"));
    const auto direct = proxied_session({});
    h.record.reset();
    static_cast<void>(f.send(f.send(direct, "dataTaskWithURL:completionHandler:", {f.url(server.base() + "/hello"), h.completion}), "resume"));
    h.wait("an empty proxy dictionary");
    require(h.record.error == 0 && text_of() == "hello world" && proxy.lines().size() == lines.size(), "an empty dictionary connects directly");
    static_cast<void>(f.send(direct, "invalidateAndCancel"));
    require(fails([&] { proxied_session({{f.string("ProxyAutoConfigEnable"), b->number(1)}}); }), "proxy auto-configuration fails explicitly");
    require(fails([&] { proxied_session({{f.string("SOCKSEnable"), b->number(1)}}); }), "SOCKS proxies fail explicitly");
    require(server.error().empty(), "server error: " + server.error());
    std::cout << "URL loading: HTTPBodyStream, credential storage, background configurations and proxies\n";
}

void test_internet(Fixture& f, Harness& h) {
    h.record.reset();
    const auto shared = f.send(f.cls("NSURLSession"), "sharedSession");
    const auto task = f.send(shared, "dataTaskWithURL:completionHandler:", {f.url("https://example.com/"), h.completion});
    static_cast<void>(f.send(task, "resume"));
    h.wait("https://example.com", 60);
    std::lock_guard lock(h.record.mutex);
    const auto offline = {net::url_error::cannot_find_host, net::url_error::cannot_connect, net::url_error::not_connected,
                          net::url_error::timed_out, net::url_error::connection_lost};
    if (std::find(offline.begin(), offline.end(), h.record.error) != offline.end()) {
        std::cout << "https://example.com: network unavailable (NSURLError " << h.record.error << "), skipped\n";
        return;
    }
    require(h.record.error == 0, "https://example.com failed with NSURLError " + std::to_string(h.record.error));
    require(h.record.status >= 200 && h.record.status < 500, "https://example.com status " + std::to_string(h.record.status));
    std::cout << "https://example.com: HTTP " << h.record.status << ", " << h.record.data.size() << " bytes, trusted by the Windows roots\n";
}

} // namespace

// Bonjour: dns_sd TXT helpers and full names, NSNetService TXT dictionaries,
// and (when the Windows DNS-SD client is available) an NSNetService
// publication found by NSNetServiceBrowser and by dns_sd's DNSServiceBrowse
// on a shared connection, resolved by NSNetService, looked up with
// DNSServiceGetAddrInfo, and withdrawn (browse removals on both APIs); a
// dns_sd DNSServiceRegister / DNSServiceResolve pair with stack-passed
// arguments. ALCHEMY_TEST_NO_MDNS=1 skips the discovery part.
void test_bonjour(Fixture& f) {
    const std::string lib = "/usr/lib/libSystem.B.dylib";
    const auto core = alchemy::core_foundation_library;
    const auto b = sec::bridge();
    auto& guest = static_cast<GuestMemory&>(f.engine);
    const auto cstring = [&](std::string_view text) {
        const auto address = f.process.allocate_guest(text.size() + 1);
        f.engine.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
        f.engine.fill_bytes(address + text.size(), 0, 1);
        return address;
    };
    const auto read_text = [&](Address at) {
        std::string text;
        for (; at; ++at) { const auto c = guest.read8(at); if (!c) break; text.push_back(static_cast<char>(c)); }
        return text;
    };
    const auto read = [&](Address at, std::size_t size) { Bytes bytes(size); if (size) f.engine.read_bytes(at, bytes); return bytes; };

    // ---- DNSServiceConstructFullName and TXTRecord* ------------------------------------------------
    const auto full = f.process.allocate_guest(1024);
    require(f.call(lib, "_DNSServiceConstructFullName", {full, cstring("My.Show\\1"), cstring("_qlab._tcp"), cstring("local")}) == 0 &&
            read_text(full) == "My\\.Show\\\\1._qlab._tcp.local.", "DNSServiceConstructFullName: " + read_text(full));
    const auto txt = f.process.allocate_guest(16);
    static_cast<void>(f.call(lib, "_TXTRecordCreate", {txt, 0, 0}));
    require(f.call(lib, "_TXTRecordSetValue", {txt, cstring("txtvers"), 1, cstring("1")}) == 0, "TXTRecordSetValue txtvers");
    require(f.call(lib, "_TXTRecordSetValue", {txt, cstring("k"), 2, cstring("vv")}) == 0, "TXTRecordSetValue k");
    require(f.call(lib, "_TXTRecordSetValue", {txt, cstring("flag"), 0, 0}) == 0, "TXTRecordSetValue flag (no value)");
    require(f.call(lib, "_TXTRecordSetValue", {txt, cstring("K"), 3, cstring("new")}) == 0, "TXTRecordSetValue replaces a key case-insensitively");
    require(static_cast<std::int32_t>(f.call(lib, "_TXTRecordSetValue", {txt, cstring("a=b"), 0, 0})) == -65549, "a key with '=' is invalid");
    const auto length = f.call(lib, "_TXTRecordGetLength", {txt});
    const auto bytes = f.call(lib, "_TXTRecordGetBytesPtr", {txt});
    const Bytes expected_txt{9, 't', 'x', 't', 'v', 'e', 'r', 's', '=', '1', 4, 'f', 'l', 'a', 'g', 5, 'K', '=', 'n', 'e', 'w'};
    require(read(bytes, length) == expected_txt, "TXT record wire format");
    require(f.call(lib, "_TXTRecordContainsKey", {length, bytes, cstring("FLAG")}) == 1 &&
            f.call(lib, "_TXTRecordContainsKey", {length, bytes, cstring("absent")}) == 0, "TXTRecordContainsKey");
    const auto value_length = f.process.allocate_guest(8);
    const auto value = f.call(lib, "_TXTRecordGetValuePtr", {length, bytes, cstring("k"), value_length});
    require(value && guest.read8(value_length) == 3 && read(value, 3) == Bytes{'n', 'e', 'w'}, "TXTRecordGetValuePtr");
    require(f.call(lib, "_TXTRecordGetValuePtr", {length, bytes, cstring("flag"), value_length}) == 0, "a key without a value has no value pointer");
    require(f.call(lib, "_TXTRecordGetCount", {length, bytes}) == 3, "TXTRecordGetCount");
    const auto key = f.process.allocate_guest(256), value_pointer = f.process.allocate_guest(8);
    require(f.call(lib, "_TXTRecordGetItemAtIndex", {length, bytes, 2, 256, key, value_length, value_pointer}) == 0 && read_text(key) == "K" &&
            guest.read8(value_length) == 3, "TXTRecordGetItemAtIndex");
    require(static_cast<std::int32_t>(f.call(lib, "_TXTRecordGetItemAtIndex", {length, bytes, 3, 256, key, value_length, value_pointer})) == -65549,
            "TXTRecordGetItemAtIndex out of range");
    require(f.call(lib, "_TXTRecordRemoveValue", {txt, cstring("flag")}) == 0 && f.call(lib, "_TXTRecordGetLength", {txt}) == 16 &&
            static_cast<std::int32_t>(f.call(lib, "_TXTRecordRemoveValue", {txt, cstring("flag")})) == -65556, "TXTRecordRemoveValue");
    // A caller buffer that is too small reports kDNSServiceErr_NoMemory.
    const auto small = f.process.allocate_guest(16), small_buffer = f.process.allocate_guest(4);
    static_cast<void>(f.call(lib, "_TXTRecordCreate", {small, 4, small_buffer}));
    require(static_cast<std::int32_t>(f.call(lib, "_TXTRecordSetValue", {small, cstring("long"), 4, cstring("text")})) == -65539, "TXT buffer full");
    static_cast<void>(f.call(lib, "_TXTRecordDeallocate", {txt}));

    // ---- NSNetService TXT dictionaries -------------------------------------------------------------
    const auto service_class = f.cls("NSNetService"), browser_class = f.cls("NSNetServiceBrowser");
    {
        const auto dictionary = b->dictionary({{f.string("b"), b->data(Bytes{'2'})}, {f.string("a"), f.string("one")}});
        const auto data = f.send(service_class, "dataFromTXTRecordDictionary:", {dictionary});
        require(data && b->bytes(data) == Bytes{5, 'a', '=', 'o', 'n', 'e', 3, 'b', '=', '2'}, "+dataFromTXTRecordDictionary:");
        const auto back = f.send(service_class, "dictionaryFromTXTRecordData:", {data});
        require(f.core("_CFDictionaryGetCount", {back}) == 2 && b->bytes(f.core("_CFDictionaryGetValue", {back, f.string("a")})) == Bytes{'o', 'n', 'e'},
                "+dictionaryFromTXTRecordData:");
    }

    if (const auto status = net::mdns::available(); status != 0) {
        std::cout << "Windows DNS-SD client unavailable (" << status << "): Bonjour discovery skipped\n";
        return;
    }
    if (!sec::host_environment("ALCHEMY_TEST_NO_MDNS").empty()) {
        std::cout << "ALCHEMY_TEST_NO_MDNS set: Bonjour discovery skipped\n";
        return;
    }

    // ---- NSNetService / NSNetServiceBrowser through a guest-visible delegate ----------------------
    struct Seen {
        std::vector<std::string> log;
        Address found{};
        std::int64_t port{-1};
        std::size_t addresses{};
        Bytes txt;
        std::string host;
        bool has(std::string_view entry) const { return std::find(log.begin(), log.end(), entry) != log.end(); }
    };
    Seen seen;
    const auto delegate_class = f.objc.register_native_class("AlchemyTestNetServiceDelegate", f.cls("NSObject"), 8);
    const auto on = [&](std::string_view selector, transmute::GuestCallHandler handler) {
        static_cast<void>(f.objc.add_native_method(delegate_class, std::string(selector), std::move(handler), false, "v@:@@B"));
    };
    const auto name_of = [&](Address service) { return f.text(f.objc.send(service, "name").x0); };
    const auto code_of = [&](Address dictionary) {
        return std::to_string(static_cast<std::int64_t>(f.send(f.core("_CFDictionaryGetValue", {dictionary, f.string("NSNetServicesErrorCode")}), "integerValue")));
    };
    on("netServiceWillPublish:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("willpublish"); s.x[0] = 0; });
    on("netServiceDidPublish:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("publish:" + name_of(s.x[2])); s.x[0] = 0; });
    on("netService:didNotPublish:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("notpublish:" + code_of(s.x[3])); s.x[0] = 0; });
    on("netServiceWillResolve:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("willresolve"); s.x[0] = 0; });
    on("netServiceDidResolveAddress:", [&](CpuState& s, GuestMemory&) {
        seen.log.push_back("resolved");
        seen.port = static_cast<std::int64_t>(f.objc.send(s.x[2], "port").x0);
        seen.addresses = f.cf.array_values(f.objc.send(s.x[2], "addresses").x0).size();
        seen.txt = b->bytes(f.objc.send(s.x[2], "TXTRecordData").x0);
        seen.host = f.text(f.objc.send(s.x[2], "hostName").x0);
        s.x[0] = 0;
    });
    on("netService:didNotResolve:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("notresolve:" + code_of(s.x[3])); s.x[0] = 0; });
    on("netServiceDidStop:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("stop"); s.x[0] = 0; });
    on("netServiceBrowserWillSearch:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("willsearch"); s.x[0] = 0; });
    on("netServiceBrowserDidStopSearch:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("stopsearch"); s.x[0] = 0; });
    on("netServiceBrowser:didNotSearch:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("notsearch:" + code_of(s.x[3])); s.x[0] = 0; });
    on("netServiceBrowser:didFindDomain:moreComing:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("domain:" + f.text(s.x[3])); s.x[0] = 0; });
    on("netServiceBrowser:didFindService:moreComing:", [&](CpuState& s, GuestMemory&) {
        seen.log.push_back("found:" + name_of(s.x[3]));
        if (seen.log.back().find("Alchemy Test ") != std::string::npos && !seen.found) seen.found = f.objc.send(s.x[3], "retain").x0;
        s.x[0] = 0;
    });
    on("netServiceBrowser:didRemoveService:moreComing:", [&](CpuState& s, GuestMemory&) { seen.log.push_back("removed:" + name_of(s.x[3])); s.x[0] = 0; });
    const auto delegate = f.send(f.send(delegate_class, "alloc"), "init");

    const auto mode = f.engine.read64(f.symbol(core, "_kCFRunLoopDefaultMode"));
    const auto run_until = [&](auto done, std::string_view what, int seconds = 20) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(seconds);
        while (!done()) {
            require(std::chrono::steady_clock::now() < until, "timed out: " + std::string(what));
            static_cast<void>(f.call_d0(core, "_CFRunLoopRunInMode", {mode, 1}, 0.1));
        }
    };

    // Domains and an invalid type.
    const auto browser = f.send(f.send(browser_class, "alloc"), "init");
    static_cast<void>(f.send(browser, "setDelegate:", {delegate}));
    static_cast<void>(f.send(browser, "searchForBrowsableDomains"));
    run_until([&] { return seen.has("domain:local."); }, "didFindDomain local.");
    static_cast<void>(f.send(browser, "stop"));
    run_until([&] { return seen.has("stopsearch"); }, "netServiceBrowserDidStopSearch:");
    static_cast<void>(f.send(browser, "searchForServicesOfType:inDomain:", {f.string("not a type"), f.string("local.")}));
    run_until([&] { return seen.has("notsearch:-72004"); }, "didNotSearch for an invalid type");

    // Publish a service with a TXT record.
    const auto name = "Alchemy Test " + std::to_string(GetCurrentProcessId());
    const std::string type = "_alchemytest._tcp.";
    const auto published = f.send(f.send(service_class, "alloc"), "initWithDomain:type:name:port:",
                                  {f.string("local."), f.string(type), f.string(name), 47123});
    static_cast<void>(f.send(published, "setDelegate:", {delegate}));
    require(f.send(published, "setTXTRecordData:", {b->data(Bytes{6, 'm', 'o', 'd', 'e', '=', 'x'})}) == 1, "setTXTRecordData:");
    seen.log.clear();
    static_cast<void>(f.send(published, "publish"));
    require(seen.has("willpublish"), "netServiceWillPublish: is sent by -publish");
    run_until([&] { return seen.has("publish:" + name); }, "netServiceDidPublish:");

    // NSNetServiceBrowser and dns_sd's DNSServiceBrowse (shared connection) both find it.
    std::vector<std::string> dns_added, dns_removed;
    const auto browse_reply = f.process.install_function("test_dnssd_browse", [&](CpuState& s, GuestMemory&) {
        // (sdRef, flags, interfaceIndex, errorCode, serviceName, regtype, replyDomain, context)
        require(s.x[3] == 0, "DNSServiceBrowseReply error");
        require(read_text(s.x[5]) == type && read_text(s.x[6]) == "local.", "DNSServiceBrowseReply type/domain");
        ((s.x[1] & 2) ? dns_added : dns_removed).push_back(read_text(s.x[4]));
        s.x[0] = 0;
    }, "alchemy.test");
    std::vector<int> families;
    std::int64_t address_error{1};
    const auto address_reply = f.process.install_function("test_dnssd_address", [&](CpuState& s, GuestMemory& m) {
        // (sdRef, flags, interfaceIndex, errorCode, hostname, address, ttl, context)
        address_error = static_cast<std::int32_t>(s.x[3]);
        if (s.x[3] == 0 && s.x[5]) families.push_back(m.read8(s.x[5] + 1));
        s.x[0] = 0;
    }, "alchemy.test");
    const auto connection_cell = f.process.allocate_guest(8), browse_cell = f.process.allocate_guest(8), address_cell = f.process.allocate_guest(8);
    require(f.call(lib, "_DNSServiceCreateConnection", {connection_cell}) == 0, "DNSServiceCreateConnection");
    const auto connection = f.engine.read64(connection_cell);
    const auto fd = static_cast<std::int32_t>(f.call(lib, "_DNSServiceRefSockFD", {connection}));
    require(fd >= 0, "DNSServiceRefSockFD");
    f.engine.write64(browse_cell, connection);
    require(f.call(lib, "_DNSServiceBrowse", {browse_cell, 0x4000, 0, cstring("_alchemytest._tcp"), 0, browse_reply, 0}) == 0 &&
            f.engine.read64(browse_cell) != connection, "DNSServiceBrowse (kDNSServiceFlagsShareConnection)");
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceBrowse", {address_cell, 0, 0, cstring("_alchemytest._tcp"), cstring("example.com."), browse_reply, 0})) == -65544,
            "a wide-area browse domain is unsupported");
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceProcessResult", {f.engine.read64(browse_cell)})) == -65541,
            "DNSServiceProcessResult needs the primary ref");
    const auto pollfd = f.process.allocate_guest(8);
    const auto pump_dns = [&](auto done, std::string_view what) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done()) {
            require(std::chrono::steady_clock::now() < until, "timed out: " + std::string(what));
            f.engine.write32(pollfd, static_cast<std::uint32_t>(fd));
            f.engine.write32(pollfd + 4, 1);   // POLLIN
            if (static_cast<std::int32_t>(f.call(lib, "_poll", {pollfd, 1, 100})) == 1)
                require(f.call(lib, "_DNSServiceProcessResult", {connection}) == 0, "DNSServiceProcessResult");
            static_cast<void>(f.call_d0(core, "_CFRunLoopRunInMode", {mode, 1}, 0.0));
        }
    };
    pump_dns([&] { return std::find(dns_added.begin(), dns_added.end(), name) != dns_added.end(); }, "DNSServiceBrowse finds the published service");

    static_cast<void>(f.send(browser, "searchForServicesOfType:inDomain:", {f.string(type), f.string("")}));
    run_until([&] { return seen.found != 0; }, "netServiceBrowser:didFindService: for the published service");
    require(seen.has("willsearch"), "netServiceBrowserWillSearch:");
    require(f.text(f.objc.send(seen.found, "type").x0) == type && f.text(f.objc.send(seen.found, "domain").x0) == "local." &&
            static_cast<std::int64_t>(f.objc.send(seen.found, "port").x0) == -1, "a found service has its type and domain, no port");
    require(f.send(seen.found, "isEqual:", {published}) == 1, "the found service equals the published one");

    // Resolve the found service.
    static_cast<void>(f.send(seen.found, "setDelegate:", {delegate}));
    {
        alchemy::CallRegs registers;
        registers.set_d(0, 10.0);
        static_cast<void>(f.objc.send(seen.found, "resolveWithTimeout:", registers));
    }
    require(seen.has("willresolve"), "netServiceWillResolve:");
    run_until([&] { return seen.has("resolved") || seen.has("notresolve:-72007") || seen.has("notresolve:-72002"); }, "resolve");
    require(seen.has("resolved"), "netServiceDidResolveAddress:");
    require(seen.port == 47123 && seen.addresses >= 1 && !seen.host.empty() && seen.host.back() == '.', "resolved port, addresses and host " + seen.host);
    require(seen.txt == Bytes{6, 'm', 'o', 'd', 'e', '=', 'x'}, "resolved TXT record");

    // DNSServiceGetAddrInfo for the resolved host.
    f.engine.write64(address_cell, connection);
    require(f.call(lib, "_DNSServiceGetAddrInfo", {address_cell, 0x4000, 0, 0, cstring(seen.host), address_reply, 0}) == 0, "DNSServiceGetAddrInfo");
    pump_dns([&] { return !families.empty() || address_error != 1; }, "DNSServiceGetAddrInfoReply");
    require(!families.empty() && std::all_of(families.begin(), families.end(), [](int family) { return family == 2 || family == 30; }),
            "GetAddrInfo answers with Darwin sockaddrs");
    static_cast<void>(f.call(lib, "_DNSServiceRefDeallocate", {f.engine.read64(address_cell)}));

    // dns_sd registration and resolve (stack-passed arguments, as compiled code passes them).
    const auto dns_name = "Alchemy DNS-SD " + std::to_string(GetCurrentProcessId());
    std::string registered;
    std::int64_t register_error{1};
    const auto register_reply = f.process.install_function("test_dnssd_register", [&](CpuState& s, GuestMemory&) {
        // (sdRef, flags, errorCode, name, regtype, domain, context)
        register_error = static_cast<std::int32_t>(s.x[2]);
        if (s.x[2] == 0 && (s.x[1] & 2) && s.x[6] == 0x5eed) registered = read_text(s.x[3]);
        s.x[0] = 0;
    }, "alchemy.test");
    struct Resolved { bool done{}; std::int64_t error{}; std::string full, host; std::uint16_t port{}; Bytes txt; Address context{}; };
    Resolved resolved;
    const auto resolve_reply = f.process.install_function("test_dnssd_resolve", [&](CpuState& s, GuestMemory& m) {
        // (sdRef, flags, interfaceIndex, errorCode, fullname, hosttarget, port, txtLen, [sp] txtRecord, [sp+8] context)
        resolved.done = true;
        resolved.error = static_cast<std::int32_t>(s.x[3]);
        resolved.full = read_text(s.x[4]);
        resolved.host = read_text(s.x[5]);
        resolved.port = static_cast<std::uint16_t>(((s.x[6] & 0xff) << 8) | ((s.x[6] >> 8) & 0xff));
        resolved.txt = read(m.read64(s.sp), static_cast<std::uint16_t>(s.x[7]));
        resolved.context = m.read64(s.sp + 8);
        s.x[0] = 0;
    }, "alchemy.test");
    const auto register_cell = f.process.allocate_guest(8), resolve_cell = f.process.allocate_guest(8);
    const Bytes dns_txt{7, 'k', 'i', 'n', 'd', '=', 'd', 'n'};
    const auto dns_txt_bytes = f.process.allocate_guest(dns_txt.size());
    f.engine.write_bytes(dns_txt_bytes, dns_txt);
    {
        // DNSServiceRegister(sdRef*, flags, interfaceIndex, name, regtype, domain, host, port (network order),
        //                    [sp] txtLen (uint16), [sp+8] txtRecord, [sp+16] callBack, [sp+24] context)
        f.engine.write64(register_cell, connection);
        alchemy::CallRegs registers;
        registers.x = {register_cell, 0x4000, 0, cstring(dns_name), cstring("_alchemytest._tcp"), 0, 0, (47124 >> 8) | ((47124 & 0xff) << 8)};
        registers.stack.resize(32);
        const std::uint16_t txt_length = static_cast<std::uint16_t>(dns_txt.size());
        const Address callback_context = 0x5eed;
        std::memcpy(registers.stack.data(), &txt_length, 2);
        std::memcpy(registers.stack.data() + 8, &dns_txt_bytes, 8);
        std::memcpy(registers.stack.data() + 16, &register_reply, 8);
        std::memcpy(registers.stack.data() + 24, &callback_context, 8);
        require(f.engine.invoke_callback_regs(f.symbol(lib, "_DNSServiceRegister"), registers).x0 == 0, "DNSServiceRegister");
    }
    pump_dns([&] { return !registered.empty() || register_error != 1 && register_error != 0; }, "DNSServiceRegisterReply");
    require(registered == dns_name, "DNSServiceRegisterReply name: " + registered);
    pump_dns([&] { return std::find(dns_added.begin(), dns_added.end(), dns_name) != dns_added.end(); }, "browse finds the dns_sd registration");
    f.engine.write64(resolve_cell, connection);
    require(f.call(lib, "_DNSServiceResolve", {resolve_cell, 0x4000, 0, cstring(dns_name), cstring("_alchemytest._tcp."), cstring("local."),
                                               resolve_reply, 0xc0de}) == 0, "DNSServiceResolve");
    pump_dns([&] { return resolved.done; }, "DNSServiceResolveReply");
    require(resolved.error == 0 && resolved.port == 47124 && resolved.txt == dns_txt && resolved.context == 0xc0de &&
            resolved.full == "Alchemy DNS-SD " + std::to_string(GetCurrentProcessId()) + "._alchemytest._tcp.local." && !resolved.host.empty(),
            "DNSServiceResolveReply: " + resolved.full + " " + resolved.host + ":" + std::to_string(resolved.port));
    static_cast<void>(f.call(lib, "_DNSServiceRefDeallocate", {f.engine.read64(resolve_cell)}));
    static_cast<void>(f.call(lib, "_DNSServiceRefDeallocate", {f.engine.read64(register_cell)}));
    pump_dns([&] { return std::find(dns_removed.begin(), dns_removed.end(), dns_name) != dns_removed.end(); }, "dns_sd registration withdrawn");

    // Withdraw: both browsers report the removal; the publisher reports the stop.
    static_cast<void>(f.send(published, "stop"));
    run_until([&] { return seen.has("stop"); }, "netServiceDidStop:");
    run_until([&] { return seen.has("removed:" + name); }, "netServiceBrowser:didRemoveService:");
    pump_dns([&] { return std::find(dns_removed.begin(), dns_removed.end(), name) != dns_removed.end(); }, "DNSServiceBrowse removal");
    static_cast<void>(f.call(lib, "_DNSServiceRefDeallocate", {connection}));   // ends the subordinate browse too
    require(static_cast<std::int32_t>(f.call(lib, "_DNSServiceProcessResult", {connection})) == -65541, "a deallocated ref is invalid");

    static_cast<void>(f.send(browser, "stop"));
    for (const auto object : {seen.found, published, browser, delegate}) b->release(object);
    std::cout << "Bonjour: published, browsed (NSNetServiceBrowser and dns_sd), resolved and withdrew " << name << '\n';
}

int main() {
    try {
        std::cout << std::unitbuf;
        WSADATA wsa;
        WSAStartup(MAKEWORD(2, 2), &wsa);
        Fixture fixture;
        test_urls(fixture);
        test_websocket_framing();
        test_operation_queue(fixture);
        test_http_message(fixture);
        test_unsent_exchange();
        test_sockets(fixture);
        test_proxy_auto_configuration(fixture);
        test_system_configuration(fixture);
        test_system_configuration_network(fixture);
        test_resolver(fixture, sec::host_environment("ALCHEMY_TEST_OFFLINE").empty());
        test_query_record(fixture);
        // DNS-SD multicast leaves the machine: refused by design under ALCHEMY_NETWORK=loopback.
        if (alchemy::network_policy::loopback_only()) std::cout << "Bonjour: skipped (ALCHEMY_NETWORK=loopback)\n";
        else test_bonjour(fixture);
        Harness harness(fixture);   // registers the delegate class once
        const auto identity = sec::SelfSignedIdentity::create("localhost", {"localhost"});
        {
            HttpsServer server(identity->context());
            test_sessions(fixture, harness, server);
            test_session_extras(fixture, harness, server);
            test_url_cache(fixture, harness, server);
            test_url_protocols(fixture, harness, server);
            test_socket_tasks(fixture, harness, server);
        }
        if (sec::host_environment("ALCHEMY_TEST_OFFLINE").empty()) test_internet(fixture, harness);
        std::cout << "Alchemy network tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
