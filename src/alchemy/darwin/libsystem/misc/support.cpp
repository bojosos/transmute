#define _CRT_SECURE_NO_WARNINGS
#include "alchemy/darwin_support.hpp"
#include "alchemy/darwin/libsystem/errno.hpp"
#include "alchemy/darwin_version.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/time.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <ctime>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace alchemy {
namespace {
constexpr std::string_view system_library = "/usr/lib/libSystem.B.dylib";
constexpr std::uint64_t string_limit = 1024 * 1024, transfer_limit = 256ULL * 1024 * 1024;
constexpr std::uint32_t einval = 22, erange = 34, eoverflow = 84;
struct SupportError { std::uint32_t value; };
std::uint64_t add(std::uint64_t address, std::uint64_t amount) {
    if (amount > UINT64_MAX - address) throw SupportError{14};
    return address + amount;
}
void validate(const transmute::GuestMemory& memory, std::uint64_t address, std::uint64_t length, bool writable) {
    const auto end = add(address, length);
    while (address < end) {
        const auto region = memory.query_region(address);
        if (!region || !region->readable || (writable && !region->writable) || address < region->base ||
            address - region->base >= region->size) throw SupportError{14};
        address = std::min(end, add(region->base, region->size));
    }
}
std::string text(const transmute::GuestMemory& memory, std::uint64_t address) {
    bool terminated{};
    const auto bytes = memory.read_string(address, 1, string_limit, &terminated);
    if (!terminated) throw std::runtime_error("Darwin support string exceeds 1 MiB");
    return {bytes.begin(), bytes.end()};
}
std::string prefix(const transmute::GuestMemory& memory, std::uint64_t address,
                   std::uint64_t maximum, bool* terminated = nullptr) {
    bool ended{};
    const auto bytes = memory.read_string(address, 1,
        static_cast<std::size_t>(std::min(maximum, string_limit)), &ended);
    if (!ended && maximum > string_limit) throw std::runtime_error("Darwin bounded string exceeds 1 MiB");
    if (terminated) *terminated = ended;
    return {bytes.begin(), bytes.end()};
}
[[noreturn]] void fortified(std::string_view operation) {
    throw std::runtime_error("Darwin fortified " + std::string(operation) + " exceeds destination bound");
}
void put_text(transmute::GuestMemory& memory, std::uint64_t address, std::string_view value) {
    memory.write_bytes(address, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
    memory.write8(add(address, value.size()), 0);
}
std::vector<std::uint32_t> wide(const transmute::GuestMemory& memory, std::uint64_t address) {
    std::vector<std::uint32_t> result;
    for (std::uint64_t index = 0; index < string_limit; ++index) {
        const auto value = memory.read32(add(address, index * 4));
        if (!value) return result;
        result.push_back(value);
    }
    throw std::runtime_error("Darwin support wide string exceeds limit");
}
void put_wide(transmute::GuestMemory& memory, std::uint64_t address, std::span<const std::uint32_t> values) {
    for (std::size_t index = 0; index < values.size(); ++index) memory.write32(add(address, index * 4ULL), values[index]);
    memory.write32(add(address, values.size() * 4ULL), 0);
}
std::string encode(std::span<const std::uint32_t> values) {
    std::string output;
    for (const auto value : values) {
        if (value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) throw SupportError{92};
        if (value < 0x80) output += static_cast<char>(value);
        else if (value < 0x800) { output += static_cast<char>(0xc0 | (value >> 6)); output += static_cast<char>(0x80 | (value & 63)); }
        else if (value < 0x10000) { output += static_cast<char>(0xe0 | (value >> 12)); output += static_cast<char>(0x80 | ((value >> 6) & 63)); output += static_cast<char>(0x80 | (value & 63)); }
        else { output += static_cast<char>(0xf0 | (value >> 18)); output += static_cast<char>(0x80 | ((value >> 12) & 63)); output += static_cast<char>(0x80 | ((value >> 6) & 63)); output += static_cast<char>(0x80 | (value & 63)); }
    }
    return output;
}
std::vector<std::uint32_t> decode(std::string_view input) {
    std::vector<std::uint32_t> result;
    for (std::size_t index = 0; index < input.size();) {
        auto value = static_cast<std::uint8_t>(input[index++]);
        std::uint32_t scalar = value; unsigned continuation = 0; std::uint32_t minimum = 0;
        if (value >= 0xc2 && value <= 0xdf) { scalar = value & 31; continuation = 1; minimum = 0x80; }
        else if (value >= 0xe0 && value <= 0xef) { scalar = value & 15; continuation = 2; minimum = 0x800; }
        else if (value >= 0xf0 && value <= 0xf4) { scalar = value & 7; continuation = 3; minimum = 0x10000; }
        else if (value >= 0x80) throw SupportError{92};
        for (unsigned at = 0; at < continuation; ++at) {
            if (index == input.size()) throw SupportError{92};
            value = static_cast<std::uint8_t>(input[index++]);
            if ((value & 0xc0) != 0x80) throw SupportError{92};
            scalar = (scalar << 6) | (value & 63);
        }
        if (scalar < minimum || scalar > 0x10ffff || (scalar >= 0xd800 && scalar <= 0xdfff)) throw SupportError{92};
        result.push_back(scalar);
    }
    return result;
}
std::string error_text(std::int32_t value) {
    static constexpr const char* errors[]{
        "Undefined error: 0",
        "Operation not permitted",
        "No such file or directory",
        "No such process",
        "Interrupted system call",
        "Input/output error",
        "Device not configured",
        "Argument list too long",
        "Exec format error",
        "Bad file descriptor",
        "No child processes",
        "Resource deadlock avoided",
        "Cannot allocate memory",
        "Permission denied",
        "Bad address",
        "Block device required",
        "Resource busy",
        "File exists",
        "Cross-device link",
        "Operation not supported by device",
        "Not a directory",
        "Is a directory",
        "Invalid argument",
        "Too many open files in system",
        "Too many open files",
        "Inappropriate ioctl for device",
        "Text file busy",
        "File too large",
        "No space left on device",
        "Illegal seek",
        "Read-only file system",
        "Too many links",
        "Broken pipe",
        "Numerical argument out of domain",
        "Result too large",
        "Resource temporarily unavailable",
        "Operation now in progress",
        "Operation already in progress",
        "Socket operation on non-socket",
        "Destination address required",
        "Message too long",
        "Protocol wrong type for socket",
        "Protocol not available",
        "Protocol not supported",
        "Socket type not supported",
        "Operation not supported",
        "Protocol family not supported",
        "Address family not supported by protocol family",
        "Address already in use",
        "Can't assign requested address",
        "Network is down",
        "Network is unreachable",
        "Network dropped connection on reset",
        "Software caused connection abort",
        "Connection reset by peer",
        "No buffer space available",
        "Socket is already connected",
        "Socket is not connected",
        "Can't send after socket shutdown",
        "Too many references: can't splice",
        "Operation timed out",
        "Connection refused",
        "Too many levels of symbolic links",
        "File name too long",
        "Host is down",
        "No route to host",
        "Directory not empty",
        "Too many processes",
        "Too many users",
        "Disc quota exceeded",
        "Stale NFS file handle",
        "Too many levels of remote in path",
        "RPC struct is bad",
        "RPC version wrong",
        "RPC prog. not avail",
        "Program version wrong",
        "Bad procedure for program",
        "No locks available",
        "Function not implemented",
        "Inappropriate file type or format",
        "Authentication error",
        "Need authenticator",
        "Device power is off",
        "Device error",
        "Value too large to be stored in data type",
        "Bad executable (or shared library)",
        "Bad CPU type in executable",
        "Shared library version mismatch",
        "Malformed Mach-o file",
        "Operation canceled",
        "Identifier removed",
        "No message of desired type",
        "Illegal byte sequence",
        "Attribute not found",
        "Bad message",
        "EMULTIHOP (Reserved)",
        "No message available on STREAM",
        "ENOLINK (Reserved)",
        "No STREAM resources",
        "Not a STREAM",
        "Protocol error",
        "STREAM ioctl timeout",
        "Operation not supported on socket",
        "Policy not found",
        "State not recoverable",
        "Previous owner died",
        "Interface output queue is full",
        "Capabilities insufficient",
    };
    static_assert(std::size(errors) == libsystem::darwin::error_count);
    if (value >= 0 && value < libsystem::darwin::error_count) return errors[static_cast<std::size_t>(value)];
    return "Unknown error: " + std::to_string(value);
}
std::int64_t floor_div(std::int64_t number, std::int64_t divisor) {
    auto value = number / divisor;
    if (number % divisor < 0) --value;
    return value;
}
std::int64_t year_days(std::int64_t year) {
    --year;
    return year * 365 + floor_div(year, 4) - floor_div(year, 100) + floor_div(year, 400) - 719162;
}
bool leap(std::int64_t year) { return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0); }
constexpr std::array<int, 12> month_days{0,31,59,90,120,151,181,212,243,273,304,334};
std::pair<std::int64_t, int> iso_week(const std::tm& calendar) {
    const auto weeks = [](std::int64_t year) {
        const auto january_first = (year_days(year) + 4) % 7;
        const auto weekday = january_first < 0 ? january_first + 7 : january_first;
        return weekday == 4 || (weekday == 3 && leap(year)) ? 53 : 52;
    };
    auto year = static_cast<std::int64_t>(calendar.tm_year) + 1900;
    const auto weekday = calendar.tm_wday == 0 ? 7 : calendar.tm_wday;
    auto week = (calendar.tm_yday + 11 - weekday) / 7;
    if (!week) { --year; week = weeks(year); }
    else if (week > weeks(year)) { ++year; week = 1; }
    return {year, week};
}
std::string decimal(std::int64_t value, std::size_t width) {
    auto result = std::to_string(value);
    const std::size_t sign = value < 0 ? 1 : 0;
    if (result.size() - sign < width) result.insert(sign, width - (result.size() - sign), '0');
    return result;
}
std::int64_t civil_seconds(const std::tm& value) {
    auto year = static_cast<std::int64_t>(value.tm_year) + 1900;
    const auto delta = floor_div(value.tm_mon, 12);
    year += delta;
    const auto month = static_cast<int>(value.tm_mon - delta * 12);
    const auto days = year_days(year) + month_days[month] + (month > 1 && leap(year)) + value.tm_mday - 1;
    return days * 86400 + static_cast<std::int64_t>(value.tm_hour) * 3600 +
        static_cast<std::int64_t>(value.tm_min) * 60 + value.tm_sec;
}
std::tm utc_tm(std::int64_t seconds) {
    const auto day = floor_div(seconds, 86400);
    std::int64_t low = static_cast<std::int64_t>(INT32_MIN) + 1900;
    std::int64_t high = static_cast<std::int64_t>(INT32_MAX) + 1901;
    if (day < year_days(low) || day >= year_days(high)) throw SupportError{eoverflow};
    while (high - low > 1) {
        const auto middle = low + (high - low) / 2;
        if (year_days(middle) <= day) low = middle; else high = middle;
    }
    const auto yday = static_cast<int>(day - year_days(low));
    int month = 11;
    while (month > 0 && yday < month_days[month] + (month > 1 && leap(low))) --month;
    const auto daytime = seconds - day * 86400;
    std::tm result{};
    result.tm_year = static_cast<int>(low - 1900); result.tm_mon = month;
    result.tm_mday = yday - month_days[month] - (month > 1 && leap(low)) + 1;
    result.tm_yday = yday; result.tm_wday = static_cast<int>((day + 4) % 7);
    if (result.tm_wday < 0) result.tm_wday += 7;
    result.tm_hour = static_cast<int>(daytime / 3600); result.tm_min = static_cast<int>((daytime / 60) % 60);
    result.tm_sec = static_cast<int>(daytime % 60);
    return result;
}
std::tm read_tm(const transmute::GuestMemory& memory, std::uint64_t address) {
    validate(memory, address, 56, false);
    const auto integer = [&](unsigned offset) { return std::bit_cast<std::int32_t>(memory.read32(address + offset)); };
    std::tm value{};
    value.tm_sec = integer(0); value.tm_min = integer(4); value.tm_hour = integer(8);
    value.tm_mday = integer(12); value.tm_mon = integer(16); value.tm_year = integer(20);
    value.tm_wday = integer(24); value.tm_yday = integer(28); value.tm_isdst = integer(32);
    return value;
}
void write_tm(transmute::GuestMemory& memory, std::uint64_t address, const std::tm& value,
              std::int64_t offset, std::uint64_t zone) {
    validate(memory, address, 56, true);
    const std::array fields{value.tm_sec,value.tm_min,value.tm_hour,value.tm_mday,value.tm_mon,
        value.tm_year,value.tm_wday,value.tm_yday,value.tm_isdst};
    for (std::size_t index = 0; index < fields.size(); ++index) memory.write32(address + index * 4, static_cast<std::uint32_t>(fields[index]));
    memory.write32(address + 36, 0); memory.write64(address + 40, std::bit_cast<std::uint64_t>(offset));
    memory.write64(address + 48, zone);
}

// Use the same host IANA database as NSTimeZone. Keep all zone selection
// local to a guest, including an explicit TZ and its changes at runtime.
namespace zones {
using namespace std::chrono;

struct Selection {
    const time_zone* rules{};
    bool native{};
    std::array<std::uint64_t, 2> names{};
};

const time_zone* named(std::string_view name) {
    if (name.starts_with(':')) name.remove_prefix(1);
    constexpr std::string_view root = "/usr/share/zoneinfo/";
    if (name.starts_with(root)) name.remove_prefix(root.size());
    // Only look up database identifiers, never open a guest-supplied path.
    if (name.empty() || name.front() == '/' || name.find("..") != name.npos) return nullptr;
    try { return locate_zone(name); }
    catch (const std::runtime_error&) { return nullptr; }
}

template<class Instant>
auto info(const time_zone& zone, Instant instant) {
    // Bound the conversion to the calendar's representable year range before
    // a backend converts seconds to milliseconds or probes nearby transitions.
    constexpr auto begin_day = sys_days{year::min() / January / 1}.time_since_epoch();
    constexpr auto end_day = sys_days{year::max() / December / 31}.time_since_epoch() + days{1};
    if (instant.time_since_epoch() < begin_day || instant.time_since_epoch() >= end_day)
        throw SupportError{eoverflow};
    try { return zone.get_info(instant); }
    catch (const std::runtime_error&) { throw SupportError{eoverflow}; }
}

bool summer(const sys_info& rule) { return rule.save != minutes::zero(); }

std::string abbreviation(const time_zone& zone, const sys_info& rule) {
#ifdef _WIN32
    // MSVC gets localized short display names from ICU. For the North
    // American pairs also exposed by Foundation these can be e.g. GMT-8
    // instead of the abbreviations expected by the C locale. Use only a
    // matching database interval, including its actual offset and DST flag.
    struct Pair { std::string_view id; int standard; const char* winter; const char* summer; };
    static constexpr Pair pairs[]{
        {"America/New_York", -5, "EST", "EDT"}, {"America/Chicago", -6, "CST", "CDT"},
        {"America/Denver", -7, "MST", "MDT"}, {"America/Los_Angeles", -8, "PST", "PDT"},
        {"America/Anchorage", -9, "AKST", "AKDT"}, {"America/Toronto", -5, "EST", "EDT"},
        {"America/Vancouver", -8, "PST", "PDT"}};
    for (const auto& pair : pairs)
        if (zone.name() == pair.id && rule.offset == hours{pair.standard + int(summer(rule))})
            return summer(rule) ? pair.summer : pair.winter;
#else
    static_cast<void>(zone);
#endif
    return rule.abbrev;
}

// Find a neighboring season rather than assuming a one-hour DST change.
// Ignore long-past or distant changes to a zone's civil time.
std::optional<sys_info> alternate(const time_zone& zone, const sys_info& current, sys_seconds at) {
    if (current.end <= at + days{370}) {
        const auto next = info(zone, current.end);
        if (summer(next) != summer(current)) return next;
    }
    if (current.begin > at - days{370}) {
        const auto previous = info(zone, current.begin - seconds{1});
        if (summer(previous) != summer(current)) return previous;
    }
    return std::nullopt;
}

std::int64_t to_epoch(const time_zone& zone, const std::tm& value) {
    const auto wall = seconds{civil_seconds(value)};
    const auto local = info(zone, local_seconds{wall});
    auto offset = local.first.offset;
    // During a fold an explicit tm_isdst selects the matching occurrence.
    // In a gap the pre-transition offset normalizes forward, preserving
    // minutes and seconds. A caller can explicitly request the other side.
    if (value.tm_isdst >= 0 && summer(local.first) != (value.tm_isdst > 0)) {
        if (local.result != local_info::unique) {
            if (summer(local.second) == (value.tm_isdst > 0)) offset = local.second.offset;
        } else if (const auto other = alternate(zone, local.first, sys_seconds{wall - offset})) {
            offset = other->offset;
        }
    }
    return (wall - offset).count();
}
} // namespace zones

struct State {
    ProcessContext& context;
    std::mutex mutex;
    std::map<std::pair<std::uint64_t, bool>, std::uint64_t> error_buffers;
    std::map<std::uint64_t, std::uint64_t> tm_buffers;
    std::uint64_t utc_name{}, names{}, timezone{}, daylight{}, tz_key{};
    std::map<std::string, std::uint64_t> zone_labels;
    std::optional<std::string> last_tz;
    zones::Selection selected;
    explicit State(ProcessContext& value) : context(value) {
        utc_name = string("UTC"); tz_key = string("TZ");
        names = context.allocate_guest(16); timezone = context.allocate_guest(8); daylight = context.allocate_guest(4);
        zone_labels.emplace("UTC", utc_name);
    }
    std::uint64_t string(std::string_view value) {
        const auto address = context.allocate_guest(value.size() + 1);
        put_text(context.calling_engine(), address, value);
        return address;
    }
    std::uint64_t call(std::string_view symbol, std::span<const std::uint64_t> arguments) {
        const auto exported = context.resolve(system_library, symbol);
        if (!exported) throw std::runtime_error("Darwin support requires service " + std::string(symbol));
        return context.calling_engine().invoke_callback(exported->address, arguments);
    }
    // Intern labels for the guest lifetime: a struct tm copied earlier can
    // still reference its abbreviation after tzset or a change of season.
    std::uint64_t label(const std::string& value) {
        auto& address = zone_labels[value];
        if (!address) address = string(value);
        return address;
    }
    zones::Selection zone(bool force = false) {
        // getenv may run guest code. Never enter it under the state mutex.
        const std::array arguments{tz_key};
        const auto address = call("_getenv", arguments);
        std::optional<std::string> requested;
        if (address) {
            bool complete{};
            requested = prefix(context.calling_engine(), address, 256, &complete);
            if (!complete) requested->clear();
        }
        std::lock_guard lock(mutex);
        if (!force && selected.names[0] && requested == last_tz) return selected;
        zones::Selection next;
        std::array<std::string, 2> labels{"GMT", "GMT"};
        std::int64_t west = 0;
        bool seasonal = false;
        if (!requested) {
            try { next.rules = std::chrono::current_zone(); }
            catch (const std::runtime_error&) { next.native = true; }
        } else if (*requested == "UTC" || *requested == "UTC0" || *requested == "Etc/UTC") {
            labels.fill("UTC");
        } else if (*requested != "GMT" && *requested != "GMT0") {
            // Darwin falls back to GMT for empty or unrecognized settings.
            next.rules = zones::named(*requested);
        }
        if (next.rules) {
            const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
            const auto current = zones::info(*next.rules, now);
            const auto other = zones::alternate(*next.rules, current, now);
            labels.fill(zones::abbreviation(*next.rules, current));
            const bool dst = zones::summer(current);
            if (other) labels[dst ? 0 : 1] = zones::abbreviation(*next.rules, *other);
            seasonal = dst || other.has_value();
            west = -(dst && other ? other->offset : current.offset).count();
        } else if (next.native) {
            // Unset TZ on a host without a discoverable IANA default.
            const auto now = std::time(nullptr);
            std::tm local{};
#ifdef _WIN32
            long offset{}; int summer{};
            if (localtime_s(&local, &now) || _get_timezone(&offset) || _get_daylight(&summer)) throw SupportError{einval};
            west = offset;
            seasonal = summer != 0;
            for (int index = 0; index != 2; ++index) {
                std::array<char, 256> buffer{}; std::size_t needed{};
                if (_get_tzname(&needed, buffer.data(), buffer.size(), index)) throw SupportError{einval};
                labels[static_cast<std::size_t>(index)] = buffer.data();
            }
#else
            if (!localtime_r(&now, &local)) throw SupportError{eoverflow};
            west = ::timezone;
            seasonal = ::daylight != 0;
            labels = {::tzname[0], ::tzname[1]};
#endif
        }
        for (std::size_t index = 0; index < labels.size(); ++index) {
            next.names[index] = label(labels[index]);
            context.calling_engine().write64(names + index * 8, next.names[index]);
        }
        context.calling_engine().write64(timezone, static_cast<std::uint64_t>(west));
        context.calling_engine().write32(daylight, seasonal ? 1 : 0);
        last_tz = std::move(requested);
        selected = next;
        return next;
    }
    std::uint64_t error_buffer(bool signal, std::string_view value) {
        std::uint64_t address;
        { std::lock_guard lock(mutex);
            auto& slot = error_buffers[{context.current_thread()->identity, signal}];
            if (!slot) slot = context.allocate_guest(256);
            address = slot;
        }
        put_text(context.calling_engine(), address, value);
        return address;
    }
    std::uint64_t tm_buffer() {
        std::lock_guard lock(mutex);
        auto& slot = tm_buffers[context.current_thread()->identity];
        if (!slot) slot = context.allocate_guest(56);
        return slot;
    }
    void write_local(transmute::GuestMemory& memory, std::uint64_t destination, std::int64_t seconds,
                     const zones::Selection& choice) {
        std::tm value;
        std::int64_t offset = 0;
        auto name = choice.names[0];
        if (choice.rules) {
            const auto rule = zones::info(*choice.rules, std::chrono::sys_seconds{std::chrono::seconds{seconds}});
            offset = rule.offset.count();
            value = utc_tm(seconds + offset);
            value.tm_isdst = zones::summer(rule) ? 1 : 0;
            const auto abbreviation = zones::abbreviation(*choice.rules, rule);
            std::lock_guard lock(mutex);
            name = label(abbreviation);
            const auto index = static_cast<std::size_t>(value.tm_isdst);
            if (selected.rules == choice.rules && selected.names[index] != name) {
                selected.names[index] = name;
                memory.write64(names + index * 8, name);
            }
        } else if (choice.native) {
            const auto host = static_cast<std::time_t>(seconds);
#ifdef _WIN32
            if (localtime_s(&value, &host)) throw SupportError{eoverflow};
#else
            if (!localtime_r(&host, &value)) throw SupportError{eoverflow};
#endif
            offset = civil_seconds(value) - seconds;
            name = choice.names[value.tm_isdst > 0 ? 1 : 0];
        } else value = utc_tm(seconds);
        write_tm(memory, destination, value, offset, name);
    }
    std::uint64_t convert_time(transmute::GuestMemory& memory, std::uint64_t source, std::uint64_t destination, bool local) {
        const auto seconds = std::bit_cast<std::int64_t>(memory.read64(source));
        if (local) write_local(memory, destination, seconds, zone());
        else write_tm(memory, destination, utc_tm(seconds), 0, utc_name);
        return destination;
    }
    std::uint64_t make_time(transmute::GuestMemory& memory, std::uint64_t address, bool universal) {
        auto value = read_tm(memory, address);
        const auto choice = universal ? zones::Selection{} : zone();
        std::int64_t result;
        if (choice.rules) result = zones::to_epoch(*choice.rules, value);
        else if (choice.native) {
            errno = 0;
            const auto host = std::mktime(&value);
            if (host == static_cast<std::time_t>(-1) && errno) throw SupportError{eoverflow};
            result = static_cast<std::int64_t>(host);
        } else result = civil_seconds(value);
        if (universal) write_tm(memory, address, utc_tm(result), 0, utc_name);
        else write_local(memory, address, result, choice);
        return std::bit_cast<std::uint64_t>(result);
    }
};
using Operation = std::function<std::uint64_t(transmute::CpuState&, transmute::GuestMemory&)>;
void install(const std::shared_ptr<State>& owner, std::string symbol, Operation operation, std::uint64_t failure = UINT64_MAX) {
    static_cast<void>(owner->context.install_function(std::move(symbol), [owner, operation = std::move(operation), failure](auto& state, auto& memory) {
        try { state.x[0] = operation(state, memory); }
        catch (const SupportError& error) { owner->context.set_errno(error.value); state.x[0] = failure; }
        catch (const std::bad_alloc&) { owner->context.set_errno(12); state.x[0] = failure; }
    }));
}
// Darwin LP64 uses Austin Appleby's public-domain MurmurHash64A. Read
// little-endian guest words directly and never read past a partial word.
std::uint64_t simple_hash(const transmute::GuestMemory& memory, std::uint64_t data,
                          std::uint64_t size, std::uint64_t seed) {
    constexpr std::uint64_t factor = 0xc6a4a7935bd1e995ULL;
    constexpr auto mix = [](std::uint64_t word) { return word ^ (word >> 47); };
    validate(memory, data, size, false);
    auto hash = seed ^ (size * factor);
    for (; size >= 8; data += 8, size -= 8) {
        const auto block = mix(memory.read64(data) * factor) * factor;
        hash = (hash ^ block) * factor;
    }
    if (size) {
        for (unsigned i = 0; i < size; ++i)
            hash ^= static_cast<std::uint64_t>(memory.read8(data + i)) << (8 * i);
        hash *= factor;
    }
    return mix(mix(hash) * factor);
}

void install_os_support(const std::shared_ptr<State>& state) {
    for (const bool string : {false, true}) for (const bool seeded : {false, true}) {
        std::string symbol = "_os_simple_hash";
        if (string) symbol += "_string";
        if (seeded) symbol += "_with_seed";
        install(state, std::move(symbol), [string, seeded](auto& s, auto& m) {
            const auto length = string ? text(m, s.x[0]).size() : s.x[1];
            return simple_hash(m, s.x[0], length, seeded ? s.x[string ? 1 : 2] : 0);
        }, 0);
    }
    // The slot is an exported guest variable. Load it at each call because a
    // constructor or a previous callback can replace it without using a setter.
    auto& context = state->context;
    const auto slot = context.allocate_guest(8);
    context.calling_engine().write64(slot, 0);
    context.install_export(std::string(system_library), "__os_crash_callback", {slot, ExportKind::data});
    install(state, "__os_crash", [state, slot](auto& s, auto& m) {
        if (const auto callback = m.read64(slot)) {
            const std::array<std::uint64_t, 1> args{s.x[0]};
            static_cast<void>(state->context.calling_engine().invoke_callback(callback, args));
        }
        // The public macro issues the trap after this function returns.
        return std::uint64_t{0};
    });
}

std::uint64_t cpu_nanoseconds(bool thread) {
    const auto value = thread ? host::time::thread_cpu_ns() : host::time::process_cpu_ns();
    if (!value) throw SupportError{libsystem::darwin_errno(value.error())};
    return *value;
}
std::uint64_t uptime_nanoseconds(bool continuous) {
    return continuous ? host::time::continuous_ns() : host::time::monotonic_ns();
}
// Darwin's realtime, monotonic and process CPU clocks convert timeval
// samples to nanoseconds. The other clocks use the guest Mach timebase
// (1/1). A host can account for CPU use in coarser steps than either unit.
std::uint64_t clock_resolution(std::uint64_t clock) {
    switch (clock) {
    case 0: case 6: case 12: return 1000;
    case 4: case 5: case 8: case 9: case 16: return 1;
    default: throw SupportError{einval};
    }
}
std::uint64_t nanoseconds(std::uint64_t clock) {
    std::uint64_t value;
    switch (clock) {
    case 0: value = static_cast<std::uint64_t>(host::time::realtime_ns()); break;
    case 4: case 5: case 6: value = uptime_nanoseconds(true); break;
    case 8: case 9: value = uptime_nanoseconds(false); break;
    case 12: case 16: value = cpu_nanoseconds(clock == 16); break;
    default: throw SupportError{einval};
    }
    return clock_resolution(clock) == 1 ? value : value - value % 1000;
}

// Only the guest entry address is stable. A callback can change memory,
// re-enter the sorter or unregister itself while it runs.
template<class Engine>
auto sort_callback(Engine& engine, std::uint64_t address) {
    if constexpr (requires { engine.repeated_callback(address); }) return engine.repeated_callback(address);
    else return [&engine, address](std::span<const std::uint64_t> args) { return engine.invoke_callback(address, args); };
}

// Keep records at their guest addresses for every qsort/psort comparison. Only
// indices move until the last callback returns. The caller has validated
// count * width against transfer_limit, so every index fits in 32 bits.
template<class Compare>
bool sort_by_index(transmute::GuestMemory& memory, std::uint64_t base, std::size_t count,
                   std::size_t width, const Compare& compare) {
    constexpr std::size_t budget = 128U * 1024 * 1024;
    const auto slots = count + count / 2;
    if (count < 32 || width > budget || slots > (budget - width) / sizeof(std::uint32_t)) return false;
    std::vector<std::uint32_t> indices;
    std::vector<std::uint8_t> saved;
    // Fall back only before any callbacks. Never retry a guest comparator
    // which itself failed or which may have side effects.
    try { indices.resize(slots); saved.resize(width); }
    catch (const std::bad_alloc&) { return false; }
    auto* const order = indices.data();
    auto* const left = order + count;
    for (std::size_t i = 0; i < count; ++i) order[i] = static_cast<std::uint32_t>(i);
    const auto merge = [&](const auto& self, std::size_t begin, std::size_t end) -> void {
        if (end - begin < 2) return;
        if (end - begin == 2) {
            if (compare(order[begin], order[begin + 1]) > 0) std::swap(order[begin], order[begin + 1]);
            return;
        }
        const auto middle = begin + (end - begin) / 2;
        self(self, begin, middle);
        self(self, middle, end);
        if (compare(order[middle - 1], order[middle]) <= 0) return;
        // Copy the shorter (left) half. As long as any of it remains,
        // the destination is strictly before the next unread right item.
        const auto length = middle - begin;
        std::copy_n(order + begin, length, left);
        std::size_t i = 0, right = middle;
        for (auto dest = begin; i < length; ++dest) {
            if (right < end && compare(order[right], left[i]) < 0) order[dest] = order[right++];
            else order[dest] = left[i++];
        }
    };
    merge(merge, 0, count);
    // Apply each permutation cycle once, marking completed slots in place.
    const auto address = [=](std::size_t index) { return base + index * width; };
    for (std::size_t start = 0; start < count; ++start) {
        if (order[start] == start) continue;
        memory.read_bytes(address(start), saved);
        auto dest = start;
        while (order[dest] != start) {
            const auto source = order[dest];
            memory.copy_bytes(address(dest), address(source), width);
            order[dest] = static_cast<std::uint32_t>(dest);
            dest = source;
        }
        memory.write_bytes(address(dest), saved);
        order[dest] = static_cast<std::uint32_t>(dest);
    }
    return true;
}

// Clang's platform checks take four uint32_t arguments per platform. The
// compiler runtime converts the version to dyld's 16.8.8 representation.
bool platform_version_at_least(const transmute::CpuState& s, std::size_t base) {
    if (static_cast<std::uint32_t>(s.x[base]) != 1) return false; // PLATFORM_MACOS
    const auto major = static_cast<std::uint32_t>(s.x[base + 1]) & 0xffffU;
    const auto minor = static_cast<std::uint32_t>(s.x[base + 2]) & 0xffU;
    const auto patch = static_cast<std::uint32_t>(s.x[base + 3]) & 0xffU;
    return (major << 16 | minor << 8 | patch) <= macos_packed_version;
}
} // namespace

void install_darwin_support(ProcessContext& context) {
    auto state = std::make_shared<State>(context);
    const auto missing = [&](std::string symbol, Operation operation, std::uint64_t failure = UINT64_MAX) {
        if (!context.resolve(system_library, symbol)) install(state, std::move(symbol), std::move(operation), failure);
    };
    // Darwin ARM64 passes the full frame size in X9. Check mappings down from SP,
    // stopping at the first fault without touching memory or moving the stack.
    static_cast<void>(context.install_function("___chkstk_darwin", [&context](auto& s, auto& memory) {
        const auto fault = [&](std::uint64_t address, bool mapped) {
            const FaultSignal signal{mapped ? 10 : 11, 1, address, mapped ? 0x9200000fu : 0x92000007u, 1};
            if (const auto& deliver = fault_signal_delivery(); deliver && deliver(s, memory, signal)) return;
            terminate_by_signal(signal.signal, "Darwin stack probe exceeds checked stack bounds");
        };
        // A normal stack overflow faults one word into its guard, even when
        // the adjacent address belongs to a different guest allocation.
        const auto [low, high] = context.calling_engine().stack_bounds();
        if (s.sp > low && s.sp <= high && s.x[9] > s.sp - low)
            return fault(low >= 8 ? low - 8 : 0, false);
        auto cursor = s.sp, remaining = s.x[9];
        while (remaining) {
            if (!cursor) return fault(0, false);
            const auto address = cursor - 1;
            const auto region = memory.query_region(address);
            if (!region || !region->readable || !region->writable ||
                address < region->base || address - region->base >= region->size)
                return fault(address, region && region->mapped);
            const auto span = std::min(remaining, cursor - region->base);
            cursor -= span;
            remaining -= span;
        }
    }));
    for (const auto* name : {"_thread_chkstk_darwin", "____chkstk_darwin"})
        context.install_export(std::string(system_library), name, *context.resolve(system_library, "___chkstk_darwin"));
    // libm (double, float and long double): install_darwin_numeric (numeric_math.cpp).
    install(state, "___isPlatformVersionAtLeast", [](auto& s, auto&) {
        return static_cast<std::uint64_t>(platform_version_at_least(s, 0));
    });
    install(state, "___isPlatformOrVariantPlatformVersionAtLeast", [](auto& s, auto&) {
        return static_cast<std::uint64_t>(platform_version_at_least(s, 0) || platform_version_at_least(s, 4));
    });
    for (const auto move : {false, true}) install(state, move ? "___memmove_chk" : "___memcpy_chk", [move](auto& s, auto& m) {
        if (s.x[2] > s.x[3]) throw std::runtime_error("Darwin fortified memory copy exceeds destination bound");
        m.copy_bytes(s.x[0], s.x[1], s.x[2], move); return s.x[0];
    });
    install(state, "___strcpy_chk", [](auto& s, auto& m) { const auto value = text(m, s.x[1]); if (value.size() >= s.x[2]) throw std::runtime_error("Darwin fortified strcpy exceeds destination bound"); put_text(m, s.x[0], value); return s.x[0]; });
    missing("___memset_chk", [](auto& s, auto& m) {
        if (s.x[2] > s.x[3]) fortified("memset");
        if (s.x[2] > transfer_limit) throw SupportError{einval};
        validate(m, s.x[0], s.x[2], true); m.fill_bytes(s.x[0], static_cast<std::uint8_t>(s.x[1]), s.x[2]); return s.x[0];
    });
    missing("___strncpy_chk", [](auto& s, auto& m) {
        if (s.x[2] > s.x[3]) fortified("strncpy");
        if (s.x[2] > transfer_limit) throw SupportError{einval};
        const auto value = prefix(m, s.x[1], s.x[2]);
        validate(m, s.x[0], s.x[2], true);
        m.write_bytes(s.x[0], {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        m.fill_bytes(add(s.x[0], value.size()), 0, s.x[2] - value.size()); return s.x[0];
    });
    for (const auto bounded : {false, true}) missing(bounded ? "___strncat_chk" : "___strcat_chk", [bounded](auto& s, auto& m) {
        const auto bound = s.x[bounded ? 3 : 2]; bool ended{};
        const auto destination = prefix(m, s.x[0], bound, &ended);
        if (!ended) fortified(bounded ? "strncat" : "strcat");
        const auto source = bounded ? prefix(m, s.x[1], s.x[2]) : text(m, s.x[1]);
        const auto length = add(destination.size(), source.size());
        if (length >= bound) fortified(bounded ? "strncat" : "strcat");
        validate(m, s.x[0], length + 1, true); put_text(m, s.x[0], destination + source); return s.x[0];
    });
    for (const auto concatenate : {false, true}) missing(concatenate ? "___strlcat_chk" : "___strlcpy_chk", [concatenate](auto& s, auto& m) {
        const auto capacity = s.x[2];
        if (capacity > s.x[3]) fortified(concatenate ? "strlcat" : "strlcpy");
        const auto source = text(m, s.x[1]);
        if (!capacity) return static_cast<std::uint64_t>(source.size());
        bool ended{};
        const auto destination = concatenate ? prefix(m, s.x[0], capacity, &ended) : std::string{};
        if (concatenate && !ended) return add(capacity, source.size());
        const auto count = std::min<std::uint64_t>(source.size(), capacity - destination.size() - 1);
        validate(m, s.x[0], destination.size() + count + 1, true);
        put_text(m, s.x[0], destination + source.substr(0, static_cast<std::size_t>(count)));
        return add(destination.size(), source.size());
    });
    missing("_strncat", [](auto& s, auto& m) {
        const auto destination = text(m, s.x[0]), source = prefix(m, s.x[1], s.x[2]);
        validate(m, s.x[0], add(add(destination.size(), source.size()), 1), true);
        put_text(m, s.x[0], destination + source); return s.x[0];
    });
    for (const auto span : {false, true}) missing(span ? "_strspn" : "_strpbrk", [span](auto& s, auto& m) {
        std::array<bool, 256> characters{};
        for (const auto character : text(m, s.x[1])) characters[static_cast<unsigned char>(character)] = true;
        for (std::uint64_t at = 0; at < string_limit; ++at) {
            const auto value = m.read8(add(s.x[0], at));
            if (span ? (!value || !characters[value]) : !value) return span ? at : std::uint64_t{0};
            if (!span && characters[value]) return add(s.x[0], at);
        }
        throw std::runtime_error("Darwin string search exceeds 1 MiB");
    }, 0);
    for (const auto bounded : {false, true}) for (const auto localized : {false, true})
        missing(std::string(bounded ? "_strncasecmp" : "_strcasecmp") + (localized ? "_l" : ""), [state, bounded, localized](auto& s, auto& m) {
            if (localized) {
                const std::array<std::uint64_t, 2> arguments{0, s.x[bounded ? 3 : 2]};
                if (state->call("_tolower_l", arguments) != 0) throw SupportError{einval};
            }
            const auto maximum = bounded ? std::min(s.x[2], string_limit) : string_limit;
            const auto lower = [](std::uint8_t value) { return static_cast<std::uint8_t>(value >= 'A' && value <= 'Z' ? value + 32 : value); };
            for (std::uint64_t at = 0; at < maximum; ++at) {
                const auto left = lower(m.read8(add(s.x[0], at))), right = lower(m.read8(add(s.x[1], at)));
                if (left != right) return static_cast<std::uint64_t>(static_cast<std::int64_t>(left) - right);
                if (!left) return std::uint64_t{0};
            }
            if (!bounded || s.x[2] > string_limit) throw std::runtime_error("Darwin case comparison exceeds 1 MiB");
            return std::uint64_t{0};
        });
    missing("_bsearch", [state](auto& s, auto& m) {
        const auto key = s.x[0], base = s.x[1], count = s.x[2], width = s.x[3], comparator = s.x[4];
        if (!count) return std::uint64_t{0};
        if (!width || count > transfer_limit / width) throw SupportError{einval};
        validate(m, base, count * width, false);
        std::uint64_t low{}, high = count;
        while (low < high) {
            const auto middle = low + (high - low) / 2, address = add(base, middle * width);
            const std::array arguments{key, address};
            const auto result = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(state->context.calling_engine().invoke_callback(comparator, arguments)));
            if (!result) return address;
            if (result < 0) high = middle; else low = middle + 1;
        }
        return std::uint64_t{0};
    }, 0);
    install(state, "___sprintf_chk", [state](auto& s, auto&) {
        const std::array<std::uint64_t, 4> probe{0, 0, s.x[3], s.sp}; const auto count = state->call("_vsnprintf", probe);
        if (count == UINT32_MAX || count == UINT64_MAX) return count;
        if (count >= s.x[2]) throw std::runtime_error("Darwin fortified sprintf exceeds destination bound");
        const std::array arguments{s.x[0], s.x[2], s.x[3], s.sp}; return state->call("_vsnprintf", arguments);
    });
    install(state, "___snprintf_chk", [state](auto& s, auto&) {
        if (s.x[1] > s.x[3]) throw std::runtime_error("Darwin fortified snprintf exceeds destination bound");
        const std::array arguments{s.x[0], s.x[1], s.x[4], s.sp}; return state->call("_vsnprintf", arguments);
    });
    install(state, "___chk_fail", [](auto&, auto&) -> std::uint64_t { throw std::runtime_error("Darwin fortified operation failed"); });
    install(state, "_strcspn", [](auto& s, auto& m) { const auto source = text(m, s.x[0]), reject = text(m, s.x[1]); const auto at = source.find_first_of(reject); return static_cast<std::uint64_t>(at == std::string::npos ? source.size() : at); });
    for (const auto bounded : {false, true}) install(state, bounded ? "_wcsncmp" : "_wcscmp", [bounded](auto& s, auto& m) {
        const auto maximum = bounded ? std::min(s.x[2], string_limit) : string_limit;
        for (std::uint64_t at = 0; at < maximum; ++at) { const auto a = m.read32(add(s.x[0], at * 4)), b = m.read32(add(s.x[1], at * 4)); if (a != b) return static_cast<std::uint64_t>(static_cast<std::int64_t>((a > b) - (a < b))); if (!a) return std::uint64_t{0}; }
        if (!bounded || s.x[2] > string_limit) throw std::runtime_error("Darwin wide comparison exceeds limit");
        return std::uint64_t{0};
    });
    install(state, "_wcscpy", [](auto& s, auto& m) { const auto value = wide(m, s.x[1]); put_wide(m, s.x[0], value); return s.x[0]; });
    install(state, "_wcsncpy", [](auto& s, auto& m) { if (s.x[2] > string_limit) throw SupportError{einval}; bool ended = false; for (std::uint64_t at = 0; at < s.x[2]; ++at) { const auto value = ended ? 0 : m.read32(add(s.x[1], at * 4)); ended = !value; m.write32(add(s.x[0], at * 4), value); } return s.x[0]; });
    for (const auto reverse : {false, true}) install(state, reverse ? "_wcsrchr" : "_wcschr", [reverse](auto& s, auto& m) {
        std::uint64_t found = 0;
        for (std::uint64_t at = 0; at < string_limit; ++at) { const auto address = add(s.x[0], at * 4); const auto value = m.read32(address); if (value == static_cast<std::uint32_t>(s.x[1])) { found = address; if (!reverse) return found; } if (!value) return found; }
        throw std::runtime_error("Darwin wide search exceeds limit");
    }, 0);
    install(state, "_wcstok", [](auto& s, auto& m) {
        const auto delimiters = wide(m, s.x[1]);
        auto current = s.x[0] ? s.x[0] : m.read64(s.x[2]);
        if (!current) return std::uint64_t{0};
        const auto delimiter = [&](std::uint32_t value) { return std::find(delimiters.begin(), delimiters.end(), value) != delimiters.end(); };
        std::uint64_t inspected = 0;
        while (delimiter(m.read32(current))) { if (++inspected == string_limit) throw std::runtime_error("Darwin wide token exceeds limit"); current = add(current, 4); }
        if (!m.read32(current)) { m.write64(s.x[2], 0); return std::uint64_t{0}; }
        const auto result = current;
        while (const auto value = m.read32(current)) {
            if (delimiter(value)) { m.write32(current, 0); m.write64(s.x[2], add(current, 4)); return result; }
            if (++inspected == string_limit) throw std::runtime_error("Darwin wide token exceeds limit");
            current = add(current, 4);
        }
        m.write64(s.x[2], 0); return result;
    }, 0);
    for (const auto narrow : {false, true}) install(state, narrow ? "_wcstombs" : "_mbstowcs", [state, narrow](auto& s, auto& m) {
        const auto cell = state->context.allocate_guest(8);
        try { m.write64(cell, s.x[1]); const std::array<std::uint64_t, 4> arguments{s.x[0], cell, s.x[2], 0}; const auto result = state->call(narrow ? "_wcsrtombs" : "_mbsrtowcs", arguments); state->context.release_guest(cell); return result; }
        catch (...) { state->context.release_guest(cell); throw; }
    });
    install(state, "_memset_pattern16", [](auto& s, auto& m) { if (s.x[2] > transfer_limit) throw SupportError{einval}; std::array<std::uint8_t, 16> pattern{}; m.read_bytes(s.x[1], pattern); for (std::uint64_t at = 0; at < s.x[2]; at += 16) m.write_bytes(add(s.x[0], at), std::span(pattern).first(static_cast<std::size_t>(std::min<std::uint64_t>(16, s.x[2] - at)))); return s.x[0]; });
    // Both qsort and psort make a guest call per comparison.
    // Use the same bounded merge for both. The explicit heapsort API and
    // small or memory-constrained cases stay on the in-place heap path.
    enum class Comparator { plain, thunk, block };
    enum class SortApi { quick, parallel, heap };
    const auto sorter = [state](Comparator kind, SortApi api = SortApi::quick) {
        return [state, kind, api](auto& s, auto& m) {
            const auto base = s.x[0], count = s.x[1], width = s.x[2];
            const auto comparator = kind == Comparator::thunk ? s.x[4] : s.x[3];
            const auto result = api == SortApi::quick ? base : std::uint64_t{0};
            if (count < 2) return result;
            if (!width || count > transfer_limit / width) throw SupportError{einval};
            validate(m, base, count * width, true);
            if (kind == Comparator::block) validate(m, add(comparator, 16), 8, false);
            const auto function = kind == Comparator::block ? m.read64(comparator + 16) : comparator;
            const auto argument = kind == Comparator::thunk ? s.x[3] : comparator;
            const auto callback = sort_callback(state->context.calling_engine(), function);
            const auto compare = [&](std::uint64_t left, std::uint64_t right) {
                const auto a = base + left * width, b = base + right * width;
                const auto value = kind == Comparator::plain
                    ? callback(std::array{a, b})
                    : callback(std::array{argument, a, b});
                return std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(value));
            };
            if (api != SortApi::heap && sort_by_index(m, base, static_cast<std::size_t>(count), static_cast<std::size_t>(width), compare))
                return result;
            // A failed index allocation must not require another allocation
            // for swapping records, even when individual records are large.
            std::array<std::uint8_t, 1024> scratch{};
            const auto swap = [&](std::uint64_t first, std::uint64_t second) {
                if (first == second) return;
                for (std::uint64_t offset = 0; offset < width;) {
                    const auto size = std::min<std::uint64_t>(width - offset, scratch.size());
                    const auto saved = std::span(scratch).first(static_cast<std::size_t>(size));
                    const auto a = base + first * width + offset, b = base + second * width + offset;
                    m.read_bytes(a, saved);
                    m.copy_bytes(a, b, size);
                    m.write_bytes(b, saved);
                    offset += size;
                }
            };
            const auto sift = [&](std::uint64_t root, std::uint64_t end) {
                while (root < end / 2) {
                    auto child = root * 2 + 1;
                    if (child + 1 < end && compare(child, child + 1) < 0) ++child;
                    if (compare(root, child) >= 0) return;
                    swap(root, child); root = child;
                }
            };
            for (auto root = count / 2; root != 0;) sift(--root, count);
            for (auto end = count; end > 1;) { swap(0, --end); sift(0, end); }
            return result;
        };
    };
    install(state, "_qsort", sorter(Comparator::plain));
    install(state, "_qsort_r", sorter(Comparator::thunk));
    install(state, "_qsort_b", sorter(Comparator::block));
    missing("_psort", sorter(Comparator::plain, SortApi::parallel), 0);
    missing("_psort_r", sorter(Comparator::thunk, SortApi::parallel), 0);
    missing("_psort_b", sorter(Comparator::block, SortApi::parallel), 0);
    install(state, "_heapsort", sorter(Comparator::plain, SortApi::heap));
    install(state, "_heapsort_b", sorter(Comparator::block, SortApi::heap));
    {
        // Darwin returns the stable sys_errlist entry for known errors. Only
        // an unknown error needs the thread's writable formatting buffer.
        constexpr auto count = libsystem::darwin::error_count;
        std::vector<std::string> messages;
        std::size_t total = 0;
        for (std::int32_t value = 0; value < count; ++value) {
            messages.push_back(error_text(value));
            total += messages.back().size() + 1;
        }
        auto& memory = context.calling_engine();
        const auto texts = context.allocate_guest(total), list = context.allocate_guest(count * 8);
        std::uint64_t at = texts;
        for (std::int32_t value = 0; value < count; ++value) {
            put_text(memory, at, messages[static_cast<std::size_t>(value)]);
            memory.write64(list + static_cast<std::uint64_t>(value) * 8, at);
            at += messages[static_cast<std::size_t>(value)].size() + 1;
        }
        context.install_export(std::string(system_library), "_sys_errlist", {list, ExportKind::data});
        install(state, "_strerror_np", [state, list](auto& s, auto& m) {
            const auto code = static_cast<std::int32_t>(s.x[0]);
            if (code >= 0 && code < libsystem::darwin::error_count)
                return m.read64(list + static_cast<std::uint64_t>(code) * 8);
            // The additional libdarwin errors start at EBASE_NP (200).
            static constexpr std::array<std::string_view, 23> extra{
                "Missing entitlement", "Platform binary required", "Operation restricted by system integrity protection",
                "Untrusted process", "Operation restricted by quarantine", "Invalid user", "Invalid group",
                "Incorrect ownership", "Operation out of order", "Expected a bundle", "Invalid bundle",
                "Invalid path", "Invalid property list", "Unknown key", "Invalid value", "Unknown subsystem",
                "Not implemented", "Deprecated operation", "Operation removed", "Request dropped",
                "Request deferred", "Invalid command line", "Unknown subsystem error"
            };
            const auto index = static_cast<std::uint32_t>(code) - 200U;
            if (index < extra.size()) return state->error_buffer(false, extra[index]);
            return state->error_buffer(false, code < 0 ? "[return code instead of error]" : "[invalid]");
        }, 0);
        install(state, "_strerror", [state, list](auto& s, auto& m) {
            const auto code = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[0]));
            if (code >= 0 && code < libsystem::darwin::error_count)
                return m.read64(list + static_cast<std::uint64_t>(code) * 8);
            state->context.set_errno(einval);
            return state->error_buffer(false, error_text(code));
        }, 0);
    }
    install(state, "_strerror_r", [](auto& s, auto& m) {
        const auto code = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(s.x[0]));
        const bool known = code >= 0 && code < libsystem::darwin::error_count;
        const auto value = error_text(code);
        if (s.x[2] > 0) {
            const auto copy = std::min<std::size_t>(value.size(), static_cast<std::size_t>(s.x[2] - 1));
            if (copy) m.write_bytes(s.x[1], {reinterpret_cast<const std::uint8_t*>(value.data()), copy});
            m.write8(add(s.x[1], copy), 0);
        }
        if (!known) return std::uint64_t{einval};
        if (s.x[2] <= value.size()) return std::uint64_t{erange};
        return std::uint64_t{0};
    });
    install(state, "_perror", [state](auto& s, auto& m) {
        const auto error = m.read32(state->context.current_thread()->errno_address);
        std::string value = s.x[0] ? text(m, s.x[0]) : "";
        if (!value.empty()) value += ": ";
        value += error_text(std::bit_cast<std::int32_t>(error)) + '\n';

        // Darwin flushes stderr, then writes to its descriptor without
        // changing the FILE's orientation. Keep the stream locked across
        // short writes and let a failed guest write report its own errno.
        const auto cell = state->context.resolve(system_library, "___stderrp");
        if (!cell) throw SupportError{9};
        const std::array stream{m.read64(cell->address)};
        if (!stream[0]) throw SupportError{9};
        struct Buffer {
            ProcessContext& context;
            std::uint64_t address;
            ~Buffer() { context.release_guest(address); }
        } buffer{state->context, state->context.allocate_guest(value.size())};
        m.write_bytes(buffer.address, {reinterpret_cast<const std::uint8_t*>(value.data()), value.size()});
        if (state->call("_flockfile", stream)) return s.x[0];
        try {
            const auto flushed = state->call("_fflush", stream);
            const auto fd = state->call("_fileno", stream);
            std::uint64_t written = 0;
            while (fd != UINT64_MAX && written < value.size()) {
                const std::array<std::uint64_t, 3> args{fd, buffer.address + written, value.size() - written};
                const auto count = state->call("_write", args);
                if (!count || count > args[2]) break;
                written += count;
            }
            if (!flushed && written == value.size()) state->context.set_errno(error);
        } catch (...) {
            static_cast<void>(state->call("_funlockfile", stream));
            throw;
        }
        static_cast<void>(state->call("_funlockfile", stream));
        return s.x[0];
    });
    install(state, "_strsignal", [state](auto& s, auto&) {
        static constexpr const char* descriptions[] = {"Unknown signal", "Hangup", "Interrupt", "Quit", "Illegal instruction", "Trace/BPT trap", "Abort trap", "EMT trap", "Floating point exception", "Killed", "Bus error", "Segmentation fault", "Bad system call", "Broken pipe", "Alarm clock", "Terminated", "Urgent I/O condition", "Stopped (signal)", "Stopped", "Continued", "Child exited", "Stopped (tty input)", "Stopped (tty output)", "I/O possible", "Cputime limit exceeded", "Filesize limit exceeded", "Virtual timer expired", "Profiling timer expired", "Window size changes", "Information request", "User defined signal 1", "User defined signal 2"};
        return state->error_buffer(true, s.x[0] < std::size(descriptions) ? descriptions[s.x[0]] : "Unknown signal: " + std::to_string(s.x[0]));
    }, 0);
    install(state, "_gmtime_r", [state](auto& s, auto& m) { return state->convert_time(m, s.x[0], s.x[1], false); }, 0);
    install(state, "_localtime_r", [state](auto& s, auto& m) { return state->convert_time(m, s.x[0], s.x[1], true); }, 0);
    install(state, "_gmtime", [state](auto& s, auto& m) { return state->convert_time(m, s.x[0], state->tm_buffer(), false); }, 0);
    install(state, "_localtime", [state](auto& s, auto& m) { return state->convert_time(m, s.x[0], state->tm_buffer(), true); }, 0);
    install(state, "_mktime", [state](auto& s, auto& m) { return state->make_time(m, s.x[0], false); });
    install(state, "_timegm", [state](auto& s, auto& m) { return state->make_time(m, s.x[0], true); });
    install(state, "_tzset", [state](auto& s, auto&) { state->zone(true); return s.x[0]; });
    install(state, "_wcsftime", [](auto& s, auto& m) {
        if (!s.x[1]) return std::uint64_t{0};
        if (s.x[1] > string_limit) throw SupportError{einval};
        const auto specification = encode(wide(m, s.x[2])); const auto tm = read_tm(m, s.x[3]);
        if (tm.tm_mon < 0 || tm.tm_mon > 11 || tm.tm_mday < 1 || tm.tm_mday > 31 || tm.tm_hour < 0 || tm.tm_hour > 23 || tm.tm_min < 0 || tm.tm_min > 59 || tm.tm_sec < 0 || tm.tm_sec > 60 || tm.tm_wday < 0 || tm.tm_wday > 6 || tm.tm_yday < 0 || tm.tm_yday > 365) throw SupportError{einval};
        std::string output;
        for (std::size_t index = 0; index < specification.size(); ++index) {
            if (specification[index] != '%') { output += specification[index]; continue; }
            if (++index == specification.size()) throw std::runtime_error("Darwin wcsftime incomplete conversion");
            const auto conversion = specification[index];
            if (conversion == '%') output += '%';
            else if (conversion == 'n' || conversion == 't') output += conversion == 'n' ? '\n' : '\t';
            else if (conversion == 'Z') { const auto zone = m.read64(s.x[3] + 48); if (zone) output += text(m, zone); }
            else if (conversion == 'z') { const auto offset = std::bit_cast<std::int64_t>(m.read64(s.x[3] + 40)); if (offset < -86400 || offset > 86400) throw SupportError{einval}; const auto absolute = offset < 0 ? -offset : offset; std::array<char,16> buffer{}; std::snprintf(buffer.data(), buffer.size(), "%c%02lld%02lld", offset < 0 ? '-' : '+', static_cast<long long>(absolute / 3600), static_cast<long long>((absolute / 60) % 60)); output += buffer.data(); }
            else if (conversion == 'e') { if (tm.tm_mday < 10) output += ' '; output += std::to_string(tm.tm_mday); }
            else if (conversion == 'u') output += std::to_string(tm.tm_wday == 0 ? 7 : tm.tm_wday);
            else if (conversion == 'C') output += decimal(floor_div(static_cast<std::int64_t>(tm.tm_year) + 1900, 100), 2);
            else if (conversion == 'G' || conversion == 'g' || conversion == 'V') {
                const auto [year, week] = iso_week(tm);
                if (conversion == 'G') output += decimal(year, 4);
                else if (conversion == 'g') output += decimal((year % 100 + 100) % 100, 2);
                else output += decimal(week, 2);
            }
            else {
                std::string format = "%"; format += conversion;
                if (conversion == 'F') format = "%Y-%m-%d";
                else if (conversion == 'D') format = "%m/%d/%y";
                else if (conversion == 'R') format = "%H:%M";
                else if (conversion == 'T') format = "%H:%M:%S";
                else if (conversion == 'r') format = "%I:%M:%S %p";
                else if (std::string_view("aAbBcdHIjmMpSUwWxXyY").find(conversion) == std::string_view::npos) throw std::runtime_error(std::string("unsupported Darwin wcsftime conversion %") + conversion);
                std::array<char,256> buffer{}; const auto written = std::strftime(buffer.data(), buffer.size(), format.c_str(), &tm);
                if (!written) return std::uint64_t{0};
                output.append(buffer.data(), written);
            }
            if (output.size() > string_limit) throw SupportError{erange};
        }
        const auto result = decode(output);
        if (result.size() >= s.x[1]) return std::uint64_t{0};
        put_wide(m, s.x[0], result); return static_cast<std::uint64_t>(result.size());
    }, 0);
    context.install_export(std::string(system_library), "_tzname", {state->names, ExportKind::data});
    context.install_export(std::string(system_library), "_timezone", {state->timezone, ExportKind::data});
    context.install_export(std::string(system_library), "_daylight", {state->daylight, ExportKind::data});
    state->zone();
    install(state, "_clock", [](auto&, auto&) { return cpu_nanoseconds(false) / 1000; });
    install(state, "_mach_absolute_time", [](auto&, auto&) { return uptime_nanoseconds(false); });
    install(state, "_mach_continuous_time", [](auto&, auto&) { return uptime_nanoseconds(true); });
    install(state, "_mach_timebase_info", [](auto& s, auto& m) { validate(m, s.x[0], 8, true); m.write32(s.x[0], 1); m.write32(s.x[0] + 4, 1); return std::uint64_t{0}; });
    install(state, "_clock_gettime", [](auto& s, auto& m) { const auto value = nanoseconds(s.x[0]); validate(m, s.x[1], 16, true); m.write64(s.x[1], value / 1000000000); m.write64(s.x[1] + 8, value % 1000000000); return std::uint64_t{0}; });
    install(state, "_clock_gettime_nsec_np", [](auto& s, auto&) { return nanoseconds(s.x[0]); }, 0);
    install(state, "_clock_getres", [](auto& s, auto& m) {
        const auto resolution = clock_resolution(s.x[0]);
        if (s.x[1]) { validate(m, s.x[1], 16, true); m.write64(s.x[1], 0); m.write64(s.x[1] + 8, resolution); }
        return std::uint64_t{0};
    });
    install_os_support(state);
    install_darwin_os_bsd(context);
    install_darwin_os_collections(context);
    install_darwin_libc_extra(context);
}
} // namespace alchemy
