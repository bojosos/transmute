#include "alchemy/darwin/metal/commands.hpp"

#include "alchemy/darwin/metal/bindless.hpp"

#include "alchemy/host/time.hpp"
#include "alchemy/perf.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <tuple>

// Metal command buffers and encoders on Vulkan. See commands.hpp.
namespace alchemy::metal {
namespace {

constexpr VkDeviceSize chunk_size = 1ULL << 20;
constexpr VkDeviceSize bytes_alignment = 64;

// Set once the process asked for a command buffer's GPU times
// (CommandBuffer::want_gpu_times): later command buffers record them.
std::atomic<bool> gpu_times_wanted{};

// Upload memory recycled between command buffers of one device.
struct UploadPool {
    Device* device{};
    std::mutex mutex;
    struct Entry { VkBuffer buffer{}; Allocation memory; VkDeviceAddress address{}; VkDeviceSize size{}; };
    std::vector<Entry> free;
    Entry acquire(VkDeviceSize minimum) {
        {
            std::lock_guard lock(mutex);
            for (auto it = free.begin(); it != free.end(); ++it)
                if (it->size >= minimum) { auto entry = *it; free.erase(it); return entry; }
        }
        Entry entry;
        entry.size = std::max(chunk_size, (minimum + chunk_size - 1) / chunk_size * chunk_size);
        VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        info.size = entry.size;
        info.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
                     VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT;
#ifdef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
        if (device->acceleration_structure)
            info.usage |= VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR;
#endif
        check(device->vk.vkCreateBuffer(device->device, &info, nullptr, &entry.buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        device->vk.vkGetBufferMemoryRequirements(device->device, entry.buffer, &requirements);
        entry.memory = device->allocate(requirements, MemoryKind::host_visible, false);
        check(device->vk.vkBindBufferMemory(device->device, entry.buffer, entry.memory.memory, entry.memory.offset),
              "vkBindBufferMemory");
        VkBufferDeviceAddressInfo address{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
        address.buffer = entry.buffer;
        entry.address = device->vk.vkGetBufferDeviceAddress(device->device, &address);
        return entry;
    }
    void release(Entry entry) {
        std::lock_guard lock(mutex);
        // Keep a bounded pool; give the rest back.
        if (free.size() < 64) { free.push_back(entry); return; }
        device->vk.vkDestroyBuffer(device->device, entry.buffer, nullptr);
        device->free(entry.memory);
    }
    void cleanup() {
        for (auto& entry : free) {
            device->vk.vkDestroyBuffer(device->device, entry.buffer, nullptr);
            device->free(entry.memory);
        }
        free.clear();
    }
};

UploadPool& upload_pool(Device& device) {
    return device.extension<UploadPool>("metal.upload", [&] {
        auto pool = std::make_shared<UploadPool>();
        pool->device = &device;
        return pool;
    });
}

// Descriptors written for bindings the guest left empty (Metal leaves them
// undefined; Vulkan requires valid descriptors): a 1x1 transparent black
// texture of every view type, a nearest sampler and a texel buffer.
struct Fallbacks {
    Device* device{};
    std::mutex mutex;
    bool created{};
    VkImage image_1d{}, image_2d{}, image_3d{};
    Allocation memory_1d, memory_2d, memory_3d;
    std::map<VkImageViewType, VkImageView> views;
    VkSampler sampler{};
    VkSampler compare_sampler{};
    VkBuffer buffer{};
    Allocation buffer_memory;
    VkBufferView buffer_view{};
    void create() {
        auto& d = *device;
        const auto make_image = [&](VkImageType type, std::uint32_t layers, VkImageCreateFlags flags, VkImage& image,
                                    Allocation& memory) {
            VkImageCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
            info.flags = flags;
            info.imageType = type;
            info.format = VK_FORMAT_R8G8B8A8_UNORM;
            info.extent = {1, 1, 1};
            info.mipLevels = 1;
            info.arrayLayers = layers;
            info.samples = VK_SAMPLE_COUNT_1_BIT;
            info.tiling = VK_IMAGE_TILING_OPTIMAL;
            info.usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
            check(d.vk.vkCreateImage(d.device, &info, nullptr, &image), "vkCreateImage");
            VkMemoryRequirements requirements{};
            d.vk.vkGetImageMemoryRequirements(d.device, image, &requirements);
            memory = d.allocate(requirements, MemoryKind::device_local, true);
            check(d.vk.vkBindImageMemory(d.device, image, memory.memory, memory.offset), "vkBindImageMemory");
            d.queue_initial_layout(image, VK_IMAGE_ASPECT_COLOR_BIT);
        };
        make_image(VK_IMAGE_TYPE_1D, 1, 0, image_1d, memory_1d);
        make_image(VK_IMAGE_TYPE_2D, 6, VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT, image_2d, memory_2d);
        make_image(VK_IMAGE_TYPE_3D, 1, 0, image_3d, memory_3d);
        const auto make_view = [&](VkImageViewType type, VkImage image, std::uint32_t layers) {
            VkImageViewCreateInfo info{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
            info.image = image;
            info.viewType = type;
            info.format = VK_FORMAT_R8G8B8A8_UNORM;
            info.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
            VkImageView view{};
            check(d.vk.vkCreateImageView(d.device, &info, nullptr, &view), "vkCreateImageView");
            views[type] = view;
        };
        make_view(VK_IMAGE_VIEW_TYPE_1D, image_1d, 1);
        make_view(VK_IMAGE_VIEW_TYPE_1D_ARRAY, image_1d, 1);
        make_view(VK_IMAGE_VIEW_TYPE_2D, image_2d, 1);
        make_view(VK_IMAGE_VIEW_TYPE_2D_ARRAY, image_2d, 1);
        make_view(VK_IMAGE_VIEW_TYPE_CUBE, image_2d, 6);
        if (d.features10.imageCubeArray) make_view(VK_IMAGE_VIEW_TYPE_CUBE_ARRAY, image_2d, 6);
        make_view(VK_IMAGE_VIEW_TYPE_3D, image_3d, 1);
        VkSamplerCreateInfo sampler_create{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        check(d.vk.vkCreateSampler(d.device, &sampler_create, nullptr, &sampler), "vkCreateSampler");
        sampler_create.compareEnable = VK_TRUE;
        sampler_create.compareOp = VK_COMPARE_OP_NEVER;
        check(d.vk.vkCreateSampler(d.device, &sampler_create, nullptr, &compare_sampler), "vkCreateSampler");
        VkBufferCreateInfo buffer_info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        buffer_info.size = 256;
        buffer_info.usage = VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_TEXEL_BUFFER_BIT;
        check(d.vk.vkCreateBuffer(d.device, &buffer_info, nullptr, &buffer), "vkCreateBuffer");
        VkMemoryRequirements requirements{};
        d.vk.vkGetBufferMemoryRequirements(d.device, buffer, &requirements);
        buffer_memory = d.allocate(requirements, MemoryKind::device_local, false);
        check(d.vk.vkBindBufferMemory(d.device, buffer, buffer_memory.memory, buffer_memory.offset), "vkBindBufferMemory");
        VkBufferViewCreateInfo view_info{VK_STRUCTURE_TYPE_BUFFER_VIEW_CREATE_INFO};
        view_info.buffer = buffer;
        view_info.format = VK_FORMAT_R8G8B8A8_UNORM;
        view_info.range = VK_WHOLE_SIZE;
        check(d.vk.vkCreateBufferView(d.device, &view_info, nullptr, &buffer_view), "vkCreateBufferView");
        created = true;
    }
    VkImageView view(VkImageViewType type) {
        std::lock_guard lock(mutex);
        if (!created) create();
        const auto found = views.find(type);
        return found == views.end() ? views.at(VK_IMAGE_VIEW_TYPE_2D) : found->second;
    }
    // The fallback images are storage-capable RGBA8 with identity views.
    VkImageView storage_view(VkImageViewType type) { return view(type); }
    VkSampler default_sampler(bool compare = false) {
        std::lock_guard lock(mutex);
        if (!created) create();
        return compare ? compare_sampler : sampler;
    }
    VkBufferView texel_buffer() { std::lock_guard lock(mutex); if (!created) create(); return buffer_view; }
    void cleanup() {
        if (!created) return;
        auto& d = *device;
        for (const auto& [type, view] : views) d.vk.vkDestroyImageView(d.device, view, nullptr);
        d.vk.vkDestroySampler(d.device, sampler, nullptr);
        d.vk.vkDestroySampler(d.device, compare_sampler, nullptr);
        d.vk.vkDestroyBufferView(d.device, buffer_view, nullptr);
        d.vk.vkDestroyBuffer(d.device, buffer, nullptr);
        d.free(buffer_memory);
        for (auto [image, memory] : {std::pair{image_1d, &memory_1d}, std::pair{image_2d, &memory_2d}, std::pair{image_3d, &memory_3d}}) {
            d.cancel_initial_layout(image);
            d.vk.vkDestroyImage(d.device, image, nullptr);
            d.free(*memory);
        }
        created = false;
    }
};

Fallbacks& fallbacks(Device& device) {
    return device.extension<Fallbacks>("metal.fallbacks", [&] {
        auto value = std::make_shared<Fallbacks>();
        value->device = &device;
        return value;
    });
}

bool trace_indirect() {
    static const bool enabled = [] {
#ifdef _MSC_VER
        char* buffer = nullptr;
        std::size_t length = 0;
        bool value = false;
        if (_dupenv_s(&buffer, &length, "ALCHEMY_METAL_TRACE_INDIRECT") == 0 && buffer) {
            value = buffer[0] && std::strcmp(buffer, "0") != 0;
            std::free(buffer);
        }
        return value;
#else
        const char* value = std::getenv("ALCHEMY_METAL_TRACE_INDIRECT");
        return value && value[0] && std::strcmp(value, "0") != 0;
#endif
    }();
    return enabled;
}

// ALCHEMY_METAL_TRACE_PASSES=1: one line per render pass (attachments) and
// per draw (pipeline, fragment function, depth/stencil state) on stderr.
bool trace_passes() {
    static const bool enabled = [] {
#ifdef _MSC_VER
        char* buffer = nullptr;
        std::size_t length = 0;
        bool value = false;
        if (_dupenv_s(&buffer, &length, "ALCHEMY_METAL_TRACE_PASSES") == 0 && buffer) {
            value = buffer[0] && std::strcmp(buffer, "0") != 0;
            std::free(buffer);
        }
        return value;
#else
        const char* value = std::getenv("ALCHEMY_METAL_TRACE_PASSES");
        return value && value[0] && std::strcmp(value, "0") != 0;
#endif
    }();
    return enabled;
}

std::string pipeline_name(const RenderPipeline& pipeline) {
    if (!pipeline.descriptor.label.empty()) return pipeline.descriptor.label;
    return pipeline.descriptor.vertex ? pipeline.descriptor.vertex->name() : std::string("render pipeline");
}

VkImageViewType fallback_view_type(msl::TextureType type) {
    switch (type) {
    case msl::TextureType::texture1d: return VK_IMAGE_VIEW_TYPE_1D;
    case msl::TextureType::texture1d_array: return VK_IMAGE_VIEW_TYPE_1D_ARRAY;
    case msl::TextureType::texture2d_array: case msl::TextureType::depth2d_array: return VK_IMAGE_VIEW_TYPE_2D_ARRAY;
    case msl::TextureType::texture3d: return VK_IMAGE_VIEW_TYPE_3D;
    case msl::TextureType::texture_cube: case msl::TextureType::depth_cube: return VK_IMAGE_VIEW_TYPE_CUBE;
    case msl::TextureType::texture_cube_array: case msl::TextureType::depth_cube_array: return VK_IMAGE_VIEW_TYPE_CUBE_ARRAY;
    default: return VK_IMAGE_VIEW_TYPE_2D;
    }
}

VkAttachmentLoadOp load_op(std::uint32_t action) {
    switch (action) {
    case 0: return VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    case 1: return VK_ATTACHMENT_LOAD_OP_LOAD;
    case 2: return VK_ATTACHMENT_LOAD_OP_CLEAR;
    default: throw std::runtime_error("invalid MTLLoadAction " + std::to_string(action));
    }
}

VkAttachmentStoreOp store_op(std::uint32_t action) {
    // DontCare, Store, MultisampleResolve, StoreAndMultisampleResolve,
    // Unknown, CustomSampleDepthStore.
    return action == 0 || action == 2 ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
}

bool resolves(std::uint32_t action) { return action == 2 || action == 3; }

std::uint32_t div_up(std::uint32_t value, std::uint32_t divisor) { return divisor ? (value + divisor - 1) / divisor : 0; }

} // namespace

// ---- events ---------------------------------------------------------------------------

std::shared_ptr<Event> Event::create(std::shared_ptr<Device> device, bool shared) {
    std::shared_ptr<Event> result(new Event(std::move(device), shared));
    VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO};
    type.semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE;
    VkSemaphoreCreateInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    info.pNext = &type;
    check(result->device->vk.vkCreateSemaphore(result->device->device, &info, nullptr, &result->semaphore), "vkCreateSemaphore");
    return result;
}

Event::~Event() {
    if (!semaphore) return;
    Device* owner = device.get();
    const auto handle = semaphore;
    owner->defer([owner, handle] {
        owner->forget_semaphore(handle);
        owner->vk.vkDestroySemaphore(owner->device, handle, nullptr);
    });
}

std::uint64_t Event::signaled_value() const {
    std::uint64_t value{};
    check(device->vk.vkGetSemaphoreCounterValue(device->device, semaphore, &value), "vkGetSemaphoreCounterValue");
    return value;
}

void Event::signal(std::uint64_t value) {
    device->signal_event_semaphore(semaphore, value);
}

bool Event::wait(std::uint64_t value, std::uint64_t timeout_ns) const {
    VkSemaphoreWaitInfo info{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO};
    info.semaphoreCount = 1;
    info.pSemaphores = &semaphore;
    info.pValues = &value;
    const auto result = device->vk.vkWaitSemaphores(device->device, &info, timeout_ns);
    if (result == VK_TIMEOUT) return false;
    check(result, "vkWaitSemaphores");
    return true;
}

// ---- counter sample buffers ------------------------------------------------------------

std::shared_ptr<CounterSampleBuffer> CounterSampleBuffer::create(std::shared_ptr<Device> device, std::uint32_t count) {
    if (!device->profile().timestamps) throw std::runtime_error("Metal counter sample buffer on a device without timestamps");
    std::shared_ptr<CounterSampleBuffer> result(new CounterSampleBuffer(std::move(device), count));
    VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    info.queryType = VK_QUERY_TYPE_TIMESTAMP;
    info.queryCount = count;
    const auto& vk = result->device->vk;
    check(vk.vkCreateQueryPool(result->device->device, &info, nullptr, &result->pool), "vkCreateQueryPool");
    vk.vkResetQueryPool(result->device->device, result->pool, 0, count);   // every sample starts unwritten
    return result;
}

CounterSampleBuffer::~CounterSampleBuffer() {
    if (!pool) return;
    Device* owner = device.get();
    const auto handle = pool;
    owner->defer([owner, handle] { owner->vk.vkDestroyQueryPool(owner->device, handle, nullptr); });
}

std::vector<std::uint64_t> CounterSampleBuffer::resolve(std::uint32_t first, std::uint32_t length) const {
    if (first > count || length > count - first) throw std::runtime_error("Metal resolveCounterRange: outside the sample buffer");
    std::vector<std::uint64_t> pairs(2 * static_cast<std::size_t>(length));   // value, availability
    std::vector<std::uint64_t> values(length, error_value);
    if (!length) return values;
    const auto result = device->vk.vkGetQueryPoolResults(device->device, pool, first, length, pairs.size() * 8, pairs.data(), 16,
                                                         VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (result != VK_NOT_READY) check(result, "vkGetQueryPoolResults");
    const auto bits = device->timestamp_valid_bits;
    const auto mask = bits >= 64 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
    for (std::uint32_t index = 0; index < length; ++index)
        if (pairs[2 * index + 1]) values[index] = pairs[2 * index] & mask;
    return values;
}

void CounterSampleBuffer::mark_recorded(std::uint32_t index) {
    std::lock_guard lock(mutex_);
    recorded_.at(index) = true;
}

std::vector<bool> CounterSampleBuffer::recorded(std::uint32_t first, std::uint32_t length) const {
    std::lock_guard lock(mutex_);
    return {recorded_.begin() + first, recorded_.begin() + first + length};
}

void CommandBuffer::write_samples(const std::vector<CounterSample>& samples, VkPipelineStageFlags2 stage) {
    for (const auto& sample : samples) {
        if (!sample.buffer || sample.index >= sample.buffer->count) throw std::runtime_error("Metal sample index outside its counter sample buffer");
        retain(sample.buffer);
        sample.buffer->mark_recorded(sample.index);
        device->vk.vkCmdResetQueryPool(current_, sample.buffer->pool, sample.index, 1);
        device->vk.vkCmdWriteTimestamp2(current_, stage, sample.buffer->pool, sample.index);
    }
}

// ---- command buffer lifecycle -----------------------------------------------------------

CommandBuffer::CommandBuffer(std::shared_ptr<Device> owner, bool retained)
    : device(std::move(owner)), retained_references(retained) {}

std::shared_ptr<CommandBuffer> CommandBuffer::create(std::shared_ptr<Device> device, bool retained_references) {
    std::shared_ptr<CommandBuffer> result(new CommandBuffer(std::move(device), retained_references));
    perf::add(perf::mtl_command_buffers);
    result->commands_ = result->device->acquire_commands();
    result->batches_.emplace_back();
    return result;
}

CommandBuffer::~CommandBuffer() {
    if (value_ && !finalized_) {
        // Dropped while the GPU may still run it: the resources (and the
        // completion work, such as visibility results) move to a deferred step.
        struct Retired {
            CommandContext commands;
            std::vector<VkDescriptorPool> pools;
            std::vector<Chunk> chunks;
            std::vector<std::function<void()>> completions;
            std::vector<std::shared_ptr<void>> retained;
        };
        auto retired = std::make_shared<Retired>(Retired{std::move(commands_), std::move(descriptor_pools_),
            std::move(chunks_), std::move(completions_), std::move(retained_)});
        Device* owner = device.get();
        // Keep the device's other objects alive through the retained list.
        owner->defer([owner, retired] {
            for (auto& work : retired->completions) work();
            owner->recycle_commands(std::move(retired->commands));
            for (const auto pool : retired->pools) owner->recycle_descriptor_pool(pool);
            auto& uploads = upload_pool(*owner);
            for (auto& chunk : retired->chunks) uploads.release({chunk.buffer, chunk.memory, chunk.address, chunk.size});
            retired->retained.clear();
        });
        return;
    }
    // Never committed: give the recycled state back (nothing was submitted).
    if (!value_) {
        try {
            if (current_) device->vk.vkEndCommandBuffer(current_);
            device->recycle_commands(std::move(commands_));
            for (const auto pool : descriptor_pools_) device->recycle_descriptor_pool(pool);
            auto& pool = upload_pool(*device);
            for (auto& chunk : chunks_) pool.release({chunk.buffer, chunk.memory, chunk.address, chunk.size});
            if (queries_) device->vk.vkDestroyQueryPool(device->device, queries_, nullptr);
            if (timing_) device->vk.vkDestroyQueryPool(device->device, timing_, nullptr);
        } catch (const std::exception&) {
        }
    }
}

VkCommandBuffer CommandBuffer::recording() {
    if (current_) return current_;
    if (value_) throw std::runtime_error("Metal command buffer was already committed");
    if (commands_.used == commands_.buffers.size()) {
        VkCommandBufferAllocateInfo allocate{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
        allocate.commandPool = commands_.pool;
        allocate.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        allocate.commandBufferCount = 1;
        VkCommandBuffer buffer{};
        check(device->vk.vkAllocateCommandBuffers(device->device, &allocate, &buffer), "vkAllocateCommandBuffers");
        commands_.buffers.push_back(buffer);
    }
    const bool first = commands_.used == 0;
    current_ = commands_.buffers[commands_.used++];
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    check(device->vk.vkBeginCommandBuffer(current_, &begin), "vkBeginCommandBuffer");
    if (first && gpu_times_wanted.load(std::memory_order_relaxed) && device->profile().timestamps) {
        // GPUStartTime: query 0 here, query 1 at the end of commit's recording.
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_TIMESTAMP;
        info.queryCount = 2;
        check(device->vk.vkCreateQueryPool(device->device, &info, nullptr, &timing_), "vkCreateQueryPool");
        device->vk.vkCmdResetQueryPool(current_, timing_, 0, 2);
        device->vk.vkCmdWriteTimestamp2(current_, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, timing_, 0);
    }
    full_barrier();
    return current_;
}

void CommandBuffer::want_gpu_times() noexcept { gpu_times_wanted.store(true, std::memory_order_relaxed); }

CommandBuffer::Times CommandBuffer::times() {
    if (status() != CommandBufferStatus::completed) return {};
    std::lock_guard lock(status_mutex_);
    return times_;
}

// After completion, before the queries are destroyed (finalize).
void CommandBuffer::resolve_times() {
    complete_ns_ = std::max(host::time::monotonic_ns(), submit_ns_);
    Times result{static_cast<double>(submit_ns_) / 1e9, static_cast<double>(complete_ns_) / 1e9, 0, 0};
    result.gpu_start = result.kernel_start;
    result.gpu_end = result.kernel_end;
    if (timing_) {
        std::array<std::uint64_t, 2> ticks{};
        const auto read = device->vk.vkGetQueryPoolResults(device->device, timing_, 0, 2, sizeof(ticks), ticks.data(),
                                                           sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT);
        device->vk.vkDestroyQueryPool(device->device, timing_, nullptr);
        timing_ = VK_NULL_HANDLE;
        const auto bits = device->timestamp_valid_bits;
        const std::uint64_t mask = bits >= 64 || bits == 0 ? ~std::uint64_t{0} : (std::uint64_t{1} << bits) - 1;
        const double period = device->profile().timestamp_period;   // ns per tick
        if (read == VK_SUCCESS && period > 0) {
            const auto duration = static_cast<double>((ticks[1] - ticks[0]) & mask) * period;
            if (const auto now_tick = device->gpu_timestamp()) {
                const auto now_ns = static_cast<double>(host::time::monotonic_ns());
                const auto end_ago = static_cast<double>((*now_tick - ticks[1]) & mask) * period;
                result.gpu_end = (now_ns - end_ago) / 1e9;
            }
            result.gpu_start = result.gpu_end - duration / 1e9;
        }
    }
    std::lock_guard lock(status_mutex_);
    times_ = result;
}

void CommandBuffer::close_recording() {
    if (!current_) return;
    check(device->vk.vkEndCommandBuffer(current_), "vkEndCommandBuffer");
    batches_.back().command_buffers.push_back(current_);
    current_ = VK_NULL_HANDLE;
}

void CommandBuffer::barrier(VkPipelineStageFlags2 source, VkAccessFlags2 source_access, VkPipelineStageFlags2 destination,
                            VkAccessFlags2 destination_access) {
    VkMemoryBarrier2 value{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    value.srcStageMask = source;
    value.srcAccessMask = source_access;
    value.dstStageMask = destination;
    value.dstAccessMask = destination_access;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &value;
    device->vk.vkCmdPipelineBarrier2(current_, &dependency);
    perf::add(perf::mtl_vk_barriers);
}

void CommandBuffer::full_barrier() {
    barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
}

namespace {

// From the owner's layout to GENERAL. The tracked layout keeps the contents
// (UNDEFINED, as after QuartzCore hands out a fresh image, discards them: a
// drawable's initial contents are undefined). The first scope covers every
// earlier submission, whose writes are made available before the transition.
VkImageMemoryBarrier2 to_general(const Texture& texture, VkImageLayout layout) {
    VkImageMemoryBarrier2 value{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2};
    value.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    value.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    value.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    value.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    value.oldLayout = layout;
    value.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    value.srcQueueFamilyIndex = value.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    value.image = texture.image;
    value.subresourceRange = {texture.aspects(), 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS};
    return value;
}

} // namespace

bool CommandBuffer::claim_external(const Texture& texture, VkImageLayout& layout) {
    if (std::find(external_images_.begin(), external_images_.end(), texture.image) != external_images_.end()) return false;
    external_images_.push_back(texture.image);
    // Metal publishes GENERAL for the owner's next use (quartzcore_vulkan.hpp).
    layout = texture.state->layout->exchange(VK_IMAGE_LAYOUT_GENERAL);
    return layout != VK_IMAGE_LAYOUT_GENERAL;
}

void CommandBuffer::note_surface(const Texture& texture, bool write) {
    const auto& backing = texture.surface_backing();
    if (!backing) return;
    const auto batch = batches_.size() - 1;
    if (std::none_of(surface_uses_.begin(), surface_uses_.end(),
                     [&](const SurfaceUse& use) { return use.backing == backing && use.batch == batch; }))
        surface_uses_.push_back({backing, batch, backing->writes_submitted()});
    if (write && std::find(surface_writes_.begin(), surface_writes_.end(), backing) == surface_writes_.end())
        surface_writes_.push_back(backing);
}

void CommandBuffer::flush_surface_tails(VkCommandBuffer command) {
    for (const auto& backing : surface_writes_)
        if (auto work = backing->record_tail(command)) on_complete(std::move(work));
    surface_writes_.clear();
}

void CommandBuffer::prepare_texture(const std::shared_ptr<Texture>& texture, bool write) {
    if (!texture) return;
    retain(texture);
    note_surface(*texture, write);
    if (!texture->state->external) return;
    VkImageLayout layout{};
    if (!claim_external(*texture, layout)) return;
    const auto value = to_general(*texture, layout);
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.imageMemoryBarrierCount = 1;
    dependency.pImageMemoryBarriers = &value;
    device->vk.vkCmdPipelineBarrier2(recording(), &dependency);
}

void CommandBuffer::prepare_in_pass(const std::shared_ptr<Texture>& texture, bool write) {
    if (!texture) return;
    retain(texture);
    note_surface(*texture, write);
    if (!texture->state->external) return;
    // Not used earlier in this command buffer (else it was claimed), so the
    // owner's layout holds from the start of the command buffer up to here.
    VkImageLayout layout{};
    if (claim_external(*texture, layout)) head_barriers_.push_back(to_general(*texture, layout));
}

void CommandBuffer::retain(std::shared_ptr<void> object) {
    if (!object) return;
    if (!retained_.empty() && retained_.back() == object) return;
    retained_.push_back(std::move(object));
}

void CommandBuffer::on_complete(std::function<void()> work) { completions_.push_back(std::move(work)); }

CommandBuffer::Upload CommandBuffer::upload(VkDeviceSize size, VkDeviceSize alignment) {
    alignment = std::max<VkDeviceSize>(alignment, 16);
    auto offset = (chunk_offset_ + alignment - 1) / alignment * alignment;
    if (chunks_.empty() || offset + size > chunks_.back().size) {
        const auto entry = upload_pool(*device).acquire(size);
        chunks_.push_back({entry.buffer, entry.memory, entry.address, entry.size});
        offset = 0;
    }
    chunk_offset_ = offset + std::max<VkDeviceSize>(size, 1);
    perf::add(perf::mtl_upload_bytes, size);
    const auto& chunk = chunks_.back();
    return {chunk.buffer, chunk.address + offset, offset, chunk.memory.mapped + offset};
}

VkDescriptorSet CommandBuffer::allocate_set(VkDescriptorSetLayout layout) {
    perf::add(perf::mtl_descriptor_sets);
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (descriptor_pools_.empty() || attempt == 1) {
            descriptor_pools_.push_back(device->acquire_descriptor_pool());
            perf::add(perf::mtl_descriptor_pools);
        }
        VkDescriptorSetAllocateInfo info{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        info.descriptorPool = descriptor_pools_.back();
        info.descriptorSetCount = 1;
        info.pSetLayouts = &layout;
        VkDescriptorSet set{};
        const auto result = device->vk.vkAllocateDescriptorSets(device->device, &info, &set);
        if (result == VK_SUCCESS) return set;
        if (result != VK_ERROR_OUT_OF_POOL_MEMORY && result != VK_ERROR_FRAGMENTED_POOL) check(result, "vkAllocateDescriptorSets");
    }
    throw VulkanError("Alchemy Metal: a descriptor set does not fit a fresh descriptor pool");
}

VkDescriptorSet CommandBuffer::write_set(StageState& state, const StageLayout& layout, const msl::Reflection* reflection) {
    if (!reflection || layout.bindings.empty()) return VK_NULL_HANDLE;
    perf::Scope timed(perf::mtl_write_set_ticks);
    const auto set = allocate_set(layout.set_layout);
    std::vector<VkWriteDescriptorSet> writes;
    std::vector<VkDescriptorBufferInfo> buffers;
    std::vector<VkDescriptorImageInfo> images;
    std::vector<VkBufferView> texel_buffers;
#ifdef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
    std::vector<VkWriteDescriptorSetAccelerationStructureKHR> accel_writes;
    std::vector<VkAccelerationStructureKHR> accel_handles;
    accel_writes.reserve(reflection->acceleration_structures.size());
    accel_handles.reserve(reflection->acceleration_structures.size());
#endif
    std::size_t image_count = 0, texel_count = 0;
    for (const auto& texture : reflection->textures) {
        const auto count = std::max(1U, texture.descriptor.count);
        if (texture.descriptor.type == msl::DescriptorType::uniform_texel_buffer ||
            texture.descriptor.type == msl::DescriptorType::storage_texel_buffer)
            texel_count += count;
        else image_count += count;
    }
    for (const auto& sampler : reflection->samplers) {
        image_count += std::max(1U, sampler.descriptor.count);
        if (sampler.compare_descriptor) image_count += std::max(1U, sampler.compare_descriptor->count);
    }
    for (const auto& buffer : reflection->argument_buffers) {
        const auto count = std::max(buffer.count, buffer.descriptor.count);
        image_count += count;
        if (buffer.compare_descriptor) image_count += count;
    }
    image_count += reflection->color_inputs.size();
    images.reserve(image_count);
    texel_buffers.reserve(texel_count);
    buffers.reserve(1);
    if (layout.argument_table_size) {
        // Every slot is written, whatever the reflected table size: a
        // [[buffer(fc + n)]] binding (BufferBinding::index_function_constant)
        // picks its slot from a function constant at pipeline creation.
        const auto size = std::max<std::uint32_t>(layout.argument_table_size,
                                                  8U * static_cast<std::uint32_t>(state.buffers.size()));
        const auto table = upload(size, device->profile().min_uniform_offset_alignment);
        perf::add(perf::mtl_argument_tables);
        for (std::uint32_t index = 0; index < state.buffers.size(); ++index)
            std::memcpy(table.pointer + 8 * index, &state.buffers[index].address, 8);
        if (size > 8 * state.buffers.size()) std::memset(table.pointer + 8 * state.buffers.size(), 0, size - 8 * state.buffers.size());
        buffers.push_back({table.buffer, table.offset, size});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = msl::argument_table_binding;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        write.pBufferInfo = &buffers.back();
        writes.push_back(write);
    }
    auto& fallback = fallbacks(*device);
    for (const auto& texture : reflection->textures) {
        const auto count = std::max(1U, texture.descriptor.count);
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = texture.descriptor.binding;
        write.descriptorCount = count;
        const bool texel = texture.descriptor.type == msl::DescriptorType::uniform_texel_buffer ||
                           texture.descriptor.type == msl::DescriptorType::storage_texel_buffer;
        const bool storage = texture.descriptor.type == msl::DescriptorType::storage_image;
        write.descriptorType = texel ? (texture.descriptor.type == msl::DescriptorType::uniform_texel_buffer
                                            ? VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER : VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER)
                                     : storage ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        if (texel) {
            const auto first = texel_buffers.size();
            for (std::uint32_t element = 0; element < count; ++element) {
                const auto index = texture.index + element;
                const auto& bound = index < state.textures.size() ? state.textures[index] : nullptr;
                texel_buffers.push_back(bound && bound->buffer_view ? bound->buffer_view : fallback.texel_buffer());
            }
            write.pTexelBufferView = texel_buffers.data() + first;
        } else {
            const auto first = images.size();
            for (std::uint32_t element = 0; element < count; ++element) {
                const auto index = texture.index + element;
                const auto& bound = index < state.textures.size() ? state.textures[index] : nullptr;
                VkImageView view{};
                if (!bound) {
                    view = storage ? fallback.storage_view(fallback_view_type(texture.texture_type))
                                   : fallback.view(fallback_view_type(texture.texture_type));
                } else if (storage) {
                    // access::write / read_write / atomic textures. Every
                    // single-sampled color texture whose format Vulkan can
                    // store to has a storage view (Texture::create); the rest
                    // (sRGB, compressed, depth, multisampled) cannot be
                    // written by a Vulkan shader at all.
                    if (!bound->storage_view)
                        throw std::runtime_error("Alchemy Metal: MTLPixelFormat" + std::string(bound->info->name) + " texture" +
                            (bound->label.empty() ? std::string() : " '" + bound->label + "'") + " bound to the writable " +
                            "texture(" + std::to_string(index) + ") '" + texture.name +
                            "' is not a storage image on " + device->profile().name);
                    view = bound->storage_view;
                } else {
                    view = bound->view ? bound->view : fallback.view(fallback_view_type(texture.texture_type));
                }
                images.push_back({VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL});
            }
            write.pImageInfo = images.data() + first;
        }
        writes.push_back(write);
    }
    for (const auto& sampler : reflection->samplers) {
        const auto write_binding = [&](const msl::Descriptor& descriptor, bool compare) {
            const auto count = std::max(1U, descriptor.count);
            const auto first = images.size();
            for (std::uint32_t element = 0; element < count; ++element) {
                const auto index = sampler.index + element;
                const auto& bound = index < state.samplers.size() ? state.samplers[index] : nullptr;
                images.push_back({bound ? bound->vk(compare) : fallback.default_sampler(compare), VK_NULL_HANDLE,
                                  VK_IMAGE_LAYOUT_UNDEFINED});
            }
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = descriptor.binding;
            write.descriptorCount = count;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            write.pImageInfo = images.data() + first;
            writes.push_back(write);
        };
        write_binding(sampler.descriptor, sampler.compare);
        if (sampler.compare_descriptor) write_binding(*sampler.compare_descriptor, true);
    }
    // Argument buffers of samplers: the buffer bound at the argument's index
    // holds one sampler token per id (MTLArgumentEncoder setSamplerState:).
    for (std::size_t entry = 0; entry < reflection->argument_buffers.size(); ++entry) {
        const auto& argument = reflection->argument_buffers[entry];
        const auto count = std::max(argument.count, argument.descriptor.count);
        const auto index = entry < layout.argument_buffer_indices.size() ? layout.argument_buffer_indices[entry] : argument.index;
        const auto& bound = state.buffers.at(index);
        const std::uint8_t* tokens = nullptr;
        if (bound.buffer) {
            if (!bound.buffer->contents())
                throw std::runtime_error("Alchemy Metal: argument buffer of samplers '" + argument.name + "' (buffer " +
                                         std::to_string(index) + ") must be CPU-visible");
            if (bound.offset + 8ULL * count > bound.buffer->length)
                throw std::runtime_error("Alchemy Metal: argument buffer of samplers '" + argument.name + "' (buffer " +
                                         std::to_string(index) + ") is smaller than its " + std::to_string(count) + " samplers");
            tokens = bound.buffer->contents() + bound.offset;
        } else if (argument.used) {
            throw std::runtime_error("Alchemy Metal: no argument buffer bound at buffer(" + std::to_string(index) + ") for '" +
                                     argument.name + "'");
        }
        std::vector<std::shared_ptr<Sampler>> resolved(count);
        for (std::uint32_t element = 0; element < count; ++element) {
            std::uint64_t token{};
            if (tokens) std::memcpy(&token, tokens + 8ULL * element, 8);
            resolved[element] = sampler_from_token(token);
            if (resolved[element]) retain(resolved[element]);
        }
        const auto write_binding = [&](const msl::Descriptor& descriptor, bool compare) {
            const auto first = images.size();
            for (std::uint32_t element = 0; element < count; ++element) {
                const auto& sampler = resolved[element];
                images.push_back({sampler ? sampler->vk(compare) : fallback.default_sampler(compare), VK_NULL_HANDLE,
                                  VK_IMAGE_LAYOUT_UNDEFINED});
            }
            VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
            write.dstSet = set;
            write.dstBinding = descriptor.binding;
            write.descriptorCount = count;
            write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
            write.pImageInfo = images.data() + first;
            writes.push_back(write);
        };
        write_binding(argument.descriptor, argument.compare);
        if (argument.compare_descriptor) write_binding(*argument.compare_descriptor, true);
    }
    // Framebuffer fetch: [[color(n)]] reads color attachment n of the
    // current pass as an input attachment (dynamic rendering local read;
    // attachments stay in GENERAL).
    for (const auto& input : reflection->color_inputs) {
        if (encoder_ != EncoderKind::render || input.color >= color_infos_.size() || !color_infos_[input.color].imageView)
            throw std::runtime_error("Alchemy Metal: fragment input [[color(" + std::to_string(input.color) + ")]] '" + input.name +
                                     "' reads a color attachment the render pass does not have");
        images.push_back({VK_NULL_HANDLE, color_infos_[input.color].imageView, VK_IMAGE_LAYOUT_GENERAL});
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.dstSet = set;
        write.dstBinding = input.descriptor.binding;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        write.pImageInfo = &images.back();
        writes.push_back(write);
    }
#ifdef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
    for (const auto& as : reflection->acceleration_structures) {
        const auto& bound = as.index < state.acceleration_structures.size() ? state.acceleration_structures[as.index] : nullptr;
        if (!bound || !bound->handle) {
            if (as.used)
                throw std::runtime_error("Alchemy Metal: no built acceleration structure bound at buffer(" +
                                         std::to_string(as.index) + ") for '" + as.name + "'");
            continue;
        }
        retain(bound);
        accel_handles.push_back(bound->handle);
        VkWriteDescriptorSetAccelerationStructureKHR info{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR};
        info.accelerationStructureCount = 1;
        info.pAccelerationStructures = &accel_handles.back();
        accel_writes.push_back(info);
        VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        write.pNext = &accel_writes.back();
        write.dstSet = set;
        write.dstBinding = as.descriptor.binding;
        write.descriptorCount = 1;
        write.descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
        writes.push_back(write);
    }
#endif
    device->vk.vkUpdateDescriptorSets(device->device, static_cast<std::uint32_t>(writes.size()), writes.data(), 0, nullptr);
    perf::add(perf::mtl_descriptor_writes, writes.size());
    return set;
}

void CommandBuffer::require(EncoderKind kind, const char* operation) const {
    if (encoder_ != kind) throw std::runtime_error(std::string("Metal ") + operation + " outside a matching command encoder");
}

CommandBuffer::StageState& CommandBuffer::stage_state(Stage stage) {
    switch (stage) {
    case Stage::vertex: require(EncoderKind::render, "vertex binding"); return render_stages_[0];
    case Stage::fragment: require(EncoderKind::render, "fragment binding"); return render_stages_[1];
    case Stage::mesh: require(EncoderKind::render, "mesh binding"); return render_stages_[2];
    case Stage::object: require(EncoderKind::render, "object binding"); return render_stages_[3];
    case Stage::kernel: require(EncoderKind::compute, "compute binding"); return compute_stage_;
    }
    throw std::runtime_error("invalid Metal stage");
}

// ---- encoders ---------------------------------------------------------------------------

// Multisample resolves: colour averages (integer formats take sample 0);
// depth follows depthResolveFilter (Min/Max need the device's MIN/MAX
// resolve modes); stencil takes sample 0, which is also the sample a
// Sample0 depth resolve chose (DepthResolvedSample). What Vulkan cannot
// express stops explicitly instead of resolving differently.
void CommandBuffer::set_resolve(VkRenderingAttachmentInfo& info, const RenderPass& pass, const Attachment& attachment,
                                bool color, bool stencil) {
    const auto& profile = device->profile();
    VkResolveModeFlagBits mode;
    if (color) {
        mode = attachment.texture->info->integer() ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_AVERAGE_BIT;
    } else if (stencil) {
        if (attachment.resolve_filter == 1 && pass.depth.texture && resolves(pass.depth.store_action) && pass.depth.resolve_filter != 0)
            throw std::runtime_error("Alchemy Metal: stencilResolveFilter DepthResolvedSample with a Min/Max depth resolve "
                                     "is not translated (Vulkan resolves stencil on its own)");
        mode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
    } else {
        mode = attachment.resolve_filter == 1 ? VK_RESOLVE_MODE_MIN_BIT
               : attachment.resolve_filter == 2 ? VK_RESOLVE_MODE_MAX_BIT : VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        if (!(profile.depth_resolve_modes & mode))
            throw std::runtime_error("Alchemy Metal: depthResolveFilter Min/Max needs a MIN/MAX depth resolve, which this Vulkan "
                                     "device does not support");
    }
    const auto& resolve = *attachment.resolve_texture;
    const auto resolve_layer = resolve.descriptor.type == TextureType::type3d ? attachment.resolve_depth_plane : attachment.resolve_slice;
    info.resolveMode = mode;
    info.resolveImageView = attachment.resolve_texture->attachment_view(attachment.resolve_level, resolve_layer, pass_layers_);
    info.resolveImageLayout = VK_IMAGE_LAYOUT_GENERAL;
}

void CommandBuffer::set_store_action(std::uint32_t attachment, std::uint32_t action) {
    require(EncoderKind::render, "setStoreAction");
    if (attachment > 9) throw std::runtime_error("Alchemy Metal: store action for a colour attachment index past 7");
    auto& target = attachment < 8 ? pass_.colors[attachment] : attachment == 8 ? pass_.depth : pass_.stencil;
    if (!target.texture) return;
    if (resolves(action) && !resolves(target.store_action)) {
        if (!target.resolve_texture)
            throw std::runtime_error("Alchemy Metal: a multisample-resolve store action for an attachment without a resolveTexture");
        late_resolves_[attachment] = true;
    }
    target.store_action = action;
}

void CommandBuffer::begin_render(const RenderPass& pass) {
    perf::add(perf::mtl_render_encoders);
    if (encoder_ != EncoderKind::none) end_encoding();
    const auto command = recording();
    full_barrier();
    write_samples(pass.samples.start, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    end_samples_ = pass.samples.end;
    pass_ = pass;
    raster_variant_ = 0;
    for (const auto& color : pass.colors) { prepare_texture(color.texture); prepare_texture(color.resolve_texture); }
    prepare_texture(pass.depth.texture);
    prepare_texture(pass.depth.resolve_texture);
    prepare_texture(pass.stencil.texture);
    if (pass.visibility) {
        retain(pass.visibility);
        query_capacity_ = static_cast<std::uint32_t>(std::clamp<std::uint64_t>(pass.visibility->length / 8 * 2, 64, 65536));
        VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        info.queryType = VK_QUERY_TYPE_OCCLUSION;
        info.queryCount = query_capacity_;
        if (queries_) {
            const auto previous = queries_;
            Device* owner = device.get();
            on_complete([owner, previous] { owner->vk.vkDestroyQueryPool(owner->device, previous, nullptr); });
        }
        check(device->vk.vkCreateQueryPool(device->device, &info, nullptr, &queries_), "vkCreateQueryPool");
        device->vk.vkCmdResetQueryPool(command, queries_, 0, query_capacity_);
        query_count_ = 0;
        query_offsets_.clear();
        query_active_ = false;
    }

    // Attachments. Sizes come from the first attachment's level.
    extent_ = {pass.width, pass.height};
    bool sized{};
    const auto size_from = [&](const Attachment& attachment) {
        if (!attachment.texture) return;
        const auto level = attachment.texture->level_extent(attachment.level);
        extent_ = sized ? VkExtent2D{std::min(extent_.width, level.width), std::min(extent_.height, level.height)}
                        : VkExtent2D{level.width, level.height};
        sized = true;
    };
    for (const auto& color : pass.colors) size_from(color);
    size_from(pass.depth);
    size_from(pass.stencil);
    if (!sized && (!pass.width || !pass.height))
        throw std::runtime_error("Metal render pass without attachments needs renderTargetWidth and renderTargetHeight");
    pass_layers_ = std::max(1U, pass.layers);
    // Multisample resolves: colour averages (integer formats take sample 0);
    // depth follows depthResolveFilter (Min/Max need the device's MIN/MAX
    // resolve modes); stencil takes sample 0, which is also the sample a
    // Sample0 depth resolve chose (DepthResolvedSample). What Vulkan cannot
    // express stops explicitly instead of resolving differently.
    const auto& profile = device->profile();
    const auto attachment_info = [&](const Attachment& attachment, bool color, bool stencil = false) {
        VkRenderingAttachmentInfo info{VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO};
        if (!attachment.texture) return info;
        const auto& texture = *attachment.texture;
        const auto layer = texture.descriptor.type == TextureType::type3d ? attachment.depth_plane : attachment.slice;
        info.imageView = attachment.texture->attachment_view(attachment.level, layer, pass_layers_);
        info.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        info.loadOp = load_op(attachment.load_action);
        info.storeOp = store_op(attachment.store_action);
        if (resolves(attachment.store_action) && attachment.resolve_texture) set_resolve(info, pass, attachment, color, stencil);
        if (color) {
            if (texture.info->format_class == FormatClass::color_uint) {
                for (int c = 0; c < 4; ++c) info.clearValue.color.uint32[c] = static_cast<std::uint32_t>(attachment.clear_color[c]);
            } else if (texture.info->format_class == FormatClass::color_sint) {
                for (int c = 0; c < 4; ++c) info.clearValue.color.int32[c] = static_cast<std::int32_t>(attachment.clear_color[c]);
            } else {
                for (int c = 0; c < 4; ++c) info.clearValue.color.float32[c] = static_cast<float>(attachment.clear_color[c]);
            }
        } else {
            info.clearValue.depthStencil = {static_cast<float>(attachment.clear_depth), attachment.clear_stencil};
        }
        return info;
    };
    color_infos_.clear();
    std::uint32_t color_count = 0;
    for (std::uint32_t index = 0; index < pass.colors.size(); ++index)
        if (pass.colors[index].texture) color_count = index + 1;
    for (std::uint32_t index = 0; index < color_count; ++index) color_infos_.push_back(attachment_info(pass.colors[index], true));
    depth_info_ = attachment_info(pass.depth, false);
    stencil_info_ = attachment_info(pass.stencil, false, true);
    // Both aspects of one texture resolving with different modes (a Min/Max
    // depth resolve) needs independentResolve.
    if (pass.depth.texture && pass.depth.texture == pass.stencil.texture && depth_info_.resolveMode != VK_RESOLVE_MODE_NONE &&
        stencil_info_.resolveMode != VK_RESOLVE_MODE_NONE && depth_info_.resolveMode != stencil_info_.resolveMode &&
        !profile.independent_resolve)
        throw std::runtime_error("Alchemy Metal: this Vulkan device resolves the depth and stencil of one texture with one "
                                 "mode (no independentResolve), and the pass asks for a Min/Max depth and a Sample0 stencil");
    if (pass.stencil.texture) stencil_info_.clearValue.depthStencil.stencil = pass.stencil.clear_stencil;
    rendering_ = {VK_STRUCTURE_TYPE_RENDERING_INFO};
    rendering_.renderArea = {{0, 0}, extent_};
    rendering_.layerCount = pass_layers_;
    rendering_.colorAttachmentCount = color_count;
    rendering_.pColorAttachments = color_infos_.data();
    rendering_.pDepthAttachment = pass.depth.texture ? &depth_info_ : nullptr;
    rendering_.pStencilAttachment = pass.stencil.texture ? &stencil_info_ : nullptr;
    device->vk.vkCmdBeginRendering(command, &rendering_);
    encoder_ = EncoderKind::render;
    object_threadgroup_memory_.clear();
    if (trace_passes()) {
        std::ostringstream line;
        line << "[metal pass] " << extent_.width << 'x' << extent_.height << " layers " << pass_layers_;
        const auto describe = [&](const char* what, const Attachment& a) {
            if (!a.texture) return;
            line << ' ' << what << '=' << a.texture->info->name << (a.texture->label.empty() ? "" : " '" + a.texture->label + "'")
                 << " load " << a.load_action << " store " << a.store_action;
            if (a.load_action == 2 && !std::strcmp(what, "depth")) line << " clear " << a.clear_depth;
        };
        for (std::size_t index = 0; index < pass.colors.size(); ++index) {
            const std::string what = "c" + std::to_string(index);
            describe(what.c_str(), pass.colors[index]);
        }
        describe("depth", pass.depth);
        describe("stencil", pass.stencil);
        std::cerr << line.str() << '\n';
    }

    // Metal's encoder defaults.
    render_pipeline_.reset();
    mesh_pipeline_.reset();
    foreign_render_.reset();
    native_state_lost_ = false;
    depth_stencil_.reset();
    bound_pipeline_ = VK_NULL_HANDLE;
    bound_layout_ = VK_NULL_HANDLE;
    bound_topology_ = UINT32_MAX;
    bound_vertex_buffers_.fill(VK_NULL_HANDLE);
    bound_vertex_offsets_.fill(0);
    for (auto& stage : render_stages_) stage = StageState{};
    viewport_count_ = 1;
    scissors_.clear();
    const Viewport viewport{0, 0, static_cast<double>(extent_.width), static_cast<double>(extent_.height), 0, 1};
    set_viewports({&viewport, 1});
    const Scissor scissor{0, 0, extent_.width, extent_.height};
    set_scissors({&scissor, 1});
    set_cull_mode(0);
    set_front_facing(0);
    set_depth_bias(0, 0, 0);
    set_stencil_reference(0, 0);
    set_blend_color(0, 0, 0, 0);
    set_depth_stencil(nullptr);
    device->vk.vkCmdSetPrimitiveTopology(command, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST);
    device->vk.vkCmdSetPrimitiveRestartEnable(command, VK_FALSE);
    device->vk.vkCmdSetDepthBoundsTestEnable(command, VK_FALSE);
}

void CommandBuffer::end_render() {
    const auto command = current_;
    if (query_active_) { device->vk.vkCmdEndQuery(command, queries_, query_count_ - 1); query_active_ = false; }
    device->vk.vkCmdEndRendering(command);
    if (std::any_of(late_resolves_.begin(), late_resolves_.end(), [](bool late) { return late; })) {
        // Resolves asked for after the pass began: the attachments again,
        // loaded, with no draws, so the instance's end resolves them.
        full_barrier();
        const auto late = [&](VkRenderingAttachmentInfo& info, const Attachment& attachment, std::uint32_t index, bool color,
                              bool stencil) {
            if (!attachment.texture) return;
            info.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            info.storeOp = store_op(attachment.store_action);
            if (late_resolves_[index]) set_resolve(info, pass_, attachment, color, stencil);
            else info.resolveMode = VK_RESOLVE_MODE_NONE;   // resolved, or not asked, when the pass first ended
        };
        for (std::uint32_t index = 0; index < color_infos_.size(); ++index) late(color_infos_[index], pass_.colors[index], index, true, false);
        late(depth_info_, pass_.depth, 8, false, false);
        late(stencil_info_, pass_.stencil, 9, false, true);
        device->vk.vkCmdBeginRendering(command, &rendering_);
        device->vk.vkCmdEndRendering(command);
        late_resolves_ = {};
    }
    write_samples(end_samples_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    end_samples_.clear();
    if (!indirect_traces_.empty()) {
        barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT);
        for (const auto& trace : indirect_traces_) {
            const auto copy = upload(trace.size, 4);
            const VkBufferCopy region{trace.offset, copy.offset, trace.size};
            device->vk.vkCmdCopyBuffer(command, trace.buffer, copy.buffer, 1, &region);
            on_complete([trace, pointer = copy.pointer] {
                std::uint32_t words[5]{};
                std::memcpy(words, pointer, static_cast<std::size_t>(trace.size));
                std::cerr << "[metal indirect] " << trace.pipeline << " offset " << trace.offset << ": " << words[0] << ' '
                          << words[1] << ' ' << words[2] << ' ' << static_cast<std::int32_t>(words[3]);
                if (trace.size > 16) std::cerr << ' ' << words[4];
                std::cerr << '\n';
            });
        }
        indirect_traces_.clear();
    }
    if (queries_ && query_count_) {
        // Metal writes an offset's result when the pass ends, so later commands
        // of the same command buffer (a blit that resolves the queries, as
        // Dawn's) read it: an offset that one query used gets its result copied
        // on the GPU, in private and shared storage alike. Metal accumulates
        // every draw of a pass that used the same offset; those sums are made
        // at completion, which only shared storage allows.
        const auto& visibility = pass_.visibility;
        std::map<std::uint64_t, std::vector<std::uint32_t>> by_offset;
        for (std::uint32_t index = 0; index < query_count_; ++index) by_offset[query_offsets_[index]].push_back(index);
        barrier(VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        std::vector<std::pair<std::uint64_t, std::vector<std::uint32_t>>> summed;
        for (auto& [offset, indices] : by_offset) {
            if (offset % 8 || offset + 8 > visibility->length)
                throw std::runtime_error("Metal visibility result offset " + std::to_string(offset) +
                                         " not 8-byte aligned or past the visibilityResultBuffer");
            if (indices.size() == 1) {
                device->vk.vkCmdCopyQueryPoolResults(command, queries_, indices.front(), 1, visibility->buffer, offset, 8,
                                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
                continue;
            }
            if (!visibility->contents())
                throw std::runtime_error("Metal visibility results summed over several queries at one offset need a "
                                         "shared visibilityResultBuffer (private storage is not translated)");
            summed.emplace_back(offset, std::move(indices));
        }
        if (!summed.empty()) {
            const auto results = upload(8ULL * query_count_, 8);
            device->vk.vkCmdCopyQueryPoolResults(command, queries_, 0, query_count_, results.buffer, results.offset, 8,
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            const auto pointer = results.pointer;
            on_complete([visibility, summed = std::move(summed), pointer] {
                for (const auto& [offset, indices] : summed) {
                    std::uint64_t sum{};
                    for (const auto index : indices) {
                        std::uint64_t value{};
                        std::memcpy(&value, pointer + 8ULL * index, 8);
                        sum += value;
                    }
                    std::memcpy(visibility->contents() + offset, &sum, 8);
                }
            });
        }
        barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    }
    if (queries_) {
        const auto pool = queries_;
        Device* owner = device.get();
        on_complete([owner, pool] { owner->vk.vkDestroyQueryPool(owner->device, pool, nullptr); });
        queries_ = VK_NULL_HANDLE;
    }
    render_pipeline_.reset();
    mesh_pipeline_.reset();
    pass_ = RenderPass{};
}

void CommandBuffer::begin_compute(bool concurrent, EncoderSamples samples) {
    perf::add(perf::mtl_compute_encoders);
    if (encoder_ != EncoderKind::none) end_encoding();
    recording();
    full_barrier();
    write_samples(samples.start, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    end_samples_ = std::move(samples.end);
    encoder_ = EncoderKind::compute;
    concurrent_ = concurrent;
    dispatched_ = false;
    compute_pipeline_.reset();
    foreign_compute_.reset();
    compute_stage_ = StageState{};
    threadgroup_memory_.clear();
    bound_pipeline_ = VK_NULL_HANDLE;
    bound_layout_ = VK_NULL_HANDLE;
}

void CommandBuffer::begin_blit(EncoderSamples samples) {
    perf::add(perf::mtl_blit_encoders);
    if (encoder_ != EncoderKind::none) end_encoding();
    recording();
    full_barrier();
    write_samples(samples.start, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    end_samples_ = std::move(samples.end);
    encoder_ = EncoderKind::blit;
    blit_started_ = false;
}

void CommandBuffer::begin_acceleration_structure(EncoderSamples samples) {
    if (encoder_ != EncoderKind::none) end_encoding();
    recording();
    full_barrier();
    write_samples(samples.start, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT);
    end_samples_ = std::move(samples.end);
    encoder_ = EncoderKind::acceleration_structure;
}

void CommandBuffer::end_encoding() {
    if (encoder_ == EncoderKind::render) end_render();
    if (encoder_ == EncoderKind::compute || encoder_ == EncoderKind::blit ||
        encoder_ == EncoderKind::acceleration_structure) {
        write_samples(end_samples_, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
        end_samples_.clear();
    }
    if (encoder_ == EncoderKind::compute) compute_pipeline_.reset();
    encoder_ = EncoderKind::none;
}

void CommandBuffer::push_debug_group(const std::string& name) {
    if (!device->vk.vkCmdBeginDebugUtilsLabelEXT) return;
    VkDebugUtilsLabelEXT label_info{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label_info.pLabelName = name.c_str();
    device->vk.vkCmdBeginDebugUtilsLabelEXT(recording(), &label_info);
}

void CommandBuffer::pop_debug_group() {
    if (device->vk.vkCmdEndDebugUtilsLabelEXT && current_) device->vk.vkCmdEndDebugUtilsLabelEXT(current_);
}

void CommandBuffer::insert_debug_signpost(const std::string& name) {
    if (!device->vk.vkCmdInsertDebugUtilsLabelEXT) return;
    VkDebugUtilsLabelEXT label_info{VK_STRUCTURE_TYPE_DEBUG_UTILS_LABEL_EXT};
    label_info.pLabelName = name.c_str();
    device->vk.vkCmdInsertDebugUtilsLabelEXT(recording(), &label_info);
}

// ---- bindings ---------------------------------------------------------------------------

void CommandBuffer::set_buffer(Stage stage, std::uint32_t index, std::shared_ptr<Buffer> buffer, std::uint64_t offset) {
    auto& state = stage_state(stage);
    if (index >= state.buffers.size()) throw std::out_of_range("Metal buffer index " + std::to_string(index) + " exceeds 30");
    perf::add(perf::mtl_set_buffer);
    auto& binding = state.buffers[index];
    binding = {};
    if (buffer) {
        binding.address = buffer->address + offset;
        binding.offset = offset;
        binding.vk_buffer = buffer->buffer;
        binding.vk_offset = offset;
        retain(buffer);
        binding.buffer = std::move(buffer);
    }
    state.dirty = true;
}

void CommandBuffer::set_buffer_offset(Stage stage, std::uint32_t index, std::uint64_t offset) {
    auto& state = stage_state(stage);
    if (index >= state.buffers.size()) throw std::out_of_range("Metal buffer index " + std::to_string(index) + " exceeds 30");
    auto& binding = state.buffers[index];
    if (!binding.buffer) throw std::runtime_error("Metal setBufferOffset: on an index without a buffer");
    binding.address = binding.buffer->address + offset;
    binding.offset = binding.vk_offset = offset;
    state.dirty = true;
}

void CommandBuffer::set_bytes(Stage stage, std::uint32_t index, std::span<const std::uint8_t> bytes) {
    auto& state = stage_state(stage);
    if (index >= state.buffers.size()) throw std::out_of_range("Metal buffer index " + std::to_string(index) + " exceeds 30");
    perf::add(perf::mtl_set_bytes);
    perf::add(perf::mtl_set_bytes_bytes, bytes.size());
    const auto memory = upload(bytes.size(), bytes_alignment);
    if (!bytes.empty()) std::memcpy(memory.pointer, bytes.data(), bytes.size());
    auto& binding = state.buffers[index];
    binding = {};
    binding.address = memory.address;
    binding.vk_buffer = memory.buffer;
    binding.vk_offset = memory.offset;
    binding.bytes_length = static_cast<std::uint32_t>(bytes.size());
    state.dirty = true;
}

void CommandBuffer::set_attribute_stride(Stage stage, std::uint32_t index, std::uint64_t stride) {
    auto& state = stage_state(stage);
    if (index >= state.buffers.size()) throw std::out_of_range("Metal buffer index " + std::to_string(index) + " exceeds 30");
    state.buffers[index].attribute_stride = stride;
    if (stage == Stage::vertex && index < bound_vertex_buffers_.size()) bound_vertex_buffers_[index] = VK_NULL_HANDLE;
}

void CommandBuffer::set_texture(Stage stage, std::uint32_t index, std::shared_ptr<Texture> texture) {
    auto& state = stage_state(stage);
    if (index >= state.textures.size()) throw std::out_of_range("Metal texture index " + std::to_string(index) + " exceeds 127");
    perf::add(perf::mtl_set_texture);
    if (texture) {
        // Shaders write only textures created with MTLTextureUsageShaderWrite.
        const bool write = (texture->descriptor.usage & texture_usage::shader_write) != 0;
        if (encoder_ != EncoderKind::render) prepare_texture(texture, write);
        else prepare_in_pass(texture, write);
    }
    state.textures[index] = std::move(texture);
    state.dirty = true;
}

void CommandBuffer::set_sampler(Stage stage, std::uint32_t index, std::shared_ptr<Sampler> sampler) {
    auto& state = stage_state(stage);
    if (index >= state.samplers.size()) throw std::out_of_range("Metal sampler index " + std::to_string(index) + " exceeds 15");
    perf::add(perf::mtl_set_sampler);
    retain(sampler);
    state.samplers[index] = std::move(sampler);
    state.dirty = true;
}

void CommandBuffer::set_acceleration_structure(Stage stage, std::uint32_t index,
                                               std::shared_ptr<AccelerationStructure> acceleration_structure) {
    auto& state = stage_state(stage);
    if (index >= state.acceleration_structures.size())
        throw std::out_of_range("Metal acceleration structure buffer index " + std::to_string(index) + " exceeds 30");
    retain(acceleration_structure);
    state.acceleration_structures[index] = std::move(acceleration_structure);
    state.dirty = true;
}

// ---- render state -------------------------------------------------------------------------

void CommandBuffer::set_render_pipeline(std::shared_ptr<RenderPipeline> pipeline) {
    require(EncoderKind::render, "setRenderPipelineState:");
    perf::add(perf::mtl_set_pipeline);
    retain(pipeline);
    render_pipeline_ = std::move(pipeline);
    mesh_pipeline_.reset();
    foreign_render_.reset();
}

void CommandBuffer::set_render_pipeline(std::shared_ptr<MeshRenderPipeline> pipeline) {
    require(EncoderKind::render, "setRenderPipelineState:");
    perf::add(perf::mtl_set_pipeline);
    retain(pipeline);
    mesh_pipeline_ = std::move(pipeline);
    render_pipeline_.reset();
    foreign_render_.reset();
}

void CommandBuffer::set_viewports(std::span<const Viewport> viewports) {
    require(EncoderKind::render, "setViewport:");
    std::vector<VkViewport> values;
    for (const auto& viewport : viewports) {
        // Metal's NDC has +Y up; a negative-height viewport gives Vulkan the
        // same mapping (VK_KHR_maintenance1, core).
        VkViewport value{};
        value.x = static_cast<float>(viewport.x);
        value.y = static_cast<float>(viewport.y + viewport.height);
        value.width = static_cast<float>(viewport.width);
        value.height = -static_cast<float>(viewport.height);
        value.minDepth = static_cast<float>(std::clamp(viewport.znear, 0.0, 1.0));
        value.maxDepth = static_cast<float>(std::clamp(viewport.zfar, 0.0, 1.0));
        values.push_back(value);
    }
    device->vk.vkCmdSetViewportWithCount(current_, static_cast<std::uint32_t>(values.size()), values.data());
    perf::add(perf::mtl_vk_state);
    viewports_ = values;
    const auto count = std::max<std::uint32_t>(1, static_cast<std::uint32_t>(values.size()));
    if (count != viewport_count_) {
        viewport_count_ = count;
        emit_scissors();
    }
}

void CommandBuffer::emit_scissors() {
    std::vector<VkRect2D> values(scissors_.begin(), scissors_.begin() + std::min<std::size_t>(scissors_.size(), viewport_count_));
    while (values.size() < viewport_count_) values.push_back({{0, 0}, extent_});
    device->vk.vkCmdSetScissorWithCount(current_, static_cast<std::uint32_t>(values.size()), values.data());
    perf::add(perf::mtl_vk_state);
}

void CommandBuffer::set_scissors(std::span<const Scissor> scissors) {
    require(EncoderKind::render, "setScissorRect:");
    std::vector<VkRect2D> values;
    for (const auto& scissor : scissors) {
        const auto x = std::min<std::uint64_t>(scissor.x, extent_.width);
        const auto y = std::min<std::uint64_t>(scissor.y, extent_.height);
        const auto width = std::min<std::uint64_t>(scissor.width, extent_.width - x);
        const auto height = std::min<std::uint64_t>(scissor.height, extent_.height - y);
        values.push_back({{static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)},
                          {static_cast<std::uint32_t>(width), static_cast<std::uint32_t>(height)}});
    }
    scissors_ = std::move(values);
    emit_scissors();
}

void CommandBuffer::set_cull_mode(std::uint32_t mode) {
    require(EncoderKind::render, "setCullMode:");
    const VkCullModeFlags modes[] = {VK_CULL_MODE_NONE, VK_CULL_MODE_FRONT_BIT, VK_CULL_MODE_BACK_BIT};
    if (mode > 2) throw std::runtime_error("invalid MTLCullMode " + std::to_string(mode));
    device->vk.vkCmdSetCullMode(current_, modes[mode]);
    perf::add(perf::mtl_vk_state);
}

void CommandBuffer::set_depth_clip_mode(std::uint32_t mode) {
    require(EncoderKind::render, "setDepthClipMode:");
    if (mode > 1) throw std::runtime_error("invalid MTLDepthClipMode " + std::to_string(mode));
    if (mode && !device->features10.depthClamp)
        throw std::runtime_error("MTLDepthClipModeClamp needs Vulkan's depthClamp, which " + device->profile().name + " lacks");
    raster_variant_ = mode ? raster_variant_ | raster_variant::depth_clamp : raster_variant_ & ~raster_variant::depth_clamp;
}

void CommandBuffer::set_triangle_fill_mode(std::uint32_t mode) {
    require(EncoderKind::render, "setTriangleFillMode:");
    if (mode > 1) throw std::runtime_error("invalid MTLTriangleFillMode " + std::to_string(mode));
    if (mode && !device->features10.fillModeNonSolid)
        throw std::runtime_error("MTLTriangleFillModeLines needs Vulkan's fillModeNonSolid, which " + device->profile().name + " lacks");
    raster_variant_ = mode ? raster_variant_ | raster_variant::fill_lines : raster_variant_ & ~raster_variant::fill_lines;
}

void CommandBuffer::set_front_facing(std::uint32_t winding) {
    require(EncoderKind::render, "setFrontFacingWinding:");
    // Both APIs define winding in window coordinates as seen on screen; the
    // flipped viewport keeps the image, so the winding maps directly.
    device->vk.vkCmdSetFrontFace(current_, winding == 0 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE);
    perf::add(perf::mtl_vk_state);
}

void CommandBuffer::set_depth_bias(float bias, float slope, float clamp) {
    require(EncoderKind::render, "setDepthBias:slopeScale:clamp:");
    const bool enabled = bias != 0 || slope != 0;
    depth_bias_enabled_ = enabled;
    device->vk.vkCmdSetDepthBiasEnable(current_, enabled ? VK_TRUE : VK_FALSE);
    device->vk.vkCmdSetDepthBias(current_, bias, device->features10.depthBiasClamp ? clamp : 0.0F, slope);
    perf::add(perf::mtl_vk_state, 2);
}

void CommandBuffer::set_stencil_reference(std::uint32_t front, std::uint32_t back) {
    require(EncoderKind::render, "setStencilReferenceValue:");
    device->vk.vkCmdSetStencilReference(current_, VK_STENCIL_FACE_FRONT_BIT, front);
    device->vk.vkCmdSetStencilReference(current_, VK_STENCIL_FACE_BACK_BIT, back);
    perf::add(perf::mtl_vk_state, 2);
}

void CommandBuffer::set_blend_color(float red, float green, float blue, float alpha) {
    require(EncoderKind::render, "setBlendColorRed:green:blue:alpha:");
    const float constants[4] = {red, green, blue, alpha};
    device->vk.vkCmdSetBlendConstants(current_, constants);
    perf::add(perf::mtl_vk_state);
}

void CommandBuffer::set_depth_stencil(std::shared_ptr<DepthStencilState> state) {
    require(EncoderKind::render, "setDepthStencilState:");
    const DepthStencilState defaults{};
    const auto& value = state ? *state : defaults;
    const auto command = current_;
    const bool depth = pass_.depth.texture != nullptr;
    const bool stencil = pass_.stencil.texture != nullptr;
    device->vk.vkCmdSetDepthTestEnable(command, depth && (value.depth_compare != 7 || value.depth_write) ? VK_TRUE : VK_FALSE);
    device->vk.vkCmdSetDepthWriteEnable(command, depth && value.depth_write ? VK_TRUE : VK_FALSE);
    device->vk.vkCmdSetDepthCompareOp(command, static_cast<VkCompareOp>(value.depth_compare));
    device->vk.vkCmdSetStencilTestEnable(command, stencil && (value.front.active() || value.back.active()) ? VK_TRUE : VK_FALSE);
    const auto face = [&](VkStencilFaceFlags flags, const StencilState& s) {
        device->vk.vkCmdSetStencilOp(command, flags, static_cast<VkStencilOp>(s.stencil_failure), static_cast<VkStencilOp>(s.pass),
                                     static_cast<VkStencilOp>(s.depth_failure), static_cast<VkCompareOp>(s.compare));
        device->vk.vkCmdSetStencilCompareMask(command, flags, s.read_mask);
        device->vk.vkCmdSetStencilWriteMask(command, flags, s.write_mask);
    };
    face(VK_STENCIL_FACE_FRONT_BIT, value.front);
    face(VK_STENCIL_FACE_BACK_BIT, value.back);
    perf::add(perf::mtl_vk_state, 10);
    if (state) retain(state);
    depth_stencil_ = std::move(state);
}

void CommandBuffer::set_visibility_mode(std::uint32_t mode, std::uint64_t offset) {
    require(EncoderKind::render, "setVisibilityResultMode:offset:");
    if (!queries_) {
        if (mode == 0) return;
        throw std::runtime_error("Metal visibility result mode without a visibilityResultBuffer");
    }
    if (query_active_) { device->vk.vkCmdEndQuery(current_, queries_, query_count_ - 1); query_active_ = false; }
    if (mode == 0) return;   // MTLVisibilityResultModeDisabled
    if (query_count_ == query_capacity_)
        throw std::runtime_error("Metal render pass exceeds " + std::to_string(query_capacity_) + " visibility result queries");
    // Boolean (1) needs only non-zero; Counting (2) needs exact sample counts.
    device->vk.vkCmdBeginQuery(current_, queries_, query_count_,
                               mode == 2 && device->features10.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
    query_offsets_.push_back(offset);
    ++query_count_;
    query_active_ = true;
}

void CommandBuffer::flush_render(std::uint32_t primitive) {
    require(EncoderKind::render, "draw");
    if (!render_pipeline_) throw std::runtime_error("Metal draw without a render pipeline state");
    if (native_state_lost_) restore_native_state();
    const auto command = current_;
    const auto pipeline = render_pipeline_->pipeline(primitive, raster_variant_);
    if (trace_passes()) {
        const DepthStencilState defaults{};
        const auto& ds = depth_stencil_ ? *depth_stencil_ : defaults;
        const auto* fragment = render_pipeline_->fragment_reflection();
        std::cerr << "[metal draw] " << pipeline_name(*render_pipeline_) << " / "
                  << (render_pipeline_->descriptor.fragment ? render_pipeline_->descriptor.fragment->name() : std::string("-"))
                  << " depth cmp " << ds.depth_compare << " write " << ds.depth_write
                  << " stencil " << (ds.front.active() || ds.back.active())
                  << " fragdepth " << (fragment ? static_cast<int>(fragment->depth) : -1)
                  << " fetch " << (fragment ? fragment->color_inputs.size() : 0) << '\n';
    }
    perf::add(perf::mtl_draws);
    if (pipeline != bound_pipeline_) {
        device->vk.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        bound_pipeline_ = pipeline;
        perf::add(perf::mtl_pipeline_binds);
    }
    if (render_pipeline_->layout != bound_layout_) {
        bound_layout_ = render_pipeline_->layout;
        for (auto& stage : render_stages_) stage.dirty = true;
        if (render_pipeline_->bindless) Bindless::of(*device)->bind(command, VK_PIPELINE_BIND_POINT_GRAPHICS, bound_layout_);
    }
    if (primitive != bound_topology_) {
        device->vk.vkCmdSetPrimitiveTopology(command, primitive_topology(primitive));
        // Metal restarts strips at the all-ones index.
        device->vk.vkCmdSetPrimitiveRestartEnable(command, primitive == 2 || primitive == 4 ? VK_TRUE : VK_FALSE);
        bound_topology_ = primitive;
    }
    const msl::Reflection* reflections[2] = {&render_pipeline_->vertex_reflection(), render_pipeline_->fragment_reflection()};
    if (reflections[1] && !reflections[1]->color_inputs.empty()) {
        // Framebuffer fetch sees the color written by earlier draws of the
        // pass: a by-region attachment-write -> input-attachment-read
        // dependency inside the rendering (dynamic rendering local read).
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        memory.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        memory.dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &memory;
        device->vk.vkCmdPipelineBarrier2(command, &dependency);
    }
    for (std::uint32_t index = 0; index < 2; ++index) {
        auto& stage = render_stages_[index];
        if (!stage.dirty) continue;
        const auto set = write_set(stage, render_pipeline_->stages[index], reflections[index]);
        if (set) {
            device->vk.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, bound_layout_, index, 1, &set, 0, nullptr);
            perf::add(perf::mtl_vk_binds);
        }
        stage.dirty = false;
    }
    for (std::size_t k = 0; k < render_pipeline_->vertex_bindings.size(); ++k) {
        const auto index = render_pipeline_->vertex_bindings[k];
        const auto& binding = render_stages_[0].buffers[index];
        if (!binding.vk_buffer)
            throw std::runtime_error("Metal draw: vertex descriptor buffer " + std::to_string(index) + " is not bound");
        if (render_pipeline_->dynamic_strides) {
            // Every binding's stride comes with the bind: the layout's, or
            // for MTLBufferLayoutStrideDynamic the bind's attributeStride.
            VkDeviceSize stride = render_pipeline_->vertex_strides[k];
            if (stride == dynamic_vertex_stride) {
                if (binding.attribute_stride == ~std::uint64_t{0})
                    throw std::runtime_error("Metal draw: vertex buffer " + std::to_string(index) +
                                             " has a dynamic stride layout but was bound without an attributeStride");
                stride = binding.attribute_stride;
            }
            device->vk.vkCmdBindVertexBuffers2(command, index, 1, &binding.vk_buffer, &binding.vk_offset, nullptr, &stride);
            perf::add(perf::mtl_vk_binds);
            bound_vertex_buffers_[index] = VK_NULL_HANDLE;   // the stride is not cached: rebind next time
            continue;
        }
        if (bound_vertex_buffers_[index] == binding.vk_buffer && bound_vertex_offsets_[index] == binding.vk_offset) continue;
        device->vk.vkCmdBindVertexBuffers(command, index, 1, &binding.vk_buffer, &binding.vk_offset);
        perf::add(perf::mtl_vk_binds);
        bound_vertex_buffers_[index] = binding.vk_buffer;
        bound_vertex_offsets_[index] = binding.vk_offset;
    }
}

void CommandBuffer::draw(std::uint32_t primitive, std::uint32_t vertex_start, std::uint32_t vertex_count,
                         std::uint32_t instance_count, std::uint32_t base_instance) {
    if (!vertex_count || !instance_count) return;
    if (foreign_render_) {
        auto call = json::Value::object(), primitives = json::Value::object();
        primitives.set("vertex_start", vertex_start);
        primitives.set("vertex_count", vertex_count);
        primitives.set("instance_count", instance_count);
        primitives.set("base_instance", base_instance);
        call.set("Primitives", std::move(primitives));
        foreign_draw(primitive, call, nullptr);
        return;
    }
    flush_render(primitive);
    device->vk.vkCmdDraw(current_, vertex_count, instance_count, vertex_start, base_instance);
}

void CommandBuffer::draw_indexed(std::uint32_t primitive, std::uint32_t index_count, std::uint32_t index_type,
    const std::shared_ptr<Buffer>& index_buffer, std::uint64_t index_offset, std::uint32_t instance_count,
    std::int32_t base_vertex, std::uint32_t base_instance) {
    if (!index_count || !instance_count) return;
    if (!index_buffer) throw std::runtime_error("Metal indexed draw without an index buffer");
    if (foreign_render_) {
        auto call = json::Value::object(), indexed = json::Value::object(), reference = json::Value::object();
        indexed.set("index_type", index_type == 0 ? 0 : 1);   // VK_INDEX_TYPE_UINT16 / UINT32
        reference.set("token", 1);
        reference.set("length", static_cast<std::uint64_t>(index_buffer->length));
        indexed.set("index_buffer", std::move(reference));
        indexed.set("index_count", index_count);
        indexed.set("index_offset", static_cast<std::uint64_t>(index_offset));
        indexed.set("instance_count", instance_count);
        indexed.set("base_vertex", base_vertex);
        indexed.set("base_instance", base_instance);
        call.set("Indexed", std::move(indexed));
        foreign_draw(primitive, call, index_buffer);
        return;
    }
    flush_render(primitive);
    retain(index_buffer);
    device->vk.vkCmdBindIndexBuffer(current_, index_buffer->buffer, index_offset,
                                    index_type == 0 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    device->vk.vkCmdDrawIndexed(current_, index_count, instance_count, 0, base_vertex, base_instance);
}

void CommandBuffer::draw_indirect(std::uint32_t primitive, const std::shared_ptr<Buffer>& indirect, std::uint64_t offset) {
    if (!indirect) throw std::runtime_error("Metal indirect draw without an indirect buffer");
    if (foreign_render_) {
        auto call = json::Value::object(), body = json::Value::object(), reference = json::Value::object();
        reference.set("token", 2);
        reference.set("offset", static_cast<std::uint64_t>(offset));
        body.set("indirect", std::move(reference));
        body.set("indexed", nullptr);
        call.set("Indirect", std::move(body));
        foreign_draw(primitive, call, nullptr, indirect);
        return;
    }
    flush_render(primitive);
    retain(indirect);
    // MTLDrawPrimitivesIndirectArguments == VkDrawIndirectCommand.
    device->vk.vkCmdDrawIndirect(current_, indirect->buffer, offset, 1, 16);
    if (trace_indirect()) indirect_traces_.push_back({indirect->buffer, offset, 16, pipeline_name(*render_pipeline_)});
}

void CommandBuffer::draw_indexed_indirect(std::uint32_t primitive, std::uint32_t index_type,
    const std::shared_ptr<Buffer>& index_buffer, std::uint64_t index_offset, const std::shared_ptr<Buffer>& indirect,
    std::uint64_t offset) {
    if (!indirect || !index_buffer) throw std::runtime_error("Metal indexed indirect draw without its buffers");
    if (foreign_render_) {
        auto call = json::Value::object(), body = json::Value::object(), reference = json::Value::object();
        auto indexed = json::Value::array(), index_reference = json::Value::object();
        reference.set("token", 2);
        reference.set("offset", static_cast<std::uint64_t>(offset));
        index_reference.set("token", 1);
        index_reference.set("length", static_cast<std::uint64_t>(index_buffer->length));
        indexed.push(std::uint32_t{index_type == 0 ? 0U : 1U});   // VK_INDEX_TYPE_UINT16 / UINT32
        indexed.push(std::move(index_reference));
        indexed.push(static_cast<std::uint64_t>(index_offset));
        body.set("indirect", std::move(reference));
        body.set("indexed", std::move(indexed));
        call.set("Indirect", std::move(body));
        foreign_draw(primitive, call, index_buffer, indirect);
        return;
    }
    flush_render(primitive);
    retain(index_buffer);
    retain(indirect);
    device->vk.vkCmdBindIndexBuffer(current_, index_buffer->buffer, index_offset,
                                    index_type == 0 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
    // MTLDrawIndexedPrimitivesIndirectArguments == VkDrawIndexedIndirectCommand.
    device->vk.vkCmdDrawIndexedIndirect(current_, indirect->buffer, offset, 1, 20);
    if (trace_indirect()) indirect_traces_.push_back({indirect->buffer, offset, 20, pipeline_name(*render_pipeline_)});
}

void CommandBuffer::set_object_threadgroup_memory(std::uint32_t index, std::uint32_t length) {
    require(EncoderKind::render, "setObjectThreadgroupMemoryLength:atIndex:");
    if (index >= 31) throw std::out_of_range("Metal object threadgroup memory index exceeds 30");
    if (object_threadgroup_memory_.size() <= index) object_threadgroup_memory_.resize(index + 1);
    object_threadgroup_memory_[index] = length;
}

void CommandBuffer::flush_mesh_render(const std::array<std::uint32_t, 3>& object_threads,
                                      const std::array<std::uint32_t, 3>& mesh_threads,
                                      const std::array<std::uint32_t, 3>& grid,
                                      std::uint32_t non_uniform_mask) {
    require(EncoderKind::render, "drawMesh");
    if (!mesh_pipeline_) throw std::runtime_error("Metal mesh draw without a mesh render pipeline state");
    if (native_state_lost_) restore_native_state();
    const auto command = current_;
    const auto pipeline = mesh_pipeline_->pipeline(object_threads, mesh_threads, raster_variant_, object_threadgroup_memory_);
    perf::add(perf::mtl_draws);
    if (pipeline != bound_pipeline_) {
        device->vk.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        bound_pipeline_ = pipeline;
        perf::add(perf::mtl_pipeline_binds);
    }
    if (mesh_pipeline_->layout != bound_layout_) {
        bound_layout_ = mesh_pipeline_->layout;
        for (auto& stage : render_stages_) stage.dirty = true;
        if (mesh_pipeline_->bindless) Bindless::of(*device)->bind(command, VK_PIPELINE_BIND_POINT_GRAPHICS, bound_layout_);
    }
    const auto* frag_refl = mesh_pipeline_->fragment_reflection();
    if (frag_refl && !frag_refl->color_inputs.empty()) {
        VkMemoryBarrier2 memory{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
        memory.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        memory.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
        memory.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        memory.dstAccessMask = VK_ACCESS_2_INPUT_ATTACHMENT_READ_BIT;
        VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
        dependency.dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
        dependency.memoryBarrierCount = 1;
        dependency.pMemoryBarriers = &memory;
        device->vk.vkCmdPipelineBarrier2(command, &dependency);
    }
    const auto bind_stage = [&](std::uint32_t stage_idx, std::uint32_t set_num, const StageLayout& layout,
                                const msl::Reflection* refl) {
        auto& stage = render_stages_[stage_idx];
        if (!stage.dirty) return;
        const auto set = write_set(stage, layout, refl);
        if (set) {
            device->vk.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_GRAPHICS, bound_layout_, set_num, 1, &set, 0, nullptr);
            perf::add(perf::mtl_vk_binds);
        }
        stage.dirty = false;
    };
    bind_stage(2, 0, mesh_pipeline_->stages[0], &mesh_pipeline_->mesh_reflection());
    bind_stage(1, 1, mesh_pipeline_->stages[1], frag_refl);
    if (mesh_pipeline_->descriptor.object)
        bind_stage(3, 3, mesh_pipeline_->stages[2], mesh_pipeline_->object_reflection());
#ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
    const KernelPushConstants push{{grid[0], grid[1], grid[2]}, non_uniform_mask};
    device->vk.vkCmdPushConstants(command, bound_layout_, VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT,
                                  0, sizeof(push), &push);
#else
    (void)grid; (void)non_uniform_mask;
#endif
}

void CommandBuffer::draw_mesh_threadgroups(const std::array<std::uint32_t, 3>& groups,
                                           const std::array<std::uint32_t, 3>& object_threads,
                                           const std::array<std::uint32_t, 3>& mesh_threads) {
#ifndef VK_EXT_MESH_SHADER_EXTENSION_NAME
    (void)groups; (void)object_threads; (void)mesh_threads;
    throw std::runtime_error("Metal mesh shaders require VK_EXT_mesh_shader");
#else
    if (!groups[0] || !groups[1] || !groups[2]) return;
    if (!device->vk.vkCmdDrawMeshTasksEXT)
        throw std::runtime_error("Metal drawMeshThreadgroups: VK_EXT_mesh_shader is unavailable");
    const auto& per = (mesh_pipeline_ && mesh_pipeline_->descriptor.object) ? object_threads : mesh_threads;
    flush_mesh_render(object_threads, mesh_threads,
                      {groups[0] * std::max(1U, per[0]), groups[1] * std::max(1U, per[1]), groups[2] * std::max(1U, per[2])}, 0);
    device->vk.vkCmdDrawMeshTasksEXT(current_, groups[0], groups[1], groups[2]);
#endif
}

void CommandBuffer::draw_mesh_threads(const std::array<std::uint32_t, 3>& grid,
                                      const std::array<std::uint32_t, 3>& object_threads,
                                      const std::array<std::uint32_t, 3>& mesh_threads) {
#ifndef VK_EXT_MESH_SHADER_EXTENSION_NAME
    (void)grid; (void)object_threads; (void)mesh_threads;
    throw std::runtime_error("Metal mesh shaders require VK_EXT_mesh_shader");
#else
    if (!grid[0] || !grid[1] || !grid[2]) return;
    if (!device->vk.vkCmdDrawMeshTasksEXT)
        throw std::runtime_error("Metal drawMeshThreads: VK_EXT_mesh_shader is unavailable");
    const bool has_object = mesh_pipeline_ && mesh_pipeline_->descriptor.object;
    const auto& per = has_object ? object_threads : mesh_threads;
    const std::array<std::uint32_t, 3> groups{div_up(grid[0], std::max(1U, per[0])),
                                              div_up(grid[1], std::max(1U, per[1])),
                                              div_up(grid[2], std::max(1U, per[2]))};
    flush_mesh_render(object_threads, mesh_threads, grid, has_object ? 1U : 2U);
    device->vk.vkCmdDrawMeshTasksEXT(current_, groups[0], groups[1], groups[2]);
#endif
}

void CommandBuffer::draw_mesh_threadgroups_indirect(const std::shared_ptr<Buffer>& indirect, std::uint64_t offset,
                                                    const std::array<std::uint32_t, 3>& object_threads,
                                                    const std::array<std::uint32_t, 3>& mesh_threads) {
#ifndef VK_EXT_MESH_SHADER_EXTENSION_NAME
    (void)indirect; (void)offset; (void)object_threads; (void)mesh_threads;
    throw std::runtime_error("Metal mesh shaders require VK_EXT_mesh_shader");
#else
    if (!indirect) throw std::runtime_error("Metal indirect mesh draw without an indirect buffer");
    if (!device->vk.vkCmdDrawMeshTasksIndirectEXT)
        throw std::runtime_error("Metal drawMeshThreadgroupsWithIndirectBuffer: VK_EXT_mesh_shader is unavailable");
    flush_mesh_render(object_threads, mesh_threads);
    retain(indirect);
    device->vk.vkCmdDrawMeshTasksIndirectEXT(current_, indirect->buffer, offset, 1, 12);
#endif
}

void CommandBuffer::build_acceleration_structure(const std::shared_ptr<AccelerationStructure>& dst,
                                                 const AccelerationStructureBuildDesc& desc,
                                                 const std::shared_ptr<Buffer>& scratch, std::uint64_t scratch_offset,
                                                 const std::shared_ptr<AccelerationStructure>& refit_src) {
    require(EncoderKind::acceleration_structure, "buildAccelerationStructure:");
#ifndef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
    (void)dst; (void)desc; (void)scratch; (void)scratch_offset; (void)refit_src;
    throw std::runtime_error("Metal acceleration structures require VK_KHR_acceleration_structure");
#else
    if (!device->acceleration_structure || !device->vk.vkCmdBuildAccelerationStructuresKHR)
        throw std::runtime_error("Metal acceleration structures are not supported on " + device->profile().name);
    if (!dst || !scratch) throw std::runtime_error("Metal acceleration structure build with nil destination or scratch buffer");
    dst->ensure_created(desc.is_instance);
    retain(dst);
    retain(scratch);
    if (refit_src) retain(refit_src);

    VkAccelerationStructureBuildGeometryInfoKHR build{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR};
    build.type = desc.is_instance ? VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR
                                  : VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    if (desc.usage & 1) build.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_UPDATE_BIT_KHR;
    if (desc.usage & 2) build.flags |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR;
    else build.flags |= VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    build.flags |= VK_BUILD_ACCELERATION_STRUCTURE_ALLOW_COMPACTION_BIT_KHR;
    build.mode = refit_src ? VK_BUILD_ACCELERATION_STRUCTURE_MODE_UPDATE_KHR
                           : VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    build.srcAccelerationStructure = refit_src ? refit_src->handle : VK_NULL_HANDLE;
    build.dstAccelerationStructure = dst->handle;
    build.scratchData.deviceAddress = scratch->address + scratch_offset;

    std::vector<VkAccelerationStructureGeometryKHR> geoms;
    std::vector<VkAccelerationStructureBuildRangeInfoKHR> ranges;
    if (desc.is_instance) {
        if (desc.instance_descriptor_type == 2 || desc.instance_descriptor_type == 4)
            throw std::runtime_error("Alchemy Metal: motion instance acceleration structure descriptors are not translated");
        const bool indirect_type = desc.instance_descriptor_type == 3;
        VkDeviceAddress inst_addr = 0;
        if (desc.instance_count > 0) {
            if (!desc.instance_buffer)
                throw std::runtime_error("Metal instance acceleration structure build without an instanceDescriptorBuffer");
            const std::uint8_t* src_bytes = desc.instance_buffer->contents();
            std::vector<std::uint8_t> staging;
            const std::uint64_t min_stride = indirect_type ? 72 : (desc.instance_descriptor_type == 1 ? 68 : 64);
            const std::uint64_t stride = std::max<std::uint64_t>(min_stride, desc.instance_stride);
            const std::uint64_t total_src = stride * desc.instance_count;
            if (!src_bytes) {
                staging.resize(static_cast<std::size_t>(total_src));
                desc.instance_buffer->read(desc.instance_offset, staging);
                src_bytes = staging.data();
            } else {
                src_bytes += desc.instance_offset;
            }
            const auto up = upload(sizeof(VkAccelerationStructureInstanceKHR) * desc.instance_count, 16);
            auto* out = reinterpret_cast<VkAccelerationStructureInstanceKHR*>(up.pointer);
            for (std::uint32_t i = 0; i < desc.instance_count; ++i) {
                const auto* s = src_bytes + stride * i;
                VkAccelerationStructureInstanceKHR vk_inst{};
                // Metal MTLPackedFloat4x3: 4 columns of 3 floats -> Vulkan 3x4 row-major.
                float cols[12]{};
                std::memcpy(cols, s, 48);
                for (int r = 0; r < 3; ++r)
                    for (int c = 0; c < 4; ++c)
                        vk_inst.transform.matrix[r][c] = cols[c * 3 + r];
                std::uint32_t opts{}, mask{}, sbt_off{};
                std::memcpy(&opts, s + 48, 4);
                std::memcpy(&mask, s + 52, 4);
                std::memcpy(&sbt_off, s + 56, 4);
                std::uint32_t user_id = i;
                if (indirect_type) {
                    std::uint64_t res_id{};
                    std::memcpy(&user_id, s + 60, 4);
                    std::memcpy(&res_id, s + 64, 8);
                    vk_inst.accelerationStructureReference =
                        AccelerationStructure::lookup_device_address(*device, res_id);
                } else {
                    std::uint32_t as_idx{};
                    std::memcpy(&as_idx, s + 60, 4);
                    if (desc.instance_descriptor_type == 1 || stride >= 68) std::memcpy(&user_id, s + 64, 4);
                    if (as_idx < desc.instanced.size() && desc.instanced[as_idx]) {
                        retain(desc.instanced[as_idx]);
                        vk_inst.accelerationStructureReference = desc.instanced[as_idx]->device_address;
                    }
                }
                vk_inst.instanceCustomIndex = user_id & 0xffffffU;
                vk_inst.mask = mask & 0xffU;
                vk_inst.instanceShaderBindingTableRecordOffset = sbt_off & 0xffffffU;
                std::uint32_t flags = 0;
                if (opts & 1) flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
                if (opts & 2) flags |= VK_GEOMETRY_INSTANCE_TRIANGLE_FLIP_FACING_BIT_KHR;
                if (opts & 4) flags |= VK_GEOMETRY_INSTANCE_FORCE_OPAQUE_BIT_KHR;
                if (opts & 8) flags |= VK_GEOMETRY_INSTANCE_FORCE_NO_OPAQUE_BIT_KHR;
                vk_inst.flags = flags;
                out[i] = vk_inst;
            }
            inst_addr = up.address;
        }
        VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
        g.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
        g.geometry.instances = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR};
        g.geometry.instances.arrayOfPointers = VK_FALSE;
        g.geometry.instances.data.deviceAddress = inst_addr;
        geoms.push_back(g);
        VkAccelerationStructureBuildRangeInfoKHR r{};
        r.primitiveCount = desc.instance_count;
        ranges.push_back(r);
    } else {
        for (const auto& t : desc.triangles) {
            if (t.vertex_buffer) retain(t.vertex_buffer);
            if (t.index_buffer) retain(t.index_buffer);
            if (t.transform_buffer) retain(t.transform_buffer);
            VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            g.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
            g.flags = t.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
            auto& tri = g.geometry.triangles;
            tri = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR};
            tri.vertexFormat = t.vertex_format == 29 ? VK_FORMAT_R32G32_SFLOAT
                             : (t.vertex_format == 25 || t.vertex_format == 26 || t.vertex_format == 27) ? VK_FORMAT_R16G16B16A16_SFLOAT
                             : VK_FORMAT_R32G32B32_SFLOAT;
            tri.vertexData.deviceAddress = t.vertex_buffer ? t.vertex_buffer->address + t.vertex_offset : 0;
            tri.vertexStride = t.vertex_stride ? t.vertex_stride : 12;
            const std::uint64_t avail = t.vertex_buffer && t.vertex_buffer->length > t.vertex_offset
                ? (t.vertex_buffer->length - t.vertex_offset) / tri.vertexStride : 0;
            tri.maxVertex = avail > 0 ? static_cast<std::uint32_t>(avail - 1) : 0;
            tri.indexType = t.index_buffer ? (t.index_type == 0 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32)
                                           : VK_INDEX_TYPE_NONE_KHR;
            tri.indexData.deviceAddress = t.index_buffer ? t.index_buffer->address + t.index_offset : 0;
            tri.transformData.deviceAddress = t.transform_buffer ? t.transform_buffer->address + t.transform_offset : 0;
            geoms.push_back(g);
            VkAccelerationStructureBuildRangeInfoKHR r{};
            r.primitiveCount = t.triangle_count;
            ranges.push_back(r);
        }
        for (const auto& b : desc.bounding_boxes) {
            if (b.bounding_box_buffer) retain(b.bounding_box_buffer);
            VkAccelerationStructureGeometryKHR g{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR};
            g.geometryType = VK_GEOMETRY_TYPE_AABBS_KHR;
            g.flags = b.opaque ? VK_GEOMETRY_OPAQUE_BIT_KHR : 0;
            g.geometry.aabbs = {VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_AABBS_DATA_KHR};
            g.geometry.aabbs.data.deviceAddress = b.bounding_box_buffer ? b.bounding_box_buffer->address + b.bounding_box_offset : 0;
            g.geometry.aabbs.stride = b.bounding_box_stride ? b.bounding_box_stride : 24;
            geoms.push_back(g);
            VkAccelerationStructureBuildRangeInfoKHR r{};
            r.primitiveCount = b.bounding_box_count;
            ranges.push_back(r);
        }
    }
    build.geometryCount = static_cast<std::uint32_t>(geoms.size());
    build.pGeometries = geoms.data();
    const VkAccelerationStructureBuildRangeInfoKHR* range_ptr = ranges.data();
    device->vk.vkCmdBuildAccelerationStructuresKHR(current_, 1, &build, &range_ptr);
    barrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR |
            VK_ACCESS_2_SHADER_READ_BIT);
#endif
}

void CommandBuffer::copy_acceleration_structure(const std::shared_ptr<AccelerationStructure>& src,
                                                const std::shared_ptr<AccelerationStructure>& dst, bool compact) {
    require(EncoderKind::acceleration_structure, "copyAccelerationStructure:");
#ifndef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
    (void)src; (void)dst; (void)compact;
    throw std::runtime_error("Metal acceleration structures require VK_KHR_acceleration_structure");
#else
    if (!device->acceleration_structure || !device->vk.vkCmdCopyAccelerationStructureKHR)
        throw std::runtime_error("Metal acceleration structures are not supported on " + device->profile().name);
    if (!src || !dst || !src->handle) throw std::runtime_error("Metal acceleration structure copy with unbuilt source or nil destination");
    dst->ensure_created(src->kind == VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR);
    retain(src);
    retain(dst);
    VkCopyAccelerationStructureInfoKHR info{VK_STRUCTURE_TYPE_COPY_ACCELERATION_STRUCTURE_INFO_KHR};
    info.src = src->handle;
    info.dst = dst->handle;
    info.mode = compact ? VK_COPY_ACCELERATION_STRUCTURE_MODE_COMPACT_KHR
                        : VK_COPY_ACCELERATION_STRUCTURE_MODE_CLONE_KHR;
    device->vk.vkCmdCopyAccelerationStructureKHR(current_, &info);
    barrier(VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_COPY_BIT_KHR,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_SHADER_READ_BIT);
#endif
}

void CommandBuffer::write_compacted_size(const std::shared_ptr<AccelerationStructure>& as,
                                         const std::shared_ptr<Buffer>& buffer, std::uint64_t offset, bool uint32_size) {
    require(EncoderKind::acceleration_structure, "writeCompactedAccelerationStructureSize:");
#ifndef VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME
    (void)as; (void)buffer; (void)offset; (void)uint32_size;
    throw std::runtime_error("Metal acceleration structures require VK_KHR_acceleration_structure");
#else
    if (!device->acceleration_structure || !device->vk.vkCmdWriteAccelerationStructuresPropertiesKHR)
        throw std::runtime_error("Metal acceleration structures are not supported on " + device->profile().name);
    if (!as || !as->handle || !buffer)
        throw std::runtime_error("Metal writeCompactedAccelerationStructureSize with nil or unbuilt resource");
    retain(as);
    retain(buffer);
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
    qi.queryType = VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR;
    qi.queryCount = 1;
    VkQueryPool pool{};
    check(device->vk.vkCreateQueryPool(device->device, &qi, nullptr, &pool), "vkCreateQueryPool");
    Device* owner = device.get();
    on_complete([owner, pool] { owner->vk.vkDestroyQueryPool(owner->device, pool, nullptr); });
    device->vk.vkCmdResetQueryPool(current_, pool, 0, 1);
    device->vk.vkCmdWriteAccelerationStructuresPropertiesKHR(current_, 1, &as->handle,
                                                             VK_QUERY_TYPE_ACCELERATION_STRUCTURE_COMPACTED_SIZE_KHR, pool, 0);
    device->vk.vkCmdCopyQueryPoolResults(current_, pool, 0, 1, buffer->buffer, offset, uint32_size ? 4 : 8,
                                         (uint32_size ? 0 : VK_QUERY_RESULT_64_BIT) | VK_QUERY_RESULT_WAIT_BIT);
    barrier(VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_HOST_READ_BIT);
#endif
}

void CommandBuffer::set_tessellation_factor_buffer(std::shared_ptr<Buffer> buffer, std::uint64_t offset,
                                                   std::uint32_t instance_stride) {
    // The control stage reads the factors as 32-bit words.
    if (offset % 4) throw std::runtime_error("Metal tessellation factor buffer offset must be a multiple of 4");
    tessellation_factors_ = std::move(buffer);
    tessellation_factor_offset_ = offset;
    tessellation_instance_stride_ = instance_stride;
}

void CommandBuffer::set_tessellation_factor_scale(float scale) { tessellation_factor_scale_ = scale; }

void CommandBuffer::draw_patches(const PatchDraw& draw) {
    if (foreign_render_) throw std::runtime_error("Alchemy Metal: tessellation is not translated for precompiled (metallib) pipelines");
    if (!render_pipeline_) throw std::runtime_error("Metal draw without a render pipeline state");
    if (!draw.indirect && (!draw.patch_count || !draw.instance_count)) return;
    if (render_pipeline_->tessellation && draw.control_points != render_pipeline_->control_points)
        throw std::runtime_error("drawPatches: numberOfPatchControlPoints " + std::to_string(draw.control_points) +
                                 " differs from the post-tessellation function's " +
                                 std::to_string(render_pipeline_->control_points));
    if (!tessellation_factors_) throw std::runtime_error("drawPatches without a tessellation factor buffer");
    if (draw.indexed && !draw.control_point_indices) throw std::runtime_error("drawIndexedPatches without a control point index buffer");
    if (draw.indexed && !render_pipeline_->descriptor.tessellation.control_point_index_type)
        throw std::runtime_error("drawIndexedPatches needs the pipeline's tessellationControlPointIndexType");
    if (!draw.indexed && render_pipeline_->descriptor.tessellation.control_point_index_type)
        throw std::runtime_error("drawPatches with a pipeline whose tessellationControlPointIndexType is not None");
    flush_render(patch_primitive);
    msl::TessellationPushConstants constants;
    constants.factors = tessellation_factors_->address + tessellation_factor_offset_;
    if (draw.patch_indices) constants.patch_indices = draw.patch_indices->address + draw.patch_index_offset;
    if (draw.indexed) constants.control_point_indices = draw.control_point_indices->address + draw.control_point_index_offset;
    constants.instance_stride = tessellation_instance_stride_;
    constants.scale = tessellation_factor_scale_;
    const auto& buffers = render_pipeline_->tessellation_buffers;
    for (std::size_t k = 0; k < buffers.size(); ++k) {
        const auto& binding = render_stages_[0].buffers[buffers[k]];
        if (!binding.address)
            throw std::runtime_error("Metal draw: vertex descriptor buffer " + std::to_string(buffers[k]) + " is not bound");
        constants.buffers[k] = binding.address;
    }
    device->vk.vkCmdPushConstants(current_, render_pipeline_->layout, VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, 0,
                                  sizeof(constants), &constants);
    retain(tessellation_factors_);
    if (draw.patch_indices) retain(draw.patch_indices);
    if (draw.indexed) retain(draw.control_point_indices);
    // One patch-list vertex per patch: MTLDrawPatchIndirectArguments ==
    // VkDrawIndirectCommand (patchCount, instanceCount, patchStart, baseInstance).
    if (draw.indirect) {
        retain(draw.indirect);
        device->vk.vkCmdDrawIndirect(current_, draw.indirect->buffer, draw.indirect_offset, 1, 16);
    } else {
        device->vk.vkCmdDraw(current_, draw.patch_count, draw.instance_count, draw.patch_start, draw.base_instance);
    }
}

static_assert(offsetof(GpuIndirectRenderCommand, draw) == 16);
static_assert(offsetof(GpuIndirectRenderCommand, index_address) == 48);
static_assert(offsetof(GpuIndirectRenderCommand, index_size) == 56);
static_assert(offsetof(GpuIndirectRenderCommand, index_type) == 60);
static_assert(offsetof(GpuIndirectRenderCommand, mesh_groups) == 64);
static_assert(offsetof(GpuIndirectRenderCommand, vertex) == 80);
static_assert(sizeof(VkDrawIndirectCommand) == 16);
static_assert(sizeof(VkDrawIndexedIndirectCommand) == 20);
static_assert(offsetof(GpuIndirectComputeCommand, dispatch) == 16);
static_assert(offsetof(GpuIndirectComputeCommand, grid) == 32);
static_assert(offsetof(GpuIndirectComputeCommand, non_uniform) == 44);
static_assert(offsetof(GpuIndirectComputeCommand, threads) == 48);
static_assert(sizeof(VkDispatchIndirectCommand) == 12);
static_assert(sizeof(KernelPushConstants) == 16);
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
static_assert(sizeof(VkBindVertexBufferIndirectCommandEXT) == sizeof(GpuIndirectVertexBinding));
static_assert(offsetof(VkBindVertexBufferIndirectCommandEXT, bufferAddress) == offsetof(GpuIndirectVertexBinding, address));
static_assert(offsetof(VkBindVertexBufferIndirectCommandEXT, size) == offsetof(GpuIndirectVertexBinding, size));
static_assert(offsetof(VkBindVertexBufferIndirectCommandEXT, stride) == offsetof(GpuIndirectVertexBinding, stride));
static_assert(sizeof(VkBindIndexBufferIndirectCommandEXT) == 16);
static_assert(offsetof(VkBindIndexBufferIndirectCommandEXT, bufferAddress) == 0);
static_assert(offsetof(VkBindIndexBufferIndirectCommandEXT, size) == 8);
static_assert(offsetof(VkBindIndexBufferIndirectCommandEXT, indexType) == 12);
#endif

namespace {

#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
struct DgcPreprocessBuffer {
    Device* owner{};
    VkBuffer buffer{};
    Allocation memory;
    VkDeviceAddress address{};
    VkDeviceSize size{};
    ~DgcPreprocessBuffer() {
        if (!owner) return;
        Device* d = owner;
        auto b = buffer;
        auto m = memory;
        d->defer([d, b, m]() mutable {
            if (b) d->vk.vkDestroyBuffer(d->device, b, nullptr);
            d->free(m);
        });
    }
};

std::shared_ptr<DgcPreprocessBuffer> allocate_dgc_preprocess(Device& d, const VkMemoryRequirements& req) {
    auto out = std::make_shared<DgcPreprocessBuffer>();
    out->owner = &d;
    VkBufferUsageFlags2CreateInfoKHR usage2{VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO_KHR};
    usage2.usage = VK_BUFFER_USAGE_2_PREPROCESS_BUFFER_BIT_EXT | VK_BUFFER_USAGE_2_INDIRECT_BUFFER_BIT_KHR |
                   VK_BUFFER_USAGE_2_SHADER_DEVICE_ADDRESS_BIT_KHR;
    VkBufferCreateInfo info{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    info.pNext = &usage2;
    info.size = std::max<VkDeviceSize>(req.size, 4);
    info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    check(d.vk.vkCreateBuffer(d.device, &info, nullptr, &out->buffer), "vkCreateBuffer(dgc preprocess)");
    VkMemoryRequirements buf_req{};
    d.vk.vkGetBufferMemoryRequirements(d.device, out->buffer, &buf_req);
    buf_req.alignment = std::max(buf_req.alignment, req.alignment);
    if (req.memoryTypeBits) buf_req.memoryTypeBits &= req.memoryTypeBits;
    out->memory = d.allocate(buf_req, MemoryKind::device_local, false);
    check(d.vk.vkBindBufferMemory(d.device, out->buffer, out->memory.memory, out->memory.offset),
          "vkBindBufferMemory(dgc preprocess)");
    VkBufferDeviceAddressInfo addr{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO};
    addr.buffer = out->buffer;
    out->address = d.vk.vkGetBufferDeviceAddress(d.device, &addr);
    out->size = info.size;
    return out;
}
#endif

} // namespace

struct IndirectCommandBuffer::DgcState {
    Device* owner{};
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
    struct Key {
        VkPipelineLayout layout{};
        VkShaderStageFlags stages{};
        std::uint32_t token_kind{};
        std::uint32_t vertex_mask{};
        bool push_constants{};
        bool operator<(const Key& other) const noexcept {
            return std::tie(layout, stages, token_kind, vertex_mask, push_constants) <
                   std::tie(other.layout, other.stages, other.token_kind, other.vertex_mask, other.push_constants);
        }
    };
    struct Entry {
        VkIndirectCommandsLayoutEXT layout{};
        std::weak_ptr<void> lifetime;
    };
    std::map<Key, Entry> layouts;
    void clear() {
        if (!owner || layouts.empty()) return;
        std::vector<VkIndirectCommandsLayoutEXT> dead;
        dead.reserve(layouts.size());
        for (const auto& [_, entry] : layouts)
            if (entry.layout) dead.push_back(entry.layout);
        layouts.clear();
        if (!dead.empty()) {
            Device* d = owner;
            d->defer([d, dead = std::move(dead)] {
                for (const auto icl : dead) d->vk.vkDestroyIndirectCommandsLayoutEXT(d->device, icl, nullptr);
            });
        }
    }
    void prune_expired() {
        if (!owner) return;
        std::vector<VkIndirectCommandsLayoutEXT> dead;
        for (auto it = layouts.begin(); it != layouts.end();) {
            if (it->second.lifetime.expired()) {
                if (it->second.layout) dead.push_back(it->second.layout);
                it = layouts.erase(it);
            } else {
                ++it;
            }
        }
        if (!dead.empty()) {
            Device* d = owner;
            d->defer([d, dead = std::move(dead)] {
                for (const auto icl : dead) d->vk.vkDestroyIndirectCommandsLayoutEXT(d->device, icl, nullptr);
            });
        }
    }
#endif
};

IndirectCommandBuffer::IndirectCommandBuffer(std::uint32_t types, std::uint32_t count, bool inherit_pipeline,
                                             bool inherit_buffers, ResourceOptions options)
    : command_types(types), inherit_pipeline(inherit_pipeline), inherit_buffers(inherit_buffers),
      resource_options(options) {
    if (types & render_types) render.resize(count);
    if (types & compute_types) compute.resize(count);
}

IndirectCommandBuffer::~IndirectCommandBuffer() {
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
    if (dgc) dgc->clear();
#endif
}

std::shared_ptr<Buffer> IndirectCommandBuffer::ensure_gpu_buffer(const std::shared_ptr<Device>& device) {
    std::lock_guard lock(mutex);
    if (!gpu_buffer) {
        const auto bytes = std::max<VkDeviceSize>(4, VkDeviceSize{size()} * slot_stride());
        gpu_buffer = Buffer::create(device, bytes, resource_options);
        if (auto* ptr = gpu_buffer->contents()) {
            std::memset(ptr, 0, static_cast<std::size_t>(bytes));
        } else {
            device->immediate([&](VkCommandBuffer cmd) {
                device->vk.vkCmdFillBuffer(cmd, gpu_buffer->buffer, 0, bytes, 0);
            });
        }
    }
    return gpu_buffer;
}

std::uint64_t IndirectCommandBuffer::gpu_resource_id(const std::shared_ptr<Device>& device) {
    const auto buffer = ensure_gpu_buffer(device);
    std::lock_guard lock(mutex);
    gpu_encoded = true;
    return buffer->address;
}

void IndirectCommandBuffer::reset(std::uint32_t first, std::uint32_t count) {
    std::lock_guard lock(mutex);
    if (std::uint64_t{first} + count > size()) throw std::runtime_error("Metal indirect command range is outside the buffer");
    for (std::uint32_t i = first; i < first + count; ++i) {
        if (i < render.size()) render[i] = {};
        if (i < compute.size()) compute[i] = {};
    }
    if (gpu_buffer && gpu_buffer->contents() && count) {
        const auto stride = std::uint64_t{slot_stride()};
        std::memset(gpu_buffer->contents() + std::uint64_t{first} * stride, 0, std::uint64_t{count} * stride);
    }
}

void IndirectCommandBuffer::copy_to(IndirectCommandBuffer& destination, std::uint32_t first, std::uint32_t count,
                                    std::uint32_t at) const {
    if (std::uint64_t{first} + count > size() || std::uint64_t{at} + count > destination.size())
        throw std::runtime_error("Metal indirect command copy range is outside a buffer");
    if (&destination == this) {
        std::lock_guard lock(mutex);
        const auto render_copy = render;
        const auto compute_copy = compute;
        for (std::uint32_t i = 0; i < count; ++i) {
            if (first + i < render_copy.size() && at + i < render.size()) destination.render[at + i] = render_copy[first + i];
            if (first + i < compute_copy.size() && at + i < compute.size()) destination.compute[at + i] = compute_copy[first + i];
        }
        if (gpu_buffer && gpu_buffer->contents() && count) {
            const auto stride = std::uint64_t{slot_stride()};
            std::memmove(gpu_buffer->contents() + std::uint64_t{at} * stride,
                         gpu_buffer->contents() + std::uint64_t{first} * stride, std::uint64_t{count} * stride);
        }
        return;
    }
    std::scoped_lock lock(mutex, destination.mutex);
    for (std::uint32_t i = 0; i < count; ++i) {
        if (first + i < render.size() && at + i < destination.render.size()) destination.render[at + i] = render[first + i];
        if (first + i < compute.size() && at + i < destination.compute.size()) destination.compute[at + i] = compute[first + i];
    }
    if (gpu_buffer && gpu_buffer->contents() && destination.gpu_buffer && destination.gpu_buffer->contents() && count &&
        slot_stride() == destination.slot_stride()) {
        const auto stride = std::uint64_t{slot_stride()};
        std::memcpy(destination.gpu_buffer->contents() + std::uint64_t{at} * stride,
                    gpu_buffer->contents() + std::uint64_t{first} * stride, std::uint64_t{count} * stride);
    }
    if (gpu_encoded) destination.gpu_encoded = true;
}

void CommandBuffer::reset_commands(IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t count) {
    require(EncoderKind::blit, "resetCommandsInBuffer:withRange:");
    commands.reset(first, count);
    std::shared_ptr<Buffer> gpu;
    {
        std::lock_guard lock(commands.mutex);
        gpu = commands.gpu_buffer;
    }
    if (gpu && count) {
        const auto stride = std::uint64_t{commands.slot_stride()};
        fill_buffer(gpu, std::uint64_t{first} * stride, std::uint64_t{count} * stride, 0);
    }
}

void CommandBuffer::copy_commands(const IndirectCommandBuffer& source, std::uint32_t first, std::uint32_t count,
                                  IndirectCommandBuffer& destination, std::uint32_t at) {
    require(EncoderKind::blit, "copyIndirectCommandBuffer:sourceRange:destination:destinationIndex:");
    source.copy_to(destination, first, count, at);
    std::shared_ptr<Buffer> src_gpu;
    bool src_encoded{}, dst_encoded{};
    {
        if (&source == &destination) {
            std::lock_guard lock(source.mutex);
            src_gpu = source.gpu_buffer;
            src_encoded = dst_encoded = source.gpu_encoded;
        } else {
            std::scoped_lock lock(source.mutex, destination.mutex);
            src_gpu = source.gpu_buffer;
            src_encoded = source.gpu_encoded;
            dst_encoded = destination.gpu_encoded;
        }
    }
    if (!count || (!src_encoded && !dst_encoded)) return;
    if (!src_gpu || source.slot_stride() != destination.slot_stride())
        throw std::runtime_error("Alchemy Metal: copyIndirectCommandBuffer: mismatched or unbacked GPU indirect command buffers");
    const auto dst_gpu = destination.ensure_gpu_buffer(device);
    const auto stride = std::uint64_t{source.slot_stride()};
    copy_buffer(src_gpu, std::uint64_t{first} * stride, dst_gpu, std::uint64_t{at} * stride, std::uint64_t{count} * stride);
    if (src_encoded && &source != &destination) {
        std::lock_guard lock(destination.mutex);
        destination.gpu_encoded = true;
    }
}

void CommandBuffer::execute_gpu_commands(const IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t max_count,
                                         const std::shared_ptr<Buffer>& count_buffer, std::uint64_t count_offset) {
    if (!max_count) return;
    if (std::uint64_t{first} + max_count > commands.size())
        throw std::runtime_error("executeCommandsInBuffer: the range is outside the indirect command buffer");
    if (!commands.inherit_pipeline)
        throw std::runtime_error("Alchemy Metal: GPU-encoded indirect command buffers with inheritPipelineState=NO require indirect execution sets (not yet wired)");
    std::shared_ptr<Buffer> gpu;
    std::array<std::uint32_t, 3> threads_hint{0, 0, 0};
    {
        std::lock_guard lock(commands.mutex);
        gpu = commands.gpu_buffer;
        threads_hint = commands.compute_threads_hint;
    }
    if (!gpu) throw std::runtime_error("Alchemy Metal: GPU-encoded indirect command buffer has no backing GPU buffer");
    retain(gpu);
    if (count_buffer) retain(count_buffer);
    const auto stride = commands.slot_stride();

#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
    const auto dispatch_dgc = [&](VkShaderStageFlags stages, std::uint32_t token_kind, std::uint32_t vertex_mask,
                                  bool push_constants, VkPipeline pipeline, VkPipelineLayout pipeline_layout,
                                  const std::shared_ptr<void>& owner_lifetime) {
        if ((device->dgc_properties.supportedIndirectCommandsShaderStages & stages) != stages)
            throw std::runtime_error("Alchemy Metal: VK_EXT_device_generated_commands does not support the required shader stages on " +
                                     device->profile().name);
        if (stride > device->dgc_properties.maxIndirectCommandsIndirectStride)
            throw std::runtime_error("Alchemy Metal: GPU indirect command stride exceeds maxIndirectCommandsIndirectStride");
        if (max_count > device->dgc_properties.maxIndirectSequenceCount)
            throw std::runtime_error("Alchemy Metal: GPU indirect command count exceeds maxIndirectSequenceCount");
        VkIndirectCommandsLayoutEXT icl{};
        {
            std::lock_guard lock(commands.mutex);
            if (!commands.dgc) {
                commands.dgc = std::make_unique<IndirectCommandBuffer::DgcState>();
                commands.dgc->owner = device.get();
            }
            commands.dgc->prune_expired();
            const IndirectCommandBuffer::DgcState::Key key{pipeline_layout, stages, token_kind, vertex_mask, push_constants};
            if (const auto found = commands.dgc->layouts.find(key); found != commands.dgc->layouts.end()) {
                icl = found->second.layout;
            } else {
                std::vector<VkIndirectCommandsLayoutTokenEXT> tokens;
                std::array<VkIndirectCommandsVertexBufferTokenEXT, GpuIndirectRenderCommand::max_vertex_buffers> vb_tokens{};
                VkIndirectCommandsIndexBufferTokenEXT ib_token{VK_INDIRECT_COMMANDS_INPUT_MODE_VULKAN_INDEX_BUFFER_EXT};
                VkIndirectCommandsPushConstantTokenEXT pc_token{{VK_SHADER_STAGE_COMPUTE_BIT, 0, msl::kernel_push_constant_size}};
                if (token_kind == 1 || token_kind == 2) {
                    for (std::uint32_t b = 0; b < GpuIndirectRenderCommand::max_vertex_buffers; ++b) {
                        if (!(vertex_mask & (1U << b))) continue;
                        vb_tokens[b].vertexBindingUnit = b;
                        VkIndirectCommandsLayoutTokenEXT tok{VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT};
                        tok.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_VERTEX_BUFFER_EXT;
                        tok.data.pVertexBuffer = &vb_tokens[b];
                        tok.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectRenderCommand, vertex) +
                                                                b * sizeof(GpuIndirectVertexBinding));
                        tokens.push_back(tok);
                    }
                }
                if (token_kind == 2) {
                    VkIndirectCommandsLayoutTokenEXT tok{VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT};
                    tok.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_INDEX_BUFFER_EXT;
                    tok.data.pIndexBuffer = &ib_token;
                    tok.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectRenderCommand, index_address));
                    tokens.push_back(tok);
                }
                if (push_constants) {
                    VkIndirectCommandsLayoutTokenEXT tok{VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT};
                    tok.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_PUSH_CONSTANT_EXT;
                    tok.data.pPushConstant = &pc_token;
                    tok.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectComputeCommand, grid));
                    tokens.push_back(tok);
                }
                VkIndirectCommandsLayoutTokenEXT exec{VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_TOKEN_EXT};
                if (token_kind == 1) {
                    exec.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_EXT;
                    exec.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectRenderCommand, draw));
                } else if (token_kind == 2) {
                    exec.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_INDEXED_EXT;
                    exec.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectRenderCommand, draw));
                } else if (token_kind == 3) {
#ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
                    exec.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DRAW_MESH_TASKS_EXT;
                    exec.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectRenderCommand, mesh_groups));
#else
                    throw std::runtime_error("Alchemy Metal: GPU-encoded mesh indirect draws require VK_EXT_mesh_shader");
#endif
                } else {
                    exec.type = VK_INDIRECT_COMMANDS_TOKEN_TYPE_DISPATCH_EXT;
                    exec.offset = static_cast<std::uint32_t>(offsetof(GpuIndirectComputeCommand, dispatch));
                }
                tokens.push_back(exec);
                VkIndirectCommandsLayoutCreateInfoEXT info{VK_STRUCTURE_TYPE_INDIRECT_COMMANDS_LAYOUT_CREATE_INFO_EXT};
                info.shaderStages = stages;
                info.indirectStride = stride;
                info.pipelineLayout = pipeline_layout;
                info.tokenCount = static_cast<std::uint32_t>(tokens.size());
                info.pTokens = tokens.data();
                check(device->vk.vkCreateIndirectCommandsLayoutEXT(device->device, &info, nullptr, &icl),
                      "vkCreateIndirectCommandsLayoutEXT");
                commands.dgc->layouts.emplace(key, IndirectCommandBuffer::DgcState::Entry{icl, owner_lifetime});
            }
        }
        VkGeneratedCommandsPipelineInfoEXT pipe_info{VK_STRUCTURE_TYPE_GENERATED_COMMANDS_PIPELINE_INFO_EXT};
        pipe_info.pipeline = pipeline;
        VkGeneratedCommandsMemoryRequirementsInfoEXT mem_info{VK_STRUCTURE_TYPE_GENERATED_COMMANDS_MEMORY_REQUIREMENTS_INFO_EXT};
        mem_info.pNext = &pipe_info;
        mem_info.indirectCommandsLayout = icl;
        mem_info.maxSequenceCount = max_count;
        mem_info.maxDrawCount = 1;
        VkMemoryRequirements2 req{VK_STRUCTURE_TYPE_MEMORY_REQUIREMENTS_2};
        device->vk.vkGetGeneratedCommandsMemoryRequirementsEXT(device->device, &mem_info, &req);
        std::shared_ptr<DgcPreprocessBuffer> preprocess;
        if (req.memoryRequirements.size > 0) {
            preprocess = allocate_dgc_preprocess(*device, req.memoryRequirements);
            retain(preprocess);
        }
        VkGeneratedCommandsInfoEXT gen{VK_STRUCTURE_TYPE_GENERATED_COMMANDS_INFO_EXT};
        gen.shaderStages = stages;
        gen.indirectCommandsLayout = icl;
        gen.indirectAddress = gpu->address + std::uint64_t{first} * stride;
        gen.indirectAddressSize = std::uint64_t{max_count} * stride;
        gen.preprocessAddress = preprocess ? preprocess->address : 0;
        gen.preprocessSize = preprocess ? preprocess->size : 0;
        gen.maxSequenceCount = max_count;
        gen.sequenceCountAddress = count_buffer ? (count_buffer->address + count_offset) : 0;
        gen.maxDrawCount = 1;
        device->vk.vkCmdExecuteGeneratedCommandsEXT(current_, VK_FALSE, &gen);
    };
#else
    (void)count_offset;
#endif

    if (encoder_ == EncoderKind::render) {
        if (!commands.is_render())
            throw std::runtime_error("executeCommandsInBuffer: compute indirect command buffer used in a render encoder");
        const auto types = commands.command_types;
        if (types & (4U | 8U))
            throw std::runtime_error("Alchemy Metal: GPU-encoded patch indirect draws are not supported");
        std::uint32_t kind{};
        const auto* mapped = reinterpret_cast<const GpuIndirectRenderCommand*>(gpu->contents());
        if (types == 1U) kind = 1;
        else if (types == 2U) kind = 2;
        else if ((types & ~(128U | 256U)) == 0) kind = 3;
        else if (mapped && !count_buffer) {
            for (std::uint32_t i = 0; i < max_count; ++i) {
                const auto k = mapped[first + i].kind;
                if (!k) continue;
                const auto norm = (k == 4U) ? 3U : k;
                if (!kind) kind = norm;
                else if (kind != norm)
                    throw std::runtime_error("Alchemy Metal: GPU-encoded indirect command buffers with mixed draw types in one range are not supported");
            }
            if (!kind) {
                if (types & 1U) kind = 1;
                else if (types & 2U) kind = 2;
                else kind = 3;
            }
        } else {
            throw std::runtime_error("Alchemy Metal: GPU-encoded indirect command buffer must use a single command type bit (draw, drawIndexed, or drawMesh)");
        }
        if (kind == 1 || kind == 2) {
            if (!render_pipeline_) throw std::runtime_error("Metal GPU indirect draw without a render pipeline state");
            std::uint32_t primitive = render_pipeline_->descriptor.topology_class == 1 ? 0U
                                    : render_pipeline_->descriptor.topology_class == 2 ? 1U : 3U;
            if (mapped) {
                for (std::uint32_t i = 0; i < max_count; ++i) {
                    if (mapped[first + i].kind && mapped[first + i].primitive <= 4U) {
                        primitive = mapped[first + i].primitive;
                        break;
                    }
                }
            }
            std::uint32_t vertex_mask{};
            if (!commands.inherit_buffers) {
                if (!device->device_generated_commands)
                    throw std::runtime_error("Alchemy Metal: GPU-encoded indirect command buffers with inheritBuffers=NO require VK_EXT_device_generated_commands");
                for (const auto binding : render_pipeline_->vertex_bindings) {
                    if (binding >= GpuIndirectRenderCommand::max_vertex_buffers)
                        throw std::runtime_error("Alchemy Metal: GPU-encoded indirect vertex buffer binding exceeds supported limit (8)");
                    vertex_mask |= (1U << binding);
                }
            }
            flush_render(primitive);
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
            if (device->device_generated_commands) {
                dispatch_dgc(VK_SHADER_STAGE_VERTEX_BIT, kind, vertex_mask, false, bound_pipeline_, bound_layout_, render_pipeline_);
                return;
            }
#endif
            (void)vertex_mask;
            if (kind == 2)
                throw std::runtime_error("Alchemy Metal: GPU-encoded indexed indirect draws require VK_EXT_device_generated_commands (unavailable on " +
                                         device->profile().name + ")");
            const auto draw_offset = std::uint64_t{first} * stride + offsetof(GpuIndirectRenderCommand, draw);
            if (device->features10.multiDrawIndirect) {
                device->vk.vkCmdDrawIndirect(current_, gpu->buffer, draw_offset, max_count, stride);
            } else {
                for (std::uint32_t i = 0; i < max_count; ++i)
                    device->vk.vkCmdDrawIndirect(current_, gpu->buffer, draw_offset + std::uint64_t{i} * stride, 1, stride);
            }
            return;
        }
        // Mesh indirect commands (kind == 3).
#ifndef VK_EXT_MESH_SHADER_EXTENSION_NAME
        throw std::runtime_error("Alchemy Metal: GPU-encoded mesh indirect draws require VK_EXT_mesh_shader");
#else
        if (!mesh_pipeline_) throw std::runtime_error("Metal GPU indirect mesh draw without a mesh render pipeline state");
        if (!commands.inherit_buffers)
            throw std::runtime_error("Alchemy Metal: GPU-encoded mesh indirect command buffers with inheritBuffers=NO are not supported (shader argument-table updates are not wired)");
        if (!device->mesh_shader) throw std::runtime_error("Alchemy Metal: GPU-encoded mesh indirect draws require VK_EXT_mesh_shader");
        std::array<std::uint32_t, 3> obj_threads{1, 1, 1}, mesh_threads{1, 1, 1};
        if (mapped) {
            for (std::uint32_t i = 0; i < max_count; ++i) {
                const auto& slot = mapped[first + i];
                if (slot.kind == 3U || slot.kind == 4U) {
                    if (slot.mesh_threads[0] && slot.mesh_threads[1] && slot.mesh_threads[2])
                        mesh_threads = {slot.mesh_threads[0], slot.mesh_threads[1], slot.mesh_threads[2]};
                    if (slot.object_threads[0] && slot.object_threads[1] && slot.object_threads[2])
                        obj_threads = {slot.object_threads[0], slot.object_threads[1], slot.object_threads[2]};
                    break;
                }
            }
        }
        flush_mesh_render(obj_threads, mesh_threads);
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
        if (device->device_generated_commands) {
            const VkShaderStageFlags stages = mesh_pipeline_->descriptor.object
                ? (VK_SHADER_STAGE_TASK_BIT_EXT | VK_SHADER_STAGE_MESH_BIT_EXT) : VK_SHADER_STAGE_MESH_BIT_EXT;
            dispatch_dgc(stages, 3, 0, false, bound_pipeline_, bound_layout_, mesh_pipeline_);
            return;
        }
#endif
        if (!device->vk.vkCmdDrawMeshTasksIndirectEXT)
            throw std::runtime_error("Alchemy Metal: GPU-encoded mesh indirect draws require VK_EXT_mesh_shader");
        const auto mesh_offset = std::uint64_t{first} * stride + offsetof(GpuIndirectRenderCommand, mesh_groups);
        if (device->features10.multiDrawIndirect) {
            device->vk.vkCmdDrawMeshTasksIndirectEXT(current_, gpu->buffer, mesh_offset, max_count, stride);
        } else {
            for (std::uint32_t i = 0; i < max_count; ++i)
                device->vk.vkCmdDrawMeshTasksIndirectEXT(current_, gpu->buffer, mesh_offset + std::uint64_t{i} * stride, 1, stride);
        }
        return;
#endif
    }

    require(EncoderKind::compute, "executeCommandsInBuffer:");
    if (commands.is_render())
        throw std::runtime_error("executeCommandsInBuffer: render indirect command buffer used in a compute encoder");
    if (!compute_pipeline_) throw std::runtime_error("Metal GPU indirect dispatch without a compute pipeline state");
    if (!commands.inherit_buffers)
        throw std::runtime_error("Alchemy Metal: GPU-encoded compute indirect command buffers with inheritBuffers=NO are not supported (shader argument-table updates are not wired)");
    std::array<std::uint32_t, 3> threads{0, 0, 0};
    if (threads_hint[0] && threads_hint[1] && threads_hint[2]) {
        threads = threads_hint;
    } else if (const auto* mapped = reinterpret_cast<const GpuIndirectComputeCommand*>(gpu->contents())) {
        for (std::uint32_t i = 0; i < max_count; ++i) {
            const auto& slot = mapped[first + i];
            if (slot.kind && slot.threads[0] && slot.threads[1] && slot.threads[2]) {
                threads = {slot.threads[0], slot.threads[1], slot.threads[2]};
                break;
            }
        }
    }
    if (!threads[0] || !threads[1] || !threads[2]) threads = compute_pipeline_->last_threads();
    flush_compute(threads, {0, 0, 0}, false);
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
    if (device->device_generated_commands) {
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMMAND_PREPROCESS_BIT_EXT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                VK_ACCESS_2_COMMAND_PREPROCESS_READ_BIT_EXT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        dispatch_dgc(VK_SHADER_STAGE_COMPUTE_BIT, 4, 0, true, bound_pipeline_, bound_layout_, compute_pipeline_);
        return;
    }
#endif
    const auto dispatch_offset = std::uint64_t{first} * stride + offsetof(GpuIndirectComputeCommand, dispatch);
    for (std::uint32_t i = 0; i < max_count; ++i) {
        if (!concurrent_ && i > 0)
            barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                    VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
        device->vk.vkCmdDispatchIndirect(current_, gpu->buffer, dispatch_offset + std::uint64_t{i} * stride);
    }
}

void CommandBuffer::execute_commands_indirect(const IndirectCommandBuffer& commands, const std::shared_ptr<Buffer>& range_buffer,
                                              std::uint64_t range_offset) {
    if (!range_buffer || range_offset + 8 > range_buffer->length)
        throw std::runtime_error("Alchemy Metal: executeCommandsInBuffer:indirectBuffer: range buffer is nil or too small");
    bool is_gpu{};
    {
        std::lock_guard lock(commands.mutex);
        is_gpu = commands.gpu_encoded && commands.gpu_buffer != nullptr;
    }
    if (is_gpu && device->device_generated_commands) {
        std::uint32_t location{};
        bool location_known{};
        if (const auto* ptr = range_buffer->contents()) {
            std::memcpy(&location, ptr + range_offset, 4);
            location_known = true;
        }
        if (!location_known || location == 0) {
            execute_gpu_commands(commands, 0, commands.size(), range_buffer, range_offset + 4);
            return;
        }
    }
    std::uint32_t range[2]{};
    if (const auto* ptr = range_buffer->contents()) {
        std::memcpy(range, ptr + range_offset, 8);
    } else {
        std::array<std::uint8_t, 8> bytes{};
        range_buffer->read(range_offset, bytes);
        std::memcpy(range, bytes.data(), 8);
    }
    execute_commands(commands, range[0], range[1]);
}

void CommandBuffer::execute_commands(const IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t count) {
    bool is_gpu{};
    {
        std::lock_guard lock(commands.mutex);
        is_gpu = commands.gpu_encoded && commands.gpu_buffer != nullptr;
    }
    if (is_gpu) {
        execute_gpu_commands(commands, first, count, nullptr, 0);
        return;
    }
    std::lock_guard lock(commands.mutex);
    const auto bind = [&](Stage stage, std::uint32_t index, const IndirectBinding& binding) {
        if (!binding.buffer) return;
        set_buffer(stage, index, binding.buffer, binding.offset);
        if (binding.stride != ~std::uint64_t{0}) set_attribute_stride(stage, index, binding.stride);
    };
    if (encoder_ == EncoderKind::render) {
        if (std::uint64_t{first} + count > commands.render.size())
            throw std::runtime_error("executeCommandsInBuffer: the range is outside the render commands");
        const auto pipeline = render_pipeline_;
        const auto mesh_pipeline = mesh_pipeline_;
        const auto foreign = foreign_render_;
        const auto vertex = render_stages_[0].buffers, fragment = render_stages_[1].buffers;
        const auto mesh = render_stages_[2].buffers, object = render_stages_[3].buffers;
        const auto obj_mem = object_threadgroup_memory_;
        const auto factors = tessellation_factors_;
        const auto factor_offset = tessellation_factor_offset_;
        const auto factor_stride = tessellation_instance_stride_;
        for (std::uint32_t i = first; i < first + count; ++i) {
            const auto& command = commands.render[i];
            if (command.kind == IndirectRenderCommand::Kind::none) continue;
            if (!commands.inherit_pipeline) {
                if (command.pipeline) set_render_pipeline(command.pipeline);
                else if (command.mesh_pipeline) set_render_pipeline(command.mesh_pipeline);
                else if (command.foreign) set_render_pipeline(command.foreign);
                else throw std::runtime_error("indirect render command " + std::to_string(i) + " has no pipeline state");
            }
            if (!commands.inherit_buffers) {
                for (std::uint32_t index = 0; index < 31; ++index) {
                    bind(Stage::vertex, index, command.vertex[index]);
                    bind(Stage::fragment, index, command.fragment[index]);
                    bind(Stage::object, index, command.object[index]);
                    bind(Stage::mesh, index, command.mesh[index]);
                }
            }
            for (std::uint32_t index = 0; index < 31; ++index)
                if (command.object_threadgroup_memory[index])
                    set_object_threadgroup_memory(index, command.object_threadgroup_memory[index]);
            switch (command.kind) {
            case IndirectRenderCommand::Kind::draw:
                draw(command.primitive, command.vertex_start, command.count, command.instance_count, command.base_instance);
                break;
            case IndirectRenderCommand::Kind::draw_indexed:
                draw_indexed(command.primitive, command.count, command.index_type, command.index_buffer, command.index_offset,
                             command.instance_count, command.base_vertex, command.base_instance);
                break;
            case IndirectRenderCommand::Kind::draw_mesh_threadgroups:
                draw_mesh_threadgroups(command.mesh_grid, command.object_threads, command.mesh_threads);
                break;
            case IndirectRenderCommand::Kind::draw_mesh_threads:
                draw_mesh_threads(command.mesh_grid, command.object_threads, command.mesh_threads);
                break;
            default:
                set_tessellation_factor_buffer(command.factors, command.factor_offset, command.factor_stride);
                draw_patches(command.patches);
                break;
            }
        }
        // The encoder's own state applies again after the commands.
        render_pipeline_ = pipeline;
        mesh_pipeline_ = mesh_pipeline;
        foreign_render_ = foreign;
        render_stages_[0].buffers = vertex;
        render_stages_[1].buffers = fragment;
        render_stages_[2].buffers = mesh;
        render_stages_[3].buffers = object;
        for (auto& st : render_stages_) st.dirty = true;
        object_threadgroup_memory_ = obj_mem;
        bound_vertex_buffers_ = {};
        tessellation_factors_ = factors;
        tessellation_factor_offset_ = factor_offset;
        tessellation_instance_stride_ = factor_stride;
        return;
    }
    require(EncoderKind::compute, "executeCommandsInBuffer:withRange:");
    if (std::uint64_t{first} + count > commands.compute.size())
        throw std::runtime_error("executeCommandsInBuffer: the range is outside the compute commands");
    const auto pipeline = compute_pipeline_;
    const auto foreign = foreign_compute_;
    const auto buffers = compute_stage_.buffers;
    const auto memory = threadgroup_memory_;
    for (std::uint32_t i = first; i < first + count; ++i) {
        const auto& command = commands.compute[i];
        if (command.kind == IndirectComputeCommand::Kind::none) continue;
        if (command.barrier) memory_barrier(1);
        if (!commands.inherit_pipeline) {
            if (command.pipeline) set_compute_pipeline(command.pipeline);
            else if (command.foreign) set_compute_pipeline(command.foreign);
            else throw std::runtime_error("indirect compute command " + std::to_string(i) + " has no pipeline state");
        }
        if (!commands.inherit_buffers)
            for (std::uint32_t index = 0; index < 31; ++index) bind(Stage::kernel, index, command.buffers[index]);
        for (std::uint32_t index = 0; index < 31; ++index)
            if (command.threadgroup_memory[index]) set_threadgroup_memory(index, command.threadgroup_memory[index]);
        if (command.kind == IndirectComputeCommand::Kind::threads) dispatch_threads(command.grid, command.threads);
        else dispatch_threadgroups(command.grid, command.threads);
    }
    compute_pipeline_ = pipeline;
    foreign_compute_ = foreign;
    compute_stage_.buffers = buffers;
    compute_stage_.dirty = true;
    threadgroup_memory_ = memory;
}

void CommandBuffer::memory_barrier(std::uint64_t) {
    if (encoder_ == EncoderKind::compute) {
        VkPipelineStageFlags2 dst_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
        VkAccessFlags2 dst_access = VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
#if defined(VK_EXT_DEVICE_GENERATED_COMMANDS_EXTENSION_NAME) && defined(VK_KHR_MAINTENANCE_5_EXTENSION_NAME)
        if (device->device_generated_commands) {
            dst_stage |= VK_PIPELINE_STAGE_2_COMMAND_PREPROCESS_BIT_EXT;
            dst_access |= VK_ACCESS_2_COMMAND_PREPROCESS_READ_BIT_EXT;
        }
#endif
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT, dst_stage, dst_access);
        return;
    }
    require(EncoderKind::render, "memoryBarrierWithScope:");
    // A barrier cannot sit inside a dynamic-rendering instance: suspend the
    // pass, barrier, and resume it with the attachments' contents loaded.
    suspend_render();
    full_barrier();
    resume_render();
}

void CommandBuffer::suspend_render() {
    if (query_active_) { device->vk.vkCmdEndQuery(current_, queries_, query_count_ - 1); query_active_ = false; }
    device->vk.vkCmdEndRendering(current_);
}

void CommandBuffer::resume_render() {
    for (auto& color : color_infos_) { color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD; color.storeOp = VK_ATTACHMENT_STORE_OP_STORE; }
    depth_info_.loadOp = stencil_info_.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    depth_info_.storeOp = stencil_info_.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    device->vk.vkCmdBeginRendering(current_, &rendering_);
    if (!query_offsets_.empty() && queries_) {
        // The visibility mode continues with the same offset.
        const auto offset = query_offsets_.back();
        set_visibility_mode(1, offset);
    }
}

void CommandBuffer::sample_counter(const std::shared_ptr<CounterSampleBuffer>& buffer, std::uint32_t index, bool with_barrier) {
    if (encoder_ == EncoderKind::none) throw std::runtime_error("Metal sampleCountersInBuffer: outside an encoder");
    const bool render = encoder_ == EncoderKind::render;
    if (render) suspend_render();
    if (with_barrier) full_barrier();
    write_samples({CounterSample{buffer, index}}, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    if (render) resume_render();
}

// ---- compute ------------------------------------------------------------------------------

void CommandBuffer::set_compute_pipeline(std::shared_ptr<ComputePipeline> pipeline) {
    require(EncoderKind::compute, "setComputePipelineState:");
    perf::add(perf::mtl_set_pipeline);
    retain(pipeline);
    compute_pipeline_ = std::move(pipeline);
    foreign_compute_.reset();
}

void CommandBuffer::set_threadgroup_memory(std::uint32_t index, std::uint32_t length) {
    require(EncoderKind::compute, "setThreadgroupMemoryLength:atIndex:");
    if (index >= 31) throw std::out_of_range("Metal threadgroup memory index exceeds 30");
    if (threadgroup_memory_.size() <= index) threadgroup_memory_.resize(index + 1);
    threadgroup_memory_[index] = length;
}

void CommandBuffer::flush_compute(const std::array<std::uint32_t, 3>& threads, const std::array<std::uint32_t, 3>& grid,
                                  bool non_uniform) {
    require(EncoderKind::compute, "dispatch");
    if (!compute_pipeline_) throw std::runtime_error("Metal dispatch without a compute pipeline state");
    perf::add(perf::mtl_dispatches);
    const auto command = current_;
    if (!concurrent_ && dispatched_)
        barrier(VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT,
                VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_WRITE_BIT | VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT);
    const auto pipeline = compute_pipeline_->pipeline(threads, threadgroup_memory_);
    if (trace_passes())
        std::cerr << "[metal dispatch] " << (compute_pipeline_->label.empty() ? compute_pipeline_->function->name()
                                                                                  : compute_pipeline_->label)
                  << " grid " << grid[0] << 'x' << grid[1] << 'x' << grid[2] << " threads " << threads[0] << 'x' << threads[1]
                  << 'x' << threads[2] << (concurrent_ ? " concurrent" : "") << '\n';
    if (pipeline != bound_pipeline_) {
        device->vk.vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        bound_pipeline_ = pipeline;
        perf::add(perf::mtl_pipeline_binds);
    }
    if (compute_pipeline_->layout != bound_layout_) {
        bound_layout_ = compute_pipeline_->layout;
        compute_stage_.dirty = true;
        if (compute_pipeline_->bindless) Bindless::of(*device)->bind(command, VK_PIPELINE_BIND_POINT_COMPUTE, bound_layout_);
    }
    if (compute_stage_.dirty) {
        const auto set = write_set(compute_stage_, compute_pipeline_->stage, &compute_pipeline_->function->reflection());
        if (set) device->vk.vkCmdBindDescriptorSets(command, VK_PIPELINE_BIND_POINT_COMPUTE, bound_layout_, 0, 1, &set, 0, nullptr);
        compute_stage_.dirty = false;
    }
    const KernelPushConstants push{{grid[0], grid[1], grid[2]}, non_uniform ? 1U : 0U};
    device->vk.vkCmdPushConstants(command, bound_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    dispatched_ = true;
}

void CommandBuffer::dispatch_threadgroups(const std::array<std::uint32_t, 3>& groups, const std::array<std::uint32_t, 3>& threads) {
    if (!groups[0] || !groups[1] || !groups[2]) return;
    if (foreign_compute_) {
        auto dispatch = json::Value::object(), body = json::Value::object();
        auto g = json::Value::array(), t = json::Value::array();
        for (int i = 0; i < 3; ++i) { g.push(groups[i]); t.push(threads[i]); }
        body.set("groups", std::move(g));
        body.set("threads_per_group", std::move(t));
        dispatch.set("Threadgroups", std::move(body));
        foreign_dispatch(dispatch);
        return;
    }
    flush_compute(threads, {groups[0] * threads[0], groups[1] * threads[1], groups[2] * threads[2]}, false);
    device->vk.vkCmdDispatch(current_, groups[0], groups[1], groups[2]);
}

void CommandBuffer::dispatch_threads(const std::array<std::uint32_t, 3>& grid, const std::array<std::uint32_t, 3>& threads) {
    if (!grid[0] || !grid[1] || !grid[2]) return;
    if (foreign_compute_) {
        auto dispatch = json::Value::object(), body = json::Value::object();
        auto g = json::Value::array(), t = json::Value::array();
        for (int i = 0; i < 3; ++i) { g.push(grid[i]); t.push(threads[i]); }
        body.set("threads", std::move(g));
        body.set("threads_per_group", std::move(t));
        dispatch.set("Threads", std::move(body));
        foreign_dispatch(dispatch);
        return;
    }
    const std::array<std::uint32_t, 3> groups{div_up(grid[0], threads[0]), div_up(grid[1], threads[1]), div_up(grid[2], threads[2])};
    const bool uniform = groups[0] * threads[0] == grid[0] && groups[1] * threads[1] == grid[1] && groups[2] * threads[2] == grid[2];
    if (!uniform && compute_pipeline_ && !compute_pipeline_->reads_grid) {
        // The kernel cannot see the grid: threads past it run (Metal never
        // runs them). Kernels that bound-check their own inputs are fine.
        static std::atomic<bool> reported{false};
        if (!reported.exchange(true))
            std::cerr << "Alchemy Metal: dispatchThreads: with a non-uniform grid on kernel "
                      << compute_pipeline_->function->name()
                      << ", which does not read the kernel grid push constants; threads beyond the grid run\n";
    }
    flush_compute(threads, grid, !uniform);
    device->vk.vkCmdDispatch(current_, groups[0], groups[1], groups[2]);
}

void CommandBuffer::dispatch_indirect(const std::shared_ptr<Buffer>& indirect, std::uint64_t offset,
                                      const std::array<std::uint32_t, 3>& threads) {
    if (!indirect) throw std::runtime_error("Metal indirect dispatch without an indirect buffer");
    if (foreign_compute_) {
        auto dispatch = json::Value::object(), body = json::Value::object(), reference = json::Value::object();
        auto t = json::Value::array();
        for (int i = 0; i < 3; ++i) t.push(threads[i]);
        reference.set("token", 2);
        reference.set("offset", static_cast<std::uint64_t>(offset));
        body.set("indirect", std::move(reference));
        body.set("threads_per_group", std::move(t));
        dispatch.set("ThreadgroupsIndirect", std::move(body));
        foreign_dispatch(dispatch, indirect);
        return;
    }
    // The grid lives in GPU memory: threads_per_grid is unknown here (0).
    flush_compute(threads, {0, 0, 0}, false);
    retain(indirect);
    // MTLDispatchThreadgroupsIndirectArguments == VkDispatchIndirectCommand.
    device->vk.vkCmdDispatchIndirect(current_, indirect->buffer, offset);
}

// ---- blit -----------------------------------------------------------------------------------

namespace {
VkImageAspectFlags blit_aspect(const Texture& texture, std::uint64_t options) {
    // MTLBlitOptionDepthFromDepthStencil = 1, StencilFromDepthStencil = 2.
    if (options & 1) return VK_IMAGE_ASPECT_DEPTH_BIT;
    if (options & 2) return VK_IMAGE_ASPECT_STENCIL_BIT;
    return texture.view_aspects();
}

// Metal specifies both pitches in bytes. Vulkan can express a padded
// volume as one region only if each plane starts on a whole row.
void copy_buffer_image(VkCommandBuffer command, const Buffer& buffer, const Texture& texture, bool upload,
                       std::uint64_t offset, std::uint64_t row, std::uint64_t image, const Region& region,
                       std::uint32_t level, std::uint32_t slice, VkImageAspectFlags aspect) {
    if (level >= texture.descriptor.mipmap_levels || slice >= texture.layer_count())
        throw std::out_of_range("Metal blit outside texture levels or slices");
    const auto extent = texture.level_extent(level);
    if (region.x >= extent.width || region.width > extent.width - region.x ||
        region.y >= extent.height || region.height > extent.height - region.y ||
        region.z >= extent.depth || region.depth > extent.depth - region.z)
        throw std::out_of_range("Metal blit outside texture extent");

    const auto& format = *texture.info;
    const std::uint64_t block = aspect == VK_IMAGE_ASPECT_STENCIL_BIT ? 1 : format.block_bytes;
    const auto width = (1 + (region.width - 1) / format.block_width) * block;
    const auto rows = 1 + (region.height - 1) / format.block_height;
    if (!row) row = width;
    if (row < width || row > INT32_MAX || row % block)
        throw std::out_of_range("Metal blit has invalid bytesPerRow");
    const auto span = (rows - 1) * row + width;
    if (!image) image = rows * row;
    if (offset > buffer.length || span > buffer.length - offset ||
        (region.depth > 1 && (image < span || image > (buffer.length - offset - span) / (region.depth - 1))))
        throw std::out_of_range("Metal blit has invalid image pitch or exceeds its buffer");

    auto copy = texture.copy_region(offset, row == width ? 0 : row, 0, region, level, slice, aspect);
    std::vector<VkBufferImageCopy> planes;
    if (region.depth > 1 && image != rows * row) {
        const auto image_rows = image / row;
        if (image_rows * row == image && image_rows <= UINT32_MAX / format.block_height) {
            copy.bufferImageHeight = static_cast<std::uint32_t>(image_rows * format.block_height);
        } else {
            // Keep a single GPU command, even when each plane needs its own
            // byte offset. Never copy padding or add a barrier per plane.
            if (image % block) throw std::out_of_range("Metal blit has unaligned image pitch");
            copy.imageExtent.depth = 1;
            planes.resize(region.depth, copy);
            for (std::uint32_t z = 0; z < region.depth; ++z) {
                planes[z].bufferOffset += z * image;
                planes[z].imageOffset.z += static_cast<std::int32_t>(z);
            }
        }
    }
    const auto count = planes.empty() ? 1U : region.depth;
    const auto* copies = planes.empty() ? &copy : planes.data();
    auto& vk = texture.device->vk;
    if (upload)
        vk.vkCmdCopyBufferToImage(command, buffer.buffer, texture.image, VK_IMAGE_LAYOUT_GENERAL, count, copies);
    else
        vk.vkCmdCopyImageToBuffer(command, texture.image, VK_IMAGE_LAYOUT_GENERAL, buffer.buffer, count, copies);
}
} // namespace

#define ALCHEMY_BLIT_PROLOGUE(operation)                                                                  \
    require(EncoderKind::blit, operation);                                                                \
    perf::add(perf::mtl_blits);                                                                           \
    if (blit_started_)                                                                                  \
        barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,                     \
                VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT); \
    blit_started_ = true

void CommandBuffer::copy_buffer(const std::shared_ptr<Buffer>& source, std::uint64_t source_offset,
                                const std::shared_ptr<Buffer>& destination, std::uint64_t destination_offset, std::uint64_t size) {
    ALCHEMY_BLIT_PROLOGUE("copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:");
    if (!size) return;
    retain(source);
    retain(destination);
    const VkBufferCopy copy{source_offset, destination_offset, size};
    device->vk.vkCmdCopyBuffer(current_, source->buffer, destination->buffer, 1, &copy);
}

void CommandBuffer::copy_buffer_to_texture(const std::shared_ptr<Buffer>& source, std::uint64_t offset,
    std::uint64_t bytes_per_row, std::uint64_t bytes_per_image, const Region& size, const std::shared_ptr<Texture>& destination,
    std::uint32_t slice, std::uint32_t level, std::uint64_t options) {
    ALCHEMY_BLIT_PROLOGUE("copyFromBuffer:...toTexture:");
    if (!size.width || !size.height || !size.depth) return;
    retain(source);
    prepare_texture(destination);
    if (destination->is_buffer()) {
        const VkBufferCopy copy{offset, destination->buffer_offset + static_cast<std::uint64_t>(size.x) * destination->info->block_bytes,
                                static_cast<std::uint64_t>(size.width) * destination->info->block_bytes};
        device->vk.vkCmdCopyBuffer(current_, source->buffer, destination->buffer->buffer, 1, &copy);
        return;
    }
    copy_buffer_image(current_, *source, *destination, true, offset, bytes_per_row, bytes_per_image,
                      size, level, slice, blit_aspect(*destination, options));
}

void CommandBuffer::copy_texture_to_buffer(const std::shared_ptr<Texture>& source, std::uint32_t slice, std::uint32_t level,
    const Region& region, const std::shared_ptr<Buffer>& destination, std::uint64_t offset, std::uint64_t bytes_per_row,
    std::uint64_t bytes_per_image, std::uint64_t options) {
    ALCHEMY_BLIT_PROLOGUE("copyFromTexture:...toBuffer:");
    if (!region.width || !region.height || !region.depth) return;
    prepare_texture(source, false);
    retain(destination);
    if (source->is_buffer()) {
        const VkBufferCopy copy{source->buffer_offset + static_cast<std::uint64_t>(region.x) * source->info->block_bytes, offset,
                                static_cast<std::uint64_t>(region.width) * source->info->block_bytes};
        device->vk.vkCmdCopyBuffer(current_, source->buffer->buffer, destination->buffer, 1, &copy);
        return;
    }
    copy_buffer_image(current_, *destination, *source, false, offset, bytes_per_row, bytes_per_image,
                      region, level, slice, blit_aspect(*source, options));
}

void CommandBuffer::copy_texture(const std::shared_ptr<Texture>& source, std::uint32_t source_slice, std::uint32_t source_level,
    const Region& region, const std::shared_ptr<Texture>& destination, std::uint32_t destination_slice,
    std::uint32_t destination_level, std::uint32_t x, std::uint32_t y, std::uint32_t z) {
    ALCHEMY_BLIT_PROLOGUE("copyFromTexture:...toTexture:");
    if (!region.width || !region.height || !region.depth) return;
    if (source->is_buffer() || destination->is_buffer()) {
        // A texture buffer is one row of texels in its buffer: the copy is a
        // buffer copy, or a buffer<->image copy of a single row.
        if (region.height != 1 || region.depth != 1)
            throw std::runtime_error("Metal copy between a texture buffer and a texture taller than one row");
        prepare_texture(source, false);
        prepare_texture(destination);
        const auto bytes = static_cast<std::uint64_t>(region.width) * source->info->block_bytes;
        if (source->is_buffer() && destination->is_buffer()) {
            const VkBufferCopy copy{source->buffer_offset + static_cast<std::uint64_t>(region.x) * source->info->block_bytes,
                                    destination->buffer_offset + static_cast<std::uint64_t>(x) * destination->info->block_bytes, bytes};
            device->vk.vkCmdCopyBuffer(current_, source->buffer->buffer, destination->buffer->buffer, 1, &copy);
        } else if (source->is_buffer()) {
            const Region target{x, y, z, region.width, 1, 1};
            const auto copy = destination->copy_region(
                source->buffer_offset + static_cast<std::uint64_t>(region.x) * source->info->block_bytes, bytes, bytes, target,
                destination_level, destination_slice, destination->view_aspects());
            device->vk.vkCmdCopyBufferToImage(current_, source->buffer->buffer, destination->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        } else {
            const auto copy = source->copy_region(
                destination->buffer_offset + static_cast<std::uint64_t>(x) * destination->info->block_bytes, bytes, bytes, region,
                source_level, source_slice, source->view_aspects());
            device->vk.vkCmdCopyImageToBuffer(current_, source->image, VK_IMAGE_LAYOUT_GENERAL, destination->buffer->buffer, 1, &copy);
        }
        return;
    }
    prepare_texture(source, false);
    prepare_texture(destination);
    const bool source_volume = source->descriptor.type == TextureType::type3d;
    const bool destination_volume = destination->descriptor.type == TextureType::type3d;
    VkImageCopy copy{};
    copy.srcSubresource = {source->view_aspects(), source->base_level + source_level,
                           source->base_layer + (source_volume ? 0 : source_slice), 1};
    copy.dstSubresource = {destination->view_aspects(), destination->base_level + destination_level,
                           destination->base_layer + (destination_volume ? 0 : destination_slice), 1};
    copy.srcOffset = {static_cast<std::int32_t>(region.x), static_cast<std::int32_t>(region.y),
                      static_cast<std::int32_t>(source_volume ? region.z : 0)};
    copy.dstOffset = {static_cast<std::int32_t>(x), static_cast<std::int32_t>(y),
                      static_cast<std::int32_t>(destination_volume ? z : 0)};
    copy.extent = {region.width, region.height, source_volume ? region.depth : 1};
    device->vk.vkCmdCopyImage(current_, source->image, VK_IMAGE_LAYOUT_GENERAL, destination->image, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
}

void CommandBuffer::copy_texture_all(const std::shared_ptr<Texture>& source, const std::shared_ptr<Texture>& destination) {
    // copyFromTexture:toTexture: copies every level and slice both have.
    const auto levels = std::min(source->descriptor.mipmap_levels, destination->descriptor.mipmap_levels);
    const auto slices = std::min(source->layer_count(), destination->layer_count());
    for (std::uint32_t level = 0; level < levels; ++level) {
        const auto extent = source->level_extent(level);
        for (std::uint32_t slice = 0; slice < slices; ++slice)
            copy_texture(source, slice, level, {0, 0, 0, extent.width, extent.height, extent.depth}, destination, slice, level, 0, 0, 0);
    }
}

void CommandBuffer::fill_buffer(const std::shared_ptr<Buffer>& buffer, std::uint64_t offset, std::uint64_t length,
                                std::uint8_t value) {
    ALCHEMY_BLIT_PROLOGUE("fillBuffer:range:value:");
    if (!length) return;
    retain(buffer);
    // vkCmdFillBuffer works on aligned 4-byte words; unaligned edges are
    // copied from upload memory holding the pattern.
    const auto head_end = std::min(offset + length, (offset + 3) & ~std::uint64_t{3});
    const auto tail_start = std::max(head_end, (offset + length) & ~std::uint64_t{3});
    const auto copy_edge = [&](std::uint64_t begin, std::uint64_t end) {
        if (end <= begin) return;
        const auto pattern = upload(end - begin, 4);
        std::memset(pattern.pointer, value, static_cast<std::size_t>(end - begin));
        const VkBufferCopy copy{pattern.offset, begin, end - begin};
        device->vk.vkCmdCopyBuffer(current_, pattern.buffer, buffer->buffer, 1, &copy);
    };
    copy_edge(offset, head_end);
    if (tail_start > head_end)
        device->vk.vkCmdFillBuffer(current_, buffer->buffer, head_end, tail_start - head_end, 0x01010101U * value);
    copy_edge(tail_start, offset + length);
}

void CommandBuffer::resolve_counters(const std::shared_ptr<CounterSampleBuffer>& samples, std::uint32_t first, std::uint32_t length,
                                     const std::shared_ptr<Buffer>& destination, std::uint64_t offset) {
    ALCHEMY_BLIT_PROLOGUE("resolveCounters:inRange:destinationBuffer:destinationOffset:");
    if (!samples || !destination) throw std::runtime_error("Metal resolveCounters: with a nil sample buffer or destination");
    if (first > samples->count || length > samples->count - first)
        throw std::runtime_error("Metal resolveCounters: range outside the sample buffer");
    if (offset % 8 || offset + 8ULL * length > destination->length)
        throw std::runtime_error("Metal resolveCounters: destination offset not 8-byte aligned or past the buffer");
    if (!length) return;
    retain(samples);
    retain(destination);
    // Samples no recorded command writes are MTLCounterErrorValue; the
    // others are copied once the GPU wrote them (they precede this blit in
    // submission order, and the encoder began with a full barrier).
    const auto recorded = samples->recorded(first, length);
    for (std::uint32_t begin = 0; begin < length;) {
        std::uint32_t end = begin;
        while (end < length && recorded[end] == recorded[begin]) ++end;
        const auto at = offset + 8ULL * begin;
        if (recorded[begin])
            device->vk.vkCmdCopyQueryPoolResults(current_, samples->pool, first + begin, end - begin, destination->buffer, at, 8,
                                                 VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
        else
            device->vk.vkCmdFillBuffer(current_, destination->buffer, at, 8ULL * (end - begin), 0xffffffffU);
        begin = end;
    }
}

void CommandBuffer::generate_mipmaps(const std::shared_ptr<Texture>& texture) {
    ALCHEMY_BLIT_PROLOGUE("generateMipmapsForTexture:");
    prepare_texture(texture);
    if (texture->is_buffer()) throw std::runtime_error("Metal cannot generate mipmaps of a texture buffer");
    const bool linear = (device->format_features(texture->format) & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0;
    const bool volume = texture->descriptor.type == TextureType::type3d;
    for (std::uint32_t level = 1; level < texture->descriptor.mipmap_levels; ++level) {
        const auto source = texture->level_extent(level - 1);
        const auto destination = texture->level_extent(level);
        VkImageBlit blit{};
        blit.srcSubresource = {texture->view_aspects(), texture->base_level + level - 1, texture->base_layer, texture->layer_count()};
        blit.srcOffsets[1] = {static_cast<std::int32_t>(source.width), static_cast<std::int32_t>(source.height),
                              static_cast<std::int32_t>(volume ? source.depth : 1)};
        blit.dstSubresource = {texture->view_aspects(), texture->base_level + level, texture->base_layer, texture->layer_count()};
        blit.dstOffsets[1] = {static_cast<std::int32_t>(destination.width), static_cast<std::int32_t>(destination.height),
                              static_cast<std::int32_t>(volume ? destination.depth : 1)};
        device->vk.vkCmdBlitImage(current_, texture->image, VK_IMAGE_LAYOUT_GENERAL, texture->image, VK_IMAGE_LAYOUT_GENERAL, 1,
                                  &blit, linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST);
        barrier(VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
    }
}

#undef ALCHEMY_BLIT_PROLOGUE

// ---- events, presentation, commit ------------------------------------------------------------

void CommandBuffer::encode_signal(const std::shared_ptr<Event>& event, std::uint64_t value) {
    if (encoder_ != EncoderKind::none) throw std::runtime_error("Metal encodeSignalEvent: while an encoder is active");
    if (!event) throw std::runtime_error("Metal encodeSignalEvent: with a nil event");
    // g3: what waits for the signal sees IOSurface-backed textures' pages.
    if (!surface_writes_.empty()) flush_surface_tails(recording());
    else recording();
    close_recording();
    VkSemaphoreSubmitInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    signal.semaphore = event->semaphore;
    signal.value = value;
    signal.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    batches_.back().signals.push_back(signal);
    batches_.emplace_back();
    events_.push_back(event);
}

void CommandBuffer::encode_wait(const std::shared_ptr<Event>& event, std::uint64_t value) {
    if (encoder_ != EncoderKind::none) throw std::runtime_error("Metal encodeWaitForEvent: while an encoder is active");
    if (!event) throw std::runtime_error("Metal encodeWaitForEvent: with a nil event");
    close_recording();
    if (!batches_.back().command_buffers.empty() || !batches_.back().signals.empty()) batches_.emplace_back();
    VkSemaphoreSubmitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO};
    wait.semaphore = event->semaphore;
    wait.value = value;
    wait.stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    batches_.back().waits.push_back(wait);
    events_.push_back(event);
}

void CommandBuffer::enqueue() {
    std::lock_guard lock(status_mutex_);
    if (status_ == CommandBufferStatus::not_enqueued) status_ = CommandBufferStatus::enqueued;
}

void CommandBuffer::commit() {
    if (value_) throw std::runtime_error("Metal command buffer committed twice");
    perf::add(perf::mtl_commits);
    if (encoder_ != EncoderKind::none) end_encoding();
    const auto command = recording();
    // g3: IOSurface-backed textures written since the last signal are copied
    // into their surfaces' pages (before the host barrier below). Command
    // buffers without such textures (Blender's) skip all of it.
    if (!surface_writes_.empty()) flush_surface_tails(command);
    // Everything the GPU wrote is visible to the CPU after completion
    // (shared/managed contents, synchronizeResource:).
    VkMemoryBarrier2 host{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2};
    host.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    host.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
    host.dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT;
    host.dstAccessMask = VK_ACCESS_2_HOST_READ_BIT | VK_ACCESS_2_HOST_WRITE_BIT;
    VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    dependency.memoryBarrierCount = 1;
    dependency.pMemoryBarriers = &host;
    device->vk.vkCmdPipelineBarrier2(command, &dependency);
    if (timing_) device->vk.vkCmdWriteTimestamp2(command, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, timing_, 1);
    close_recording();
    const bool surfaces = !surface_uses_.empty();
    const bool first_uses = surfaces && std::any_of(surface_uses_.begin(), surface_uses_.end(),
                                                    [](const SurfaceUse& use) { return use.batch == 0; });
    if (!head_barriers_.empty() || first_uses) {
        // External images first bound inside a render pass: transitioned
        // ahead of everything this command buffer records; g3: IOSurface-
        // backed textures used in the first batch brought up to date.
        const auto head = recording();
        const bool waited = !batches_.front().waits.empty();
        for (const auto& use : surface_uses_)
            if (use.batch == 0)
                if (auto work = use.backing->record_head(head, waited, use.writes_before)) on_complete(std::move(work));
        if (!head_barriers_.empty()) {
            VkDependencyInfo transitions{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
            transitions.imageMemoryBarrierCount = static_cast<std::uint32_t>(head_barriers_.size());
            transitions.pImageMemoryBarriers = head_barriers_.data();
            device->vk.vkCmdPipelineBarrier2(head, &transitions);
        }
        check(device->vk.vkEndCommandBuffer(head), "vkEndCommandBuffer");
        current_ = VK_NULL_HANDLE;
        auto& first = batches_.front().command_buffers;
        first.insert(first.begin(), head);
        head_barriers_.clear();
    }
    // g3: IOSurface-backed textures brought up to date with their pages at
    // the start of every later batch that uses them too, after the batch's
    // event waits (after any wait unconditionally). In batch order, after
    // batch 0's: a backing a batch brought up to date needs nothing in later
    // ones unless they waited.
    if (surfaces && batches_.size() > 1) {
        bool waited = !batches_.front().waits.empty();
        for (std::size_t batch = 1; batch < batches_.size(); ++batch) {
            waited = waited || !batches_[batch].waits.empty();
            VkCommandBuffer head{};
            for (const auto& use : surface_uses_) {
                if (use.batch != batch) continue;
                if (!head) head = recording();
                if (auto work = use.backing->record_head(head, waited, use.writes_before)) on_complete(std::move(work));
            }
            if (!head) continue;
            check(device->vk.vkEndCommandBuffer(head), "vkEndCommandBuffer");
            current_ = VK_NULL_HANDLE;
            auto& buffers = batches_[batch].command_buffers;
            buffers.insert(buffers.begin(), head);
        }
    }
    if (surfaces) surface_uses_.clear();
    {
        std::lock_guard lock(status_mutex_);
        status_ = CommandBufferStatus::committed;
    }
    std::uint64_t value{};
    submit_ns_ = host::time::monotonic_ns();
    try {
        value = device->submit(batches_);
    } catch (const std::exception& failure) {
        std::lock_guard lock(status_mutex_);
        status_ = CommandBufferStatus::error;
        error_ = failure.what();
        final_status_ = true;
        status_changed_.notify_all();
        throw;
    }
    {
        // value_ is read by wait() and status() on other threads.
        std::lock_guard lock(status_mutex_);
        value_ = value;
        status_ = CommandBufferStatus::scheduled;
    }
    // The deferred step does not own the command buffer: if the guest drops
    // it first, the destructor hands its resources to the same step.
    std::weak_ptr<CommandBuffer> weak = shared_from_this();
    device->defer([weak] { if (const auto self = weak.lock()) self->finalize(); });
}

void CommandBuffer::release_resources() {
    for (auto& work : completions_) work();
    completions_.clear();
    device->recycle_commands(std::move(commands_));
    for (const auto pool : descriptor_pools_) device->recycle_descriptor_pool(pool);
    descriptor_pools_.clear();
    auto& pool = upload_pool(*device);
    for (auto& chunk : chunks_) pool.release({chunk.buffer, chunk.memory, chunk.address, chunk.size});
    chunks_.clear();
    retained_.clear();
    events_.clear();
    for (const auto view : foreign_views_) device->vk.vkDestroyImageView(device->device, view, nullptr);
    foreign_views_.clear();
    foreign_view_cache_.clear();
    render_stages_ = {};
    compute_stage_ = {};
}

void CommandBuffer::finalize() {
    {
        std::unique_lock lock(status_mutex_);
        if (finalized_) {
            // Another thread (e.g. the completion thread) is finalizing: wait
            // until it publishes the final status, so waitUntilCompleted and
            // status never observe "scheduled" after the GPU finished.
            if (finalizer_ != std::this_thread::get_id())
                status_changed_.wait(lock, [this] { return final_status_; });
            return;
        }
        finalized_ = true;
        finalizer_ = std::this_thread::get_id();
    }
    std::string failure;
    try {
        resolve_times();
        release_resources();
    } catch (const std::exception& error) {
        failure = error.what();
    } catch (...) {   // e.g. a thread unwind: publish, then keep unwinding
        {
            std::lock_guard lock(status_mutex_);
            status_ = CommandBufferStatus::error;
            error_ = "command buffer finalization was interrupted";
            final_status_ = true;
            status_changed_.notify_all();
        }
        throw;
    }
    std::lock_guard lock(status_mutex_);
    if (!failure.empty()) {
        status_ = CommandBufferStatus::error;
        error_ = std::move(failure);
    } else if (status_ != CommandBufferStatus::error) {
        status_ = CommandBufferStatus::completed;
    }
    final_status_ = true;
    status_changed_.notify_all();
}

CommandBufferStatus CommandBuffer::status() {
    {
        std::lock_guard lock(status_mutex_);
        if (status_ != CommandBufferStatus::scheduled) return status_;
    }
    try {
        if (device->completed_value() >= value_) finalize();
    } catch (const std::exception& failure) {
        std::lock_guard lock(status_mutex_);
        status_ = CommandBufferStatus::error;
        error_ = failure.what();
    }
    std::lock_guard lock(status_mutex_);
    return status_;
}

bool CommandBuffer::wait(std::uint64_t timeout_ns) {
    {
        std::lock_guard lock(status_mutex_);
        if (status_ == CommandBufferStatus::completed || status_ == CommandBufferStatus::error) return true;
        if (!value_) return false;
    }
    try {
        if (!device->wait(value_, timeout_ns)) return false;
    } catch (const std::exception& failure) {
        std::lock_guard lock(status_mutex_);
        status_ = CommandBufferStatus::error;
        error_ = failure.what();
        return true;
    }
    finalize();
    return true;
}

} // namespace alchemy::metal
