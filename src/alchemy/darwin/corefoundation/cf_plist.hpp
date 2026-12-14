#pragma once

// Property lists for the export-fill providers: a host model
// with XML (DTD "-//Apple//DTD PLIST 1.0//EN") and binary ("bplist00")
// encodings, OpenStep text read only (.strings files), and conversion to and
// from guest CoreFoundation objects.

#include "alchemy/core_foundation.hpp"
#include "alchemy/process_context.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alchemy::export_fill {

struct Plist {
    // uid: NSKeyedArchiver's object references (binary marker 0x8n; XML as
    // a {CF$UID: n} dictionary); not a guest property-list object.
    enum class Kind { string, integer, real, boolean, date, data, array, dictionary, uid };
    Kind kind{Kind::string};
    std::string text;                                   // string (UTF-8)
    std::int64_t integer{};                             // integer; uid
    double real{};                                      // real; date (seconds since 2001-01-01)
    bool boolean{};
    std::vector<std::uint8_t> bytes;                    // data
    std::vector<Plist> items;                           // array
    // dictionary (keys are strings). Entry is {first: key, second: value}, not
    // a std::pair, which would need Plist complete here.
    struct Entry;
    std::vector<Entry> entries;

    [[nodiscard]] const Plist* find(std::string_view key) const;
    Plist* find(std::string_view key);
    void set(std::string key, Plist value);
    bool erase(std::string_view key);
};

struct Plist::Entry {
    std::string first;
    Plist second;
};

// kCFPropertyListOpenStepFormat (read only) / kCFPropertyListXMLFormat_v1_0 / kCFPropertyListBinaryFormat_v1_0.
inline constexpr std::uint64_t plist_openstep_format = 1, plist_xml_format = 100, plist_binary_format = 200;

[[nodiscard]] std::string plist_to_xml(const Plist& value);
[[nodiscard]] std::vector<std::uint8_t> plist_to_binary(const Plist& value);
// Parses any of the three (OpenStep text includes the braceless strings-file
// form); std::nullopt for malformed input. `format` receives the format read.
[[nodiscard]] std::optional<Plist> plist_parse(std::span<const std::uint8_t> bytes, std::uint64_t* format = nullptr);
// XPC reads complete XML or binary documents. Limit decoded nodes and
// repeated binary payloads, which can far exceed the input byte count.
[[nodiscard]] std::optional<Plist> plist_parse_xpc(std::span<const std::uint8_t> bytes, std::uint64_t budget);

// Guest objects. from_guest fails (runtime_error) for objects that are not
// property-list types; to_guest returns a +1 object.
[[nodiscard]] Plist plist_from_guest(ProcessContext& process, CoreFoundation& cf, std::uint64_t object);
// mutability: kCFPropertyListImmutable 0, MutableContainers 1, MutableContainersAndLeaves 2.
[[nodiscard]] std::uint64_t plist_to_guest(ProcessContext& process, CoreFoundation& cf, const Plist& value, std::uint64_t mutability = 0);

} // namespace alchemy::export_fill
