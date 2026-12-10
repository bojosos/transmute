// Null host backend, area "desktop" (include/alchemy/host/desktop.hpp).
#include "alchemy/host/desktop.hpp"

namespace alchemy::host::desktop {

Result<std::string> create_shortcut(const Shortcut&) { return Error::unsupported; }
Status remove_shortcut(std::string_view) { return Error::unsupported; }
Result<std::optional<std::string>> browse_path(const BrowseRequest&) { return Error::unsupported; }

} // namespace alchemy::host::desktop
