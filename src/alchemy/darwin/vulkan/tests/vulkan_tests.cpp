// Direct host-Vulkan pass-through deterministic tests (runs headless and on
// ALCHEMY_HOST=null via a mock PFN_vkGetInstanceProcAddr loader).
#include "alchemy/gui/tests/framework_case.hpp"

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

#include "alchemy/darwin/vulkan/install.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/host/gpu.hpp"

#include <atomic>
#include <cmath>
#include <cstring>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {
using namespace fill_test;

constexpr std::string_view vk_lib = alchemy::vulkan::vulkan_library;

// ---- Mock Vulkan Loader State ----
struct MockState {
    bool allocator_was_null{true};
    std::vector<std::string> created_instance_exts;
    VkInstanceCreateFlags created_instance_flags{};
    std::vector<std::string> created_device_exts;
    bool subset_feature_seen_by_host{};
    float seen_line_width{};
    float seen_depth_bias[3]{};
    std::uint16_t seen_stipple_pattern{};
    std::uint32_t seen_barrier_mem_count{};
    const VkMemoryBarrier* seen_barrier_mem_ptr{};
    std::uint32_t seen_trace_dims[3]{};
    PFN_vkDebugUtilsMessengerCallbackEXT last_debug_cb{};
    void* last_debug_user{};
    VkInstance fake_inst{reinterpret_cast<VkInstance>(0x11110000ULL)};
    VkDevice fake_dev{reinterpret_cast<VkDevice>(0x22220000ULL)};
    VkDebugUtilsMessengerEXT fake_messenger{reinterpret_cast<VkDebugUtilsMessengerEXT>(0x33330000ULL)};
};

MockState& mock_state() {
    static MockState st;
    return st;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_enum_inst_ext(const char*, uint32_t* count, VkExtensionProperties* props) {
    std::vector<VkExtensionProperties> exts;
    auto push = [&](const char* name, uint32_t ver) {
        VkExtensionProperties ep{};
        std::strncpy(ep.extensionName, name, VK_MAX_EXTENSION_NAME_SIZE - 1);
        ep.specVersion = ver;
        exts.push_back(ep);
    };
    push("VK_KHR_surface", 25);
    const std::string host_surf(alchemy::host::gpu::vulkan_surface_extension());
    if (!host_surf.empty()) push(host_surf.c_str(), 6);
    push("VK_EXT_debug_utils", 2);
    push("VK_LUNARG_direct_driver_loading", 1);
    if (!props) { *count = static_cast<uint32_t>(exts.size()); return VK_SUCCESS; }
    const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(exts.size()));
    for (uint32_t i = 0; i < n; ++i) props[i] = exts[i];
    *count = n;
    return n < exts.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_create_instance(const VkInstanceCreateInfo* info, const VkAllocationCallbacks* alloc, VkInstance* out) {
    auto& st = mock_state();
    if (alloc != nullptr) st.allocator_was_null = false;
    st.created_instance_exts.clear();
    st.created_instance_flags = info->flags;
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        st.created_instance_exts.emplace_back(info->ppEnabledExtensionNames[i]);
    }
    *out = st.fake_inst;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_instance(VkInstance, const VkAllocationCallbacks* alloc) {
    if (alloc != nullptr) mock_state().allocator_was_null = false;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_enum_dev_ext(VkPhysicalDevice, const char*, uint32_t* count, VkExtensionProperties* props) {
    std::vector<VkExtensionProperties> exts;
    auto push = [&](const char* name) {
        VkExtensionProperties ep{};
        std::strncpy(ep.extensionName, name, VK_MAX_EXTENSION_NAME_SIZE - 1);
        ep.specVersion = 1;
        exts.push_back(ep);
    };
    push("VK_KHR_swapchain");
    push("VK_KHR_external_memory_win32");
    push("VK_EXT_device_memory_report");
    push("VK_KHR_portability_subset");
    if (!props) { *count = static_cast<uint32_t>(exts.size()); return VK_SUCCESS; }
    const uint32_t n = std::min<uint32_t>(*count, static_cast<uint32_t>(exts.size()));
    for (uint32_t i = 0; i < n; ++i) props[i] = exts[i];
    *count = n;
    return n < exts.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_create_device(VkPhysicalDevice, const VkDeviceCreateInfo* info, const VkAllocationCallbacks* alloc, VkDevice* out) {
    auto& st = mock_state();
    if (alloc != nullptr) st.allocator_was_null = false;
    st.created_device_exts.clear();
    for (uint32_t i = 0; i < info->enabledExtensionCount; ++i) {
        st.created_device_exts.emplace_back(info->ppEnabledExtensionNames[i]);
    }
    st.subset_feature_seen_by_host = false;
    for (const auto* p = static_cast<const VkBaseInStructure*>(info->pNext); p; p = p->pNext) {
        if (p->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR) {
            st.subset_feature_seen_by_host = true;
        }
    }
    *out = st.fake_dev;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_device(VkDevice, const VkAllocationCallbacks* alloc) {
    if (alloc != nullptr) mock_state().allocator_was_null = false;
}

VKAPI_ATTR void VKAPI_CALL mock_get_features2(VkPhysicalDevice, VkPhysicalDeviceFeatures2* f) {
    f->features.samplerAnisotropy = VK_TRUE;
}

VKAPI_ATTR void VKAPI_CALL mock_get_props2(VkPhysicalDevice, VkPhysicalDeviceProperties2* p) {
    p->properties.apiVersion = VK_API_VERSION_1_3;
}

VKAPI_ATTR void VKAPI_CALL mock_cmd_set_line_width(VkCommandBuffer, float w) {
    mock_state().seen_line_width = w;
}

VKAPI_ATTR void VKAPI_CALL mock_cmd_set_depth_bias(VkCommandBuffer, float a, float b, float c) {
    mock_state().seen_depth_bias[0] = a;
    mock_state().seen_depth_bias[1] = b;
    mock_state().seen_depth_bias[2] = c;
}

VKAPI_ATTR void VKAPI_CALL mock_cmd_set_line_stipple(VkCommandBuffer, uint32_t, uint16_t pattern) {
    mock_state().seen_stipple_pattern = pattern;
}

VKAPI_ATTR void VKAPI_CALL mock_cmd_pipeline_barrier(
    VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
    uint32_t mem_count, const VkMemoryBarrier* mem_ptr,
    uint32_t, const VkBufferMemoryBarrier*,
    uint32_t img_count, const VkImageMemoryBarrier* img_ptr) {
    mock_state().seen_barrier_mem_count = mem_count + img_count * 100U;
    mock_state().seen_barrier_mem_ptr = img_ptr ? reinterpret_cast<const VkMemoryBarrier*>(img_ptr) : mem_ptr;
}

VKAPI_ATTR void VKAPI_CALL mock_cmd_trace_rays_nv(
    VkCommandBuffer, VkBuffer, VkDeviceSize, VkBuffer, VkDeviceSize, VkDeviceSize,
    VkBuffer, VkDeviceSize, VkDeviceSize, VkBuffer, VkDeviceSize, VkDeviceSize,
    uint32_t width, uint32_t height, uint32_t depth) {
    mock_state().seen_trace_dims[0] = width;
    mock_state().seen_trace_dims[1] = height;
    mock_state().seen_trace_dims[2] = depth;
}

VKAPI_ATTR VkResult VKAPI_CALL mock_create_debug_utils(
    VkInstance, const VkDebugUtilsMessengerCreateInfoEXT* info, const VkAllocationCallbacks* alloc, VkDebugUtilsMessengerEXT* out) {
    if (alloc != nullptr) mock_state().allocator_was_null = false;
    mock_state().last_debug_cb = info->pfnUserCallback;
    mock_state().last_debug_user = info->pUserData;
    *out = mock_state().fake_messenger;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL mock_destroy_debug_utils(VkInstance, VkDebugUtilsMessengerEXT, const VkAllocationCallbacks*) {}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gdpa(VkDevice, const char* name) {
    const std::string_view n(name);
    if (n == "vkCmdSetLineWidth") return reinterpret_cast<PFN_vkVoidFunction>(&mock_cmd_set_line_width);
    if (n == "vkCmdSetDepthBias") return reinterpret_cast<PFN_vkVoidFunction>(&mock_cmd_set_depth_bias);
    if (n == "vkCmdSetLineStipple") return reinterpret_cast<PFN_vkVoidFunction>(&mock_cmd_set_line_stipple);
    if (n == "vkCmdPipelineBarrier") return reinterpret_cast<PFN_vkVoidFunction>(&mock_cmd_pipeline_barrier);
    if (n == "vkCmdTraceRaysNV") return reinterpret_cast<PFN_vkVoidFunction>(&mock_cmd_trace_rays_nv);
    return nullptr;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL mock_gipa(VkInstance, const char* name) {
    const std::string_view n(name);
    if (n == "vkEnumerateInstanceExtensionProperties") return reinterpret_cast<PFN_vkVoidFunction>(&mock_enum_inst_ext);
    if (n == "vkCreateInstance") return reinterpret_cast<PFN_vkVoidFunction>(&mock_create_instance);
    if (n == "vkDestroyInstance") return reinterpret_cast<PFN_vkVoidFunction>(&mock_destroy_instance);
    if (n == "vkEnumerateDeviceExtensionProperties") return reinterpret_cast<PFN_vkVoidFunction>(&mock_enum_dev_ext);
    if (n == "vkCreateDevice") return reinterpret_cast<PFN_vkVoidFunction>(&mock_create_device);
    if (n == "vkDestroyDevice") return reinterpret_cast<PFN_vkVoidFunction>(&mock_destroy_device);
    if (n == "vkGetDeviceProcAddr") return reinterpret_cast<PFN_vkVoidFunction>(&mock_gdpa);
    if (n == "vkGetPhysicalDeviceFeatures2") return reinterpret_cast<PFN_vkVoidFunction>(&mock_get_features2);
    if (n == "vkGetPhysicalDeviceProperties2") return reinterpret_cast<PFN_vkVoidFunction>(&mock_get_props2);
    if (n == "vkCreateDebugUtilsMessengerEXT") return reinterpret_cast<PFN_vkVoidFunction>(&mock_create_debug_utils);
    if (n == "vkDestroyDebugUtilsMessengerEXT") return reinterpret_cast<PFN_vkVoidFunction>(&mock_destroy_debug_utils);
    return mock_gdpa(VK_NULL_HANDLE, name);
}

const Case vulkan_case("vulkan", [](Fixture& f) {
    // 1. Provider override path matching and toggle.
    {
        struct RestoreOverride {
            ~RestoreOverride() { alchemy::vulkan::set_passthrough_enabled_for_testing(std::nullopt); }
        } restore;
        alchemy::vulkan::set_passthrough_enabled_for_testing(true);
        require(alchemy::ProcessContext::provider_override("@rpath/libMoltenVK.dylib") == vk_lib, "override @rpath/libMoltenVK.dylib");
        require(alchemy::ProcessContext::provider_override("@executable_path/../Frameworks/MoltenVK.framework/Versions/A/MoltenVK") == vk_lib,
                "override MoltenVK.framework/Versions/A/MoltenVK");
        require(alchemy::ProcessContext::provider_override("/usr/local/lib/libvulkan.1.3.296.dylib") == vk_lib,
                "override versioned libvulkan.1.3.296.dylib");
        require(alchemy::ProcessContext::provider_override("libvulkan.1.dylib") == vk_lib, "override libvulkan.1.dylib");
        require(alchemy::ProcessContext::provider_override("Vulkan.framework/Vulkan") == vk_lib, "override Vulkan.framework/Vulkan");
        require(alchemy::ProcessContext::provider_override("@rpath/libNotVulkan.dylib").empty(), "negative override");
        require(alchemy::ProcessContext::provider_override("my_moltenvk.framework/my_moltenvk").empty(), "negative framework prefix");
        require(f.process.resolve("@rpath/libMoltenVK.dylib", "_vkCreateInstance").has_value(),
                "ProcessContext::resolve redirects @rpath/libMoltenVK.dylib");

        alchemy::vulkan::set_passthrough_enabled_for_testing(false);
        require(alchemy::ProcessContext::provider_override("@rpath/libMoltenVK.dylib").empty(), "toggle off disables override");
    }

    // 2. Mock host Vulkan loader marshalling, extension rewrite, allocator nulling, and debug callbacks.
    mock_state() = MockState{};
    alchemy::vulkan::set_mock_loader_for_testing(reinterpret_cast<void*>(&mock_gipa));
    struct RestoreLoader {
        ~RestoreLoader() { alchemy::vulkan::set_mock_loader_for_testing(nullptr); }
    } restore_loader;

    // Instance extension filtering & synthesis.
    const auto count_slot = f.block(4);
    require(f.status(vk_lib, "_vkEnumerateInstanceExtensionProperties", {0, count_slot, 0}) == VK_SUCCESS, "enum inst ext count");
    const uint32_t ext_count = f.engine.read32(count_slot);
    require(ext_count >= 2, "instance extensions returned");
    const auto ext_buf = f.block(ext_count * sizeof(VkExtensionProperties));
    require(f.status(vk_lib, "_vkEnumerateInstanceExtensionProperties", {0, count_slot, ext_buf}) == VK_SUCCESS, "enum inst ext list");
    bool saw_port_enum = false, saw_metal_surf = false, saw_macos_surf = false, saw_hidden = false;
    const auto* props = reinterpret_cast<const VkExtensionProperties*>(ext_buf);
    for (uint32_t i = 0; i < ext_count; ++i) {
        const std::string_view n(props[i].extensionName);
        if (n == "VK_KHR_portability_enumeration") saw_port_enum = true;
        if (n == "VK_EXT_metal_surface") saw_metal_surf = true;
        if (n == "VK_MVK_macos_surface") saw_macos_surf = true;
        if (n == "VK_KHR_win32_surface" || n == "VK_LUNARG_direct_driver_loading") saw_hidden = true;
    }
    require(saw_port_enum && !saw_hidden, "portability_enumeration synthesized & host-only extensions hidden");
    if (!alchemy::host::gpu::vulkan_surface_extension().empty()) {
        require(saw_metal_surf && saw_macos_surf, "Apple surface extensions synthesized");
    }

    // vkCreateInstance with non-null guest VkAllocationCallbacks + VK_KHR_portability_enumeration.
    const auto fake_alloc = f.block(sizeof(VkAllocationCallbacks));
    const auto ext_names_buf = f.block(16);
    f.engine.write64(ext_names_buf, f.text("VK_KHR_surface"));
    f.engine.write64(ext_names_buf + 8, f.text("VK_KHR_portability_enumeration"));
    const auto inst_ci_addr = f.block(sizeof(VkInstanceCreateInfo));
    auto* inst_ci = reinterpret_cast<VkInstanceCreateInfo*>(inst_ci_addr);
    *inst_ci = VkInstanceCreateInfo{};
    inst_ci->sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci->flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    inst_ci->enabledExtensionCount = 2;
    inst_ci->ppEnabledExtensionNames = reinterpret_cast<const char* const*>(ext_names_buf);
    const auto inst_out = f.block(8);
    require(f.status(vk_lib, "_vkCreateInstance", {inst_ci_addr, fake_alloc, inst_out}) == VK_SUCCESS, "vkCreateInstance");
    const auto inst_handle = f.engine.read64(inst_out);
    require(inst_handle == reinterpret_cast<std::uint64_t>(mock_state().fake_inst), "instance handle returned");
    require(mock_state().allocator_was_null, "VkAllocationCallbacks forced to nullptr");
    require((mock_state().created_instance_flags & VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR) == 0,
            "portability enum bit cleared when host lacks extension");

    // Device extension filtering & VK_KHR_portability_subset stripping + Features2/Properties2 fill.
    const auto phys_handle = std::uint64_t{0x44440000ULL};
    require(f.status(vk_lib, "_vkEnumerateDeviceExtensionProperties", {phys_handle, 0, count_slot, 0}) == VK_SUCCESS, "enum dev ext count");
    const uint32_t dev_ext_count = f.engine.read32(count_slot);
    require(dev_ext_count == 1, "hidden/win32/portability_subset device extensions stripped");

    const auto sub_feat_addr = f.block(sizeof(VkPhysicalDevicePortabilitySubsetFeaturesKHR));
    auto* sub_feat = reinterpret_cast<VkPhysicalDevicePortabilitySubsetFeaturesKHR*>(sub_feat_addr);
    *sub_feat = VkPhysicalDevicePortabilitySubsetFeaturesKHR{};
    sub_feat->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PORTABILITY_SUBSET_FEATURES_KHR;
    const auto feat2_addr = f.block(sizeof(VkPhysicalDeviceFeatures2));
    auto* feat2 = reinterpret_cast<VkPhysicalDeviceFeatures2*>(feat2_addr);
    *feat2 = VkPhysicalDeviceFeatures2{};
    feat2->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2;
    feat2->pNext = sub_feat;
    static_cast<void>(f.call(vk_lib, "_vkGetPhysicalDeviceFeatures2", {phys_handle, feat2_addr}));
    require(feat2->features.samplerAnisotropy == VK_TRUE && sub_feat->triangleFans == VK_TRUE &&
            sub_feat->mutableComparisonSamplers == VK_TRUE, "Features2 populated portability subset");

    const auto dev_ext_names = f.block(16);
    f.engine.write64(dev_ext_names, f.text("VK_KHR_swapchain"));
    f.engine.write64(dev_ext_names + 8, f.text("VK_KHR_portability_subset"));
    const auto dev_ci_addr = f.block(sizeof(VkDeviceCreateInfo));
    auto* dev_ci = reinterpret_cast<VkDeviceCreateInfo*>(dev_ci_addr);
    *dev_ci = VkDeviceCreateInfo{};
    dev_ci->sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dev_ci->pNext = sub_feat;
    dev_ci->enabledExtensionCount = 2;
    dev_ci->ppEnabledExtensionNames = reinterpret_cast<const char* const*>(dev_ext_names);
    const auto dev_out = f.block(8);
    require(f.status(vk_lib, "_vkCreateDevice", {phys_handle, dev_ci_addr, fake_alloc, dev_out}) == VK_SUCCESS, "vkCreateDevice");
    const auto dev_handle = f.engine.read64(dev_out);
    require(dev_handle == reinterpret_cast<std::uint64_t>(mock_state().fake_dev), "device handle");
    require(mock_state().created_device_exts.size() == 1 && mock_state().created_device_exts[0] == "VK_KHR_swapchain",
            "VK_KHR_portability_subset stripped from vkCreateDevice");
    require(!mock_state().subset_feature_seen_by_host, "portability subset pNext unlinked for host vkCreateDevice");

    // Dynamic vkGetDeviceProcAddr + thunk cache deduplication.
    const auto fn_line_width = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdSetLineWidth")});
    const auto fn_line_width2 = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdSetLineWidth")});
    require(fn_line_width != 0 && fn_line_width == fn_line_width2, "thunk deduplicated");

    // Float args: vkCmdSetLineWidth (1 float) and vkCmdSetDepthBias (3 floats).
    {
        alchemy::CallRegs r{};
        r.x[0] = 0x55550000ULL;
        r.set_s(0, 3.25f);
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_line_width, r));
        require(std::fabs(mock_state().seen_line_width - 3.25f) < 1e-5f, "float arg marshalling (1 float)");
    }
    {
        const auto fn_bias = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdSetDepthBias")});
        alchemy::CallRegs r{};
        r.x[0] = 0x55550000ULL;
        r.set_s(0, 1.5f); r.set_s(1, -0.25f); r.set_s(2, 2.0f);
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_bias, r));
        require(std::fabs(mock_state().seen_depth_bias[0] - 1.5f) < 1e-5f &&
                std::fabs(mock_state().seen_depth_bias[1] + 0.25f) < 1e-5f &&
                std::fabs(mock_state().seen_depth_bias[2] - 2.0f) < 1e-5f, "float arg marshalling (3 floats)");
    }

    // uint16_t arg: vkCmdSetLineStipple.
    {
        const auto fn_stipple = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdSetLineStipple")});
        alchemy::CallRegs r{};
        r.x[0] = 0x55550000ULL; r.x[1] = 2; r.x[2] = 0xCAFEU;
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_stipple, r));
        require(mock_state().seen_stipple_pattern == 0xCAFEU, "uint16_t arg marshalling");
    }

    // 10-arg packed Apple ARM64 stack: vkCmdPipelineBarrier (sp+0 = uint32 img_count, sp+8 = ptr img_ptr).
    {
        const auto fn_barrier = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdPipelineBarrier")});
        alchemy::CallRegs r{};
        r.x[0] = 0x55550000ULL; r.x[4] = 3; r.x[5] = 0x7000;
        r.push_stack<std::uint32_t>(7U);
        r.push_stack<std::uint64_t>(0x99887766ULL);
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_barrier, r));
        require(mock_state().seen_barrier_mem_count == 703U &&
                reinterpret_cast<std::uint64_t>(mock_state().seen_barrier_mem_ptr) == 0x99887766ULL,
                "10-arg Apple ARM64 stack packing (vkCmdPipelineBarrier)");
    }

    // 15-arg packed Apple ARM64 stack: vkCmdTraceRaysNV (width/height/depth packed at 4-byte offsets!).
    {
        const auto fn_trace = f.call(vk_lib, "_vkGetDeviceProcAddr", {dev_handle, f.text("vkCmdTraceRaysNV")});
        alchemy::CallRegs r{};
        r.x[0] = 0x55550000ULL;
        // Args 8..11 are 64-bit, args 12..14 are packed 32-bit uint32_t.
        r.push_stack<std::uint64_t>(0);
        r.push_stack<std::uint64_t>(0);
        r.push_stack<std::uint64_t>(0);
        r.push_stack<std::uint64_t>(0);
        r.push_stack<std::uint32_t>(1920U);
        r.push_stack<std::uint32_t>(1080U);
        r.push_stack<std::uint32_t>(4U);
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_trace, r));
        require(mock_state().seen_trace_dims[0] == 1920U &&
                mock_state().seen_trace_dims[1] == 1080U &&
                mock_state().seen_trace_dims[2] == 4U,
                "15-arg Apple ARM64 4-byte packed stack args (vkCmdTraceRaysNV)");
    }

    // Debug utils callback trampoline: invokes guest on FxEngine thread, safe no-op on detached host thread.
    {
        static std::atomic<int> guest_cb_calls{0};
        guest_cb_calls = 0;
        const auto guest_cb = f.process.install_function("__vulkan_test_debug_cb", [](transmute::CpuState& s, transmute::GuestMemory&) {
            ++guest_cb_calls;
            s.x[0] = VK_FALSE;
        }, "vulkan.test");
        const auto fn_create_dbg = f.call(vk_lib, "_vkGetInstanceProcAddr", {inst_handle, f.text("vkCreateDebugUtilsMessengerEXT")});
        const auto dbg_ci_addr = f.block(sizeof(VkDebugUtilsMessengerCreateInfoEXT));
        auto* dbg_ci = reinterpret_cast<VkDebugUtilsMessengerCreateInfoEXT*>(dbg_ci_addr);
        *dbg_ci = VkDebugUtilsMessengerCreateInfoEXT{};
        dbg_ci->sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dbg_ci->pfnUserCallback = reinterpret_cast<PFN_vkDebugUtilsMessengerCallbackEXT>(guest_cb);
        const auto msg_out = f.block(8);
        alchemy::CallRegs r{};
        r.x[0] = inst_handle; r.x[1] = dbg_ci_addr; r.x[2] = fake_alloc; r.x[3] = msg_out;
        require(static_cast<std::int32_t>(alchemy::engine_call_regs(f.engine, fn_create_dbg, r).x0) == VK_SUCCESS,
                "vkCreateDebugUtilsMessengerEXT");
        require(mock_state().last_debug_cb != nullptr, "debug trampoline installed");

        // Trigger from a detached host thread (FxEngine::current() == nullptr): must NOT invoke guest!
        VkDebugUtilsMessengerCallbackDataEXT cbd{};
        cbd.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CALLBACK_DATA_EXT;
        cbd.pMessage = "detached test message";
        std::thread detached([&] {
            mock_state().last_debug_cb(VK_DEBUG_UTILS_MESSAGE_SEVERITY_INFO_BIT_EXT,
                                       VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT,
                                       &cbd, mock_state().last_debug_user);
        });
        detached.join();
        require(guest_cb_calls.load() == 0, "detached host thread must not execute guest callback");

        const auto fn_destroy_dbg = f.call(vk_lib, "_vkGetInstanceProcAddr", {inst_handle, f.text("vkDestroyDebugUtilsMessengerEXT")});
        alchemy::CallRegs dr{};
        dr.x[0] = inst_handle; dr.x[1] = f.engine.read64(msg_out); dr.x[2] = 0;
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_destroy_dbg, dr));
    }

    static_cast<void>(f.call(vk_lib, "_vkDestroyDevice", {dev_handle, fake_alloc}));
    static_cast<void>(f.call(vk_lib, "_vkDestroyInstance", {inst_handle, fake_alloc}));
    require(mock_state().allocator_was_null, "all destructors forced VkAllocationCallbacks to nullptr");
});

} // namespace
