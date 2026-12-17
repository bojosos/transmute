#include "alchemy/darwin/metal/bridge.hpp"
#include "alchemy/gui/value_provider.hpp"
#include "alchemy/host/process.hpp"

#include "rcas.h"
#include "spatial.h"
#include "temporal.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <iostream>
#include <string>

namespace alchemy::metalfx {
namespace {

namespace bridge = metal::bridge;
namespace fmt = metal::pixel_format;
using Provider = gui::values::Provider;
using gui::fill::Address;
using transmute::CpuState;
using transmute::GuestMemory;
using Device = std::shared_ptr<metal::Device>;
using Texture = std::shared_ptr<metal::Texture>;
constexpr std::array<std::uint32_t, 3> workgroup{8, 8, 1};
constexpr float max_scale = 3.0F;

bool format_supported(const Device& device, std::uint32_t format, VkFormatFeatureFlags required) {
    const auto vk = device->texture_format(format);
    return vk != VK_FORMAT_UNDEFINED && (device->format_features(vk) & required) == required;
}

enum class ShaderKind { spatial, rcas, temporal };

void note_requested_backend() {
    static const bool logged = [] {
        const auto env = host::process::environment("ALCHEMY_METALFX_BACKEND");
        if (!env || env->empty() || *env == "auto" || *env == "builtin") return true;
        if (*env == "xess" || *env == "fsr") {
            std::cerr << "Alchemy MetalFX: ALCHEMY_METALFX_BACKEND=" << *env
                      << " requested, but no verified vendor SDK backend is compiled in "
                         "(configure ALCHEMY_XESS_INCLUDE / ALCHEMY_FFX_INCLUDE); using built-in EASU+RCAS/temporal scalers\n";
        } else {
            std::cerr << "Alchemy MetalFX: unknown ALCHEMY_METALFX_BACKEND='" << *env
                      << "'; using built-in scalers\n";
        }
        return true;
    }();
    (void)logged;
}

float rcas_sharpness_scale() {
    static const float scale = [] {
        constexpr float default_stops = 0.2F;
        if (const auto env = host::process::environment("ALCHEMY_METALFX_SHARPNESS"); env && !env->empty()) {
            char* end{};
            const float stops = std::strtof(env->c_str(), &end);
            if (end != env->c_str() && std::isfinite(stops)) {
                if (stops < 0.0F) return 0.0F;
                return std::exp2(-std::clamp(stops, 0.0F, 4.0F));
            }
        }
        return std::exp2(-default_stops);
    }();
    return scale;
}

bool supported(const Device& device, bool temporal) {
    constexpr auto sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    constexpr auto storage = VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT;
    if (!device || !device->features10.shaderStorageImageWriteWithoutFormat ||
        !format_supported(device, fmt::rgba8_unorm, sampled | storage) ||
        !format_supported(device, fmt::rgba16_float, sampled | storage)) return false;
    return !temporal || (format_supported(device, fmt::rg16_float, sampled) &&
                         format_supported(device, fmt::depth32_float, sampled));
}

std::shared_ptr<metal::ComputePipeline> make_pipeline(const Device& device, ShaderKind kind) {
    auto function = std::make_shared<msl::Function>();
    function->name = "main";
    function->stage = msl::Stage::kernel;
    const bool temporal = kind == ShaderKind::temporal;
    if (kind == ShaderKind::temporal) function->spirv.assign(std::begin(temporal_spirv), std::end(temporal_spirv));
    else if (kind == ShaderKind::rcas) function->spirv.assign(std::begin(rcas_spirv), std::end(rcas_spirv));
    else function->spirv.assign(std::begin(spatial_spirv), std::end(spatial_spirv));
    auto& r = function->reflection;
    r.stage = msl::Stage::kernel;
    r.argument_table = {0, msl::argument_table_binding, msl::DescriptorType::uniform_buffer, 1};
    r.argument_table_size = 8;
    for (std::uint32_t i = 0; i < (temporal ? 8U : 2U); ++i) {
        const bool write = i == 1 || i == 5;
        msl::TextureBinding texture;
        texture.index = i;
        texture.access = write ? msl::Access::write : msl::Access::read;
        texture.descriptor = {0, msl::texture_binding_base + i,
                              write ? msl::DescriptorType::storage_image : msl::DescriptorType::sampled_image, 1};
        r.textures.push_back(texture);
    }
    auto result = metal::ComputePipeline::create(device, std::make_shared<metal::ShaderFunction>(device, function));
    static_cast<void>(result->pipeline(workgroup, {}));
    return result;
}

// Matches Params in scaler.comp. All per-frame values are copied at encode
// time. A descriptor or its scaler may be released before command submission.
struct Params {
    std::uint32_t width{}, height{};
    float jitter_x{}, jitter_y{}, motion_x{1}, motion_y{1}, pre_exposure{1};
    std::uint32_t flags{};
    std::array<std::uint32_t, 2> color_origin{}, depth_origin{}, motion_origin{}, mask_origin{};
};
static_assert(sizeof(Params) == 64 && offsetof(Params, color_origin) == 32);

struct Scaler final : ObjectPayload {
    std::shared_ptr<metal::ComputePipeline> pipeline;
    std::shared_ptr<metal::ComputePipeline> rcas_pipeline;
    std::uint32_t input_width{}, input_height{}, output_width{}, output_height{};
    std::uint32_t color{}, output{}, depth{}, motion{}, mask{}, mode{};
    bool auto_exposure{};
    float min_scale{1}, max_content_scale{max_scale};
    std::mutex mutex;
    std::array<Texture, 2> history;
    Texture intermediate;
    Texture srgb_staging;
    unsigned next{};
    bool history_valid{};

    bool valid_content(std::uint32_t w, std::uint32_t h) const {
        if (!w || !h || w > input_width || h > input_height) return false;
        const float x = static_cast<float>(output_width) / static_cast<float>(w);
        const float y = static_cast<float>(output_height) / static_cast<float>(h);
        return x >= min_scale && y >= min_scale && x <= max_content_scale && y <= max_content_scale;
    }

    void encode(Provider& p, Address object, Address buffer) {
        const auto commands = bridge::recording_buffer(buffer);
        const auto& device = pipeline->device;
        if (commands->device != device) throw std::runtime_error("MetalFX: command buffer belongs to a different device");
        const auto texture = [&](const char* key, std::uint32_t format, std::uint32_t w, std::uint32_t h, bool write = false) {
            const auto t = bridge::texture_of_object_ptr(p.stored(object, key));
            if (!t || t->device != device || t->descriptor.type != metal::TextureType::type2d ||
                t->descriptor.pixel_format != format || t->descriptor.width != w || t->descriptor.height != h ||
                t->descriptor.sample_count != 1 || (!write && !t->view) ||
                (write && (srgb_staging ? !(t->image_usage & VK_IMAGE_USAGE_TRANSFER_DST_BIT) : !t->storage_view)))
                throw std::runtime_error(std::string("MetalFX: missing or incompatible ") + key);
            return t;
        };
        const auto width = static_cast<Address>(p.stored_integer(object, "inputContentWidth"));
        const auto height = static_cast<Address>(p.stored_integer(object, "inputContentHeight"));
        if (width > input_width || height > input_height ||
            !valid_content(static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)))
            throw std::runtime_error("MetalFX: invalid input content size");
        Params params;
        params.width = static_cast<std::uint32_t>(width);
        params.height = static_cast<std::uint32_t>(height);
        params.flags = mode;
        std::array<Texture, 8> images;
        images[0] = texture("colorTexture", color, input_width, input_height);
        images[1] = texture("outputTexture", output, output_width, output_height, true);
        const bool temporal = depth != 0;
        std::lock_guard lock(mutex);
        if (temporal) {
            const auto origin = [&](const char* x_key, const char* y_key) {
                const auto x = static_cast<Address>(p.stored_integer(object, x_key));
                const auto y = static_cast<Address>(p.stored_integer(object, y_key));
                if (x > input_width - width || y > input_height - height)
                    throw std::runtime_error("MetalFX: input content extends beyond its texture");
                return std::array{static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)};
            };
            params.color_origin = origin("colorContentOffsetX", "colorContentOffsetY");
            params.depth_origin = origin("depthContentOffsetX", "depthContentOffsetY");
            params.motion_origin = origin("motionContentOffsetX", "motionContentOffsetY");
            if (mask) params.mask_origin = origin("reactiveMaskContentOffsetX", "reactiveMaskContentOffsetY");
            images[2] = texture("depthTexture", depth, input_width, input_height);
            images[3] = texture("motionTexture", motion, input_width, input_height);
            images[4] = history[1 - next];
            images[5] = history[next];
            // Vulkan requires valid descriptors even on branches that don't
            // sample optional textures. The color image is always bound.
            images[6] = mask ? texture("reactiveMaskTexture", mask, input_width, input_height) : images[0];
            const bool exposure = p.stored(object, "exposureTexture") && !auto_exposure;
            images[7] = exposure ? texture("exposureTexture", fmt::r32_float, 1, 1) : images[0];
            const auto number = [&](const char* key) { return p.objc.send(object, key).s(0); };
            params.jitter_x = number("jitterOffsetX");
            params.jitter_y = number("jitterOffsetY");
            params.motion_x = number("motionVectorScaleX");
            params.motion_y = number("motionVectorScaleY");
            params.pre_exposure = number("preExposure");
            if (!std::isfinite(params.pre_exposure) || params.pre_exposure <= 0 ||
                !std::isfinite(params.jitter_x) || !std::isfinite(params.jitter_y) ||
                !std::isfinite(params.motion_x) || !std::isfinite(params.motion_y))
                throw std::runtime_error("MetalFX: invalid exposure, jitter or motion scale");
            params.flags = (history_valid && !p.stored_integer(object, "reset") ? 1U : 0U) |
                           (p.stored_integer(object, "depthReversed") ? 2U : 0U) |
                           (exposure ? 4U : 0U) | (auto_exposure ? 8U : 0U) | (mask ? 16U : 0U);
        }
        const unsigned count = temporal ? 8 : 2;
        for (unsigned i = 0; i < count; ++i)
            if (i != 1 && images[i]->image == images[1]->image)
                throw std::runtime_error("MetalFX: output aliases an input");
        const auto output_texture = images[1];
        const auto final_write = srgb_staging ? srgb_staging : output_texture;
        if (srgb_staging) params.flags |= 32U;
        // Metal's fence boundary is provided by begin_compute's full barrier
        // on the same single Vulkan queue as the other Metal encoders.
        if (temporal) {
            images[1] = final_write;
            commands->begin_compute(false);
            commands->set_compute_pipeline(pipeline);
            commands->set_bytes(metal::Stage::kernel, 0, {reinterpret_cast<const std::uint8_t*>(&params), sizeof(params)});
            for (unsigned i = 0; i < count; ++i) commands->set_texture(metal::Stage::kernel, i, images[i]);
            commands->dispatch_threads({output_width, output_height, 1}, workgroup);
            commands->end_encoding();
        } else {
            // Pass 1: EASU into rgba16f working-space intermediate (no sRGB bit yet).
            Params easu_params = params;
            easu_params.flags &= ~32U;
            commands->begin_compute(false);
            commands->set_compute_pipeline(pipeline);
            commands->set_bytes(metal::Stage::kernel, 0, {reinterpret_cast<const std::uint8_t*>(&easu_params), sizeof(easu_params)});
            commands->set_texture(metal::Stage::kernel, 0, images[0]);
            commands->set_texture(metal::Stage::kernel, 1, intermediate);
            commands->dispatch_threads({output_width, output_height, 1}, workgroup);
            commands->end_encoding();
            // Pass 2: RCAS sharpening + inverse tone map + optional sRGB encode.
            Params rcas_params = params;
            rcas_params.pre_exposure = rcas_sharpness_scale();
            commands->begin_compute(false);
            commands->set_compute_pipeline(rcas_pipeline);
            commands->set_bytes(metal::Stage::kernel, 0, {reinterpret_cast<const std::uint8_t*>(&rcas_params), sizeof(rcas_params)});
            commands->set_texture(metal::Stage::kernel, 0, intermediate);
            commands->set_texture(metal::Stage::kernel, 1, final_write);
            commands->dispatch_threads({output_width, output_height, 1}, workgroup);
            commands->end_encoding();
        }
        if (srgb_staging) {
            commands->begin_blit();
            commands->copy_texture_all(srgb_staging, output_texture);
            commands->end_encoding();
        }
        if (temporal) {
            next ^= 1U;
            history_valid = true;
        }
    }
};

Address create(Provider& p, Address cls, bool temporal, Address descriptor, Address device_object) {
    const auto device = bridge::find_device(p.objc, device_object);
    if (!supported(device, temporal)) return 0;
    const auto get = [&](const char* key) {
        const auto value = p.stored_integer(descriptor, key);
        return value < 0 || value > UINT32_MAX ? UINT32_MAX : static_cast<std::uint32_t>(value);
    };
    auto s = std::make_shared<Scaler>();
    s->input_width = get("inputWidth");
    s->input_height = get("inputHeight");
    s->output_width = get("outputWidth");
    s->output_height = get("outputHeight");
    s->color = get("colorTextureFormat");
    s->output = get("outputTextureFormat");
    s->mode = get("colorProcessingMode");
    const auto color_format = [](std::uint32_t f) {
        return f == fmt::rgba8_unorm || f == fmt::bgra8_unorm || f == fmt::rgba8_unorm_srgb ||
               f == fmt::bgra8_unorm_srgb || f == fmt::rgba16_float ||
               f == fmt::rgba32_float || f == fmt::rgb10a2_unorm || f == fmt::rg11b10_float;
    };
    const bool srgb = s->output == fmt::rgba8_unorm_srgb || s->output == fmt::bgra8_unorm_srgb;
    const auto storage_format = srgb ? metal::srgb_partner(s->output) : s->output;
    constexpr auto sampled = VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT;
    if (!color_format(s->color) || !color_format(s->output) || s->mode > 2 ||
        !format_supported(device, s->color, sampled) ||
        !format_supported(device, storage_format, VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) ||
        (srgb && !format_supported(device, s->output, VK_FORMAT_FEATURE_TRANSFER_DST_BIT)) ||
        s->output_width > device->profile().max_texture_2d || s->output_height > device->profile().max_texture_2d ||
        !s->valid_content(s->input_width, s->input_height)) return 0;
    if (temporal) {
        s->depth = get("depthTextureFormat");
        s->motion = get("motionTextureFormat");
        s->auto_exposure = get("autoExposureEnabled") != 0;
        if ((s->depth != fmt::depth32_float && s->depth != fmt::depth16_unorm && s->depth != fmt::r32_float &&
             s->depth != fmt::depth32_float_stencil8 && s->depth != fmt::depth24_unorm_stencil8) ||
            (s->motion != fmt::rg16_float && s->motion != fmt::rg32_float && s->motion != fmt::rg16_snorm) ||
            !format_supported(device, s->depth, sampled) || !format_supported(device, s->motion, sampled)) return 0;
        if (get("reactiveMaskTextureEnabled")) {
            s->mask = get("reactiveMaskTextureFormat");
            if ((s->mask != fmt::r8_unorm && s->mask != fmt::r16_float) || !format_supported(device, s->mask, sampled)) return 0;
        }
        if (get("inputContentPropertiesEnabled")) {
            s->min_scale = p.objc.send(descriptor, "inputContentMinScale").s(0);
            s->max_content_scale = p.objc.send(descriptor, "inputContentMaxScale").s(0);
            if (!(s->min_scale >= 1 && s->min_scale <= s->max_content_scale && s->max_content_scale <= max_scale)) return 0;
        }
    }
    try {
        note_requested_backend();
        s->pipeline = make_pipeline(device, temporal ? ShaderKind::temporal : ShaderKind::spatial);
        metal::TextureDescriptor d;
        d.width = s->output_width;
        d.height = s->output_height;
        d.options.storage = metal::StorageMode::private_;
        if (srgb) {
            d.pixel_format = storage_format;
            d.usage = metal::texture_usage::shader_write;
            s->srgb_staging = metal::Texture::create(device, d);
        }
        if (temporal) {
            d.pixel_format = fmt::rgba16_float;
            d.usage = metal::texture_usage::shader_read | metal::texture_usage::shader_write;
            for (auto& frame : s->history) frame = metal::Texture::create(device, d);
        } else {
            s->rcas_pipeline = make_pipeline(device, ShaderKind::rcas);
            d.pixel_format = fmt::rgba16_float;
            d.usage = metal::texture_usage::shader_read | metal::texture_usage::shader_write;
            s->intermediate = metal::Texture::create(device, d);
        }
    } catch (const std::runtime_error& error) {
        std::cerr << "Alchemy MetalFX: scaler creation failed: " << error.what() << '\n';
        return 0;
    }
    const auto object = p.create(cls);
    static_cast<void>(p.objc.host_state<Scaler>(object, [&] { return s; }));
    p.store(object, "device", device_object);
    p.store_integer(object, "inputContentWidth", s->input_width);
    p.store_integer(object, "inputContentHeight", s->input_height);
    if (temporal) {
        CallRegs regs{};
        regs.set_s(0, 1.0F);
        for (const auto* setter : {"setMotionVectorScaleX:", "setMotionVectorScaleY:", "setPreExposure:"})
            static_cast<void>(p.objc.send(object, setter, regs));
    }
    return object;
}
} // namespace

void install_scaler(Provider& p, Address descriptor, std::string_view factory, bool temporal) {
    const auto name = temporal ? "MTLFXTemporalScaler" : "MTLFXSpatialScaler";
    const auto cls = p.cls(gui::fill::libobjc, std::string("Alchemy") + name, "NSObject");
    p.objc.add_native_protocol(cls, name);
    p.objc.add_native_protocol(cls, std::string(name) + "Base");
    p.method(descriptor, "supportsDevice:", [&p, temporal](CpuState& s, GuestMemory&) {
        s.x[0] = supported(bridge::find_device(p.objc, s.x[2]), temporal);
    }, true, "B@:@");
    p.method(descriptor, std::string(factory) + ":", [&p, cls, temporal](CpuState& s, GuestMemory&) {
        s.x[0] = create(p, cls, temporal, s.x[0], s.x[2]);
    }, false, "@@:@");
    p.method(descriptor, std::string(factory) + ":compiler:", [&p, cls, temporal](CpuState& s, GuestMemory&) {
        s.x[0] = s.x[3] ? 0 : create(p, cls, temporal, s.x[0], s.x[2]);
    }, false, "@@:@@");
    p.method(cls, "device", [&p](CpuState& s, GuestMemory&) { s.x[0] = p.stored(s.x[0], "device"); });
    const auto property = [&](const char* key, std::uint32_t Scaler::*member) {
        p.method(cls, key, [&p, member](CpuState& s, GuestMemory&) {
            s.x[0] = p.objc.host_state<Scaler>(s.x[0]).get()->*member;
        }, false, "Q@:");
    };
    property("inputWidth", &Scaler::input_width);
    property("inputHeight", &Scaler::input_height);
    property("outputWidth", &Scaler::output_width);
    property("outputHeight", &Scaler::output_height);
    property("colorTextureFormat", &Scaler::color);
    property("outputTextureFormat", &Scaler::output);
    const auto usage = [&](const char* key, Address value) {
        p.method(cls, key, [value](CpuState& s, GuestMemory&) { s.x[0] = value; }, false, "Q@:");
    };
    usage("colorTextureUsage", metal::texture_usage::shader_read);
    p.method(cls, "outputTextureUsage", [&p](CpuState& s, GuestMemory&) {
        s.x[0] = p.objc.host_state<Scaler>(s.x[0])->srgb_staging
            ? metal::texture_usage::render_target : metal::texture_usage::shader_write;
    }, false, "Q@:");
    p.integer_properties(cls, {"inputContentWidth", "inputContentHeight"});
    p.object_properties(cls, {"colorTexture", "outputTexture", "fence"});
    p.cleanup_on_dealloc(cls);
    if (temporal) {
        p.method(descriptor, "supportedInputContentMinScaleForDevice:", [](CpuState& s, GuestMemory&) {
            bridge::return_single(s, 1.0F);
        }, true, "f@:@");
        p.method(descriptor, "supportedInputContentMaxScaleForDevice:", [&p](CpuState& s, GuestMemory&) {
            bridge::return_single(s, supported(bridge::find_device(p.objc, s.x[2]), true) ? max_scale : 1.0F);
        }, true, "f@:@");
        property("depthTextureFormat", &Scaler::depth);
        property("motionTextureFormat", &Scaler::motion);
        property("reactiveMaskTextureFormat", &Scaler::mask);
        usage("depthTextureUsage", metal::texture_usage::shader_read);
        usage("motionTextureUsage", metal::texture_usage::shader_read);
        usage("reactiveMaskTextureUsage", metal::texture_usage::shader_read);
        usage("reactiveTextureUsage", metal::texture_usage::shader_read);
        p.method(cls, "inputContentMinScale", [&p](CpuState& s, GuestMemory&) {
            bridge::return_single(s, p.objc.host_state<Scaler>(s.x[0])->min_scale);
        }, false, "f@:");
        p.method(cls, "inputContentMaxScale", [&p](CpuState& s, GuestMemory&) {
            bridge::return_single(s, p.objc.host_state<Scaler>(s.x[0])->max_content_scale);
        }, false, "f@:");
        p.object_properties(cls, {"depthTexture", "motionTexture", "exposureTexture", "reactiveMaskTexture"});
        p.integer_properties(cls, {"reset", "depthReversed", "colorContentOffsetX", "colorContentOffsetY",
                                   "depthContentOffsetX", "depthContentOffsetY", "motionContentOffsetX", "motionContentOffsetY",
                                   "reactiveMaskContentOffsetX", "reactiveMaskContentOffsetY"});
        p.method(cls, "isDepthReversed", [&p](CpuState& s, GuestMemory&) {
            s.x[0] = p.stored_integer(s.x[0], "depthReversed") != 0;
        }, false, "B@:");
        p.real_properties(cls, {"preExposure", "jitterOffsetX", "jitterOffsetY", "motionVectorScaleX", "motionVectorScaleY"}, true);
    } else {
        property("colorProcessingMode", &Scaler::mode);
    }
    p.method(cls, "encodeToCommandBuffer:", [&p](CpuState& s, GuestMemory&) {
        p.objc.host_state<Scaler>(s.x[0])->encode(p, s.x[0], s.x[2]);
    }, false, "v@:@");
}

} // namespace alchemy::metalfx
