#include "text_image.hpp"
#include "alchemy/host/ocr.hpp"

#include <algorithm>
#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}
} // namespace

int main() try {
    using namespace alchemy;
    require(vision::segment({8, 8, std::vector<std::uint8_t>(256, 255)}).instances == 0, "Blank image has no foreground");
    const auto image = vision_test::text_image();
    const auto w = image.width, h = image.height;
    const auto mask = vision::segment(image);
    require(mask.instances == 5 && mask.labels[0] == 0 && mask.labels[22 * w + 28] == 1 &&
            mask.labels[77 * w + 291] == 5 && mask.labels[50 * w + 272] == 0, "Component labels and hole in O");
    const auto languages = host::ocr::languages();
    // Language discovery and recognition use separate WinRT apartments.
    // Opening another recognizer must work after the first apartment closes.
    require(host::ocr::languages() == languages, "Repeat OCR language discovery");
    const auto english = std::find_if(languages.begin(), languages.end(), [](const auto& tag) { return tag.starts_with("en"); });
    if (english != languages.end()) {
        const auto lines = host::ocr::recognize(image.bgra, w, h, {&*english, 1});
        require(lines && !lines->empty(), "Installed English OCR failed to read test text");
        const auto& line = lines->front();
        std::cout << *english << " OCR read " << line.text << '\n';
        require(!line.text.empty() && line.left < line.right && line.top < line.bottom && line.right <= w && line.bottom <= h,
                "OCR text and bounds");
    } else std::cout << "No installed English recognizer, skipping OCR example\n";
    require(!host::ocr::recognize({}, w, h, {}), "Missing pixel data must not produce an OCR result");
    std::cout << "Vision analysis tests passed\n";
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
