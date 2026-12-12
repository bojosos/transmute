#pragma once

#include <cstdint>
#include <memory>

namespace alchemy {
namespace services_detail { struct Terminal; }

// Built-in shell children have no DarwinServices instance. Share the
// master's termios mapping so only one end edits and echoes each line.
class ShellTerminal {
public:
    explicit ShellTerminal(std::uint32_t number);
    ~ShellTerminal();
    ShellTerminal(const ShellTerminal&) = delete;
    ShellTerminal& operator=(const ShellTerminal&) = delete;
    void begin_edit();
    void end_edit();
    bool map_newlines() const;
private:
    std::shared_ptr<services_detail::Terminal> terminal;
    std::uint64_t saved_flags{};
    bool editing{};
};
} // namespace alchemy
