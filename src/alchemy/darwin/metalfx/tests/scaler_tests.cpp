// Headless integration test. The scaler is configured and submitted through
// Objective-C. Read back the GPU image, not a CPU copy of the input.
#include "alchemy/darwin/metal/bridge.hpp"
#include "alchemy/gui/tests/fill_fixture.hpp"

#include <array>
#include <iostream>

namespace {
using namespace fill_test;
namespace metal = alchemy::metal;
namespace fmt = metal::pixel_format;

template <typename T, std::size_t N>
void upload(Address texture, const std::array<T, N>& bytes) {
    metal::bridge::texture_of_object_ptr(texture)->replace_region({0, 0, 0, 2, 2, 1}, 0, 0,
        {reinterpret_cast<const std::uint8_t*>(bytes.data()), sizeof(bytes)}, sizeof(bytes) / 2, sizeof(bytes));
}

void check(Fixture& f, Address device, bool temporal, bool srgb = false) {
    const auto format = srgb ? fmt::rgba8_unorm_srgb : fmt::rgba8_unorm;
    const auto cls = f.cls(temporal ? "MTLFXTemporalScalerDescriptor" : "MTLFXSpatialScalerDescriptor");
    const auto factory = temporal ? "newTemporalScalerWithDevice:" : "newSpatialScalerWithDevice:";
    require(f.send(cls, "supportsDevice:", {device}) == 1, "scaler supported");
    require(!f.send(cls, "supportsMetal4FX:", {device}), "GPU compute does not imply Metal 4");
    const auto d = f.send(cls, "new");
    require(!f.send(d, factory, {device}), "empty descriptor rejected");
    f.send(d, "setColorTextureFormat:", {format});
    f.send(d, "setOutputTextureFormat:", {format});
    f.send(d, "setInputWidth:", {2});
    f.send(d, "setInputHeight:", {2});
    f.send(d, "setOutputWidth:", {4});
    f.send(d, "setOutputHeight:", {4});
    if (temporal) {
        require(!f.send(d, factory, {device}), "missing depth and motion formats rejected");
        f.send(d, "setDepthTextureFormat:", {fmt::r32_float});
        f.send(d, "setMotionTextureFormat:", {fmt::rg32_float});
        f.send(d, "setReactiveMaskTextureEnabled:", {1});
        f.send(d, "setReactiveMaskTextureFormat:", {fmt::r8_unorm});
    }
    const auto scaler = f.send(d, factory, {device});
    require(scaler && f.send(scaler, "device") == device, "created scaler");
    f.send(d, "setOutputWidth:", {99});
    f.send(d, "release");
    require(f.send(scaler, "outputWidth") == 4 && f.send(scaler, "inputContentHeight") == 2, "frozen descriptor");
    const auto texture = [&](Address pixel_format, Address size, const char* usage, const char* setter) {
        const auto descriptor = f.send(f.cls("MTLTextureDescriptor"),
            "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", {pixel_format, size, size, 0});
        f.send(descriptor, "setUsage:", {f.send(scaler, usage)});
        const auto t = f.send(device, "newTextureWithDescriptor:", {descriptor});
        require(t != 0, "texture allocation");
        f.send(scaler, setter, {t});
        f.send(t, "release"); // The scaler must keep this texture alive.
        return t;
    };
    const auto source = texture(format, 2, "colorTextureUsage", "setColorTexture:");
    const auto output = texture(format, 4, "outputTextureUsage", "setOutputTexture:");
    const auto queue = f.send(device, "newCommandQueue");
    const auto submit = [&]() {
        const auto buffer = f.send(queue, "commandBuffer");
        f.send(scaler, "encodeToCommandBuffer:", {buffer});
        f.send(buffer, "commit");
        f.send(buffer, "waitUntilCompleted");
        require(f.send(buffer, "status") == 4, "command buffer completed");
        std::array<std::uint8_t, 4 * 4 * 4> pixels{};
        metal::bridge::texture_of_object_ptr(output)->get_bytes(pixels, 16, 64, {0, 0, 0, 4, 4, 1}, 0, 0);
        return pixels;
    };
    constexpr std::uint32_t red = 0xff0000ff, black = 0xff000000;
    constexpr std::array gradient{black, red, black, red};
    Address depth{}, motion{}, mask{};
    if (temporal) {
        require(f.objc.send(scaler, "inputContentMinScale").s(0) == 1.0F &&
                f.objc.send(scaler, "inputContentMaxScale").s(0) == 3.0F, "dynamic scale limits");
        depth = texture(fmt::r32_float, 2, "depthTextureUsage", "setDepthTexture:");
        motion = texture(fmt::rg32_float, 2, "motionTextureUsage", "setMotionTexture:");
        mask = texture(fmt::r8_unorm, 2, "reactiveMaskTextureUsage", "setReactiveMaskTexture:");
        upload(mask, std::array<std::uint8_t, 4>{});
        upload(depth, std::array{0.25F, 0.25F, 0.25F, 0.25F});
        upload(motion, std::array<float, 8>{});
        upload(source, std::array{red, red, red, red});
        require(submit()[4] == 255, "initial history ignored");
    }
    upload(source, gradient);
    auto result = submit();
    if (temporal) {
        require(result[4] >= 180, "previous color contributes to the second frame");
        upload(depth, std::array{0.75F, 0.75F, 0.75F, 0.75F});
        require(submit()[4] == 52, "disocclusion rejects history");
        upload(motion, std::array{1.F, 0.F, 1.F, 0.F, 1.F, 0.F, 1.F, 0.F});
        require(submit()[4] >= 150, "one input pixel reprojects two output pixels to the right");
        upload(mask, std::array<std::uint8_t, 4>{255, 255, 255, 255});
        require(submit()[4] == 52, "reactive mask excludes reprojected color");
        upload(mask, std::array<std::uint8_t, 4>{});
        f.send(scaler, "setReset:", {1});
        result = submit();
        alchemy::CallRegs regs{};
        regs.set_s(0, 0.25F);
        static_cast<void>(f.objc.send(scaler, "setJitterOffsetX:", regs));
        require(submit()[4] == 0, "jitter offsets the color sample in source pixel units");
    }
    // Outer samples remain clamped to black/red; interior ramps stay monotonic
    // (EASU+RCAS for spatial, Catmull-Rom for temporal).
    for (unsigned y = 0; y < 4; ++y) {
        const auto* row = result.data() + y * 16;
        require(row[0] == 0 && row[12] == 255, "clamped edges");
        if (temporal) {
            require(row[4] == 52 && row[8] == 203, "cubic ramp");
        } else if (srgb) {
            require(row[4] > 0 && row[4] < row[8] && row[8] < 255 && row[4] >= 90 && row[8] >= 210,
                    "EASU+RCAS ramp encoded to sRGB");
        } else {
            require(row[4] > 0 && row[4] < row[8] && row[8] < 255, "EASU+RCAS monotonic ramp");
        }
        require(row[5] == 0 && row[6] == 0 && row[7] == 255, "other channels preserved");
    }
    f.send(queue, "release");
    f.send(scaler, "release");
}
} // namespace

int main() {
    try {
        Fixture f;
        const auto device = f.call(metal::bridge::metal_library, "_MTLCreateSystemDefaultDevice");
        if (!device || !metal::bridge::find_device(f.objc, device)->features10.shaderStorageImageWriteWithoutFormat) {
            std::cout << "No Metal device with formatless storage image writes\n";
            return 77;
        }
        check(f, device, false);
        check(f, device, false, true);
        check(f, device, true);
    } catch (const std::exception& e) {
        std::cerr << "MetalFX scaler test: " << e.what() << '\n';
        return 1;
    }
}
