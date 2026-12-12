#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace alchemy::host::webview {

// Each page owns one isolated browser session. Only the main run loop calls
// these methods. Engine callbacks enqueue plain data, never guest objects.
struct Request {
    std::string html, url, base_url;
    int width{}, height{};
    bool javascript{true};
};

struct Event {
    enum class Kind { loaded, failed, image, result, exception };
    Kind kind;
    std::string text;   // title, diagnostic, PNG bytes, or JSON
    std::string url;
    std::uint64_t token{};
};

struct Page;
std::vector<Event> poll(Page& page);
void evaluate(Page& page, std::uint64_t token, std::string script);
void resize(Page& page, int width, int height);

// Return nullptr when the optional host engine is unavailable. The page
// sends loaded only after an actual navigation completes.
std::shared_ptr<Page> open(Request request);

} // namespace alchemy::host::webview
