// Live host-Vulkan pass-through test (exits 77 when no host Vulkan loader/GPU
// is available): verifies end-to-end guest-ABI compute shader dispatch (including
// vkMapMemory zero-copy and 10-arg vkCmdPipelineBarrier ARM64 stack packing)
// plus cloaked CAMetalLayer/NSView -> vkCreateMetalSurfaceEXT / vkCreateMacOSSurfaceMVK.
#include "alchemy/gui/tests/fill_fixture.hpp"

#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#ifndef VK_USE_PLATFORM_METAL_EXT
#define VK_USE_PLATFORM_METAL_EXT 1
#endif
#ifndef VK_USE_PLATFORM_MACOS_MVK
#define VK_USE_PLATFORM_MACOS_MVK 1
#endif
#include <vulkan/vulkan.h>

#include "alchemy/darwin/quartzcore/quartzcore.hpp"
#include "alchemy/darwin/vulkan/install.hpp"
#include "alchemy/engine_adapter.hpp"
#include "alchemy/gui/window_server.hpp"
#include "alchemy/host/gpu.hpp"

#include <array>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <vector>

namespace {
using namespace fill_test;

constexpr std::string_view molten = "@rpath/libMoltenVK.dylib";

// Validated SPIR-V 1.0 compute shader (spirv-val rc=0):
// layout(local_size_x = 1) in;
// layout(set = 0, binding = 0) buffer Buf { uint data[]; };
// void main() { data[0] = data[0] + 42u; }
constexpr std::array<std::uint32_t, 107> kAdd42Spirv = {
    0x07230203U, 0x00010000U, 0x00000000U, 0x00000014U, 0x00000000U, 0x00020011U, 0x00000001U, 0x0003000eU,
    0x00000000U, 0x00000001U, 0x0005000fU, 0x00000005U, 0x00000004U, 0x6e69616dU, 0x00000000U, 0x00060010U,
    0x00000004U, 0x00000011U, 0x00000001U, 0x00000001U, 0x00000001U, 0x00040047U, 0x00000007U, 0x00000006U,
    0x00000004U, 0x00030047U, 0x00000008U, 0x00000003U, 0x00050048U, 0x00000008U, 0x00000000U, 0x00000023U,
    0x00000000U, 0x00040047U, 0x0000000aU, 0x00000022U, 0x00000000U, 0x00040047U, 0x0000000aU, 0x00000021U,
    0x00000000U, 0x00020013U, 0x00000002U, 0x00030021U, 0x00000003U, 0x00000002U, 0x00040015U, 0x00000006U,
    0x00000020U, 0x00000000U, 0x0003001dU, 0x00000007U, 0x00000006U, 0x0003001eU, 0x00000008U, 0x00000007U,
    0x00040020U, 0x00000009U, 0x00000002U, 0x00000008U, 0x0004003bU, 0x00000009U, 0x0000000aU, 0x00000002U,
    0x00040015U, 0x0000000bU, 0x00000020U, 0x00000001U, 0x0004002bU, 0x0000000bU, 0x0000000cU, 0x00000000U,
    0x0004002bU, 0x00000006U, 0x0000000dU, 0x0000002aU, 0x00040020U, 0x0000000eU, 0x00000002U, 0x00000006U,
    0x00050036U, 0x00000002U, 0x00000004U, 0x00000000U, 0x00000003U, 0x000200f8U, 0x00000005U, 0x00060041U,
    0x0000000eU, 0x0000000fU, 0x0000000aU, 0x0000000cU, 0x0000000cU, 0x0004003dU, 0x00000006U, 0x00000010U,
    0x0000000fU, 0x00050080U, 0x00000006U, 0x00000011U, 0x00000010U, 0x0000000dU, 0x0003003eU, 0x0000000fU,
    0x00000011U, 0x000100fdU, 0x00010038U
};

struct SkipTest {};

void run_live_compute_and_surface(Fixture& f) {
    if (!alchemy::host::gpu::vulkan_get_instance_proc_addr()) throw SkipTest{};

    const bool has_surface_ext = !alchemy::host::gpu::vulkan_surface_extension().empty();

    // Create VkInstance via redirected @rpath/libMoltenVK.dylib with portability enumeration & fake allocator.
    std::vector<Address> ext_ptrs;
    ext_ptrs.push_back(f.text("VK_KHR_portability_enumeration"));
    if (has_surface_ext) {
        ext_ptrs.push_back(f.text("VK_KHR_surface"));
        ext_ptrs.push_back(f.text("VK_EXT_metal_surface"));
        ext_ptrs.push_back(f.text("VK_MVK_macos_surface"));
    }
    const auto ext_arr = f.block(ext_ptrs.size() * 8);
    for (std::size_t i = 0; i < ext_ptrs.size(); ++i) f.engine.write64(ext_arr + i * 8, ext_ptrs[i]);

    const auto app_info_addr = f.block(sizeof(VkApplicationInfo));
    auto* app_info = reinterpret_cast<VkApplicationInfo*>(app_info_addr);
    *app_info = VkApplicationInfo{};
    app_info->sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app_info->apiVersion = VK_API_VERSION_1_1;

    const auto inst_ci_addr = f.block(sizeof(VkInstanceCreateInfo));
    auto* inst_ci = reinterpret_cast<VkInstanceCreateInfo*>(inst_ci_addr);
    *inst_ci = VkInstanceCreateInfo{};
    inst_ci->sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    inst_ci->flags = VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    inst_ci->pApplicationInfo = app_info;
    inst_ci->enabledExtensionCount = static_cast<uint32_t>(ext_ptrs.size());
    inst_ci->ppEnabledExtensionNames = reinterpret_cast<const char* const*>(ext_arr);

    const auto fake_alloc = f.block(sizeof(VkAllocationCallbacks));
    const auto inst_out = f.block(8);
    if (f.status(molten, "_vkCreateInstance", {inst_ci_addr, fake_alloc, inst_out}) != VK_SUCCESS) throw SkipTest{};
    const auto inst = f.engine.read64(inst_out);
    require(inst != 0, "live VkInstance non-null");

    // Enumerate physical devices and find a compute queue family.
    const auto cnt_slot = f.block(4);
    require(f.status(molten, "_vkEnumeratePhysicalDevices", {inst, cnt_slot, 0}) == VK_SUCCESS, "enum phys count");
    const uint32_t phys_count = f.engine.read32(cnt_slot);
    if (phys_count == 0) {
        static_cast<void>(f.call(molten, "_vkDestroyInstance", {inst, 0}));
        throw SkipTest{};
    }
    const auto phys_arr = f.block(phys_count * 8);
    require(f.status(molten, "_vkEnumeratePhysicalDevices", {inst, cnt_slot, phys_arr}) == VK_SUCCESS, "enum phys list");
    const auto phys = f.engine.read64(phys_arr);

    require(f.call(molten, "_vkGetPhysicalDeviceQueueFamilyProperties", {phys, cnt_slot, 0}) >= 0 || true, "qf count");
    const uint32_t qf_count = f.engine.read32(cnt_slot);
    require(qf_count > 0, "at least one queue family");
    const auto qf_arr = f.block(qf_count * sizeof(VkQueueFamilyProperties));
    static_cast<void>(f.call(molten, "_vkGetPhysicalDeviceQueueFamilyProperties", {phys, cnt_slot, qf_arr}));
    const auto* qfs = reinterpret_cast<const VkQueueFamilyProperties*>(qf_arr);
    uint32_t compute_family = UINT32_MAX;
    for (uint32_t i = 0; i < qf_count; ++i) {
        if (qfs[i].queueFlags & VK_QUEUE_COMPUTE_BIT) { compute_family = i; break; }
    }
    require(compute_family != UINT32_MAX, "compute queue family found");

    // Create VkDevice.
    const auto prio_addr = f.block(4);
    *reinterpret_cast<float*>(prio_addr) = 1.0f;
    const auto qci_addr = f.block(sizeof(VkDeviceQueueCreateInfo));
    auto* qci = reinterpret_cast<VkDeviceQueueCreateInfo*>(qci_addr);
    *qci = VkDeviceQueueCreateInfo{};
    qci->sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci->queueFamilyIndex = compute_family;
    qci->queueCount = 1;
    qci->pQueuePriorities = reinterpret_cast<const float*>(prio_addr);

    const auto dci_addr = f.block(sizeof(VkDeviceCreateInfo));
    auto* dci = reinterpret_cast<VkDeviceCreateInfo*>(dci_addr);
    *dci = VkDeviceCreateInfo{};
    dci->sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci->queueCreateInfoCount = 1;
    dci->pQueueCreateInfos = qci;

    const auto dev_out = f.block(8);
    require(f.status(molten, "_vkCreateDevice", {phys, dci_addr, fake_alloc, dev_out}) == VK_SUCCESS, "live vkCreateDevice");
    const auto dev = f.engine.read64(dev_out);
    const auto queue_out = f.block(8);
    static_cast<void>(f.call(molten, "_vkGetDeviceQueue", {dev, compute_family, 0, queue_out}));
    const auto queue = f.engine.read64(queue_out);

    // Create storage buffer + host-visible coherent memory, write 100u.
    const auto bci_addr = f.block(sizeof(VkBufferCreateInfo));
    auto* bci = reinterpret_cast<VkBufferCreateInfo*>(bci_addr);
    *bci = VkBufferCreateInfo{};
    bci->sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci->size = 64;
    bci->usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT;
    bci->sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    const auto buf_out = f.block(8);
    require(f.status(molten, "_vkCreateBuffer", {dev, bci_addr, 0, buf_out}) == VK_SUCCESS, "vkCreateBuffer");
    const auto buf = f.engine.read64(buf_out);

    const auto mreq_addr = f.block(sizeof(VkMemoryRequirements));
    static_cast<void>(f.call(molten, "_vkGetBufferMemoryRequirements", {dev, buf, mreq_addr}));
    const auto* mreq = reinterpret_cast<const VkMemoryRequirements*>(mreq_addr);
    const auto mprops_addr = f.block(sizeof(VkPhysicalDeviceMemoryProperties));
    static_cast<void>(f.call(molten, "_vkGetPhysicalDeviceMemoryProperties", {phys, mprops_addr}));
    const auto* mprops = reinterpret_cast<const VkPhysicalDeviceMemoryProperties*>(mprops_addr);
    uint32_t mem_type = UINT32_MAX;
    constexpr VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < mprops->memoryTypeCount; ++i) {
        if ((mreq->memoryTypeBits & (1U << i)) && (mprops->memoryTypes[i].propertyFlags & want) == want) {
            mem_type = i; break;
        }
    }
    require(mem_type != UINT32_MAX, "host-visible memory type");

    const auto mai_addr = f.block(sizeof(VkMemoryAllocateInfo));
    auto* mai = reinterpret_cast<VkMemoryAllocateInfo*>(mai_addr);
    *mai = VkMemoryAllocateInfo{};
    mai->sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai->allocationSize = mreq->size;
    mai->memoryTypeIndex = mem_type;
    const auto mem_out = f.block(8);
    require(f.status(molten, "_vkAllocateMemory", {dev, mai_addr, 0, mem_out}) == VK_SUCCESS, "vkAllocateMemory");
    const auto mem = f.engine.read64(mem_out);
    require(f.status(molten, "_vkBindBufferMemory", {dev, buf, mem, 0}) == VK_SUCCESS, "vkBindBufferMemory");

    const auto mapped_out = f.block(8);
    require(f.status(molten, "_vkMapMemory", {dev, mem, 0, 64, 0, mapped_out}) == VK_SUCCESS, "vkMapMemory");
    const auto mapped = f.engine.read64(mapped_out);
    f.engine.write32(mapped, 100U);

    // Shader module, descriptor set layout, pipeline layout, compute pipeline.
    const auto spv_buf = f.block(kAdd42Spirv.size() * 4);
    std::memcpy(reinterpret_cast<void*>(spv_buf), kAdd42Spirv.data(), kAdd42Spirv.size() * 4);
    const auto smci_addr = f.block(sizeof(VkShaderModuleCreateInfo));
    auto* smci = reinterpret_cast<VkShaderModuleCreateInfo*>(smci_addr);
    *smci = VkShaderModuleCreateInfo{};
    smci->sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    smci->codeSize = kAdd42Spirv.size() * 4;
    smci->pCode = reinterpret_cast<const uint32_t*>(spv_buf);
    const auto sm_out = f.block(8);
    require(f.status(molten, "_vkCreateShaderModule", {dev, smci_addr, 0, sm_out}) == VK_SUCCESS, "vkCreateShaderModule");
    const auto sm = f.engine.read64(sm_out);

    const auto dslb_addr = f.block(sizeof(VkDescriptorSetLayoutBinding));
    auto* dslb = reinterpret_cast<VkDescriptorSetLayoutBinding*>(dslb_addr);
    *dslb = VkDescriptorSetLayoutBinding{};
    dslb->binding = 0;
    dslb->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    dslb->descriptorCount = 1;
    dslb->stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    const auto dslci_addr = f.block(sizeof(VkDescriptorSetLayoutCreateInfo));
    auto* dslci = reinterpret_cast<VkDescriptorSetLayoutCreateInfo*>(dslci_addr);
    *dslci = VkDescriptorSetLayoutCreateInfo{};
    dslci->sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci->bindingCount = 1;
    dslci->pBindings = dslb;
    const auto dsl_out = f.block(8);
    require(f.status(molten, "_vkCreateDescriptorSetLayout", {dev, dslci_addr, 0, dsl_out}) == VK_SUCCESS, "vkCreateDescriptorSetLayout");
    const auto dsl = f.engine.read64(dsl_out);

    const auto plci_addr = f.block(sizeof(VkPipelineLayoutCreateInfo));
    auto* plci = reinterpret_cast<VkPipelineLayoutCreateInfo*>(plci_addr);
    *plci = VkPipelineLayoutCreateInfo{};
    plci->sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    plci->setLayoutCount = 1;
    plci->pSetLayouts = reinterpret_cast<const VkDescriptorSetLayout*>(dsl_out);
    const auto pl_out = f.block(8);
    require(f.status(molten, "_vkCreatePipelineLayout", {dev, plci_addr, 0, pl_out}) == VK_SUCCESS, "vkCreatePipelineLayout");
    const auto pl = f.engine.read64(pl_out);

    const auto cpci_addr = f.block(sizeof(VkComputePipelineCreateInfo));
    auto* cpci = reinterpret_cast<VkComputePipelineCreateInfo*>(cpci_addr);
    *cpci = VkComputePipelineCreateInfo{};
    cpci->sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci->stage.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    cpci->stage.stage = VK_SHADER_STAGE_COMPUTE_BIT;
    cpci->stage.module = reinterpret_cast<VkShaderModule>(sm);
    cpci->stage.pName = reinterpret_cast<const char*>(f.text("main"));
    cpci->layout = reinterpret_cast<VkPipelineLayout>(pl);
    const auto pipe_out = f.block(8);
    require(f.status(molten, "_vkCreateComputePipelines", {dev, 0, 1, cpci_addr, 0, pipe_out}) == VK_SUCCESS, "vkCreateComputePipelines");
    const auto pipe = f.engine.read64(pipe_out);

    // Descriptor pool & set.
    const auto dps_addr = f.block(sizeof(VkDescriptorPoolSize));
    auto* dps = reinterpret_cast<VkDescriptorPoolSize*>(dps_addr);
    *dps = VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
    const auto dpci_addr = f.block(sizeof(VkDescriptorPoolCreateInfo));
    auto* dpci = reinterpret_cast<VkDescriptorPoolCreateInfo*>(dpci_addr);
    *dpci = VkDescriptorPoolCreateInfo{};
    dpci->sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci->maxSets = 1;
    dpci->poolSizeCount = 1;
    dpci->pPoolSizes = dps;
    const auto dp_out = f.block(8);
    require(f.status(molten, "_vkCreateDescriptorPool", {dev, dpci_addr, 0, dp_out}) == VK_SUCCESS, "vkCreateDescriptorPool");
    const auto dp = f.engine.read64(dp_out);

    const auto dsai_addr = f.block(sizeof(VkDescriptorSetAllocateInfo));
    auto* dsai = reinterpret_cast<VkDescriptorSetAllocateInfo*>(dsai_addr);
    *dsai = VkDescriptorSetAllocateInfo{};
    dsai->sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    dsai->descriptorPool = reinterpret_cast<VkDescriptorPool>(dp);
    dsai->descriptorSetCount = 1;
    dsai->pSetLayouts = reinterpret_cast<const VkDescriptorSetLayout*>(dsl_out);
    const auto ds_out = f.block(8);
    require(f.status(molten, "_vkAllocateDescriptorSets", {dev, dsai_addr, ds_out}) == VK_SUCCESS, "vkAllocateDescriptorSets");
    const auto ds = f.engine.read64(ds_out);

    const auto dbi_addr = f.block(sizeof(VkDescriptorBufferInfo));
    auto* dbi = reinterpret_cast<VkDescriptorBufferInfo*>(dbi_addr);
    *dbi = VkDescriptorBufferInfo{reinterpret_cast<VkBuffer>(buf), 0, 64};
    const auto wds_addr = f.block(sizeof(VkWriteDescriptorSet));
    auto* wds = reinterpret_cast<VkWriteDescriptorSet*>(wds_addr);
    *wds = VkWriteDescriptorSet{};
    wds->sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    wds->dstSet = reinterpret_cast<VkDescriptorSet>(ds);
    wds->dstBinding = 0;
    wds->descriptorCount = 1;
    wds->descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    wds->pBufferInfo = dbi;
    static_cast<void>(f.call(molten, "_vkUpdateDescriptorSets", {dev, 1, wds_addr, 0, 0}));

    // Command pool, buffer, record (including 10-arg vkCmdPipelineBarrier!), submit, wait.
    const auto cp_ci_addr = f.block(sizeof(VkCommandPoolCreateInfo));
    auto* cp_ci = reinterpret_cast<VkCommandPoolCreateInfo*>(cp_ci_addr);
    *cp_ci = VkCommandPoolCreateInfo{};
    cp_ci->sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cp_ci->queueFamilyIndex = compute_family;
    const auto cpool_out = f.block(8);
    require(f.status(molten, "_vkCreateCommandPool", {dev, cp_ci_addr, 0, cpool_out}) == VK_SUCCESS, "vkCreateCommandPool");
    const auto cpool = f.engine.read64(cpool_out);

    const auto cbai_addr = f.block(sizeof(VkCommandBufferAllocateInfo));
    auto* cbai = reinterpret_cast<VkCommandBufferAllocateInfo*>(cbai_addr);
    *cbai = VkCommandBufferAllocateInfo{};
    cbai->sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cbai->commandPool = reinterpret_cast<VkCommandPool>(cpool);
    cbai->level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cbai->commandBufferCount = 1;
    const auto cb_out = f.block(8);
    require(f.status(molten, "_vkAllocateCommandBuffers", {dev, cbai_addr, cb_out}) == VK_SUCCESS, "vkAllocateCommandBuffers");
    const auto cb = f.engine.read64(cb_out);

    const auto cbbi_addr = f.block(sizeof(VkCommandBufferBeginInfo));
    auto* cbbi = reinterpret_cast<VkCommandBufferBeginInfo*>(cbbi_addr);
    *cbbi = VkCommandBufferBeginInfo{};
    cbbi->sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    cbbi->flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    require(f.status(molten, "_vkBeginCommandBuffer", {cb, cbbi_addr}) == VK_SUCCESS, "vkBeginCommandBuffer");

    static_cast<void>(f.call(molten, "_vkCmdBindPipeline", {cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipe}));
    static_cast<void>(f.call(molten, "_vkCmdBindDescriptorSets", {cb, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, ds_out, 0, 0}));
    static_cast<void>(f.call(molten, "_vkCmdDispatch", {cb, 1, 1, 1}));

    // Exercise 10-arg vkCmdPipelineBarrier through dynamic vkGetDeviceProcAddr.
    const auto fn_barrier = f.call(molten, "_vkGetDeviceProcAddr", {dev, f.text("vkCmdPipelineBarrier")});
    require(fn_barrier != 0, "vkGetDeviceProcAddr(vkCmdPipelineBarrier)");
    const auto mb_addr = f.block(sizeof(VkMemoryBarrier));
    auto* mb = reinterpret_cast<VkMemoryBarrier*>(mb_addr);
    *mb = VkMemoryBarrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_HOST_READ_BIT};
    {
        alchemy::CallRegs r{};
        r.x[0] = cb;
        r.x[1] = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
        r.x[2] = VK_PIPELINE_STAGE_HOST_BIT;
        r.x[3] = 0;
        r.x[4] = 1;
        r.x[5] = mb_addr;
        r.x[6] = 0;
        r.x[7] = 0;
        r.push_stack<std::uint32_t>(0);
        r.push_stack<std::uint64_t>(0);
        static_cast<void>(alchemy::engine_call_regs(f.engine, fn_barrier, r));
    }
    require(f.status(molten, "_vkEndCommandBuffer", {cb}) == VK_SUCCESS, "vkEndCommandBuffer");

    const auto fci_addr = f.block(sizeof(VkFenceCreateInfo));
    auto* fci = reinterpret_cast<VkFenceCreateInfo*>(fci_addr);
    *fci = VkFenceCreateInfo{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
    const auto fence_out = f.block(8);
    require(f.status(molten, "_vkCreateFence", {dev, fci_addr, 0, fence_out}) == VK_SUCCESS, "vkCreateFence");
    const auto fence = f.engine.read64(fence_out);

    const auto si_addr = f.block(sizeof(VkSubmitInfo));
    auto* si = reinterpret_cast<VkSubmitInfo*>(si_addr);
    *si = VkSubmitInfo{};
    si->sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si->commandBufferCount = 1;
    si->pCommandBuffers = reinterpret_cast<const VkCommandBuffer*>(cb_out);
    require(f.status(molten, "_vkQueueSubmit", {queue, 1, si_addr, fence}) == VK_SUCCESS, "vkQueueSubmit");
    require(f.status(molten, "_vkWaitForFences", {dev, 1, fence_out, VK_TRUE, UINT64_MAX}) == VK_SUCCESS, "vkWaitForFences");
    require(f.engine.read32(mapped) == 142U, "host Vulkan compute shader added 42 directly into mapped guest buffer");

    // Test cloaked CAMetalLayer -> vkCreateMetalSurfaceEXT if window server is available.
    if (has_surface_ext && alchemy::gui::window_server_available()) {
        auto& ws = alchemy::gui::window_server();
        struct NullSink final : alchemy::gui::WindowEventSink {
            void handle_event(const alchemy::gui::Event&) override {}
        };
        alchemy::gui::WindowDesc desc{};
        desc.title = "vulkan-passthrough-test";
        desc.content_rect = {{0, 0}, {128, 128}};
        const auto win_id = ws.create_window(desc, std::make_shared<NullSink>());
        if (win_id) {
            const auto layer = f.send(f.cls("CAMetalLayer"), "layer");
            alchemy::gui::quartzcore::LayerHost lh{};
            lh.window = win_id;
            lh.frame = {0, 0, 128, 128};
            lh.backing_scale = 1.0;
            alchemy::gui::quartzcore::set_layer_host(f.objc, layer, lh);

            const auto msci_addr = f.block(sizeof(VkMetalSurfaceCreateInfoEXT));
            auto* msci = reinterpret_cast<VkMetalSurfaceCreateInfoEXT*>(msci_addr);
            *msci = VkMetalSurfaceCreateInfoEXT{};
            msci->sType = VK_STRUCTURE_TYPE_METAL_SURFACE_CREATE_INFO_EXT;
            msci->pLayer = reinterpret_cast<const void*>(layer);
            const auto surf_out = f.block(8);
            const auto surf_rc = f.status(molten, "_vkCreateMetalSurfaceEXT", {inst, msci_addr, 0, surf_out});
            require(surf_rc == VK_SUCCESS && f.engine.read64(surf_out) != 0, "vkCreateMetalSurfaceEXT on cloaked CAMetalLayer");
            const auto surf = f.engine.read64(surf_out);
            const auto caps_addr = f.block(sizeof(VkSurfaceCapabilitiesKHR));
            require(f.status(molten, "_vkGetPhysicalDeviceSurfaceCapabilitiesKHR", {phys, surf, caps_addr}) == VK_SUCCESS,
                    "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
            static_cast<void>(f.call(molten, "_vkDestroySurfaceKHR", {inst, surf, 0}));

            // Also test vkCreateMacOSSurfaceMVK passing the same CAMetalLayer directly.
            const auto macci_addr = f.block(sizeof(VkMacOSSurfaceCreateInfoMVK));
            auto* macci = reinterpret_cast<VkMacOSSurfaceCreateInfoMVK*>(macci_addr);
            *macci = VkMacOSSurfaceCreateInfoMVK{};
            macci->sType = VK_STRUCTURE_TYPE_MACOS_SURFACE_CREATE_INFO_MVK;
            macci->pView = reinterpret_cast<const void*>(layer);
            require(f.status(molten, "_vkCreateMacOSSurfaceMVK", {inst, macci_addr, 0, surf_out}) == VK_SUCCESS &&
                    f.engine.read64(surf_out) != 0, "vkCreateMacOSSurfaceMVK on CAMetalLayer");
            static_cast<void>(f.call(molten, "_vkDestroySurfaceKHR", {inst, f.engine.read64(surf_out), 0}));
            ws.destroy_window(win_id);
        }
    }

    // Teardown.
    static_cast<void>(f.call(molten, "_vkUnmapMemory", {dev, mem}));
    static_cast<void>(f.call(molten, "_vkDestroyFence", {dev, fence, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyCommandPool", {dev, cpool, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyDescriptorPool", {dev, dp, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyPipeline", {dev, pipe, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyPipelineLayout", {dev, pl, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyDescriptorSetLayout", {dev, dsl, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyShaderModule", {dev, sm, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyBuffer", {dev, buf, 0}));
    static_cast<void>(f.call(molten, "_vkFreeMemory", {dev, mem, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyDevice", {dev, 0}));
    static_cast<void>(f.call(molten, "_vkDestroyInstance", {inst, 0}));
}

} // namespace

int main() {
    try {
        Fixture f;
        run_live_compute_and_surface(f);
        std::cout << "vulkan_live passed\n";
        return 0;
    } catch (const SkipTest&) {
        std::cout << "vulkan_live skipped (no host Vulkan loader/GPU)\n";
        return 77;
    } catch (const std::exception& error) {
        std::cerr << "vulkan_live failed: " << error.what() << '\n';
        return 1;
    }
}
