#include "alchemy/darwin/vision/install.hpp"
#include "alchemy/darwin/vision/segmentation.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/host/ocr.hpp"

#include <algorithm>
#include <array>
#include <optional>

// Vision: host OCR and portable foreground masks. Barcode and face analysis
// remain unavailable.
// String constants carry the values of Apple's public headers; values
// marked "(unverified)" follow the framework's naming convention and could
// not be checked against a header. Chrome 155 first linked the framework (moved from
// darwin/identities/identities.cpp).
namespace alchemy::vision {
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view vision = "/System/Library/Frameworks/Vision.framework/Versions/A/Vision";
constexpr std::string_view image_io = "/System/Library/Frameworks/ImageIO.framework/Versions/A/ImageIO";
constexpr std::int64_t vn_error_not_implemented = 8;
constexpr std::int64_t invalid_image = 13, invalid_argument = 14, operation_failed = 3;
enum Source : std::int64_t { cg_image, pixel_buffer, encoded_data, file_url, ci_image };

struct Request final : ObjectPayload { Address completion{}; };
struct Instances final : ObjectPayload { Mask mask; };
struct Bounds final : ObjectPayload { double x{}, y{}, width{}, height{}; };

bool valid_size(Address width, Address height) {
    return width && height && width <= (1U << 24) / height;
}

class Provider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    void install();

private:
    Address text_request{}, text_observation{}, candidate{}, mask_request{}, mask_observation{};
    Image read_image(Address handler);
    Address languages();
    Address recognize(const Image& image, Address request);
    Address foreground(const Image& image, Address handler);
    Address make_mask(const Mask& mask, const std::array<bool, 256>* selection = nullptr);
    bool perform(Address handler, Address requests, Address error);
    Address failure(std::int64_t code, std::string_view reason) {
        return bridge->autorelease(bridge->error("com.apple.Vision", code, reason));
    }
};

Image Provider::read_image(Address handler) {
    const auto source = stored_integer(handler, "source");
    const auto image = stored(handler, "image");
    if (!image || source == ci_image || stored_integer(handler, "orientation") != 1)
        throw std::runtime_error("Expected an upright CGImage, pixel buffer or encoded image");
    if (source == pixel_buffer) {
        const auto w = call(fill::core_video, "_CVPixelBufferGetWidth", {image});
        const auto h = call(fill::core_video, "_CVPixelBufferGetHeight", {image});
        const auto format = call(fill::core_video, "_CVPixelBufferGetPixelFormatType", {image});
        const auto stride = call(fill::core_video, "_CVPixelBufferGetBytesPerRow", {image});
        const bool gray = format == fill::fourcc("L008");
        if (!valid_size(w, h) || stride < (gray ? w : 4 * w) ||
            (!gray && format != fill::fourcc("BGRA") && format != fill::fourcc("RGBA") && format != 32))
            throw std::runtime_error("Expected a valid BGRA, RGBA, ARGB or 8-bit grayscale pixel buffer");
        Image result{static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), std::vector<std::uint8_t>(4 * w * h)};
        if (call(fill::core_video, "_CVPixelBufferLockBaseAddress", {image, 1}))
            throw std::runtime_error("Cannot lock pixel buffer");
        try {
            const auto base = call(fill::core_video, "_CVPixelBufferGetBaseAddress", {image});
            if (!base || stride > (UINT64_MAX - base) / h) throw std::runtime_error("Invalid pixel buffer layout");
            auto& m = memory();
            for (Address y = 0; y < h; ++y) {
                auto row = std::span(result.bgra).subspan(4 * y * w, 4 * w);
                m.read_bytes(base + y * stride, row.first(gray ? w : 4 * w));
                if (gray) {
                    for (auto x = w; x-- > 0;) {
                        row[4 * x] = row[4 * x + 1] = row[4 * x + 2] = row[x];
                        row[4 * x + 3] = 255;
                    }
                } else if (format != fill::fourcc("BGRA")) {
                    for (Address x = 0; x < row.size(); x += 4) {
                        if (format == 32) std::reverse(row.begin() + x, row.begin() + x + 4);
                        else std::swap(row[x], row[x + 2]);
                    }
                }
            }
        } catch (...) {
            call(fill::core_video, "_CVPixelBufferUnlockBaseAddress", {image, 1});
            throw;
        }
        call(fill::core_video, "_CVPixelBufferUnlockBaseAddress", {image, 1});
        return result;
    }
    Address cg = image;
    if (source == encoded_data || source == file_url) {
        const auto decoder = call(image_io, source == file_url ? "_CGImageSourceCreateWithURL" : "_CGImageSourceCreateWithData", {image, 0});
        if (!decoder) throw std::runtime_error("Cannot open image");
        cg = bridge->autorelease(call(image_io, "_CGImageSourceCreateImageAtIndex", {decoder, 0, 0}));
        release(decoder);
    }
    const auto w = call(fill::core_graphics, "_CGImageGetWidth", {cg});
    const auto h = call(fill::core_graphics, "_CGImageGetHeight", {cg});
    if (!valid_size(w, h)) throw std::runtime_error("Invalid or oversized image");
    const auto space = call(fill::core_graphics, "_CGColorSpaceCreateDeviceRGB", {});
    const auto bitmap = call(fill::core_graphics, "_CGBitmapContextCreate", {0, w, h, 8, 4 * w, space, 0x2002});
    release(space);
    if (!bitmap) throw std::runtime_error("Cannot render image");
    CallRegs draw;
    draw.x[0] = bitmap;
    draw.x[1] = cg;
    draw.set_d(2, static_cast<double>(w));
    draw.set_d(3, static_cast<double>(h));
    call_regs(fill::core_graphics, "_CGContextDrawImage", draw);
    Image result{static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), std::vector<std::uint8_t>(4 * w * h)};
    memory().read_bytes(call(fill::core_graphics, "_CGBitmapContextGetData", {bitmap}), result.bgra);
    release(bitmap);
    return result;
}

Address Provider::languages() {
    std::vector<Address> items;
    for (const auto& language : host::ocr::languages()) items.push_back(bridge->autorelease(cf.string(language)));
    return bridge->autorelease(cf.array(items));
}

Address Provider::recognize(const Image& image, Address request) {
    std::vector<std::string> preferred;
    if (const auto languages = stored(request, "recognitionLanguages")) {
        for (const auto name : cf.array_values(languages)) preferred.push_back(cf.utf8(name));
    }
    if (const auto words = stored(request, "customWords"); words && !cf.array_values(words).empty())
        throw std::runtime_error("Custom OCR vocabulary is unavailable");
    const auto minimum = objc.send(request, "minimumTextHeight").s(0);
    const auto lines = host::ocr::recognize(image.bgra, image.width, image.height, preferred);
    if (!lines) throw std::runtime_error("No available OCR recognizer for this image and language");
    std::vector<Address> results;
    for (const auto& line : *lines) {
        const double height = (line.bottom - line.top) / image.height;
        if (height < minimum) continue;
        const auto text = bridge->autorelease(create(candidate));
        store(text, "string", bridge->autorelease(cf.string(line.text)));
        const auto observation = bridge->autorelease(create(text_observation));
        store(observation, "candidate", text);
        auto bounds = objc.host_state<Bounds>(observation);
        bounds->x = line.left / image.width;
        bounds->y = 1.0 - line.bottom / image.height;
        bounds->width = (line.right - line.left) / image.width;
        bounds->height = height;
        results.push_back(observation);
    }
    return bridge->autorelease(cf.array(results));
}

// L008 instance identifiers, or a one-channel float mask for selected IDs.
Address Provider::make_mask(const Mask& mask, const std::array<bool, 256>* selection) {
    const auto out = process.allocate_guest(8, 8);
    const auto format = selection ? fill::fourcc("L00f") : fill::fourcc("L008");
    const auto status = call(fill::core_video, "_CVPixelBufferCreate", {0, mask.width, mask.height, format, 0, out});
    const auto buffer = memory().read64(out);
    process.release_guest(out);
    if (status || !buffer) throw std::runtime_error("Cannot allocate a Vision mask");
    if (call(fill::core_video, "_CVPixelBufferLockBaseAddress", {buffer, 0})) {
        release(buffer);
        throw std::runtime_error("Cannot lock a Vision mask");
    }
    const auto base = call(fill::core_video, "_CVPixelBufferGetBaseAddress", {buffer});
    const auto stride = call(fill::core_video, "_CVPixelBufferGetBytesPerRow", {buffer});
    std::vector<float> row(selection ? mask.width : 0);
    for (Address y = 0; y < mask.height; ++y) {
        const auto labels = std::span(mask.labels).subspan(y * mask.width, mask.width);
        if (selection) {
            std::transform(labels.begin(), labels.end(), row.begin(), [selection](auto id) { return (*selection)[id] ? 1.f : 0.f; });
            memory().write_bytes(base + stride * y, {reinterpret_cast<const std::uint8_t*>(row.data()), row.size() * sizeof(float)});
        } else memory().write_bytes(base + stride * y, labels);
    }
    call(fill::core_video, "_CVPixelBufferUnlockBaseAddress", {buffer, 0});
    return buffer;
}

Address Provider::foreground(const Image& image, Address handler) {
    const auto observation = bridge->autorelease(create(mask_observation));
    auto& mask = objc.host_state<Instances>(observation)->mask;
    mask = segment(image);
    store(observation, "handler", handler);
    const auto buffer = make_mask(mask);
    store(observation, "instanceMask", buffer);
    release(buffer);
    CallRegs range;
    range.x[2] = 1;
    range.x[3] = mask.instances;
    store(observation, "allInstances", objc.send(objc.find_class("NSIndexSet"), "indexSetWithIndexesInRange:", range).x0);
    return bridge->autorelease(cf.array({&observation, 1}));
}

bool Provider::perform(Address handler, Address requests, Address error) {
    const auto list = requests && cf.kind(requests) == ObjectKind::array ? cf.array_values(requests) : std::vector<Address>{};
    Address first_error{};
    if (list.empty()) first_error = failure(invalid_argument, "Expected at least one Vision request");
    std::optional<Image> image;
    Address image_error{};
    for (const auto request : list) {
        Address problem{};
        const auto kind = objc.object_class(request);
        if (kind != text_request && kind != mask_request) {
            problem = failure(vn_error_not_implemented, "Unsupported Vision request");
        } else {
            store(request, "results", 0);
            if (!image && !image_error) {
                try { image = read_image(handler); }
                catch (const std::runtime_error& e) { image_error = failure(invalid_image, e.what()); }
            }
            problem = image_error;
            if (image) {
                try { store(request, "results", kind == text_request ? recognize(*image, request) : foreground(*image, handler)); }
                catch (const std::runtime_error& e) { problem = failure(operation_failed, e.what()); }
            }
        }
        if (!first_error) first_error = problem;
        const auto state = objc.find_host_state<Request>(request);
        if (state && state->completion) bridge->invoke_block(state->completion, {request, problem});
    }
    if (error) memory().write64(error, first_error);
    return !first_error;
}

void Provider::install() {
    ProcessContext::add_provider_library(std::string(vision));
    const auto empty_array = [this](CpuState& s, GuestMemory&) { s.x[0] = bridge->autorelease(cf.array({})); };
    for (const auto* name : {"VNBarcodeSymbologyAztec", "VNBarcodeSymbologyCode128", "VNBarcodeSymbologyCode39",
                             "VNBarcodeSymbologyCode39Checksum", "VNBarcodeSymbologyCode39FullASCII",
                             "VNBarcodeSymbologyCode39FullASCIIChecksum", "VNBarcodeSymbologyCode93",
                             "VNBarcodeSymbologyCode93i", "VNBarcodeSymbologyDataMatrix", "VNBarcodeSymbologyEAN13",
                             "VNBarcodeSymbologyEAN8", "VNBarcodeSymbologyI2of5", "VNBarcodeSymbologyI2of5Checksum",
                             "VNBarcodeSymbologyITF14", "VNBarcodeSymbologyPDF417", "VNBarcodeSymbologyQR",
                             "VNBarcodeSymbologyUPCE"})
        string(vision, std::string("_") + name, name);   // (unverified: value = name)
    string(vision, "_VNErrorDomain", "com.apple.Vision");
    const auto vn_request = cls(vision, "VNRequest", "NSObject");
    // Blocks have their own copy/release protocol. Keep them out of the
    // CF-retained property table and clean up both at the base class.
    cleaned.insert(vn_request);
    method(vn_request, "dealloc", [this, vn_request](CpuState& s, GuestMemory&) {
        if (const auto state = objc.find_host_state<Request>(s.x[0])) bridge->block_release(state->completion);
        drop_properties(s.x[0]);
        static_cast<void>(objc.send_super(s.x[0], vn_request, objc.selector("dealloc")));
    }, false, "v@:");
    method(vn_request, "initWithCompletionHandler:", [this](CpuState& s, GuestMemory&) {
        objc.host_state<Request>(s.x[0])->completion = bridge->block_copy(s.x[2]);
    }, false, "@@:@?");
    method(vn_request, "completionHandler", [this](CpuState& s, GuestMemory&) {
        const auto state = objc.find_host_state<Request>(s.x[0]);
        s.x[0] = state ? state->completion : 0;
    }, false, "@?@:");
    object_properties(vn_request, {"results"});
    integer_properties(vn_request, {"revision", "preferBackgroundProcessing", "usesCPUOnly"});
    const auto image_request = cls(vision, "VNImageBasedRequest", "VNRequest");
    static_cast<void>(image_request);
    const auto barcodes = cls(vision, "VNDetectBarcodesRequest", "VNImageBasedRequest");
    object_properties(barcodes, {"symbologies"});
    method(barcodes, "supportedSymbologiesAndReturnError:", [this](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        s.x[0] = bridge->autorelease(cf.array({}));
    });
    method(barcodes, "supportedSymbologies", empty_array, true);
    // Its constellation (VNRequestFaceLandmarksConstellation) and the faces to look at.
    const auto landmarks = cls(vision, "VNDetectFaceLandmarksRequest", "VNImageBasedRequest");
    integer_properties(landmarks, {"constellation"});
    object_properties(landmarks, {"inputFaceObservations"});
    const auto observation = cls(vision, "VNObservation", "NSObject");
    // Windows OCR exposes text and word boxes but no confidence scores.
    real_properties(observation, {"confidence"}, true);
    const auto detected = cls(vision, "VNDetectedObjectObservation", "VNObservation");
    method(detected, "boundingBox", [this](CpuState& s, GuestMemory&) {
        const auto box = objc.host_state<Bounds>(s.x[0]);
        fill::return_real(s, box->x, 0);
        fill::return_real(s, box->y, 1);
        fill::return_real(s, box->width, 2);
        fill::return_real(s, box->height, 3);
    }, false, "{CGRect={CGPoint=dd}{CGSize=dd}}@:");
    cls(vision, "VNRectangleObservation", "VNDetectedObjectObservation");
    text_observation = cls(vision, "VNRecognizedTextObservation", "VNRectangleObservation");
    candidate = cls(vision, "VNRecognizedText", "NSObject");
    object_properties(candidate, {"string"});
    real_properties(candidate, {"confidence"}, true);
    method(text_observation, "topCandidates:", [this](CpuState& s, GuestMemory&) {
        const auto value = stored(s.x[0], "candidate");
        s.x[0] = bridge->autorelease(cf.array({&value, value && s.x[2] ? 1U : 0U}));
    }, false, "@@:Q");
    text_request = cls(vision, "VNRecognizeTextRequest", "VNImageBasedRequest");
    integer_properties(text_request, {"recognitionLevel", "usesLanguageCorrection", "automaticallyDetectsLanguage"});
    object_properties(text_request, {"recognitionLanguages", "customWords"});
    real_properties(text_request, {"minimumTextHeight"}, true);
    method(text_request, "supportedRecognitionLanguagesAndReturnError:", [this](CpuState& s, GuestMemory& m) {
        if (s.x[2]) m.write64(s.x[2], 0);
        s.x[0] = languages();
    }, false, "@@:^@");
    method(text_request, "supportedRecognitionLanguagesForTextRecognitionLevel:revision:error:", [this](CpuState& s, GuestMemory& m) {
        if (s.x[4]) m.write64(s.x[4], 0);
        s.x[0] = languages();
    }, true, "@@:qQ^@");

    mask_request = cls(vision, "VNGenerateForegroundInstanceMaskRequest", "VNImageBasedRequest");
    mask_observation = cls(vision, "VNInstanceMaskObservation", "VNObservation");
    object_properties(mask_observation, {"instanceMask", "allInstances"});
    // Segmentation already ran at source resolution. The scaled variant
    // requires the same handler that supplied that image.
    const auto selected_mask = [this](CpuState& s, GuestMemory& m, bool scaled) {
        const auto error = s.x[scaled ? 4 : 3];
        const auto state = objc.find_host_state<Instances>(s.x[0]);
        try {
            if (!state || !s.x[2] || !objc.responds(s.x[2], objc.selector("containsIndex:")))
                throw std::runtime_error("Expected a mask observation and an index set");
            if (scaled && s.x[3] != stored(s.x[0], "handler"))
                throw std::runtime_error("The image handler does not match the foreground observation");
            std::array<bool, 256> selected{};
            Address count = 0;
            for (unsigned i = 1; i <= state->mask.instances; ++i) {
                CallRegs args;
                args.x[2] = i;
                selected[i] = objc.send(s.x[2], "containsIndex:", args).x0 != 0;
                if (selected[i]) ++count;
            }
            if (count != objc.send(s.x[2], "count").x0) throw std::runtime_error("Unknown foreground instance");
            s.x[0] = make_mask(state->mask, &selected);
            if (error) m.write64(error, 0);
        } catch (const std::runtime_error& e) {
            if (error) m.write64(error, failure(invalid_argument, e.what()));
            s.x[0] = 0;
        }
    };
    method(mask_observation, "generateMaskForInstances:error:",
           [selected_mask](CpuState& s, GuestMemory& m) { selected_mask(s, m, false); }, false, "^v@:@^@");
    method(mask_observation, "generateScaledMaskForImageForInstances:fromRequestHandler:error:",
           [selected_mask](CpuState& s, GuestMemory& m) { selected_mask(s, m, true); }, false, "^v@:@@^@");

    const auto handler = cls(vision, "VNImageRequestHandler", "NSObject");
    object_properties(handler, {"image", "options"});
    for (const auto& [name, source] : {std::pair{"CGImage", cg_image}, {"CVPixelBuffer", pixel_buffer},
                                       {"CIImage", ci_image}, {"Data", encoded_data}, {"URL", file_url}}) {
        for (const bool oriented : {false, true}) {
            const auto selector = std::string("initWith") + name + (oriented ? ":orientation:options:" : ":options:");
            method(handler, selector, [this, source, oriented](CpuState& s, GuestMemory&) {
                store(s.x[0], "image", s.x[2]);
                store(s.x[0], "options", s.x[oriented ? 4 : 3]);
                store_integer(s.x[0], "source", source);
                store_integer(s.x[0], "orientation", oriented ? static_cast<std::int64_t>(s.x[3]) : 1);
            }, false, oriented ? "@@:@I@" : "@@:@@");
        }
    }
    method(handler, "performRequests:error:", [this](CpuState& s, GuestMemory&) {
        s.x[0] = perform(s.x[0], s.x[2], s.x[3]);
    }, false, "B@:@^@");
}

} // namespace

void install_vision(gui::InstallContext& context) { std::make_shared<Provider>(context)->install(); }

} // namespace alchemy::vision
