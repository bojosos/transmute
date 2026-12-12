// Vision: request execution, callbacks, masks and unsupported operations.
#include "alchemy/darwin/security/bridge.hpp"
#include "alchemy/gui/tests/framework_case.hpp"
#include "text_image.hpp"

#include <array>

namespace {
using namespace fill_test;

#define LIBRARY "/System/Library/Frameworks/Vision.framework/Versions/A/Vision"
constexpr std::string_view cv = "/System/Library/Frameworks/CoreVideo.framework/Versions/A/CoreVideo";

const Case vision_case("vision", [](Fixture& f) {
    require(alchemy::ProcessContext::is_provider_library(LIBRARY), "Vision identity");
    const auto error = f.block(8);
    const auto handler = f.send(f.send(f.cls("VNImageRequestHandler"), "alloc"), "initWithCGImage:options:", {0, 0});
    require(f.send(handler, "performRequests:error:", {f.cf.array({}), error}) == 0 && f.engine.read64(error), "reject empty request");
    require(f.string_constant(LIBRARY, "_VNErrorDomain") == "com.apple.Vision", "error domain");
    const auto text = f.send(f.cls("VNRecognizeTextRequest"), "new");
    f.send(text, "setRecognitionLevel:", {1});
    const auto available = f.send(text, "supportedRecognitionLanguagesAndReturnError:", {error});
    require(text && f.send(text, "recognitionLevel") == 1 && available && !f.engine.read64(error), "OCR settings and language discovery");
    for (const auto tag : f.cf.array_values(available)) require(!f.cf.utf8(tag).empty(), "nonempty language tags");
    const auto landmarks = f.send(f.send(f.cls("VNDetectFaceLandmarksRequest"), "alloc"), "init");
    f.send(landmarks, "setConstellation:", {2});
    require(f.send(landmarks, "constellation") == 2, "a face-landmarks request keeps its constellation");

    // Two objects and a padded row stride. Label zero is the background.
    const auto out = f.block(8);
    require(!f.call(cv, "_CVPixelBufferCreate", {0, 9, 6, 0x4c303038, 0, out}), "create grayscale image");
    const auto buffer = f.engine.read64(out);
    const auto base = f.call(cv, "_CVPixelBufferGetBaseAddress", {buffer});
    const auto stride = f.call(cv, "_CVPixelBufferGetBytesPerRow", {buffer});
    for (Address y = 0; y < 6; ++y)
        for (Address x = 0; x < 9; ++x)
            f.memory().write8(base + y * stride + x, y >= 1 && y <= 3 && (x == 2 || x == 6) ? 230 : 12);
    const auto valid = f.send(f.send(f.cls("VNImageRequestHandler"), "alloc"), "initWithCVPixelBuffer:options:", {buffer, 0});
    const auto bridge = alchemy::gui::security::bridge();
    Address completed{}, problem{};
    unsigned calls = 0;
    const auto callback = bridge->make_block([&](transmute::CpuState& s, transmute::GuestMemory&) {
        ++calls;
        completed = s.x[1];
        problem = s.x[2];
    });
    const auto request = f.send(f.send(f.cls("VNGenerateForegroundInstanceMaskRequest"), "alloc"), "initWithCompletionHandler:", {callback});
    const auto requests = f.cf.array(std::array{request});
    require(f.send(valid, "performRequests:error:", {requests, error}) && !f.engine.read64(error) &&
            calls == 1 && completed == request && !problem, "request success and completion");
    const auto observation = f.cf.element(f.send(request, "results"), 0);
    require(f.send(f.send(observation, "allInstances"), "count") == 2, "foreground instance count");
    const auto labels = f.send(observation, "instanceMask");
    const auto row = [&](Address mask, Address y) {
        return f.call(cv, "_CVPixelBufferGetBaseAddress", {mask}) + y * f.call(cv, "_CVPixelBufferGetBytesPerRow", {mask});
    };
    const auto line = row(labels, 2);
    require(f.call(cv, "_CVPixelBufferGetPixelFormatType", {labels}) == 0x4c303038 &&
            f.memory().read8(line + 2) == 1 && f.memory().read8(line + 3) == 0 && f.memory().read8(line + 6) == 2, "foreground label pixels");
    const auto second = f.send(f.cls("NSIndexSet"), "indexSetWithIndex:", {2});
    const auto selected = f.send(observation, "generateMaskForInstances:error:", {second, error});
    require(selected && !f.engine.read64(error) && f.call(cv, "_CVPixelBufferGetPixelFormatType", {selected}) == 0x4c303066 &&
            f.engine.read32(row(selected, 2) + 8) == 0 && f.engine.read32(row(selected, 2) + 24) == 0x3f800000,
            "only the selected instance appears in the float mask");
    f.call(cv, "_CVPixelBufferRelease", {selected});
    const auto scaled = f.send(observation, "generateScaledMaskForImageForInstances:fromRequestHandler:error:",
                               {f.send(observation, "allInstances"), valid, error});
    require(scaled && !f.engine.read64(error) && f.call(cv, "_CVPixelBufferGetWidth", {scaled}) == 9 &&
            f.engine.read32(row(scaled, 2) + 8) == 0x3f800000, "source resolution mask of all instances");
    f.call(cv, "_CVPixelBufferRelease", {scaled});
    require(!f.send(handler, "performRequests:error:", {requests, error}) && f.engine.read64(error) &&
            !f.send(request, "results") && calls == 2 && problem == f.engine.read64(error), "failure clears results and calls completion with NSError");
    bridge->forget_block(callback);
    require(!f.send(valid, "performRequests:error:", {f.cf.array(std::array{landmarks}), error}) &&
            f.send(f.engine.read64(error), "code") == 8, "unsupported requests still fail");
    for (const auto tag : f.cf.array_values(available)) {
        if (!f.cf.utf8(tag).starts_with("en")) continue;
        const auto image = vision_test::text_image();
        require(!f.call(cv, "_CVPixelBufferCreate", {0, image.width, image.height, 0x42475241, 0, out}), "create OCR input");
        const auto pixels = f.engine.read64(out);
        for (Address y = 0; y < image.height; ++y)
            f.memory().write_bytes(row(pixels, y), std::span(image.bgra).subspan(4 * y * image.width, image.width * 4));
        const auto reader = f.send(f.send(f.cls("VNImageRequestHandler"), "alloc"), "initWithCVPixelBuffer:options:", {pixels, 0});
        f.call(cv, "_CVPixelBufferRelease", {pixels});
        f.send(text, "setRecognitionLanguages:", {f.cf.array(std::array{tag})});
        require(f.send(reader, "performRequests:error:", {f.cf.array(std::array{text}), error}) && !f.engine.read64(error),
                "perform text recognition");
        const auto lines = f.cf.array_values(f.send(text, "results"));
        require(!lines.empty(), "text observation");
        const auto candidates = f.cf.array_values(f.send(lines.front(), "topCandidates:", {3}));
        require(candidates.size() == 1 && !f.cf.utf8(f.send(candidates.front(), "string")).empty() &&
                f.cf.array_values(f.send(lines.front(), "topCandidates:", {0})).empty(), "text candidate and count limit");
        const auto box = f.objc.send(lines.front(), "boundingBox");
        require(box.d(0) >= 0 && box.d(1) >= 0 && box.d(2) > 0 && box.d(3) > 0 &&
                box.d(0) + box.d(2) <= 1.001 && box.d(1) + box.d(3) <= 1.001, "normalized OCR bounding box");
        break;
    }
    const auto unavailable = f.cf.array(std::array{f.cf.string("!!!")});
    f.send(text, "setRecognitionLanguages:", {unavailable});
    require(!f.send(valid, "performRequests:error:", {f.cf.array(std::array{text}), error}) && f.engine.read64(error) &&
            !f.send(text, "results"), "an unavailable language cannot produce OCR results");
    f.call(cv, "_CVPixelBufferRelease", {buffer});
});

#undef LIBRARY
} // namespace
