#include "alchemy/path.hpp"

#include "alchemy/hash_map.hpp"
#include "alchemy/host/locale.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <vector>

// Case-insensitive, case-preserving path resolution scoped strictly to the
// configured Alchemy root (docs/ALCHEMY_HOST_LINUX.md). Pure C++20 over
// std::filesystem + host::locale (zero OS headers; compiles cleanly on win32,
// linux, and null backends).
namespace alchemy {
namespace {

constexpr std::size_t kMaxCachedDirectories = 512;
constexpr std::size_t kMaxCachedEntriesPerDir = 16384;

std::string ascii_lower(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool is_all_ascii(std::string_view s) noexcept {
    for (const unsigned char c : s) {
        if (c >= 0x80) return false;
    }
    return true;
}

std::u16string utf8_to_utf16(std::string_view s) {
    std::u16string out;
    out.reserve(s.size());
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char b0 = static_cast<unsigned char>(s[i]);
        std::uint32_t cp = 0xFFFD;
        if (b0 < 0x80) {
            cp = b0;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < s.size()) {
            cp = ((b0 & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < s.size()) {
            cp = ((b0 & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                 (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < s.size()) {
            cp = ((b0 & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                 ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) | (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            i += 4;
        } else {
            i += 1;
        }
        if (cp <= 0xFFFF) {
            out.push_back(static_cast<char16_t>(cp));
        } else if (cp <= 0x10FFFF) {
            cp -= 0x10000;
            out.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
        }
    }
    return out;
}

std::string utf16_to_utf8(std::u16string_view s) {
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        std::uint32_t cp = s[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
            cp = 0x10000 + (((cp - 0xD800) << 10) | (s[++i] - 0xDC00));
        }
        if (cp < 0x80) {
            out.push_back(static_cast<char>(cp));
        } else if (cp < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

std::string fold_component(std::string_view component) {
    if (is_all_ascii(component)) return ascii_lower(component);
    const auto u16 = utf8_to_utf16(component);
    if (const auto mapped = host::locale::map("und", u16, host::locale::Mapping::lower)) {
        return utf16_to_utf8(*mapped);
    }
    return ascii_lower(component);
}

std::string generic_utf8(const std::filesystem::path& p) {
    const auto bytes = p.generic_u8string();
    std::string out(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    while (out.size() > 1 && out.back() == '/' && !(out.size() == 3 && out[1] == ':')) out.pop_back();
    return out;
}

std::string directory_key(const std::filesystem::path& dir) {
    auto key = generic_utf8(dir.lexically_normal());
#ifdef _WIN32
    // Guest mutations can use a different spelling of the same NTFS parent.
    // Invalidate its cached entries even when the directory mtime hasn't advanced.
    return fold_component(key);
#else
    return key;
#endif
}

bool entry_exists_no_follow(const std::filesystem::path& p) {
    std::error_code ec;
    const auto st = std::filesystem::symlink_status(p, ec);
    return !ec && st.type() != std::filesystem::file_type::not_found && st.type() != std::filesystem::file_type::none;
}

struct CachedDir {
    std::filesystem::file_time_type mtime{};
    std::uint64_t stamp{};
    alchemy::hash_map<std::string, std::string> folded_to_actual;
};

class DirCaseCache {
public:
    std::optional<std::string> lookup(const std::filesystem::path& dir, std::string_view wanted) {
        std::error_code ec;
        const auto mtime = std::filesystem::last_write_time(dir, ec);
        if (ec) return std::nullopt;
        const std::string dir_key = directory_key(dir);
        const std::string folded = fold_component(wanted);

        // Fast path: shared lock cache hit with matching mtime.
        {
            std::shared_lock lock(mutex_);
            if (const auto it = dirs_.find(dir_key); it != dirs_.end() && it->second.mtime == mtime) {
                const auto found = it->second.folded_to_actual.find(folded);
                return found != it->second.folded_to_actual.end() ? std::optional(found->second) : std::nullopt;
            }
        }

        // Cold path: scan directory outside the lock, keeping deterministic tie-break.
        alchemy::hash_map<std::string, std::string> entries;
        std::optional<std::string> direct_match;
        bool too_large = false;
        std::size_t count = 0;
        for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            const auto name_u8 = it->path().filename().u8string();
            std::string actual(reinterpret_cast<const char*>(name_u8.data()), name_u8.size());
            const std::string key = fold_component(actual);
            if (key == folded) {
                if (!direct_match || actual < *direct_match) direct_match = actual;
            }
            if (!too_large) {
                if (++count > kMaxCachedEntriesPerDir) {
                    too_large = true;
                    entries.clear();
                } else {
                    auto [pos, inserted] = entries.emplace(key, actual);
                    if (!inserted && actual < pos->second) entries.insert_or_assign(key, std::move(actual));
                }
            }
        }
        if (ec && entries.empty() && !direct_match) return std::nullopt;
        if (too_large) return direct_match;

        {
            std::unique_lock lock(mutex_);
            if (dirs_.size() >= kMaxCachedDirectories && !dirs_.contains(dir_key)) {
                auto oldest = dirs_.begin();
                for (auto it = dirs_.begin(); it != dirs_.end(); ++it) {
                    if (it->second.stamp < oldest->second.stamp) oldest = it;
                }
                dirs_.erase(oldest);
            }
            CachedDir cached;
            cached.mtime = mtime;
            cached.stamp = ++counter_;
            cached.folded_to_actual = std::move(entries);
            dirs_.insert_or_assign(dir_key, std::move(cached));
        }
        return direct_match;
    }

    void invalidate(const std::filesystem::path& dir) {
        std::unique_lock lock(mutex_);
        if (dir.empty()) {
            dirs_.clear();
        } else {
            dirs_.erase(directory_key(dir));
        }
    }

private:
    std::shared_mutex mutex_;
    std::uint64_t counter_{0};
    alchemy::hash_map<std::string, CachedDir> dirs_;
};

DirCaseCache& dir_cache() {
    static DirCaseCache instance;
    return instance;
}

std::vector<std::string_view> split_components(std::string_view relative) {
    std::vector<std::string_view> parts;
    std::size_t pos = 0;
    while (pos < relative.size()) {
        while (pos < relative.size() && relative[pos] == '/') ++pos;
        if (pos >= relative.size()) break;
        const std::size_t end = relative.find('/', pos);
        const auto part = relative.substr(pos, end == std::string_view::npos ? std::string_view::npos : end - pos);
        if (!part.empty() && part != ".") parts.push_back(part);
        if (end == std::string_view::npos) break;
        pos = end + 1;
    }
    return parts;
}

} // namespace

void invalidate_case_cache(const std::filesystem::path& directory) {
    dir_cache().invalidate(directory);
}

std::filesystem::path resolve_case_insensitive_relative(
    const std::filesystem::path& root, std::string_view relative, CaseResolveMode mode, bool skip_exact_fast_path) {
    const auto parts = split_components(relative);
    if (parts.empty()) return root;

    // Fast path 1: exact full path exists (1 lstat, zero dir scans).
    if (!skip_exact_fast_path && mode == CaseResolveMode::full) {
        std::filesystem::path candidate = root;
        for (const auto part : parts) candidate /= utf8_path(part);
        if (entry_exists_no_follow(candidate)) return candidate;
        // Fast path 2: exact parent exists (covers ~99% of negative probes & O_CREAT).
        if (parts.size() >= 1) {
            const auto parent = candidate.parent_path();
            if (entry_exists_no_follow(parent)) {
                if (const auto match = dir_cache().lookup(parent, parts.back())) {
                    return parent / utf8_path(*match);
                }
                return candidate;
            }
        }
    }

    // Fast path for parent_only when exact parent already exists.
    if (!skip_exact_fast_path && mode == CaseResolveMode::parent_only) {
        std::filesystem::path parent = root;
        for (std::size_t i = 0; i + 1 < parts.size(); ++i) parent /= utf8_path(parts[i]);
        if (entry_exists_no_follow(parent)) return parent / utf8_path(parts.back());
    }

    // Component-by-component resolution inside root.
    std::filesystem::path current = root;
    const std::size_t resolve_count = (mode == CaseResolveMode::parent_only) ? (parts.size() - 1) : parts.size();
    bool resolved_prefix = true;
    for (std::size_t i = 0; i < resolve_count; ++i) {
        const auto part = parts[i];
        if (!resolved_prefix) {
            current /= utf8_path(part);
            continue;
        }
        const auto exact = current / utf8_path(part);
        if (!skip_exact_fast_path && entry_exists_no_follow(exact)) {
            current = exact;
            continue;
        }
        if (const auto matched = dir_cache().lookup(current, part)) {
            current /= utf8_path(*matched);
        } else {
            current = exact;
            resolved_prefix = false;
        }
    }
    if (mode == CaseResolveMode::parent_only) {
        current /= utf8_path(parts.back());
    }
    return current;
}

std::filesystem::path resolve_alchemy_root_case(const std::filesystem::path& host, CaseResolveMode mode) {
#ifdef _WIN32
    static_cast<void>(mode);
    return host;
#else
    const auto& root_generic = guest_root_mapping().host_generic;
    if (root_generic.empty()) return host;
    const auto normalized = host.lexically_normal();
    const auto host_str = generic_utf8(normalized);
    if (host_str.size() <= root_generic.size() + 1 || host_str[root_generic.size()] != '/' ||
        !path_detail::same_host_prefix(host_str, root_generic)) {
        return host;
    }
    const std::string_view relative(host_str.data() + root_generic.size() + 1, host_str.size() - root_generic.size() - 1);
    return resolve_case_insensitive_relative(utf8_path(root_generic), relative, mode, false);
#endif
}

} // namespace alchemy
