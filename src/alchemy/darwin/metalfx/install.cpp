#include "alchemy/darwin/metalfx/install.hpp"
#include "alchemy/gui/value_provider.hpp"

#include <cctype>
#include <string>

namespace alchemy::metalfx {
#ifdef ALCHEMY_METALFX_SCALERS
void install_scaler(gui::values::Provider& provider, std::uint64_t descriptor, std::string_view factory, bool temporal);
#endif
namespace {

namespace fill = gui::fill;
using fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;

constexpr std::string_view metal_fx = "/System/Library/Frameworks/MetalFX.framework/Versions/A/MetalFX";

class Provider final : public gui::values::Provider {
public:
    using gui::values::Provider::Provider;
    void install();

private:
    // A descriptor class: its integer (MTLPixelFormat, NSUInteger, enum, BOOL)
    // properties with `is<Name>` getters for the BOOL ones, single-precision
    // float properties, support queries and factory methods.
    Address descriptor(std::string_view name, std::initializer_list<std::string_view> integers,
                       std::initializer_list<std::string_view> booleans, std::initializer_list<std::string_view> floats,
                       std::string_view factory);
};

Address Provider::descriptor(std::string_view name, std::initializer_list<std::string_view> integers,
                             std::initializer_list<std::string_view> booleans, std::initializer_list<std::string_view> floats,
                             std::string_view factory) {
    const auto target = cls(metal_fx, name, "NSObject");
    integer_properties(target, integers);
    integer_properties(target, booleans);
    for (const auto boolean : booleans) {
        std::string getter = "is" + std::string(boolean);
        getter[2] = static_cast<char>(std::toupper(static_cast<unsigned char>(getter[2])));
        method(target, getter, [this, key = std::string(boolean)](CpuState& s, GuestMemory&) {
            s.x[0] = stored_integer(s.x[0], key) != 0;
        }, false, "B@:");
    }
    if (floats.size()) real_properties(target, floats, true);
    cleanup_on_dealloc(target);
    method(target, "supportsMetal4FX:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true, "B@:@");
    const bool temporal = name == "MTLFXTemporalScalerDescriptor";
#ifdef ALCHEMY_METALFX_SCALERS
    if (temporal || name == "MTLFXSpatialScalerDescriptor") {
        install_scaler(*this, target, factory, temporal);
        return target;
    }
#endif
    if (temporal) {
        for (const auto selector : {"supportedInputContentMinScaleForDevice:", "supportedInputContentMaxScaleForDevice:"})
            method(target, selector, [](CpuState& s, GuestMemory&) { fill::return_real32(s, 1.0F); }, true, "f@:@");
    }
    method(target, "supportsDevice:", [](CpuState& s, GuestMemory&) { s.x[0] = 0; }, true, "B@:@");
    const auto nil = [](CpuState& s, GuestMemory&) { s.x[0] = 0; };
    method(target, std::string(factory) + ":", nil, false, "@@:@");
    method(target, std::string(factory) + ":compiler:", nil, false, "@@:@@");
    return target;
}

void Provider::install() {
    ProcessContext::add_provider_library(std::string(metal_fx));
    descriptor("MTLFXSpatialScalerDescriptor",
               {"colorTextureFormat", "outputTextureFormat", "inputWidth", "inputHeight", "outputWidth", "outputHeight",
                "colorProcessingMode"},
               {}, {}, "newSpatialScalerWithDevice");
    descriptor("MTLFXTemporalScalerDescriptor",
        {"colorTextureFormat", "depthTextureFormat", "motionTextureFormat", "outputTextureFormat", "reactiveMaskTextureFormat",
         "inputWidth", "inputHeight", "outputWidth", "outputHeight"},
        {"autoExposureEnabled", "requiresSynchronousInitialization", "inputContentPropertiesEnabled",
         "reactiveMaskTextureEnabled"},
        {"inputContentMinScale", "inputContentMaxScale"}, "newTemporalScalerWithDevice");
    descriptor("MTLFXTemporalDenoisedScalerDescriptor",
               {"colorTextureFormat", "depthTextureFormat", "motionTextureFormat", "outputTextureFormat", "inputWidth",
                "inputHeight", "outputWidth", "outputHeight"},
               {"autoExposureEnabled", "requiresSynchronousInitialization"}, {}, "newTemporalDenoisedScalerWithDevice");
    descriptor("MTLFXFrameInterpolatorDescriptor",
               {"colorTextureFormat", "depthTextureFormat", "motionTextureFormat", "outputTextureFormat", "inputWidth",
                "inputHeight", "outputWidth", "outputHeight"},
               {}, {}, "newFrameInterpolatorWithDevice");
}

} // namespace

void install_metalfx(gui::InstallContext& context) { std::make_shared<Provider>(context)->install(); }

} // namespace alchemy::metalfx
