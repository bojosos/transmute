// Host layer tests (include/alchemy/host/): the compiled-in backend's calls
// behave as their headers say. On the null backend every call must fail with
// Error::unsupported (or return its documented neutral value).
#include "alchemy/host/crypto.hpp"
#include "alchemy/host/desktop.hpp"
#include "alchemy/host/dns_sd.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/host.hpp"
#include "alchemy/host/input.hpp"
#include "alchemy/host/ipc.hpp"
#include "alchemy/host/http.hpp"
#include "alchemy/host/icu.hpp"
#include "alchemy/host/locale.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/sections.hpp"
#include "alchemy/host/sync.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/host/time.hpp"
#include "alchemy/host/vm.hpp"
#if defined(ALCHEMY_HOST_WIN32)
#include "alchemy/host/win32/cpu_clock.hpp"
#endif

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <atomic>
#include <deque>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <string>

namespace {

namespace host = alchemy::host;

void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}

// Socket addresses: plain C++, the same on every backend.
// Result<T>::operator-> reaches the value even when T overloads unary &,
// as WRL's ComPtr does.
struct OverloadsAddress {
    int value{7};
    OverloadsAddress* operator&() noexcept { return nullptr; }
    const OverloadsAddress* operator&() const noexcept { return nullptr; }
};
void result_type() {
    host::Result<OverloadsAddress> result{OverloadsAddress{}};
    const auto& constant = result;
    require(result->value == 7 && constant->value == 7, "Result::operator-> with an overloaded unary &");
}

void addresses() {
    namespace net = host::net;
    const auto text = [](std::string_view host) {
        const auto address = net::parse_numeric(host);
        return address ? net::host_text(*address) : std::string("-");
    };
    require(text("192.0.2.1") == "192.0.2.1" && text("[::1]") == "::1" && text("::") == "::", "numeric literals");
    require(text("2001:0DB8:0:0:1:0:0:1") == "2001:db8::1:0:0:1" && text("1:0:0:2:0:0:0:3") == "1:0:0:2::3" &&
                text("1:2:3:4:5:6:7::") == "1:2:3:4:5:6:7:0" && text("::ffff:192.0.2.1") == "::ffff:192.0.2.1" &&
                text("1::") == "1::" && text("::1:2:3:4:5:6:7") == "0:1:2:3:4:5:6:7",
        "RFC 5952 text");
    for (const auto bad : {"01.2.3.4", "1.2.3", "256.1.1.1", "1.2.3.4.", "1::2::3", "1:2:3:4:5:6:7:8:9", ":1::", "1:", "12345::",
                           "1:2:3:4:5:6:7:8::", "example.com", "", "[]", "fe80::1%"})
        require(!net::parse_numeric(bad), std::string("not numeric: ") + bad);
    const auto scoped = net::parse_numeric("fe80::1%7", 443);
    require(scoped && scoped->scope_id == 7 && scoped->port == 443 && net::to_string(*scoped) == "[fe80::1]:443", "a scoped IPv6 address");
    require(net::to_string(net::Address::ipv4({192, 0, 2, 1}, 80)) == "192.0.2.1:80", "IPv4 with its port");
    require(net::is_loopback(*net::parse_numeric("127.3.2.1")) && net::is_loopback(*net::parse_numeric("::1")) &&
                net::is_loopback(*net::parse_numeric("::ffff:127.0.0.2")) && net::is_loopback(net::Address::local("/tmp/s")) &&
                !net::is_loopback(*net::parse_numeric("10.0.0.1")) && !net::is_loopback(*net::parse_numeric("::2")) &&
                !net::is_loopback(net::Address{}),
        "loopback addresses");
    require(net::loopback_host("localhost.") && net::loopback_host("LocalHost") && net::loopback_host("a.localhost") &&
                net::loopback_host("[::1]") && net::loopback_host("127.0.0.1") && !net::loopback_host("localhost.example") &&
                !net::loopback_host("x.localhost.com") && !net::loopback_host(".localhost") && !net::loopback_host("192.0.2.1"),
        "loopback hosts");
    require(net::Address::ipv4({1, 2, 3, 4}, 5) == *net::parse_numeric("1.2.3.4", 5), "address equality");
}

// Sockets over loopback: a stream pair, a datagram pair, names and options.
void sockets() {
    namespace net = host::net;
    const auto loopback = net::Address::ipv4({127, 0, 0, 1});
    const auto wait_ready = [](host::Handle socket, std::uint16_t events) {
        // Winsock reports a peer's FIN as hang-up rather than readable.
        for (int attempt = 0; attempt < 500; ++attempt) {
            const auto ready = net::ready(socket, events);
            if (ready && (*ready & (events | net::ready_hang_up))) return true;
            host::time::sleep_ns(10'000'000);
        }
        return false;
    };
    struct Socket {
        host::Handle handle;
        ~Socket() { net::close_socket(handle); }
    };

    // stream: listen, connect, accept, send, receive, shutdown
    auto listener_handle = net::open_socket(net::Family::ipv4, net::SocketType::stream);
    require(static_cast<bool>(listener_handle), "open a stream socket");
    Socket listener{*listener_handle};
    require(net::bind(listener.handle, loopback) && net::listen(listener.handle, 4), "bind and listen");
    const auto bound = net::local_address(listener.handle);
    require(bound && bound->family == net::Family::ipv4 && bound->port != 0 && net::is_loopback(*bound), "local_address of a listener");
    require(net::accept(listener.handle).error() == host::Error::would_block, "accept without a connection would block");
    Socket client{*net::open_socket(net::Family::ipv4, net::SocketType::stream, 6)};
    const auto connecting = net::connect(client.handle, *bound);
    require(connecting || connecting.error() == host::Error::would_block || connecting.error() == host::Error::in_progress,
        "a non-blocking connect is under way");
    require(wait_ready(client.handle, net::ready_writable), "the connect completes");
    const auto ended = net::pending_error(client.handle);
    require(ended && ended->error == host::Error::none, "the connect succeeded");
    require(wait_ready(listener.handle, net::ready_readable), "the listener is readable");
    auto accepted = net::accept(listener.handle);
    require(accepted && net::is_loopback(accepted->peer), "accept");
    Socket server{accepted->socket};
    require(*net::peer_address(client.handle) == *net::local_address(server.handle), "the two ends agree on addresses");
    const char text[] = "hello";
    require(*net::send(client.handle, std::as_bytes(std::span(text, 5))) == 5, "send");
    require(wait_ready(server.handle, net::ready_readable), "the server end is readable");
    require(*net::readable_bytes(server.handle) == 5, "readable_bytes");
    std::array<std::byte, 16> buffer{};
    require(*net::receive(server.handle, buffer, net::message_peek) == 5, "a peek");
    require(*net::receive(server.handle, buffer) == 5 && std::memcmp(buffer.data(), text, 5) == 0, "receive");
    require(net::receive(server.handle, buffer).error() == host::Error::would_block, "an empty socket would block");
    require(static_cast<bool>(net::shutdown(client.handle, net::Shutdown::send)), "shutdown");
    require(wait_ready(server.handle, net::ready_readable) && *net::receive(server.handle, buffer) == 0, "end of stream after shutdown");

    // options
    require(net::set_option(server.handle, net::Option::tcp_no_delay, 1) && *net::get_option(server.handle, net::Option::tcp_no_delay) != 0,
        "TCP_NODELAY");
    require(net::set_linger(server.handle, {true, 0}) && net::get_linger(server.handle)->on, "SO_LINGER");
    require(net::set_option(listener.handle, net::Option::reuse_address, 1) && *net::get_option(listener.handle, net::Option::accepting) != 0,
        "SO_REUSEADDR and SO_ACCEPTCONN");

    // datagrams: a truncated receive returns the prefix
    Socket first{*net::open_socket(net::Family::ipv4, net::SocketType::datagram)};
    Socket second{*net::open_socket(net::Family::ipv4, net::SocketType::datagram, 17)};
    require(net::bind(first.handle, loopback) && net::bind(second.handle, loopback), "bind datagram sockets");
    const auto second_address = *net::local_address(second.handle);
    require(*net::send_to(first.handle, std::as_bytes(std::span(text, 5)), second_address) == 5, "send_to");
    require(wait_ready(second.handle, net::ready_readable), "a datagram arrives");
    std::array<std::byte, 3> small{};
    const auto datagram = net::receive_from(second.handle, small);
    require(datagram && datagram->size == 3 && datagram->from == *net::local_address(first.handle), "receive_from truncates");

    // a waiting ready: it times out on an idle socket, and wakes as soon as a
    // datagram arrives
    auto started = host::time::monotonic_ns();
    const auto idle = net::ready(second.handle, net::ready_readable, 120'000'000);
    auto waited = host::time::monotonic_ns() - started;
    require(idle && *idle == 0 && waited >= 100'000'000 && waited < 2'000'000'000, "ready waits out its timeout on an idle socket");
    std::thread sender([&] {
        host::time::sleep_ns(50'000'000);
        static_cast<void>(net::send_to(first.handle, std::as_bytes(std::span(text, 5)), second_address));
    });
    started = host::time::monotonic_ns();
    const auto woken = net::ready(second.handle, net::ready_readable, 10'000'000'000ULL);
    waited = host::time::monotonic_ns() - started;
    sender.join();
    require(woken && (*woken & net::ready_readable) && waited < 5'000'000'000ULL, "ready wakes when a datagram arrives");
    require(static_cast<bool>(net::receive_from(second.handle, buffer)) && *net::ready(second.handle, net::ready_readable, 0) == 0,
        "a zero timeout polls");

    // export and import within this process
    const auto blob = net::export_socket(first.handle, 0);
    require(blob && !blob->empty(), "export_socket");
    const auto imported = net::import_socket(*blob);
    require(static_cast<bool>(imported), "import_socket");
    Socket copy{*imported};
    require(*net::local_address(copy.handle) == *net::local_address(first.handle), "an imported socket is the same socket");

    // names
    const auto name = net::host_name();
    require(name && !name->empty(), "host_name");
    net::Hints hints;
    hints.family = net::Family::ipv4;
    hints.type = net::SocketType::stream;
    hints.flags = net::resolve_numeric_host | net::resolve_numeric_service;
    const auto resolved = net::resolve("127.0.0.1", "80", hints);
    require(resolved && !resolved->empty() && (*resolved)[0].address == net::Address::ipv4({127, 0, 0, 1}, 80) &&
                (*resolved)[0].type == net::SocketType::stream,
        "resolve a numeric host and service");
    require(net::resolve("not a host", std::nullopt, hints).error() != host::Error::none, "a bad numeric host fails");
    const auto numeric = net::name_info(net::Address::ipv4({127, 0, 0, 1}, 80), net::name_numeric_host | net::name_numeric_service);
    require(numeric && numeric->host == "127.0.0.1" && numeric->service == "80", "name_info numeric");
    const auto tcp = net::protocol_by_name("tcp");
    require(tcp && tcp->number == 6, "protocol_by_name");
    const auto http = net::service_by_name("http", "tcp");
    require(http && http->port == 80 && net::service_by_port(80, "tcp")->name == http->name, "the services database");
    require(net::open_socket(net::Family::local, net::SocketType::datagram).error() == host::Error::socket_type, "no local datagrams");
}

// What the libSystem descriptor table needs of an open file.
void file_table(const std::string& directory) {
    namespace files = host::files;
    const auto path = directory + "/alchemy-table-" + std::to_string(host::process::current_pid());
    std::filesystem::remove(path);
    auto opened = files::open(path, files::Access::read_write, files::Create::create_new, files::open_owner_only | files::open_deletable);
    require(static_cast<bool>(opened), "open owner-only and deletable");
    host::OwnedHandle file(*opened);
    require(files::open(path, files::Access::read, files::Create::create_new).error() == host::Error::exists, "create_new of an existing file");
    {
        require(static_cast<bool>(files::set_size(file.get(), 4096)), "size file for section validation");
        const auto section = host::sections::create_file_section(file.get(), true);
        require(static_cast<bool>(section), "file-backed section");
        host::OwnedHandle mapped_file(*section);
        require(!host::sections::is_fixed_anonymous(file.get(), 4096) &&
                !host::sections::is_fixed_anonymous(mapped_file.get(), 4096), "a file cannot serve as anonymous host data");
    }
    require(static_cast<bool>(files::set_size(file.get(), 0)), "restore empty file");
    {
        auto sequential = files::open(path, files::Access::read, files::Create::open_existing, files::open_sequential);
        require(static_cast<bool>(sequential), "open_sequential");
        require(!files::write_append(*sequential, std::as_bytes(std::span("!", 1))), "append on a read-only handle");
        host::close(*sequential);
        auto appender = files::open(path, files::Access::write, files::Create::open_existing, files::open_append);
        require(static_cast<bool>(appender), "open_append");
        require(*files::write(*appender, std::as_bytes(std::span("zz", 2))) == 2, "an append-only write");
        host::close(*appender);
        require(*files::size(file.get()) == 2, "the append landed at the end");
    }
    {
        const auto append_copy = host::duplicate(file.get());
        const auto opened_peer = files::open(path, files::Access::read_write, files::Create::open_existing);
        require(append_copy && opened_peer, "duplicate and independent append writers");
        host::OwnedHandle alias(*append_copy), peer(*opened_peer);
        require(files::seek(peer.get(), 9, files::Whence::set).value_or(0) == 9 &&
                files::write_append(peer.get(), {}).value_or(1) == 0 &&
                files::seek(peer.get(), 0, files::Whence::current).value_or(0) == 9, "empty append moved the position");
        // Either order is valid. Each writer must end at its own byte,
        // including the alias whose position we inspect via the original.
        bool peer_ok = false;
        std::thread writer([&] {
            peer_ok = files::write_append(peer.get(), std::as_bytes(std::span("b", 1))).value_or(0) == 1;
        });
        const auto put = files::write_append(alias.get(), std::as_bytes(std::span("a", 1)));
        writer.join();
        const auto a = files::seek(file.get(), 0, files::Whence::current).value_or(0);
        const auto b = files::seek(peer.get(), 0, files::Whence::current).value_or(0);
        require(peer_ok && put.value_or(0) == 1 && ((a == 3 && b == 4) || (a == 4 && b == 3)),
                "per-write append positions");
        std::array<std::byte, 4> bytes{};
        require(files::seek(alias.get(), 0, files::Whence::set) &&
                files::write(file.get(), std::as_bytes(std::span("Z", 1))).value_or(0) == 1 &&
                files::size(file.get()).value_or(0) == 4 && files::seek(file.get(), 0, files::Whence::set) &&
                files::read(file.get(), bytes).value_or(0) == 4 &&
                std::memcmp(bytes.data(), a == 3 ? "Zzab" : "Zzba", 4) == 0, "append placement or leaked append mode");
        require(files::set_size(file.get(), 0) && files::seek(file.get(), 0, files::Whence::set),
                "reset the append fixture");
    }
    require(*files::write(file.get(), std::as_bytes(std::span("abcdef", 6))) == 6 && *files::seek(file.get(), 0, files::Whence::current) == 6,
        "write moves the position");
    require(*files::seek(file.get(), 2, files::Whence::set) == 2 && *files::seek(file.get(), -1, files::Whence::end) == 5, "seek");
    require(files::seek(file.get(), -10, files::Whence::set).error() == host::Error::invalid_argument, "a negative position");
    require(files::set_size(file.get(), 3) && *files::size(file.get()) == 3 && *files::seek(file.get(), 0, files::Whence::current) == 5,
        "set_size keeps the position");
    auto copy = host::duplicate(file.get());
    require(copy && *files::seek(*copy, 1, files::Whence::set) == 1 && *files::seek(file.get(), 0, files::Whence::current) == 1,
        "duplicates share the position");
    host::close(*copy);
    require(static_cast<bool>(files::flush(file.get())), "flush");
    const auto by_handle = files::metadata(file.get());
    const auto by_path = files::metadata(path);
    require(by_handle && by_path && by_handle->inode == by_path->inode && by_handle->device == by_path->device && by_path->size == 3 &&
                by_path->links == 1 && !by_path->directory && by_path->owner_only && by_path->modified_ns > 1'600'000'000'000'000'000LL,
        "metadata of an owner-only file");
    const auto first = files::identity(file.get());
    require(first && first->id != std::array<std::uint8_t, 16>{}, "identity");
    // path_of: the file by its volume and inode (its long, normalized path: the same file).
    const auto found_path = files::path_of(by_path->device, by_path->inode);
    const auto found = found_path ? files::metadata(*found_path) : host::Result<files::Metadata>(host::Error::not_found);
    require(found && found->inode == by_path->inode && found->device == by_path->device, "path_of finds the file");
    require(files::path_of(by_path->device, 0x7fff'ffff'ffffULL).error() == host::Error::not_found &&
                files::path_of(0x12345678U ^ by_path->device ^ 1U, by_path->inode).error() == host::Error::not_found,
        "path_of: no such file, no such volume");
    require(!files::is_character_device(file.get()), "a file is not a character device");
    // locks: a second handle of the same file conflicts
    auto other = files::open(path, files::Access::read, files::Create::open_existing);
    require(static_cast<bool>(other), "a second handle");
    host::OwnedHandle second(*other);
    require(files::identity(second.get())->id == first->id, "both handles have one identity");
    require(files::lock(file.get(), 0, 1, true) && files::lock(second.get(), 0, 1, false).error() == host::Error::would_block,
        "an exclusive lock blocks a shared one");
    require(files::unlock(file.get(), 0, 1) && files::lock(second.get(), 0, 1, false) && files::unlock(second.get(), 0, 1), "unlock");
    // read-only and directories
    require(files::set_read_only(path, true) && files::metadata(path)->read_only && files::set_read_only(path, false), "set_read_only");
    const auto folder = path + ".dir";
    require(files::create_directory(folder, true) && files::metadata(folder)->directory && files::metadata(folder)->owner_only,
        "create_directory owner-only");
    require(files::create_directory(folder).error() == host::Error::exists && files::sync_directory(folder), "sync_directory");
    require(files::sync_directory(folder + "/missing").error() == host::Error::not_found, "sync_directory of a missing directory");
    std::filesystem::remove(folder);
    require(files::error(std::make_error_code(std::errc::no_such_file_or_directory)) == host::Error::not_found, "files::error");
    // times, rename, access, attributes
    if (host::backend() == "win32") {
        require(files::set_times(path, std::nullopt, INT64_MIN).error() == host::Error::invalid_argument,
                "FILETIME flooring must not underflow the signed nanosecond range");
        require(files::set_times(path, std::nullopt, -1) && files::metadata(path)->modified_ns == -100 &&
                    files::times(path)->modified_ns == -100, "round pre-epoch FILETIME down to a complete tick");
    }
    require(files::set_times(path, 1'000'000'000LL * 1'500'000'000, 1'000'000'000LL * 1'600'000'000) &&
                files::metadata(path)->modified_ns == 1'000'000'000LL * 1'600'000'000 &&
                files::metadata(path)->accessed_ns == 1'000'000'000LL * 1'500'000'000,
        "set_times");
    require(files::set_times(path, std::nullopt, 1'000'000'000LL * 1'700'000'000) &&
                files::metadata(path)->accessed_ns == 1'000'000'000LL * 1'500'000'000,
        "set_times leaves an absent time");
    require(files::set_link_times(path, std::nullopt, 1'000'000'000LL * 1'650'000'000) &&
                files::metadata(path)->modified_ns == 1'000'000'000LL * 1'650'000'000,
        "set_link_times on a file (not a link) sets its times");
    require(files::set_creation_time(path, 1'000'000'000LL * 1'400'000'000) &&
                files::metadata(path)->created_ns == 1'000'000'000LL * 1'400'000'000 &&
                files::metadata(path)->modified_ns == 1'000'000'000LL * 1'650'000'000,
        "set_creation_time sets only the creation time");
    require(!files::metadata(path)->hidden && files::set_hidden(path, true) && files::metadata(path)->hidden &&
                files::metadata(path)->modified_ns == 1'000'000'000LL * 1'650'000'000 && files::set_hidden(path, false) &&
                !files::metadata(path)->hidden,
        "set_hidden and Metadata::hidden");
    {
        const auto value = std::as_bytes(std::span("finder", 6));
        require(files::set_attribute(path, "com.example.keep", value) &&
                    files::metadata(path)->modified_ns == 1'000'000'000LL * 1'650'000'000 &&
                    files::remove_attribute(path, "com.example.keep"),
            "an extended attribute leaves the modification time");
    }
    require(files::access(path, true) && files::set_read_only(path, true) && files::access(path, false) &&
                files::access(path, true).error() == host::Error::access_denied && files::set_read_only(path, false),
        "access");
    require(files::access(path + ".missing", false).error() == host::Error::not_found, "access of a missing path");
    {
        // Native links may require a privilege on Windows. The SDK test also
        // exercises the guest-only representation on hosts without it.
        const auto link = path + ".access-link";
        std::error_code error;
        std::filesystem::create_symlink(std::filesystem::path(path).filename(), link, error);
        if (!error) {
            const auto readable = files::access(link, false);
            require(static_cast<bool>(files::set_read_only(path, true)), "make symlink target read-only");
            const auto writable = files::access(link, true);
            require(static_cast<bool>(files::set_read_only(path, false)), "restore symlink target permissions");
            std::filesystem::remove(link);
            require(readable && writable.error() == host::Error::access_denied, "access consults the target's permissions");
            std::filesystem::create_symlink(std::filesystem::path(path).filename().string() + ".missing", link);
            const auto missing = files::access(link, false);
            std::filesystem::remove(link);
            require(missing.error() == host::Error::not_found, "access follows a dangling native symlink");
        }
    }
    const char value[] = "attribute value";
    require(!*files::has_attribute(path, "com.apple.metadata:kMDItemWhereFroms") &&
                files::set_attribute(path, "com.apple.metadata:kMDItemWhereFroms", std::as_bytes(std::span(value, 15))) &&
                *files::has_attribute(path, "com.apple.metadata:kMDItemWhereFroms"),
        "set_attribute");
    const auto stored = files::get_attribute(path, "com.apple.metadata:kMDItemWhereFroms");
    require(stored && stored->size() == 15 && std::memcmp(stored->data(), value, 15) == 0, "get_attribute");
    const auto names = files::list_attributes(path);
    require(names && names->size() == 1 && (*names)[0] == "com.apple.metadata:kMDItemWhereFroms", "list_attributes maps ':' back");
    require(files::remove_attribute(path, "com.apple.metadata:kMDItemWhereFroms") &&
                files::get_attribute(path, "com.apple.metadata:kMDItemWhereFroms").error() == host::Error::not_found &&
                files::remove_attribute(path, "missing").error() == host::Error::not_found,
        "remove_attribute");
    const auto moved = path + ".moved";
    {
        auto target = files::open(moved, files::Access::write, files::Create::create_new);
        require(static_cast<bool>(target), "a rename target");
        host::close(*target);
    }
    require(files::rename(moved, moved + "2", false) && files::attributes(moved + "2"),
        "rename");
    {
        auto again = files::open(moved, files::Access::write, files::Create::create_new);
        host::close(*again);
    }
    require(files::rename(moved, moved + "2", false).error() == host::Error::exists && files::rename(moved, moved + "2", true), "rename replace");
    std::filesystem::remove(moved + "2");
    require(!files::is_console(file.get()), "a file is not a console");
    require(!files::console_input_mode(file.get()) && !files::set_console_input_mode(file.get(), {}) &&
            !files::flush_console_input(file.get()), "console modes fail on a file");

    // links and trees
    {
        const auto root = path + ".tree";
        require(files::create_directory(root) && files::create_directory(root + "/inner"), "a tree");
        {
            auto leaf = files::open(root + "/inner/leaf", files::Access::write, files::Create::create_new);
            require(leaf && files::write(*leaf, std::as_bytes(std::span("leaf", 4))), "a leaf file");
            host::close(*leaf);
        }
        require(static_cast<bool>(files::set_read_only(root + "/inner/leaf", true)), "a read-only leaf");
        require(files::create_hard_link(root + "/hard", root + "/inner/leaf") && files::metadata(root + "/hard")->links == 2, "create_hard_link");
        {
            const auto junction = files::create_junction(root + "/junction", root + "/inner");
            require(static_cast<bool>(junction), std::string("create_junction: ") + std::string(host::name(junction.error())) + " " + root);
        }
        require(std::filesystem::exists(std::filesystem::path(root + "/junction/leaf")), "create_junction: the leaf through it");
        require(files::create_junction(root + "/relative", "inner").error() == host::Error::invalid_argument, "a junction needs an absolute target");
        // A symbolic link needs developer mode or a privilege on Windows: either it works or the host refuses it.
        const auto symlink = files::create_symbolic_link(root + "/symbolic", "inner/leaf", false);
        require(symlink || symlink.error() == host::Error::permission || symlink.error() == host::Error::access_denied, "create_symbolic_link");
        // A junction to the outside: remove_tree removes the junction, not what it points at.
        const auto outside = path + ".outside";
        require(files::create_directory(outside) && files::create_junction(root + "/out", outside), "a junction out of the tree");
        require(files::remove_tree(root) && !std::filesystem::exists(std::filesystem::path(root)), "remove_tree");
        require(std::filesystem::exists(std::filesystem::path(outside)), "remove_tree does not follow junctions");
        require(files::remove_tree(outside) && files::remove_tree(outside), "remove_tree of a missing path succeeds");
    }

    // unlink while open
    require(files::remove_open(file.get()) && files::open(path, files::Access::read, files::Create::open_existing).error() != host::Error::none,
        "remove_open: the name can no longer be opened");
    if (host::backend() == "linux") {
        const auto held = files::attribute_path(file.get());
        const files::RecordedAttributes recorded{0710U, true};
        require(held && files::set_recorded_attributes(*held, recorded) && files::set_hidden(*held, true) &&
                files::set_attribute(*held, "com.example.open", std::as_bytes(std::span(value, 15))),
                "attribute updates on an unlinked file");
        const auto after = files::metadata(file.get());
        require(after && !after->links && after->recorded == recorded && after->hidden &&
                files::remove_attribute(*held, "com.example.open"), "unlinked descriptor retains its own metadata");
    }
    host::close(second.release());
    host::close(file.release());
    require(files::attributes(path).error() == host::Error::not_found, "remove_open: the name is gone once the handles close");
    // pipes
    const auto pipe = files::create_pipe();
    require(static_cast<bool>(pipe), "create_pipe");
    host::OwnedHandle reader(pipe->read), writer(pipe->write);
    require(*files::write(writer.get(), std::as_bytes(std::span("xyz", 3))) == 3 && *files::pipe_available(reader.get()) == 3, "pipe_available");
    std::array<std::byte, 8> buffer{};
    require(*files::read(reader.get(), buffer) == 3, "pipe read");
    host::close(writer.release());
    require(*files::read(reader.get(), buffer) == 0, "a pipe without writers reads end of file");
    // the null device
    auto null = files::open_null(files::Access::read_write);
    require(static_cast<bool>(null), "open_null");
    host::OwnedHandle device(*null);
    require(files::is_character_device(device.get()) && *files::read(device.get(), buffer) == 0 &&
                *files::write(device.get(), std::as_bytes(std::span("x", 1))) == 1,
        "the null device");
}

// This test program run as a pipe child: copies stdin to stdout, writes its
// arguments to stderr and exits with 3.
int pipe_child(int argc, char** argv) {
    const auto input = host::process::standard_handle(host::process::Standard::input);
    const auto output = host::process::standard_handle(host::process::Standard::output);
    const auto error = host::process::standard_handle(host::process::Standard::error);
    std::array<std::byte, 4096> buffer{};
    for (;;) {
        const auto count = host::files::read(input, buffer);
        if (!count || !*count) break;
        static_cast<void>(host::files::write(output, std::span(buffer.data(), *count)));
    }
    for (int index = 2; index < argc; ++index) {
        const std::string argument = std::string(argv[index]) + "|";
        static_cast<void>(host::files::write(error, std::as_bytes(std::span(argument.data(), argument.size()))));
    }
    return 3;
}

void spawn_piped(const std::string& self) {
    const std::vector<std::string> arguments{"--pipe-child", "plain", "with space", "quote\"inside", "trailing\\"};
    auto child = host::process::spawn_piped(self, arguments);
    require(child && child->pid != 0 && child->process && child->input && child->output && child->error, "spawn_piped");
    host::OwnedHandle process(child->process), input(child->input), output(child->output), error(child->error);
    require(host::process::exit_code(process.get()).error() == host::Error::busy, "a child blocked on stdin is running");
    const char text[] = "to the child";
    require(*host::files::write(input.get(), std::as_bytes(std::span(text, 12))) == 12, "write the child's stdin");
    host::close(input.release());
    const auto drain = [](host::Handle handle) {
        std::string all;
        std::array<std::byte, 256> buffer{};
        for (;;) {
            const auto count = host::files::read(handle, buffer);
            if (!count || !*count) break;
            all.append(reinterpret_cast<const char*>(buffer.data()), *count);
        }
        return all;
    };
    require(drain(output.get()) == "to the child", "read the child's stdout");
    require(drain(error.get()) == "plain|with space|quote\"inside|trailing\\|", "arguments arrive unchanged");
    const std::array processes{process.get()};
    require(static_cast<bool>(host::sync::wait_any(processes, 10'000'000'000ULL)) && *host::process::exit_code(process.get()) == 3,
        "the child's exit code");
    require(host::process::spawn_piped(self + ".missing", {}).error() == host::Error::not_found, "spawn_piped of a missing program");
}

// This test program run by spawn_general: reads the inheritable section
// whose handle value is its second argument and exits with its first byte.
int section_child(char** argv) {
    if (argv[3]) {
        const auto started = host::process::start_id();
        if (!started) return 104;
        host::OwnedHandle fixed(host::Handle{static_cast<std::uintptr_t>(std::stoull(argv[3]))});
        if (!host::sections::is_fixed_anonymous(fixed.get(), 4096)) return 101;
        const auto shared = host::sections::map(fixed.get(), 0, 4096, true);
        if (!shared) return 102;
        *reinterpret_cast<unsigned char*>(*shared) = 17;
        std::memcpy(reinterpret_cast<std::byte*>(*shared) + 8, &*started, sizeof(*started));
        if (!host::sections::unmap(*shared)) return 103;
    }
    const auto value = std::stoull(argv[2], nullptr, 16);
    const auto view = host::sections::map(host::Handle{static_cast<std::uintptr_t>(value)}, 0, 4096, false);
    if (!view) return 100;
    return *reinterpret_cast<const unsigned char*>(*view);
}

// A recipient can narrow an inherited section to read-only and drop its
// original handle. The second handle alone must keep the same name alive.
int named_section_child(char** argv) {
    host::OwnedHandle inherited(host::Handle{static_cast<std::uintptr_t>(std::stoull(argv[2]))});
    const auto copy = host::sections::duplicate_into(inherited.get(), host::process::current_pid(), false);
    if (!copy) return 101;
    host::OwnedHandle reader(host::Handle{*copy});
    inherited.reset();
    const auto by_name = host::sections::open_existing(argv[3], false);
    if (!by_name) return 102;
    host::OwnedHandle other(*by_name);
    return host::sections::same(reader.get(), other.get()) ? 0 : 103;
}

void spawn_general(const std::string& self) {
    auto section = host::sections::create_section(4096, true);
    require(static_cast<bool>(section), "an inheritable section");
    host::OwnedHandle owned_section(*section);
    const auto fixed = host::sections::create_fixed_anonymous(4096);
    require(static_cast<bool>(fixed), "fixed anonymous section");
    host::OwnedHandle page(*fixed);
    require(host::sections::is_fixed_anonymous(page.get(), 4096) &&
            !host::sections::is_fixed_anonymous(page.get(), 8192) &&
            !host::sections::is_fixed_anonymous({}, 4096), "fixed section size and identity");
    const auto shared = host::process::inheritable(page.get());
    require(static_cast<bool>(shared), "inheritable fixed section");
    host::OwnedHandle inherited_page(*shared);
    char text[32];
    std::snprintf(text, sizeof(text), "%llx", static_cast<unsigned long long>(owned_section.get().value));
    host::process::Spawn options;
    options.program = self;
    options.arguments = {"--section-child", text, std::to_string(inherited_page.get().value)};
    options.inherit = {owned_section.get(), inherited_page.get()};
    options.suspended = true;
    options.end_with_parent = true;
    auto child = host::process::spawn(options);
    inherited_page.reset();
    require(child && child->pid && child->process && child->thread, "spawn suspended");
    host::OwnedHandle process(child->process), thread(child->thread);
    // The parent and child must agree exactly on a lock owner's identity,
    // even when one query precedes exec and the other follows it.
    const auto child_start = host::process::start_id(child->pid);
    // The child is suspended: the section is written before it reads it.
    const auto view = host::sections::map(owned_section.get(), 0, 4096, true);
    require(static_cast<bool>(view), "map the section");
    *reinterpret_cast<unsigned char*>(*view) = 42;
    static_cast<void>(host::sections::unmap(*view));
    require(host::process::exit_code(process.get()).error() == host::Error::busy, "a suspended child runs");
    require(static_cast<bool>(host::process::resume(thread.get())), "resume");
    const std::array processes{process.get()};
    require(static_cast<bool>(host::sync::wait_any(processes, 10'000'000'000ULL)) && *host::process::exit_code(process.get()) == 42,
        "the child read the inherited section");
    const auto observed = host::sections::map(page.get(), 0, 4096, false);
    std::uint64_t reported_start{};
    if (observed) std::memcpy(&reported_start, reinterpret_cast<const std::byte*>(*observed) + 8, sizeof(reported_start));
    require(observed && *reinterpret_cast<const unsigned char*>(*observed) == 17 &&
            host::sections::unmap(*observed), "the child wrote the inherited fixed section");
    require(child_start && *child_start == reported_start, "cross-process start_id agreement");
    const auto copy = host::process::inheritable(owned_section.get());
    require(copy && copy->value != owned_section.get().value, "inheritable");
    host::close(*copy);
    const auto name = "alchemy-section-child-" + std::to_string(host::process::current_pid());
    const auto named = host::sections::open_named(name, 4096);
    require(named && named->created, "new section for suspended child");
    const auto inherited = host::process::inheritable(named->handle);
    host::close(named->handle);
    require(static_cast<bool>(inherited), "inheritable named section");
    options.arguments = {"--named-section-child", std::to_string(inherited->value), name};
    options.inherit = {*inherited};
    const auto receiver = host::process::spawn(options);
    host::close(*inherited);
    require(receiver && receiver->process && receiver->thread, "spawn named section recipient");
    host::OwnedHandle recipient(receiver->process), recipient_thread(receiver->thread);
    require(static_cast<bool>(host::process::resume(recipient_thread.get())), "resume section recipient");
    const std::array recipients{recipient.get()};
    require(static_cast<bool>(host::sync::wait_any(recipients, 10'000'000'000ULL)) &&
                host::process::exit_code(recipient.get()).value_or(104) == 0,
            "child lost section name after narrowing inherited access");
    require(host::sections::open_existing(name, false).error() == host::Error::not_found,
            "section still present after child exit");
    host::process::Spawn missing;
    missing.program = self + ".missing";
    require(host::process::spawn(missing).error() == host::Error::not_found, "spawn of a missing program");
}

// A process has ended once its exit code is set (before the host has torn it down);
// one whose exit code is STILL_ACTIVE's 259 only once its handle is signalled.
void exit_codes(const std::string& self) {
#if defined(ALCHEMY_HOST_WIN32)
    const auto codes = {7U, 259U};
#else   // POSIX exit statuses are 8 bits: there is no STILL_ACTIVE to confuse with
    const auto codes = {7U};
#endif
    for (const std::uint32_t code : codes) {
        host::process::Spawn options;
        options.program = self;
        options.arguments = {"--exit-child", std::to_string(code)};
        auto child = host::process::spawn(options);
        require(child && child->process, "spawn an exiting child");
        host::OwnedHandle process(child->process), thread(child->thread);
        require(host::process::wait_exit(process.get()).value_or(0) == code, "wait_exit returns the exit code");
        require(*host::process::exit_code(process.get()) == code, "exit_code of an ended child");
        if (code == 259) {
            const std::array processes{process.get()};
            require(static_cast<bool>(host::sync::wait_any(processes, 0)), "a child that exits with 259 has ended once signalled");
        }
    }
    // A cooperative child can report the full result even where the host
    // only returns the low eight bits. Peeking twice must not consume it.
    for (const auto code : {9U, 137U, 259U, 0x41430009U, 0x4143000fU}) {
        host::process::Spawn options;
        options.program = self;
        options.arguments = {"--exit-child", std::to_string(code)};
        options.suspended = true;
        options.exit_channel_option = "--exit-report";
        const auto child = host::process::spawn(options);
        require(child && child->process, "spawn child with exit channel");
        host::OwnedHandle process(child->process), thread(child->thread);
#if defined(ALCHEMY_HOST_LINUX)
        // Closing the suspension gate also releases a Linux child, even
        // while the parent keeps the return channel open to collect status.
        if (code != 0x4143000fU)
#endif
            require(static_cast<bool>(host::process::resume(thread.get())), "resume reporting child");
        thread.reset();
        const std::array processes{process.get()};
        require(static_cast<bool>(host::sync::wait_any(processes, 5'000'000'000ULL)), "reporting child stuck at gate");
        require(host::process::wait_exit(process.get()).value_or(0) == code &&
                host::process::exit_code(process.get()).value_or(0) == code, "full exit code lost or consumed");
        // A late termination request may fail or be a no-op on an ended
        // child. Its requested status must never replace the actual one.
        static_cast<void>(host::process::terminate(process.get(), 42));
        require(host::process::exit_code(process.get()).value_or(0) == code, "late terminate changed the exit code");
    }
#if defined(ALCHEMY_HOST_LINUX)
    for (const bool by_id : {false, true}) {
        host::process::Spawn options;
        options.program = self;
        options.arguments = {"--exit-child", "9"};
        options.suspended = true;
        options.exit_channel_option = "--exit-report";
        const auto child = host::process::spawn(options);
        require(child && child->process, "spawn child for forced termination");
        host::OwnedHandle process(child->process), thread(child->thread);
        constexpr std::uint32_t forced = 0x4143000fU;
        const auto stopped = by_id ? host::process::terminate_pid(child->pid, forced)
                                   : host::process::terminate(process.get(), forced);
        require(static_cast<bool>(stopped), "terminate suspended reporting child");
        static_cast<void>(host::process::terminate(process.get(), 42));
        const std::array processes{process.get()};
        require(static_cast<bool>(host::sync::wait_any(processes, 5'000'000'000ULL)) &&
                host::process::wait_exit(process.get()).value_or(0) == forced &&
                host::process::exit_code(process.get()).value_or(0) == forced, "first termination code lost");
    }
#endif
}

// A listener, a client, both directions, a second listener, cancel.
void channels() {
    namespace ipc = host::ipc;
    const auto name = "alchemy-host-test-" + std::to_string(host::process::current_pid());
    require(ipc::connect(name).error() == host::Error::not_found, "connect without a server");
    auto first = ipc::listen(name, true);
    require(static_cast<bool>(first), "listen");
    host::OwnedHandle listener(*first);
    require(ipc::listen(name, true).error() == host::Error::exists, "a second first listener");
    host::Handle accepted_channel;
    std::thread server([&] { if (ipc::accept(listener.get())) accepted_channel = listener.get(); });
    auto client = ipc::connect(name);
    require(static_cast<bool>(client), "connect");
    host::OwnedHandle channel(*client);
    server.join();
    require(static_cast<bool>(accepted_channel), "accept");
    const char hello[] = "hello";
    require(*ipc::write(channel.get(), std::as_bytes(std::span(hello, 5))) == 5, "write to the server");
    std::array<std::byte, 16> buffer{};
    require(*ipc::read(accepted_channel, buffer) == 5 && std::memcmp(buffer.data(), hello, 5) == 0, "the server reads");
    require(*ipc::write(accepted_channel, std::as_bytes(std::span(hello, 2))) == 2 && *ipc::read(channel.get(), buffer) == 2,
        "the client reads the answer");
    // A blocked read ends with 0 when cancelled.
    std::size_t cancelled_result = 99;
    std::thread reader([&] { cancelled_result = ipc::read(channel.get(), buffer).value_or(98); });
    host::time::sleep_ns(50'000'000);
    ipc::cancel(channel.get());
    reader.join();
    require(cancelled_result == 0, "cancel ends a blocked read");
    // The peer closing ends the other side's read with 0.
    host::close(listener.release());
    require(ipc::read(channel.get(), buffer).value_or(98) == 0, "a closed peer reads 0");
}

void null_backend() {
    require(host::name(host::Error::unsupported) == "unsupported", "error names");
    require(host::icu::api() == nullptr, "the null host has no ICU");
    require(host::sync::create_event(true, false).error() == host::Error::unsupported, "null create_event fails");
    require(host::files::open("x", host::files::Access::read, host::files::Create::open_existing).error() == host::Error::unsupported,
        "null open fails");
    require(host::files::write_append({}, {}).error() == host::Error::unsupported, "null per-write append");
    require(host::process::usage().error() == host::Error::unsupported && host::process::list().error() == host::Error::unsupported &&
            host::process::start_id().error() == host::Error::unsupported,
        "null process queries fail");
    require(host::process::priority().error() == host::Error::unsupported && host::process::set_priority(0).error() == host::Error::unsupported &&
            host::process::set_background(true, true).error() == host::Error::unsupported &&
            host::files::set_link_times("x", std::nullopt, std::nullopt).error() == host::Error::unsupported &&
            host::files::set_creation_time("x", 0).error() == host::Error::unsupported &&
            host::files::set_hidden("x", true).error() == host::Error::unsupported, "null priorities and link times fail");
    require(host::time::process_cpu_ns().error() == host::Error::unsupported, "null CPU time fails");
    require(host::process::environment_block().empty() && host::process::image_path(1).error() == host::Error::unsupported,
        "null process queries are empty");
    require(host::net::interfaces().error() == host::Error::unsupported && host::net::dns_configuration().error() == host::Error::unsupported &&
                host::net::best_interface(host::net::Address::ipv4({127, 0, 0, 1})).error() == host::Error::unsupported,
        "null interfaces fail");
    require(host::net::open_socket(host::net::Family::ipv4, host::net::SocketType::stream).error() == host::Error::unsupported &&
                host::net::resolve("localhost", std::nullopt, {}).error() == host::Error::unsupported &&
                host::net::host_name().error() == host::Error::unsupported &&
                host::net::ready(host::Handle{}, host::net::ready_readable, 1).error() == host::Error::unsupported,
        "null sockets and names fail");
    require(host::files::attributes("x").error() == host::Error::unsupported && host::files::volume("x").error() == host::Error::unsupported &&
                host::files::times("x").error() == host::Error::unsupported && host::files::replace("x", "y").error() == host::Error::unsupported &&
                host::files::open_metadata("x").error() == host::Error::unsupported &&
                host::files::open_null(host::files::Access::read).error() == host::Error::unsupported &&
                host::files::metadata("x").error() == host::Error::unsupported && host::files::create_pipe().error() == host::Error::unsupported &&
                host::files::watch_directory("x").error() == host::Error::unsupported &&
                host::files::watch_tree("x").error() == host::Error::unsupported &&
                host::files::volume_roots().error() == host::Error::unsupported &&
                host::files::path_of(1, 1).error() == host::Error::unsupported &&
                host::files::create_temporary("x").error() == host::Error::unsupported,
        "null file queries fail");
    require(host::sync::create_mutex("x").error() == host::Error::unsupported &&
                host::sync::create_semaphore("x", 0, 1).error() == host::Error::unsupported &&
                host::sections::open_named("x", 4096).error() == host::Error::unsupported,
        "null named objects fail");
    require(host::sections::create_fixed_anonymous(4096).error() == host::Error::unsupported &&
            !host::sections::is_fixed_anonymous({}, 4096), "null fixed sections fail");
    require(host::process::current_thread_id() != 0, "null thread id");
    require(host::process::thread_usage().error() == host::Error::unsupported, "null thread usage fails");
    require(host::process::memory_usage().error() == host::Error::unsupported, "null memory usage fails");
    require(host::input::poll_gamepads().error() == host::Error::unsupported &&
                host::input::set_rumble(1, 0.5f, 0.5f).error() == host::Error::unsupported,
        "null input fails");
    require(host::system::cpu_times().error() == host::Error::unsupported &&
                host::system::processor_times().error() == host::Error::unsupported &&
                host::system::machine_uuid().error() == host::Error::unsupported &&
                host::system::load_average().error() == host::Error::unsupported &&
                host::system::host_name().error() == host::Error::unsupported &&
                host::system::user_name().error() == host::Error::unsupported &&
                host::system::known_directory(host::system::Directory::home).error() == host::Error::unsupported &&
                host::system::PowerRequest::create("test", true, false).error() == host::Error::unsupported &&
                host::system::power_status().error() == host::Error::unsupported &&
                host::system::watch_sleep([](bool) {}).error() == host::Error::unsupported &&
                host::system::watch_power_source([] {}).error() == host::Error::unsupported,
        "null system queries fail");
    require(host::vm::lock(0, 1).error() == host::Error::unsupported, "null vm::lock fails");
    require(host::locale::normalize(u"a", host::locale::Form::d).error() == host::Error::unsupported, "null normalize fails");
    require(host::time::Timer::create([] {}).error() == host::Error::unsupported, "null timers fail");
    require(host::dns_sd::available() == host::dns_sd::Failure::not_running, "null has no DNS-SD client");
    require(host::crypto::protect({}, {}, "x").error() == host::Error::unsupported &&
                host::crypto::BlockCipher::create(host::crypto::BlockAlgorithm::aes, {}).error() == host::Error::unsupported &&
                host::crypto::generate_ec(32).error() == host::Error::unsupported && !host::crypto::supports(host::crypto::Digest::sha256) &&
                host::crypto::Identity::self_signed("x", {}).error() == host::Error::unsupported &&
                host::crypto::TlsSession::create({}).error() == host::Error::unsupported &&
                host::crypto::tls_cipher_suites().error() == host::Error::unsupported,
        "null crypto fails");
    require(!host::locale::valid("en-US") && host::locale::locales().error() == host::Error::unsupported, "null knows no locale");
    require(host::http::Session::open("test", {}).error() == host::Error::unsupported &&
                host::http::user_proxy().error() == host::Error::unsupported,
        "null HTTP fails");
    host::desktop::Shortcut sc{"test", "Test App", "/bin/true", {}, {}, {}, {}};
    require(host::desktop::create_shortcut(sc).error() == host::Error::unsupported &&
                host::desktop::remove_shortcut("/tmp/test.desktop").error() == host::Error::unsupported,
            "null desktop fails");
}

void http_area() {
    namespace http = host::http;
    const auto proxy = http::user_proxy();
    require(proxy || proxy.error() == host::Error::unsupported, "user proxy settings");
    auto session = http::Session::open("Alchemy host test", {});
    require(static_cast<bool>(session), "open an HTTP session");
    // Port 1 on the loopback address: nothing listens, so the connection is refused.
    http::Target target{false, "127.0.0.1", 1, "GET", "/"};
    auto refused = http::Request::open(*session, target, {{"X-Test", "1"}}, 5000, {});
    const auto head = refused.send({});
    require(!head && refused.failure().kind == http::Failure::Kind::cannot_connect, "a refused connection is cannot_connect");
    auto cancelled = http::Request::open(*session, target, {}, 5000, {});
    cancelled.cancel();
    require(!cancelled.send({}) && cancelled.failure().kind == http::Failure::Kind::cancelled, "a cancelled request fails as cancelled");
    auto invalid = http::Request::open(*session, {false, "", 80, "GET", "/"}, {}, 5000, {});
    require(!invalid.send({}) && invalid.failure().kind != http::Failure::Kind::none, "a request without a host fails");
#if defined(ALCHEMY_HOST_LINUX)
    // End-to-end PAC auto-proxy against a loopback HTTP server (no external network).
    {
        namespace net = host::net;
        const std::string pac_script =
            "var fallback = \"PROXY default-proxy.test:8888\";\n"
            "function FindProxyForURL(url, host) {\n"
            "    if (isPlainHostName(host)) return \"DIRECT\";\n"
            "    if (dnsDomainIs(host, \".internal.test\")) return \"PROXY internal-proxy.test:8080; DIRECT\";\n"
            "    if (shExpMatch(url, \"https://special.example.test/*\")) return \"PROXY p1.test:3128; PROXY p2.test:3129\";\n"
            "    if (isInNet(host, \"10.0.0.0\", \"255.0.0.0\")) return \"DIRECT\";\n"
            "    if (host.toLowerCase().indexOf(\"corp\") >= 0) return \"PROXY corp.test:8000\";\n"
            "    return fallback;\n"
            "}\n";
        const std::string response =
            "HTTP/1.1 200 OK\r\n"
            "Content-Type: application/x-ns-proxy-autoconfig\r\n"
            "Content-Length: " + std::to_string(pac_script.size()) + "\r\n"
            "Connection: close\r\n\r\n" + pac_script;

        auto listener_handle = net::open_socket(net::Family::ipv4, net::SocketType::stream);
        require(static_cast<bool>(listener_handle), "PAC test listener socket");
        struct CloseSocket {
            host::Handle h;
            ~CloseSocket() { if (h) net::close_socket(h); }
        } listener{*listener_handle};
        require(net::bind(listener.h, net::Address::ipv4({127, 0, 0, 1})) && net::listen(listener.h, 8), "bind and listen PAC server");
        const auto bound = net::local_address(listener.h);
        require(bound && bound->port != 0, "PAC server port");

        std::atomic<bool> stop{false};
        std::thread server([&, listen_h = listener.h] {
            std::array<std::byte, 1024> req_buf{};
            while (!stop.load(std::memory_order_acquire)) {
                const auto ready = net::ready(listen_h, net::ready_readable, 20'000'000ULL);
                if (!ready || !(*ready & net::ready_readable)) continue;
                const auto accepted = net::accept(listen_h);
                if (!accepted) continue;
                CloseSocket client{accepted->socket};
                std::string received;
                for (int tries = 0; tries < 50 && received.find("\r\n\r\n") == std::string::npos; ++tries) {
                    const auto r = net::ready(client.h, net::ready_readable, 10'000'000ULL);
                    if (!r || !(*r & (net::ready_readable | net::ready_hang_up))) continue;
                    const auto got = net::receive(client.h, req_buf);
                    if (!got || *got == 0) break;
                    received.append(reinterpret_cast<const char*>(req_buf.data()), *got);
                }
                std::size_t sent = 0;
                while (sent < response.size()) {
                    const auto w = net::ready(client.h, net::ready_writable, 500'000'000ULL);
                    if (!w || !(*w & net::ready_writable)) break;
                    const auto chunk = net::send(client.h, std::as_bytes(std::span(response.data() + sent, response.size() - sent)));
                    if (!chunk) {
                        if (chunk.error() == host::Error::would_block) continue;
                        break;
                    }
                    if (*chunk == 0) break;
                    sent += *chunk;
                }
                static_cast<void>(net::shutdown(client.h, net::Shutdown::send));
            }
        });
        struct JoinGuard {
            std::atomic<bool>& flag;
            std::thread& thread;
            ~JoinGuard() { flag.store(true, std::memory_order_release); if (thread.joinable()) thread.join(); }
        } guard{stop, server};

        const std::string pac_url = "http://127.0.0.1:" + std::to_string(bound->port) + "/proxy.pac";
        const auto direct_plain = http::auto_proxy(pac_url, "http://intranet/home", 5000);
        require(direct_plain && direct_plain->empty(), "PAC isPlainHostName -> DIRECT");
        const auto internal = http::auto_proxy(pac_url, "http://app.internal.test/api", 5000);
        require(internal && *internal == "internal-proxy.test:8080", "PAC dnsDomainIs -> PROXY");
        const auto special = http::auto_proxy(pac_url, "https://special.example.test/page", 5000);
        require(special && *special == "p1.test:3128;p2.test:3129", "PAC shExpMatch -> proxy list");
        const auto subnet = http::auto_proxy(pac_url, "http://10.1.2.3/data", 5000);
        require(subnet && subnet->empty(), "PAC isInNet -> DIRECT");
        const auto corp = http::auto_proxy(pac_url, "http://MYCORP.example.test/", 5000);
        require(corp && *corp == "corp.test:8000", "PAC toLowerCase + indexOf -> PROXY");
        const auto outside = http::auto_proxy(pac_url, "http://outside.example.test/", 5000);
        require(outside && *outside == "default-proxy.test:8888", "PAC default fallback -> PROXY");
        require(!http::auto_proxy("http://127.0.0.1:1/missing.pac", "http://outside.example.test/", 2000),
            "PAC unreachable URL fails cleanly");
        require(http::auto_proxy(pac_url, "", 2000).error() == host::Error::invalid_argument,
            "PAC empty target URL is invalid_argument");
    }
#endif
}

void crypto_area() {
    namespace crypto = host::crypto;
    // DPAPI round trip; the wrong entropy does not unseal.
    const std::string secret = "keychain contents";
    const std::string entropy = "entropy", other = "other";
    const auto sealed = crypto::protect(std::as_bytes(std::span(secret)), std::as_bytes(std::span(entropy)), "Alchemy host test");
    // A host without an open per-user secret store refuses explicitly (Linux without a Secret Service,
    // a default collection, or with that collection locked); it never prompts.
    if (sealed || sealed.error() != host::Error::unsupported) {
        require(sealed && !sealed->empty(), "protect");
        const auto opened = crypto::unprotect(std::as_bytes(std::span(*sealed)), std::as_bytes(std::span(entropy)));
        require(opened && std::string(opened->begin(), opened->end()) == secret, "unprotect");
        require(!crypto::unprotect(std::as_bytes(std::span(*sealed)), std::as_bytes(std::span(other))), "unprotect with other entropy fails");
    }
    std::array<std::byte, 4> wipe{std::byte{1}, std::byte{2}, std::byte{3}, std::byte{4}};
    crypto::secure_zero(wipe);
    require(wipe == std::array<std::byte, 4>{}, "secure_zero");
    // FIPS-197 appendix C.1: AES-128.
    const std::array<std::uint8_t, 16> key{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
    const std::array<std::uint8_t, 16> plain{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff};
    const std::array<std::uint8_t, 16> expected{0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
    auto cipher = crypto::BlockCipher::create(crypto::BlockAlgorithm::aes, std::as_bytes(std::span(key)));
    require(cipher && cipher->block_size() == 16, "AES cipher");
    std::array<std::uint8_t, 16> out{}, back{};
    require(cipher->encrypt(std::as_bytes(std::span(plain)), std::as_writable_bytes(std::span(out))) && out == expected, "AES-128 encrypt");
    require(cipher->decrypt(std::as_bytes(std::span(out)), std::as_writable_bytes(std::span(back))) && back == plain, "AES-128 decrypt");
    require(crypto::BlockCipher::create(crypto::BlockAlgorithm::des, std::as_bytes(std::span(key))).error() == host::Error::invalid_argument,
        "a DES key of the wrong size");
    // RFC 6070 test 2: PBKDF2-HMAC-SHA1("password", "salt", 2, 20).
    const std::string password = "password", salt = "salt";
    std::array<std::uint8_t, 20> derived{};
    const std::array<std::uint8_t, 20> rfc6070{0xea, 0x6c, 0x01, 0x4d, 0xc7, 0x2d, 0x6f, 0x8c, 0xcd, 0x1e,
                                               0xd9, 0x2a, 0xce, 0x1d, 0x41, 0xf0, 0xd8, 0xde, 0x89, 0x57};
    require(crypto::pbkdf2(crypto::Digest::sha1, std::as_bytes(std::span(password)), std::as_bytes(std::span(salt)), 2,
                           std::as_writable_bytes(std::span(derived))) && derived == rfc6070, "PBKDF2-HMAC-SHA1");

    // Digests: SHA-256("abc") (FIPS 180-2 appendix B.1); SHA-224 is not provided by every host.
    const std::string abc = "abc";
    const auto sha256 = crypto::hash(crypto::Digest::sha256, std::as_bytes(std::span(abc)));
    require(sha256 && sha256->size() == 32 && (*sha256)[0] == 0xba && (*sha256)[31] == 0xad, "SHA-256");
    require(crypto::supports(crypto::Digest::sha1) && crypto::supports(crypto::Digest::md5), "SHA-1 and MD5 are provided");

    // EC keys: ECDSA round trip, and both sides of ECDH agree.
    const auto alice = crypto::generate_ec(32), bob = crypto::generate_ec(32);
    require(alice && bob && alice->x.size() == 32 && alice->k.size() == 32, "generate P-256 keys");
    require(static_cast<bool>(crypto::check(*alice, true)) && static_cast<bool>(crypto::check(*alice, false)), "check an EC key");
    const auto signature = crypto::ecdsa_sign(*alice, std::as_bytes(std::span(*sha256)));
    require(signature && signature->size() == 64, "ECDSA sign");
    require(static_cast<bool>(crypto::ecdsa_verify(*alice, std::as_bytes(std::span(*sha256)), std::as_bytes(std::span(*signature)))), "ECDSA verify");
    auto tampered = *signature;
    tampered[5] ^= 1;
    require(!crypto::ecdsa_verify(*alice, std::as_bytes(std::span(*sha256)), std::as_bytes(std::span(tampered))), "a tampered ECDSA signature fails");
    auto alice_public = *alice, bob_public = *bob;
    alice_public.k.clear();
    bob_public.k.clear();
    const auto ab = crypto::ecdh(*alice, bob_public), ba = crypto::ecdh(*bob, alice_public);
    require(ab && ba && ab->size() == 32 && *ab == *ba, "ECDH agreement");
    auto broken = alice_public;
    broken.coordinate = 20;
    require(crypto::check(broken, false).error() == host::Error::bad_handle, "a key the host refuses is bad_handle");

    // RSA: PKCS#1 v1.5 and PSS signatures, OAEP and raw encryption.
    const auto rsa = crypto::generate_rsa(2048);
    require(rsa && rsa->bits == 2048 && rsa->n.size() == 256 && !rsa->d.empty(), "generate an RSA key");
    using crypto::RsaPadding;
    for (const auto padding : {RsaPadding::pkcs1, RsaPadding::pss}) {
        const auto signed_hash = crypto::rsa_sign(*rsa, padding, crypto::Digest::sha256, std::as_bytes(std::span(*sha256)));
        require(signed_hash && signed_hash->size() == 256, "RSA sign");
        require(static_cast<bool>(crypto::rsa_verify(*rsa, padding, crypto::Digest::sha256, std::as_bytes(std::span(*sha256)),
                                                     std::as_bytes(std::span(*signed_hash)))), "RSA verify");
    }
    const auto sealed_key = crypto::rsa_encrypt(*rsa, RsaPadding::oaep, crypto::Digest::sha1, std::as_bytes(std::span(abc)));
    require(sealed_key && sealed_key->size() == 256, "RSA-OAEP encrypt");
    const auto unsealed_key = crypto::rsa_decrypt(*rsa, RsaPadding::oaep, crypto::Digest::sha1, std::as_bytes(std::span(*sealed_key)));
    require(unsealed_key && std::string(unsealed_key->begin(), unsealed_key->end()) == abc, "RSA-OAEP decrypt");
    std::vector<std::uint8_t> block(256, 0);
    block[255] = 2;
    const auto raw = crypto::rsa_decrypt(*rsa, RsaPadding::none, std::nullopt, std::as_bytes(std::span(block)));
    require(static_cast<bool>(raw), "raw RSA private operation");
    std::vector<std::uint8_t> raw_block(256 - raw->size(), 0);
    raw_block.insert(raw_block.end(), raw->begin(), raw->end());
    const auto back_again = crypto::rsa_encrypt(*rsa, RsaPadding::none, std::nullopt, std::as_bytes(std::span(raw_block)));
    require(back_again && !back_again->empty() && back_again->back() == 2, "raw RSA public operation inverts the private one");
}

void certificate_area() {
    namespace crypto = host::crypto;
    // A self-signed identity: its certificate parses back with its names.
    auto identity = crypto::Identity::self_signed("alchemy.host.test", {"alchemy.host.test", "localhost"});
    require(identity && *identity, "self-signed identity");
    const auto certificate = identity->certificate();
    require(certificate && certificate.common_name() == "alchemy.host.test" && certificate.self_issued(), "the identity's certificate");
    const auto names = certificate.dns_names();
    require(names.size() == 2 && names[0] == "alchemy.host.test" && names[1] == "localhost", "subjectAltName DNS names");
    const auto der = certificate.der();
    const auto parsed = crypto::Certificate::parse(std::as_bytes(std::span(der)));
    require(parsed && parsed->der() == der && parsed->issuer() == parsed->subject() && !parsed->serial_number().empty(), "parse a certificate");
    const auto now = host::time::realtime_ns();
    require(parsed->not_before_ns() < now && parsed->not_after_ns() > now, "validity period");
    const std::array<std::uint8_t, 3> junk{1, 2, 3};
    require(crypto::Certificate::parse(std::as_bytes(std::span(junk))).error() == host::Error::invalid_argument, "junk is not a certificate");
    require(!crypto::Identity::is_pkcs12(std::as_bytes(std::span(der))), "a certificate is not PKCS#12");
    const auto copy = *parsed;
    require(copy.der() == der, "copies share the certificate");

    // Chains: anchored at itself, the SSL policy passes for its name and not for another.
    crypto::ChainRequest request;
    request.leaf = *parsed;
    request.anchors.push_back(*parsed);
    request.policies.push_back({true, true, "localhost"});
    request.network_fetch = false;
    const auto good = crypto::evaluate_chain(request);
    require(good && good->failure == crypto::ChainFailure::none && good->chain.size() == 1, "a chain to its own anchor");
    request.policies[0].hostname = "example.invalid";
    const auto mismatch = crypto::evaluate_chain(request);
    require(mismatch && mismatch->failure == crypto::ChainFailure::name_mismatch, "the SSL policy checks the host name");
    request.anchors.clear();
    request.policies[0].hostname = "localhost";
    const auto untrusted = crypto::evaluate_chain(request);
    require(untrusted && untrusted->failure != crypto::ChainFailure::none, "a self-signed leaf is not trusted by the host's roots");
    const auto roots = crypto::root_certificates(crypto::RootStore::system);
    require(roots && !roots->empty(), "the system's root certificates");

    // TLS over an in-memory transport: handshake, ALPN, a record each way.
    std::deque<std::uint8_t> to_server, to_client;
    const auto reader = [](std::deque<std::uint8_t>& queue) {
        return [&queue](std::uint8_t* buffer, std::size_t size) {
            if (queue.empty()) return crypto::TlsIo{crypto::TlsIo::Kind::would_block, 0};
            const auto count = std::min(size, queue.size());
            std::copy_n(queue.begin(), count, buffer);
            queue.erase(queue.begin(), queue.begin() + static_cast<std::ptrdiff_t>(count));
            return crypto::TlsIo{crypto::TlsIo::Kind::ok, count};
        };
    };
    const auto writer = [](std::deque<std::uint8_t>& queue) {
        return [&queue](const std::uint8_t* data, std::size_t size) {
            queue.insert(queue.end(), data, data + size);
            return crypto::TlsIo{crypto::TlsIo::Kind::ok, size};
        };
    };
    const crypto::TlsRead server_read = reader(to_server), client_read = reader(to_client);
    const crypto::TlsWrite server_write = writer(to_client), client_write = writer(to_server);
    crypto::TlsOptions server_options;
    server_options.server = true;
    server_options.identity = &*identity;
    server_options.alpn = {"h2", "http/1.1"};
    crypto::TlsOptions client_options;
    client_options.peer_name = "localhost";
    client_options.alpn = {"http/1.1"};
    auto server = crypto::TlsSession::create(server_options);
    auto client = crypto::TlsSession::create(client_options);
    require(server && client, "create TLS sessions");
    using Status = crypto::TlsSession::Status;
    for (int round = 0; round < 64 && !(server->complete() && client->complete()); ++round) {
        const auto c = client->handshake(client_read, client_write);
        const auto s = server->handshake(server_read, server_write);
        require(c != Status::error && s != Status::error, "TLS handshake: " + client->error() + server->error());
    }
    require(server->complete() && client->complete(), "the TLS handshake completes");
    require(client->negotiated_alpn() == "http/1.1" && client->negotiated_version() >= crypto::TlsVersion::tls12, "ALPN and version");
    const auto suites = crypto::tls_cipher_suites();
    require(suites && !suites->empty(), "the host's TLS cipher suites");
    const auto suite = client->negotiated_cipher_suite();
    require(suite != 0 && suite == server->negotiated_cipher_suite() && std::find(suites->begin(), suites->end(), suite) != suites->end(),
            "the negotiated cipher suite is one of the host's");
    const auto peers = client->peer_certificates();
    require(!peers.empty() && peers[0].der() == der, "the client sees the server's certificate");
    std::size_t accepted{}, got{};
    require(client->write(client_write, reinterpret_cast<const std::uint8_t*>("ping"), 4, accepted) == Status::ok && accepted == 4, "TLS write");
    std::array<std::uint8_t, 16> buffer{};
    Status read_status = Status::would_block;
    for (int round = 0; round < 8 && read_status == Status::would_block; ++round) read_status = server->read(server_read, server_write, buffer.data(), buffer.size(), got);
    require(read_status == Status::ok && got == 4 && std::memcmp(buffer.data(), "ping", 4) == 0, "TLS read");
    crypto::TlsOptions bad = server_options;
    bad.identity = nullptr;
    require(crypto::TlsSession::create(bad).error() == host::Error::invalid_argument, "a TLS server needs an identity");
}

void power_area();
void desktop_area();
void input_area();

void dns_sd_area() {
    namespace dns_sd = host::dns_sd;
    // Address lookups go through the host resolver: localhost is loopback.
    std::mutex mutex;
    std::condition_variable changed;
    std::vector<host::net::Address> found;
    bool answered = false, domain = false;
    dns_sd::Failure failure{};
    auto lookup = dns_sd::get_addr_info("localhost", 0, [&](const std::vector<host::net::Address>& addresses) {
        std::lock_guard lock(mutex);
        found = addresses;
        answered = true;
        changed.notify_all();
    }, failure);
    require(lookup && failure == dns_sd::Failure::none, "start an address lookup");
    {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(10), [&] { return answered; });
        require(answered && !found.empty() && host::net::is_loopback(found[0]), "localhost resolves to loopback");
    }
    lookup.cancel();
    const auto avail = dns_sd::available();
    if (avail != dns_sd::Failure::none) {
        // Without a running DNS-SD responder (Windows before 1809, or Linux without avahi-daemon),
        // every discovery call fails immediately with Failure::not_running and never hangs.
        require(avail == dns_sd::Failure::not_running, "unavailable DNS-SD reports not_running");
        auto b = dns_sd::browse("_alchemytest._tcp.local", 0, [](dns_sd::Failure, const std::vector<dns_sd::Pointer>&) {}, failure);
        require(!b && failure == dns_sd::Failure::not_running, "browse without responder reports not_running");
        auto d = dns_sd::browse_domains([] {}, failure);
        require(!d && failure == dns_sd::Failure::not_running, "browse_domains without responder reports not_running");
        auto r = dns_sd::resolve("test._alchemytest._tcp.local", 0, [](dns_sd::Failure, const dns_sd::Instance*) {}, failure);
        require(!r && failure == dns_sd::Failure::not_running, "resolve without responder reports not_running");
        dns_sd::Registration reg{"test._alchemytest._tcp.local", "localhost.local", 12345, 0, {{"k", "v"}}};
        auto g = dns_sd::register_service(reg, [](dns_sd::Failure, std::string_view) {}, failure);
        require(!g && failure == dns_sd::Failure::not_running, "register_service without responder reports not_running");
        return;
    }
    auto domains = dns_sd::browse_domains([&] {
        std::lock_guard lock(mutex);
        domain = true;
        changed.notify_all();
    }, failure);
    require(domains && failure == dns_sd::Failure::none, "browse domains");
    {
        std::unique_lock lock(mutex);
        changed.wait_for(lock, std::chrono::seconds(10), [&] { return domain; });
        require(domain, "the local. domain is reported");
    }
    domains.cancel();
    auto b = dns_sd::browse("_alchemytest._tcp.local", 0, [](dns_sd::Failure, const std::vector<dns_sd::Pointer>&) {}, failure);
    require(b && failure == dns_sd::Failure::none, "browse starts");
    b.cancel();
    auto r = dns_sd::resolve("nonexistent._alchemytest._tcp.local", 0, [](dns_sd::Failure, const dns_sd::Instance*) {}, failure);
    require(r && failure == dns_sd::Failure::none, "resolve starts");
    r.cancel();
    dns_sd::Registration reg{"alchemy-test-" + std::to_string(host::process::current_pid()) + "._alchemytest._tcp.local",
                             "localhost.local", 12345, 0, {{"v", "1"}, {"flag", std::nullopt}}};
    auto g = dns_sd::register_service(reg, [](dns_sd::Failure, std::string_view) {}, failure);
    require(g && failure == dns_sd::Failure::none, "register_service starts");
    g.cancel();
}

void locale_area() {
    namespace locale = host::locale;
    const auto nfd = locale::normalize(u"\u00e9", locale::Form::d);
    require(nfd && *nfd == u"e\u0301", "normalize to NFD");
    const auto nfc = locale::normalize(u"e\u0301", locale::Form::c);
    require(nfc && *nfc == u"\u00e9", "normalize to NFC");
    require(*locale::compare("und", u"abc", u"ABC", locale::ignore_case) == 0, "case-insensitive comparison");
    const auto names = locale::locales();
    require(names && std::is_sorted(names->begin(), names->end()) && std::adjacent_find(names->begin(), names->end()) == names->end(),
            "locales: sorted and unique");
    for (const auto* expected : {"en", "en-US", "de-DE", "ja-JP", "zh-CN", "zh-Hans"})
        require(std::binary_search(names->begin(), names->end(), std::string(expected)), std::string("locales lists ") + expected);
    require(std::none_of(names->begin(), names->end(), [](const std::string& name) { return name.empty() || name.find('_') != std::string::npos; }),
            "locales: no root locale or alternate sort order");
    require(*locale::compare("en-US", u"a", u"b", 0) == -1 && *locale::compare("en-US", u"b", u"a", 0) == 1, "collation order");
    require(*locale::compare("en-US", u"x2", u"x10", locale::digits_as_numbers) == -1, "digits as numbers");
    const auto a = locale::sort_key("en-US", u"a", 0), b = locale::sort_key("en-US", u"b", 0);
    require(a && b && !a->empty() && *a < *b, "sort keys order like the text");
    require(*locale::map("und", u"ABC", locale::Mapping::lower) == u"abc", "lower-case mapping");
    require(*locale::map("tr-TR", u"I", locale::Mapping::linguistic_lower) == std::u16string(1, char16_t{0x0131}) &&
                *locale::map("tr-TR", u"i", locale::Mapping::linguistic_upper) == std::u16string(1, char16_t{0x0130}) &&
                *locale::map("en-US", u"I", locale::Mapping::linguistic_lower) == u"i",
        "linguistic case mapping");
    require(*locale::map("und", u"\uff21", locale::Mapping::half_width) == u"A", "half-width mapping");
    const auto found = locale::find("und", u"Hello World", u"WORLD", locale::Search::first, locale::ignore_case_linguistic);
    require(found && found->offset == 6 && found->length == 5, "linguistic search");
    require(locale::find("und", u"Hello", u"xyz", locale::Search::first, 0).error() == host::Error::not_found, "search without a match");
    std::array<std::uint16_t, 3> classes{};
    require(static_cast<bool>(locale::classify(u"A1 ", classes)), "classify");
    require((classes[0] & locale::upper) && (classes[0] & locale::alpha) && (classes[1] & locale::digit) && (classes[2] & locale::space),
        "character classes");
    require(static_cast<bool>(locale::classify(u"!$\u2014", classes)), "punctuation classes");
    require((classes[0] & locale::punctuation) && !(classes[0] & locale::symbol) &&
            (classes[1] & locale::punctuation) && (classes[1] & locale::symbol) &&
            (classes[2] & locale::punctuation) && !(classes[2] & locale::symbol), "punctuation and symbols");
    require(*locale::decode_mac_roman("caf\x8e") == "caf\xc3\xa9", "Mac OS Roman text");
    require(locale::valid("en-US") && !locale::valid("not a locale!"), "valid locales");
    require(locale::user_locale() && !locale::user_locale()->empty(), "user locale");
    require(*locale::text("en-US", locale::Text::month_name, 0) == "January", "month names");
    require(*locale::text("en-US", locale::Text::day_name, 0) == "Sunday", "day names start on Sunday");
    require(locale::text("en-US", locale::Text::short_date_pattern)->find('y') != std::string::npos, "ICU date patterns");
    require(*locale::text("en-US", locale::Text::decimal_separator) == ".", "decimal separator");
    require(*locale::text("en-US", locale::Text::currency_code) == "USD", "currency code");
    require(*locale::number("en-US", locale::Number::first_weekday) == 1, "first weekday");
    require(*locale::number("en-US", locale::Number::currency_digits) == 2, "currency digits");
    require(*locale::format_number("en-US", "1234.5", {1, ".", ","}) == "1,234.5", "number formatting");
    const auto money = locale::format_currency("en-US", "1234.50", {2, ".", ","}, "$");
    require(money && money->find("1,234.50") != std::string::npos && money->find('$') != std::string::npos, "currency formatting");
    require(locale::region_name("DE") && !locale::region_name("DE")->empty(), "region names");
    require(locale::currency_name("EUR", true) && !locale::currency_name("EUR", true)->empty(), "currency names");
    if (const auto zone = locale::time_zone()) require(!zone->empty(), "system time zone");
}

// The host's ICU (win32: System32\icu.dll): converters, transliterators, break
// iterators and case mapping, the calls CoreFoundation's strings use.
void icu_area() {
    namespace icu = host::icu;
    const auto* api = icu::api();
    require(api != nullptr && api->version[0] >= icu::minimum_major_version, "the host has ICU 64 or later");
    require(api->ubrk_getRuleStatus && api->utrans_transUChars && api->ucnv_fromUnicode, "every entry is resolved");
    icu::UErrorCode error = icu::zero_error;
    const auto converter = api->ucnv_open("macos-0_2-10.2", &error);
    require(converter && !icu::failure(error), "Mac Roman converter");
    std::array<icu::UChar, 8> units{};
    const char roman[] = "caf\x8e";
    const auto length = api->ucnv_toUChars(converter, units.data(), static_cast<std::int32_t>(units.size()), roman, 4, &error);
    require(!icu::failure(error) && length == 4 && units[3] == 0x00e9, "Mac Roman to UTF-16");
    api->ucnv_close(converter);
    error = icu::zero_error;
    const auto* sjis = api->ucnv_getAlias("windows-932", 0, &error);
    require(sjis && !icu::failure(error), "Windows code page aliases");
    error = icu::zero_error;
    const std::u16string id = u"Latin-ASCII";
    const auto transliterator = api->utrans_openU(id.data(), static_cast<std::int32_t>(id.size()), icu::trans_forward, nullptr, 0, nullptr, &error);
    require(transliterator && !icu::failure(error), "Latin-ASCII transliterator");
    std::array<icu::UChar, 16> text{u'c', u'a', u'f', 0x00e9};
    std::int32_t text_length = 4, limit = 4;
    api->utrans_transUChars(transliterator, text.data(), &text_length, static_cast<std::int32_t>(text.size()), 0, &limit, &error);
    require(!icu::failure(error) && text_length == 4 && text[3] == u'e', "transliteration");
    api->utrans_close(transliterator);
    error = icu::zero_error;
    const std::u16string words = u"Hello big world";
    const auto breaks = api->ubrk_open(icu::break_word, "en_US", words.data(), static_cast<std::int32_t>(words.size()), &error);
    require(breaks && !icu::failure(error), "word break iterator");
    require(api->ubrk_first(breaks) == 0 && api->ubrk_next(breaks) == 5 && api->ubrk_getRuleStatus(breaks) >= icu::word_number_limit &&
                api->ubrk_getRuleStatus(breaks) < icu::word_letter_limit,
        "word boundaries and rule status");
    api->ubrk_close(breaks);
    error = icu::zero_error;
    std::array<icu::UChar, 8> folded{};
    const std::u16string strasse = u"Stra\u00dfe";
    const auto folded_length = api->u_strFoldCase(folded.data(), static_cast<std::int32_t>(folded.size()), strasse.data(),
        static_cast<std::int32_t>(strasse.size()), icu::fold_case_default, &error);
    require(!icu::failure(error) && folded_length == 7 && folded[4] == u's' && folded[5] == u's', "case folding");
}

#if defined(ALCHEMY_HOST_WIN32)
// Synthetic samples keep these checks independent of the host's scheduling
// and timer resolution. 10 MHz QPC, 2 GHz TSC and a 15.625 ms system tick.
void process_cpu_accounting() {
    using host::win32::ProcessCycles;
    constexpr std::uint64_t tick = 15'625'000;
    host::win32::ProcessCpuClock cpu(10'000'000, tick);
    require(cpu.read(0, ProcessCycles{0, 0, 0, 0}) == 0, "no initial CPU estimate");
    require(cpu.read(0, ProcessCycles{2'000, 2'000'000, 10'000, 10'000}) == 1'000,
            "1 us of CPU within 1 ms of elapsed time");
    require(cpu.read(0, ProcessCycles{2'000, 4'000'000, 20'000, 20'000}) == 1'000,
            "elapsed time alone cannot advance CPU accounting");
    require(cpu.read(0, ProcessCycles{12'000'000, 6'000'000, 30'000, 30'000}) == 6'000'000,
            "CPU work on several cores can exceed elapsed time");
    require(cpu.read(tick, ProcessCycles{32'000'000, 16'000'000, 80'000, 80'000}) == tick,
            "the kernel tick replaces previously counted work");
    require(cpu.read(tick, ProcessCycles{96'000'000, 80'000'000, 400'000, 400'000}) == 2 * tick,
            "interpolation is capped at one tick");
    require(cpu.read(tick, std::nullopt) == 2 * tick &&
            cpu.read(tick, ProcessCycles{0, 0, 0, 0}) == 2 * tick,
            "a failed counter or a restart cannot move the CPU clock backwards");
    require(cpu.read(3 * tick, ProcessCycles{0, 0, 0, 0}) == 3 * tick &&
            cpu.read(3 * tick, ProcessCycles{2'000, 2'000'000, 9'000, 11'000}) == 3 * tick &&
            cpu.read(3 * tick, ProcessCycles{4'000, 1'000'000'000, 20'000, 20'000}) == 3 * tick,
            "uncertain timing and implausible calibration keep the kernel reading");
    require(cpu.read(UINT64_MAX - 1, ProcessCycles{0, 0, 0, 0}) == UINT64_MAX - 1 &&
            cpu.read(UINT64_MAX - 1, ProcessCycles{UINT64_MAX, 2'000'000, 10'000, 10'000}) == UINT64_MAX,
            "a large cycle count cannot wrap the CPU clock");
}
#endif

void real_backend() {
    require(host::name(host::Error::would_block) == "would block", "error names");
    require(host::name(host::Error::network_reset) == "network reset" && host::name(host::Error::loop) == "too many symbolic links",
        "error names of the socket and link kinds");

    // time
    const auto first = host::time::monotonic_ns();
    host::time::sleep_ns(2'000'000);
    require(host::time::monotonic_ns() > first, "monotonic time advances");
    require(host::time::realtime_ns() > 1'700'000'000LL * 1'000'000'000LL, "wall clock is after 2023");
    {
        std::atomic<int> fired{0};
        auto timer = host::time::Timer::create([&fired] { ++fired; });
        require(timer && static_cast<bool>(timer->schedule(1'000'000)), "a one-shot timer");
        for (int wait = 0; wait < 500 && fired == 0; ++wait) host::time::sleep_ns(2'000'000);
        require(fired == 1, "the one-shot timer fires once");
        require(static_cast<bool>(timer->schedule(1'000'000, 1'000'000)), "a periodic timer");
        for (int wait = 0; wait < 500 && fired < 4; ++wait) host::time::sleep_ns(2'000'000);
        timer->cancel();
        const int stopped = fired;
        host::time::sleep_ns(20'000'000);
        require(stopped >= 4 && fired == stopped, "a cancelled periodic timer stops");
    }
    // The clocks differ only by the time the machine has slept, zero on a machine
    // that never slept: read the unbiased one first, then the continuous one.
    const auto unbiased = host::time::monotonic_ns();
    const auto continuous = host::time::continuous_ns();
    require(continuous >= unbiased, "continuous time counts at least the unbiased time");
    const auto tick = host::time::tick_ms();
    host::time::sleep_ns(20'000'000);
    require(static_cast<std::uint32_t>(host::time::tick_ms() - tick) >= 10, "tick_ms advances");
    require(host::time::process_cpu_ns() && host::time::thread_cpu_ns(), "CPU-time clocks");
#if defined(ALCHEMY_HOST_WIN32)
    process_cpu_accounting();
#endif

    // process
    require(host::process::current_thread_id() != 0, "a thread id");
    const auto usage = host::process::usage();
    require(usage && usage->resident > 0 && usage->virtual_size > 0, "this process's usage");
    // Priority classes as nice values, and the calling thread's background mode.
    require(host::process::set_priority(5) && *host::process::priority() == 5, "set_priority and priority");
    // Raising it again needs privilege on POSIX hosts (as on Darwin): an unprivileged process may be refused.
    const auto restored = host::process::set_priority(0);
    require((restored && *host::process::priority() == 0) ||
                restored.error() == host::Error::access_denied || restored.error() == host::Error::permission,
            "set_priority back to 0");
    require(host::process::set_background(false, true) && host::process::set_background(false, true),
            "set_background on the calling thread");
    const auto foreground = host::process::set_background(false, false);   // may need privilege on POSIX hosts
    require(foreground || foreground.error() == host::Error::access_denied || foreground.error() == host::Error::permission,
            "set_background back to the foreground");
    const auto processes = host::process::list();
    bool listed = false;
    if (processes) for (const auto& entry : *processes) listed = listed || entry.pid == host::process::current_pid();
    require(listed, "the process list has this process");
    const auto block = host::process::environment_block();
    bool has_path = false;
    for (const auto& entry : block) has_path = has_path || entry.find('=') != std::string::npos;
    require(!block.empty() && has_path, "the environment block");
    const auto image = host::process::image_path(host::process::current_pid());
    require(image && image->find("alchemy_host_tests") != std::string::npos, "image_path of this process");
    require(host::process::image_path(0xfffffff0U).error() != host::Error::none, "image_path of no process");
    require(*host::process::is_running(host::process::current_pid()) && !host::process::is_running(0xfffffff0U), "is_running");
    const auto started = host::process::start_time();
    require(started && *started > 1'600'000'000'000'000'000ULL && *host::process::start_time(host::process::current_pid()) == *started &&
                host::process::start_time(0xfffffff0U).error() != host::Error::none,
        "start_time");
    const auto identity = host::process::start_id();
    require(identity && *host::process::start_id(host::process::current_pid()) == *identity &&
                host::process::start_id(0xfffffff0U).error() != host::Error::none, "start_id");
    spawn_piped(*image);
    spawn_general(*image);
    if (host::backend() == "linux") {
        // Isolate closing 0..2 from the test driver's streams. Reuse the
        // full section and pipe checks with those slots available to dup.
        host::process::Spawn options;
        options.program = *image;
        options.arguments = {"--closed-stdio"};
        const auto child = host::process::spawn(options);
        require(static_cast<bool>(child), "start closed-stdio test");
        host::OwnedHandle process(child->process), thread(child->thread);
        const auto ended = host::sync::wait_any(std::array{process.get()}, 30'000'000'000ULL);
        if (!ended) static_cast<void>(host::process::terminate(process.get(), 42));
        require(ended && host::process::exit_code(process.get()).value_or(1) == 0,
                "inheritance and pipe remapping with closed host standard descriptors");
    }
    exit_codes(*image);
    const auto pipe = host::files::create_pipe();
    require(static_cast<bool>(pipe), "a pipe for duplicate_into");
    host::OwnedHandle pipe_read(pipe->read), pipe_write(pipe->write);
    require(host::files::kind(pipe_read.get()) == host::files::Kind::pipe, "files::kind of a pipe");
    const auto copy = host::process::duplicate_into(pipe_write.get(), 0);
    require(copy && *copy != 0, "duplicate_into this process");
    host::OwnedHandle copied(host::Handle{static_cast<std::uintptr_t>(*copy)});
    require(*host::files::write(copied.get(), std::as_bytes(std::span("p", 1))) == 1 && *host::files::pipe_available(pipe_read.get()) == 1,
        "the duplicate writes the same pipe");
    const auto before_sleep = host::time::monotonic_ns();
    host::time::sleep_ns(1'000'000);
    require(host::time::monotonic_ns() - before_sleep >= 900'000, "sleep_ns sleeps at least about its duration");
    const auto thread = host::process::thread_usage();
    require(thread && thread->user_ns + thread->system_ns <= *host::time::process_cpu_ns(), "the thread's CPU time is within the process's");
    {
        const auto before = host::process::memory_usage();
        std::vector<char> block(8 << 20, 1);   // 8 MiB from malloc
        // A volatile access keeps the compiler from eliding the allocation (Clang does).
        static_cast<void>(*static_cast<volatile char*>(block.data() + block.size() - 1));
        const auto after = host::process::memory_usage();
        require(before && after && after->heap_committed_bytes >= before->heap_committed_bytes &&
                    after->private_bytes >= after->heap_committed_bytes && after->private_bytes > before->private_bytes + (6 << 20),
                "memory_usage counts private bytes and the heap (private " +
                    std::to_string(before ? before->private_bytes : 0) + " -> " + std::to_string(after ? after->private_bytes : 0) +
                    ", heap " + std::to_string(before ? before->heap_committed_bytes : 0) + " -> " +
                    std::to_string(after ? after->heap_committed_bytes : 0) + ")");
        static_cast<void>(block);
    }

    // environment
    require(host::process::set_environment("ALCHEMY_HOST_TEST_VALUE", "set") &&
                host::process::environment("ALCHEMY_HOST_TEST_VALUE") == std::optional<std::string>("set") &&
                host::process::set_environment("ALCHEMY_HOST_TEST_VALUE", std::nullopt) &&
                !host::process::environment("ALCHEMY_HOST_TEST_VALUE"),
        "set_environment");

    // ipc channels
    channels();

    // sync
    auto event = host::sync::create_event(true, false);
    require(static_cast<bool>(event), "create_event");
    host::OwnedHandle owned(*event);
    const std::array handles{owned.get()};
    require(host::sync::wait_any(handles, 1'000'000).error() == host::Error::timed_out, "an unset event times out");
    require(static_cast<bool>(host::sync::set_event(owned.get())), "set_event");
    const auto woken = host::sync::wait_any(handles, std::nullopt);
    require(woken && *woken == 0, "a set event wakes the wait");

    // one-shot watches
    {
        auto signalled = host::sync::create_event(true, false);
        require(static_cast<bool>(signalled), "an event to watch");
        host::OwnedHandle object(*signalled);
        auto done = host::sync::create_event(true, false);
        host::OwnedHandle finished(*done);
        auto finished_handle = finished.get();
        const auto watch = host::sync::watch_once(object.get(), [](void* context) {
            static_cast<void>(host::sync::set_event(*static_cast<host::Handle*>(context)));
        }, &finished_handle);
        require(static_cast<bool>(watch), "watch_once");
        require(static_cast<bool>(host::sync::set_event(object.get())), "signal the watched object");
        const std::array waits{finished.get()};
        require(static_cast<bool>(host::sync::wait_any(waits, 5'000'000'000ULL)), "the watch fired");
        host::sync::unwatch(*watch, true);
        const auto self = host::process::open(host::process::current_pid());
        require(self && host::sync::wait_any(std::array{*self}, 0).error() == host::Error::timed_out, "process::open: a running process is unsignalled");
        host::close(*self);
    }

    // named objects: a second create opens the same object
    const auto prefix = "alchemy.host-test." + std::to_string(host::process::current_pid());
    auto mutex = host::sync::create_mutex(prefix + ".mutex");
    require(static_cast<bool>(mutex), "create_mutex");
    host::OwnedHandle owned_mutex(*mutex);
    const std::array mutexes{owned_mutex.get()};
    require(host::sync::wait_any(mutexes, std::nullopt) && host::sync::unlock_mutex(owned_mutex.get()), "lock and unlock a mutex");
    require(host::sync::unlock_mutex(owned_mutex.get()).error() != host::Error::none, "unlocking an unowned mutex fails");
    // Keep an independent handle open across the owner's exit. A replacement
    // lock created only when the last handle closes would strand this waiter.
    {
        host::process::Spawn options;
        options.program = *image;
        options.arguments = {"--abandon-mutex", prefix + ".mutex"};
        const auto abandoned = host::process::spawn(options);
        require(abandoned && abandoned->process, "spawn a named mutex owner");
        host::OwnedHandle owner(abandoned->process), owner_thread(abandoned->thread);
        require(host::sync::wait_any(std::array{owner.get()}, 10'000'000'000ULL) &&
                host::process::exit_code(owner.get()).value_or(1) == 0, "child acquired the named mutex");
        require(static_cast<bool>(host::sync::wait_any(mutexes, 2'000'000'000ULL)), "recover a mutex after process exit");
        const auto alias = host::sync::create_mutex(prefix + ".mutex");
        require(static_cast<bool>(alias), "reopen a recovered mutex");
        host::OwnedHandle second(*alias);
        const std::array aliases{second.get()};
        require(host::sync::wait_any(aliases, 0) && host::sync::unlock_mutex(second.get()), "recursive wait through a second handle");
        bool excluded = false;
        std::thread waiter([&] {
            excluded = host::sync::wait_any(aliases, 0).error() == host::Error::timed_out &&
                       host::sync::unlock_mutex(second.get()).error() != host::Error::none;
        });
        waiter.join();
        require(excluded && host::sync::unlock_mutex(owned_mutex.get()), "only the mutex owner may unlock");
        bool acquired = false;
        std::thread exiting([&] { acquired = static_cast<bool>(host::sync::wait_any(aliases, 0)); });
        exiting.join();
        require(acquired && host::sync::wait_any(mutexes, 2'000'000'000ULL) &&
                host::sync::unlock_mutex(owned_mutex.get()), "recover a mutex after thread exit");
        const auto signalled = host::sync::create_event(false, true);
        require(static_cast<bool>(signalled), "create an event for a mixed wait");
        host::OwnedHandle event_for_wait(*signalled);
        const std::array mixed{event_for_wait.get(), owned_mutex.get()};
        require(host::sync::wait_any(mixed, 0).value_or(99) == 0 &&
                host::sync::wait_any(mixed, 0).value_or(99) == 1 &&
                host::sync::unlock_mutex(owned_mutex.get()), "a mixed wait honors handle order and consumes one signal");
    }
    {
        std::array<host::OwnedHandle, 4> opened;
        std::array<std::thread, 4> creators;
        for (std::size_t i = 0; i < creators.size(); ++i) {
            creators[i] = std::thread([&, i] {
                const auto created = host::sync::create_semaphore(prefix + ".race", 1, 2);
                if (created) opened[i].reset(*created);
            });
        }
        for (auto& creator : creators) creator.join();
        for (const auto& entry : opened) require(static_cast<bool>(entry.get()), "concurrent named semaphore open");
        require(static_cast<bool>(host::sync::wait_any(std::array{opened.front().get()}, 0)), "first semaphore count");
        for (const auto& entry : opened)
            require(host::sync::wait_any(std::array{entry.get()}, 0).error() == host::Error::timed_out,
                    "concurrent creation must publish only one initial count");
    }
    require(host::sync::open_semaphore(prefix + ".race").error() == host::Error::not_found,
            "last close removes the named semaphore");
    auto semaphore = host::sync::create_semaphore(prefix + ".semaphore", 1, 2);
    auto same = host::sync::create_semaphore(prefix + ".semaphore", 0, 2);
    require(semaphore && same, "create_semaphore");
    host::OwnedHandle owned_semaphore(*semaphore), owned_same(*same);
    const std::array semaphores{owned_same.get()};
    require(static_cast<bool>(host::sync::wait_any(semaphores, 0)), "the named semaphore has its creator's count");
    require(host::sync::wait_any(semaphores, 0).error() == host::Error::timed_out, "an empty semaphore times out");
    require(static_cast<bool>(host::sync::release_semaphore(owned_semaphore.get(), 2)), "release_semaphore");
    require(host::sync::release_semaphore(owned_semaphore.get(), 1).error() != host::Error::none, "a release past the maximum fails");
    require(host::sync::create_semaphore(prefix + ".semaphore", 0, 2, true).error() == host::Error::exists, "an exclusive semaphore exists");
    require(host::sync::open_semaphore(prefix + ".missing").error() == host::Error::not_found, "open_semaphore of no semaphore");
    const auto reopened = host::sync::open_semaphore(prefix + ".semaphore");
    require(static_cast<bool>(reopened), "open_semaphore");
    host::close(*reopened);
    require(host::sync::wait_any(semaphores, 0) && host::sync::wait_any(semaphores, 0), "released counts");
    auto named = host::sections::open_named(prefix + ".section", 4096);
    auto again = host::sections::open_named(prefix + ".section", 4096);
    require(named && named->created && again && !again->created, "open_named creates once");
    host::OwnedHandle owned_named(named->handle), owned_again(again->handle);
    auto existing = host::sections::open_existing(prefix + ".section", false);
    require(static_cast<bool>(existing), "open_existing");
    host::OwnedHandle owned_existing(*existing);
    require(host::sections::open_existing(prefix + ".missing", false).error() == host::Error::not_found, "a missing section is not_found");
    const auto writer = host::sections::map(owned_named.get(), 0, 4096, true);
    const auto reader = host::sections::map(owned_existing.get(), 0, 4096, false);
    require(writer && reader, "map named views");
    *reinterpret_cast<volatile std::uint32_t*>(*writer) = 0x51ab;
    require(*reinterpret_cast<const volatile std::uint32_t*>(*reader) == 0x51ab, "views of a named section share memory");
    require(host::sections::unmap(*writer) && host::sections::unmap(*reader), "unmap named views");
    // Darwin PTY numbers are allocated by trying the first unused section
    // name. A duplicate must keep the number busy, then the last close must
    // release it and its old contents, including after a read-only reopen.
    {
        const auto duplicate = host::duplicate(owned_named.get());
        require(static_cast<bool>(duplicate), "duplicate named section");
        host::OwnedHandle alias(*duplicate);
        owned_named.reset();
        owned_again.reset();
        owned_existing.reset();
        const auto held = host::sections::open_named(prefix + ".section", 4096);
        require(held && !held->created && host::sections::same(alias.get(), held->handle), "duplicate keeps section alive");
        host::close(held->handle);
        const auto readonly = host::sections::duplicate_into(alias.get(), host::process::current_pid(), false);
        require(readonly && *readonly, "reopen named section read-only");
        host::OwnedHandle read_only(host::Handle{*readonly});
        alias.reset();
        const auto reopened_section = host::sections::open_existing(prefix + ".section", false);
        require(reopened_section && host::sections::same(*reopened_section, read_only.get()), "read-only handle holds name");
        host::close(*reopened_section);
    }
    require(host::sections::open_existing(prefix + ".section", false).error() == host::Error::not_found,
            "last close retires named section");
    const auto fresh_section = host::sections::open_named(prefix + ".section", 4096);
    require(fresh_section && fresh_section->created, "reuse released section name");
    host::OwnedHandle fresh_handle(fresh_section->handle);
    const auto fresh_view = host::sections::map(fresh_handle.get(), 0, 4096, false);
    require(fresh_view && *reinterpret_cast<const volatile std::uint32_t*>(*fresh_view) == 0,
            "new section inherited contents from a previous owner");
    require(static_cast<bool>(host::sections::unmap(*fresh_view)), "unmap reused section");

    // files
    const auto path = (std::filesystem::temp_directory_path() / ("alchemy-host-test-" + std::to_string(host::process::current_pid()))).string();
    {
        auto file = host::files::open(path, host::files::Access::read_write, host::files::Create::create_or_truncate);
        require(static_cast<bool>(file), "open for writing");
        host::OwnedHandle handle(*file);
        const char text[] = "host layer";
        const auto written = host::files::write_at(handle.get(), std::as_bytes(std::span(text, 10)), 3);
        require(written && *written == 10, "write_at");
        require(*host::files::size(handle.get()) == 13, "size after a positional write");
        std::array<std::byte, 16> buffer{};
        const auto read = host::files::read_at(handle.get(), buffer, 3);
        require(read && *read == 10 && std::memcmp(buffer.data(), text, 10) == 0, "read_at");
        const auto end = host::files::read_at(handle.get(), buffer, 13);
        require(end && *end == 0, "read_at end of file reads 0 bytes");
    }
    const auto attributes = host::files::attributes(path);
    require(attributes && !attributes->directory && !attributes->symlink, "attributes of a file");
    const auto times = host::files::times(path);
    const auto now = host::time::realtime_ns();
    require(times && times->modified_ns > now - 600'000'000'000LL && times->modified_ns <= now + 1'000'000'000LL &&
                times->created_ns <= times->modified_ns + 1'000'000'000LL,
        "times of a new file");
    std::filesystem::remove(path);
    require(host::files::open(path, host::files::Access::read, host::files::Create::open_existing).error() == host::Error::not_found,
        "a missing file is not_found");
    require(host::files::attributes(path).error() == host::Error::not_found &&
                host::files::attributes(path + "/below").error() == host::Error::not_found,
        "attributes of a missing path are not_found");
    const auto temporary_directory = std::filesystem::temp_directory_path().string();
    require(host::files::attributes(temporary_directory) && host::files::attributes(temporary_directory)->directory, "attributes of a directory");

    // volumes and temporary files
    const auto volume = host::files::volume(temporary_directory);
    require(volume && !volume->root.empty() && !volume->filesystem.empty() && volume->total >= volume->free && volume->total > 0 &&
                volume->block_size > 0,
        "the volume of the temporary directory");
    const auto roots = host::files::volume_roots();
    const auto folded = [](std::string text) {
        for (auto& c : text) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
        return text;
    };
    bool rooted = false;
    if (roots) for (const auto& root : *roots) rooted = rooted || folded(root) == folded(volume->root);
    require(rooted, "volume_roots lists that volume");
    bool system = false;
    if (roots) for (const auto& root : *roots) if (const auto item = host::files::volume(root)) system = system || item->system;
    require(system, "one volume holds the host OS");
    require(host::files::times(volume->root) && host::files::times(volume->root)->modified_ns > 0, "times of a volume root");
    const auto temporary = host::files::create_temporary("alchemy");
    require(temporary && std::filesystem::is_regular_file(*temporary) && std::filesystem::file_size(*temporary) == 0, "create_temporary");
    const auto second = host::files::create_temporary("alchemy");
    require(second && *second != *temporary, "temporary names are unique");

    // replace, metadata handles, final paths and directory watches
    {
        auto file = host::files::open(*temporary, host::files::Access::write, host::files::Create::open_existing);
        require(file && host::files::write_at(*file, std::as_bytes(std::span("new", 3)), 0), "write the replacement");
        host::close(*file);
    }
    require(static_cast<bool>(host::files::replace(*temporary, *second)), "replace");
    require(!std::filesystem::exists(*temporary) && std::filesystem::file_size(*second) == 3, "replace moved the file over the target");
    const auto metadata = host::files::open_metadata(*second);
    require(static_cast<bool>(metadata), "open_metadata");
    host::OwnedHandle owned_metadata(*metadata);
    const auto before = host::files::info(owned_metadata.get());
    require(before && before->size == 3 && before->links == 1 && !before->directory && !before->delete_pending, "info");
    const auto renamed = *second + ".renamed";
    std::filesystem::rename(*second, renamed);
    const auto moved = host::files::final_path(owned_metadata.get());
    require(moved && moved->ends_with(std::filesystem::path(renamed).filename().string()), "final_path follows a rename");
    const auto directory = host::files::open_metadata(temporary_directory);
    require(directory && host::files::info(*directory)->directory, "open_metadata of a directory");
    host::close(*directory);
    const auto folder = std::filesystem::temp_directory_path() / ("alchemy-watch-" + std::to_string(host::process::current_pid()));
    std::filesystem::create_directory(folder);
    const auto watch = host::files::watch_directory(folder.string());
    require(watch && !*host::files::directory_changed(*watch), "a new directory watch has no change");
    std::filesystem::create_directory(folder / "entry");
    bool changed = false;
    for (int attempt = 0; attempt < 100 && !changed; ++attempt) {
        changed = *host::files::directory_changed(*watch);
        if (!changed) host::time::sleep_ns(10'000'000);
    }
    require(changed, "the watch reports a new entry");
    host::files::close_watch(*watch);
    {
        // A tree watch reports changes below the directory with their relative paths.
        auto tree = host::files::watch_tree(folder.string());
        require(static_cast<bool>(tree), "watch_tree");
        bool overflow{};
        require((*tree)->read(0, overflow) && !overflow, "a new tree watch has nothing to read");
        std::ofstream(folder / "entry" / "file.txt") << "x";
        std::filesystem::rename(folder / "entry" / "file.txt", folder / "entry" / "moved.txt");
        bool created{}, renamed_from{}, renamed_to{};
        for (int attempt = 0; attempt < 100 && !(created && renamed_from && renamed_to); ++attempt) {
            const auto changes = (*tree)->read(50, overflow);
            require(static_cast<bool>(changes), "tree watch read");
            for (const auto& change : *changes) {
                created |= change.kind == host::files::TreeChange::Kind::created && change.path == "entry/file.txt";
                renamed_from |= change.kind == host::files::TreeChange::Kind::renamed_from && change.path == "entry/file.txt";
                renamed_to |= change.kind == host::files::TreeChange::Kind::renamed_to && change.path == "entry/moved.txt";
            }
        }
        require(created && renamed_from && renamed_to, "the tree watch reports a nested create and rename");
        (*tree)->cancel();
        require((*tree)->read(1000, overflow).error() == host::Error::interrupted, "a cancelled tree watch read is interrupted");
    }
    {
        // rename with replace succeeds while the replaced file is open elsewhere (POSIX semantics).
        const auto target = folder / "target.txt", source = folder / "source.txt";
        std::ofstream(target) << "old";
        std::ofstream(source) << "new";
        auto held = host::files::open(target.string(), host::files::Access::read, host::files::Create::open_existing, 0);
        require(static_cast<bool>(held), "open the file to be replaced");
        require(static_cast<bool>(host::files::rename(source.string(), target.string(), true)), "rename over an open file");
        host::close(*held);
        std::ifstream check(target);
        std::string text;
        check >> text;
        require(text == "new" && !std::filesystem::exists(source), "the renamed file replaced the open one");
    }
    std::filesystem::remove_all(folder);
    std::filesystem::remove(renamed);

    // the descriptor-table calls: positions, sizes, metadata, locks, pipes, the null device
    file_table(temporary_directory);

    // sections and vm
    auto section = host::sections::create_section(1 << 16);
    require(static_cast<bool>(section), "create_section");
    host::OwnedHandle owned_section(*section);
    const auto view = host::sections::map(owned_section.get(), 0, 1 << 16, true);
    require(static_cast<bool>(view), "map");
    std::memset(reinterpret_cast<void*>(*view), 0x5a, 16);
    const auto region = host::vm::query(*view);
    require(region && region->committed && host::vm::has(region->protection, host::vm::Protection::write), "vm::query of a view");
    require(static_cast<bool>(host::sections::unmap(*view)), "unmap");
    {
        const auto copy = host::duplicate(owned_section.get());
        require(copy && host::sections::same(owned_section.get(), *copy), "sections::same of a duplicate");
        auto other = host::sections::create_section(1 << 16);
        require(other && !host::sections::same(owned_section.get(), *other), "sections::same of another section");
        host::close(*copy);
        host::close(*other);
        const auto remote = host::sections::duplicate_into(owned_section.get(), host::process::current_pid(), false);
        require(remote && *remote != 0, "sections::duplicate_into");
        host::OwnedHandle read_only(host::Handle{static_cast<std::uintptr_t>(*remote)});
        require(host::sections::map(read_only.get(), 0, 4096, true).error() != host::Error::none &&
                    static_cast<bool>(host::sections::map(read_only.get(), 0, 4096, false)),
            "a read-only duplicate maps read-only only");
    }
    require(host::vm::page_info().page_size >= 4096, "page size");
    std::array<std::byte, 4096> locked{};
    const auto locked_at = reinterpret_cast<std::uintptr_t>(locked.data());
    require(host::vm::lock(locked_at, locked.size()) && host::vm::unlock(locked_at, locked.size()), "vm lock and unlock");
    require(static_cast<bool>(host::vm::unlock(locked_at, locked.size())), "unlocking pages that are not locked succeeds");

    // crypto, system, net, process
    std::array<std::byte, 32> random{};
    require(static_cast<bool>(host::crypto::random(random)), "random");
    require(host::system::memory()->physical > 0, "physical memory");
    require(static_cast<bool>(host::system::memory_pressure()), "memory_pressure");
    const auto total = host::system::cpu_times();
    const auto processors = host::system::processor_times();
    require(total && total->user_ns + total->system_ns + total->idle_ns > 0, "system CPU times");
    require(processors && !processors->empty(), "per-processor CPU times");
    const auto first_load = host::system::load_average(), second_load = host::system::load_average();
    // The Windows backend derives its load from CPU busy time, so it stays
    // within the processor count. A Unix load average counts runnable threads
    // and passes it under a parallel build: there it need only be finite.
    const bool bounded = host::backend() == "win32";
    const auto load_in_range = [&](const auto& load) {
        return load && std::ranges::all_of(*load, [&](double value) {
                   return value >= 0 && value < 1e9 && (!bounded || value <= static_cast<double>(processors->size()) + 0.01);
               });
    };
    require(load_in_range(first_load) && load_in_range(second_load), "load averages within the processor count");
    const auto uuid = host::system::machine_uuid();
    require(uuid && *uuid != std::array<std::uint8_t, 16>{} && *host::system::machine_uuid() == *uuid, "a stable machine uuid");
    require(static_cast<bool>(host::net::initialize()), "net::initialize");
    const auto interfaces = host::net::interfaces();
    bool loopback = false;
    if (interfaces)
        for (const auto& item : *interfaces)
            for (const auto& assigned : item.addresses)
                loopback = loopback || (item.kind == host::net::InterfaceKind::loopback && host::net::is_loopback(assigned.address) &&
                                        item.index != 0);
    require(loopback, "interfaces lists the loopback interface with a loopback address");
    const auto to_loopback = host::net::best_interface(host::net::Address::ipv4({127, 0, 0, 1}));
    require(to_loopback && *to_loopback != 0, "the best interface for a loopback destination");
    const auto dns = host::net::dns_configuration();
    require(static_cast<bool>(dns), "the DNS configuration");
    for (const auto& server : dns->servers)
        require(server.port == 53 && (server.family == host::net::Family::ipv4 || server.family == host::net::Family::ipv6), "DNS servers use port 53");
    if (interfaces)
        for (const auto& item : *interfaces)
            if (item.up && item.kind != host::net::InterfaceKind::loopback)
                require(static_cast<bool>(host::net::dns_configuration(item.index)), "the DNS configuration of one interface");
    sockets();
    require(host::process::current_pid() != 0, "pid");
    require(!host::process::environment("ALCHEMY_HOST_TEST_SURELY_UNSET").has_value(), "unset environment variable");

    // ALCHEMY_HOST_TEST_SKIP_AREAS=locale,icu,... leaves those areas out (also
    // http, crypto, certificate, dns_sd and power), so a
    // backend in progress can test the areas it has written.
    const auto skipped = host::process::environment("ALCHEMY_HOST_TEST_SKIP_AREAS").value_or(std::string());
    const auto run_area = [&](std::string_view name, void (*area)()) {
        std::size_t start = 0;
        while (start <= skipped.size()) {
            const auto end = std::min(skipped.find(',', start), skipped.size());
            if (std::string_view(skipped).substr(start, end - start) == name) {
                std::cout << "skipped area " << name << '\n';
                return;
            }
            start = end + 1;
        }
        area();
    };
    run_area("locale", locale_area);
    run_area("icu", icu_area);
    run_area("http", http_area);
    run_area("crypto", crypto_area);
    run_area("certificate", certificate_area);
    run_area("dns_sd", dns_sd_area);

    // system names
    require(host::system::host_name() && !host::system::host_name()->empty() && host::system::host_name(false), "host names");
    require(host::system::user_name() && !host::system::user_name()->empty(), "user name");
    run_area("power", power_area);
    run_area("desktop", desktop_area);
    run_area("input", input_area);
}

void desktop_area() {
    const auto tmp = host::system::known_directory(host::system::Directory::temporary);
    require(static_cast<bool>(tmp), "desktop: temporary directory");
    const auto dir = std::filesystem::path(std::u8string(tmp->begin(), tmp->end())) /
                     ("alchemy-desktop-test-" + std::to_string(host::process::current_pid()));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
    const auto saved = host::process::environment("ALCHEMY_DESKTOP_DIR");
    const auto dir_u8 = dir.u8string();
    require(static_cast<bool>(host::process::set_environment(
        "ALCHEMY_DESKTOP_DIR", std::string_view(reinterpret_cast<const char*>(dir_u8.data()), dir_u8.size()))),
        "desktop: set ALCHEMY_DESKTOP_DIR");
    struct Cleanup {
        std::filesystem::path dir;
        std::optional<std::string> saved;
        ~Cleanup() {
            static_cast<void>(host::process::set_environment("ALCHEMY_DESKTOP_DIR", saved));
            std::error_code e;
            std::filesystem::remove_all(dir, e);
        }
    } cleanup{dir, saved};

    const auto self = host::process::image_path(host::process::current_pid());
    require(static_cast<bool>(self) && !self->empty(), "desktop: image_path");
    host::desktop::Shortcut sc;
    sc.id = "Alchemy Test App";
    sc.name = "Alchemy Test App";
    sc.executable = *self;
    sc.arguments = {"run", "--root", "C:/Some Path/root", "Demo.app"};
    sc.comment = "Test launcher";
    const auto created = host::desktop::create_shortcut(sc);
    require(static_cast<bool>(created) && !created->empty(), "desktop: create_shortcut");
    const auto created_path = std::filesystem::path(std::u8string(created->begin(), created->end()));
    require(std::filesystem::is_regular_file(created_path), "desktop: shortcut file exists");
    require(static_cast<bool>(host::desktop::remove_shortcut(*created)), "desktop: remove_shortcut");
    require(!std::filesystem::exists(created_path), "desktop: shortcut file removed");
    require(static_cast<bool>(host::desktop::remove_shortcut(*created)), "desktop: remove_shortcut is idempotent");
}

void input_area() {
    namespace input = host::input;
    // Real backend poll must succeed cleanly even when zero controllers are plugged in.
    const auto live = input::poll_gamepads();
    require(static_cast<bool>(live), "input: live poll_gamepads");

    // ALCHEMY_GAMEPADS=none returns empty list and rejects rumble.
    {
        const auto saved = host::process::environment("ALCHEMY_GAMEPADS");
        require(static_cast<bool>(host::process::set_environment("ALCHEMY_GAMEPADS", "none")), "input: set env");
        struct RestoreEnv {
            std::optional<std::string> saved;
            ~RestoreEnv() { static_cast<void>(host::process::set_environment("ALCHEMY_GAMEPADS", saved)); }
        } restore{saved};
        const auto disabled = input::poll_gamepads();
        require(disabled && disabled->empty(), "input: ALCHEMY_GAMEPADS=none yields empty list");
        require(input::set_rumble(999, 0.5f, 0.5f).error() == host::Error::not_found, "input: rumble disabled returns not_found");
    }

    // Deterministic virtual gamepad seam: connect, state update + clamping, rumble observer, disconnect.
    {
        input::ScopedVirtualInput virtual_guard;
        const auto empty = input::poll_gamepads();
        require(empty && empty->empty(), "input: virtual starts empty");

        input::GamepadInfo info;
        info.name = "Test Gamepad";
        info.has_rumble = true;
        info.has_battery = true;
        input::GamepadState init;
        init.buttons = input::button_a;
        init.left_x = 0.25f;
        init.left_y = -0.5f;
        init.battery_state = input::BatteryState::discharging;
        init.battery_level = 0.8f;
        const auto id1 = input::add_virtual_gamepad(info, init);
        require(id1 != 0, "input: virtual id non-zero");

        input::GamepadInfo no_rumble;
        no_rumble.name = "No Rumble Pad";
        no_rumble.has_rumble = false;
        const auto id2 = input::add_virtual_gamepad(no_rumble);
        require(id2 != 0 && id2 != id1, "input: distinct virtual ids");

        const auto polled = input::poll_gamepads();
        require(polled && polled->size() == 2, "input: polled 2 virtual gamepads");
        require((*polled)[0].info.id == id1 && (*polled)[0].state.buttons == input::button_a &&
                (*polled)[0].state.left_x == 0.25f && (*polled)[0].state.left_y == -0.5f,
                "input: initial state mismatch");

        input::GamepadState updated = init;
        updated.buttons = input::button_b | input::button_dpad_up;
        updated.left_x = 2.5f;   // clamped to 1.0
        updated.left_y = -3.0f;  // clamped to -1.0
        updated.right_trigger = 1.5f; // clamped to 1.0
        updated.packet_number = 0; // auto-bump
        require(input::update_virtual_gamepad(id1, updated), "input: update virtual gamepad");
        const auto polled2 = input::poll_gamepads();
        require(polled2 && (*polled2)[0].state.buttons == (input::button_b | input::button_dpad_up) &&
                (*polled2)[0].state.left_x == 1.0f && (*polled2)[0].state.left_y == -1.0f &&
                (*polled2)[0].state.right_trigger == 1.0f &&
                (*polled2)[0].state.packet_number > (*polled)[0].state.packet_number,
                "input: clamped updated state mismatch");

        std::optional<input::RumbleCommand> observed;
        input::set_virtual_rumble_observer([&](const input::RumbleCommand& cmd) { observed = cmd; });
        require(static_cast<bool>(input::set_rumble(id1, 1.5f, -0.2f, 250)), "input: set_rumble succeeds");
        require(observed && observed->id == id1 && observed->low_frequency == 1.0f &&
                observed->high_frequency == 0.0f && observed->duration_ms == 250,
                "input: rumble observer clamped values");
        const auto last = input::last_virtual_rumble(id1);
        require(last && last->low_frequency == 1.0f && last->high_frequency == 0.0f, "input: last_virtual_rumble");
        require(input::set_rumble(id2, 0.5f, 0.5f).error() == host::Error::unsupported,
                "input: non-rumble gamepad returns unsupported");
        require(input::set_rumble(999999, 0.5f, 0.5f).error() == host::Error::not_found,
                "input: unknown gamepad returns not_found");

        require(input::remove_virtual_gamepad(id1), "input: remove virtual gamepad");
        const auto after_remove = input::poll_gamepads();
        require(after_remove && after_remove->size() == 1 && (*after_remove)[0].info.id == id2,
                "input: removed gamepad absent");
    }
}

// Power requests and the power source (a container without a session
// manager has neither: ALCHEMY_HOST_TEST_SKIP_AREAS=power).
void power_area() {
    {
        // Known directories: home and temporary exist; data and cache are Alchemy's own (not created).
        namespace sys = host::system;
        const auto as_path = [](const std::string& text) { return std::filesystem::path(std::u8string(text.begin(), text.end())); };
        const auto home = sys::known_directory(sys::Directory::home), temporary = sys::known_directory(sys::Directory::temporary);
        const auto data = sys::known_directory(sys::Directory::data), cache = sys::known_directory(sys::Directory::cache);
        require(home && std::filesystem::is_directory(as_path(*home)), "known directory: home");
        require(temporary && std::filesystem::is_directory(as_path(*temporary)), "known directory: temporary");
        require(data && as_path(*data).is_absolute() && cache && as_path(*cache).is_absolute(), "known directories: data and cache");
#if defined(ALCHEMY_HOST_WIN32)
        const auto local = host::process::environment("LOCALAPPDATA");
        require(local && as_path(*data) == as_path(*local) / "Alchemy" && *cache == *data, "known directories: %LOCALAPPDATA%\\Alchemy");
        require(*home == host::process::environment("USERPROFILE").value_or(""), "known directory: home is %USERPROFILE%");
#elif defined(ALCHEMY_HOST_LINUX)
        // XDG: absolute values are used, relative ones ignored (the fallback under the home directory).
        const auto saved_data = host::process::environment("XDG_DATA_HOME"), saved_cache = host::process::environment("XDG_CACHE_HOME");
        require(host::process::set_environment("XDG_DATA_HOME", "/tmp/alchemy-xdg-data/") &&
                    host::process::set_environment("XDG_CACHE_HOME", "relative/cache"),
                "set XDG variables");
        const auto xdg_data = sys::known_directory(sys::Directory::data), xdg_cache = sys::known_directory(sys::Directory::cache);
        require(xdg_data && *xdg_data == "/tmp/alchemy-xdg-data/alchemy", "known directory: $XDG_DATA_HOME/alchemy");
        require(xdg_cache && *xdg_cache == *home + "/.cache/alchemy", "known directory: a relative XDG_CACHE_HOME is ignored");
        (void)host::process::set_environment("XDG_DATA_HOME", saved_data);
        (void)host::process::set_environment("XDG_CACHE_HOME", saved_cache);
#endif
    }
    {
        auto awake = host::system::PowerRequest::create("Alchemy host test", true, false);
        require(static_cast<bool>(awake), "power request");
        auto moved = std::move(*awake);
        moved.release();
        moved.release();
    }
    const auto power = host::system::power_status();
    require(power && (!power->percent || *power->percent <= 100), "power status");
    require(host::system::watch_power_source([] {}) && host::system::watch_power_source([] {}).error() == host::Error::already,
        "power-source changes are watched once per process");
    require(host::system::watch_sleep([](bool) {}) && host::system::watch_sleep([](bool) {}).error() == host::Error::already,
        "sleep transitions are watched once per process");
}

} // namespace

int main(int argc, char** argv) {
    if (argc > 2 && std::string_view(argv[1]) == "--exit-report") {
        if (!host::process::adopt_exit_channel(host::Handle{static_cast<std::uintptr_t>(std::stoull(argv[2]))})) return 1;
        argc -= 2;
        argv += 2;
    }
    if (argc > 1 && std::string_view(argv[1]) == "--pipe-child") return pipe_child(argc, argv);
    if (argc == 2 && std::string_view(argv[1]) == "--closed-stdio" && host::backend() == "linux") {
        using host::process::Standard;
        for (const auto stream : {Standard::input, Standard::output, Standard::error})
            host::close(host::process::standard_handle(stream));
        {
            const auto pipe = host::files::create_pipe();
            if (!pipe) return 2;
            host::OwnedHandle reader(pipe->read), writer(pipe->write);
            if (host::process::standard_handle(Standard::input) ||
                host::process::standard_handle(Standard::output)) return 3;
        }
        try {
            spawn_general(argv[0]);
            spawn_piped(argv[0]);
        } catch (const std::exception&) {
            return 1;
        }
        return 0;
    }
    if (argc > 2 && std::string_view(argv[1]) == "--section-child") return section_child(argv);
    if (argc > 3 && std::string_view(argv[1]) == "--named-section-child") return named_section_child(argv);
    if (argc > 2 && std::string_view(argv[1]) == "--abandon-mutex") {
        const auto mutex = host::sync::create_mutex(argv[2]);
        if (!mutex || !host::sync::wait_any(std::array{*mutex}, 2'000'000'000ULL)) return 1;
        host::process::terminate_self(0); // deliberately exit without releasing the mutex
    }
    if (argc > 2 && std::string_view(argv[1]) == "--exit-child") {
        const auto code = static_cast<std::uint32_t>(std::stoul(argv[2]));
        if (code == 0x41430009U) host::process::terminate_self(code);
        host::process::report_exit(code);
        return static_cast<int>(code);
    }
    try {
        result_type();
        addresses();
        if (host::backend() == "null") null_backend();
        else real_backend();
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
    std::cout << "host tests passed (" << host::backend() << ")\n";
    return 0;
}
