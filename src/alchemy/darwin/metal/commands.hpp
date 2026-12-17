#pragma once

// Metal command buffers and encoders on Vulkan (owner: A5).
//
// A CommandBuffer records straight into Vulkan command buffers while the
// guest encodes. Encoders map as follows:
//   render  -> one vkCmdBeginRendering / vkCmdEndRendering instance (dynamic
//              rendering); pipeline, viewport, scissor, cull, winding, depth
//              bias, stencil reference, blend color and depth/stencil state
//              are dynamic state; vertex/fragment buffers, bytes, textures and
//              samplers are written into per-draw descriptor sets (argument
//              table of buffer device addresses at binding 0);
//   compute -> dispatches; serial encoders (the default) put a compute
//              barrier between dispatches, concurrent ones only on
//              memoryBarrier; the grid goes in push constants;
//   blit    -> transfer commands with a transfer barrier between commands.
// Every encoder starts with a full memory barrier, which gives Metal's
// default hazard tracking between encoders (and between command buffers).
// setBytes data and argument tables live in per-command-buffer upload memory
// recycled when the GPU is done. Visibility-query results are copied into the
// visibility result buffer on the GPU when the render pass ends.
// encodeSignalEvent:/encodeWaitForEvent: split the recording into batches of
// one vkQueueSubmit2 with timeline semaphore signals/waits between them.
//
// Completion: commit() submits on the device queue (Device::submit) and
// schedules finalize() for when the timeline passes the submission's value:
// finalize recycles memory, writes summed visibility results (several
// queries at one offset, shared storage) and drops retained references. It runs on whichever thread observes completion first
// (status(), wait(), Device::collect()). Guest-visible handlers are the
// Objective-C layer's business.
//
// Threading: a CommandBuffer is encoded by one thread at a time (Metal's
// rule); status(), wait() and finalize are thread-safe.

#include "alchemy/darwin/metal/device.hpp"
#include "alchemy/darwin/metal/json.hpp"
#include "alchemy/darwin/metal/pipeline.hpp"
#include "alchemy/darwin/metal/resources.hpp"

#include <algorithm>
#include <array>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace alchemy::metal {

namespace air { class ForeignPipeline; }

// MTLEvent / MTLSharedEvent: a timeline semaphore.
class Event {
public:
    static std::shared_ptr<Event> create(std::shared_ptr<Device> device, bool shared);
    ~Event();
    Event(const Event&) = delete;
    Event& operator=(const Event&) = delete;
    const std::shared_ptr<Device> device;
    VkSemaphore semaphore{};
    const bool shared;
    std::string label;
    [[nodiscard]] std::uint64_t signaled_value() const;
    // setSignaledValue: from the CPU. Vulkan timelines only increase: a value
    // at or below the current one is ignored.
    void signal(std::uint64_t value);
    // Waits for value; true when reached.
    bool wait(std::uint64_t value, std::uint64_t timeout_ns) const;
private:
    Event(std::shared_ptr<Device> owner, bool is_shared) : device(std::move(owner)), shared(is_shared) {}
};

// MTLCounterSampleBuffer of the timestamp counter set: one Vulkan timestamp
// query per sample, in GPU ticks (DeviceProfile::timestamp_period ns each).
class CounterSampleBuffer {
public:
    static constexpr std::uint64_t error_value = ~std::uint64_t{0};   // MTLCounterErrorValue
    static std::shared_ptr<CounterSampleBuffer> create(std::shared_ptr<Device> device, std::uint32_t count);
    ~CounterSampleBuffer();
    CounterSampleBuffer(const CounterSampleBuffer&) = delete;
    CounterSampleBuffer& operator=(const CounterSampleBuffer&) = delete;
    const std::shared_ptr<Device> device;
    const std::uint32_t count;
    VkQueryPool pool{};
    // -resolveCounterRange: from the CPU: each sample's value once the GPU
    // wrote it, error_value for one never written (or reset for rewriting).
    [[nodiscard]] std::vector<std::uint64_t> resolve(std::uint32_t first, std::uint32_t length) const;
    // Samples some recorded command writes (resolveCounters: copies only
    // those; drivers differ in what they copy for unavailable queries).
    void mark_recorded(std::uint32_t index);
    [[nodiscard]] std::vector<bool> recorded(std::uint32_t first, std::uint32_t length) const;
private:
    CounterSampleBuffer(std::shared_ptr<Device> owner, std::uint32_t samples)
        : device(std::move(owner)), count(samples), recorded_(samples) {}
    mutable std::mutex mutex_;
    std::vector<bool> recorded_;
};
// The samples an encoder takes at its start and end
// (MTL*PassSampleBufferAttachmentDescriptor). A render pass has no
// timestamps inside it here: its vertex and fragment start samples are taken
// when the pass begins and its end samples when it ends.
struct CounterSample { std::shared_ptr<CounterSampleBuffer> buffer; std::uint32_t index{}; };
struct EncoderSamples { std::vector<CounterSample> start, end; };

enum class CommandBufferStatus : std::uint32_t { not_enqueued = 0, enqueued = 1, committed = 2, scheduled = 3,
    completed = 4, error = 5 };

struct Attachment {
    std::shared_ptr<Texture> texture;
    std::uint32_t level{}, slice{}, depth_plane{};
    std::uint32_t load_action{};      // MTLLoadAction
    std::uint32_t store_action{};     // MTLStoreAction
    std::shared_ptr<Texture> resolve_texture;
    std::uint32_t resolve_level{}, resolve_slice{}, resolve_depth_plane{};
    // Depth: MTLMultisampleDepthResolveFilter (Sample0 = 0, Min = 1, Max = 2);
    // stencil: MTLMultisampleStencilResolveFilter (Sample0 = 0,
    // DepthResolvedSample = 1). Unused for colour attachments.
    std::uint32_t resolve_filter{};
    std::array<double, 4> clear_color{0, 0, 0, 1};
    double clear_depth{1};
    std::uint32_t clear_stencil{};
};
struct RenderPass {
    std::array<Attachment, 8> colors{};
    Attachment depth, stencil;
    std::uint32_t width{}, height{}, layers{};   // renderTargetWidth/Height/ArrayLength (used without attachments)
    std::uint32_t default_sample_count{1};
    std::shared_ptr<Buffer> visibility;
    EncoderSamples samples;
};

// MTLViewport and MTLScissorRect.
struct Viewport { double x{}, y{}, width{}, height{}, znear{}, zfar{1}; };
struct Scissor { std::uint64_t x{}, y{}, width{}, height{}; };

enum class Stage : std::uint32_t { vertex = 0, fragment = 1, kernel = 2, object = 3, mesh = 4 };
enum class EncoderKind : std::uint32_t { none, render, compute, blit, acceleration_structure };

class IndirectCommandBuffer;

class CommandBuffer : public std::enable_shared_from_this<CommandBuffer> {
public:
    static std::shared_ptr<CommandBuffer> create(std::shared_ptr<Device> device, bool retained_references = true);
    ~CommandBuffer();
    CommandBuffer(const CommandBuffer&) = delete;
    CommandBuffer& operator=(const CommandBuffer&) = delete;
    const std::shared_ptr<Device> device;
    const bool retained_references;
    std::string label;

    // ---- encoders --------------------------------------------------------------------
    [[nodiscard]] EncoderKind encoder() const noexcept { return encoder_; }
    void begin_render(const RenderPass& pass);
    void begin_compute(bool concurrent, EncoderSamples samples = {});
    void begin_blit(EncoderSamples samples = {});
    void begin_acceleration_structure(EncoderSamples samples = {});
    void end_encoding();
    void push_debug_group(const std::string& name);
    void pop_debug_group();
    void insert_debug_signpost(const std::string& name);

    // Bindings (render: vertex/fragment; compute: kernel).
    void set_buffer(Stage stage, std::uint32_t index, std::shared_ptr<Buffer> buffer, std::uint64_t offset);
    void set_buffer_offset(Stage stage, std::uint32_t index, std::uint64_t offset);
    void set_bytes(Stage stage, std::uint32_t index, std::span<const std::uint8_t> bytes);
    // The attributeStride: of the ...attributeStride:atIndex: forms, after
    // the bind itself.
    void set_attribute_stride(Stage stage, std::uint32_t index, std::uint64_t stride);
    void set_texture(Stage stage, std::uint32_t index, std::shared_ptr<Texture> texture);
    void set_sampler(Stage stage, std::uint32_t index, std::shared_ptr<Sampler> sampler);
    void set_acceleration_structure(Stage stage, std::uint32_t index, std::shared_ptr<AccelerationStructure> acceleration_structure);

    // Render state.
    void set_render_pipeline(std::shared_ptr<RenderPipeline> pipeline);
    void set_render_pipeline(std::shared_ptr<MeshRenderPipeline> pipeline);
    void set_viewports(std::span<const Viewport> viewports);
    void set_scissors(std::span<const Scissor> scissors);
    void set_cull_mode(std::uint32_t mode);           // MTLCullMode
    void set_front_facing(std::uint32_t winding);     // MTLWinding
    void set_depth_clip_mode(std::uint32_t mode);     // MTLDepthClipMode (a pipeline variant)
    void set_triangle_fill_mode(std::uint32_t mode);  // MTLTriangleFillMode (a pipeline variant)
    void set_depth_bias(float bias, float slope, float clamp);
    void set_stencil_reference(std::uint32_t front, std::uint32_t back);
    void set_blend_color(float red, float green, float blue, float alpha);
    void set_depth_stencil(std::shared_ptr<DepthStencilState> state);
    void set_visibility_mode(std::uint32_t mode, std::uint64_t offset);   // MTLVisibilityResultMode
    void draw(std::uint32_t primitive, std::uint32_t vertex_start, std::uint32_t vertex_count,
              std::uint32_t instance_count, std::uint32_t base_instance);
    void draw_indexed(std::uint32_t primitive, std::uint32_t index_count, std::uint32_t index_type,
                      const std::shared_ptr<Buffer>& index_buffer, std::uint64_t index_offset,
                      std::uint32_t instance_count, std::int32_t base_vertex, std::uint32_t base_instance);
    void draw_indirect(std::uint32_t primitive, const std::shared_ptr<Buffer>& indirect, std::uint64_t offset);
    void draw_indexed_indirect(std::uint32_t primitive, std::uint32_t index_type, const std::shared_ptr<Buffer>& index_buffer,
                               std::uint64_t index_offset, const std::shared_ptr<Buffer>& indirect, std::uint64_t offset);
    // Mesh shader draws (Metal 3, VK_EXT_mesh_shader).
    void set_object_threadgroup_memory(std::uint32_t index, std::uint32_t length);
    void draw_mesh_threadgroups(const std::array<std::uint32_t, 3>& groups,
                                const std::array<std::uint32_t, 3>& object_threads,
                                const std::array<std::uint32_t, 3>& mesh_threads);
    void draw_mesh_threads(const std::array<std::uint32_t, 3>& grid,
                           const std::array<std::uint32_t, 3>& object_threads,
                           const std::array<std::uint32_t, 3>& mesh_threads);
    void draw_mesh_threadgroups_indirect(const std::shared_ptr<Buffer>& indirect, std::uint64_t offset,
                                         const std::array<std::uint32_t, 3>& object_threads,
                                         const std::array<std::uint32_t, 3>& mesh_threads);
    // Acceleration structure commands (Metal 3, VK_KHR_acceleration_structure).
    void build_acceleration_structure(const std::shared_ptr<AccelerationStructure>& dst,
                                      const AccelerationStructureBuildDesc& desc,
                                      const std::shared_ptr<Buffer>& scratch, std::uint64_t scratch_offset,
                                      const std::shared_ptr<AccelerationStructure>& refit_src = nullptr);
    void copy_acceleration_structure(const std::shared_ptr<AccelerationStructure>& src,
                                     const std::shared_ptr<AccelerationStructure>& dst, bool compact);
    void write_compacted_size(const std::shared_ptr<AccelerationStructure>& as,
                              const std::shared_ptr<Buffer>& buffer, std::uint64_t offset, bool uint32_size = false);
    // memoryBarrierWithScope: (MTLBarrierScope bits) in render and compute encoders.
    // Tessellation (M5): setTessellationFactorBuffer:offset:instanceStride:,
    // setTessellationFactorScale:, and drawPatches / drawIndexedPatches, direct
    // or (indirect set) with MTLDrawPatchIndirectArguments.
    void set_tessellation_factor_buffer(std::shared_ptr<Buffer> buffer, std::uint64_t offset, std::uint32_t instance_stride);
    void set_tessellation_factor_scale(float scale);
    struct PatchDraw {
        std::uint32_t control_points{}, patch_start{}, patch_count{}, instance_count{1}, base_instance{};
        std::shared_ptr<Buffer> patch_indices;
        std::uint64_t patch_index_offset{};
        bool indexed{};
        std::shared_ptr<Buffer> control_point_indices;
        std::uint64_t control_point_index_offset{};
        std::shared_ptr<Buffer> indirect;
        std::uint64_t indirect_offset{};
    };
    void draw_patches(const PatchDraw& draw);
    // executeCommandsInBuffer:withRange: (render or compute encoder): replays
    // CPU-encoded commands as they are now, or runs GPU-encoded commands via
    // VK_EXT_device_generated_commands (with direct vkCmd*Indirect fallback
    // when inheritPipelineState && inheritBuffers and DGC is absent), then
    // restores the encoder state they changed.
    void execute_commands(const IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t count);
    // executeCommandsInBuffer:indirectBuffer:indirectBufferOffset: reads the
    // {uint32 location, uint32 length} execution range (GPU-side via DGC
    // sequenceCountAddress when location == 0 on a GPU-encoded ICB, else on CPU).
    void execute_commands_indirect(const IndirectCommandBuffer& commands, const std::shared_ptr<Buffer>& range_buffer,
                                   std::uint64_t range_offset);
    // Blit-encoder indirect command buffer maintenance (GPU-ordered for GPU-backed ICBs).
    void reset_commands(IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t count);
    void copy_commands(const IndirectCommandBuffer& source, std::uint32_t first, std::uint32_t count,
                       IndirectCommandBuffer& destination, std::uint32_t at);
    void memory_barrier(std::uint64_t scope);

    // Compute state.
    void set_compute_pipeline(std::shared_ptr<ComputePipeline> pipeline);
    // Pipelines the AIR translator compiled (newLibraryWithData:,
    // foreign_pipeline.hpp), bound in place of an MSL pipeline of the same
    // kind: draws and dispatches then record the translator's binding plan
    // for what is bound (commands_foreign.cpp).
    void set_render_pipeline(std::shared_ptr<air::ForeignPipeline> pipeline);
    void set_compute_pipeline(std::shared_ptr<air::ForeignPipeline> pipeline);
    void set_threadgroup_memory(std::uint32_t index, std::uint32_t length);
    void dispatch_threadgroups(const std::array<std::uint32_t, 3>& groups, const std::array<std::uint32_t, 3>& threads);
    void dispatch_threads(const std::array<std::uint32_t, 3>& grid, const std::array<std::uint32_t, 3>& threads);
    void dispatch_indirect(const std::shared_ptr<Buffer>& indirect, std::uint64_t offset,
                           const std::array<std::uint32_t, 3>& threads);

    // Blit commands.
    void copy_buffer(const std::shared_ptr<Buffer>& source, std::uint64_t source_offset,
                     const std::shared_ptr<Buffer>& destination, std::uint64_t destination_offset, std::uint64_t size);
    void copy_buffer_to_texture(const std::shared_ptr<Buffer>& source, std::uint64_t offset, std::uint64_t bytes_per_row,
        std::uint64_t bytes_per_image, const Region& size, const std::shared_ptr<Texture>& destination,
        std::uint32_t slice, std::uint32_t level, std::uint64_t options = 0);
    void copy_texture_to_buffer(const std::shared_ptr<Texture>& source, std::uint32_t slice, std::uint32_t level,
        const Region& region, const std::shared_ptr<Buffer>& destination, std::uint64_t offset,
        std::uint64_t bytes_per_row, std::uint64_t bytes_per_image, std::uint64_t options = 0);
    void copy_texture(const std::shared_ptr<Texture>& source, std::uint32_t source_slice, std::uint32_t source_level,
        const Region& region, const std::shared_ptr<Texture>& destination, std::uint32_t destination_slice,
        std::uint32_t destination_level, std::uint32_t x, std::uint32_t y, std::uint32_t z);
    void copy_texture_all(const std::shared_ptr<Texture>& source, const std::shared_ptr<Texture>& destination);
    void fill_buffer(const std::shared_ptr<Buffer>& buffer, std::uint64_t offset, std::uint64_t length, std::uint8_t value);
    void generate_mipmaps(const std::shared_ptr<Texture>& texture);
    // resolveCounters:inRange:destinationBuffer:destinationOffset: (8 bytes
    // per sample; error_value for samples not written when it runs).
    void resolve_counters(const std::shared_ptr<CounterSampleBuffer>& samples, std::uint32_t first, std::uint32_t length,
                          const std::shared_ptr<Buffer>& destination, std::uint64_t offset);

    // ---- events -----------------------------------------------------------------------------
    // (Drawables are presented by message after commit: interop.hpp.)
    void encode_signal(const std::shared_ptr<Event>& event, std::uint64_t value);
    void encode_wait(const std::shared_ptr<Event>& event, std::uint64_t value);

    // setColorStoreAction:atIndex: / setDepthStoreAction: / setStencilStoreAction:
    // on an open render encoder (attachment 0-7 colour, 8 depth, 9 stencil).
    // The pass stored everything it was not told otherwise (MTLStoreActionUnknown
    // stores); a resolve asked for now runs when the pass ends, with the
    // modes a resolve given at creation uses.
    void set_store_action(std::uint32_t attachment, std::uint32_t action);

    // sampleCountersInBuffer:atSampleIndex:withBarrier: on any encoder: a
    // timestamp at that point (draw, dispatch and blit boundaries). Inside a
    // render pass the pass is suspended around it (a query reset cannot sit
    // in a dynamic-rendering instance) and resumes with its contents loaded.
    void sample_counter(const std::shared_ptr<CounterSampleBuffer>& buffer, std::uint32_t index, bool with_barrier);

    // ---- lifecycle ----------------------------------------------------------------------
    void enqueue();
    // Ends an open encoder (Metal requires endEncoding; committing with one
    // open is a guest error Metal asserts on, here it is closed) and submits.
    // Throws VulkanError on submission failure (status error).
    void commit();
    [[nodiscard]] CommandBufferStatus status();
    [[nodiscard]] const std::string& error() const noexcept { return error_; }
    // waitUntilCompleted: true once completed (or failed); `timeout_ns`
    // bounds one wait (callers loop to poll for process stops).
    bool wait(std::uint64_t timeout_ns);
    [[nodiscard]] std::uint64_t timeline_value() const noexcept { return value_; }
    // kernelStartTime / kernelEndTime / GPUStartTime / GPUEndTime, seconds on
    // mach_absolute_time's clock (host::time::monotonic_ns), all 0 until the
    // command buffer completed. The kernel times are the host's: when commit
    // submitted it and when its completion was observed. The GPU times are
    // two timestamp queries (the start of its first recording, the end of
    // its last) mapped to the host clock through the calibrated device clock;
    // without VK_KHR/EXT_calibrated_timestamps the end is the observed
    // completion and the start that minus the measured GPU duration. Command
    // buffers record the queries only once the process asked for GPU times
    // (want_gpu_times); before that, and without timestamp support, the GPU
    // times are the kernel times.
    struct Times { double kernel_start{}, kernel_end{}, gpu_start{}, gpu_end{}; };
    [[nodiscard]] Times times();
    static void want_gpu_times() noexcept;
    // Runs host work once the GPU finished (before guest handlers).
    void on_complete(std::function<void()> work);
    // Retains an object until completion (retainedReferences).
    void retain(std::shared_ptr<void> object);

private:
    struct Binding {
        std::shared_ptr<Buffer> buffer;
        VkDeviceAddress address{};    // buffer address + offset (or upload address for bytes)
        std::uint64_t offset{};
        std::uint32_t bytes_length{}; // setBytes: the data's length (at vk_buffer + vk_offset)
        VkBuffer vk_buffer{};         // for vertex input
        VkDeviceSize vk_offset{};
        // ...attributeStride: binds (MTLAttributeStrideStatic, NSUIntegerMax,
        // when not given): the stride of a MTLBufferLayoutStrideDynamic layout.
        std::uint64_t attribute_stride{~std::uint64_t{0}};
    };
    struct StageState {
        std::array<Binding, 31> buffers{};
        std::vector<std::shared_ptr<Texture>> textures = std::vector<std::shared_ptr<Texture>>(128);
        std::array<std::shared_ptr<Sampler>, 16> samplers{};
        std::array<std::shared_ptr<AccelerationStructure>, 31> acceleration_structures{};
        bool dirty{true};
        VkDescriptorSet set{};
    };
    struct Upload { VkBuffer buffer{}; VkDeviceAddress address{}; VkDeviceSize offset{}; std::uint8_t* pointer{}; };

    explicit CommandBuffer(std::shared_ptr<Device> owner, bool retained);
    VkCommandBuffer recording();
    void close_recording();
    void barrier(VkPipelineStageFlags2 source, VkAccessFlags2 source_access, VkPipelineStageFlags2 destination,
                 VkAccessFlags2 destination_access);
    void full_barrier();
    // External images (drawables, interop.hpp) are moved to GENERAL at their
    // first use in this command buffer: inline before blit/compute commands
    // and render passes (prepare_texture), or at the start of the command
    // buffer for a texture bound inside a render pass (prepare_in_pass), where
    // Vulkan allows no layout transition.
    // `write`: the use may write the texture (g3: IOSurface-backed textures
    // copy back into the surface only after such uses, note_surface).
    void prepare_texture(const std::shared_ptr<Texture>& texture, bool write = true);
    void prepare_in_pass(const std::shared_ptr<Texture>& texture, bool write = true);
    // g3: IOSurface-backed textures (resources.hpp, SurfaceBacking): the
    // batches that use each (commit() records their heads there) and those
    // written since the last tail (flush_surface_tails, before an event
    // signal and at commit).
    void note_surface(const Texture& texture, bool write);
    void flush_surface_tails(VkCommandBuffer command);
    struct SurfaceUse { std::shared_ptr<SurfaceBacking> backing; std::size_t batch{}; std::uint64_t writes_before{}; };
    std::vector<SurfaceUse> surface_uses_;
    std::vector<std::shared_ptr<SurfaceBacking>> surface_writes_;
    // Claims the external image for this command buffer: true the first time
    // (the caller transitions it from `layout`), false once it is GENERAL here.
    bool claim_external(const Texture& texture, VkImageLayout& layout);
    Upload upload(VkDeviceSize size, VkDeviceSize alignment);
    VkDescriptorSet allocate_set(VkDescriptorSetLayout layout);
    VkDescriptorSet write_set(StageState& state, const StageLayout& layout, const msl::Reflection* reflection);
    void flush_render(std::uint32_t primitive);
    void flush_mesh_render(const std::array<std::uint32_t, 3>& object_threads,
                           const std::array<std::uint32_t, 3>& mesh_threads,
                           const std::array<std::uint32_t, 3>& grid = {0, 0, 0},
                           std::uint32_t non_uniform_mask = 0);
    // Translated pipelines (commands_foreign.cpp): the BindState of what is
    // bound, the plan's descriptor sets and push constants, and the draw or
    // dispatch the translator's commands describe.
    [[nodiscard]] json::Value foreign_state(bool render);
    void foreign_bind(air::ForeignPipeline& pipeline, const json::Value& plan, const json::Value& state,
                      const json::Value& ranges, VkPipelineBindPoint point);
    void foreign_push(air::ForeignPipeline& pipeline, const json::Value& writes);
    // `indirect`: the arguments buffer of an indirect draw/dispatch (token 2
    // in the translator's call; the index buffer is token 1).
    void foreign_draw(std::uint32_t primitive, const json::Value& draw, const std::shared_ptr<Buffer>& index_buffer,
                      const std::shared_ptr<Buffer>& indirect = nullptr);
    void foreign_dispatch(const json::Value& dispatch, const std::shared_ptr<Buffer>& indirect = nullptr);
    VkImageView foreign_view(const std::shared_ptr<Texture>& texture, const json::Value& view);
    // Restores the dynamic state a translated pipeline does not keep (the
    // *_WITH_COUNT viewports and scissors, depth bias and bounds enables)
    // before the next MSL pipeline's draw.
    void restore_native_state();
    void flush_compute(const std::array<std::uint32_t, 3>& threads, const std::array<std::uint32_t, 3>& grid, bool non_uniform);
    void execute_gpu_commands(const IndirectCommandBuffer& commands, std::uint32_t first, std::uint32_t max_count,
                              const std::shared_ptr<Buffer>& count_buffer, std::uint64_t count_offset);
    void end_render();
    void require(EncoderKind kind, const char* operation) const;
    // Resets and writes the samples' queries (outside a rendering instance).
    void write_samples(const std::vector<CounterSample>& samples, VkPipelineStageFlags2 stage);
    std::vector<CounterSample> end_samples_;   // of the open encoder
    void finalize();
    void release_resources();
    StageState& stage_state(Stage stage);

    EncoderKind encoder_{EncoderKind::none};
    CommandContext commands_;
    VkCommandBuffer current_{};
    std::vector<Device::Batch> batches_;
    std::vector<VkDescriptorPool> descriptor_pools_;
    struct Chunk { VkBuffer buffer{}; Allocation memory; VkDeviceAddress address{}; VkDeviceSize size{}; };
    std::vector<Chunk> chunks_;   // upload memory, the last one is current
    VkDeviceSize chunk_offset_{};
    std::vector<std::shared_ptr<void>> retained_;
    std::vector<std::function<void()>> completions_;
    std::vector<std::shared_ptr<Event>> events_;
    std::vector<VkImage> external_images_;              // external images already GENERAL in this command buffer
    std::vector<VkImageMemoryBarrier2> head_barriers_;  // recorded ahead of everything at commit

    // Render encoder state.
    RenderPass pass_;
    std::array<bool, 10> late_resolves_{};
    // Ends the open dynamic-rendering instance / begins it again with every
    // attachment loaded and stored (memoryBarrier, counter samples).
    void suspend_render();
    void resume_render();   // set_store_action asked these attachments for a resolve
    // The resolve fields of `info` for `attachment` of `pass` (multisample
    // resolve modes; explicit stops where Vulkan cannot express Metal's).
    void set_resolve(VkRenderingAttachmentInfo& info, const RenderPass& pass, const Attachment& attachment, bool color,
                     bool stencil);
    VkRenderingInfo rendering_{};
    std::vector<VkRenderingAttachmentInfo> color_infos_;
    // Vulkan's *_WITH_COUNT viewport and scissor counts must agree; Metal
    // lets them differ (missing scissors cover the render target).
    std::uint32_t viewport_count_{1};
    std::vector<VkRect2D> scissors_;
    std::vector<VkViewport> viewports_;   // as last set (a translated pipeline sets the first without a count)
    bool depth_bias_enabled_{};
    bool native_state_lost_{};            // a translated pipeline was bound since the native state was set
    std::uint32_t raster_variant_{};      // raster_variant bits of the encoder's depth clip and fill modes
    void emit_scissors();
    VkRenderingAttachmentInfo depth_info_{}, stencil_info_{};
    VkExtent2D extent_{};
    std::uint32_t pass_layers_{1};
    std::shared_ptr<RenderPipeline> render_pipeline_;
    std::shared_ptr<MeshRenderPipeline> mesh_pipeline_;
    std::shared_ptr<air::ForeignPipeline> foreign_render_, foreign_compute_;
    std::vector<VkImageView> foreign_views_;   // destroyed with the command buffer's resources
    std::map<std::string, VkImageView> foreign_view_cache_;
    VkPipeline bound_pipeline_{};
    VkPipelineLayout bound_layout_{};
    std::shared_ptr<DepthStencilState> depth_stencil_;
    std::array<StageState, 4> render_stages_{};   // [0] vertex, [1] fragment, [2] mesh, [3] object
    std::vector<std::uint32_t> object_threadgroup_memory_;
    std::uint32_t bound_topology_{UINT32_MAX};
    std::array<VkBuffer, 31> bound_vertex_buffers_{};
    std::shared_ptr<Buffer> tessellation_factors_;
    std::uint64_t tessellation_factor_offset_{};
    std::uint32_t tessellation_instance_stride_{};
    float tessellation_factor_scale_{1};
    std::array<VkDeviceSize, 31> bound_vertex_offsets_{};
    // Visibility results.
    VkQueryPool queries_{};
    std::uint32_t query_count_{}, query_capacity_{};
    bool query_active_{};
    std::vector<std::uint64_t> query_offsets_;
    // ALCHEMY_METAL_TRACE_INDIRECT=1: the arguments of each indirect draw of
    // the pass are copied out after it and printed on completion.
    struct IndirectTrace { VkBuffer buffer{}; VkDeviceSize offset{}, size{}; std::string pipeline; };
    std::vector<IndirectTrace> indirect_traces_;

    // Compute encoder state.
    bool concurrent_{};
    bool dispatched_{};
    std::shared_ptr<ComputePipeline> compute_pipeline_;
    StageState compute_stage_;
    std::vector<std::uint32_t> threadgroup_memory_;
    bool blit_started_{};

    std::mutex status_mutex_;
    std::condition_variable status_changed_;
    CommandBufferStatus status_{CommandBufferStatus::not_enqueued};
    std::string error_;
    std::uint64_t value_{};
    bool finalized_{};
    bool final_status_{};                 // finalize() finished: status_ is completed or error
    std::thread::id finalizer_;           // the thread running finalize()
    // times(): the two timestamp queries (when recorded), the host times of
    // submission and observed completion, and the result (final_status_).
    VkQueryPool timing_{};
    std::uint64_t submit_ns_{}, complete_ns_{};
    Times times_{};
    void resolve_times();
};

// ---- indirect command buffers (M6) ----------------------------------------------------
// MTLIndirectCommandBuffer contents: commands encoded on the CPU
// (MTLIndirectRenderCommand / MTLIndirectComputeCommand). An encoder replays
// them when it executes the buffer, so they are read at encoding time, not
// when the GPU runs the command buffer. GPU encoding (kernels writing
// commands) is not translated.
struct IndirectBinding {
    std::shared_ptr<Buffer> buffer;
    std::uint64_t offset{};
    std::uint64_t stride{~std::uint64_t{0}};   // ...attributeStride: binds
};
struct IndirectRenderCommand {
    enum class Kind : std::uint32_t { none, draw, draw_indexed, draw_patches, draw_indexed_patches,
                                      draw_mesh_threadgroups, draw_mesh_threads };
    Kind kind{Kind::none};
    std::shared_ptr<RenderPipeline> pipeline;   // not inherited
    std::shared_ptr<MeshRenderPipeline> mesh_pipeline;   // not inherited
    std::shared_ptr<air::ForeignPipeline> foreign;   // precompiled metallib pipeline, not inherited
    std::array<IndirectBinding, 31> vertex{}, fragment{}, object{}, mesh{};   // not inherited
    std::array<std::uint32_t, 31> object_threadgroup_memory{};
    std::array<std::uint32_t, 3> mesh_grid{}, object_threads{}, mesh_threads{};
    std::uint32_t primitive{}, vertex_start{}, count{}, instance_count{}, base_instance{};   // count: vertices or indices
    std::uint32_t index_type{};
    std::shared_ptr<Buffer> index_buffer;
    std::uint64_t index_offset{};
    std::int32_t base_vertex{};
    CommandBuffer::PatchDraw patches;
    std::shared_ptr<Buffer> factors;
    std::uint64_t factor_offset{};
    std::uint32_t factor_stride{};
};
struct IndirectComputeCommand {
    enum class Kind : std::uint32_t { none, threadgroups, threads };
    Kind kind{Kind::none};
    std::shared_ptr<ComputePipeline> pipeline;   // not inherited
    std::shared_ptr<air::ForeignPipeline> foreign;   // precompiled metallib pipeline, not inherited
    std::array<IndirectBinding, 31> buffers{};   // not inherited
    std::array<std::uint32_t, 31> threadgroup_memory{};
    std::array<std::uint32_t, 3> grid{}, threads{};
    bool barrier{};
};
// GPU-encoded indirect command slots (mirrors runtime/msl/__msl/command_buffer.h).
struct alignas(16) GpuIndirectVertexBinding {
    std::uint64_t address{};
    std::uint32_t size{};
    std::uint32_t stride{};
};
struct alignas(16) GpuIndirectRenderCommand {
    static constexpr std::uint32_t max_vertex_buffers = 8;
    std::uint32_t kind{};              // 0=none, 1=draw, 2=draw_indexed, 3=draw_mesh_threadgroups, 4=draw_mesh_threads
    std::uint32_t primitive{};         // MTLPrimitiveType
    std::uint32_t pipeline_index{};
    std::uint32_t flags{};             // bit 2 = barrier
    std::uint32_t draw[5]{};           // offset 16: VkDrawIndirectCommand / VkDrawIndexedIndirectCommand
    std::uint32_t _pad0[3]{};
    std::uint64_t index_address{};     // offset 48: VkBindIndexBufferIndirectCommandEXT
    std::uint32_t index_size{};
    std::uint32_t index_type{};        // VK_INDEX_TYPE_UINT16=0, VK_INDEX_TYPE_UINT32=1
    std::uint32_t mesh_groups[3]{};    // offset 64: VkDrawMeshTasksIndirectCommandEXT
    std::uint32_t _pad1{};
    GpuIndirectVertexBinding vertex[max_vertex_buffers]{};   // offset 80: VkBindVertexBufferIndirectCommandEXT[0..7]
    std::uint64_t pipeline_id{};       // offset 208
    std::uint32_t object_threads[3]{}; // offset 216
    std::uint32_t mesh_threads[3]{};   // offset 228
    std::uint32_t vertex_mask{};       // offset 240
    std::uint32_t _reserved[3]{};
};
struct alignas(16) GpuIndirectComputeCommand {
    std::uint32_t kind{};              // 0=none, 1=threadgroups, 2=threads
    std::uint32_t flags{};             // bit 0 = barrier
    std::uint32_t pipeline_index{};
    std::uint32_t _pad0{};
    std::uint32_t dispatch[3]{};       // offset 16: VkDispatchIndirectCommand
    std::uint32_t _pad1{};
    std::uint32_t grid[3]{};           // offset 32: KernelPushConstants::threads_per_grid[3]
    std::uint32_t non_uniform{};       // offset 44: KernelPushConstants::non_uniform
    std::uint32_t threads[3]{};        // offset 48: threads_per_threadgroup
    std::uint32_t _pad2{};
};
static_assert(sizeof(GpuIndirectVertexBinding) == 16);
static_assert(sizeof(GpuIndirectRenderCommand) == 256);
static_assert(sizeof(GpuIndirectComputeCommand) == 64);

class IndirectCommandBuffer {
public:
    struct DgcState;
    // MTLIndirectCommandType bits (1..8 draw/patch, 128/256 drawMeshThreadgroups/Threads, 32/64 compute).
    static constexpr std::uint32_t render_types = 1 | 2 | 4 | 8 | 128 | 256, compute_types = 32 | 64;
    IndirectCommandBuffer(std::uint32_t types, std::uint32_t count, bool inherit_pipeline, bool inherit_buffers,
                          ResourceOptions options = {});
    ~IndirectCommandBuffer();
    IndirectCommandBuffer(const IndirectCommandBuffer&) = delete;
    IndirectCommandBuffer& operator=(const IndirectCommandBuffer&) = delete;
    const std::uint32_t command_types;
    const bool inherit_pipeline, inherit_buffers;
    const ResourceOptions resource_options;
    mutable std::mutex mutex;
    std::vector<IndirectRenderCommand> render;
    std::vector<IndirectComputeCommand> compute;
    // Lazily created zero-initialized GPU backing buffer for MSL command_buffer encoding.
    std::shared_ptr<Buffer> gpu_buffer;
    bool gpu_encoded{};
    std::array<std::uint32_t, 3> compute_threads_hint{0, 0, 0};
    mutable std::unique_ptr<DgcState> dgc;
    [[nodiscard]] bool is_render() const noexcept { return (command_types & render_types) != 0; }
    [[nodiscard]] std::uint32_t slot_stride() const noexcept {
        return static_cast<std::uint32_t>(is_render() ? sizeof(GpuIndirectRenderCommand) : sizeof(GpuIndirectComputeCommand));
    }
    [[nodiscard]] std::uint32_t size() const noexcept {
        return static_cast<std::uint32_t>(std::max(render.size(), compute.size()));
    }
    // Allocates (and zero-initializes) `gpu_buffer` if absent and returns it.
    [[nodiscard]] std::shared_ptr<Buffer> ensure_gpu_buffer(const std::shared_ptr<Device>& device);
    // Allocates `gpu_buffer`, marks the ICB as GPU-encoded, and returns its device address.
    [[nodiscard]] std::uint64_t gpu_resource_id(const std::shared_ptr<Device>& device);
    // resetWithRange: (CPU-side; blit encoder uses CommandBuffer::reset_commands).
    void reset(std::uint32_t first, std::uint32_t count);
    // CPU-side copy (blit encoder uses CommandBuffer::copy_commands).
    void copy_to(IndirectCommandBuffer& destination, std::uint32_t first, std::uint32_t count, std::uint32_t at) const;
};

} // namespace alchemy::metal
