#include "alchemy/host/ocr.hpp"

#ifdef ALCHEMY_WINRT_OCR
#if __has_include(<winrt/Windows.Media.Ocr.h>)
#include <algorithm>
#include <future>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>

namespace alchemy::host::ocr {
namespace {

using winrt::Windows::Media::Ocr::OcrEngine;
using winrt::Windows::Globalization::Language;

// A caller can already own a single-threaded apartment. Keep WinRT objects
// and the blocking wait for RecognizeAsync on a fresh MTA thread.
template <typename F> auto in_apartment(F run) -> decltype(run()) {
    try {
        return std::async(std::launch::async, [run] {
            winrt::init_apartment();
            struct Apartment {
                ~Apartment() {
                    // This can be the process's last WinRT apartment. Cached
                    // factories would otherwise outlive their backing DLL.
                    winrt::clear_factory_cache();
                    winrt::uninit_apartment();
                }
            } apartment;
            return run();
        }).get();
    } catch (const winrt::hresult_error&) {
        return {};
    } catch (const std::system_error&) {
        return {};
    }
}

} // namespace

std::vector<std::string> languages() {
    return in_apartment([] {
        std::vector<std::string> result;
        for (const auto& language : OcrEngine::AvailableRecognizerLanguages())
            if (OcrEngine::TryCreateFromLanguage(language)) result.push_back(winrt::to_string(language.LanguageTag()));
        return result;
    });
}

std::optional<std::vector<Line>> recognize(std::span<const std::uint8_t> bgra, std::uint32_t width,
                                          std::uint32_t height, std::span<const std::string> preferred) {
    using namespace winrt::Windows::Graphics::Imaging;
    return in_apartment([=]() -> std::optional<std::vector<Line>> {
        const auto limit = OcrEngine::MaxImageDimension();
        if (!width || !height || width > limit || height > limit || bgra.size() != 4ULL * width * height) return std::nullopt;
        OcrEngine engine{nullptr};
        if (preferred.empty()) {
            engine = OcrEngine::TryCreateFromUserProfileLanguages();
            if (!engine) for (const auto& language : OcrEngine::AvailableRecognizerLanguages()) {
                engine = OcrEngine::TryCreateFromLanguage(language);
                if (engine) break;
            }
        } else for (const auto& tag : preferred) {
            const auto code = winrt::to_hstring(tag);
            if (!Language::IsWellFormed(code)) continue;
            engine = OcrEngine::TryCreateFromLanguage(Language(code));
            if (engine) break;
        }
        if (!engine) return std::nullopt;
        winrt::Windows::Storage::Streams::DataWriter writer;
        writer.WriteBytes({bgra.data(), bgra.data() + bgra.size()});
        const auto bitmap = SoftwareBitmap::CreateCopyFromBuffer(writer.DetachBuffer(), BitmapPixelFormat::Bgra8,
            static_cast<int>(width), static_cast<int>(height), BitmapAlphaMode::Ignore);
        const auto recognized = engine.RecognizeAsync(bitmap).get();
        std::vector<Line> lines;
        for (const auto& line : recognized.Lines()) {
            Line result{winrt::to_string(line.Text()), static_cast<float>(width), static_cast<float>(height)};
            for (const auto& word : line.Words()) {
                const auto box = word.BoundingRect();
                result.left = std::min(result.left, box.X);
                result.top = std::min(result.top, box.Y);
                result.right = std::max(result.right, box.X + box.Width);
                result.bottom = std::max(result.bottom, box.Y + box.Height);
            }
            if (!result.text.empty() && result.right > result.left && result.bottom > result.top)
                lines.push_back(std::move(result));
        }
        return lines;
    });
}

} // namespace alchemy::host::ocr
#else
namespace alchemy::host::ocr {
std::vector<std::string> languages() { return {}; }
std::optional<std::vector<Line>> recognize(std::span<const std::uint8_t>, std::uint32_t, std::uint32_t,
                                           std::span<const std::string>) { return std::nullopt; }
} // namespace alchemy::host::ocr
#endif
#endif
