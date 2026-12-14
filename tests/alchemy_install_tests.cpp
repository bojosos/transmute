// alchemy install: Alchemy root layout, link recreation without privilege,
// manifest-backed path resolution and guest /Applications mapping.

#include "alchemy/alchemy_root.hpp"
#include "alchemy/app_profiles.hpp"
#include "alchemy/bundle.hpp"
#include "alchemy/darwin/compression/xar.hpp"
#include "alchemy/darwin/compression/zlib_codec.hpp"
#include "alchemy/darwin_services.hpp"
#include "alchemy/host/net.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/launcher_script.hpp"
#include "alchemy/path.hpp"
#include "alchemy/process.hpp"
#include "alchemy/runtime_libraries.hpp"
#include "alchemy/ui_server.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <Windows.h>
#endif

namespace {

constexpr std::string_view system_library = "/usr/lib/libSystem.B.dylib";

void require(bool value, std::string_view description) {
    if (!value) throw std::runtime_error(std::string(description));
}

void write(const std::filesystem::path& path, std::string_view text) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary);
    output << text;
}

std::string read(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    std::stringstream buffer;
    buffer << input.rdbuf();
    return buffer.str();
}

std::string generic(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

bool reparse(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT);
#else
    return std::filesystem::is_symlink(std::filesystem::symlink_status(path));
#endif
}

struct Scratch {
    std::filesystem::path base;
    Scratch() {
        base = std::filesystem::temp_directory_path() / ("alchemy-install-tests-" + std::to_string(
#ifdef _WIN32
            GetCurrentProcessId()
#else
            0
#endif
        ));
        std::filesystem::remove_all(base);
        std::filesystem::create_directories(base);
    }
    ~Scratch() {
        alchemy::clear_alchemy_root();
        std::error_code error;
        // Junctions are removed as links by remove_all; their targets live in the same tree.
        std::filesystem::remove_all(base, error);
    }
};

// A 7-Zip-style extraction: framework links are empty regular files.
std::filesystem::path make_extracted_app(const std::filesystem::path& base, std::string_view name = "Demo.app") {
    const auto app = base / "source" / std::filesystem::path(name);
    write(app / "Contents" / "Info.plist", "<plist><dict><key>CFBundleExecutable</key><string>Demo</string></dict></plist>");
    write(app / "Contents" / "MacOS" / "Demo", "main-binary");
    const auto framework = app / "Contents" / "Frameworks" / "Kit.framework";
    write(framework / "Versions" / "B" / "Kit", "kit-binary-v-b");
    write(framework / "Versions" / "B" / "Resources" / "Info.plist", "kit-info");
    write(framework / "Versions" / "B" / "Helper.app" / "Contents" / "MacOS" / "Helper", "helper-binary");
    write(framework / "Versions" / "Current", "");
    write(framework / "Kit", "");
    write(framework / "Resources", "");
    write(framework / "Helper.app", "");
    write(app / "Contents" / "Resources" / "empty.txt", "");  // a genuine empty file stays a file
    return app;
}

void inferred_install_and_resolution() {
    Scratch scratch;
    const auto app = make_extracted_app(scratch.base);
    const auto root = scratch.base / "root";
    std::ostringstream log;
    alchemy::InstallOptions options{app, root, std::nullopt, true, false, false};
    const auto result = alchemy::install_app(options, log);
    require(result.links.size() == 4, "expected four framework links");
    require(result.inferred.size() == 4, "all four links should be inferred");
    const auto installed = std::filesystem::canonical(root) / "Applications" / "Demo.app";
    const auto framework = installed / "Contents" / "Frameworks" / "Kit.framework";
    require(std::filesystem::is_regular_file(std::filesystem::canonical(root) / ".alchemy-root"), "root marker missing");
    require(read(framework / "Kit") == "kit-binary-v-b", "Kit.framework/Kit does not reach Versions/B/Kit");
    require(read(framework / "Versions" / "Current" / "Kit") == "kit-binary-v-b", "Versions/Current does not reach B");
    require(read(framework / "Resources" / "Info.plist") == "kit-info", "Resources link broken");
    require(read(framework / "Helper.app" / "Contents" / "MacOS" / "Helper") == "helper-binary", "Helper.app link broken");
    require(reparse(framework / "Versions" / "Current"), "directory link must be a junction or symlink");
    require(std::filesystem::is_regular_file(installed / "Contents" / "Resources" / "empty.txt") &&
            std::filesystem::file_size(installed / "Contents" / "Resources" / "empty.txt") == 0, "genuine empty file changed");
    for (const auto& link : result.links) {
        require(link.representation == "junction" || link.representation == "hardlink" || link.representation == "copy",
                "native symlinks were disabled");
    }
    require(log.str().find("4 inferred") != std::string::npos, "install log lacks inference count");

    // Manifest-backed resolution (the loader's and doctor's realpath).
    alchemy::configure_alchemy_root(root);
    require(alchemy::installed_link_count() == 4, "manifest not loaded");
    const auto real = alchemy::installed_real_path(framework / "Kit");
    require(generic(real) == generic(std::filesystem::canonical(framework / "Versions" / "B" / "Kit")),
            "Kit.framework/Kit must resolve to Versions/B/Kit, got " + generic(real));
    const auto via_current = alchemy::installed_real_path(framework / "Versions" / "Current" / "Kit");
    require(generic(via_current) == generic(real), "Versions/Current/Kit must resolve to the same image");
    const auto link = alchemy::installed_link(framework / "Kit");
    require(link && link->target == "Versions/Current/Kit" && !link->directory, "Kit link record wrong");
    const auto current = alchemy::installed_link(framework / "Versions" / "Current");
    require(current && current->target == "B" && current->directory, "Versions/Current record wrong");
    require(!alchemy::installed_link(framework / "Versions" / "B" / "Kit"), "real file reported as a link");

    // Guest path mapping both ways.
    require(alchemy::guest_path_string(framework / "Kit") == "/Applications/Demo.app/Contents/Frameworks/Kit.framework/Kit",
            "host path did not map to /Applications: " + alchemy::guest_path_string(framework / "Kit"));
    const auto host = alchemy::guest_root_host_path("/Applications/Demo.app/Contents/MacOS/Demo");
    require(host && read(*host) == "main-binary", "/Applications did not map into the root");
    require(!alchemy::guest_root_host_path("/ApplicationsX/Demo"), "partial component matched");
    require(alchemy::guest_root_host_path("/Library/Preferences").has_value(), "/Library not mapped");
    require(alchemy::find_alchemy_root(framework / "Kit") &&
            generic(*alchemy::find_alchemy_root(framework / "Kit")) == generic(std::filesystem::canonical(root)),
            "root marker discovery failed");

    // Guest services: readlink/lstat report the macOS link text; open follows it.
    {
        transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
        alchemy::ProcessContext context{engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; }};
        alchemy::DarwinServices services{context};
        context.working_directory = std::filesystem::current_path();
        auto& memory = static_cast<transmute::GuestMemory&>(engine);
        const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> args) {
            const auto symbol = context.resolve(system_library, name);
            require(symbol.has_value(), "service missing");
            return engine.invoke_callback(symbol->address, std::span(args.begin(), args.size()));
        };
        const auto text = [&](std::string_view value) {
            const auto address = context.allocate_guest(value.size() + 1);
            memory.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
            memory.write8(address + value.size(), 0);
            return address;
        };
        const auto buffer = context.allocate_guest(1024);
        const auto guest_kit = text("/Applications/Demo.app/Contents/Frameworks/Kit.framework/Kit");
        const auto count = call("_readlink", {guest_kit, buffer, 1024});
        memory.write8(buffer + count, 0); const auto bytes = memory.read_string(buffer, 1, 1024);
        require(std::string(bytes.begin(), bytes.end()) == "Versions/Current/Kit", "guest readlink lost the link text");
        const auto current_count = call("_readlink", {text("/Applications/Demo.app/Contents/Frameworks/Kit.framework/Versions/Current"), buffer, 1024});
        memory.write8(buffer + current_count, 0); const auto current_bytes = memory.read_string(buffer, 1, 1024);
        require(std::string(current_bytes.begin(), current_bytes.end()) == "B", "guest readlink of a junction lost the link text");
        const auto metadata = context.allocate_guest(144);
        require(call("_lstat", {guest_kit, metadata}) == 0, "guest lstat failed");
        require((memory.read8(metadata + 5) & 0xf0) == 0xa0, "lstat did not report S_IFLNK");
        require(engine.read64(metadata + 96) == std::string_view("Versions/Current/Kit").size(), "lstat size is not the link length");
        const auto resolved = call("_realpath", {guest_kit, 0});
        const auto real_bytes = memory.read_string(resolved, 1, 4096);
        require(std::string(real_bytes.begin(), real_bytes.end()) == "/Applications/Demo.app/Contents/Frameworks/Kit.framework/Versions/B/Kit",
                "guest realpath did not follow the recorded link");
    }

    // A second install needs --replace; replacing keeps link targets intact.
    bool refused = false;
    try { std::ostringstream ignored; static_cast<void>(alchemy::install_app(options, ignored)); }
    catch (const std::runtime_error& error) { refused = std::string(error.what()).find("--replace") != std::string::npos; }
    require(refused, "reinstall without --replace must fail");
    options.replace = true;
    std::ostringstream replaced;
    static_cast<void>(alchemy::install_app(options, replaced));
    require(read(framework / "Kit") == "kit-binary-v-b", "replace broke the installation");
    require(read(app / "Contents" / "Frameworks" / "Kit.framework" / "Versions" / "B" / "Kit") == "kit-binary-v-b",
            "replace damaged the source");
}

void replacement_preserves_installed_bundle_on_failure() {
    Scratch scratch;
    std::ostringstream log;
    const auto source = scratch.base / "source" / "Demo.app";
    write(source / "Contents" / "Info.plist", "original");
    alchemy::InstallOptions options{source, scratch.base / "root"};
    const auto installed = alchemy::install_app(options, log);
    const auto manifest = read(installed.manifest);
    options.replace = true;
    auto expect_failure = [&] {
        bool failed = false;
        try { alchemy::install_package(options, log); }
        catch (const std::runtime_error&) { failed = true; }
        require(read(installed.destination / "Contents" / "Info.plist") == "original",
                "failed replacement lost the installed bundle");
        require(read(installed.manifest) == manifest, "failed replacement lost the manifest");
        require(failed, "unsafe replacement reported success");
    };
    options.source = installed.destination;
    expect_failure();
    options.source = installed.destination / "Nested" / "Demo.app";
    write(options.source / "Contents" / "Info.plist", "nested");
    expect_failure();
    require(read(options.source / "Contents" / "Info.plist") == "nested", "replacement removed nested source");
    options.source = source;
    write(source / "Contents" / "Info.plist", "update");
    options.links = scratch.base / "links.tsv";
    // The target exists but the link's parent does not. This fails after the copy.
    write(*options.links, "Missing/Info\t../Contents/Info.plist\n");
    expect_failure();
    options.links.reset();
    alchemy::install_package(options, log);
    require(read(installed.destination / "Contents" / "Info.plist") == "update", "retry after rollback failed");
}

void link_list_install() {
    Scratch scratch;
    const auto app = make_extracted_app(scratch.base, "Listed.app");
    const auto list = scratch.base / "links.tsv";
    write(list, "# recovered from the disk image\n"
                "Contents/Frameworks/Kit.framework/Versions/Current\tB\n"
                "Contents/Frameworks/Kit.framework/Kit\tVersions/Current/Kit\n"
                "Contents/Frameworks/Kit.framework/Resources\tVersions/Current/Resources\n"
                "Contents/Frameworks/Kit.framework/Helper.app\tVersions/Current/Helper.app\n");
    std::ostringstream log;
    const auto result = alchemy::install_app({app, scratch.base / "root", list, true, false, false}, log);
    require(result.links.size() == 4 && result.inferred.empty(), "link list must supply every link");

    // Escaping, absolute and dangling targets fail before anything is installed.
    for (const auto* bad : {"Contents/Frameworks/Kit.framework/Kit\t../../../../../outside\n",
                            "Contents/Frameworks/Kit.framework/Kit\t/Applications\n",
                            "Contents/Frameworks/Kit.framework/Kit\tVersions/Current/Missing\n"}) {
        write(list, bad);
        bool failed = false;
        try { std::ostringstream ignored; static_cast<void>(alchemy::install_app({app, scratch.base / "root2", list, false, true, false}, ignored)); }
        catch (const std::runtime_error&) { failed = true; }
        require(failed, std::string("invalid link accepted: ") + bad);
        require(!std::filesystem::exists(scratch.base / "root2" / "Applications" / "Listed.app"), "failed install left files");
    }

    // Ambiguous framework versions cannot be inferred.
    const auto ambiguous = make_extracted_app(scratch.base / "two", "Two.app");
    write(ambiguous / "Contents" / "Frameworks" / "Kit.framework" / "Versions" / "A" / "Kit", "old");
    bool failed = false;
    try { std::ostringstream ignored; static_cast<void>(alchemy::install_app({ambiguous, scratch.base / "root3", std::nullopt, true, false, false}, ignored)); }
    catch (const std::runtime_error& error) { failed = std::string(error.what()).find("--links") != std::string::npos; }
    require(failed, "ambiguous Versions/Current inference must fail explicitly");
}

// Run-time links (guest symlink(2) without host privilege) and the system
// directories mapped into a root (installers write /Users, /etc, /var).
void runtime_links_and_system_directories() {
    Scratch scratch;
    const auto root = alchemy::create_alchemy_root(scratch.base / "root");
    for (const auto* directory : {"Users", "bin", "etc", "usr/local", "var/log", "var/tmp", ".alchemy/Volumes"})
        require(std::filesystem::is_directory(root / directory), std::string("root layout lacks ") + directory);
    alchemy::configure_alchemy_root(root);
    require(alchemy::guest_root_host_path("/Users/alchemy/Library") == alchemy::utf8_path(generic(root) + "/Users/alchemy/Library"),
            "/Users is not mapped into the root");
    require(alchemy::guest_root_host_path("/etc/hosts").has_value() && alchemy::guest_root_host_path("/var/log/x").has_value(),
            "/etc or /var not mapped");
    require(!alchemy::guest_root_host_path("/System/Library/Frameworks"), "/System must not map into the root");
    require(alchemy::guest_root_host_path("/bin/tool") == root / "bin" / "tool" &&
            !alchemy::guest_root_host_path("/binary/tool"), "map the complete /bin component only");
    require(alchemy::guest_path_string(root / "Users" / "alchemy") == "/Users/alchemy", "reverse /Users mapping");

    const auto product = root / "Users" / "alchemy" / "Product";
    write(product / "bin" / "tool", "tool-binary");
    std::filesystem::create_directories(product / "data" / "inner");
    const auto file_link = product / "Tool";
    const auto directory_link = product / "Resources";
    alchemy::create_runtime_link(file_link, "bin/tool");
    alchemy::create_runtime_link(directory_link, "data");
    require(read(file_link) == "tool-binary", "file link does not show the target");
    require(std::filesystem::is_directory(directory_link / "inner"), "directory link does not show the target");
    require(alchemy::installed_link(file_link) && alchemy::installed_link(file_link)->target == "bin/tool", "file link not recorded");
    require(alchemy::installed_link(directory_link) && alchemy::installed_link(directory_link)->directory, "directory link not recorded");
    const auto manifest = read(root / ".alchemy" / "links" / "runtime.tsv");
    require(manifest.find("Users/alchemy/Product/Tool\tbin/tool") != std::string::npos, "runtime manifest lacks the file link");
    bool refused = false;
    try { alchemy::create_runtime_link(product / "Dangling", "missing/file"); } catch (const std::system_error&) { refused = true; }
    require(refused && !std::filesystem::exists(product / "Dangling"), "a dangling run-time link was created");
    refused = false;
    try { alchemy::create_runtime_link(file_link, "bin/tool"); } catch (const std::system_error&) { refused = true; }
    require(refused, "an existing link was replaced");
    // Records survive reconfiguration (as a new process would load them).
    alchemy::configure_alchemy_root(root);
    require(alchemy::installed_link(directory_link).has_value(), "runtime.tsv was not loaded");
    std::filesystem::remove(file_link);
    alchemy::forget_installed_link(file_link);
    require(!alchemy::installed_link(file_link), "forgotten link still recorded");
    require(read(root / ".alchemy" / "links" / "runtime.tsv").find("Product/Tool\t") == std::string::npos, "runtime manifest kept a removed link");
    require(read(product / "bin" / "tool") == "tool-binary", "removing the link changed its target");
}

// runtime.tsv is shared by every process of a root (a browser and its helpers): a write merges with what the file
// holds now, keeps this process's links that another writer dropped, drops records whose link is gone, and a stale
// record (its link removed by another process) does not block making the link again.
void runtime_links_shared_between_processes() {
    Scratch scratch;
    const auto root = alchemy::create_alchemy_root(scratch.base / "root");
    alchemy::configure_alchemy_root(root);
    const auto product = root / "Users" / "alchemy" / "Product";
    std::filesystem::create_directories(product / "data");
    alchemy::create_runtime_link(product / "First", "data");
    alchemy::create_runtime_link(product / "Second", "data");
    const auto manifest = root / ".alchemy" / "links" / "runtime.tsv";
    // An older writer that knew only First rewrote the file, and listed a link that no longer exists.
    write(manifest, "alchemy-links\t1\nlink\tdir\truntime-junction\tUsers/alchemy/Product/First\tdata\n"
                    "link\tdir\truntime-junction\tUsers/alchemy/Product/Ghost\tdata\n");
    alchemy::create_runtime_link(product / "Third", "data");
    const auto text = read(manifest);
    require(text.find("Product/First\t") != std::string::npos && text.find("Product/Second\t") != std::string::npos &&
            text.find("Product/Third\t") != std::string::npos, "a merged write lost a link that exists");
    require(text.find("Product/Ghost\t") == std::string::npos, "a record without its link was kept");
    std::filesystem::remove(product / "Second");   // removed by another process; this one still has the record
    alchemy::create_runtime_link(product / "Second", "data");
    require(std::filesystem::is_directory(product / "Second"), "a stale record blocked making the link again");
}

void unconfigured_paths_unchanged() {
    alchemy::clear_alchemy_root();
    require(!alchemy::guest_root_host_path("/Applications/X.app"), "unconfigured root mapped /Applications");
#ifdef _WIN32
    require(alchemy::guest_path_string(std::filesystem::path("C:/Users/x")) == "/Volumes/C/Users/x", "drive mapping changed");
#endif
    const auto sample = std::filesystem::temp_directory_path();
    require(alchemy::resolve_installed_links(sample) == sample, "unconfigured resolution changed a path");
}

void write_bytes(const std::filesystem::path& path, const std::vector<std::uint8_t>& bytes) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

void push_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
}
void push_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffU));
}
void push_be32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
}

struct ZipInput {
    std::string name;
    std::string content;
    std::uint16_t method{}; // 0 = stored, 8 = deflate
    std::uint32_t unix_mode{0100644U};
};

std::vector<std::uint8_t> build_zip(const std::vector<ZipInput>& entries) {
    std::vector<std::uint8_t> zip;
    std::vector<std::uint8_t> cd;
    for (const auto& e : entries) {
        const std::vector<std::uint8_t> raw(e.content.begin(), e.content.end());
        const auto crc = alchemy::export_fill::crc32_update(0, raw);
        const auto payload = e.method == 8 ? alchemy::export_fill::deflate_raw(raw, 6) : raw;
        const auto local_off = static_cast<std::uint32_t>(zip.size());
        push_le32(zip, 0x04034b50U);
        push_le16(zip, 20);
        push_le16(zip, 0);
        push_le16(zip, e.method);
        push_le16(zip, 0);
        push_le16(zip, 0);
        push_le32(zip, crc);
        push_le32(zip, static_cast<std::uint32_t>(payload.size()));
        push_le32(zip, static_cast<std::uint32_t>(raw.size()));
        push_le16(zip, static_cast<std::uint16_t>(e.name.size()));
        push_le16(zip, 0);
        zip.insert(zip.end(), e.name.begin(), e.name.end());
        zip.insert(zip.end(), payload.begin(), payload.end());

        push_le32(cd, 0x02014b50U);
        push_le16(cd, (3U << 8) | 20U); // Unix
        push_le16(cd, 20);
        push_le16(cd, 0);
        push_le16(cd, e.method);
        push_le16(cd, 0);
        push_le16(cd, 0);
        push_le32(cd, crc);
        push_le32(cd, static_cast<std::uint32_t>(payload.size()));
        push_le32(cd, static_cast<std::uint32_t>(raw.size()));
        push_le16(cd, static_cast<std::uint16_t>(e.name.size()));
        push_le16(cd, 0);
        push_le16(cd, 0);
        push_le16(cd, 0);
        push_le16(cd, 0);
        push_le32(cd, e.unix_mode << 16);
        push_le32(cd, local_off);
        cd.insert(cd.end(), e.name.begin(), e.name.end());
    }
    const auto cd_off = static_cast<std::uint32_t>(zip.size());
    zip.insert(zip.end(), cd.begin(), cd.end());
    push_le32(zip, 0x06054b50U);
    push_le16(zip, 0);
    push_le16(zip, 0);
    push_le16(zip, static_cast<std::uint16_t>(entries.size()));
    push_le16(zip, static_cast<std::uint16_t>(entries.size()));
    push_le32(zip, static_cast<std::uint32_t>(cd.size()));
    push_le32(zip, cd_off);
    push_le16(zip, 0);
    return zip;
}

void append_cpio_odc(std::vector<std::uint8_t>& out, const std::string& name, std::uint32_t mode, const std::string& data) {
    char header[80]{};
    const std::size_t nsize = name.size() + 1;
    std::snprintf(header, sizeof(header), "070707%06o%06o%06o%06o%06o%06o%06o%011o%06o%011o",
                  0U, 1U, static_cast<unsigned>(mode), 0U, 0U, 1U, 0U, 0U,
                  static_cast<unsigned>(nsize), static_cast<unsigned>(data.size()));
    out.insert(out.end(), header, header + 76);
    out.insert(out.end(), name.begin(), name.end());
    out.push_back(0);
    out.insert(out.end(), data.begin(), data.end());
}

std::vector<std::uint8_t> gzip_bytes(std::span<const std::uint8_t> input) {
    const auto deflated = alchemy::export_fill::deflate_raw(input, 6);
    const auto crc = alchemy::export_fill::crc32_update(0, input);
    std::vector<std::uint8_t> gz{0x1F, 0x8B, 0x08, 0x00, 0, 0, 0, 0, 0x00, 0x03};
    gz.insert(gz.end(), deflated.begin(), deflated.end());
    push_le32(gz, crc);
    push_le32(gz, static_cast<std::uint32_t>(input.size()));
    return gz;
}

std::vector<std::uint8_t> make_fake_png(std::uint32_t width, std::uint32_t height) {
    std::vector<std::uint8_t> png{0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A};
    push_be32(png, 13);
    png.insert(png.end(), {'I', 'H', 'D', 'R'});
    push_be32(png, width);
    push_be32(png, height);
    png.insert(png.end(), {8, 6, 0, 0, 0});
    push_be32(png, 0); // dummy CRC
    return png;
}

std::vector<std::uint8_t> make_fake_icns() {
    const auto p128 = make_fake_png(128, 128);
    const auto p256 = make_fake_png(256, 256);
    std::vector<std::uint8_t> icns{'i', 'c', 'n', 's', 0, 0, 0, 0};
    icns.insert(icns.end(), {'i', 'c', '0', '7'});
    push_be32(icns, static_cast<std::uint32_t>(8 + p128.size()));
    icns.insert(icns.end(), p128.begin(), p128.end());
    icns.insert(icns.end(), {'i', 'c', '0', '8'});
    push_be32(icns, static_cast<std::uint32_t>(8 + p256.size()));
    icns.insert(icns.end(), p256.begin(), p256.end());
    const auto total = static_cast<std::uint32_t>(icns.size());
    icns[4] = static_cast<std::uint8_t>((total >> 24) & 0xffU);
    icns[5] = static_cast<std::uint8_t>((total >> 16) & 0xffU);
    icns[6] = static_cast<std::uint8_t>((total >> 8) & 0xffU);
    icns[7] = static_cast<std::uint8_t>(total & 0xffU);
    return icns;
}

void runtime_discovery_and_bottle_cli() {
    Scratch scratch;
    const auto root = alchemy::create_alchemy_root(scratch.base / "bottle");
    // Runtime pack expansion + discovery + inspection.
    const auto pack_a = root / ".alchemy" / "runtimes" / "alchemy-expat-arm64";
    const auto intel = root / ".alchemy" / "runtimes" / "alchemy-expat-x86_64";
    const auto pack_b = scratch.base / "extra-runtimes" / "alchemy-sqlite-arm64";
    const auto pack_bak = root / ".alchemy" / "runtimes" / "alchemy-expat-arm64.bak-old";
    write(pack_a / "libexpat.1.dylib", "expat-bytes");
    write(pack_a / "provenance.json",
          "{\"source\":\"https://github.com/libexpat/libexpat\",\"outputs\":[{\"name\":\"libexpat.1.dylib\",\"sha256\":\"" +
              alchemy::sha256_file(pack_a / "libexpat.1.dylib") + "\"}]}");
    write(pack_bak / "provenance.json", "{\"source\":\"ignored\",\"outputs\":[]}");
    write(intel / "provenance.json", "{\"target\":\"x86_64-apple-macos11\",\"outputs\":[]}");
    write(pack_b / "libsqlite3.dylib", "sqlite-bytes");
    write(pack_b / "provenance.json",
          "{\"source\":\"https://www.sqlite.org\",\"outputs\":[{\"name\":\"libsqlite3.dylib\",\"sha256\":\"" +
              alchemy::sha256_file(pack_b / "libsqlite3.dylib") + "\"}]}");

    const auto expanded = alchemy::expand_runtime_directory(root / ".alchemy" / "runtimes");
    require(expanded.size() == 1 && expanded[0].filename() == "alchemy-expat-arm64",
            "ARM64 discovery skips backup and Intel packs");
    require(alchemy::expand_runtime_directory(intel).size() == 1, "an explicit Intel leaf is preserved");
    const std::vector<std::string> env{"ALCHEMY_RUNTIME_DIR=" + alchemy::path_utf8(scratch.base / "extra-runtimes")};
    const auto discovered = alchemy::discover_runtime_directories({}, root, env, true);
    require(discovered.size() >= 2, "discover_runtime_directories finds env and root runtimes");
    const auto inspected = alchemy::inspect_runtime_directories(std::span(discovered.data(), 2));
    require(inspected.size() == 2 && inspected[0].valid && inspected[1].valid, "inspect_runtime_directories validates SHA-256");

    const std::vector<std::string> env_no_auto{"ALCHEMY_NO_AUTO_RUNTIME=1"};
    require(alchemy::discover_runtime_directories({}, root, env_no_auto, true).empty(),
            "ALCHEMY_NO_AUTO_RUNTIME=1 disables auto-discovery");

    // Per-root environment overrides (.alchemy/config.tsv).
    alchemy::set_root_env(root, "FOO", "bar=1");
    alchemy::set_root_env(root, "METAL_HUD", "1");
    const auto root_env = alchemy::read_root_env(root);
    require(root_env.size() == 2 && root_env[0].first == "FOO" && root_env[0].second == "bar=1", "read/set_root_env");
    const auto merged = alchemy::apply_root_env(root, {"FOO=old", "KEEP=yes"});
    require(std::find(merged.begin(), merged.end(), "FOO=bar=1") != merged.end() &&
                std::find(merged.begin(), merged.end(), "METAL_HUD=1") != merged.end() &&
                std::find(merged.begin(), merged.end(), "KEEP=yes") != merged.end(),
            "apply_root_env merges overrides");
    require(alchemy::unset_root_env(root, "FOO") && !alchemy::unset_root_env(root, "FOO") &&
                alchemy::read_root_env(root).size() == 1,
            "unset_root_env");

    // BundleInfo + list/resolve/uninstall + .icns icon + isolated desktop shortcut lifecycle.
    const auto app_src = scratch.base / "src" / "Fancy.app";
    write(app_src / "Contents" / "Info.plist",
          "<plist><dict>"
          "<key>CFBundleExecutable</key><string>FancyBin</string>"
          "<key>CFBundleDisplayName</key><string>Fancy Studio</string>"
          "<key>CFBundleIdentifier</key><string>com.example.fancy</string>"
          "<key>CFBundleShortVersionString</key><string>2.5.1</string>"
          "<key>CFBundleIconFile</key><string>AppIcon</string>"
          "</dict></plist>");
    write(app_src / "Contents" / "MacOS" / "FancyBin", "binary");
    write_bytes(app_src / "Contents" / "Resources" / "AppIcon.icns", make_fake_icns());

    const auto info = alchemy::read_bundle_info(app_src);
    require(info.executable == "FancyBin" && info.display_name == "Fancy Studio" &&
                info.identifier == "com.example.fancy" && info.version == "2.5.1" && info.icon_file == "AppIcon",
            "read_bundle_info extracts all fields");

    const auto desktop_dir = scratch.base / "desktop";
    const auto saved_desktop = alchemy::host::process::environment("ALCHEMY_DESKTOP_DIR");
    static_cast<void>(alchemy::host::process::set_environment("ALCHEMY_DESKTOP_DIR", alchemy::path_utf8(desktop_dir)));
    struct DesktopRestore {
        std::optional<std::string> saved;
        ~DesktopRestore() { static_cast<void>(alchemy::host::process::set_environment("ALCHEMY_DESKTOP_DIR", saved)); }
    } restore_desktop{saved_desktop};

    alchemy::InstallOptions opts;
    opts.source = app_src;
    opts.root = root;
    opts.allow_native_symlinks = false;
    opts.create_desktop_shortcut = true;
    std::ostringstream log;
    const auto res = alchemy::install_package(opts, log);
    require(res.desktop_icon.has_value() && std::filesystem::is_regular_file(*res.desktop_icon),
            "extract_bundle_icon wrote host icon file");
    require(res.desktop_shortcut.has_value() && std::filesystem::is_regular_file(*res.desktop_shortcut),
            "install_app created desktop shortcut in ALCHEMY_DESKTOP_DIR");

    const auto listed = alchemy::list_installed_apps(root);
    require(listed.size() == 1 && listed[0].bundle_name == "Fancy.app" && listed[0].display_name == "Fancy Studio" &&
                listed[0].version == "2.5.1" && listed[0].identifier == "com.example.fancy",
            "list_installed_apps returns installed bundle metadata");
    require(alchemy::resolve_installed_app(root, "Fancy").bundle_name == "Fancy.app", "resolve by stem");
    require(alchemy::resolve_installed_app(root, "fancy.app").bundle_name == "Fancy.app", "resolve case-insensitive");
    require(alchemy::resolve_installed_app(root, "Fancy Studio").bundle_name == "Fancy.app", "resolve by display name");
    require(alchemy::resolve_installed_app(root, "com.example.fancy").bundle_name == "Fancy.app", "resolve by bundle ID");

    // A second custom root gets a distinct shortcut filename (root-hash disambiguated),
    // and --replace with --no-desktop cleans up the old desktop shortcut and icon.
    const auto root2 = alchemy::create_alchemy_root(scratch.base / "root-two");
    alchemy::InstallOptions opts2 = opts;
    opts2.root = root2;
    std::ostringstream log2;
    const auto res2 = alchemy::install_package(opts2, log2);
    require(res2.desktop_shortcut.has_value() && std::filesystem::is_regular_file(*res2.desktop_shortcut) &&
                *res2.desktop_shortcut != *res.desktop_shortcut,
            "distinct custom roots produce non-colliding desktop shortcuts");
    opts2.replace = true;
    opts2.create_desktop_shortcut = false;
    std::ostringstream replace_log;
    static_cast<void>(alchemy::install_package(opts2, replace_log));
    require(!std::filesystem::exists(*res2.desktop_shortcut) && !std::filesystem::exists(*res2.desktop_icon),
            "--replace with --no-desktop removed stale desktop shortcut and icon");

    std::ostringstream uninstall_log;
    alchemy::uninstall_app(root, "Fancy Studio", uninstall_log);
    require(alchemy::list_installed_apps(root).empty(), "uninstall_app removed bundle");
    require(!std::filesystem::exists(*res.desktop_shortcut) && !std::filesystem::exists(*res.desktop_icon),
            "uninstall_app removed desktop shortcut and extracted icon");
}

void native_zip_and_pkg_install() {
    Scratch scratch;
    const auto root = alchemy::create_alchemy_root(scratch.base / "pkg-root");

    // 1. Native .zip with Stored + DEFLATE entries and Unix S_IFLNK framework symlinks.
    const auto zip_path = scratch.base / "ZippedApp-darwin-arm64.zip";
    write_bytes(zip_path, build_zip({
        {"ZippedApp.app/Contents/Info.plist",
         "<plist><dict><key>CFBundleExecutable</key><string>Zipped</string></dict></plist>", 8, 0100644U},
        {"ZippedApp.app/Contents/MacOS/Zipped", "zip-main-binary", 0, 0100755U},
        {"ZippedApp.app/Contents/Frameworks/Lib.framework/Versions/A/Lib", "zip-lib-binary", 8, 0100755U},
        {"ZippedApp.app/Contents/Frameworks/Lib.framework/Versions/Current", "A", 0, 0120777U},
        {"ZippedApp.app/Contents/Frameworks/Lib.framework/Lib", "Versions/Current/Lib", 8, 0120777U},
        {"__MACOSX/ZippedApp.app/._Info.plist", "resource-fork", 0, 0100644U},
    }));
    {
        alchemy::InstallOptions opts;
        opts.source = zip_path;
        opts.root = root;
        opts.infer_framework_links = false; // links must come purely from ZIP S_IFLNK entries!
        opts.allow_native_symlinks = false;
        std::ostringstream log;
        const auto res = alchemy::install_package(opts, log);
        require(res.links.size() == 2 && res.inferred.empty(), "ZIP S_IFLNK links recovered without inference");
        require(read(res.destination / "Contents" / "Frameworks" / "Lib.framework" / "Lib") == "zip-lib-binary",
                "ZIP symlink resolves to framework payload");
    }

    // 2. Native .pkg (XAR + gzip-compressed odc CPIO Payload with S_IFLNK symlink).
    std::vector<std::uint8_t> cpio;
    append_cpio_odc(cpio, "./Packaged.app", 0040755U, "");
    append_cpio_odc(cpio, "./Packaged.app/Contents", 0040755U, "");
    append_cpio_odc(cpio, "./Packaged.app/Contents/MacOS", 0040755U, "");
    append_cpio_odc(cpio, "./Packaged.app/Contents/Info.plist", 0100644U,
                    "<plist><dict><key>CFBundleExecutable</key><string>Packaged</string></dict></plist>");
    append_cpio_odc(cpio, "./Packaged.app/Contents/MacOS/Packaged", 0100755U, "pkg-main-binary");
    append_cpio_odc(cpio, "./Packaged.app/Contents/MacOS/Alias", 0120777U, "Packaged");
    append_cpio_odc(cpio, "TRAILER!!!", 0, "");

    alchemy::gui::completion_kit::xar::Archive xar_arch;
    auto& payload_node = xar_arch.add(nullptr, "Payload");
    payload_node.contents = gzip_bytes(cpio);
    const auto pkg_bytes = alchemy::gui::completion_kit::xar::write(
        xar_arch, [](std::span<const std::uint8_t>) { return std::vector<std::uint8_t>(20, 0); });
    const auto pkg_path = scratch.base / "Packaged.pkg";
    write_bytes(pkg_path, pkg_bytes);
    {
        alchemy::InstallOptions opts;
        opts.source = pkg_path;
        opts.root = root;
        opts.infer_framework_links = false;
        opts.allow_native_symlinks = false;
        std::ostringstream log;
        const auto res = alchemy::install_package(opts, log);
        require(res.links.size() == 1, "PKG CPIO S_IFLNK recovered");
        require(read(res.destination / "Contents" / "MacOS" / "Alias") == "pkg-main-binary",
                "PKG symlink resolves to executable");
    }
}

void case_insensitive_root_lookups() {
    Scratch scratch;
    const auto root = alchemy::create_alchemy_root(scratch.base / "root");
    const auto app = root / "Applications" / "Demo.app";
    write(app / "Contents" / "Info.plist", "plist-data");
    write(app / "Contents" / "MacOS" / "Demo", "demo-bin");
    const auto case_dir = root / "Users" / "alchemy" / "CaseDir";
    write(case_dir / "Hello.txt", "hello-world");
    write(case_dir / "Other.txt", "other-data");
    // Non-ASCII UTF-8 filename ("Café.txt") for Unicode case-folding check.
    write(case_dir / alchemy::utf8_path("Caf\xc3\xa9.txt"), "coffee");

    // 1. Direct resolver tests (run with skip_exact_fast_path=true so both
    //    Windows and Linux exercise the full directory-scan + cache path).
    alchemy::invalidate_case_cache();
    {
        const auto hit = alchemy::resolve_case_insensitive_relative(
            root, "applications/demo.app/contents/info.plist", alchemy::CaseResolveMode::full, true);
        require(generic(hit) == generic(app / "Contents" / "Info.plist"),
                "case resolver did not match existing file: " + generic(hit));

        // Missing leaf resolves parent casing and preserves requested leaf casing.
        const auto new_leaf = alchemy::resolve_case_insensitive_relative(
            root, "applications/demo.app/contents/NewFile.TXT", alchemy::CaseResolveMode::full, true);
        require(generic(new_leaf) == generic(app / "Contents" / "NewFile.TXT"),
                "case resolver lost requested leaf casing: " + generic(new_leaf));

        // parent_only keeps leaf verbatim even when a different-case entry exists.
        const auto parent_only = alchemy::resolve_case_insensitive_relative(
            root, "applications/demo.app/contents/INFO.PLIST", alchemy::CaseResolveMode::parent_only, true);
        require(generic(parent_only) == generic(app / "Contents" / "INFO.PLIST"),
                "parent_only resolver overwrote requested leaf casing: " + generic(parent_only));

        // Missing intermediate dir keeps remaining tail verbatim.
        const auto missing = alchemy::resolve_case_insensitive_relative(
            root, "applications/demo.app/NoSuchDir/Sub/Item.txt", alchemy::CaseResolveMode::full, true);
        require(generic(missing) == generic(app / "NoSuchDir" / "Sub" / "Item.txt"),
                "missing intermediate dir altered tail: " + generic(missing));

        // Non-ASCII UTF-8 folding ("CAFÉ.TXT" -> "Café.txt").
        const auto unicode_hit = alchemy::resolve_case_insensitive_relative(
            root, "users/alchemy/casedir/CAF\xc3\x89.TXT", alchemy::CaseResolveMode::full, true);
        require(generic(unicode_hit) == generic(case_dir / alchemy::utf8_path("Caf\xc3\xa9.txt")),
                "non-ASCII UTF-8 folding failed: " + generic(unicode_hit));

        // Cache invalidation picks up newly created files in the same directory.
        write(case_dir / "Fresh.txt", "fresh");
        alchemy::invalidate_case_cache(case_dir);
        const auto fresh_hit = alchemy::resolve_case_insensitive_relative(
            root, "users/alchemy/casedir/FRESH.TXT", alchemy::CaseResolveMode::full, true);
        require(generic(fresh_hit) == generic(case_dir / "Fresh.txt"),
                "cache invalidation missed newly created file: " + generic(fresh_hit));
    }

    // 2. End-to-end guest DarwinServices tests inside the configured Alchemy root.
    alchemy::configure_alchemy_root(root);
    const auto top_ci = alchemy::guest_root_host_path("/applications/Demo.app/Contents/MacOS/Demo");
    require(top_ci && read(*top_ci) == "demo-bin", "lowercase /applications did not map into Alchemy root");

    const auto outside_dir = scratch.base / "Outside";
    write(outside_dir / "CaseSensitive.txt", "outside");

    {
        transmute::ReferenceEngine engine{transmute::ExecutionStart{0}};
        alchemy::ProcessContext context{engine, [](unsigned, auto bytes) { return alchemy::OutputResult{bytes.size(), 0}; }};
        alchemy::DarwinServices services{context};
        context.working_directory = root / "Users" / "alchemy";
        auto& memory = static_cast<transmute::GuestMemory&>(engine);
        const auto call = [&](std::string_view name, std::initializer_list<std::uint64_t> args) {
            const auto symbol = context.resolve(system_library, name);
            require(symbol.has_value(), "service missing: " + std::string(name));
            return engine.invoke_callback(symbol->address, std::span(args.begin(), args.size()));
        };
        const auto guest_str = [&](std::string_view value) {
            const auto address = context.allocate_guest(value.size() + 1);
            memory.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(value.data()), value.size()));
            memory.write8(address + value.size(), 0);
            return address;
        };
        const auto read_fd = [&](int fd) {
            const auto buf = context.allocate_guest(256);
            const auto n = call("_read", {static_cast<std::uint64_t>(fd), buf, 256});
            std::string out(static_cast<std::size_t>(n), '\0');
            for (std::size_t i = 0; i < out.size(); ++i) out[i] = static_cast<char>(memory.read8(buf + i));
            return out;
        };

        // Case-mismatched absolute open + stat + opendir.
        const auto fd = static_cast<int>(call("_open", {guest_str("/applications/demo.app/contents/macos/demo"), 0}));
        require(fd >= 0, "case-insensitive _open failed");
        require(read_fd(fd) == "demo-bin", "case-insensitive _open read wrong content");
        require(call("_close", {static_cast<std::uint64_t>(fd)}) == 0, "_close failed");

        const auto st_buf = context.allocate_guest(144);
        require(call("_stat", {guest_str("/USERS/ALCHEMY/CASED\x49R/HELLO.TXT"), st_buf}) == 0, "case-insensitive _stat failed");
        const auto dir_ptr = call("_opendir", {guest_str("/users/alchemy/casedir")});
        require(dir_ptr != 0, "case-insensitive _opendir failed");
        require(call("_closedir", {dir_ptr}) == 0, "_closedir failed");

        // chdir + relative open, and openat(dirfd, ...).
        require(call("_chdir", {guest_str("/users/alchemy/casedir")}) == 0, "case-insensitive _chdir failed");
        const auto rel_fd = static_cast<int>(call("_open", {guest_str("HELLO.TXT"), 0}));
        require(rel_fd >= 0 && read_fd(rel_fd) == "hello-world", "relative case-insensitive _open failed");
        require(call("_close", {static_cast<std::uint64_t>(rel_fd)}) == 0, "_close rel_fd failed");

        const auto dir_fd = static_cast<int>(call("_open", {guest_str("/users/alchemy/casedir"), 0x100000}));
        require(dir_fd >= 0, "_open(O_DIRECTORY) failed");
        const auto at_fd = static_cast<int>(call("_openat", {static_cast<std::uint64_t>(dir_fd), guest_str("hello.txt"), 0}));
        require(at_fd >= 0 && read_fd(at_fd) == "hello-world", "case-insensitive _openat failed");
        require(call("_close", {static_cast<std::uint64_t>(at_fd)}) == 0, "_close at_fd failed");
        require(call("_close", {static_cast<std::uint64_t>(dir_fd)}) == 0, "_close dir_fd failed");

        const auto current_errno = [&] { return memory.read32(call("___error", {})); };

        // ARM64 Darwin open(2) reads variadic `mode` from slot 0 on the callback stack when O_CREAT is set.
        engine.write64((engine.state().sp - 256) & ~15ULL, 0644);

        // O_CREAT | O_EXCL must fail with EEXIST (17) on case collision.
        const auto excl_fd = call("_open", {guest_str("/users/alchemy/casedir/HELLO.TXT"), 0x0001 | 0x200 | 0x800});
        require(excl_fd == UINT64_MAX && current_errno() == 17, "O_CREAT|O_EXCL did not fail with EEXIST on case collision");

        // O_CREAT | O_TRUNC overwrites existing Hello.txt in place (no duplicate sibling).
        const auto trunc_fd = static_cast<int>(call("_open", {guest_str("/users/alchemy/casedir/HELLO.TXT"), 0x0001 | 0x200 | 0x400}));
        require(trunc_fd >= 0, "O_CREAT|O_TRUNC failed");
        const auto updated = guest_str("updated");
        require(call("_write", {static_cast<std::uint64_t>(trunc_fd), updated, 7}) == 7, "_write failed");
        require(call("_close", {static_cast<std::uint64_t>(trunc_fd)}) == 0, "_close trunc_fd failed");
        require(read(case_dir / "Hello.txt") == "updated", "O_CREAT|O_TRUNC did not update existing Hello.txt");

        // Case-only rename: hello.txt -> Renamed.TXT updates on-disk casing cleanly.
        require(call("_rename", {guest_str("/users/alchemy/casedir/hello.txt"), guest_str("/users/alchemy/casedir/Renamed.TXT")}) == 0,
                "case-only _rename failed");
        const auto after_rename = alchemy::resolve_case_insensitive_relative(
            root, "users/alchemy/casedir/renamed.txt", alchemy::CaseResolveMode::full, true);
        require(generic(after_rename) == generic(case_dir / "Renamed.TXT"),
                "case-only rename did not update filename casing: " + generic(after_rename));
        require(read(case_dir / "Renamed.TXT") == "updated", "case-only rename lost content");

        // renamex_np with RENAME_EXCL (0x4) fails with EEXIST on case collision.
        const auto excl_ren = call("_renamex_np", {
            guest_str("/users/alchemy/casedir/other.txt"),
            guest_str("/users/alchemy/casedir/RENAMED.TXT"),
            0x4
        });
        require(excl_ren == UINT64_MAX && current_errno() == 17, "_renamex_np(RENAME_EXCL) did not fail with EEXIST");

        // Case-colliding rename replaces destination with requested casing.
        // Simulate two updates within one filesystem timestamp tick. The guest
        // uses a different spelling of the parent than the cached directory.
        const auto cached_time = std::filesystem::last_write_time(case_dir);
        const auto collide_rc = call("_rename", {guest_str("/users/alchemy/casedir/other.txt"), guest_str("/users/alchemy/casedir/RENAMED.TXT")});
        const auto collide_err = current_errno();
        require(collide_rc == 0,
                "case-colliding _rename failed (rc=" + std::to_string(collide_rc) + ", errno=" + std::to_string(collide_err) + ")");
        std::filesystem::last_write_time(case_dir, cached_time);
        const auto after_collide = alchemy::resolve_case_insensitive_relative(
            root, "users/alchemy/casedir/renamed.txt", alchemy::CaseResolveMode::full, true);
        require(generic(after_collide) == generic(case_dir / "RENAMED.TXT"),
                "case-colliding rename did not take destination casing: " + generic(after_collide));
        require(read(case_dir / "RENAMED.TXT") == "other-data", "case-colliding rename did not replace contents");

#ifndef _WIN32
        // Outside the Alchemy root, Linux stays strictly case-sensitive.
        const auto outside_wrong = generic(outside_dir / "casesensitive.txt");
        const auto outside_fd = call("_open", {guest_str(outside_wrong), 0});
        require(outside_fd == UINT64_MAX && current_errno() == 2,
                "path outside Alchemy root unexpectedly resolved case-insensitively on Linux");
#endif
    }
}

void shebang_launcher_resolution() {
    Scratch temp;
    const auto root = alchemy::create_alchemy_root(temp.base / "root");
    const auto app = root / "Applications" / "SuperTux.app";
    const auto wrapper = app / "Contents" / "MacOS" / "SuperTux";
    const auto real_bin = app / "Contents" / "Resources" / "bin" / "supertux2";
    std::filesystem::create_directories(app / "Contents" / "Resources" / "MacOS");
    write(app / "Contents" / "Info.plist",
          "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
          "<plist version=\"1.0\"><dict>"
          "<key>CFBundleExecutable</key><string>SuperTux</string>"
          "</dict></plist>\n");
    write(real_bin, "fake-macho");
    write(wrapper,
          "#!/bin/sh\n"
          "SUPERTUX_BUNDLE=\"$(echo \"$0\" | sed -e 's/\\/Contents\\/MacOS\\/SuperTux//')\"\n"
          "SUPERTUX_RESOURCES=\"$SUPERTUX_BUNDLE/Contents/Resources\"\n"
          "export \"DYLD_FALLBACK_LIBRARY_PATH=$DYLD_FALLBACK_LIBRARY_PATH:$SUPERTUX_RESOURCES/MacOS\"\n"
          "exec \"$SUPERTUX_RESOURCES/bin/supertux2\"\n");

    alchemy::configure_alchemy_root(root);
    const auto resolved = alchemy::resolve_shebang_launcher(app, {"--renderer", "opengl"}, {"PATH=/usr/bin"});
    alchemy::clear_alchemy_root();
    require(resolved.has_value(), "SuperTux shebang wrapper should resolve from .app bundle directory");
    require(generic(resolved->host_path) == generic(real_bin),
            "shebang resolved wrong binary: " + generic(resolved->host_path));
    require(resolved->arguments.size() == 2 && resolved->arguments[0] == "--renderer" && resolved->arguments[1] == "opengl",
            "shebang wrapper should forward CLI arguments when $@ is omitted");
    bool saw_dyld = false;
    for (const auto& e : resolved->environment) {
        if (e == "DYLD_FALLBACK_LIBRARY_PATH=:/Applications/SuperTux.app/Contents/Resources/MacOS") saw_dyld = true;
    }
    require(saw_dyld, "shebang wrapper did not export DYLD_FALLBACK_LIBRARY_PATH");
    require(resolved->dylib_directories.size() == 1 &&
                generic(resolved->dylib_directories[0]) == generic(app / "Contents" / "Resources" / "MacOS"),
            "shebang wrapper did not surface DYLD_FALLBACK_LIBRARY_PATH as dylib_directories");

    // Non-script file returns nullopt.
    require(!alchemy::resolve_shebang_launcher(real_bin, {}, {}).has_value(), "non-shebang returns nullopt");

    // Legacy SDL2 AIR 1.x metallib detection: synthetic AIR 1.8 MTLB + SDL_Solid_vertex returns true; plain binary returns false.
    require(!alchemy::uses_legacy_sdl2_air1_metallib(real_bin), "plain binary is not SDL2 AIR 1.x");
    {
        std::string blob(256, '\0');
        std::memcpy(blob.data(), "MTLB", 4);
        const std::uint64_t fl_off = 88;
        std::memcpy(blob.data() + 24, &fl_off, 8);
        // Entry: size(4) + NAME(6+17) + VERS(6+8) + ENDT(4) = 45
        const std::uint32_t esz = 45;
        std::memcpy(blob.data() + fl_off + 4, &esz, 4);
        std::size_t p = fl_off + 8;
        std::memcpy(blob.data() + p, "NAME", 4);
        const std::uint16_t nlen = 17;
        std::memcpy(blob.data() + p + 4, &nlen, 2);
        std::memcpy(blob.data() + p + 6, "SDL_Solid_vertex", 17);
        p += 6 + 17;
        std::memcpy(blob.data() + p, "VERS", 4);
        const std::uint16_t vlen = 8;
        std::memcpy(blob.data() + p + 4, &vlen, 2);
        const std::uint16_t air_major = 1, air_minor = 8, msl_major = 1, msl_minor = 1;
        std::memcpy(blob.data() + p + 6, &air_major, 2);
        std::memcpy(blob.data() + p + 8, &air_minor, 2);
        std::memcpy(blob.data() + p + 10, &msl_major, 2);
        std::memcpy(blob.data() + p + 12, &msl_minor, 2);
        p += 6 + 8;
        std::memcpy(blob.data() + p, "ENDT", 4);
        const auto fake_sdl = temp.base / "fake_sdl_game";
        write(fake_sdl, blob);
        require(alchemy::uses_legacy_sdl2_air1_metallib(fake_sdl), "detects embedded SDL2 AIR 1.x MTLB");
        const auto large = std::string(2 * 1024 * 1024 - 109, '\0');
        write(fake_sdl, large + blob);
        require(alchemy::uses_legacy_sdl2_air1_metallib(fake_sdl), "detects a shader name spanning a page");
        blob[fl_off + 8 + 6 + nlen + 6] = 2;
        write(fake_sdl, large + blob);
        require(!alchemy::uses_legacy_sdl2_air1_metallib(fake_sdl), "AIR 2.x leaves the render driver alone");
    }
    require(static_cast<bool>(alchemy::host::process::image_path(alchemy::host::process::current_pid())),
            "host::process::image_path(current_pid) resolves self executable");
}

void ui_server_roundtrip() {
    if (!alchemy::host::net::initialize()) return;
    Scratch temp;
    const auto root = alchemy::create_alchemy_root(temp.base / "root");

    alchemy::UiOptions opts;
    opts.root = root;
    opts.port = 0;
    opts.open_browser = false;
    opts.allow_auto_runtime = false;
    alchemy::UiServer server(opts);
    server.start();
    require(server.port() != 0 && !server.token().empty(), "UiServer bound ephemeral port and generated CSRF token");

    auto http_call = [&](std::string_view req) -> std::string {
        const auto s = alchemy::host::net::open_socket(alchemy::host::net::Family::ipv4, alchemy::host::net::SocketType::stream);
        require(static_cast<bool>(s), "open client socket");
        static_cast<void>(alchemy::host::net::set_blocking(*s, true));
        require(static_cast<bool>(alchemy::host::net::connect(*s, alchemy::host::net::Address::ipv4({127, 0, 0, 1}, server.port()))),
                "connect UiServer");
        static_cast<void>(alchemy::host::net::send(
            *s, std::as_bytes(std::span(req.data(), req.size()))));
        std::string resp;
        std::array<std::uint8_t, 4096> buf{};
        for (;;) {
            const auto n = alchemy::host::net::receive(*s, std::as_writable_bytes(std::span(buf)));
            if (!n || *n == 0) break;
            resp.append(reinterpret_cast<const char*>(buf.data()), *n);
        }
        alchemy::host::net::close_socket(*s);
        return resp;
    };

    const auto page = http_call("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(page.find("200 OK") != std::string::npos && page.find(server.token()) != std::string::npos,
            "UiServer serves HTML page with embedded session token");

    const auto status = http_call("GET /api/status HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(status.find("200 OK") != std::string::npos && status.find("\"initialized\":true") != std::string::npos,
            "GET /api/status reports initialized root");

    const std::string env_body = "{\"action\":\"set\",\"key\":\"SDL_RENDER_DRIVER\",\"value\":\"opengl\"}";
    const auto forbidden = http_call("POST /api/env HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: " +
                                     std::to_string(env_body.size()) + "\r\nConnection: close\r\n\r\n" + env_body);
    require(forbidden.find("403 Forbidden") != std::string::npos, "POST without CSRF token must return 403");

    const auto saved = http_call("POST /api/env HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Alchemy-Token: " + server.token() +
                                 "\r\nContent-Length: " + std::to_string(env_body.size()) +
                                 "\r\nConnection: close\r\n\r\n" + env_body);
    require(saved.find("200 OK") != std::string::npos, "POST /api/env with token succeeds");

    const auto env_list = http_call("GET /api/env HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(env_list.find("SDL_RENDER_DRIVER") != std::string::npos && env_list.find("opengl") != std::string::npos,
            "GET /api/env returns saved override");

    // Install a minimal Godot-like bundle into the bottle and verify recipe, profile, and diagnostics APIs.
    const auto fake_app = root / "Applications" / "Godot.app";
    write(fake_app / "Contents" / "Info.plist",
          "<?xml version=\"1.0\" encoding=\"UTF-8\"?><plist version=\"1.0\"><dict>"
          "<key>CFBundleIdentifier</key><string>org.godotengine.godot</string>"
          "<key>CFBundleName</key><string>Godot</string>"
          "<key>CFBundleExecutable</key><string>Godot</string>"
          "<key>CFBundleShortVersionString</key><string>4.7</string>"
          "</dict></plist>\n");
    write(fake_app / "Contents" / "MacOS" / "Godot", "stub");

    const auto update = make_extracted_app(temp.base, "Godot.app");
    const auto install_body = "{\"path\":\"" + generic(update) + "\"}";
    const auto refused = http_call("POST /api/install HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Alchemy-Token: " +
                                   server.token() + "\r\nContent-Length: " + std::to_string(install_body.size()) +
                                   "\r\nConnection: close\r\n\r\n" + install_body);
    require(refused.find("400 Bad Request") != std::string::npos && refused.find("--replace") != std::string::npos &&
                read(fake_app / "Contents" / "MacOS" / "Godot") == "stub",
            "desktop install must explicitly request replacement");

    const auto apps_resp = http_call("GET /api/apps HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(apps_resp.find("200 OK") != std::string::npos &&
                apps_resp.find("\"id\":\"godot\"") != std::string::npos &&
                apps_resp.find("\"tier\":\"verified\"") != std::string::npos,
            "GET /api/apps attaches matched compatibility recipe");

    const std::string prof_body =
        "{\"app\":\"Godot.app\",\"preset\":\"vulkan\",\"args\":\"--project-manager\",\"env_text\":\"FOO=bar\\nBAZ=1\",\"use_recipe\":true}";
    const auto prof_save = http_call("POST /api/profile HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Alchemy-Token: " +
                                     server.token() + "\r\nContent-Length: " + std::to_string(prof_body.size()) +
                                     "\r\nConnection: close\r\n\r\n" + prof_body);
    require(prof_save.find("200 OK") != std::string::npos, "POST /api/profile saves per-app profile");

    const auto apps_after = http_call("GET /api/apps HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(apps_after.find("\"preset\":\"vulkan\"") != std::string::npos &&
                apps_after.find("--project-manager") != std::string::npos &&
                apps_after.find("\"customized\":true") != std::string::npos,
            "GET /api/apps reflects saved per-app profile");

    const auto diag = http_call("GET /api/diagnostics?app=Godot.app HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    require(diag.find("200 OK") != std::string::npos &&
                diag.find("Alchemy Diagnostics Report") != std::string::npos &&
                diag.find("Matched Recipe: godot") != std::string::npos,
            "GET /api/diagnostics returns diagnostic bundle");

    const auto prev_no_upd = alchemy::host::process::environment("ALCHEMY_NO_UPDATE_CHECK");
    static_cast<void>(alchemy::host::process::set_environment("ALCHEMY_NO_UPDATE_CHECK", std::string_view("1")));
    const auto upd = http_call("GET /api/updates?force=1 HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    static_cast<void>(alchemy::host::process::set_environment(
        "ALCHEMY_NO_UPDATE_CHECK", prev_no_upd ? std::optional<std::string_view>(*prev_no_upd) : std::nullopt));
    require(upd.find("200 OK") != std::string::npos && upd.find("\"update_available\":false") != std::string::npos,
            "GET /api/updates respects ALCHEMY_NO_UPDATE_CHECK");

    const auto prev_cloak = alchemy::host::process::environment("ALCHEMY_GUI_CLOAK");
    static_cast<void>(alchemy::host::process::set_environment("ALCHEMY_GUI_CLOAK", std::string_view("1")));
    const std::string browse_body = "{\"mode\":\"folder\"}";
    const auto browse_resp = http_call("POST /api/browse HTTP/1.1\r\nHost: 127.0.0.1\r\nX-Alchemy-Token: " +
                                       server.token() + "\r\nContent-Length: " + std::to_string(browse_body.size()) +
                                       "\r\nConnection: close\r\n\r\n" + browse_body);
    static_cast<void>(alchemy::host::process::set_environment(
        "ALCHEMY_GUI_CLOAK", prev_cloak ? std::optional<std::string_view>(*prev_cloak) : std::nullopt));
    require(browse_resp.find("501 Not Implemented") != std::string::npos,
            "POST /api/browse returns 501 when cloaked");

    server.stop();
}

void app_profiles_and_recipes() {
    Scratch temp;
    const auto root = alchemy::create_alchemy_root(temp.base / "root");

    const auto r_godot = alchemy::match_app_recipe("org.godotengine.godot", "Godot.app", "Godot");
    require(r_godot && r_godot->id == "godot" && r_godot->tier == "verified", "matches Godot recipe");
    const auto r_tux = alchemy::match_app_recipe("org.supertuxproject.supertux2", "SuperTux.app", "SuperTux");
    require(r_tux && r_tux->id == "supertux" && r_tux->recommended_preset == "opengl", "matches SuperTux recipe");
    const auto r_vsc = alchemy::match_app_recipe("com.microsoft.VSCode", "Visual Studio Code.app", "Code");
    require(r_vsc && r_vsc->id == "vscode" && !r_vsc->default_args.empty(), "matches VS Code recipe with sandbox flags");
    const auto r_none = alchemy::match_app_recipe("com.example.unknown", "Unknown.app", "Unknown");
    require(!r_none, "unknown bundle returns no recipe");

    const auto split = alchemy::split_launch_args("--foo \"hello world\" 'single arg' --flag=1");
    require(split.size() == 4 && split[1] == "hello world" && split[2] == "single arg", "split_launch_args handles quotes");

    alchemy::InstalledApp tux;
    tux.bundle_name = "SuperTux.app";
    tux.display_name = "SuperTux";
    tux.identifier = "org.supertuxproject.supertux2";
    const auto default_eff = alchemy::resolve_effective_launch(root, tux);
    require(default_eff.preset == "opengl" && !default_eff.env.empty(), "recipe default preset applies when uncustomized");

    alchemy::AppProfile prof;
    prof.preset = "vulkan";
    prof.args = "--window \"my level\"";
    prof.env = {{"CUSTOM_KEY", "42"}};
    prof.use_recipe = false;
    alchemy::write_app_profile(root, tux.bundle_name, prof);
    const auto loaded = alchemy::read_app_profile(root, tux.bundle_name);
    require(loaded.customized && loaded.preset == "vulkan" && loaded.args == prof.args &&
                !loaded.use_recipe && loaded.env.size() == 1 && loaded.env[0].first == "CUSTOM_KEY",
            "app profile persists cleanly across read/write");

    const auto custom_eff = alchemy::resolve_effective_launch(root, tux);
    require(custom_eff.preset == "vulkan" && custom_eff.arguments.size() == 2 &&
                custom_eff.arguments[1] == "my level" && custom_eff.env.size() == 1,
            "customized profile overrides recipe defaults");

    const auto merged = alchemy::merge_environment_overrides({"A=1", "CUSTOM_KEY=0"}, custom_eff.env);
    require(merged.size() == 2 && merged[1] == "CUSTOM_KEY=42", "merge_environment_overrides updates existing key in place");

    require(alchemy::reset_app_profile(root, tux.bundle_name), "reset_app_profile removes saved file");
    require(!alchemy::read_app_profile(root, tux.bundle_name).customized, "profile returns to default after reset");
}

} // namespace

int main() {
    try {
        unconfigured_paths_unchanged();
        inferred_install_and_resolution();
        replacement_preserves_installed_bundle_on_failure();
        link_list_install();
        runtime_links_and_system_directories(); runtime_links_shared_between_processes();
        runtime_discovery_and_bottle_cli();
        native_zip_and_pkg_install();
        case_insensitive_root_lookups();
        shebang_launcher_resolution();
        app_profiles_and_recipes();
        ui_server_roundtrip();
        unconfigured_paths_unchanged();
        std::cout << "Alchemy install tests passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
