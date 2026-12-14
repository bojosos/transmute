#pragma once

#include <cctype>
#include <string>
#include <string_view>

namespace alchemy::url_encoding {

// Colons in a host are meaningful only inside a single IP literal.
inline bool valid_host_delimiters(std::string_view host) {
    if (!host.starts_with('[')) return host.find_first_of("[]:") == host.npos;
    return host.size() > 2 && host.ends_with(']') && host.substr(1, host.size() - 2).find_first_of("[]") == host.npos;
}

// A whole URL reference can contain delimiters and existing escapes.
// A null destination requests strict validation without allocating.
inline bool validate_or_encode(std::string_view text, std::string* encoded) {
    constexpr char digits[] = "0123456789ABCDEF";
    constexpr std::string_view allowed = "-._~!$&'()*+,;=:/?@";
    const auto first = text.find_first_of(":/?#");
    const auto prefix = first != text.npos && text[first] == ':' ? first + 1 : 0;
    const auto authority = text.substr(prefix).starts_with("//") ? prefix + 2 : text.npos;
    const auto end = authority == text.npos ? 0 : text.find_first_of("/?#", authority);
    const auto fragment = text.find('#');
    std::size_t start = 0;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        const auto byte = static_cast<unsigned char>(c);
        if ((byte < 128 && std::isalnum(byte)) || allowed.find(c) != text.npos || i == fragment ||
            ((c == '[' || c == ']') && authority <= i && i < end) ||
            (c == '%' && i + 2 < text.size() && std::isxdigit(static_cast<unsigned char>(text[i + 1])) &&
                                                std::isxdigit(static_cast<unsigned char>(text[i + 2])))) {
            continue;
        }
        if (!encoded) return false;
        encoded->append(text.substr(start, i - start));
        *encoded += '%';
        *encoded += digits[byte >> 4];
        *encoded += digits[byte & 15];
        start = i + 1;
    }
    if (encoded) encoded->append(text.substr(start));
    return true;
}

inline bool valid_spelling(std::string_view text) {
    return validate_or_encode(text, nullptr);
}

inline std::string encode_invalid(std::string_view text) {
    std::string result;
    result.reserve(text.size());
    validate_or_encode(text, &result);
    return result;
}

} // namespace alchemy::url_encoding
