// Null host backend, area "input" (include/alchemy/host/input.hpp).
#include "alchemy/host/input.hpp"

namespace alchemy::host::input::detail {

Result<std::vector<GamepadSnapshot>> backend_poll_gamepads() { return Error::unsupported; }
Status backend_set_rumble(std::uint32_t, float, float, std::uint32_t) { return Error::unsupported; }

} // namespace alchemy::host::input::detail
