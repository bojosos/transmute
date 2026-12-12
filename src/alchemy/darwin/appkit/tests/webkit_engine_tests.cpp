// Optional real-engine check. The desktop stays hidden and the document
// contains no network requests. Run with ALCHEMY_WEBKIT=1 on a prepared host.
#include "alchemy/host/webview.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <thread>

int main() {
    using namespace alchemy::host::webview;
    using namespace std::chrono_literals;
    const auto* enabled = std::getenv("ALCHEMY_WEBKIT");
    if (!enabled || std::string_view(enabled) != "1") return 77;
    Request request;
    request.width = 120;
    request.height = 80;
    request.html = "<title>Alchemy</title><body style='background:blue'><p id='p'>Page</p></body>";
    auto page = open(request);
    if (!page) { std::fprintf(stderr, "Web engine unavailable\n"); return 1; }
    bool loaded{}, result{}, picture{}, exception{};
    const auto until = std::chrono::steady_clock::now() + 30s;
    while (std::chrono::steady_clock::now() < until) {
        for (const auto& event : poll(*page)) {
            switch (event.kind) {
            case Event::Kind::failed:
                std::fprintf(stderr, "%s\n", event.text.c_str());
                return 1;
            case Event::Kind::loaded:
                loaded = true;
                evaluate(*page, 42, "[document.title + document.getElementById('p').textContent]");
                evaluate(*page, 43, "throw new Error('test')");
                break;
            case Event::Kind::image:
                picture = event.text.starts_with("\x89PNG\r\n\x1a\n") && event.text.size() > 24;
                break;
            case Event::Kind::result:
                result = event.token == 42 && event.text == "[\"AlchemyPage\"]";
                break;
            case Event::Kind::exception:
                exception = event.token == 43;
                break;
            }
        }
        if (loaded && picture && result && exception) return 0;
        std::this_thread::sleep_for(10ms);
    }
    std::fprintf(stderr, "Web view timed out. loaded=%d image=%d result=%d exception=%d\n",
                 loaded, picture, result, exception);
    return 1;
}
