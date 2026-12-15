#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#include "alchemy/darwin_locale.hpp"
#include "alchemy/host/icu.hpp"
#include "alchemy/host/locale.hpp"
#include "catalog.hpp"
#include "legacy_collation.hpp"
#include "numeric_internal.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <locale.h>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

namespace alchemy {
namespace {

constexpr std::uint32_t einval = 22, erange = 34, eilseq = 92, enoent = 2;
constexpr std::string_view library = "/usr/lib/libSystem.B.dylib";
struct LocaleError { std::uint32_t value; };
std::uint64_t checked(std::uint64_t address, std::uint64_t offset) {
    if (offset > UINT64_MAX - address) throw LocaleError{14};
    return address + offset;
}
std::string string(const transmute::GuestMemory& memory, std::uint64_t address) {
    bool terminated = false;
    const auto bytes = memory.read_string(address, 1, 1024 * 1024, &terminated);
    if (!terminated) throw std::runtime_error("Darwin locale string exceeds limit");
    return std::string(bytes.begin(), bytes.end());
}
void write_string(transmute::GuestMemory& memory, std::uint64_t address, std::string_view text) {
    memory.write_bytes(address, std::span(reinterpret_cast<const std::uint8_t*>(text.data()), text.size()));
    memory.write8(checked(address, text.size()), 0);
}
std::vector<std::uint32_t> wide_string(const transmute::GuestMemory& memory, std::uint64_t address) {
    std::vector<std::uint32_t> value;
    for (unsigned at = 0; at < 1024 * 1024; ++at) {
        const auto character = memory.read32(checked(address, at * 4ULL));
        if (!character) return value;
        value.push_back(character);
    }
    throw std::runtime_error("Darwin wide string exceeds limit");
}
// Darwin's wcwidth and the inlined version using __maskrune must agree.
// Width is per scalar, not per extended grapheme cluster.
int column_width(std::uint32_t value, bool utf8) {
    if (!value) return 0;
    if (value < 128) return value >= 32 && value != 127 ? 1 : -1;
    if (!utf8 || value <= 0x9f || value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff) ||
        (value & 0xffffU) >= 0xfffe || (value >= 0xfdd0 && value <= 0xfdef)) return -1;
    namespace icu = host::icu;
    const auto* api = icu::api();
    if (!api) return 1;
    const auto cp = static_cast<icu::UChar32>(value);
    switch (api->u_getIntPropertyValue(cp, icu::general_category)) {
    case icu::unassigned: case icu::control_char: case icu::surrogate:
    case icu::line_separator: case icu::paragraph_separator: return -1;
    case icu::non_spacing_mark: case icu::enclosing_mark: case icu::format_char: return 0;
    }
    const auto width = api->u_getIntPropertyValue(cp, icu::east_asian_width);
    return width == icu::ea_fullwidth || width == icu::ea_wide ? 2 : 1;
}

std::uint32_t character_flags(std::uint32_t value, bool utf8 = false) {
    if (value <= 127) {
        std::uint32_t flags = 0;
        const bool upper = value >= 'A' && value <= 'Z', lower = value >= 'a' && value <= 'z';
        const bool digit = value >= '0' && value <= '9', print = value >= 32 && value < 127;
        if (upper || lower) flags |= 0x100;
        if (value < 32 || value == 127) flags |= 0x200;
        if (digit) flags |= 0x400;
        if (print && value != 32) flags |= 0x800;
        if (lower) flags |= 0x1000;
        if (print && value != 32 && !upper && !lower && !digit) flags |= 0x2000;
        if (value == 32 || (value >= 9 && value <= 13)) flags |= 0x4000;
        if (upper) flags |= 0x8000;
        // Darwin's inline digittoint reads the low nibble of the rune type.
        if (digit) flags |= 0x10000 | (value - '0');
        else if ((value | 32U) >= 'a' && (value | 32U) <= 'f') flags |= 0x10000 | ((value | 32U) - 'a' + 10);
        if (value == 32 || value == 9) flags |= 0x20000;
        if (print) flags |= 0x40000;
        return flags;
    }
    if (!utf8 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return 0;
    if (value <= 0x9F) return 0x200; // C1 control characters
    const int width = column_width(value, true);
    if (width < 0) return value == 0x2028 || value == 0x2029 ? 0x4000 : 0;
    const auto columns = width == 0 ? 0x20000000U : width == 2 ? 0x80000000U : 0U;
    // Unicode whitespace (including NBSP, Ogham space, En/Em spaces, Ideographic space).
    if (value == 0x00A0 || value == 0x1680 || (value >= 0x2000 && value <= 0x200A) ||
        value == 0x202F || value == 0x205F || value == 0x3000) {
        return columns | 0x4000 | 0x40000 | 0x20000;
    }
    // Latin-1 Supplement letters, Greek, Cyrillic, and general case-mapped letters.
    std::uint32_t flags = columns | 0x40000 | 0x800; // print | graph
    const bool latin1_upper = (value >= 0x00C0 && value <= 0x00D6) || (value >= 0x00D8 && value <= 0x00DE);
    const bool latin1_lower = (value >= 0x00DF && value <= 0x00F6) || (value >= 0x00F8 && value <= 0x00FF);
    if (latin1_upper) { flags |= 0x100 | 0x8000; return flags; }
    if (latin1_lower) { flags |= 0x100 | 0x1000; return flags; }
    // ICU UCharCategory also covers uncased letters outside the main CJK
    // blocks, such as half-width kana. They have no upper/lower mapping.
    const auto* api = host::icu::api();
    if (api) {
        const auto category = api->u_getIntPropertyValue(static_cast<host::icu::UChar32>(value), host::icu::general_category);
        constexpr int upper_letter = 1, lower_letter = 2, modifier_letter = 4, other_letter = 5;
        if (category == upper_letter) return flags | 0x100 | 0x8000;
        if (category == lower_letter) return flags | 0x100 | 0x1000;
        if (category == modifier_letter || category == other_letter) return flags | 0x100;
    }
    // General Unicode case detection via host::locale::map when available.
    std::u16string u16;
    if (value <= 0xFFFF) u16.push_back(static_cast<char16_t>(value));
    else {
        const std::uint32_t cp = value - 0x10000;
        u16.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
        u16.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
    const auto lo = host::locale::map("und", u16, host::locale::Mapping::lower);
    const auto hi = host::locale::map("und", u16, host::locale::Mapping::upper);
    if (lo && *lo != u16) { flags |= 0x100 | 0x8000; return flags; }
    if (hi && *hi != u16) { flags |= 0x100 | 0x1000; return flags; }
    // Non-cased Unicode letter blocks (CJK, Hiragana, Katakana, Hangul, Hebrew, Arabic).
    if (!api && ((value >= 0x0590 && value <= 0x06FF) || (value >= 0x3040 && value <= 0x30FF) ||
        (value >= 0x4E00 && value <= 0x9FFF) || (value >= 0xAC00 && value <= 0xD7A3))) {
        flags |= 0x100;
    } else if (value <= 0x00BF) {
        flags |= 0x2000; // Latin-1 punctuation/symbols
    }
    return flags;
}

std::uint32_t unicode_case_map(std::uint32_t value, bool upper, bool utf8) {
    if (value <= 127) {
        return upper ? (value >= 'a' && value <= 'z' ? value - 32 : value)
                     : (value >= 'A' && value <= 'Z' ? value + 32 : value);
    }
    if (!utf8 || value > 0x10FFFF || (value >= 0xD800 && value <= 0xDFFF)) return value;
    // Fast Latin-1 path + fallback when host::locale is null backend.
    if (upper && ((value >= 0x00E0 && value <= 0x00F6) || (value >= 0x00F8 && value <= 0x00FE))) return value - 32;
    if (!upper && ((value >= 0x00C0 && value <= 0x00D6) || (value >= 0x00D8 && value <= 0x00DE))) return value + 32;
    std::u16string u16;
    if (value <= 0xFFFF) u16.push_back(static_cast<char16_t>(value));
    else {
        const std::uint32_t cp = value - 0x10000;
        u16.push_back(static_cast<char16_t>(0xD800 + (cp >> 10)));
        u16.push_back(static_cast<char16_t>(0xDC00 + (cp & 0x3FF)));
    }
    if (const auto mapped = host::locale::map("und", u16, upper ? host::locale::Mapping::upper : host::locale::Mapping::lower)) {
        if (mapped->size() == 1) return (*mapped)[0];
        if (mapped->size() == 2 && (*mapped)[0] >= 0xD800 && (*mapped)[0] <= 0xDBFF &&
            (*mapped)[1] >= 0xDC00 && (*mapped)[1] <= 0xDFFF) {
            return 0x10000u + ((static_cast<std::uint32_t>((*mapped)[0] - 0xD800) << 10) |
                               static_cast<std::uint32_t>((*mapped)[1] - 0xDC00));
        }
    }
    return value;
}

std::optional<std::string> canonical_locale_name(std::string_view name) {
    if (name == "C" || name == "POSIX") return std::string("C");
    if (name == "UTF-8") return std::string("UTF-8");
    if (name == "C.UTF-8" || name == "C.utf8" || name == "POSIX.UTF-8" || name == "POSIX.utf8")
        return std::string("C.UTF-8");
    if (name == "en_US.UTF-8" || name == "en_US.utf8") return std::string("en_US.UTF-8");
    if (name == "en_GB.UTF-8" || name == "en_GB.utf8") return std::string("en_GB.UTF-8");
    const auto region = name.substr(0, name.find('.'));
    if ((region == "en_US" || region == "en_GB" || region == "en_CA" || region == "en_AU" ||
         region == "fr_FR" || region == "de_DE" || region == "es_ES") &&
        (name.substr(region.size()) == ".ISO8859-1" || name.substr(region.size()) == ".ISO-8859-1"))
        return std::string(region) + ".ISO8859-1";
    if (name == "en_CA.UTF-8" || name == "en_AU.UTF-8" || name == "fr_FR.UTF-8" ||
        name == "de_DE.UTF-8" || name == "es_ES.UTF-8" || name == "ja_JP.UTF-8" ||
        name == "zh_CN.UTF-8" || name == "ko_KR.UTF-8" || name == "ru_RU.UTF-8" ||
        name == "zh_CN.eucCN" || name == "ko_KR.eucKR" || name == "ja_JP.eucJP") {
        return std::string(name);
    }
    return std::nullopt;
}

bool is_utf8_name(std::string_view name) noexcept {
    return name == "UTF-8" || name.ends_with(".UTF-8") || name.ends_with(".utf8");
}

bool uses_comma_decimal(std::string_view numeric_locale) noexcept {
    return numeric_locale.starts_with("fr_") || numeric_locale.starts_with("de_") ||
           numeric_locale.starts_with("es_") || numeric_locale.starts_with("ru_");
}

enum class Encoding { single_byte, utf8, euc_cn, euc_kr, euc_jp };

constexpr std::uint32_t max_width(Encoding encoding) {
    switch (encoding) {
    case Encoding::utf8: return 4;
    case Encoding::euc_jp: return 3;
    case Encoding::euc_cn: case Encoding::euc_kr: return 2;
    default: return 1;
    }
}

// Darwin's EUC wchar_t holds packed bytes. Only the leading byte selects
// a code set and a width. In particular SS2 and SS3 payloads are opaque.
unsigned euc_width(Encoding encoding, std::uint8_t lead) {
    if (lead < 0x80) return 1;
    if (lead >= 0xa1) return 2;
    if (encoding == Encoding::euc_jp && lead == 0x8e) return 2;
    if (encoding == Encoding::euc_jp && lead == 0x8f) return 3;
    throw LocaleError{eilseq};
}

struct ConversionState {
    std::uint32_t cp{}, remaining{};
    std::uint8_t lower{}, upper{};
};

ConversionState read_mbstate(transmute::GuestMemory& m, std::uint64_t ps, const ConversionState& fallback, Encoding encoding) {
    ConversionState st = fallback;
    if (ps) {
        st.remaining = m.read32(checked(ps, 4));
        if (st.remaining) {
            st.cp = m.read32(ps);
            if (encoding == Encoding::utf8) {
                st.lower = m.read8(checked(ps, 8));
                st.upper = m.read8(checked(ps, 9));
            }
        }
    }
    if (st.remaining > max_width(encoding)) throw LocaleError{einval};
    return st;
}

bool initial_mbstate(transmute::GuestMemory& m, std::uint64_t ps, Encoding encoding) {
    // Both EUC and UTF-8 keep a 32-bit pending byte count at offset 4.
    // Darwin's NONE codec does not inspect the supplied state at all.
    return encoding == Encoding::single_byte || !ps || m.read32(checked(ps, 4)) == 0;
}

void write_mbstate(transmute::GuestMemory& m, std::uint64_t ps, ConversionState& fallback,
                   const ConversionState& st, Encoding encoding) {
    if (!ps) { fallback = st; return; }
    m.write32(checked(ps, 4), st.remaining);
    if (st.remaining) {
        m.write32(ps, st.cp);
        if (encoding == Encoding::utf8) {
            m.write8(checked(ps, 8), st.lower);
            m.write8(checked(ps, 9), st.upper);
        }
    }
}

std::uint64_t utf8_mbrtowc(transmute::GuestMemory& m, std::uint64_t pwc, std::uint64_t s, std::uint64_t n,
                           std::uint64_t ps, ConversionState& internal, std::uint32_t* decoded = nullptr) {
    auto st = read_mbstate(m, ps, internal, Encoding::utf8);
    if (!s) {
        // A null input is one NUL byte, which cannot complete UTF-8.
        if (st.remaining) throw LocaleError{eilseq};
        return 0;
    }
    if (!n) return UINT64_MAX - 1;
    std::uint64_t consumed = 0;
    while (consumed < n) {
        const auto b = m.read8(checked(s, consumed));
        if (st.remaining == 0) {
            if (b < 0x80) {
                if (decoded) *decoded = b;
                if (pwc) m.write32(pwc, b);
                return b == 0 ? 0 : 1;
            }
            if ((b & 0xE0) == 0xC0) {
                if (b < 0xC2) throw LocaleError{eilseq};
                st = {static_cast<std::uint32_t>(b & 0x1Fu), 1, 0x80, 0xbf};
                ++consumed;
            } else if ((b & 0xF0) == 0xE0) {
                st = {static_cast<std::uint32_t>(b & 0x0Fu), 2, 0x80, 0xbf};
                if (b == 0xe0) st.lower = 0xa0;
                if (b == 0xed) st.upper = 0x9f;
                ++consumed;
            } else if ((b & 0xF8) == 0xF0) {
                if (b > 0xF4) throw LocaleError{eilseq};
                st = {static_cast<std::uint32_t>(b & 0x07u), 3, 0x80, 0xbf};
                if (b == 0xf0) st.lower = 0x90;
                if (b == 0xf4) st.upper = 0x8f;
                ++consumed;
            } else {
                throw LocaleError{eilseq};
            }
        } else {
            if ((b & 0xC0) != 0x80 || (st.lower && (b < st.lower || b > st.upper))) throw LocaleError{eilseq};
            st.lower = st.upper = 0;
            st.cp = (st.cp << 6) | static_cast<std::uint32_t>(b & 0x3Fu);
            --st.remaining;
            ++consumed;
            if (st.remaining == 0) {
                const auto cp = st.cp;
                write_mbstate(m, ps, internal, {}, Encoding::utf8);
                if (decoded) *decoded = cp;
                if (pwc) m.write32(pwc, cp);
                return cp == 0 ? 0 : consumed;
            }
        }
    }
    write_mbstate(m, ps, internal, st, Encoding::utf8);
    return UINT64_MAX - 1;
}

std::uint64_t decode_character(ProcessContext& context, transmute::GuestMemory& m, Encoding encoding,
                               std::uint64_t dst, std::uint64_t src, std::uint64_t n,
                               std::uint64_t ps, ConversionState& internal) {
    if (encoding == Encoding::utf8) return utf8_mbrtowc(m, dst, src, n, ps, internal);
    if (encoding == Encoding::single_byte) {
        if (!src) return 0;
        if (!n) return UINT64_MAX - 1;
        const auto value = m.read8(src);
        if (dst) m.write32(dst, value);
        return value != 0;
    }
    auto st = read_mbstate(m, ps, internal, encoding);
    if (!src) { n = 1; dst = 0; }
    if (!n) return UINT64_MAX - 1;
    std::uint64_t consumed = 0;
    if (!st.remaining) {
        const auto lead = src ? m.read8(src) : std::uint8_t{0};
        st.cp = lead;
        st.remaining = euc_width(encoding, lead) - 1;
        ++consumed;
    }
    while (st.remaining && consumed < n) {
        st.cp = (st.cp << 8) | (src ? m.read8(checked(src, consumed)) : 0U);
        ++consumed;
        --st.remaining;
    }
    if (st.remaining) {
        write_mbstate(m, ps, internal, st, encoding);
        context.set_errno(eilseq); // Darwin EUC also sets errno on a partial sequence.
        return UINT64_MAX - 1;
    }
    write_mbstate(m, ps, internal, {}, encoding);
    if (dst) m.write32(dst, st.cp);
    return st.cp ? consumed : 0;
}

std::size_t utf8_encode_cp(std::uint32_t wc, std::array<std::uint8_t, 4>& out) {
    if (wc > 0x10FFFF || (wc >= 0xD800 && wc <= 0xDFFF)) throw LocaleError{eilseq};
    if (wc < 0x80) { out[0] = static_cast<std::uint8_t>(wc); return 1; }
    if (wc < 0x800) {
        out[0] = static_cast<std::uint8_t>(0xC0 | (wc >> 6));
        out[1] = static_cast<std::uint8_t>(0x80 | (wc & 0x3F));
        return 2;
    }
    if (wc < 0x10000) {
        out[0] = static_cast<std::uint8_t>(0xE0 | (wc >> 12));
        out[1] = static_cast<std::uint8_t>(0x80 | ((wc >> 6) & 0x3F));
        out[2] = static_cast<std::uint8_t>(0x80 | (wc & 0x3F));
        return 3;
    }
    out[0] = static_cast<std::uint8_t>(0xF0 | (wc >> 18));
    out[1] = static_cast<std::uint8_t>(0x80 | ((wc >> 12) & 0x3F));
    out[2] = static_cast<std::uint8_t>(0x80 | ((wc >> 6) & 0x3F));
    out[3] = static_cast<std::uint8_t>(0x80 | (wc & 0x3F));
    return 4;
}

std::size_t encode_character(Encoding encoding, std::uint32_t wc, std::array<std::uint8_t, 4>& out) {
    if (encoding == Encoding::utf8) return utf8_encode_cp(wc, out);
    if (encoding == Encoding::single_byte) {
        if (wc > 255) throw LocaleError{eilseq};
        out[0] = static_cast<std::uint8_t>(wc);
        return 1;
    }
    const unsigned width = wc > 0xffff ? 3 : wc > 0xff ? 2 : 1;
    if (wc > 0xffffff || width > max_width(encoding)) throw LocaleError{eilseq};
    for (unsigned i = 0; i < width; ++i) {
        out[width - i - 1] = static_cast<std::uint8_t>(wc);
        wc >>= 8;
    }
    if (euc_width(encoding, out[0]) != width) throw LocaleError{eilseq};
    return width;
}

// Only character properties require Unicode. Keep the packed byte codec
// above independent of ICU's repertoire, including structurally valid but
// unassigned EUC positions. Never substitute a printable replacement rune.
class EucConverter {
public:
    explicit EucConverter(const char* name) {
        if (!api) return;
        host::icu::UErrorCode error = 0;
        converter = api->ucnv_open(name, &error);
        if (converter && !host::icu::failure(error)) {
            api->ucnv_setToUCallBack(converter, api->UCNV_TO_U_CALLBACK_STOP, nullptr, nullptr, nullptr, &error);
            api->ucnv_setFromUCallBack(converter, api->UCNV_FROM_U_CALLBACK_STOP, nullptr, nullptr, nullptr, &error);
        }
        if (converter && host::icu::failure(error)) {
            api->ucnv_close(converter);
            converter = nullptr;
        }
    }
    ~EucConverter() { if (converter) api->ucnv_close(converter); }
    EucConverter(const EucConverter&) = delete;
    EucConverter& operator=(const EucConverter&) = delete;

    std::optional<std::uint32_t> scalar(Encoding encoding, std::uint32_t packed) const {
        if (!converter) return {};
        std::array<std::uint8_t, 4> bytes{};
        std::size_t length;
        try { length = encode_character(encoding, packed, bytes); }
        catch (const LocaleError&) { return {}; }
        host::icu::UErrorCode error = 0;
        host::icu::UChar units[3]{};
        const auto size = api->ucnv_toUChars(converter, units, 3, reinterpret_cast<const char*>(bytes.data()),
                                              static_cast<std::int32_t>(length), &error);
        if (host::icu::failure(error)) return {};
        if (size == 1 && (units[0] < 0xd800 || units[0] > 0xdfff)) return units[0];
        if (size == 2 && units[0] >= 0xd800 && units[0] <= 0xdbff && units[1] >= 0xdc00 && units[1] <= 0xdfff)
            return 0x10000U + ((units[0] - 0xd800U) << 10) + (units[1] - 0xdc00U);
        return {};
    }

    std::uint32_t mapped(Encoding encoding, std::uint32_t value, std::uint32_t original) const {
        if (value <= 127) return value;
        if (!converter || value > 0xffff) return original;
        const host::icu::UChar unit = static_cast<host::icu::UChar>(value);
        const auto* source = &unit;
        char bytes[4]{};
        auto* out = bytes;
        host::icu::UErrorCode error = 0;
        api->ucnv_reset(converter);
        api->ucnv_fromUnicode(converter, &out, bytes + sizeof bytes, &source, &unit + 1, nullptr, true, &error);
        if (host::icu::failure(error) || source != &unit + 1 || out == bytes) return original;
        std::uint32_t packed = 0;
        for (auto* p = bytes; p != out; ++p) packed = (packed << 8) | static_cast<unsigned char>(*p);
        // Some host tables also describe extensions of EUC. Require a
        // single representable Darwin character and a lossless mapping.
        return scalar(encoding, packed) == value ? packed : original;
    }
private:
    const host::icu::Api* api = host::icu::api();
    host::icu::UConverter* converter{};
};

const EucConverter* euc_converter(Encoding encoding) {
    // Converters own mutable ICU state, never guest state. The whole-string
    // ICU conversion resets before each character on this host thread.
    switch (encoding) {
    case Encoding::euc_jp: { thread_local const EucConverter jp("EUC-JP"); return &jp; }
    case Encoding::euc_cn: { thread_local const EucConverter cn("GB2312"); return &cn; }
    case Encoding::euc_kr: { thread_local const EucConverter kr("EUC-KR"); return &kr; }
    default: return nullptr;
    }
}

struct LocaleCharacter {
    std::uint32_t value;
    bool extended;
    Encoding encoding = Encoding::single_byte;
    const EucConverter* converter{};

    std::uint32_t flags() const { return character_flags(value, extended); }
    int width() const { return column_width(value, extended); }
    std::uint32_t map_case(std::uint32_t original, bool upper) const {
        const auto mapped = unicode_case_map(value, upper, extended);
        if (!converter) return mapped;
        return mapped == value ? original : converter->mapped(encoding, mapped, original);
    }
};

// Darwin's xlocale mask places MESSAGES before MONETARY. setlocale and
// the categories array instead place it last.
constexpr std::array<unsigned, 6> category_for_bit{0, 1, 5, 2, 3, 4};

struct LocaleData {
    // 0: COLLATE, 1: CTYPE, 2: MONETARY, 3: NUMERIC, 4: TIME, 5: MESSAGES
    std::array<std::string, 6> categories{"C", "C", "C", "C", "C", "C"};
    std::shared_ptr<const libsystem::LegacyCollation> legacy;
    std::uint64_t lconv_addr{};
    bool utf8_ctype() const noexcept { return is_utf8_name(categories[1]); }
    Encoding encoding() const noexcept {
        if (utf8_ctype()) return Encoding::utf8;
        if (categories[1] == "ja_JP.eucJP") return Encoding::euc_jp;
        if (categories[1] == "zh_CN.eucCN") return Encoding::euc_cn;
        if (categories[1] == "ko_KR.eucKR") return Encoding::euc_kr;
        return Encoding::single_byte;
    }
    bool latin1_ctype() const noexcept { return categories[1].ends_with(".ISO8859-1"); }
    bool german_messages() const noexcept { return categories[5].starts_with("de_DE."); }
    LocaleCharacter character(std::uint32_t value, bool wide) const {
        if (wide && value > 127) {
            const auto code = encoding();
            if (const auto* converter = euc_converter(code)) {
                if (const auto scalar = converter->scalar(code, value)) return {*scalar, true, code, converter};
                return {value, false};
            }
        }
        return {value, (wide && utf8_ctype()) || (value <= 255 && latin1_ctype())};
    }
    bool binary_collation() const noexcept { return categories[0] == "C" || categories[0] == "C.UTF-8"; }
};

// Decode only the first scalar. A separate conversion state keeps lookup
// independent of an unfinished mbrtowc on this thread.
std::uint64_t collating_scalar(transmute::GuestMemory& m, std::uint64_t address, bool wide,
                               const LocaleData& data, std::uint32_t& scalar) {
    if (!wide && data.utf8_ctype()) {
        ConversionState conversion{};
        return utf8_mbrtowc(m, 0, address, 4, 0, conversion, &scalar);
    }
    scalar = wide ? m.read32(address) : m.read8(address);
    return scalar != 0;
}

void append_scalar(std::u16string& text, std::uint32_t scalar) {
    if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) throw LocaleError{eilseq};
    if (scalar <= 0xffff) text.push_back(static_cast<char16_t>(scalar));
    else {
        scalar -= 0x10000;
        text.push_back(static_cast<char16_t>(0xd800 + (scalar >> 10)));
        text.push_back(static_cast<char16_t>(0xdc00 + (scalar & 0x3ff)));
    }
}

std::string sort_key(const LocaleData& data, std::u16string_view text) {
    if (text.empty()) return {};
    auto tag = data.categories[0].substr(0, data.categories[0].find('.'));
    if (tag == "UTF-8") tag = "und";
    std::replace(tag.begin(), tag.end(), '_', '-');
    auto key = host::locale::sort_key(tag, text, 0);
    if (!key) throw LocaleError{45}; // ENOTSUP on hosts without collation data.
    if (!key->empty() && key->back() == 0) key->pop_back();
    return std::string(key->begin(), key->end());
}

std::string collating_key(transmute::GuestMemory& m, std::uint64_t address, bool wide, const LocaleData& data) {
    std::u16string text;
    std::u32string scalars;
    for (std::uint64_t pos = 0; pos < 1024 * 1024;) {
        std::uint32_t scalar{};
        const auto count = collating_scalar(m, checked(address, pos * (wide ? 4 : 1)), wide, data, scalar);
        if (!count) {
            if (!data.legacy) return sort_key(data, text);
            auto key = data.legacy->sort_key(scalars);
            if (!key) throw LocaleError{84};
            return std::move(*key);
        }
        if (data.legacy) {
            if (scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) throw LocaleError{eilseq};
            scalars.push_back(static_cast<char32_t>(scalar));
        } else append_scalar(text, scalar);
        pos += count;
    }
    throw LocaleError{84}; // EOVERFLOW
}

// ICU and NLS sort keys use byte 1 between levels. Pack short single-scalar
// levels in lexical order. Longer expansions have no single integer weight.
std::uint32_t collation_level(std::string_view& key) {
    const auto end = key.find('\1');
    const auto level = key.substr(0, end);
    key = end == std::string_view::npos ? std::string_view{} : key.substr(end + 1);
    if (level.size() > 3) return UINT32_MAX;
    std::uint32_t weight = 0;
    for (std::size_t i = 0; i < level.size(); ++i)
        weight |= static_cast<std::uint32_t>(static_cast<unsigned char>(level[i])) << (16 - 8 * i);
    return weight;
}

class LocaleState {
public:
    explicit LocaleState(ProcessContext& value) : context(value) {
#ifdef _WIN32
        host_locale = _create_locale(LC_ALL, "C");
        if (!host_locale) throw std::bad_alloc();
#endif
    }
    ~LocaleState() {
#ifdef _WIN32
        _free_locale(host_locale);
#endif
    }
    ProcessContext& context;
#ifdef _WIN32
    _locale_t host_locale{};
#endif
    std::mutex mutex;
    LocaleData global_locale;
    std::uint64_t global_handle{};
    std::map<std::uint64_t, LocaleData> locales;
    std::map<std::uint64_t, std::uint64_t> current_locales;
    // Darwin keeps a separate implicit mbstate_t for each restartable
    // decoder on a locale. Retain guest thread isolation too. Pin the
    // states during conversion without holding the locale mutex over I/O.
    struct Decoders { ConversionState character, length, legacy_character, legacy_length, sequence, bounded_sequence; };
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::shared_ptr<Decoders>> decoders;
    std::map<std::string, std::uint64_t> name_strings;
    std::uint64_t locale_name{}, utf8_codeset{}, latin1_codeset{}, conventions{}, mb_cur_max{};
    std::uint64_t empty_str{}, point_str{}, comma_str{};
    std::array<std::uint64_t, 7> environment_keys{};
    std::uint64_t language_key{}, path_locale_key{}, nlspath_key{};
    std::array<std::uint64_t, 58> language_info{};

    std::shared_ptr<Decoders> implicit_decoders(std::uint64_t handle) {
        const auto tid = context.current_thread()->identity;
        std::lock_guard lock(mutex);
        if (!handle) {
            const auto selected = current_locales.find(tid);
            if (selected != current_locales.end() && locales.contains(selected->second)) handle = selected->second;
        }
        if (handle == global_handle || handle == UINT64_MAX) handle = 0;
        auto& current = decoders[{handle, tid}];
        if (!current) current = std::make_shared<Decoders>();
        return current;
    }

    void discard_decoders_locked(std::uint64_t handle) {
        std::erase_if(decoders, [handle](const auto& entry) { return entry.first.first == handle; });
    }

    std::uint64_t intern_name_locked(const std::string& name) {
        if (const auto it = name_strings.find(name); it != name_strings.end()) return it->second;
        const auto addr = context.allocate_guest(name.size() + 1);
        write_string(context.calling_engine(), addr, name);
        name_strings.emplace(name, addr);
        return addr;
    }

    std::string environment(std::uint64_t key, std::string_view fallback = {}) {
        const auto function = context.resolve(library, "_getenv");
        if (!function) throw std::runtime_error("Darwin locale requires getenv service");
        const std::array arguments{key};
        const auto value = context.calling_engine().invoke_callback(function->address, arguments);
        return value ? string(context.calling_engine(), value) : std::string(fallback);
    }

    // Resolve before acquiring the locale lock. Guest getenv callbacks and
    // file reads must leave the current locale intact on any failure.
    void select_category(LocaleData& data, unsigned index, std::string name) {
        if (name.empty()) {
            name = environment(environment_keys[0]); // LC_ALL
            if (name.empty()) name = environment(environment_keys[index + 1]);
            if (name.empty()) name = environment(language_key); // LANG
            if (name.empty()) name = "C";
        }
        if (const auto canonical = canonical_locale_name(name)) {
            data.categories[index] = *canonical;
            if (!index) data.legacy.reset();
            return;
        }
        // A custom name is a single component under the guest's PATH_LOCALE.
        // Other categories still require a recognized built-in locale.
        if (index || !context.map_guest_path || name.size() > 255 || name == "." || name == ".." ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.") != std::string::npos)
            throw LocaleError{enoent};
        const auto root = environment(path_locale_key);
        if (root.empty() || root.size() > 4096) throw LocaleError{enoent};
        std::filesystem::path path;
        try { path = context.map_guest_path(root + "/" + name + "/LC_COLLATE"); }
        catch (const std::runtime_error&) { throw LocaleError{enoent}; }
        auto table = libsystem::LegacyCollation::load(path);
        if (!table) throw LocaleError{enoent};
        data.categories[0] = std::move(name);
        data.legacy = std::move(table);
    }

    std::string set_global(unsigned category, const std::optional<std::string>& requested) {
        // Validate every affected category BEFORE mutating global_locale.
        LocaleData resolved;
        if (requested) {
            if (category) select_category(resolved, category - 1, *requested);
            else {
                for (unsigned i = 0; i < 6; ++i) select_category(resolved, i, *requested);
            }
        }
        std::lock_guard lock(mutex);
        auto& next = global_locale.categories;
        if (requested) {
            const bool numeric_changed = (category == 0 || category == 4);
            if ((!category || category == 2) && next[1] != resolved.categories[1]) discard_decoders_locked(0);
            if (!category) next = std::move(resolved.categories);
            else next[category - 1] = std::move(resolved.categories[category - 1]);
            if (category <= 1) global_locale.legacy = std::move(resolved.legacy);
            if (category == 0 || category == 2)
                context.calling_engine().write32(mb_cur_max, max_width(global_locale.encoding()));
            if (numeric_changed && conventions) {
                context.calling_engine().write64(conventions, uses_comma_decimal(next[3]) ? comma_str : point_str);
            }
        }
        if (category != 0) return next[category - 1];
        const bool uniform = std::all_of(next.begin() + 1, next.end(), [&](const std::string& s) { return s == next[0]; });
        if (uniform) return next[0];
        std::string composite;
        for (std::size_t i = 0; i < next.size(); ++i) {
            if (i) composite.push_back('/');
            composite += next[i];
        }
        return composite;
    }

    void check_locale(std::uint64_t handle) {
        if (handle == 0 || handle == UINT64_MAX) return;
        std::lock_guard lock(mutex);
        if (handle != global_handle && !locales.contains(handle)) throw LocaleError{einval};
    }

    LocaleData snapshot_locale(std::uint64_t handle, bool localized) {
        std::lock_guard lock(mutex);
        if (localized) {
            if (handle == 0) {
                const auto id = context.current_thread()->identity;
                if (const auto th = current_locales.find(id); th != current_locales.end() && th->second != UINT64_MAX) {
                    if (const auto it = locales.find(th->second); it != locales.end()) return it->second;
                }
                return global_locale;
            }
            if (handle == UINT64_MAX || handle == global_handle) return global_locale;
            const auto it = locales.find(handle);
            if (it == locales.end()) throw LocaleError{einval};
            return it->second;
        }
        const auto id = context.current_thread()->identity;
        if (const auto th = current_locales.find(id); th != current_locales.end() && th->second != UINT64_MAX) {
            if (const auto it = locales.find(th->second); it != locales.end()) return it->second;
        }
        return global_locale;
    }

    std::uint64_t alloc_lconv_locked(std::string_view numeric_locale) {
        const auto addr = context.allocate_guest(96);
        auto& memory = context.calling_engine();
        memory.write64(addr, uses_comma_decimal(numeric_locale) ? comma_str : point_str);
        for (unsigned at = 1; at < 10; ++at) memory.write64(addr + at * 8, empty_str);
        memory.fill_bytes(addr + 80, 127, 14);
        return addr;
    }

    std::uint64_t active_lconv(std::uint64_t handle, bool localized) {
        std::lock_guard lock(mutex);
        auto ensure = [&](LocaleData& data) -> std::uint64_t {
            if (!data.lconv_addr) data.lconv_addr = alloc_lconv_locked(data.categories[3]);
            return data.lconv_addr;
        };
        if (localized) {
            if (handle == UINT64_MAX || (handle && handle == global_handle)) return conventions;
            if (handle != 0) {
                const auto it = locales.find(handle);
                if (it == locales.end()) throw LocaleError{einval};
                return ensure(it->second);
            }
        }
        const auto id = context.current_thread()->identity;
        if (const auto th = current_locales.find(id); th != current_locales.end() && th->second != UINT64_MAX) {
            if (const auto it = locales.find(th->second); it != locales.end()) return ensure(it->second);
        }
        return conventions;
    }

    bool is_utf8(std::uint64_t handle, bool localized) {
        return snapshot_locale(handle, localized).utf8_ctype();
    }

    LocaleCharacter character(std::uint32_t value, bool wide, std::uint64_t handle = 0, bool localized = false) {
        if (value < 128) {
            if (localized) check_locale(handle);
            return {value, false};
        }
        return snapshot_locale(handle, localized).character(value, wide);
    }

    std::uint64_t allocate_locale() {
        const auto address = context.allocate_guest(DarwinLocaleServices::guest_size);
        context.calling_engine().fill_bytes(address, 0, DarwinLocaleServices::guest_size);
        context.calling_engine().write64(address, 0x434c4f43414c4521ULL);
        return address;
    }

    std::uint64_t current_handle() {
        const auto id = context.current_thread()->identity;
        std::lock_guard lock(mutex);
        const auto selected = current_locales.find(id);
        if (selected != current_locales.end() && locales.contains(selected->second)) return selected->second;
        // The global locale has process lifetime and reflects later setlocale
        // changes. It never enters the table of caller-owned locale objects.
        if (!global_handle) global_handle = allocate_locale();
        return global_handle;
    }

    std::uint64_t create_locale(const LocaleData& data) {
        const auto address = allocate_locale();
        std::lock_guard lock(mutex);
        locales.emplace(address, data);
        return address;
    }
};

struct HexFloat {
    std::uint64_t magnitude;
    std::size_t consumed;
    std::uint32_t status;
};

int float_exponent(std::string_view token, std::size_t& i) {
    const auto marker = i++;
    const bool negative = i < token.size() && token[i] == '-';
    if (i < token.size() && (negative || token[i] == '+')) ++i;
    const auto first = i;
    int exponent = 0;
    // Consume every digit. The guest input limit bounds any cancelling
    // significand scale to less than 4 * 1024 * 1024.
    for (; i < token.size() && token[i] >= '0' && token[i] <= '9'; ++i)
        if (exponent < 10'000'000) exponent = exponent * 10 + (token[i] - '0');
    if (i == first) i = marker;
    return negative ? -exponent : exponent;
}

// Keep the leading significand bits and a sticky bit for the rest. Round
// once at the guest precision, including the normal/subnormal boundary.
HexFloat parse_hex_float(std::string_view token, bool single, bool nearest, bool away) {
    int scale = 0;
    bool fractional = false, digit_seen = false, sticky = false;
    std::uint64_t significand = 0;
    std::size_t i = 2;
    for (; i < token.size(); ++i) {
        if (token[i] == '.' && !fractional) { fractional = true; continue; }
        const auto digit = numeric_detail::hex_digit(token[i]);
        if (digit >= 16) break;
        digit_seen = true;
        if (fractional) scale -= 4;
        if (significand < (1ULL << 60)) significand = (significand << 4) | digit;
        else { scale += 4; sticky = sticky || digit != 0; }
    }
    if (!digit_seen) return {0, 1, 0}; // only the leading zero of "0x" matched
    if (i < token.size() && (token[i] == 'p' || token[i] == 'P')) scale += float_exponent(token, i);
    if (!significand) return {0, i, 0};

    const int fraction = single ? 23 : 52;
    const int bias = single ? 127 : 1023;
    const auto infinity = single ? 0x7f800000ULL : 0x7ff0000000000000ULL;
    const int exponent = scale + 63 - std::countl_zero(significand);
    if (exponent > bias) return {(nearest || away) ? infinity : infinity - 1, i, 4U | 16U};
    const int effective = std::max(exponent, 1 - bias);
    const int shift = effective - fraction - scale;
    bool guard = false;
    if (shift <= 0) significand <<= -shift;
    else if (shift > 64) { sticky = true; significand = 0; }
    else {
        const auto halfway = 1ULL << (shift - 1);
        guard = (significand & halfway) != 0;
        sticky = sticky || (significand & (halfway - 1)) != 0;
        significand = shift == 64 ? 0 : significand >> shift;
    }
    const bool inexact = guard || sticky;
    if (nearest ? guard && (sticky || (significand & 1)) : away && inexact) ++significand;
    // The implicit leading bit adds one to the biased exponent. A carry can
    // produce the smallest normal or infinity without another rounding.
    const auto bits = (static_cast<std::uint64_t>(effective + bias - 1) << fraction) + significand;
    std::uint32_t status = inexact ? 16U : 0U;
    if (bits == infinity) status |= 4U;
    if (inexact && bits < (1ULL << fraction)) status |= 8U;
    return {bits, i, status};
}

struct TinyDecimal {
    std::uint64_t magnitude;
    bool inexact;
};

// Rounding a fixed-length prefix can lose the last digit that breaks a tie.
// Every subnormal midpoint is an integer multiple of 2^-p, hence also of
// 10^-p. Keep exactly p fractional places and one sticky bit for the rest.
TinyDecimal round_tiny_decimal(std::string_view token, bool single, bool nearest, bool away) {
    auto marker = token.find_first_of("eE");
    const auto digits = token.substr(0, marker);
    if (digits.find_first_of("123456789") == std::string_view::npos) return {};
    const int exponent = marker == std::string_view::npos ? 0 : float_exponent(token, marker);
    int place = -static_cast<int>(std::min(digits.find('.'), digits.size())) - exponent;
    const int precision = single ? 150 : 1075;
    constexpr std::uint32_t weights[]{100'000'000, 10'000'000, 1'000'000, 100'000, 10'000, 1'000, 100, 10, 1};
    std::array<std::uint32_t, (1075 + 8) / 9> fraction{};
    std::size_t words = 0;
    bool sticky = false;
    for (const char digit : digits) {
        if (digit == '.') continue;
        // Only zeros can precede the shifted point for these tiny inputs.
        if (place >= 0 && digit != '0') {
            if (place >= precision) { sticky = true; break; }
            const auto index = static_cast<std::size_t>(place);
            words = index / 9 + 1;
            fraction[words - 1] += static_cast<std::uint32_t>(digit - '0') * weights[index % 9];
        }
        ++place;
    }
    if (!words) return {away ? 1U : 0U, true}; // nonzero but smaller than 10^-p

    // Multiply the base-10^9 fraction by 2^p in chunks. Each carry holds
    // the next binary digits of the integer count of half-subnormal steps.
    std::uint64_t halves = 0;
    for (int remaining = precision; remaining > 0; remaining -= 32) {
        const int shift = std::min(remaining, 32);
        std::uint64_t carry = 0;
        for (auto i = words; i > 0; --i) {
            const auto value = (static_cast<std::uint64_t>(fraction[i - 1]) << shift) + carry;
            fraction[i - 1] = static_cast<std::uint32_t>(value % 1'000'000'000);
            carry = value / 1'000'000'000;
        }
        halves = (halves << shift) | carry;
        while (words && !fraction[words - 1]) --words;
    }
    sticky = sticky || words != 0;
    const bool guard = (halves & 1) != 0;
    const bool inexact = guard || sticky;
    auto magnitude = halves >> 1;
    if (nearest ? guard && (sticky || (magnitude & 1)) : away && inexact) ++magnitude;
    return {magnitude, inexact};
}

namespace catalogs {

namespace format = libsystem::catalog;
constexpr std::uint32_t eftype = 79, enametoolong = 63, ebadf = 9;
constexpr std::size_t path_limit = 1024;
constexpr std::string_view default_path =
    "/usr/share/nls/%L/%N.cat:/usr/share/nls/%N/%L:/usr/local/share/nls/%L/%N.cat:/usr/local/share/nls/%N/%L";

template<class... Args>
std::uint64_t service(ProcessContext& context, std::string_view symbol, Args... args) {
    const auto function = context.resolve(library, symbol);
    if (!function) throw LocaleError{78};
    const std::array<std::uint64_t, sizeof...(Args)> arguments{static_cast<std::uint64_t>(args)...};
    return context.calling_engine().invoke_callback(function->address, arguments);
}

// Use the caller's guest descriptors and pathname rules. A completed open
// owns a private snapshot of the messages even if the file is replaced.
format::Sets read_file(ProcessContext& context, std::string_view path) {
    if (path.size() >= path_limit) throw LocaleError{enametoolong};
    constexpr std::size_t chunk = 32768;
    struct Scratch {
        ProcessContext& context;
        std::uint64_t address;
        ~Scratch() { context.release_guest(address); }
    } scratch{context, context.allocate_guest(chunk)};
    auto& memory = context.calling_engine();
    write_string(memory, scratch.address, path);
    const auto fd = service(context, "_open$NOCANCEL", scratch.address, 0x1000000); // O_RDONLY | O_CLOEXEC
    const auto failure = [&] { return LocaleError{memory.read32(context.current_thread()->errno_address)}; };
    if (static_cast<std::int32_t>(fd) < 0) throw failure();
    std::string contents;
    try {
        for (;;) {
            const auto length = service(context, "_read$NOCANCEL", fd, scratch.address, chunk);
            if (length == UINT64_MAX) throw failure();
            if (!length) break;
            if (length > chunk || length > format::byte_limit - contents.size()) throw LocaleError{27}; // EFBIG
            const auto offset = contents.size();
            contents.resize(offset + length);
            memory.read_bytes(scratch.address, std::span(reinterpret_cast<std::uint8_t*>(contents.data() + offset), length));
        }
    } catch (...) {
        service(context, "_close$NOCANCEL", fd);
        throw;
    }
    service(context, "_close$NOCANCEL", fd);
    auto sets = format::decode(contents);
    if (!sets) throw LocaleError{eftype};
    return std::move(*sets);
}

format::Sets find(LocaleState& state, std::string_view name, bool localized) {
    if (name.empty()) throw LocaleError{einval};
    if (name.size() >= path_limit) throw LocaleError{enametoolong};
    if (name.find('/') != std::string_view::npos) return read_file(state.context, name);
    auto lang = localized ? state.snapshot_locale(0, true).categories[5] : state.environment(state.language_key);
    if (lang.empty() || lang.size() > 31 || lang == "." || lang == ".." ||
        lang.find_first_of("/\\") != std::string::npos) lang = "C";
    const auto base = std::string_view(lang).substr(0, lang.find('@'));
    const auto dot = base.find('.');
    const auto region = base.substr(0, dot);
    const auto split = region.find('_');
    const auto paths = state.environment(state.nlspath_key, default_path);
    std::string_view remaining(paths);
    for (;;) {
        const auto colon = remaining.find(':');
        const auto pattern = remaining.substr(0, colon);
        std::string path;
        if (pattern.empty()) path = name;
        for (std::size_t i = 0; i < pattern.size(); ++i) {
            if (pattern[i] != '%' || i + 1 == pattern.size()) path += pattern[i];
            else switch (pattern[++i]) {
            case 'N': path += name; break;
            case 'L': path += lang; break;
            case 'l': path += region.substr(0, split); break;
            case 't':
                if (split != region.npos) path += region.substr(split + 1);
                break;
            case 'c':
                if (dot != base.npos) path += base.substr(dot + 1);
                break;
            case '%': path += '%'; break;
            default: path += '%'; path += pattern[i]; break;
            }
            if (path.size() >= path_limit) throw LocaleError{enametoolong};
        }
        try { return read_file(state.context, path); }
        catch (const LocaleError& error) {
            if (error.value != enoent && error.value != 20) throw;
        }
        if (colon == remaining.npos) throw LocaleError{enoent};
        remaining.remove_prefix(colon + 1);
    }
}

// A single guest malloc block contains a sorted (set, message) index and
// NUL-terminated strings. No native handle or pointer needs reconstruction
// at process fork. The child owns its own copy at the same guest address.
constexpr std::uint64_t tag = 0x414c43484d534731ULL;
constexpr std::size_t header = 16, stride = 16;
std::uint64_t open(ProcessContext& context, const format::Sets& sets) {
    std::uint64_t count = 0, bytes = header;
    for (const auto& [id, messages] : sets) {
        count += messages.size();
        for (const auto& [key, text] : messages) bytes += stride + text.size() + 1;
    }
    const auto handle = service(context, "_malloc", bytes);
    if (!handle) throw LocaleError{12};
    auto& memory = context.calling_engine();
    try {
        memory.write64(handle, tag ^ handle ^ bytes);
        memory.write64(handle + 8, count);
        auto index = handle + header, offset = header + count * stride;
        for (const auto& [id, messages] : sets) {
            for (const auto& [key, text] : messages) {
                memory.write64(index, (std::uint64_t{id} << 32) | key);
                memory.write64(index + 8, offset);
                write_string(memory, handle + offset, text);
                index += stride;
                offset += text.size() + 1;
            }
        }
    } catch (...) {
        service(context, "_free", handle);
        throw;
    }
    return handle;
}

std::uint64_t extent(ProcessContext& context, std::uint64_t handle) {
    if (!handle || handle == UINT64_MAX) return 0;
    const auto size = service(context, "_malloc_size", handle);
    if (size < header || size > header + format::byte_limit + stride * format::entry_limit ||
        context.calling_engine().read64(handle) != (tag ^ handle ^ size)) return 0;
    return size;
}

std::uint64_t lookup(ProcessContext& context, std::uint64_t handle, std::uint32_t set, std::uint32_t id,
                     std::uint64_t fallback) {
    const auto size = extent(context, handle);
    if (!size) return fallback;
    auto& memory = context.calling_engine();
    const auto count = memory.read64(handle + 8);
    if (count > (size - header) / stride) return fallback;
    const auto target = (std::uint64_t{set} << 32) | id;
    std::uint64_t lo = 0, hi = count;
    while (lo < hi) {
        const auto mid = (lo + hi) / 2;
        const auto entry = handle + header + mid * stride;
        const auto key = memory.read64(entry);
        if (key < target) lo = mid + 1;
        else if (key > target) hi = mid;
        else {
            const auto offset = memory.read64(entry + 8);
            return offset >= header + count * stride && offset < size ? handle + offset : fallback;
        }
    }
    return fallback;
}
} // namespace catalogs

using Operation = std::function<std::uint64_t(transmute::CpuState&, transmute::GuestMemory&)>;
void install(ProcessContext& context, std::string symbol, Operation operation, std::uint64_t failure = UINT64_MAX) {
    static_cast<void>(context.install_function(std::move(symbol), [&context, operation = std::move(operation), failure](auto& state, auto& memory) {
        try { state.x[0] = operation(state, memory); }
        catch (const LocaleError& error) { context.set_errno(error.value); state.x[0] = failure; }
        catch (const std::bad_alloc&) { context.set_errno(12); state.x[0] = failure; }
    }));
}

} // namespace

DarwinLocaleServices install_darwin_locale(ProcessContext& context) {
    auto state = std::make_shared<LocaleState>(context);
    auto& memory = context.calling_engine();
    const auto empty = context.allocate_guest(1), point = context.allocate_guest(2), comma = context.allocate_guest(2);
    write_string(memory, empty, ""); write_string(memory, point, "."); write_string(memory, comma, ",");
    state->empty_str = empty; state->point_str = point; state->comma_str = comma;
    state->locale_name = context.allocate_guest(2); write_string(memory, state->locale_name, "C");
    state->name_strings.emplace("C", state->locale_name);
    state->utf8_codeset = context.allocate_guest(6); write_string(memory, state->utf8_codeset, "UTF-8");
    state->latin1_codeset = context.allocate_guest(10); write_string(memory, state->latin1_codeset, "ISO8859-1");
    constexpr std::array<std::string_view, 7> category_keys{"LC_ALL", "LC_COLLATE", "LC_CTYPE", "LC_MONETARY", "LC_NUMERIC", "LC_TIME", "LC_MESSAGES"};
    for (std::size_t index = 0; index < category_keys.size(); ++index) {
        state->environment_keys[index] = context.allocate_guest(category_keys[index].size() + 1);
        write_string(memory, state->environment_keys[index], category_keys[index]);
    }
    state->language_key = context.allocate_guest(5); write_string(memory, state->language_key, "LANG");
    state->path_locale_key = context.allocate_guest(12); write_string(memory, state->path_locale_key, "PATH_LOCALE");
    state->nlspath_key = context.allocate_guest(8); write_string(memory, state->nlspath_key, "NLSPATH");
    state->conventions = context.allocate_guest(96);
    memory.write64(state->conventions, point);
    for (unsigned at = 1; at < 10; ++at) memory.write64(state->conventions + at * 8, empty);
    memory.fill_bytes(state->conventions + 80, 127, 14);
    // Darwin nl_item numbering is independent of the host CRT. C/POSIX data
    // lives in guest storage and remains valid for the process lifetime.
    state->language_info.fill(empty);
    const auto language_value = [&](unsigned item, std::string_view value) {
        const auto address = context.allocate_guest(value.size() + 1);
        write_string(memory, address, value); state->language_info[item] = address;
    };
    language_value(0, "US-ASCII"); language_value(1, "%a %b %e %H:%M:%S %Y");
    language_value(2, "%m/%d/%y"); language_value(3, "%H:%M:%S");
    language_value(4, "%I:%M:%S %p"); language_value(5, "AM"); language_value(6, "PM");
    constexpr std::array<std::string_view, 7> days{"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};
    constexpr std::array<std::string_view, 12> months{"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};
    for (unsigned at = 0; at < days.size(); ++at) { language_value(7 + at, days[at]); language_value(14 + at, days[at].substr(0, 3)); }
    for (unsigned at = 0; at < months.size(); ++at) { language_value(21 + at, months[at]); language_value(33 + at, months[at].substr(0, 3)); }
    state->language_info[50] = point;
    language_value(52, "^[yY]"); language_value(53, "^[nN]");
    language_value(54, "yes"); language_value(55, "no"); language_value(57, "md");
    // Both interfaces consult LC_MESSAGES, independently of the encoding
    // and numeric categories. The German affirmative accepts y as well as j.
    const std::array german{state->intern_name_locked("^[jJyY]"), state->language_info[53],
                            state->intern_name_locked("ja"), state->intern_name_locked("nein")};
    install(context, "_rpmatch", [state](auto& s, auto& m) -> std::uint64_t {
        const auto first = m.read8(s.x[0]);
        if (first == 'y' || first == 'Y') return 1;
        if (first == 'n' || first == 'N') return 0;
        if ((first == 'j' || first == 'J') && state->snapshot_locale(0, false).german_messages()) return 1;
        return UINT64_MAX;
    });
    for (const auto localized : {false, true}) install(context, localized ? "_nl_langinfo_l" : "_nl_langinfo", [state, empty, localized, german](auto& s, auto& m) {
        const auto data = state->snapshot_locale(localized ? s.x[1] : 0, localized);
        if (s.x[0] == 0) { // CODESET
            if (data.utf8_ctype()) return state->utf8_codeset;
            if (data.latin1_ctype()) return state->latin1_codeset;
            if (const auto dot = data.categories[1].find('.'); dot != std::string::npos) {
                std::lock_guard lock(state->mutex);
                return state->intern_name_locked(data.categories[1].substr(dot + 1));
            }
        }
        if (s.x[0] == 50) return m.read64(state->active_lconv(localized ? s.x[1] : 0, localized)); // RADIXCHAR
        if (s.x[0] >= 52 && s.x[0] <= 55 && data.german_messages()) return german[s.x[0] - 52];
        // POSIX specifies an empty string for an unrecognized item.
        return s.x[0] < state->language_info.size() ? state->language_info[static_cast<std::size_t>(s.x[0])] : empty;
    }, 0);
    const auto rune = context.allocate_guest(3208);
    write_string(memory, rune, "RuneMagA"); write_string(memory, rune + 8, "NONE");
    memory.write32(rune + 56, UINT32_MAX);
    for (unsigned value = 0; value < 256; ++value) {
        memory.write32(rune + 60 + value * 4, character_flags(value));
        memory.write32(rune + 1084 + value * 4, value >= 'A' && value <= 'Z' ? value + 32 : value);
        memory.write32(rune + 2108 + value * 4, value >= 'a' && value <= 'z' ? value - 32 : value);
    }
    context.install_export(std::string(library), "__DefaultRuneLocale", {rune, ExportKind::data});
    // Non-module C clients import __mb_cur_max as data. The extended
    // locale API has one additional underscore and follows uselocale().
    state->mb_cur_max = context.allocate_guest(4);
    memory.write32(state->mb_cur_max, 1);
    context.install_export(std::string(library), "___mb_cur_max", {state->mb_cur_max, ExportKind::data});
    install(context, "_setlocale", [state](auto& s, auto& m) {
        if (s.x[0] > 6) throw LocaleError{einval};
        std::optional<std::string> requested;
        if (s.x[1]) requested = string(m, s.x[1]);
        const auto result = state->set_global(static_cast<unsigned>(s.x[0]), requested);
        std::lock_guard lock(state->mutex);
        return state->intern_name_locked(result);
    }, 0);
    install(context, "_localeconv", [state](auto&, auto&) { return state->active_lconv(0, false); });
    install(context, "_localeconv_l", [state](auto& s, auto&) { return state->active_lconv(s.x[0], true); });
    install(context, "____mb_cur_max", [state](auto&, auto&) { return max_width(state->snapshot_locale(0, false).encoding()); });
    install(context, "___mb_cur_max_l", [state](auto& s, auto&) { return max_width(state->snapshot_locale(s.x[0], true).encoding()); });
    context.install_export(std::string(library), "____mb_cur_max_l", *context.resolve(library, "___mb_cur_max_l"));
    install(context, "_newlocale", [state](auto& s, auto& m) {
        // Darwin masks use one bit per category, starting at COLLATE bit zero.
        if (s.x[0] & ~63ULL) throw LocaleError{einval};
        const auto mask = static_cast<std::uint32_t>(s.x[0]);
        // A NULL name is the C locale (newlocale(3)); "" resolves from environment.
        const std::string raw_name = s.x[1] ? string(m, s.x[1]) : std::string("C");
        LocaleData base_data;
        if (s.x[2] != 0) base_data = state->snapshot_locale(s.x[2], true);
        for (unsigned bit = 0; bit < 6; ++bit)
            if (mask & (1U << bit)) state->select_category(base_data, category_for_bit[bit], raw_name);
        if (s.x[2] != 0 && s.x[2] != UINT64_MAX) {
            std::lock_guard lock(state->mutex);
            if (const auto it = state->locales.find(s.x[2]); it != state->locales.end()) {
                const auto existing_lconv = it->second.lconv_addr;
                if (it->second.categories[1] != base_data.categories[1]) state->discard_decoders_locked(s.x[2]);
                it->second = base_data;
                it->second.lconv_addr = existing_lconv;
                if (existing_lconv) {
                    m.write64(existing_lconv, uses_comma_decimal(base_data.categories[3]) ? state->comma_str : state->point_str);
                }
                return s.x[2];
            }
        }
        base_data.lconv_addr = 0;
        return state->create_locale(base_data);
    }, 0);
    install(context, "_duplocale", [state](auto& s, auto&) {
        auto data = state->snapshot_locale(s.x[0], true);
        data.lconv_addr = 0;
        return state->create_locale(data);
    }, 0);
    install(context, "_querylocale", [state](auto& s, auto&) {
        const auto mask = static_cast<std::uint32_t>(s.x[0]);
        if (!mask || (mask & ~0x3fU)) throw LocaleError{einval};
        const auto data = state->snapshot_locale(s.x[1], true);
        unsigned bit = 0;
        while (bit < 6 && !(mask & (1U << bit))) ++bit;
        std::lock_guard lock(state->mutex);
        return state->intern_name_locked(data.categories[category_for_bit[bit]]);
    }, 0);
    install(context, "_freelocale", [state](auto& s, auto&) {
        if (s.x[0] == 0 || s.x[0] == UINT64_MAX) throw LocaleError{einval};
        std::uint64_t lconv_to_free = 0;
        {
            std::lock_guard lock(state->mutex);
            const auto it = state->locales.find(s.x[0]);
            if (it == state->locales.end()) throw LocaleError{einval};
            lconv_to_free = it->second.lconv_addr;
            state->discard_decoders_locked(s.x[0]);
            state->locales.erase(it);
        }
        if (lconv_to_free) state->context.release_guest(lconv_to_free);
        state->context.release_guest(s.x[0]);
        return std::uint64_t{0};
    });
    install(context, "_uselocale", [state](auto& s, auto&) {
        state->check_locale(s.x[0]);
        const auto identity = state->context.current_thread()->identity;
        std::lock_guard lock(state->mutex);
        const auto found = state->current_locales.find(identity);
        const auto previous = found == state->current_locales.end() ? UINT64_MAX : found->second;
        if (s.x[0]) state->current_locales.insert_or_assign(identity, s.x[0]);
        return previous;
    }, 0);
    const std::array<std::pair<const char*, std::uint32_t>, 12> classifications{{
        {"alnum", 0x500}, {"alpha", 0x100}, {"blank", 0x20000}, {"cntrl", 0x200},
        {"digit", 0x400}, {"graph", 0x800}, {"lower", 0x1000}, {"print", 0x40000},
        {"punct", 0x2000}, {"space", 0x4000}, {"upper", 0x8000}, {"xdigit", 0x10000}}};
    for (const auto& [name, mask] : classifications) for (const auto wide : {false, true}) for (const auto localized : {false, true}) {
        install(context, std::string(wide ? "_isw" : "_is") + name + (localized ? "_l" : ""), [state, wide, localized, mask](auto& s, auto&) {
            const auto c = static_cast<std::uint32_t>(s.x[0]);
            const auto character = state->character(c, wide, localized ? s.x[1] : 0, localized);
            return static_cast<std::uint64_t>((character.flags() & mask) != 0);
        });
    }
    for (const auto upper : {false, true}) for (const auto wide : {false, true}) for (const auto localized : {false, true})
        install(context, std::string(wide ? "_tow" : "_to") + (upper ? "upper" : "lower") + (localized ? "_l" : ""), [state, upper, wide, localized](auto& s, auto&) {
            const auto c = static_cast<std::uint32_t>(s.x[0]);
            const auto character = state->character(c, wide, localized ? s.x[1] : 0, localized);
            const auto mapped = character.map_case(c, upper);
            return static_cast<std::uint64_t>(!wide && mapped > 255 ? c : mapped);
        });
    install(context, "_wctype", [classifications](auto& s, auto& m) {
        const auto name = string(m, s.x[0]);
        for (const auto& [candidate, mask] : classifications) if (name == candidate) return static_cast<std::uint64_t>(mask);
        return std::uint64_t{0};
    });
    for (const auto localized : {false, true}) install(context, localized ? "_iswctype_l" : "_iswctype", [state, localized](auto& s, auto&) {
        const auto c = static_cast<std::uint32_t>(s.x[0]);
        const auto character = state->character(c, true, localized ? s.x[2] : 0, localized);
        return static_cast<std::uint64_t>((character.flags() & s.x[1]) != 0);
    });
    install(context, "_isascii", [](auto& s, auto&) { return static_cast<std::uint64_t>(s.x[0] <= 127); });
    for (const bool localized : {false, true}) {
        install(context, localized ? "_wcwidth_l" : "_wcwidth", [state, localized](auto& s, auto&) {
            const auto c = static_cast<std::uint32_t>(s.x[0]);
            return static_cast<std::uint64_t>(state->character(c, true, localized ? s.x[1] : 0, localized).width());
        });
        install(context, localized ? "_wcswidth_l" : "_wcswidth", [state, localized](auto& s, auto& m) -> std::uint64_t {
            const auto data = state->snapshot_locale(localized ? s.x[2] : 0, localized);
            std::uint64_t total = 0;
            for (std::uint64_t at = 0; at < s.x[1]; ++at) {
                const auto c = m.read32(checked(s.x[0], at * 4));
                if (!c) break;
                const auto width = data.character(c, true).width();
                if (width < 0) return UINT64_MAX;
                total += static_cast<unsigned>(width);
                if (total > INT_MAX) throw LocaleError{84}; // EOVERFLOW
            }
            return total;
        });
    }
    install(context, "___maskrune", [state](auto& s, auto&) {
        const auto c = static_cast<std::uint32_t>(s.x[0]);
        return static_cast<std::uint64_t>(state->character(c, true).flags()) & s.x[1];
    });
    install(context, "___tolower", [state](auto& s, auto&) {
        const auto c = static_cast<std::uint32_t>(s.x[0]);
        return static_cast<std::uint64_t>(state->character(c, true).map_case(c, false));
    });
    install(context, "___toupper", [state](auto& s, auto&) {
        const auto c = static_cast<std::uint32_t>(s.x[0]);
        return static_cast<std::uint64_t>(state->character(c, true).map_case(c, true));
    });
    install(context, "_toascii", [](auto& s, auto&) { return s.x[0] & 127; });
    // Darwin's unsuffixed lookup takes bytes. The explicit-locale entry
    // takes a 32-bit wchar_t string and reports a count of wide characters.
    for (const auto wide : {false, true}) install(context, wide ? "___collate_lookup_l" : "___collate_lookup", [state, wide](auto& s, auto& m) {
        const auto store = [&](std::uint32_t count, std::uint32_t primary, std::uint32_t secondary) {
            m.write32(s.x[1], count);
            m.write32(s.x[2], primary);
            m.write32(s.x[3], secondary);
            return std::uint64_t{0};
        };
        const auto data = state->snapshot_locale(wide ? s.x[4] : 0, wide);
        std::uint32_t scalar{}, count{};
        try {
            count = static_cast<std::uint32_t>(collating_scalar(m, s.x[0], wide, data, scalar));
            if (!count || data.binary_collation()) return store(count, scalar, 0);
            if (data.legacy) {
                std::u32string input(1, static_cast<char32_t>(scalar));
                std::array<std::uint32_t, 11> consumed{0, count};
                while (input.size() < data.legacy->longest()) {
                    const auto address = checked(s.x[0], count * (wide ? 4ULL : 1ULL));
                    const auto length = collating_scalar(m, address, wide, data, scalar);
                    if (!length) break;
                    input.push_back(static_cast<char32_t>(scalar));
                    count += static_cast<std::uint32_t>(length);
                    consumed[input.size()] = count;
                }
                const auto [used, primary, secondary] = data.legacy->lookup(input);
                return store(consumed[used], primary, secondary);
            }
            std::u16string text;
            append_scalar(text, scalar);
            const auto key = sort_key(data, text);
            std::string_view levels(key);
            const auto primary = collation_level(levels);
            const auto secondary = collation_level(levels);
            if (primary == UINT32_MAX || secondary == UINT32_MAX) return store(count, UINT32_MAX, UINT32_MAX);
            // NLS omits the default accent level. Ignorable elements have
            // neither a primary nor a secondary weight.
            return store(count, primary, primary ? std::max(secondary, 1U) : 0);
        } catch (const LocaleError& error) {
            state->context.set_errno(error.value);
            if (!wide && error.value == eilseq) return store(1, m.read8(s.x[0]), 0);
            return store(count, UINT32_MAX, UINT32_MAX);
        }
    });
    for (const auto wide : {false, true}) for (const auto localized : {false, true}) {
        install(context, std::string(wide ? "_wcscoll" : "_strcoll") + (localized ? "_l" : ""), [state, wide, localized](auto& s, auto& m) {
            const auto data = state->snapshot_locale(localized ? s.x[2] : 0, localized);
            if (!data.binary_collation()) {
                const auto a = collating_key(m, s.x[0], wide, data), b = collating_key(m, s.x[1], wide, data);
                return static_cast<std::uint64_t>(static_cast<std::int64_t>((a > b) - (a < b)));
            }
            if (wide) { const auto a = wide_string(m, s.x[0]), b = wide_string(m, s.x[1]); return static_cast<std::uint64_t>(static_cast<std::int64_t>((a > b) - (a < b))); }
            const auto a = string(m, s.x[0]), b = string(m, s.x[1]);
            return static_cast<std::uint64_t>(static_cast<std::int64_t>((a > b) - (a < b)));
        });
        install(context, std::string(wide ? "_wcsxfrm" : "_strxfrm") + (localized ? "_l" : ""), [state, wide, localized](auto& s, auto& m) {
            const auto data = state->snapshot_locale(localized ? s.x[3] : 0, localized);
            if (wide) {
                std::vector<std::uint32_t> value;
                if (data.binary_collation()) value = wide_string(m, s.x[1]);
                else {
                    const auto key = collating_key(m, s.x[1], true, data);
                    for (char byte : key) value.push_back(static_cast<unsigned char>(byte));
                }
                if (s.x[2] > value.size()) {
                    for (std::size_t at = 0; at < value.size(); ++at) m.write32(checked(s.x[0], at * 4), value[at]);
                    m.write32(checked(s.x[0], value.size() * 4), 0);
                }
                return static_cast<std::uint64_t>(value.size());
            }
            const auto value = data.binary_collation() ? string(m, s.x[1]) : collating_key(m, s.x[1], false, data);
            if (s.x[2] > value.size()) write_string(m, s.x[0], value);
            return static_cast<std::uint64_t>(value.size());
        });
    }
    install(context, "_wcslen", [](auto& s, auto& m) { return static_cast<std::uint64_t>(wide_string(m, s.x[0]).size()); });
    install(context, "_wmemchr", [](auto& s, auto& m) { for (std::uint64_t at = 0; at < s.x[2]; ++at) if (m.read32(checked(s.x[0], at * 4)) == static_cast<std::uint32_t>(s.x[1])) return checked(s.x[0], at * 4); return std::uint64_t{0}; });
    install(context, "_wmemcmp", [](auto& s, auto& m) { for (std::uint64_t at = 0; at < s.x[2]; ++at) { const auto a = m.read32(checked(s.x[0], at * 4)), b = m.read32(checked(s.x[1], at * 4)); if (a != b) return static_cast<std::uint64_t>(static_cast<std::int64_t>((a > b) - (a < b))); } return std::uint64_t{0}; });
    for (const auto move : {false, true}) install(context, move ? "_wmemmove" : "_wmemcpy", [move](auto& s, auto& m) { if (s.x[2] > UINT64_MAX / 4) throw LocaleError{einval}; m.copy_bytes(s.x[0], s.x[1], s.x[2] * 4, move); return s.x[0]; });
    install(context, "_wmemset", [](auto& s, auto& m) { if (s.x[2] > 1024 * 1024) throw LocaleError{einval}; for (std::uint64_t at = 0; at < s.x[2]; ++at) m.write32(checked(s.x[0], at * 4), static_cast<std::uint32_t>(s.x[1])); return s.x[0]; });
    for (const auto localized : {false, true}) {
        install(context, localized ? "_btowc_l" : "_btowc", [state, localized](auto& s, auto&) {
            const auto encoding = state->snapshot_locale(localized ? s.x[1] : 0, localized).encoding();
            const auto ch = static_cast<std::int32_t>(s.x[0]);
            if (ch < 0 || ch > (encoding == Encoding::single_byte ? 255 : 127)) return static_cast<std::uint64_t>(UINT32_MAX);
            return static_cast<std::uint64_t>(static_cast<std::uint32_t>(ch));
        });
        install(context, localized ? "_wctob_l" : "_wctob", [state, localized](auto& s, auto&) {
            const auto encoding = state->snapshot_locale(localized ? s.x[1] : 0, localized).encoding();
            const auto wc = static_cast<std::uint32_t>(s.x[0]);
            return wc <= (encoding == Encoding::single_byte ? 255U : 127U) ? static_cast<std::uint64_t>(wc) : static_cast<std::uint64_t>(UINT32_MAX);
        });
        install(context, localized ? "_mbsinit_l" : "_mbsinit", [state, localized](auto& s, auto& m) {
            const auto encoding = state->snapshot_locale(localized ? s.x[1] : 0, localized).encoding();
            return std::uint64_t{initial_mbstate(m, s.x[0], encoding)};
        });
        for (const bool restartable : {false, true}) for (const bool length_only : {false, true}) {
            const auto name = length_only ? (restartable ? "_mbrlen" : "_mblen") : (restartable ? "_mbrtowc" : "_mbtowc");
            install(context, std::string(name) + (localized ? "_l" : ""), [state, localized, length_only, restartable](auto& s, auto& m) {
                const auto offset = length_only ? 0 : 1;
                const auto dst = length_only ? std::uint64_t{0} : s.x[0];
                const auto src = s.x[offset], n = s.x[offset + 1];
                const auto ps = restartable ? s.x[offset + 2] : 0;
                const auto locale = localized ? s.x[offset + (restartable ? 3 : 2)] : 0;
                const auto encoding = state->snapshot_locale(locale, localized).encoding();
                ConversionState scratch{};
                const auto implicit = !ps && encoding != Encoding::single_byte ? state->implicit_decoders(locale) : nullptr;
                auto& internal = !implicit ? scratch : restartable ?
                    (length_only ? implicit->length : implicit->character) :
                    (length_only ? implicit->legacy_length : implicit->legacy_character);
                if (!restartable && !src) {
                    internal = {};
                    return std::uint64_t{0};
                }
                const auto result = decode_character(state->context, m, encoding, dst, src, n, ps, internal);
                if (!restartable && result == UINT64_MAX - 1) throw LocaleError{eilseq};
                return result;
            });
        }
        for (const bool restartable : {false, true}) {
            const auto name = std::string(restartable ? "_wcrtomb" : "_wctomb") + (localized ? "_l" : "");
            install(context, name, [state, localized, restartable](auto& s, auto& m) {
                const auto locale = localized ? s.x[restartable ? 3 : 2] : 0;
                const auto encoding = state->snapshot_locale(locale, localized).encoding();
                if (restartable && !initial_mbstate(m, s.x[2], encoding)) throw LocaleError{einval};
                if (!s.x[0]) return static_cast<std::uint64_t>(restartable);
                std::array<std::uint8_t, 4> bytes{};
                const auto len = encode_character(encoding, static_cast<std::uint32_t>(s.x[1]), bytes);
                m.write_bytes(s.x[0], std::span(bytes.data(), len));
                return static_cast<std::uint64_t>(len);
            });
        }
        enum class StringApi { plain, restartable, bounded };
        for (const auto api : {StringApi::plain, StringApi::restartable, StringApi::bounded}) {
            const bool plain = api == StringApi::plain, bounded = api == StringApi::bounded;
            const auto to_wide = plain ? "_mbstowcs" : bounded ? "_mbsnrtowcs" : "_mbsrtowcs";
            const auto from_wide = plain ? "_wcstombs" : bounded ? "_wcsnrtombs" : "_wcsrtombs";
            install(context, std::string(to_wide) + (localized ? "_l" : ""), [state, localized, bounded, plain](auto& s, auto& m) {
                const auto locale = localized ? s.x[plain ? 3 : bounded ? 5 : 4] : 0;
                const auto encoding = state->snapshot_locale(locale, localized).encoding();
                const auto ps = plain ? 0 : s.x[bounded ? 4 : 3];
                auto cursor = plain ? s.x[1] : m.read64(s.x[1]);
                const bool update = !plain && s.x[0];
                const auto max_bytes = bounded ? s.x[2] : std::uint64_t{1024 * 1024};
                const auto capacity = s.x[0] ? s.x[bounded ? 3 : 2] : UINT64_MAX;
                std::uint64_t count = 0, used = 0;
                ConversionState scratch{};
                // Plain mbstowcs always starts with a fresh conversion state.
                const auto implicit = !plain && !ps && encoding != Encoding::single_byte ? state->implicit_decoders(locale) : nullptr;
                auto& internal = implicit ? (bounded ? implicit->bounded_sequence : implicit->sequence) : scratch;
                while (used < max_bytes && count < capacity) {
                    const auto avail = max_bytes - used;
                    const auto dst = s.x[0] ? checked(s.x[0], count * 4) : std::uint64_t{0};
                    std::uint64_t step{};
                    try {
                        step = decode_character(state->context, m, encoding, dst, cursor, avail, ps, internal);
                    } catch (const LocaleError&) {
                        if (update) m.write64(s.x[1], cursor);
                        throw;
                    }
                    if (step == UINT64_MAX - 1) {
                        cursor = checked(cursor, avail);
                        break;
                    }
                    if (!step) { if (update) m.write64(s.x[1], 0); return count; }
                    cursor = checked(cursor, step);
                    used += step;
                    ++count;
                }
                if (update) m.write64(s.x[1], cursor);
                return count;
            });
            install(context, std::string(from_wide) + (localized ? "_l" : ""), [state, localized, bounded, plain](auto& s, auto& m) {
                const auto locale = localized ? s.x[plain ? 3 : bounded ? 5 : 4] : 0;
                const auto encoding = state->snapshot_locale(locale, localized).encoding();
                if (!plain && !initial_mbstate(m, s.x[bounded ? 4 : 3], encoding)) throw LocaleError{einval};
                const auto cursor = plain ? s.x[1] : m.read64(s.x[1]);
                const bool update = !plain && s.x[0];
                const auto max_wchars = bounded ? s.x[2] : std::uint64_t{1024 * 1024};
                const auto capacity = s.x[0] ? s.x[bounded ? 3 : 2] : UINT64_MAX;
                std::uint64_t wcount = 0, bcount = 0;
                while (wcount < max_wchars && bcount < capacity) {
                    const auto value = m.read32(checked(cursor, wcount * 4));
                    std::array<std::uint8_t, 4> bytes{};
                    std::size_t len;
                    try { len = encode_character(encoding, value, bytes); }
                    catch (const LocaleError&) { if (update) m.write64(s.x[1], checked(cursor, wcount * 4)); throw; }
                    if (!value) {
                        if (s.x[0]) m.write8(checked(s.x[0], bcount), 0);
                        if (update) m.write64(s.x[1], 0);
                        return bcount;
                    }
                    if (len > capacity - bcount) break;
                    if (s.x[0]) m.write_bytes(checked(s.x[0], bcount), std::span(bytes.data(), len));
                    bcount += len;
                    ++wcount;
                }
                if (update) m.write64(s.x[1], checked(cursor, wcount * 4));
                return bcount;
            });
        }
    }
    for (const auto floating : {0, 1, 2}) for (const auto wide : {false, true}) for (const auto localized : {false, true}) {
        const auto name = std::string(wide ? "_wcs" : "_str") + (floating == 0 ? "tof" : (floating == 1 ? "tod" : "told")) + (localized ? "_l" : "");
        install(context, name, [state, floating, wide, localized](auto& s, auto& m) {
            const auto lconv_addr = state->active_lconv(localized ? s.x[2] : 0, localized);
            const auto dp_ptr = m.read64(lconv_addr);
            std::string dp = dp_ptr ? string(m, dp_ptr) : std::string(".");
            if (dp.empty()) dp = ".";
            std::string input;
            if (wide) { for (const auto value : wide_string(m, s.x[0])) { if (value > 127) throw LocaleError{eilseq}; input += static_cast<char>(value); } }
            else input = string(m, s.x[0]);

            std::size_t start = 0;
            while (start < input.size() && (input[start] == ' ' || (input[start] >= '\t' && input[start] <= '\r'))) ++start;
            const bool negative = start < input.size() && input[start] == '-';
            if (start < input.size() && (negative || input[start] == '+')) ++start;
            const bool single = floating == 0;
            const auto sign = single ? 0x80000000ULL : 0x8000000000000000ULL;
            const auto infinity = single ? 0x7f800000ULL : 0x7ff0000000000000ULL;
            const auto finish = [&](std::uint64_t magnitude, std::size_t consumed) {
                if (s.x[1]) m.write64(s.x[1], checked(s.x[0], static_cast<std::uint64_t>(consumed) * (wide ? 4 : 1)));
                s.v[0] = {magnitude | (negative && consumed ? sign : 0), 0};
                return s.x[0];
            };
            const auto starts = [&](std::string_view lit) {
                if (start + lit.size() > input.size()) return false;
                for (std::size_t i = 0; i < lit.size(); ++i)
                    if ((input[start + i] | 0x20) != lit[i]) return false;
                return true;
            };
            if (starts("inf")) return finish(infinity, start + (starts("infinity") ? 8 : 3));
            if (starts("nan")) {
                std::size_t end = start + 3;
                std::string_view tag;
                if (end < input.size() && input[end] == '(') {
                    std::size_t i = end + 1;
                    while (i < input.size() && ((input[i] >= '0' && input[i] <= '9') ||
                           (input[i] >= 'a' && input[i] <= 'z') || (input[i] >= 'A' && input[i] <= 'Z') || input[i] == '_')) ++i;
                    if (i < input.size() && input[i] == ')') {
                        tag = std::string_view(input).substr(end + 1, i - end - 1);
                        end = i + 1;
                    }
                }
                return finish(numeric_detail::nan_bits(tag, single), end);
            }

            std::size_t dp_pos = std::string::npos;
            if (dp != ".") {
                std::size_t pos = start;
                const bool hex = pos + 1 < input.size() && input[pos] == '0' && (input[pos + 1] == 'x' || input[pos + 1] == 'X');
                if (hex) pos += 2;
                while (pos < input.size() && numeric_detail::hex_digit(input[pos]) < (hex ? 16U : 10U)) ++pos;
                if (input.compare(pos, dp.size(), dp) == 0) {
                    dp_pos = pos;
                    input.replace(pos, dp.size(), ".");
                } else if (pos < input.size() && input[pos] == '.') input.resize(pos);
            }

            const auto mode = (s.fpcr >> 22) & 3U;
            const bool away = mode == (negative ? 2U : 1U);
            if (starts("0x")) {
                const auto parsed = parse_hex_float(std::string_view(input).substr(start), single, !mode, away);
                if (parsed.status & (4U | 8U)) state->context.set_errno(erange);
                numeric_detail::merge_status(s, parsed.status);
                const auto consumed = start + parsed.consumed;
                return finish(parsed.magnitude, consumed + (consumed > dp_pos ? dp.size() - 1 : 0));
            }
            char* end = nullptr;
            std::uint64_t bits;
            bool host_range;
            std::uint32_t status;
            {
                numeric_detail::FloatingEnvironment env(s.fpcr);
#ifdef _WIN32
                bits = single ? std::bit_cast<std::uint32_t>(_strtof_l(input.c_str(), &end, state->host_locale))
                              : std::bit_cast<std::uint64_t>(_strtod_l(input.c_str(), &end, state->host_locale));
#else
                bits = single ? std::bit_cast<std::uint32_t>(std::strtof(input.c_str(), &end))
                              : std::bit_cast<std::uint64_t>(std::strtod(input.c_str(), &end));
#endif
                host_range = errno == ERANGE;
                status = env.status();
            }
            auto consumed = static_cast<std::size_t>(end - input.c_str());
            if (!consumed) return finish(0, 0);
            auto magnitude = bits & ~sign;
            // Darwin tests tininess after rounding. Some hosts report ERANGE
            // even when a tiny value rounded to the smallest normal instead.
            const auto min_normal = single ? 0x00800000ULL : 0x0010000000000000ULL;
            if (magnitude <= min_normal) {
                const auto token = std::string_view(input).substr(start, consumed - start);
                const auto rounded = round_tiny_decimal(token, single, !mode, away);
                magnitude = rounded.magnitude;
                status = rounded.inexact ? 16U : 0U;
                // Darwin's decimal ERANGE includes exact subnormals. The
                // floating-point underflow flag requires an inexact result.
                if (magnitude < min_normal && (magnitude || rounded.inexact)) {
                    state->context.set_errno(erange);
                    if (rounded.inexact) status |= 8U;
                }
            } else if (magnitude == infinity || (magnitude == infinity - 1 && host_range)) {
                if (mode && !away) magnitude = infinity - 1;
                state->context.set_errno(erange);
                status |= 4U | 16U;
            }
            numeric_detail::merge_status(s, status);
            if (consumed > dp_pos) consumed += dp.size() - 1;
            return finish(magnitude, consumed);
        });
    }
    for (const auto unsigned_value : {false, true}) for (const auto wide : {false, true}) for (const auto localized : {false, true}) {
        // strtol, strtoul, strtoll and strtoull are DarwinServices' (services.cpp).
        if (!wide && !localized) continue;
        for (const auto long_long : {false, true}) install(context, std::string(wide ? "_wcs" : "_str") + (unsigned_value ? (long_long ? "toull" : "toul") : (long_long ? "toll" : "tol")) + (localized ? "_l" : ""), [state, unsigned_value, wide, localized](auto& s, auto& m) {
            if (localized) state->check_locale(s.x[3]);
            const auto base = static_cast<std::int32_t>(s.x[2]);
            if (base != 0 && (base < 2 || base > 36)) {
                if (s.x[1]) m.write64(s.x[1], s.x[0]);
                state->context.set_errno(einval);
                return std::uint64_t{0};
            }
            std::string input;
            if (wide) { for (const auto value : wide_string(m, s.x[0])) { if (value > 127) throw LocaleError{eilseq}; input += static_cast<char>(value); } }
            else input = string(m, s.x[0]);
            char* end = nullptr;
            errno = 0;
            const auto value = unsigned_value ? std::strtoull(input.c_str(), &end, base) : static_cast<unsigned long long>(std::strtoll(input.c_str(), &end, base));
            auto consumed = static_cast<std::size_t>(end - input.c_str());
            if (consumed == 0 && (base == 0 || base == 16)) {
                std::size_t at = 0;
                while (at < input.size() && (input[at] == ' ' || (input[at] >= '\t' && input[at] <= '\r'))) ++at;
                if (at < input.size() && (input[at] == '+' || input[at] == '-')) ++at;
                if (at + 1 < input.size() && input[at] == '0' && (input[at + 1] == 'x' || input[at + 1] == 'X'))
                    consumed = at + 1;
            }
            if (s.x[1]) m.write64(s.x[1], checked(s.x[0], static_cast<std::uint64_t>(consumed) * (wide ? 4 : 1)));
            if (errno == ERANGE) state->context.set_errno(erange);
            return static_cast<std::uint64_t>(value);
        }, 0);
    }
    install(context, "_catopen", [state](auto& s, auto& m) {
        if (!s.x[0]) throw LocaleError{einval};
        const auto sets = catalogs::find(*state, string(m, s.x[0]), static_cast<int>(s.x[1]) == 1);
        return catalogs::open(state->context, sets);
    });
    install(context, "_catgets", [&context](auto& s, auto&) {
        return catalogs::lookup(context, s.x[0], static_cast<std::uint32_t>(s.x[1]),
                                static_cast<std::uint32_t>(s.x[2]), s.x[3]);
    });
    install(context, "_catclose", [&context](auto& s, auto& m) {
        const auto handle = s.x[0];
        if (!catalogs::extent(context, handle)) throw LocaleError{catalogs::ebadf};
        m.write64(handle, 0);
        catalogs::service(context, "_free", handle);
        return std::uint64_t{0};
    });
    return {[state](std::uint64_t handle) {
        try { state->check_locale(handle); return true; }
        catch (const LocaleError&) { return false; }
    }, [state] { return state->is_utf8(0, false); }, [state] { return state->current_handle(); }};
}

} // namespace alchemy
