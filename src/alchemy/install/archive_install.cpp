// Native cross-platform package installation for `alchemy install`:
//   - .app directory (delegates directly to install_app)
//   - .zip archive (in-tree DEFLATE + CRC-32 + Unix S_IFLNK symlink recovery)
//   - .pkg installer (in-tree XAR + gzip/bzip2/pbzx + CPIO odc/newc/binary)
//   - .dmg disk image (cross-platform 7z/7zz extraction + HFS+/APFS link recovery)
// Pure C++20, zero OS headers (uses host::files / host::process / host::system).

#include "alchemy/alchemy_root.hpp"
#include "alchemy/darwin/compression/bzip2.hpp"
#include "alchemy/darwin/compression/xar.hpp"
#include "alchemy/darwin/compression/zlib_codec.hpp"
#include "alchemy/host/files.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/host/system.hpp"
#include "alchemy/install/install_internal.hpp"
#include "alchemy/path.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace alchemy {
namespace {

using install_detail::generic_text;
using install_detail::normalize_relative;

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error("alchemy install: " + message);
}

std::string ascii_lower(std::string_view text) {
    std::string out(text);
    for (auto& c : out) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return out;
}

std::uint16_t read_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}
std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(read_le32(p)) | (static_cast<std::uint64_t>(read_le32(p + 4)) << 32);
}
std::uint16_t read_be16(const std::uint8_t* p) noexcept {
    return (static_cast<std::uint16_t>(p[0]) << 8) | static_cast<std::uint16_t>(p[1]);
}
std::uint64_t read_be64(const std::uint8_t* p) noexcept {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}

std::vector<std::uint8_t> read_all_bytes(const std::filesystem::path& path, std::uint64_t max_bytes = 2ULL * 1024 * 1024 * 1024) {
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) fail("cannot open archive: " + generic_text(path));
    const auto len = input.tellg();
    if (len < 0 || static_cast<std::uint64_t>(len) > max_bytes)
        fail("archive exceeds supported in-memory size: " + generic_text(path));
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(len));
    input.seekg(0);
    if (len > 0 && !input.read(reinterpret_cast<char*>(bytes.data()), len))
        fail("truncated read on archive: " + generic_text(path));
    return bytes;
}

struct StagingDir {
    std::filesystem::path path;
    StagingDir() {
        const auto tmp = host::system::known_directory(host::system::Directory::temporary);
        const auto base = tmp ? utf8_path(*tmp) : std::filesystem::temp_directory_path();
        static std::uint64_t seq = 0;
        const auto name = "alchemy-pkg-" + std::to_string(host::process::current_pid()) + "-" + std::to_string(++seq);
        path = base / name;
        static_cast<void>(host::files::remove_tree(path_utf8(path)));
        std::filesystem::create_directories(path);
    }
    ~StagingDir() {
        static_cast<void>(host::files::remove_tree(path_utf8(path)));
    }
    StagingDir(const StagingDir&) = delete;
    StagingDir& operator=(const StagingDir&) = delete;
};

struct PipedOutput {
    std::uint32_t exit_code{};
    std::vector<std::uint8_t> out;
    std::string err;
};

PipedOutput run_piped(std::string_view program, const std::vector<std::string>& args,
                      std::span<const std::uint8_t> stdin_bytes = {}) {
    auto spawned = host::process::spawn_piped(program, args);
    if (!spawned) fail("failed to start '" + std::string(program) + "': " + std::string(host::name(spawned.error())));
    auto p = *spawned;
    struct CloseGuard {
        host::process::Piped& piped;
        ~CloseGuard() {
            if (piped.input) host::close(piped.input);
            if (piped.output) host::close(piped.output);
            if (piped.error) host::close(piped.error);
            if (piped.process) host::close(piped.process);
        }
    } guard{p};

    std::thread writer([&] {
        std::size_t off = 0;
        while (off < stdin_bytes.size()) {
            const auto chunk = std::span(reinterpret_cast<const std::byte*>(stdin_bytes.data() + off),
                                         stdin_bytes.size() - off);
            const auto written = host::files::write(p.input, chunk);
            if (!written || *written == 0) break;
            off += *written;
        }
        host::close(p.input);
        p.input = {};
    });

    std::vector<std::uint8_t> err_bytes;
    std::thread err_reader([&] {
        std::array<std::byte, 8192> buf{};
        for (;;) {
            const auto n = host::files::read(p.error, buf);
            if (!n || *n == 0) break;
            const auto* raw = reinterpret_cast<const std::uint8_t*>(buf.data());
            err_bytes.insert(err_bytes.end(), raw, raw + *n);
        }
    });

    PipedOutput result;
    std::array<std::byte, 65536> buf{};
    for (;;) {
        const auto n = host::files::read(p.output, buf);
        if (!n || *n == 0) break;
        const auto* raw = reinterpret_cast<const std::uint8_t*>(buf.data());
        result.out.insert(result.out.end(), raw, raw + *n);
    }

    writer.join();
    err_reader.join();
    result.err.assign(reinterpret_cast<const char*>(err_bytes.data()), err_bytes.size());
    const auto code = host::process::wait_exit(p.process);
    if (!code) fail("wait_exit failed for '" + std::string(program) + "'");
    result.exit_code = *code;
    return result;
}

std::optional<std::filesystem::path> find_executable_in_path(std::initializer_list<std::string_view> names) {
    const auto path_env = host::process::environment("PATH");
    if (!path_env || path_env->empty()) return std::nullopt;
#ifdef _WIN32
    constexpr char sep = ';';
#else
    constexpr char sep = ':';
#endif
    std::error_code ec;
    std::size_t pos = 0;
    while (pos <= path_env->size()) {
        const auto next = path_env->find(sep, pos);
        const auto dir_str = std::string_view(*path_env).substr(pos, next == std::string_view::npos ? std::string_view::npos : next - pos);
        if (!dir_str.empty()) {
            const auto dir = utf8_path(dir_str);
            for (const auto name : names) {
                const auto candidate = dir / utf8_path(name);
                if (std::filesystem::is_regular_file(candidate, ec)) return candidate;
            }
        }
        if (next == std::string_view::npos) break;
        pos = next + 1;
    }
    return std::nullopt;
}

std::optional<std::filesystem::path> locate_seven_zip(const std::optional<std::filesystem::path>& explicit_path) {
    std::error_code ec;
    if (explicit_path && !explicit_path->empty()) {
        if (std::filesystem::is_regular_file(*explicit_path, ec)) return *explicit_path;
        fail("7-Zip executable not found at " + generic_text(*explicit_path));
    }
    if (const auto env = host::process::environment("ALCHEMY_7Z"); env && !env->empty()) {
        const auto p = utf8_path(*env);
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    if (const auto exe = host::process::image_path(host::process::current_pid()); exe && !exe->empty()) {
        const auto exe_dir = utf8_path(*exe).parent_path();
#ifdef _WIN32
        for (const auto* rel : {"tools/7z.exe", "tools/7zz.exe", "7z.exe", "7zz.exe"}) {
#else
        for (const auto* rel : {"tools/7zz", "tools/7z", "7zz", "7z"}) {
#endif
            const auto p = exe_dir / utf8_path(rel);
            if (std::filesystem::is_regular_file(p, ec)) return p;
        }
    }
#ifdef _WIN32
    if (const auto found = find_executable_in_path({"7z.exe", "7zz.exe"})) return found;
    for (const auto* fixed : {"C:\\Program Files\\7-Zip\\7z.exe", "C:\\Program Files (x86)\\7-Zip\\7z.exe"}) {
        const auto p = utf8_path(fixed);
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
#else
    if (const auto found = find_executable_in_path({"7zz", "7z"})) return found;
    for (const auto* fixed : {"/usr/bin/7zz", "/usr/bin/7z", "/usr/local/bin/7zz", "/usr/local/bin/7z"}) {
        const auto p = utf8_path(fixed);
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
#endif
    return std::nullopt;
}

std::optional<std::filesystem::path> locate_xz() {
#ifdef _WIN32
    return find_executable_in_path({"xz.exe"});
#else
    if (const auto found = find_executable_in_path({"xz"})) return found;
    std::error_code ec;
    for (const auto* fixed : {"/usr/bin/xz", "/usr/local/bin/xz"}) {
        const auto p = utf8_path(fixed);
        if (std::filesystem::is_regular_file(p, ec)) return p;
    }
    return std::nullopt;
#endif
}

std::optional<std::string> clean_archive_path(std::string_view raw) {
    std::string text(raw);
    for (auto& c : text) if (c == '\\') c = '/';
    while (!text.empty() && text.front() == '/') text.erase(text.begin());
    while (text.starts_with("./")) text.erase(0, 2);
    if (text == "." || text.empty()) return std::string{};
    if (text.find('\0') != std::string::npos) return std::nullopt;
    return normalize_relative(text);
}

void write_staged_file(const std::filesystem::path& base, const std::string& rel, std::span<const std::uint8_t> data) {
    const auto dest = (base / utf8_path(rel)).make_preferred();
    std::filesystem::create_directories(dest.parent_path());
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    if (!out) fail("cannot write extracted file: " + rel);
    if (!data.empty()) {
        out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        if (!out) fail("write failed on extracted file: " + rel);
    }
}

struct ExtractedBundle {
    std::filesystem::path app_dir;
    std::string prefix;  // relative prefix inside staging dir ("Foo.app" or "Applications/Foo.app")
};

ExtractedBundle select_staged_bundle(const std::filesystem::path& stage_root,
                                     const std::optional<std::string>& app_selector) {
    std::vector<ExtractedBundle> found;
    std::error_code ec;
    std::function<void(const std::filesystem::path&, const std::string&, int)> scan =
        [&](const std::filesystem::path& dir, const std::string& rel, int depth) {
            if (depth > 4) return;
            for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
                if (!entry.is_directory(ec)) continue;
                const auto name = generic_text(entry.path().filename());
                if (name == "__MACOSX") continue;
                const auto child_rel = rel.empty() ? name : rel + "/" + name;
                if (ascii_lower(entry.path().extension().generic_string()) == ".app" &&
                    std::filesystem::is_regular_file(entry.path() / "Contents" / "Info.plist", ec)) {
                    found.push_back({entry.path(), child_rel});
                    continue;   // don't descend into nested helper .app bundles inside a top-level .app
                }
                scan(entry.path(), child_rel, depth + 1);
            }
        };
    scan(stage_root, {}, 0);
    std::sort(found.begin(), found.end(), [](const ExtractedBundle& a, const ExtractedBundle& b) {
        return a.prefix < b.prefix;
    });
    if (app_selector && !app_selector->empty()) {
        const auto want = ascii_lower(*app_selector);
        const auto want_app = want.ends_with(".app") ? want : want + ".app";
        std::vector<ExtractedBundle> filtered;
        for (const auto& b : found) {
            const auto name = ascii_lower(generic_text(b.app_dir.filename()));
            if (name == want || name == want_app) filtered.push_back(b);
        }
        found = std::move(filtered);
    }
    if (found.empty()) fail("no .app bundle with Contents/Info.plist found in archive");
    if (found.size() > 1) {
        std::string names;
        for (const auto& b : found) {
            if (!names.empty()) names += ", ";
            names += generic_text(b.app_dir.filename());
        }
        fail("multiple .app bundles found (" + names + "); pass --app <name> to select one");
    }
    return found.front();
}

std::optional<std::filesystem::path> write_bundle_links(const std::filesystem::path& stage_dir,
                                                        const std::string& bundle_prefix,
                                                        const std::vector<std::pair<std::string, std::string>>& links) {
    const std::string match_prefix = bundle_prefix + "/";
    std::vector<std::pair<std::string, std::string>> filtered;
    for (const auto& [path, target] : links) {
        if (path.starts_with(match_prefix)) {
            filtered.emplace_back(path.substr(match_prefix.size()), target);
        }
    }
    if (filtered.empty()) return std::nullopt;
    const auto list_path = stage_dir / "recovered-links.tsv";
    std::ofstream out(list_path, std::ios::binary | std::ios::trunc);
    if (!out) fail("cannot write recovered link list");
    out << "# links recovered natively by alchemy install\n";
    for (const auto& [rel, target] : filtered) out << rel << '\t' << target << '\n';
    if (!out) fail("cannot flush recovered link list");
    return list_path;
}

// ---- .zip native extractor ---------------------------------------------------

InstallResult install_zip(const InstallOptions& options, std::ostream& log) {
    const auto bytes = read_all_bytes(options.source);
    if (bytes.size() < 22) fail("file is too small to be a .zip archive");

    // Locate EOCD (0x06054b50) scanning backwards up to 65535-byte comment.
    const std::size_t min_eocd = bytes.size() > 65557 ? bytes.size() - 65557 : 0;
    std::size_t eocd = std::string::npos;
    for (std::size_t pos = bytes.size() - 22;; --pos) {
        if (read_le32(bytes.data() + pos) == 0x06054b50U) {
            const std::uint16_t comment_len = read_le16(bytes.data() + pos + 20);
            if (pos + 22 + comment_len == bytes.size()) {
                eocd = pos;
                break;
            }
        }
        if (pos == min_eocd) break;
    }
    if (eocd == std::string::npos) fail("cannot locate ZIP End of Central Directory");

    std::uint64_t cd_entries = read_le16(bytes.data() + eocd + 10);
    std::uint64_t cd_size = read_le32(bytes.data() + eocd + 12);
    std::uint64_t cd_offset = read_le32(bytes.data() + eocd + 16);

    // Handle ZIP64 EOCD locator (0x07064b50) immediately preceding EOCD.
    if (eocd >= 20 && read_le32(bytes.data() + eocd - 20) == 0x07064b50U) {
        const std::uint64_t z64_off = read_le64(bytes.data() + eocd - 12);
        if (z64_off + 56 <= bytes.size() && read_le32(bytes.data() + z64_off) == 0x06064b50U) {
            cd_entries = read_le64(bytes.data() + z64_off + 32);
            cd_size = read_le64(bytes.data() + z64_off + 40);
            cd_offset = read_le64(bytes.data() + z64_off + 48);
        }
    }
    if (cd_offset > bytes.size() || cd_size > bytes.size() - cd_offset)
        fail("ZIP Central Directory lies outside the file");

    StagingDir stage;
    const auto extract_root = stage.path / "extract";
    std::filesystem::create_directories(extract_root);
    std::vector<std::pair<std::string, std::string>> links;

    std::size_t pos = static_cast<std::size_t>(cd_offset);
    const std::size_t cd_end = static_cast<std::size_t>(cd_offset + cd_size);
    for (std::uint64_t i = 0; i < cd_entries && pos + 46 <= cd_end; ++i) {
        if (read_le32(bytes.data() + pos) != 0x02014b50U) fail("corrupt ZIP Central Directory entry");
        const std::uint16_t version_made_by = read_le16(bytes.data() + pos + 4);
        const std::uint16_t method = read_le16(bytes.data() + pos + 10);
        const std::uint32_t expected_crc = read_le32(bytes.data() + pos + 16);
        std::uint64_t comp_size = read_le32(bytes.data() + pos + 20);
        std::uint64_t uncomp_size = read_le32(bytes.data() + pos + 24);
        const std::uint16_t name_len = read_le16(bytes.data() + pos + 28);
        const std::uint16_t extra_len = read_le16(bytes.data() + pos + 30);
        const std::uint16_t comment_len = read_le16(bytes.data() + pos + 32);
        const std::uint32_t ext_attr = read_le32(bytes.data() + pos + 38);
        std::uint64_t local_off = read_le32(bytes.data() + pos + 42);
        if (pos + 46 + name_len + extra_len + comment_len > cd_end) fail("truncated ZIP Central Directory entry");

        const std::string_view raw_name(reinterpret_cast<const char*>(bytes.data() + pos + 46), name_len);
        // Parse ZIP64 extra field (tag 0x0001) if any 32-bit field is sentinel 0xFFFFFFFF.
        const std::size_t extra_start = pos + 46 + name_len;
        std::size_t epos = extra_start;
        while (epos + 4 <= extra_start + extra_len) {
            const std::uint16_t tag = read_le16(bytes.data() + epos);
            const std::uint16_t sz = read_le16(bytes.data() + epos + 2);
            epos += 4;
            if (epos + sz > extra_start + extra_len) break;
            if (tag == 0x0001U) {
                std::size_t z = epos;
                if (uncomp_size == 0xFFFFFFFFULL && z + 8 <= epos + sz) { uncomp_size = read_le64(bytes.data() + z); z += 8; }
                if (comp_size == 0xFFFFFFFFULL && z + 8 <= epos + sz) { comp_size = read_le64(bytes.data() + z); z += 8; }
                if (local_off == 0xFFFFFFFFULL && z + 8 <= epos + sz) { local_off = read_le64(bytes.data() + z); z += 8; }
            }
            epos += sz;
        }
        pos += 46 + name_len + extra_len + comment_len;

        if (raw_name.empty()) continue;
        const bool trailing_slash = raw_name.back() == '/';
        const auto rel = clean_archive_path(raw_name);
        if (!rel) fail("ZIP entry escapes archive root: " + std::string(raw_name));
        if (rel->empty() || *rel == "__MACOSX" || rel->starts_with("__MACOSX/")) continue;

        const bool is_unix = (version_made_by >> 8) == 3 || (version_made_by >> 8) == 19;
        const std::uint32_t unix_mode = ext_attr >> 16;
        const bool is_symlink = (is_unix || (unix_mode != 0)) && ((unix_mode & 0170000U) == 0120000U);
        const bool is_dir = trailing_slash || ((unix_mode & 0170000U) == 0040000U);
        if (is_dir && !is_symlink) {
            std::filesystem::create_directories((extract_root / utf8_path(*rel)).make_preferred());
            continue;
        }

        if (local_off + 30 > bytes.size() || read_le32(bytes.data() + local_off) != 0x04034b50U)
            fail("invalid ZIP local file header for " + *rel);
        const std::uint16_t local_name_len = read_le16(bytes.data() + local_off + 26);
        const std::uint16_t local_extra_len = read_le16(bytes.data() + local_off + 28);
        const std::uint64_t data_off = local_off + 30 + local_name_len + local_extra_len;
        if (data_off > bytes.size() || comp_size > bytes.size() - data_off)
            fail("ZIP entry data truncated: " + *rel);
        const std::span<const std::uint8_t> comp(bytes.data() + data_off, static_cast<std::size_t>(comp_size));

        std::vector<std::uint8_t> payload;
        if (method == 0) {
            payload.assign(comp.begin(), comp.end());
        } else if (method == 8) {
            auto inflated = export_fill::inflate_raw(comp, static_cast<std::size_t>(uncomp_size) + 1);
            if (inflated.status != export_fill::InflateStatus::ok)
                fail("DEFLATE decompression failed for ZIP entry: " + *rel);
            payload = std::move(inflated.output);
        } else {
            fail("unsupported ZIP compression method " + std::to_string(method) + " for " + *rel);
        }
        if (payload.size() != uncomp_size) fail("ZIP entry size mismatch for " + *rel);
        if (export_fill::crc32_update(0, payload) != expected_crc)
            fail("ZIP CRC-32 mismatch for " + *rel);

        if (is_symlink) {
            std::string target(reinterpret_cast<const char*>(payload.data()), payload.size());
            if (target.empty() || target.find('\0') != std::string::npos)
                fail("invalid symlink target in ZIP entry: " + *rel);
            links.emplace_back(*rel, std::move(target));
        } else {
            write_staged_file(extract_root, *rel, payload);
        }
    }

    const auto bundle = select_staged_bundle(extract_root, options.app_name);
    log << "Archive: " << generic_text(options.source) << " -> " << bundle.prefix << '\n';
    InstallOptions app_opts = options;
    app_opts.source = bundle.app_dir;
    if (!app_opts.links) app_opts.links = write_bundle_links(stage.path, bundle.prefix, links);
    return install_app(app_opts, log);
}

// ---- .pkg (XAR + gzip/bzip2/pbzx + CPIO) native extractor --------------------

std::vector<std::uint8_t> decompress_gzip_all(std::span<const std::uint8_t> input) {
    std::vector<std::uint8_t> out;
    std::size_t offset = 0;
    while (offset < input.size()) {
        export_fill::InflateStream stream(export_fill::Wrapper::gzip);
        const auto res = stream.feed(input.subspan(offset));
        if (res.status != export_fill::InflateStream::Status::end)
            fail("gzip decompression failed in .pkg Payload: " + std::string(stream.message()));
        auto& chunk = stream.output();
        out.insert(out.end(), chunk.begin(), chunk.end());
        if (res.consumed == 0) break;
        offset += res.consumed;
    }
    return out;
}

std::vector<std::uint8_t> decompress_xz_chunk(std::span<const std::uint8_t> chunk,
                                              const std::optional<std::filesystem::path>& seven_zip_opt) {
    if (const auto xz = locate_xz()) {
        const auto res = run_piped(path_utf8(*xz), {"-dc"}, chunk);
        if (res.exit_code == 0) return res.out;
    }
    if (const auto sz = locate_seven_zip(seven_zip_opt)) {
        const auto res = run_piped(path_utf8(*sz), {"x", "-txz", "-si", "-so"}, chunk);
        if (res.exit_code == 0) return res.out;
    }
    fail("XZ-compressed pbzx .pkg Payload requires `xz` or `7z` on PATH (or --7z)");
}

std::vector<std::uint8_t> decode_pkg_payload(std::span<const std::uint8_t> raw,
                                             const std::optional<std::filesystem::path>& seven_zip_opt) {
    if (raw.size() >= 2 && raw[0] == 0x1F && raw[1] == 0x8B) {
        return decompress_gzip_all(raw);
    }
    if (raw.size() >= 3 && raw[0] == 'B' && raw[1] == 'Z' && raw[2] == 'h') {
        auto decoded = gui::completion_kit::bzip2::decode(raw);
        if (decoded.error != gui::completion_kit::bzip2::Error::none)
            fail("bzip2 decompression failed in .pkg Payload: " + decoded.message);
        return std::move(decoded.output);
    }
    if (raw.size() >= 12 && std::memcmp(raw.data(), "pbzx", 4) == 0) {
        std::vector<std::uint8_t> out;
        std::size_t pos = 12; // 4-byte "pbzx" + 8-byte flags/chunk_size
        while (pos + 16 <= raw.size()) {
            const std::uint64_t uncomp_len = read_be64(raw.data() + pos);
            const std::uint64_t comp_len = read_be64(raw.data() + pos + 8);
            pos += 16;
            if (comp_len > raw.size() - pos) fail("truncated pbzx chunk in .pkg Payload");
            const auto chunk = raw.subspan(pos, static_cast<std::size_t>(comp_len));
            pos += static_cast<std::size_t>(comp_len);
            if (comp_len == uncomp_len) {
                out.insert(out.end(), chunk.begin(), chunk.end());
            } else if (chunk.size() >= 6 && chunk[0] == 0xFD && chunk[1] == '7' && chunk[2] == 'z' &&
                       chunk[3] == 'X' && chunk[4] == 'Z' && chunk[5] == 0x00) {
                auto decomp = decompress_xz_chunk(chunk, seven_zip_opt);
                out.insert(out.end(), decomp.begin(), decomp.end());
            } else {
                fail("unsupported pbzx compression format in .pkg Payload");
            }
        }
        return out;
    }
    return {raw.begin(), raw.end()};
}

std::uint64_t parse_octal(std::string_view text) {
    std::uint64_t value = 0;
    for (char c : text) {
        if (c < '0' || c > '7') fail("invalid octal field in CPIO header");
        value = (value << 3) | static_cast<std::uint64_t>(c - '0');
    }
    return value;
}

std::uint64_t parse_hex(std::string_view text) {
    std::uint64_t value = 0;
    for (char c : text) {
        value <<= 4;
        if (c >= '0' && c <= '9') value |= static_cast<std::uint64_t>(c - '0');
        else if (c >= 'a' && c <= 'f') value |= static_cast<std::uint64_t>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= static_cast<std::uint64_t>(c - 'A' + 10);
        else fail("invalid hex field in CPIO header");
    }
    return value;
}

void extract_cpio(std::span<const std::uint8_t> cpio,
                  const std::filesystem::path& extract_root,
                  const std::string& path_prefix,
                  std::vector<std::pair<std::string, std::string>>& links) {
    std::size_t pos = 0;
    while (pos + 6 <= cpio.size()) {
        std::uint32_t mode = 0;
        std::uint64_t name_size = 0;
        std::uint64_t file_size = 0;
        std::size_t align = 1;
        if (std::memcmp(cpio.data() + pos, "070707", 6) == 0) {
            if (pos + 76 > cpio.size()) fail("truncated CPIO odc header");
            const auto field = [&](std::size_t off, std::size_t len) {
                return std::string_view(reinterpret_cast<const char*>(cpio.data() + pos + off), len);
            };
            mode = static_cast<std::uint32_t>(parse_octal(field(18, 6)));
            name_size = parse_octal(field(59, 6));
            file_size = parse_octal(field(65, 11));
            pos += 76;
            align = 1;
        } else if (std::memcmp(cpio.data() + pos, "070701", 6) == 0 ||
                   std::memcmp(cpio.data() + pos, "070702", 6) == 0) {
            if (pos + 110 > cpio.size()) fail("truncated CPIO newc header");
            const auto field = [&](std::size_t off, std::size_t len) {
                return std::string_view(reinterpret_cast<const char*>(cpio.data() + pos + off), len);
            };
            mode = static_cast<std::uint32_t>(parse_hex(field(14, 8)));
            file_size = parse_hex(field(54, 8));
            name_size = parse_hex(field(94, 8));
            pos += 110;
            align = 4;
        } else if (read_le16(cpio.data() + pos) == 070707U || read_be16(cpio.data() + pos) == 070707U) {
            if (pos + 26 > cpio.size()) fail("truncated CPIO binary header");
            const bool le = read_le16(cpio.data() + pos) == 070707U;
            const auto u16 = [&](std::size_t off) { return le ? read_le16(cpio.data() + pos + off) : read_be16(cpio.data() + pos + off); };
            mode = u16(6);
            name_size = u16(20);
            file_size = (static_cast<std::uint64_t>(u16(22)) << 16) | u16(24);
            pos += 26;
            align = 2;
        } else {
            if (pos == 0) fail("unrecognized CPIO magic in .pkg Payload");
            break;
        }

        if (name_size == 0 || name_size > cpio.size() - pos) fail("truncated CPIO entry name");
        std::string_view raw_name(reinterpret_cast<const char*>(cpio.data() + pos), static_cast<std::size_t>(name_size));
        while (!raw_name.empty() && raw_name.back() == '\0') raw_name.remove_suffix(1);
        pos += static_cast<std::size_t>(name_size);
        if (align > 1) pos = (pos + align - 1) & ~(align - 1);

        if (raw_name == "TRAILER!!!") break;
        if (file_size > cpio.size() - pos) fail("truncated CPIO entry data for " + std::string(raw_name));
        const auto data = cpio.subspan(pos, static_cast<std::size_t>(file_size));
        pos += static_cast<std::size_t>(file_size);
        if (align > 1) pos = (pos + align - 1) & ~(align - 1);

        const std::string full_raw = path_prefix.empty() ? std::string(raw_name) : path_prefix + "/" + std::string(raw_name);
        const auto rel = clean_archive_path(full_raw);
        if (!rel) fail("CPIO entry escapes archive root: " + std::string(raw_name));
        if (rel->empty()) continue;

        const std::uint32_t kind = mode & 0170000U;
        if (kind == 0120000U) {
            std::string target(reinterpret_cast<const char*>(data.data()), data.size());
            links.emplace_back(*rel, std::move(target));
        } else if (kind == 0040000U) {
            std::filesystem::create_directories((extract_root / utf8_path(*rel)).make_preferred());
        } else if (kind == 0100000U) {
            write_staged_file(extract_root, *rel, data);
        }
    }
}

std::string parse_package_info_location(const gui::completion_kit::xar::Archive& archive,
                                        const gui::completion_kit::xar::Node& payload_node) {
    // Check sibling PackageInfo for install-location="/Applications/Foo.app"
    const auto payload_path = payload_node.path();
    const auto slash = payload_path.rfind('/');
    const std::string info_path = (slash == std::string::npos ? std::string() : payload_path.substr(0, slash + 1)) + "PackageInfo";
    for (const auto* node : archive.all()) {
        if (node->path() != info_path) continue;
        std::string err;
        bool unsupported = false;
        const auto bytes = gui::completion_kit::xar::extract(archive, *node, err, unsupported);
        if (!bytes) return {};
        const std::string_view xml(reinterpret_cast<const char*>(bytes->data()), bytes->size());
        constexpr std::string_view attr = "install-location=\"";
        const auto at = xml.find(attr);
        if (at == std::string_view::npos) return {};
        const auto start = at + attr.size();
        const auto end = xml.find('"', start);
        if (end == std::string_view::npos) return {};
        std::string loc(xml.substr(start, end - start));
        if (ascii_lower(loc).ends_with(".app")) {
            const auto cleaned = clean_archive_path(loc);
            if (cleaned) return *cleaned;
        }
    }
    return {};
}

InstallResult install_pkg(const InstallOptions& options, std::ostream& log) {
    const auto bytes = read_all_bytes(options.source);
    std::string err;
    const auto archive = gui::completion_kit::xar::read(bytes, err);
    if (!archive) fail("cannot read .pkg XAR archive: " + err);

    StagingDir stage;
    const auto extract_root = stage.path / "extract";
    std::filesystem::create_directories(extract_root);
    std::vector<std::pair<std::string, std::string>> links;

    std::size_t payload_count = 0;
    for (const auto* node : archive->all()) {
        const auto path = node->path();
        if (path != "Payload" && !path.ends_with("/Payload")) continue;
        bool unsupported = false;
        const auto raw = gui::completion_kit::xar::extract(*archive, *node, err, unsupported);
        if (!raw) fail("cannot extract .pkg Payload '" + path + "': " + err);
        const auto cpio = decode_pkg_payload(*raw, options.seven_zip);
        const auto prefix = parse_package_info_location(*archive, *node);
        extract_cpio(cpio, extract_root, prefix, links);
        ++payload_count;
    }
    if (payload_count == 0) fail(".pkg archive contains no Payload stream");

    const auto bundle = select_staged_bundle(extract_root, options.app_name);
    log << "Package: " << generic_text(options.source) << " -> " << bundle.prefix << '\n';
    InstallOptions app_opts = options;
    app_opts.source = bundle.app_dir;
    if (!app_opts.links) app_opts.links = write_bundle_links(stage.path, bundle.prefix, links);
    return install_app(app_opts, log);
}

// ---- .dmg cross-platform extractor (via 7z / 7zz) ----------------------------

InstallResult install_dmg(const InstallOptions& options, std::ostream& log) {
    const auto sz = locate_seven_zip(options.seven_zip);
    if (!sz) fail("installing .dmg disk images requires 7-Zip (`7z`/`7zz` on PATH, ALCHEMY_7Z, or --7z)");
    const auto sz_str = path_utf8(*sz);
    const auto dmg_str = path_utf8(std::filesystem::canonical(options.source));

    const auto listing = run_piped(sz_str, {"l", "-slt", "--", dmg_str});
    if (listing.exit_code != 0)
        fail("7-Zip failed to list " + generic_text(options.source) + " (exit " + std::to_string(listing.exit_code) + ")");

    struct DmgEntry {
        std::string path;
        bool folder{};
        std::string mode;
        std::string target;
    };
    std::vector<DmgEntry> entries;
    std::optional<DmgEntry> current;
    const std::string_view text(reinterpret_cast<const char*>(listing.out.data()), listing.out.size());
    std::size_t line_start = 0;
    while (line_start <= text.size()) {
        const auto nl = text.find('\n', line_start);
        auto line = text.substr(line_start, nl == std::string_view::npos ? std::string_view::npos : nl - line_start);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.starts_with("Path = ")) {
            if (current) entries.push_back(std::move(*current));
            current = DmgEntry{std::string(line.substr(7)), false, {}, {}};
        } else if (current) {
            if (line == "Folder = +") current->folder = true;
            else if (line.starts_with("Mode = ")) {
                current->mode = std::string(line.substr(7));
                if (current->mode.starts_with('d')) current->folder = true;
            } else if (line.starts_with("Symbolic Link = ")) {
                current->target = std::string(line.substr(16));
            } else if (current->mode.empty() && line.starts_with("Attributes = ")) {
                const auto space = line.rfind(' ');
                if (space != std::string_view::npos && line.size() - space - 1 == 10)
                    current->mode = std::string(line.substr(space + 1));
            }
        }
        if (nl == std::string_view::npos) break;
        line_start = nl + 1;
    }
    if (current) entries.push_back(std::move(*current));

    auto norm = [](std::string p) {
        for (auto& c : p) if (c == '\\') c = '/';
        return p;
    };
    std::vector<DmgEntry> volume_entries;
    for (auto& e : entries) {
        if (e.path.empty() || e.path == dmg_str) continue;
        const auto lower = ascii_lower(e.path);
        if (lower.ends_with(".dmg") || lower.ends_with(".hfs") || lower.ends_with(".apfs")) continue;
        volume_entries.push_back(std::move(e));
    }

    auto find_apps = [&](int expected_slashes) {
        std::vector<const DmgEntry*> out;
        for (const auto& e : volume_entries) {
            if (!e.folder) continue;
            const auto p = norm(e.path);
            if (!ascii_lower(p).ends_with(".app")) continue;
            const auto slashes = static_cast<int>(std::count(p.begin(), p.end(), '/'));
            if (slashes == expected_slashes) out.push_back(&e);
        }
        return out;
    };
    std::vector<const DmgEntry*> apps;
    for (int depth = 0; depth <= 3 && apps.empty(); ++depth) apps = find_apps(depth);
    if (apps.empty()) {
        // Disk image with no .app: check for an installer .pkg inside the DMG.
        std::vector<const DmgEntry*> pkgs;
        for (int depth = 0; depth <= 2 && pkgs.empty(); ++depth) {
            for (const auto& e : volume_entries) {
                if (e.folder) continue;
                const auto p = norm(e.path);
                if (!ascii_lower(p).ends_with(".pkg")) continue;
                if (static_cast<int>(std::count(p.begin(), p.end(), '/')) == depth) pkgs.push_back(&e);
            }
        }
        if (pkgs.size() == 1) {
            StagingDir pkg_stage;
            const auto pkg_out = pkg_stage.path / "dmg_pkg";
            std::filesystem::create_directories(pkg_out);
            const auto extract_pkg = run_piped(sz_str, {
                "x", "-y", "-bso0", "-bsp0", "-o" + path_utf8(pkg_out), "--", dmg_str, pkgs.front()->path
            });
            if (extract_pkg.exit_code != 0)
                fail("7-Zip failed to extract nested .pkg from disk image (exit " +
                     std::to_string(extract_pkg.exit_code) + "): " + extract_pkg.err);
            InstallOptions pkg_opts = options;
            pkg_opts.source = pkg_out / utf8_path(norm(pkgs.front()->path));
            log << "Disk image contains installer package: " << norm(pkgs.front()->path) << '\n';
            return install_pkg(pkg_opts, log);
        }
    }
    if (options.app_name && !options.app_name->empty()) {
        const auto want = ascii_lower(*options.app_name);
        const auto want_app = want.ends_with(".app") ? want : want + ".app";
        std::vector<const DmgEntry*> filtered;
        for (const auto* a : apps) {
            const auto p = norm(a->path);
            const auto slash = p.rfind('/');
            const auto leaf = ascii_lower(slash == std::string::npos ? p : p.substr(slash + 1));
            if (leaf == want || leaf == want_app) filtered.push_back(a);
        }
        apps = std::move(filtered);
    }
    if (apps.size() != 1) {
        std::string names;
        for (const auto* a : apps) {
            if (!names.empty()) names += ", ";
            names += a->path;
        }
        fail("expected exactly one top-level .app in disk image, found: " + (names.empty() ? std::string("none") : names) +
             " (use --app <name>)");
    }

    const std::string app_entry = apps.front()->path;
    const std::string app_norm = norm(app_entry);
    const std::string norm_prefix = app_norm + "/";
    std::vector<const DmgEntry*> dmg_links;
    for (const auto& e : volume_entries) {
        if (norm(e.path).starts_with(norm_prefix) && (e.mode.starts_with('l') || !e.target.empty())) dmg_links.push_back(&e);
    }
    log << "Disk image: " << generic_text(options.source) << " -> " << app_norm
        << " (" << dmg_links.size() << " symbolic links)\n";

    StagingDir stage;
    const auto exclude = stage.path / "exclude.txt";
    {
        std::ofstream out(exclude, std::ios::binary | std::ios::trunc);
        for (const auto* l : dmg_links) out << l->path << '\n';
    }
    const auto out_dir = stage.path / "volume";
    std::filesystem::create_directories(out_dir);
    const auto extract = run_piped(sz_str, {
        "x", "-y", "-bso0", "-bsp0",
        "-o" + path_utf8(out_dir),
        "-x@" + path_utf8(exclude),
        "--", dmg_str, app_entry + "/*"
    });
    if (extract.exit_code != 0)
        fail("7-Zip extraction failed (exit " + std::to_string(extract.exit_code) + "): " + extract.err);

    std::vector<std::pair<std::string, std::string>> recovered_links;
    for (const auto* l : dmg_links) {
        std::string target = l->target;
        if (target.empty()) {
            const auto raw = run_piped(sz_str, {"x", "-so", "--", dmg_str, l->path});
            if (raw.exit_code != 0) fail("7-Zip failed to read link target of " + l->path);
            std::size_t end = 0;
            while (end < raw.out.size() && raw.out[end] >= 0x20U) ++end;
            target.assign(reinterpret_cast<const char*>(raw.out.data()), end);
        }
        if (target.empty() || target.find_first_of("\t\r\n") != std::string::npos)
            fail("unsupported link target for " + l->path);
        const auto rel = norm(l->path).substr(norm_prefix.size());
        recovered_links.emplace_back(rel, std::move(target));
    }

    InstallOptions app_opts = options;
    app_opts.source = (out_dir / utf8_path(app_norm)).make_preferred();
    if (!app_opts.links && !recovered_links.empty()) {
        const auto list_path = stage.path / "links.tsv";
        std::ofstream out(list_path, std::ios::binary | std::ios::trunc);
        out << "# links recovered from " << generic_text(options.source.filename()) << " by alchemy install\n";
        for (const auto& [rel, target] : recovered_links) out << rel << '\t' << target << '\n';
        app_opts.links = list_path;
    }
    return install_app(app_opts, log);
}

} // namespace

InstallResult install_package(const InstallOptions& options, std::ostream& log) {
    std::error_code ec;
    if (std::filesystem::is_directory(options.source, ec)) {
        return install_app(options, log);
    }
    if (!std::filesystem::is_regular_file(options.source, ec)) {
        fail("source does not exist: " + generic_text(options.source));
    }
    const auto ext = ascii_lower(options.source.extension().generic_string());
    if (ext == ".zip") return install_zip(options, log);
    if (ext == ".pkg") return install_pkg(options, log);
    if (ext == ".dmg") return install_dmg(options, log);
    fail("unsupported package format '" + ext + "' (expected .app directory, .zip, .pkg, or .dmg)");
}

} // namespace alchemy
