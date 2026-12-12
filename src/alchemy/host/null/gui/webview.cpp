#include "alchemy/host/webview.hpp"

namespace alchemy::host::webview {
std::shared_ptr<Page> open(Request) { return {}; }
std::vector<Event> poll(Page&) { return {}; }
void evaluate(Page&, std::uint64_t, std::string) {}
void resize(Page&, int, int) {}
} // namespace alchemy::host::webview
