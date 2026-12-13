#pragma once

// oslog.cpp records a process's entries, oslog_store.cpp reads them.
#include "alchemy/object_store.hpp"

#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace alchemy::gui::completion_kit::logs {

struct Entry {
    double date{};                 // absolute time (seconds since 2001)
    std::uint8_t type{};           // os_log_type_t: 0 default, 1 info, 2 debug, 16 error, 17 fault
    std::string subsystem, category, message, format, sender;
    std::uint64_t thread{};
};

// Owned by this guest's immortal OS_LOG_DEFAULT object. Two translated
// processes sharing a host must not see one another's messages.
class Store final : public ObjectPayload {
public:
    void record(Entry entry);
    [[nodiscard]] std::vector<Entry> entries() const;
private:
    mutable std::mutex mutex_;
    std::vector<Entry> entries_;
};

using ReadSlot = std::function<std::uint64_t(std::size_t)>;

// Use either Clang's packed argument buffer or Darwin arm64 variadic slots.
// Privacy is applied before resolving a pointer. Public string reads receive
// their maximum byte count, including when there is no NUL in that range.
// Supported conversions: d i u o x X c p s @ f F e E g G a A %, with the
// h hh l ll q j z t L length modifiers, flags, width and precision, and
// os_log's {public}/{private}/{...} annotations.
[[nodiscard]] std::string compose(std::string_view format, std::span<const std::uint8_t> buffer,
                                  const std::function<std::string(std::uint64_t, std::size_t)>& c_string,
                                  const std::function<std::string(std::uint64_t)>& describe,
                                  const ReadSlot& variadic = {});

} // namespace alchemy::gui::completion_kit::logs
