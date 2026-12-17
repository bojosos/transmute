// Alchemy metal_stdlib: GPU-encoded indirect command buffers (<metal_command_buffer>,
// MSL 2.0+ / Metal 3). Project-authored (MIT); no Apple header is used or reproduced.
//
// Each MTLIndirectCommandBuffer exposes a GPU buffer whose device address is
// stored in command_buffer::__ptr (matching MTLResourceID, 8 bytes). The slot
// layouts below mirror alchemy::metal::GpuIndirectRenderCommand (256 bytes) and
// GpuIndirectComputeCommand (64 bytes) so Vulkan VK_EXT_device_generated_commands
// (and direct vkCmdDrawIndirect / vkCmdDispatchIndirect fallback) reads the
// sub-structs straight out of GPU memory with zero CPU translation.
#pragma once

namespace metal {

enum class primitive_type : uint {
    point = 0,
    line = 1,
    line_strip = 2,
    triangle = 3,
    triangle_strip = 4,
};

enum class index_type : uint {
    uint16 = 0,
    uint32 = 1,
};

// Matches VkBindVertexBufferIndirectCommandEXT (16 bytes).
struct alignas(16) __msl_gpu_vertex_binding {
    ulong address;
    uint size;
    uint stride;
};

// Matches alchemy::metal::GpuIndirectRenderCommand (256 bytes).
struct alignas(16) __msl_gpu_render_command {
    uint kind;              // 0=none, 1=draw, 2=draw_indexed, 3=draw_mesh_threadgroups, 4=draw_mesh_threads
    uint primitive;         // MTLPrimitiveType
    uint pipeline_index;    // execution-set slot (when inheritPipelineState == NO)
    uint flags;             // bit 2 = barrier
    uint draw[5];           // offset 16: VkDrawIndirectCommand ([0..3]) / VkDrawIndexedIndirectCommand ([0..4])
    uint _pad0[3];
    ulong index_address;    // offset 48: VkBindIndexBufferIndirectCommandEXT
    uint index_size;
    uint index_type;        // VK_INDEX_TYPE_UINT16=0, VK_INDEX_TYPE_UINT32=1
    uint mesh_groups[3];    // offset 64: VkDrawMeshTasksIndirectCommandEXT
    uint _pad1;
    __msl_gpu_vertex_binding vertex[8];   // offset 80: VkBindVertexBufferIndirectCommandEXT[0..7]
    ulong pipeline_id;      // offset 208
    uint object_threads[3]; // offset 216
    uint mesh_threads[3];   // offset 228
    uint vertex_mask;       // offset 240: bit i set when vertex[i] was bound
    uint _reserved[3];
};

// Matches alchemy::metal::GpuIndirectComputeCommand (64 bytes).
struct alignas(16) __msl_gpu_compute_command {
    uint kind;              // 0=none, 1=threadgroups, 2=threads
    uint flags;             // bit 0 = barrier
    uint pipeline_index;
    uint _pad0;
    uint dispatch[3];       // offset 16: VkDispatchIndirectCommand
    uint _pad1;
    uint grid[3];           // offset 32: KernelPushConstants::threads_per_grid[3]
    uint non_uniform;       // offset 44: KernelPushConstants::non_uniform
    uint threads[3];        // offset 48: threads_per_threadgroup
    uint _pad2;
};

static_assert(sizeof(__msl_gpu_vertex_binding) == 16, "gpu vertex binding size");
static_assert(sizeof(__msl_gpu_render_command) == 256, "gpu render command size");
static_assert(sizeof(__msl_gpu_compute_command) == 64, "gpu compute command size");
static_assert(__builtin_offsetof(__msl_gpu_render_command, draw) == 16, "draw offset");
static_assert(__builtin_offsetof(__msl_gpu_render_command, index_address) == 48, "index offset");
static_assert(__builtin_offsetof(__msl_gpu_render_command, mesh_groups) == 64, "mesh offset");
static_assert(__builtin_offsetof(__msl_gpu_render_command, vertex) == 80, "vertex offset");
static_assert(__builtin_offsetof(__msl_gpu_compute_command, dispatch) == 16, "dispatch offset");
static_assert(__builtin_offsetof(__msl_gpu_compute_command, grid) == 32, "grid offset");
static_assert(__builtin_offsetof(__msl_gpu_compute_command, threads) == 48, "threads offset");

struct alignas(8) command_buffer {
    ulong __ptr;
};

struct render_command {
    __global __msl_gpu_render_command* __slot;

    render_command(command_buffer cb, uint index)
        : __slot(((__global __msl_gpu_render_command*)(uintptr_t)cb.__ptr) + index) {}

    void reset() const {
        __global uint* words = (__global uint*)__slot;
        for (uint i = 0u; i < 64u; ++i) words[i] = 0u;
    }

    void set_barrier() const { __slot->flags |= 4u; }
    void clear_barrier() const { __slot->flags &= ~4u; }

    template<typename T>
    void set_vertex_buffer(const __global T* buffer, uint index) const {
        if (index < 8u) {
            const ulong addr = (ulong)(uintptr_t)buffer;
            __slot->vertex[index].address = addr;
            __slot->vertex[index].size = addr ? 0xffffffffu : 0u;
            __slot->vertex[index].stride = 0u;
            __slot->vertex_mask |= (1u << index);
        }
    }

    void draw_primitives(primitive_type type, uint vertex_start, uint vertex_count,
                         uint instance_count = 1u, uint base_instance = 0u) const {
        __slot->kind = 1u;
        __slot->primitive = static_cast<uint>(type);
        __slot->draw[0] = vertex_count;
        __slot->draw[1] = instance_count;
        __slot->draw[2] = vertex_start;
        __slot->draw[3] = base_instance;
        __slot->draw[4] = 0u;
    }

    template<typename T>
    void draw_indexed_primitives(primitive_type type, uint index_count, const __global T* index_buffer,
                                 uint instance_count = 1u, int base_vertex = 0, uint base_instance = 0u) const {
        const ulong addr = (ulong)(uintptr_t)index_buffer;
        __slot->kind = 2u;
        __slot->primitive = static_cast<uint>(type);
        __slot->draw[0] = index_count;
        __slot->draw[1] = instance_count;
        __slot->draw[2] = 0u;
        __slot->draw[3] = static_cast<uint>(base_vertex);
        __slot->draw[4] = base_instance;
        __slot->index_address = addr;
        __slot->index_size = addr ? (index_count * static_cast<uint>(sizeof(T))) : 0u;
        __slot->index_type = sizeof(T) == 2 ? 0u : 1u;
    }

    void draw_mesh_threadgroups(uint3 threadgroups_per_grid, uint3 threads_per_object_threadgroup,
                                uint3 threads_per_mesh_threadgroup) const {
        __slot->kind = 3u;
        __slot->mesh_groups[0] = threadgroups_per_grid.x;
        __slot->mesh_groups[1] = threadgroups_per_grid.y;
        __slot->mesh_groups[2] = threadgroups_per_grid.z;
        __slot->object_threads[0] = threads_per_object_threadgroup.x;
        __slot->object_threads[1] = threads_per_object_threadgroup.y;
        __slot->object_threads[2] = threads_per_object_threadgroup.z;
        __slot->mesh_threads[0] = threads_per_mesh_threadgroup.x;
        __slot->mesh_threads[1] = threads_per_mesh_threadgroup.y;
        __slot->mesh_threads[2] = threads_per_mesh_threadgroup.z;
    }

    void draw_mesh_threads(uint3 threads_per_grid, uint3 threads_per_object_threadgroup,
                           uint3 threads_per_mesh_threadgroup) const {
        const bool has_obj = threads_per_object_threadgroup.x > 0u && threads_per_object_threadgroup.y > 0u &&
                             threads_per_object_threadgroup.z > 0u;
        const uint3 per = has_obj ? threads_per_object_threadgroup : threads_per_mesh_threadgroup;
        const uint px = per.x > 0u ? per.x : 1u;
        const uint py = per.y > 0u ? per.y : 1u;
        const uint pz = per.z > 0u ? per.z : 1u;
        __slot->kind = 4u;
        __slot->mesh_groups[0] = (threads_per_grid.x + px - 1u) / px;
        __slot->mesh_groups[1] = (threads_per_grid.y + py - 1u) / py;
        __slot->mesh_groups[2] = (threads_per_grid.z + pz - 1u) / pz;
        __slot->object_threads[0] = threads_per_object_threadgroup.x;
        __slot->object_threads[1] = threads_per_object_threadgroup.y;
        __slot->object_threads[2] = threads_per_object_threadgroup.z;
        __slot->mesh_threads[0] = threads_per_mesh_threadgroup.x;
        __slot->mesh_threads[1] = threads_per_mesh_threadgroup.y;
        __slot->mesh_threads[2] = threads_per_mesh_threadgroup.z;
    }

    void copy_from(render_command source) const {
        const __global uint* src = (const __global uint*)source.__slot;
        __global uint* dst = (__global uint*)__slot;
        for (uint i = 0u; i < 64u; ++i) dst[i] = src[i];
    }
};

struct compute_command {
    __global __msl_gpu_compute_command* __slot;

    compute_command(command_buffer cb, uint index)
        : __slot(((__global __msl_gpu_compute_command*)(uintptr_t)cb.__ptr) + index) {}

    void reset() const {
        __global uint* words = (__global uint*)__slot;
        for (uint i = 0u; i < 16u; ++i) words[i] = 0u;
    }

    void set_barrier() const { __slot->flags |= 1u; }
    void clear_barrier() const { __slot->flags &= ~1u; }

    void concurrent_dispatch_threadgroups(uint3 threadgroups_per_grid, uint3 threads_per_threadgroup) const {
        __slot->kind = 1u;
        __slot->dispatch[0] = threadgroups_per_grid.x;
        __slot->dispatch[1] = threadgroups_per_grid.y;
        __slot->dispatch[2] = threadgroups_per_grid.z;
        __slot->grid[0] = threadgroups_per_grid.x * threads_per_threadgroup.x;
        __slot->grid[1] = threadgroups_per_grid.y * threads_per_threadgroup.y;
        __slot->grid[2] = threadgroups_per_grid.z * threads_per_threadgroup.z;
        __slot->non_uniform = 0u;
        __slot->threads[0] = threads_per_threadgroup.x;
        __slot->threads[1] = threads_per_threadgroup.y;
        __slot->threads[2] = threads_per_threadgroup.z;
    }

    void concurrent_dispatch_threads(uint3 threads_per_grid, uint3 threads_per_threadgroup) const {
        const uint tx = threads_per_threadgroup.x > 0u ? threads_per_threadgroup.x : 1u;
        const uint ty = threads_per_threadgroup.y > 0u ? threads_per_threadgroup.y : 1u;
        const uint tz = threads_per_threadgroup.z > 0u ? threads_per_threadgroup.z : 1u;
        const uint gx = (threads_per_grid.x + tx - 1u) / tx;
        const uint gy = (threads_per_grid.y + ty - 1u) / ty;
        const uint gz = (threads_per_grid.z + tz - 1u) / tz;
        __slot->kind = 2u;
        __slot->dispatch[0] = gx;
        __slot->dispatch[1] = gy;
        __slot->dispatch[2] = gz;
        __slot->grid[0] = threads_per_grid.x;
        __slot->grid[1] = threads_per_grid.y;
        __slot->grid[2] = threads_per_grid.z;
        __slot->non_uniform = (gx * tx != threads_per_grid.x || gy * ty != threads_per_grid.y ||
                               gz * tz != threads_per_grid.z) ? 1u : 0u;
        __slot->threads[0] = threads_per_threadgroup.x;
        __slot->threads[1] = threads_per_threadgroup.y;
        __slot->threads[2] = threads_per_threadgroup.z;
    }

    void copy_from(compute_command source) const {
        const __global uint* src = (const __global uint*)source.__slot;
        __global uint* dst = (__global uint*)__slot;
        for (uint i = 0u; i < 16u; ++i) dst[i] = src[i];
    }
};

} // namespace metal
