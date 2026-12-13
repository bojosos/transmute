#include "alchemy/darwin/libsystem/misc/log_store.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace alchemy::gui::completion_kit::logs {
namespace {

constexpr std::size_t store_limit = 100000;   // oldest entries go first
constexpr int field_limit = 511;
constexpr int string_limit = 65536;

struct Argument {
    std::uint8_t descriptor{}, size{};
    std::uint64_t value{};
    unsigned kind() const { return descriptor >> 4; }
};

std::vector<Argument> arguments_of(std::span<const std::uint8_t> buffer) {
    std::vector<Argument> result;
    if (buffer.size() < 2) return result;
    const auto count = buffer[1];
    std::size_t at = 2;
    for (unsigned index = 0; index < count && at + 2 <= buffer.size(); ++index) {
        Argument argument;
        argument.descriptor = buffer[at];
        argument.size = buffer[at + 1];
        at += 2;
        if (at + argument.size > buffer.size()) break;
        std::memcpy(&argument.value, buffer.data() + at, std::min<std::size_t>(argument.size, 8));
        at += argument.size;
        result.push_back(argument);
    }
    return result;
}

// Widths and precisions are guest-controlled. Limit them before formatting.
int decimal(std::string_view format, std::size_t& at) {
    int value{};
    while (at < format.size() && format[at] >= '0' && format[at] <= '9')
        value = std::min(string_limit, value * 10 + (format[at++] - '0'));
    return value;
}

bool redact(std::string_view annotations, char conversion, const Argument& argument) {
    // Low descriptor bits are private (1), public (2) and sensitive (5).
    // An explicit restriction wins even when the descriptor disagrees.
    if (argument.descriptor & 5) return true;
    bool visible = (argument.descriptor & 2) != 0;
    while (!annotations.empty()) {
        const auto comma = annotations.find(',');
        auto tag = annotations.substr(0, comma);
        while (!tag.empty() && tag.front() == ' ') tag.remove_prefix(1);
        while (!tag.empty() && tag.back() == ' ') tag.remove_suffix(1);
        if (tag == "private" || tag == "sensitive" || tag.starts_with("mask.")) return true;
        if (tag == "public") visible = true;
        if (comma == std::string_view::npos) break;
        annotations.remove_prefix(comma + 1);
    }
    // Dynamic text, objects and pointer values are private by default.
    return !visible && (std::string_view("sS@pP").find(conversion) != std::string_view::npos ||
                        (argument.kind() >= 2 && argument.kind() <= 5));
}

} // namespace

void Store::record(Entry entry) {
    std::lock_guard lock(mutex_);
    if (entries_.size() >= store_limit)
        entries_.erase(entries_.begin(), entries_.begin() + static_cast<std::ptrdiff_t>(store_limit / 10));
    entries_.push_back(std::move(entry));
}

std::vector<Entry> Store::entries() const {
    std::lock_guard lock(mutex_);
    return entries_;
}

std::string compose(std::string_view format, std::span<const std::uint8_t> buffer,
                    const std::function<std::string(std::uint64_t, std::size_t)>& c_string,
                    const std::function<std::string(std::uint64_t)>& describe, const ReadSlot& variadic) {
    const auto arguments = arguments_of(buffer);
    std::size_t next = 0;
    const auto take = [&](std::uint8_t size) -> Argument {
        if (variadic) return {0, size, variadic(next++)};
        return next < arguments.size() ? arguments[next++] : Argument{};
    };
    std::string out;
    for (std::size_t i = 0; i < format.size(); ++i) {
        if (format[i] != '%') { out.push_back(format[i]); continue; }
        if (i + 1 < format.size() && format[i + 1] == '%') { out.push_back('%'); ++i; continue; }
        std::size_t j = i + 1;
        std::string_view annotations;
        if (j < format.size() && format[j] == '{') {   // {public}, {private}, {bool}, ...
            const auto close = format.find('}', j);
            if (close == std::string_view::npos) { out.append(format.substr(i)); break; }
            annotations = format.substr(j + 1, close - j - 1);
            j = close + 1;
        }
        // Clang prefixes a masked conversion with a mask descriptor. It is
        // metadata, not one of the values consumed by printf.
        const bool masked = next < arguments.size() && arguments[next].kind() == 7;
        if (masked) ++next;
        std::string spec = "%";
        while (j < format.size() && std::string_view("-+ #0").find(format[j]) != std::string_view::npos) spec.push_back(format[j++]);
        int width = 0, precision = -1;
        if (j < format.size() && format[j] == '*') {
            ++j;
            width = static_cast<std::int32_t>(take(4).value);
        } else width = decimal(format, j);
        width = std::clamp(width, -field_limit, field_limit);
        if (width < 0) { spec.push_back('-'); width = -width; }
        if (width) spec += std::to_string(width);
        if (j < format.size() && format[j] == '.') {
            ++j;
            if (j < format.size() && format[j] == '*') {
                ++j;
                precision = static_cast<std::int32_t>(take(4).value);
            } else precision = decimal(format, j);
        }
        const auto length_start = j;
        while (j < format.size() && std::string_view("hlqjztL").find(format[j]) != std::string_view::npos) ++j;
        const auto length = format.substr(length_start, j - length_start);
        if (j >= format.size()) { out.append(format.substr(i)); break; }
        const char conversion = format[j];
        i = j;
        // A literal limit (%.3s) also emits a count record for the packed ABI.
        // Swift can provide a count even without a '.' in the format.
        if (next < arguments.size() && arguments[next].kind() == 1) {
            const auto count = static_cast<std::int32_t>(take(4).value);
            if (count >= 0) precision = precision < 0 ? count : std::min(count, precision);
        }
        if (precision >= 0) spec += "." + std::to_string(std::min(precision, field_limit));
        if (conversion == 'm' && variadic) { out += "<decode: unsupported format %m>"; continue; }
        const bool integer = std::string_view("diuoxXc").find(conversion) != std::string_view::npos;
        auto argument = take(integer && (length.empty() || length[0] == 'h') ? 4 : 8);
        if (masked || redact(annotations, conversion, argument)) { out += "<private>"; continue; }
        if (!argument.size || argument.size > 8) { out += "<decode: missing data>"; continue; }
        if (integer) {
            if (length == "hh") argument.size = 1;
            else if (length == "h") argument.size = 2;
            if (argument.size < 8) argument.value &= (std::uint64_t{1} << (8 * argument.size)) - 1;
        }
        char text[field_limit + 1]{};
        switch (conversion) {
        case 'd': case 'i': {
            auto value = static_cast<long long>(argument.value);
            if (argument.size == 4) value = static_cast<std::int32_t>(value);
            else if (argument.size == 2) value = static_cast<std::int16_t>(value);
            else if (argument.size == 1) value = static_cast<std::int8_t>(value);
            std::snprintf(text, sizeof(text), (spec + "lld").c_str(), value);
            out += text;
            break;
        }
        case 'u': case 'o': case 'x': case 'X': case 'c': {
            const auto value = argument.value;
            if (conversion == 'c') std::snprintf(text, sizeof(text), (spec + "c").c_str(), static_cast<int>(value & 0xff));
            else std::snprintf(text, sizeof(text), (spec + "ll" + conversion).c_str(), static_cast<unsigned long long>(value));
            out += text;
            break;
        }
        case 'p':
            std::snprintf(text, sizeof(text), "0x%llx", static_cast<unsigned long long>(argument.value));
            out += text;
            break;
        case 'f': case 'F': case 'e': case 'E': case 'g': case 'G': case 'a': case 'A': {
            double value{};
            if (argument.size == 4) value = std::bit_cast<float>(static_cast<std::uint32_t>(argument.value));
            else value = std::bit_cast<double>(argument.value);
            std::snprintf(text, sizeof(text), (spec + conversion).c_str(), value);
            out += text;
            break;
        }
        case 's': case '@': {
            if (argument.size != 8 || (!variadic && argument.kind() != (conversion == 's' ? 2u : 4u))) {
                out += "<decode: invalid pointer>";
                break;
            }
            const auto limit = static_cast<std::size_t>(precision < 0 ? string_limit : std::min(precision, string_limit));
            std::string string = "(null)";
            if (argument.value) string = conversion == 's' ? c_string(argument.value, limit) : describe(argument.value);
            if (string.size() > limit) string.resize(limit);
            const auto padding = static_cast<std::size_t>(width) > string.size() ? static_cast<std::size_t>(width) - string.size() : 0;
            const bool left = spec.find('-') != std::string::npos;
            if (!left) out.append(padding, ' ');
            out += string;
            if (left) out.append(padding, ' ');
            break;
        }
        default:
            out += "<decode: unsupported format %";
            out.push_back(conversion);
            out.push_back('>');
            break;
        }
    }
    return out;
}

} // namespace alchemy::gui::completion_kit::logs
