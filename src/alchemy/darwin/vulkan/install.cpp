#include "alchemy/darwin/vulkan/install.hpp"

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_METAL_EXT 1
#endif
#ifndef VK_USE_PLATFORM_MACOS_MVK
#define VK_USE_PLATFORM_MACOS_MVK 1
#endif
#ifndef VK_ENABLE_BETA_EXTENSIONS
#define VK_ENABLE_BETA_EXTENSIONS 1
#endif
#include <vulkan/vulkan.h>

// Vulkan-Headers >= 1.4.365 may omit beta VK_KHR_portability_subset declarations;
// keep the ABI-stable MoltenVK portability-subset structs available regardless of SDK version.
#ifndef VK_KHR_PORTABILITY_SUBSET_SPEC_VERSION
constexpr VkStructureType kAlchemyStypePortabilitySubsetFeatures = static_cast<VkStructureType>(1000163000);
constexpr VkStructureType kAlchemyStypePortabilitySubsetProperties = static_cast<VkStructureType>(1000163001);
struct VkPhysicalDevicePortabilitySubsetFeaturesKHR {
    VkStructureType sType;
    void* pNext;
    VkBool32 constantAlphaColorBlendFactors;
    VkBool32 events;
    VkBool32 imageViewFormatReinterpretation;
    VkBool32 imageViewFormatSwizzle;
    VkBool32 imageView2DOn3DImage;
    VkBool32 multisampleArrayImage;
    VkBool32 mutableComparisonSamplers;
    VkBool32 pointPolygons;
    VkBool32 samplerMipLodBias;
    VkBool32 separateStencilMaskRef;
    VkBool32 shaderSampleRateInterpolationFunctions;
    VkBool32 tessellationIsolines;
    VkBool32 tessellationPointMode;
    VkBool32 triangleFans;
    VkBool32 vertexAttributeAccessBeyondStride;
};
struct VkPhysicalDevicePortabilitySubsetPropertiesKHR {
    VkStructureType sType;
    void* pNext;
    uint32_t minVertexInputBindingStrideAlignment;
};
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR kAlchemyStypePortabilitySubsetFeatures
#define VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_PROPERTIES_KHR kAlchemyStypePortabilitySubsetProperties
#endif

#include "alchemy/darwin/quartzcore/quartzcore.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/fx/fx_engine.hpp"
#include "alchemy/gui/window_server.hpp"
#include "alchemy/host/gpu.hpp"
#include "alchemy/host/process.hpp"
#include "alchemy/objc_runtime.hpp"
#include "alchemy/process_context.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace alchemy::vulkan {
namespace {

using transmute::CpuState;
using transmute::GuestMemory;

struct VkFunctionSpec {
    const char* name;
    const char* sig;
    std::uint8_t flags; // 1 = direct export, 2 = global command
};

constexpr std::uint8_t kFlagDirect = 1;
constexpr std::uint8_t kFlagGlobal = 2;

#define VK_FN(name, sig, flags) VkFunctionSpec{name, sig, static_cast<std::uint8_t>(flags)},
constexpr VkFunctionSpec kVkFunctions[] = {
#include "alchemy/darwin/vulkan/vk_functions.inc"
};
#undef VK_FN

constexpr std::size_t kVkFunctionCount = sizeof(kVkFunctions) / sizeof(kVkFunctions[0]);

const VkFunctionSpec* find_spec(std::string_view name) noexcept {
    std::size_t lo = 0, hi = kVkFunctionCount;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const int cmp = std::string_view(kVkFunctions[mid].name).compare(name);
        if (cmp == 0) return &kVkFunctions[mid];
        if (cmp < 0) lo = mid + 1;
        else hi = mid;
    }
    return nullptr;
}

// ---- Test seams & passthrough matcher ----
std::mutex& seam_mutex() { static std::mutex m; return m; }
std::optional<bool>& passthrough_override() { static std::optional<bool> v; return v; }
std::atomic<void*>& mock_loader_ptr() { static std::atomic<void*> p{nullptr}; return p; }

bool passthrough_enabled() {
    {
        std::lock_guard lock(seam_mutex());
        if (passthrough_override().has_value()) return *passthrough_override();
    }
    const auto env = host::process::environment("ALCHEMY_MOLTENVK_PASSTHROUGH");
    if (!env) return true;
    return !(*env == "0" || *env == "false" || *env == "FALSE" || *env == "off" || *env == "OFF" || *env == "no");
}

std::string ascii_lower_slashes(std::string_view raw) {
    std::string out(raw);
    for (char& c : out) {
        if (c == '\\') c = '/';
        else if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return out;
}

bool match_framework_tail(std::string_view lower, std::string_view fw_name) {
    // Matches "<fw>.framework/<fw>" or "<fw>.framework/versions/<ver>/<fw>" at start or after '/'.
    const std::string needle = std::string(fw_name) + ".framework/";
    std::size_t pos = lower.find(needle);
    while (pos != std::string_view::npos) {
        if (pos == 0 || lower[pos - 1] == '/') {
            const std::string_view tail = lower.substr(pos + needle.size());
            if (tail == fw_name) return true;
            if (tail.starts_with("versions/")) {
                const auto rest = tail.substr(9);
                const auto slash = rest.find('/');
                if (slash != std::string_view::npos && slash > 0 && rest.substr(slash + 1) == fw_name) return true;
            }
        }
        pos = lower.find(needle, pos + 1);
    }
    return false;
}

bool match_vulkan_dylib_leaf(std::string_view leaf) {
    if (leaf == "libmoltenvk.dylib" || leaf == "libvulkan.dylib" || leaf == "libvulkan.1.dylib") return true;
    if (leaf.starts_with("libvulkan.1.") && leaf.ends_with(".dylib") && leaf.size() > 18) {
        const std::string_view middle = leaf.substr(12, leaf.size() - 18);
        bool any_digit = false;
        for (char c : middle) {
            if (c >= '0' && c <= '9') any_digit = true;
            else if (c != '.') return false;
        }
        return any_digit && middle.front() != '.' && middle.back() != '.';
    }
    return false;
}

// ---- Exact ARM64 Darwin -> host x64 Vulkan C ABI marshalling ----
struct MarshalledArgs {
    std::array<std::uint64_t, 16> slot{};
    std::array<float, 4> flt{};
    std::size_t arg_count{};
    std::size_t flt_count{};
};

std::uint64_t align_up(std::uint64_t value, std::uint64_t align) noexcept {
    return (value + align - 1) & ~(align - 1);
}

MarshalledArgs read_guest_args(std::string_view params, const CpuState& s, const GuestMemory& m) {
    MarshalledArgs out{};
    std::size_t gpr = 0;
    std::size_t fpr = 0;
    std::uint64_t stack_off = 0;
    out.arg_count = params.size();

    for (std::size_t i = 0; i < params.size() && i < out.slot.size(); ++i) {
        const char code = params[i];
        if (code == 'f') {
            float fv = 0.0f;
            if (fpr < 8) {
                fv = std::bit_cast<float>(static_cast<std::uint32_t>(s.v[fpr++][0]));
            } else {
                stack_off = align_up(stack_off, 4);
                fv = std::bit_cast<float>(m.read32(s.sp + stack_off));
                stack_off += 4;
            }
            if (out.flt_count < out.flt.size()) out.flt[out.flt_count++] = fv;
            out.slot[i] = std::bit_cast<std::uint32_t>(fv);
        } else if (code == 'A') {
            // Consume guest VkAllocationCallbacks* slot, force nullptr for host safety.
            if (gpr < 8) ++gpr;
            else { stack_off = align_up(stack_off, 8); stack_off += 8; }
            out.slot[i] = 0;
        } else if (code == 'S') {
            std::uint16_t sv = 0;
            if (gpr < 8) sv = static_cast<std::uint16_t>(s.x[gpr++]);
            else {
                stack_off = align_up(stack_off, 2);
                sv = static_cast<std::uint16_t>(
                    static_cast<std::uint16_t>(m.read8(s.sp + stack_off))
                    | (static_cast<std::uint16_t>(m.read8(s.sp + stack_off + 1)) << 8));
                stack_off += 2;
            }
            out.slot[i] = sv;
        } else if (code == 'i') {
            std::int32_t iv = 0;
            if (gpr < 8) iv = static_cast<std::int32_t>(s.x[gpr++]);
            else { stack_off = align_up(stack_off, 4); iv = static_cast<std::int32_t>(m.read32(s.sp + stack_off)); stack_off += 4; }
            out.slot[i] = static_cast<std::uint64_t>(static_cast<std::int64_t>(iv));
        } else if (code == 'I') {
            std::uint32_t uv = 0;
            if (gpr < 8) uv = static_cast<std::uint32_t>(s.x[gpr++]);
            else { stack_off = align_up(stack_off, 4); uv = m.read32(s.sp + stack_off); stack_off += 4; }
            out.slot[i] = uv;
        } else { // 'p' or 'q'
            std::uint64_t qv = 0;
            if (gpr < 8) qv = s.x[gpr++];
            else { stack_off = align_up(stack_off, 8); qv = m.read64(s.sp + stack_off); stack_off += 8; }
            out.slot[i] = qv;
        }
    }
    return out;
}

template <typename R>
R call_int_args(void* fn, const std::array<std::uint64_t, 16>& a, std::size_t n) {
    using S = std::uint64_t;
    switch (n) {
    case 0:  return reinterpret_cast<R(VKAPI_PTR*)()>(fn)();
    case 1:  return reinterpret_cast<R(VKAPI_PTR*)(S)>(fn)(a[0]);
    case 2:  return reinterpret_cast<R(VKAPI_PTR*)(S,S)>(fn)(a[0],a[1]);
    case 3:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S)>(fn)(a[0],a[1],a[2]);
    case 4:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S)>(fn)(a[0],a[1],a[2],a[3]);
    case 5:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4]);
    case 6:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5]);
    case 7:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6]);
    case 8:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7]);
    case 9:  return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8]);
    case 10: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9]);
    case 11: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10]);
    case 12: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10],a[11]);
    case 13: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10],a[11],a[12]);
    case 14: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10],a[11],a[12],a[13]);
    default: return reinterpret_cast<R(VKAPI_PTR*)(S,S,S,S,S,S,S,S,S,S,S,S,S,S,S)>(fn)(a[0],a[1],a[2],a[3],a[4],a[5],a[6],a[7],a[8],a[9],a[10],a[11],a[12],a[13],a[14]);
    }
}

void invoke_spec(const VkFunctionSpec& spec, void* fn, CpuState& s, GuestMemory& m) {
    const std::string_view sig(spec.sig);
    const char ret = sig[0];
    const std::string_view params = sig.substr(1);
    const auto args = read_guest_args(params, s, m);

    if (args.flt_count > 0) {
        using S = std::uint64_t;
        if (sig == "vpf") {
            reinterpret_cast<void(VKAPI_PTR*)(S, float)>(fn)(args.slot[0], args.flt[0]);
            return;
        }
        if (sig == "vpff") {
            reinterpret_cast<void(VKAPI_PTR*)(S, float, float)>(fn)(args.slot[0], args.flt[0], args.flt[1]);
            return;
        }
        if (sig == "vpfff") {
            reinterpret_cast<void(VKAPI_PTR*)(S, float, float, float)>(fn)(args.slot[0], args.flt[0], args.flt[1], args.flt[2]);
            return;
        }
        if (sig == "vppf") {
            reinterpret_cast<void(VKAPI_PTR*)(S, S, float)>(fn)(args.slot[0], args.slot[1], args.flt[0]);
            return;
        }
        throw std::runtime_error(std::string("Alchemy Vulkan: unsupported float signature ") + spec.sig + " for " + spec.name);
    }

    switch (ret) {
    case 'v':
        call_int_args<void>(fn, args.slot, args.arg_count);
        break;
    case 'i': {
        const std::int32_t r = call_int_args<std::int32_t>(fn, args.slot, args.arg_count);
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(r));
        break;
    }
    case 'I': {
        const std::uint32_t r = call_int_args<std::uint32_t>(fn, args.slot, args.arg_count);
        s.x[0] = r;
        break;
    }
    default: // 'q' or 'p'
        s.x[0] = call_int_args<std::uint64_t>(fn, args.slot, args.arg_count);
        break;
    }
}

// ---- Debug callback trampolines (host -> guest safe) ----
struct DebugUtilsTrampolineData {
    std::uint64_t guest_pfn{};
    void* guest_user_data{};
};

VKAPI_ATTR VkBool32 VKAPI_CALL debug_utils_trampoline(
    VkDebugUtilsMessageSeverityFlagBitsEXT severity,
    VkDebugUtilsMessageTypeFlagsEXT types,
    const VkDebugUtilsMessengerCallbackDataEXT* callback_data,
    void* user_data) {
    const auto* data = static_cast<const DebugUtilsTrampolineData*>(user_data);
    if (!data || !data->guest_pfn) return VK_FALSE;
    if (auto* fx = transmute::FxEngine::current()) {
        const std::array<std::uint64_t, 4> args{
            static_cast<std::uint64_t>(severity),
            static_cast<std::uint64_t>(types),
            reinterpret_cast<std::uint64_t>(callback_data),
            reinterpret_cast<std::uint64_t>(data->guest_user_data),
        };
        return static_cast<VkBool32>(EngineAdapter(*fx).call(data->guest_pfn, args));
    }
    if (callback_data && callback_data->pMessage) {
        std::cerr << "alchemy vulkan [driver-thread]: " << callback_data->pMessage << '\n';
    }
    return VK_FALSE;
}

struct DebugReportTrampolineData {
    std::uint64_t guest_pfn{};
    void* guest_user_data{};
};

VKAPI_ATTR VkBool32 VKAPI_CALL debug_report_trampoline(
    VkDebugReportFlagsEXT flags,
    VkDebugReportObjectTypeEXT object_type,
    uint64_t object,
    size_t location,
    int32_t message_code,
    const char* layer_prefix,
    const char* message,
    void* user_data) {
    const auto* data = static_cast<const DebugReportTrampolineData*>(user_data);
    if (!data || !data->guest_pfn) return VK_FALSE;
    if (auto* fx = transmute::FxEngine::current()) {
        const std::array<std::uint64_t, 8> args{
            static_cast<std::uint64_t>(flags),
            static_cast<std::uint64_t>(object_type),
            object,
            static_cast<std::uint64_t>(location),
            static_cast<std::uint64_t>(static_cast<std::int64_t>(message_code)),
            reinterpret_cast<std::uint64_t>(layer_prefix),
            reinterpret_cast<std::uint64_t>(message),
            reinterpret_cast<std::uint64_t>(data->guest_user_data),
        };
        return static_cast<VkBool32>(EngineAdapter(*fx).call(data->guest_pfn, args));
    }
    if (message) {
        std::cerr << "alchemy vulkan [driver-thread]: " << message << '\n';
    }
    return VK_FALSE;
}

// ---- Extension filtering rules ----
bool is_hidden_instance_extension(std::string_view name) {
    return name == "VK_KHR_win32_surface" || name == "VK_KHR_xcb_surface" ||
           name == "VK_KHR_xlib_surface" || name == "VK_KHR_wayland_surface" ||
           name == "VK_EXT_acquire_xlib_display" || name == "VK_LUNARG_direct_driver_loading";
}

bool is_hidden_device_extension(std::string_view name) {
    return name.find("_win32") != std::string_view::npos ||
           name == "VK_EXT_full_screen_exclusive" ||
           name == "VK_KHR_external_memory_fd" ||
           name == "VK_KHR_external_semaphore_fd" ||
           name == "VK_KHR_external_fence_fd" ||
           name == "VK_EXT_external_memory_dma_buf" ||
           name == "VK_EXT_image_drm_format_modifier" ||
           name == "VK_EXT_device_memory_report" ||
           name == "VK_EXT_metal_objects" ||
           name == "VK_EXT_external_memory_metal" ||
           name == "VK_KHR_portability_subset";
}

// ---- Main Vulkan Passthrough Provider ----
class VulkanProvider final : public std::enable_shared_from_this<VulkanProvider> {
public:
    explicit VulkanProvider(gui::InstallContext& ctx)
        : process_(ctx.process), objc_(ctx.objc) {}

    void install();

private:
    ProcessContext& process_;
    ObjcRuntime& objc_;

    std::mutex mutex_;
    std::vector<VkInstance> instances_;
    std::map<VkInstance, PFN_vkGetDeviceProcAddr> instance_gdpa_;
    std::map<VkDevice, VkInstance> device_to_instance_;
    std::map<VkDebugUtilsMessengerEXT, std::unique_ptr<DebugUtilsTrampolineData>> debug_utils_data_;
    std::map<VkDebugReportCallbackEXT, std::unique_ptr<DebugReportTrampolineData>> debug_report_data_;
    std::map<std::pair<void*, const VkFunctionSpec*>, std::uint64_t> thunk_cache_;
    std::vector<std::uint64_t> dynamic_thunks_;
    std::map<std::string, std::uint64_t, std::less<>> special_exports_;
    std::set<std::string> unknown_logged_;
    bool torn_down_{};

    PFN_vkGetInstanceProcAddr host_gipa() const {
        if (void* mock = mock_loader_ptr().load(std::memory_order_acquire)) {
            return reinterpret_cast<PFN_vkGetInstanceProcAddr>(mock);
        }
        const auto res = host::gpu::vulkan_get_instance_proc_addr();
        return res ? reinterpret_cast<PFN_vkGetInstanceProcAddr>(*res) : nullptr;
    }

    VkInstance primary_instance() {
        std::lock_guard lock(mutex_);
        return instances_.empty() ? VK_NULL_HANDLE : instances_.back();
    }

    std::uint64_t get_or_make_thunk(void* host_fn, const VkFunctionSpec* spec) {
        if (!host_fn || !spec) return 0;
        std::lock_guard lock(mutex_);
        if (torn_down_) return 0;
        const auto key = std::make_pair(host_fn, spec);
        if (const auto it = thunk_cache_.find(key); it != thunk_cache_.end()) return it->second;
        const auto addr = process_.main_engine().register_guest_call([host_fn, spec](CpuState& s, GuestMemory& m) {
            invoke_spec(*spec, host_fn, s, m);
        });
        thunk_cache_.emplace(key, addr);
        dynamic_thunks_.push_back(addr);
        return addr;
    }

    std::uint64_t resolve_proc(VkInstance instance, VkDevice device, std::string_view name) {
        if (name.empty()) return 0;
        {
            std::lock_guard lock(mutex_);
            if (const auto it = special_exports_.find(name); it != special_exports_.end()) {
                // Verify special extension commands are actually supported or synthesized.
                if (name == "vkCreateMetalSurfaceEXT" || name == "vkCreateMacOSSurfaceMVK") {
                    if (!instance) return 0;
                    if (!host_gipa()) return 0;
                } else if (name == "vkCreateDebugUtilsMessengerEXT" || name == "vkDestroyDebugUtilsMessengerEXT" ||
                           name == "vkCreateDebugReportCallbackEXT" || name == "vkDestroyDebugReportCallbackEXT") {
                    if (!instance) return 0;
                    const auto gipa = host_gipa();
                    if (!gipa || !gipa(instance, std::string(name).c_str())) return 0;
                }
                return it->second;
            }
        }
        const auto gipa = host_gipa();
        if (!gipa) return 0;
        const std::string zname(name);
        void* host_fn = nullptr;
        if (device) {
            PFN_vkGetDeviceProcAddr gdpa = nullptr;
            {
                std::lock_guard lock(mutex_);
                if (const auto di = device_to_instance_.find(device); di != device_to_instance_.end()) {
                    if (const auto gi = instance_gdpa_.find(di->second); gi != instance_gdpa_.end()) gdpa = gi->second;
                }
                if (!gdpa && !instances_.empty()) {
                    if (const auto gi = instance_gdpa_.find(instances_.back()); gi != instance_gdpa_.end()) gdpa = gi->second;
                }
            }
            if (!gdpa && instances_.size() > 0) gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(primary_instance(), "vkGetDeviceProcAddr"));
            if (gdpa) host_fn = reinterpret_cast<void*>(gdpa(device, zname.c_str()));
        } else {
            host_fn = reinterpret_cast<void*>(gipa(instance, zname.c_str()));
        }
        if (!host_fn) return 0;
        const auto* spec = find_spec(name);
        if (!spec) {
            std::lock_guard lock(mutex_);
            if (unknown_logged_.insert(zname).second) {
                std::cerr << "alchemy vulkan: unbridged host command " << zname << '\n';
            }
            return 0;
        }
        return get_or_make_thunk(host_fn, spec);
    }

    // ---- Surface resolution (CAMetalLayer* / CALayer* / NSView*) ----
    std::uintptr_t resolve_native_window_from_layer(std::uint64_t layer) {
        if (!layer) return 0;
        if (const auto host = gui::quartzcore::layer_host(objc_, layer)) {
            if (host->native_window) return reinterpret_cast<std::uintptr_t>(host->native_window);
            if (host->window && gui::window_server_available()) {
                return reinterpret_cast<std::uintptr_t>(gui::window_server().native_handle(host->window));
            }
        }
        const auto root = gui::quartzcore::root_layer(objc_, layer);
        if (root && root != layer) {
            if (const auto host = gui::quartzcore::layer_host(objc_, root)) {
                if (host->native_window) return reinterpret_cast<std::uintptr_t>(host->native_window);
                if (host->window && gui::window_server_available()) {
                    return reinterpret_cast<std::uintptr_t>(gui::window_server().native_handle(host->window));
                }
            }
        }
        if (root && objc_.responds(root, objc_.selector("delegate"))) {
            const auto delegate = objc_.send(root, "delegate").x0;
            if (delegate) return resolve_native_window_from_view(delegate);
        }
        return 0;
    }

    std::uintptr_t resolve_native_window_from_view(std::uint64_t view) {
        if (!view) return 0;
        if (gui::quartzcore::is_layer(objc_, view)) return resolve_native_window_from_layer(view);
        if (objc_.responds(view, objc_.selector("layer"))) {
            const auto existing = objc_.send(view, "layer").x0;
            if (existing) {
                if (const auto handle = resolve_native_window_from_layer(existing)) return handle;
            }
            // Attach a CAMetalLayer so AppKit carves this view out of software compositing.
            if (!existing || !gui::quartzcore::is_metal_layer(objc_, existing)) {
                if (const auto metal_cls = objc_.find_class("CAMetalLayer")) {
                    const auto metal_layer = objc_.send(metal_cls, "layer").x0;
                    if (metal_layer) {
                        if (objc_.responds(view, objc_.selector("setWantsLayer:"))) {
                            CallRegs r{}; r.x[2] = 1;
                            static_cast<void>(objc_.send(view, "setWantsLayer:", r));
                        }
                        if (objc_.responds(view, objc_.selector("setLayer:"))) {
                            CallRegs r{}; r.x[2] = metal_layer;
                            static_cast<void>(objc_.send(view, "setLayer:", r));
                        }
                        if (const auto handle = resolve_native_window_from_layer(metal_layer)) return handle;
                    }
                }
            }
        }
        if (objc_.responds(view, objc_.selector("window"))) {
            const auto ns_window = objc_.send(view, "window").x0;
            if (ns_window && objc_.responds(ns_window, objc_.selector("windowNumber"))) {
                const auto win_id = static_cast<gui::WindowId>(objc_.send(ns_window, "windowNumber").x0);
                if (win_id && gui::window_server_available()) {
                    return reinterpret_cast<std::uintptr_t>(gui::window_server().native_handle(win_id));
                }
            }
        }
        return 0;
    }

    // ---- Special intercepted Vulkan commands ----
    std::int32_t handle_enumerate_instance_extensions(const char* layer_name, std::uint32_t* count_ptr, VkExtensionProperties* props_ptr) {
        const auto gipa = host_gipa();
        if (!gipa) return VK_ERROR_INITIALIZATION_FAILED;
        const auto host_fn = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        if (!host_fn) return VK_ERROR_INITIALIZATION_FAILED;

        std::uint32_t host_count = 0;
        VkResult res = host_fn(layer_name, &host_count, nullptr);
        if (res != VK_SUCCESS) return res;
        std::vector<VkExtensionProperties> host_exts(host_count);
        if (host_count > 0) {
            res = host_fn(layer_name, &host_count, host_exts.data());
            if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
            host_exts.resize(host_count);
        }

        const std::string_view host_surf_ext = host::gpu::vulkan_surface_extension();
        bool has_khr_surface = false;
        bool has_host_surface = false;
        bool has_portability_enum = false;
        bool has_metal_surface = false;
        bool has_macos_surface = false;

        std::vector<VkExtensionProperties> filtered;
        filtered.reserve(host_exts.size() + 3);
        for (const auto& ext : host_exts) {
            const std::string_view n(ext.extensionName);
            if (n == "VK_KHR_surface") has_khr_surface = true;
            if (!host_surf_ext.empty() && n == host_surf_ext) has_host_surface = true;
            if (n == "VK_KHR_portability_enumeration") has_portability_enum = true;
            if (n == "VK_EXT_metal_surface") has_metal_surface = true;
            if (n == "VK_MVK_macos_surface") has_macos_surface = true;
            if (is_hidden_instance_extension(n)) continue;
            filtered.push_back(ext);
        }
        auto add_ext = [&](const char* name, std::uint32_t ver) {
            VkExtensionProperties ep{};
            std::strncpy(ep.extensionName, name, VK_MAX_EXTENSION_NAME_SIZE - 1);
            ep.specVersion = ver;
            filtered.push_back(ep);
        };
        if (!layer_name) {
            if (has_khr_surface && has_host_surface) {
                if (!has_metal_surface) add_ext("VK_EXT_metal_surface", VK_EXT_METAL_SURFACE_SPEC_VERSION);
                if (!has_macos_surface) add_ext("VK_MVK_macos_surface", VK_MVK_MACOS_SURFACE_SPEC_VERSION);
            }
            if (!has_portability_enum) {
                add_ext("VK_KHR_portability_enumeration", VK_KHR_PORTABILITY_ENUMERATION_SPEC_VERSION);
            }
        }

        if (!count_ptr) return VK_ERROR_INITIALIZATION_FAILED;
        if (!props_ptr) {
            *count_ptr = static_cast<std::uint32_t>(filtered.size());
            return VK_SUCCESS;
        }
        const std::uint32_t cap = *count_ptr;
        const std::uint32_t to_copy = std::min<std::uint32_t>(cap, static_cast<std::uint32_t>(filtered.size()));
        for (std::uint32_t i = 0; i < to_copy; ++i) props_ptr[i] = filtered[i];
        *count_ptr = to_copy;
        return to_copy < filtered.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    bool host_has_instance_ext(std::string_view wanted) {
        const auto gipa = host_gipa();
        if (!gipa) return false;
        const auto fn = reinterpret_cast<PFN_vkEnumerateInstanceExtensionProperties>(
            gipa(VK_NULL_HANDLE, "vkEnumerateInstanceExtensionProperties"));
        if (!fn) return false;
        std::uint32_t n = 0;
        if (fn(nullptr, &n, nullptr) != VK_SUCCESS || n == 0) return false;
        std::vector<VkExtensionProperties> exts(n);
        if (fn(nullptr, &n, exts.data()) != VK_SUCCESS) return false;
        for (const auto& e : exts) if (std::string_view(e.extensionName) == wanted) return true;
        return false;
    }

    std::int32_t handle_create_instance(const VkInstanceCreateInfo* guest_info, VkInstance* out_instance) {
        const auto gipa = host_gipa();
        if (!gipa) return VK_ERROR_INITIALIZATION_FAILED;
        const auto host_fn = reinterpret_cast<PFN_vkCreateInstance>(gipa(VK_NULL_HANDLE, "vkCreateInstance"));
        if (!host_fn || !guest_info || !out_instance) return VK_ERROR_INITIALIZATION_FAILED;

        VkInstanceCreateInfo info = *guest_info;
        const std::string host_surf_ext(host::gpu::vulkan_surface_extension());
        const bool host_port_enum = host_has_instance_ext("VK_KHR_portability_enumeration");

        std::vector<const char*> exts;
        std::set<std::string> seen;
        auto push_ext = [&](const char* e) {
            if (e && seen.insert(e).second) exts.push_back(e);
        };
        for (std::uint32_t i = 0; i < guest_info->enabledExtensionCount; ++i) {
            const char* raw = guest_info->ppEnabledExtensionNames[i];
            if (!raw) continue;
            const std::string_view name(raw);
            if (name == "VK_EXT_metal_surface" || name == "VK_MVK_macos_surface") {
                if (host_surf_ext.empty() || !host_has_instance_ext(host_surf_ext)) {
                    return VK_ERROR_EXTENSION_NOT_PRESENT;
                }
                push_ext(host_surf_ext.c_str());
            } else if (name == "VK_KHR_portability_enumeration") {
                if (host_port_enum) push_ext(raw);
                else info.flags &= ~static_cast<VkInstanceCreateFlags>(VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR);
            } else if (name == "VK_LUNARG_direct_driver_loading") {
                return VK_ERROR_EXTENSION_NOT_PRESENT;
            } else {
                push_ext(raw);
            }
        }
        info.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
        info.ppEnabledExtensionNames = exts.empty() ? nullptr : exts.data();

        // Rewrite any chained debug messenger / debug report create infos in pNext.
        std::vector<std::unique_ptr<VkDebugUtilsMessengerCreateInfoEXT>> du_nodes;
        std::vector<std::unique_ptr<DebugUtilsTrampolineData>> du_data;
        std::vector<std::unique_ptr<VkDebugReportCallbackCreateInfoEXT>> dr_nodes;
        std::vector<std::unique_ptr<DebugReportTrampolineData>> dr_data;
        if (info.pNext) {
            // Walk pNext: only shallow-clone debug structs, re-linking into a copied chain if needed.
            bool has_debug = false;
            for (const auto* p = static_cast<const VkBaseInStructure*>(info.pNext); p; p = p->pNext) {
                if (p->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT ||
                    p->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) {
                    has_debug = true;
                    break;
                }
            }
            if (has_debug) {
                // Build a temporary stack-safe chain where debug structs point to host trampolines.
                // Note: non-debug structs keep their original pointers; we patch only preceding cloned nodes,
                // or if a debug struct sits at the head of info.pNext we replace info.pNext directly.
                const VkBaseInStructure* head = static_cast<const VkBaseInStructure*>(info.pNext);
                if (head->sType == VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT) {
                    auto node = std::make_unique<VkDebugUtilsMessengerCreateInfoEXT>(
                        *reinterpret_cast<const VkDebugUtilsMessengerCreateInfoEXT*>(head));
                    auto td = std::make_unique<DebugUtilsTrampolineData>(
                        DebugUtilsTrampolineData{reinterpret_cast<std::uint64_t>(node->pfnUserCallback), node->pUserData});
                    node->pfnUserCallback = &debug_utils_trampoline;
                    node->pUserData = td.get();
                    info.pNext = node.get();
                    du_nodes.push_back(std::move(node));
                    du_data.push_back(std::move(td));
                } else if (head->sType == VK_STRUCTURE_TYPE_DEBUG_REPORT_CALLBACK_CREATE_INFO_EXT) {
                    auto node = std::make_unique<VkDebugReportCallbackCreateInfoEXT>(
                        *reinterpret_cast<const VkDebugReportCallbackCreateInfoEXT*>(head));
                    auto td = std::make_unique<DebugReportTrampolineData>(
                        DebugReportTrampolineData{reinterpret_cast<std::uint64_t>(node->pfnCallback), node->pUserData});
                    node->pfnCallback = &debug_report_trampoline;
                    node->pUserData = td.get();
                    info.pNext = node.get();
                    dr_nodes.push_back(std::move(node));
                    dr_data.push_back(std::move(td));
                }
            }
        }

        const VkResult res = host_fn(&info, nullptr, out_instance);
        if (res == VK_SUCCESS && *out_instance) {
            const auto gdpa = reinterpret_cast<PFN_vkGetDeviceProcAddr>(gipa(*out_instance, "vkGetDeviceProcAddr"));
            std::lock_guard lock(mutex_);
            instances_.push_back(*out_instance);
            if (gdpa) instance_gdpa_[*out_instance] = gdpa;
        }
        return res;
    }

    void handle_destroy_instance(VkInstance instance) {
        if (!instance) return;
        const auto gipa = host_gipa();
        if (gipa) {
            if (const auto fn = reinterpret_cast<PFN_vkDestroyInstance>(gipa(instance, "vkDestroyInstance"))) {
                fn(instance, nullptr);
            }
        }
        std::lock_guard lock(mutex_);
        instances_.erase(std::remove(instances_.begin(), instances_.end(), instance), instances_.end());
        instance_gdpa_.erase(instance);
        for (auto it = device_to_instance_.begin(); it != device_to_instance_.end(); ) {
            if (it->second == instance) it = device_to_instance_.erase(it);
            else ++it;
        }
    }

    std::int32_t handle_enumerate_device_extensions(VkPhysicalDevice phys, const char* layer_name,
                                                    std::uint32_t* count_ptr, VkExtensionProperties* props_ptr) {
        const auto gipa = host_gipa();
        const auto inst = primary_instance();
        if (!gipa || !inst) return VK_ERROR_INITIALIZATION_FAILED;
        const auto fn = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
            gipa(inst, "vkEnumerateDeviceExtensionProperties"));
        if (!fn || !count_ptr) return VK_ERROR_INITIALIZATION_FAILED;

        std::uint32_t host_count = 0;
        VkResult res = fn(phys, layer_name, &host_count, nullptr);
        if (res != VK_SUCCESS) return res;
        std::vector<VkExtensionProperties> host_exts(host_count);
        if (host_count > 0) {
            res = fn(phys, layer_name, &host_count, host_exts.data());
            if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
            host_exts.resize(host_count);
        }

        std::vector<VkExtensionProperties> filtered;
        filtered.reserve(host_exts.size());
        for (const auto& ext : host_exts) {
            if (is_hidden_device_extension(ext.extensionName)) continue;
            filtered.push_back(ext);
        }

        if (!props_ptr) {
            *count_ptr = static_cast<std::uint32_t>(filtered.size());
            return VK_SUCCESS;
        }
        const std::uint32_t to_copy = std::min<std::uint32_t>(*count_ptr, static_cast<std::uint32_t>(filtered.size()));
        for (std::uint32_t i = 0; i < to_copy; ++i) props_ptr[i] = filtered[i];
        *count_ptr = to_copy;
        return to_copy < filtered.size() ? VK_INCOMPLETE : VK_SUCCESS;
    }

    std::int32_t handle_create_device(VkPhysicalDevice phys, const VkDeviceCreateInfo* guest_info, VkDevice* out_device) {
        const auto gipa = host_gipa();
        const auto inst = primary_instance();
        if (!gipa || !inst || !guest_info || !out_device) return VK_ERROR_INITIALIZATION_FAILED;
        const auto fn = reinterpret_cast<PFN_vkCreateDevice>(gipa(inst, "vkCreateDevice"));
        if (!fn) return VK_ERROR_INITIALIZATION_FAILED;

        VkDeviceCreateInfo info = *guest_info;
        std::vector<const char*> exts;
        exts.reserve(guest_info->enabledExtensionCount);
        for (std::uint32_t i = 0; i < guest_info->enabledExtensionCount; ++i) {
            const char* raw = guest_info->ppEnabledExtensionNames[i];
            if (!raw) continue;
            const std::string_view name(raw);
            if (name == "VK_KHR_portability_subset") continue;
            if (name == "VK_EXT_device_memory_report") return VK_ERROR_EXTENSION_NOT_PRESENT;
            exts.push_back(raw);
        }
        info.enabledExtensionCount = static_cast<std::uint32_t>(exts.size());
        info.ppEnabledExtensionNames = exts.empty() ? nullptr : exts.data();

        // Unlink VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR if guest chained it.
        std::vector<std::pair<VkBaseOutStructure*, const void*>> restored_links;
        while (info.pNext && static_cast<const VkBaseInStructure*>(info.pNext)->sType ==
                                 VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR) {
            info.pNext = static_cast<const VkBaseInStructure*>(info.pNext)->pNext;
        }
        for (auto* cur = const_cast<VkBaseOutStructure*>(static_cast<const VkBaseOutStructure*>(info.pNext));
             cur && cur->pNext; ) {
            if (cur->pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR) {
                restored_links.emplace_back(cur, cur->pNext);
                cur->pNext = cur->pNext->pNext;
            } else {
                cur = cur->pNext;
            }
        }

        const VkResult res = fn(phys, &info, nullptr, out_device);
        for (auto it = restored_links.rbegin(); it != restored_links.rend(); ++it) {
            it->first->pNext = const_cast<VkBaseOutStructure*>(static_cast<const VkBaseOutStructure*>(it->second));
        }
        if (res == VK_SUCCESS && *out_device) {
            std::lock_guard lock(mutex_);
            device_to_instance_[*out_device] = inst;
        }
        return res;
    }

    void handle_destroy_device(VkDevice device) {
        if (!device) return;
        const auto gipa = host_gipa();
        VkInstance inst = VK_NULL_HANDLE;
        {
            std::lock_guard lock(mutex_);
            if (const auto it = device_to_instance_.find(device); it != device_to_instance_.end()) {
                inst = it->second;
                device_to_instance_.erase(it);
            } else if (!instances_.empty()) {
                inst = instances_.back();
            }
        }
        if (gipa && inst) {
            if (const auto fn = reinterpret_cast<PFN_vkDestroyDevice>(gipa(inst, "vkDestroyDevice"))) {
                fn(device, nullptr);
            }
        }
    }

    void handle_get_physical_device_features2(VkPhysicalDevice phys, VkPhysicalDeviceFeatures2* features, const char* fn_name) {
        const auto gipa = host_gipa();
        const auto inst = primary_instance();
        if (!gipa || !inst || !features) return;
        const auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceFeatures2>(gipa(inst, fn_name));
        if (!fn) return;
        // Fill any guest-chained VkPhysicalDevicePortabilitySubsetFeaturesKHR with full conformance.
        std::vector<VkPhysicalDevicePortabilitySubsetFeaturesKHR*> subset_nodes;
        std::vector<std::pair<VkBaseOutStructure*, VkBaseOutStructure*>> unlinked;
        for (auto* cur = reinterpret_cast<VkBaseOutStructure*>(features); cur && cur->pNext; ) {
            if (cur->pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR) {
                subset_nodes.push_back(reinterpret_cast<VkPhysicalDevicePortabilitySubsetFeaturesKHR*>(cur->pNext));
                unlinked.emplace_back(cur, cur->pNext);
                cur->pNext = cur->pNext->pNext;
            } else {
                cur = cur->pNext;
            }
        }
        fn(phys, features);
        for (auto it = unlinked.rbegin(); it != unlinked.rend(); ++it) it->first->pNext = it->second;
        for (auto* node : subset_nodes) {
            node->constantAlphaColorBlendFactors = VK_TRUE;
            node->events = VK_TRUE;
            node->imageViewFormatReinterpretation = VK_TRUE;
            node->imageViewFormatSwizzle = VK_TRUE;
            node->imageView2DOn3DImage = VK_TRUE;
            node->multisampleArrayImage = VK_TRUE;
            node->mutableComparisonSamplers = VK_TRUE;
            node->pointPolygons = VK_TRUE;
            node->samplerMipLodBias = VK_TRUE;
            node->separateStencilMaskRef = VK_TRUE;
            node->shaderSampleRateInterpolationFunctions = VK_TRUE;
            node->tessellationIsolines = VK_TRUE;
            node->tessellationPointMode = VK_TRUE;
            node->triangleFans = VK_TRUE;
            node->vertexAttributeAccessBeyondStride = VK_TRUE;
        }
    }

    void handle_get_physical_device_properties2(VkPhysicalDevice phys, VkPhysicalDeviceProperties2* props, const char* fn_name) {
        const auto gipa = host_gipa();
        const auto inst = primary_instance();
        if (!gipa || !inst || !props) return;
        const auto fn = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(gipa(inst, fn_name));
        if (!fn) return;
        std::vector<VkPhysicalDevicePortabilitySubsetPropertiesKHR*> subset_nodes;
        std::vector<std::pair<VkBaseOutStructure*, VkBaseOutStructure*>> unlinked;
        for (auto* cur = reinterpret_cast<VkBaseOutStructure*>(props); cur && cur->pNext; ) {
            if (cur->pNext->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_PROPERTIES_KHR) {
                subset_nodes.push_back(reinterpret_cast<VkPhysicalDevicePortabilitySubsetPropertiesKHR*>(cur->pNext));
                unlinked.emplace_back(cur, cur->pNext);
                cur->pNext = cur->pNext->pNext;
            } else {
                cur = cur->pNext;
            }
        }
        fn(phys, props);
        for (auto it = unlinked.rbegin(); it != unlinked.rend(); ++it) it->first->pNext = it->second;
        for (auto* node : subset_nodes) {
            node->minVertexInputBindingStrideAlignment = 4;
        }
    }

    std::int32_t handle_create_metal_surface(VkInstance instance, const VkMetalSurfaceCreateInfoEXT* create_info, VkSurfaceKHR* out_surface) {
        if (!instance || !create_info || !out_surface) return VK_ERROR_SURFACE_LOST_KHR;
        const auto gipa = host_gipa();
        if (!gipa) return VK_ERROR_INITIALIZATION_FAILED;
        const auto layer = reinterpret_cast<std::uint64_t>(create_info->pLayer);
        const auto native_win = resolve_native_window_from_layer(layer);
        if (!native_win) return VK_ERROR_SURFACE_LOST_KHR;
        std::uint64_t surf = 0;
        const std::int32_t rc = host::gpu::create_vulkan_surface(
            instance, reinterpret_cast<void*>(gipa), native_win, surf);
        if (rc == VK_SUCCESS) *out_surface = reinterpret_cast<VkSurfaceKHR>(surf);
        return rc;
    }

    std::int32_t handle_create_macos_surface(VkInstance instance, const VkMacOSSurfaceCreateInfoMVK* create_info, VkSurfaceKHR* out_surface) {
        if (!instance || !create_info || !out_surface) return VK_ERROR_SURFACE_LOST_KHR;
        const auto gipa = host_gipa();
        if (!gipa) return VK_ERROR_INITIALIZATION_FAILED;
        const auto obj = reinterpret_cast<std::uint64_t>(create_info->pView);
        const auto native_win = resolve_native_window_from_view(obj);
        if (!native_win) return VK_ERROR_SURFACE_LOST_KHR;
        std::uint64_t surf = 0;
        const std::int32_t rc = host::gpu::create_vulkan_surface(
            instance, reinterpret_cast<void*>(gipa), native_win, surf);
        if (rc == VK_SUCCESS) *out_surface = reinterpret_cast<VkSurfaceKHR>(surf);
        return rc;
    }

    std::int32_t handle_create_debug_utils(VkInstance instance, const VkDebugUtilsMessengerCreateInfoEXT* guest_info,
                                           VkDebugUtilsMessengerEXT* out_messenger) {
        const auto gipa = host_gipa();
        if (!gipa || !instance || !guest_info || !out_messenger) return VK_ERROR_INITIALIZATION_FAILED;
        const auto fn = reinterpret_cast<PFN_vkCreateDebugUtilsMessengerEXT>(gipa(instance, "vkCreateDebugUtilsMessengerEXT"));
        if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
        auto data = std::make_unique<DebugUtilsTrampolineData>(
            DebugUtilsTrampolineData{reinterpret_cast<std::uint64_t>(guest_info->pfnUserCallback), guest_info->pUserData});
        VkDebugUtilsMessengerCreateInfoEXT info = *guest_info;
        info.pfnUserCallback = &debug_utils_trampoline;
        info.pUserData = data.get();
        const VkResult res = fn(instance, &info, nullptr, out_messenger);
        if (res == VK_SUCCESS && *out_messenger) {
            std::lock_guard lock(mutex_);
            debug_utils_data_[*out_messenger] = std::move(data);
        }
        return res;
    }

    void handle_destroy_debug_utils(VkInstance instance, VkDebugUtilsMessengerEXT messenger) {
        if (!instance || !messenger) return;
        const auto gipa = host_gipa();
        if (gipa) {
            if (const auto fn = reinterpret_cast<PFN_vkDestroyDebugUtilsMessengerEXT>(gipa(instance, "vkDestroyDebugUtilsMessengerEXT"))) {
                fn(instance, messenger, nullptr);
            }
        }
        std::lock_guard lock(mutex_);
        debug_utils_data_.erase(messenger);
    }

    std::int32_t handle_create_debug_report(VkInstance instance, const VkDebugReportCallbackCreateInfoEXT* guest_info,
                                            VkDebugReportCallbackEXT* out_cb) {
        const auto gipa = host_gipa();
        if (!gipa || !instance || !guest_info || !out_cb) return VK_ERROR_INITIALIZATION_FAILED;
        const auto fn = reinterpret_cast<PFN_vkCreateDebugReportCallbackEXT>(gipa(instance, "vkCreateDebugReportCallbackEXT"));
        if (!fn) return VK_ERROR_EXTENSION_NOT_PRESENT;
        auto data = std::make_unique<DebugReportTrampolineData>(
            DebugReportTrampolineData{reinterpret_cast<std::uint64_t>(guest_info->pfnCallback), guest_info->pUserData});
        VkDebugReportCallbackCreateInfoEXT info = *guest_info;
        info.pfnCallback = &debug_report_trampoline;
        info.pUserData = data.get();
        const VkResult res = fn(instance, &info, nullptr, out_cb);
        if (res == VK_SUCCESS && *out_cb) {
            std::lock_guard lock(mutex_);
            debug_report_data_[*out_cb] = std::move(data);
        }
        return res;
    }

    void handle_destroy_debug_report(VkInstance instance, VkDebugReportCallbackEXT cb) {
        if (!instance || !cb) return;
        const auto gipa = host_gipa();
        if (gipa) {
            if (const auto fn = reinterpret_cast<PFN_vkDestroyDebugReportCallbackEXT>(gipa(instance, "vkDestroyDebugReportCallbackEXT"))) {
                fn(instance, cb, nullptr);
            }
        }
        std::lock_guard lock(mutex_);
        debug_report_data_.erase(cb);
    }

    std::string read_guest_cstring(const GuestMemory& m, std::uint64_t addr) const {
        if (!addr) return {};
        bool terminated = false;
        const auto bytes = m.read_string(addr, 1, 256, &terminated);
        return {bytes.begin(), bytes.end()};
    }
};

void VulkanProvider::install() {
    ProcessContext::add_provider_library(std::string(vulkan_library));
    ProcessContext::add_provider_override(&matches_vulkan_library, std::string(vulkan_library));

    const auto lib = std::string(vulkan_library);
    auto self = shared_from_this();

    auto reg_special = [&](const char* name, transmute::GuestCallHandler handler) {
        const auto addr = process_.install_function("_" + std::string(name),
            [self, handler = std::move(handler)](CpuState& s, GuestMemory& m) { handler(s, m); }, lib);
        special_exports_.emplace(name, addr);
    };

    reg_special("vkGetInstanceProcAddr", [this](CpuState& s, GuestMemory& m) {
        const auto inst = reinterpret_cast<VkInstance>(s.x[0]);
        const auto name = read_guest_cstring(m, s.x[1]);
        s.x[0] = resolve_proc(inst, VK_NULL_HANDLE, name);
    });
    reg_special("vkGetDeviceProcAddr", [this](CpuState& s, GuestMemory& m) {
        const auto dev = reinterpret_cast<VkDevice>(s.x[0]);
        const auto name = read_guest_cstring(m, s.x[1]);
        s.x[0] = resolve_proc(VK_NULL_HANDLE, dev, name);
    });
    reg_special("vkEnumerateInstanceExtensionProperties", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_enumerate_instance_extensions(reinterpret_cast<const char*>(s.x[0]),
                                                 reinterpret_cast<std::uint32_t*>(s.x[1]),
                                                 reinterpret_cast<VkExtensionProperties*>(s.x[2]))));
    });
    reg_special("vkCreateInstance", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_instance(reinterpret_cast<const VkInstanceCreateInfo*>(s.x[0]),
                                   reinterpret_cast<VkInstance*>(s.x[2]))));
    });
    reg_special("vkDestroyInstance", [this](CpuState& s, GuestMemory&) {
        handle_destroy_instance(reinterpret_cast<VkInstance>(s.x[0]));
    });
    reg_special("vkEnumerateDeviceExtensionProperties", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_enumerate_device_extensions(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                               reinterpret_cast<const char*>(s.x[1]),
                                               reinterpret_cast<std::uint32_t*>(s.x[2]),
                                               reinterpret_cast<VkExtensionProperties*>(s.x[3]))));
    });
    reg_special("vkCreateDevice", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_device(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                 reinterpret_cast<const VkDeviceCreateInfo*>(s.x[1]),
                                 reinterpret_cast<VkDevice*>(s.x[3]))));
    });
    reg_special("vkDestroyDevice", [this](CpuState& s, GuestMemory&) {
        handle_destroy_device(reinterpret_cast<VkDevice>(s.x[0]));
    });
    reg_special("vkGetPhysicalDeviceFeatures2", [this](CpuState& s, GuestMemory&) {
        handle_get_physical_device_features2(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                             reinterpret_cast<VkPhysicalDeviceFeatures2*>(s.x[1]),
                                             "vkGetPhysicalDeviceFeatures2");
    });
    reg_special("vkGetPhysicalDeviceFeatures2KHR", [this](CpuState& s, GuestMemory&) {
        handle_get_physical_device_features2(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                             reinterpret_cast<VkPhysicalDeviceFeatures2*>(s.x[1]),
                                             "vkGetPhysicalDeviceFeatures2KHR");
    });
    reg_special("vkGetPhysicalDeviceProperties2", [this](CpuState& s, GuestMemory&) {
        handle_get_physical_device_properties2(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                               reinterpret_cast<VkPhysicalDeviceProperties2*>(s.x[1]),
                                               "vkGetPhysicalDeviceProperties2");
    });
    reg_special("vkGetPhysicalDeviceProperties2KHR", [this](CpuState& s, GuestMemory&) {
        handle_get_physical_device_properties2(reinterpret_cast<VkPhysicalDevice>(s.x[0]),
                                               reinterpret_cast<VkPhysicalDeviceProperties2*>(s.x[1]),
                                               "vkGetPhysicalDeviceProperties2KHR");
    });
    reg_special("vkCreateMetalSurfaceEXT", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_metal_surface(reinterpret_cast<VkInstance>(s.x[0]),
                                        reinterpret_cast<const VkMetalSurfaceCreateInfoEXT*>(s.x[1]),
                                        reinterpret_cast<VkSurfaceKHR*>(s.x[3]))));
    });
    reg_special("vkCreateMacOSSurfaceMVK", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_macos_surface(reinterpret_cast<VkInstance>(s.x[0]),
                                        reinterpret_cast<const VkMacOSSurfaceCreateInfoMVK*>(s.x[1]),
                                        reinterpret_cast<VkSurfaceKHR*>(s.x[3]))));
    });
    reg_special("vkCreateDebugUtilsMessengerEXT", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_debug_utils(reinterpret_cast<VkInstance>(s.x[0]),
                                      reinterpret_cast<const VkDebugUtilsMessengerCreateInfoEXT*>(s.x[1]),
                                      reinterpret_cast<VkDebugUtilsMessengerEXT*>(s.x[3]))));
    });
    reg_special("vkDestroyDebugUtilsMessengerEXT", [this](CpuState& s, GuestMemory&) {
        handle_destroy_debug_utils(reinterpret_cast<VkInstance>(s.x[0]),
                                   reinterpret_cast<VkDebugUtilsMessengerEXT>(s.x[1]));
    });
    reg_special("vkCreateDebugReportCallbackEXT", [this](CpuState& s, GuestMemory&) {
        s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(
            handle_create_debug_report(reinterpret_cast<VkInstance>(s.x[0]),
                                       reinterpret_cast<const VkDebugReportCallbackCreateInfoEXT*>(s.x[1]),
                                       reinterpret_cast<VkDebugReportCallbackEXT*>(s.x[3]))));
    });
    reg_special("vkDestroyDebugReportCallbackEXT", [this](CpuState& s, GuestMemory&) {
        handle_destroy_debug_report(reinterpret_cast<VkInstance>(s.x[0]),
                                    reinterpret_cast<VkDebugReportCallbackEXT>(s.x[1]));
    });

    // Direct core/WSI exports for guests statically linked against libMoltenVK.dylib / libvulkan.1.dylib.
    for (std::size_t i = 0; i < kVkFunctionCount; ++i) {
        const auto& spec = kVkFunctions[i];
        if (!(spec.flags & kFlagDirect)) continue;
        if (special_exports_.contains(spec.name)) continue;
        const VkFunctionSpec* spec_ptr = &kVkFunctions[i];
        static_cast<void>(process_.install_function("_" + std::string(spec.name),
            [this, self, spec_ptr](CpuState& s, GuestMemory& m) {
                const auto gipa = host_gipa();
                if (!gipa) {
                    if (spec_ptr->sig[0] == 'i') s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(VK_ERROR_INITIALIZATION_FAILED));
                    else if (spec_ptr->sig[0] != 'v') s.x[0] = 0;
                    return;
                }
                const VkInstance inst = (spec_ptr->flags & kFlagGlobal) ? VK_NULL_HANDLE : primary_instance();
                void* host_fn = reinterpret_cast<void*>(gipa(inst, spec_ptr->name));
                if (!host_fn && inst != VK_NULL_HANDLE) {
                    host_fn = reinterpret_cast<void*>(gipa(VK_NULL_HANDLE, spec_ptr->name));
                }
                if (!host_fn) {
                    if (spec_ptr->sig[0] == 'i') s.x[0] = static_cast<std::uint64_t>(static_cast<std::int64_t>(VK_ERROR_EXTENSION_NOT_PRESENT));
                    else if (spec_ptr->sig[0] != 'v') s.x[0] = 0;
                    return;
                }
                invoke_spec(*spec_ptr, host_fn, s, m);
            }, lib));
    }

    // Release dynamic vkGet*ProcAddr thunks cleanly on ProcessContext teardown.
    std::weak_ptr<VulkanProvider> weak = self;
    process_.at_teardown([weak] {
        if (auto locked = weak.lock()) {
            std::vector<std::uint64_t> to_free;
            {
                std::lock_guard lock(locked->mutex_);
                locked->torn_down_ = true;
                to_free = std::move(locked->dynamic_thunks_);
                locked->thunk_cache_.clear();
                locked->debug_utils_data_.clear();
                locked->debug_report_data_.clear();
            }
            for (const auto addr : to_free) locked->process_.main_engine().unregister_guest_call(addr);
        }
    });
}

} // namespace

bool matches_vulkan_library(std::string_view raw) {
    if (raw.empty() || !passthrough_enabled()) return false;
    const std::string lower = ascii_lower_slashes(raw);
    if (match_framework_tail(lower, "moltenvk") || match_framework_tail(lower, "vulkan")) return true;
    const auto slash = lower.rfind('/');
    const std::string_view leaf = (slash == std::string::npos) ? std::string_view(lower) : std::string_view(lower).substr(slash + 1);
    return match_vulkan_dylib_leaf(leaf);
}

void set_passthrough_enabled_for_testing(std::optional<bool> enabled) {
    std::lock_guard lock(seam_mutex());
    passthrough_override() = enabled;
}

void set_mock_loader_for_testing(void* vk_get_instance_proc_addr) {
    mock_loader_ptr().store(vk_get_instance_proc_addr, std::memory_order_release);
}

void install_vulkan(gui::InstallContext& context) {
    std::make_shared<VulkanProvider>(context)->install();
}

} // namespace alchemy::vulkan
