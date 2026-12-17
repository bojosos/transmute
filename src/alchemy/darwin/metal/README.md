# Metal

**Covers:** Metal on Vulkan: devices, resources, pipelines, command buffers
and the CAMetalLayer bridge (`metal.cpp`, `device.cpp`, `resources.cpp`,
`pipeline.cpp`, `commands.cpp`, `quartzcore_link.cpp`), IOSurface-backed
textures (`surface_textures.cpp`: the texture's image and the surface's
pages are copied at command-buffer boundaries and event signals, straight
into the pages with `VK_EXT_external_memory_host`, else staged at commit
and completion; GPU writes synchronize
with IOSurfaceLock and the compositor in every process), cross-process
MTLSharedEvent handles (`shared_events.cpp`: a named-section value per
event, mirrored to and from each process's timeline semaphore within about
1 ms; MTLSharedEventHandle is NSSecureCoding), MetalKit
(`metalkit.cpp`) and Metal device discovery (`metal_display.cpp`).
`residency.cpp`: MTLResidencySet is real bookkeeping (Vulkan keeps every
allocation resident, so what a set asks for always holds); MTLIO
(`MTLIOFileHandle`, `MTLIOCommandQueue`, `MTLIOCommandBuffer`) executes
uncompressed host file reads asynchronously on a bounded worker pool into
buffers, guest memory (`loadBytes:`), and textures with `MTLEvent`/`MTLSharedEvent`
synchronization and completion handlers. Metal's NSString
constants (counter names, error domains, MTLCommandBufferEncoderInfoErrorKey)
are in `metal_objects.cpp` (install_counter_names).
`gpu_identity.cpp` lists the host's GPUs (Vulkan physical devices) with the
name and registry ID their MTLDevice reports, for IOKit's GPU registry
entries. Source shaders compile through [the MSL compiler](../msl/README.md).
Without Vulkan headers the [build](../../../../cmake/darwin/metal.cmake)
selects `metal_unavailable.cpp` for the device provider and still builds
MetalKit and the display bridge.

**Texture transfers.** [`metal_objects.cpp`](metal_objects.cpp) stages
only the addressed texels or compressed blocks. Guest row and image
strides locate each row, so uploads and readbacks leave padding untouched.
The [ARM64 texture guest](../../../../tests/sdk/metal_texture.m) checks
array slices, 3D regions, a blit and an inaccessible page between rows.
The SDK builder reports a skip when no Metal device is available.

**Headless:** `metal_headless.cpp` (alchemy.exe only, no device), empty
`metal_fx.cpp` in alchemy-fx (`darwin/shells.hpp`).

**MetalFX:** the [scalers](../metalfx/README.md) use the ordinary compute command path. MetalFX availability
does not imply full Metal 3 support. The device reports no shader dynamic linking or callable function pointers
(`supportsFunctionPointers` is `NO`). Pipeline `functionHandleWithFunction:`,
`newVisibleFunctionTableWithDescriptor:`, and `newIntersectionFunctionTableWithDescriptor:` return bookkeeping
objects (with `gpuResourceID` and setters accepted on encoders and argument buffers), while loading a dynamic
library reports `MTLDynamicLibraryErrorUnsupported` in `MTLDynamicLibraryDomain`.

**Host dependencies:** `host::gpu` (the Vulkan loader and window-surface
extension; `vulkan-1.dll` on win32, `libvulkan.so.1` with
`VK_KHR_wayland_surface`/`VK_KHR_xcb_surface` on linux), `host::ui` (monitor
identities).

**Argument buffers, tier 2** (`bindless.cpp`): one device-wide descriptor
set (arrays of sampled images, storage images, samplers, and—when the device
supports `descriptorBindingAccelerationStructureUpdateAfterBind`—acceleration
structures at binding 4; update after bind) holds every resource a client asked
an `MTLResourceID` for; `gpuResourceID` and `MTLArgumentEncoder` write that slot,
which shaders index (msl README). `argumentBuffersSupport` is `Tier2` only on
devices with descriptor indexing and update-after-bind. Pipelines whose shaders
read the set get it at set 2 of their layout. Nested argument-buffer structs
(pointer and inline `[[id(n)]]`) are reflected and returned by
`newArgumentEncoderForBufferAtIndex:`. Pipelines, ICBs, and function tables write
their 64-bit `gpuResourceID` in argument buffers; `useResource:`/`useHeap:` need
nothing (textures stay in `GENERAL`).

**Pipeline creation:** on Intel's Windows driver, shader module and pipeline
creation (and the pipeline cache's data reads) run one at a time
(Device::pipeline_creation_lock): its compute pipeline compiles fault when
several run at once and miss the driver's shader cache, as Blender's
parallel shader compiles do on a first run. ALCHEMY_METAL_SERIAL_PIPELINES=1
or 0 forces it on or off; ALCHEMY_METAL_SPIRV_SALT=<text> (diagnostics) makes
every module new to the driver's cache, as on a first run.

**Command buffer times:** kernelStartTime/kernelEndTime are the host's submit
and observed completion; GPUStartTime/GPUEndTime come from two timestamp
queries per command buffer, recorded once the process first asked for GPU
times, mapped to the host clock through the calibrated device clock
(`commands.hpp`, CommandBuffer::times).

**GPU families** (`device.cpp`, build_profile): Common1-3 always; Mac1 with
BC compression, cube arrays, depth clamp and shaderOutputLayer; Mac2 with
Mac1, tier-2 argument buffers and tier-2 read-write textures; Metal3
(`MTLGPUFamilyMetal3 = 5001`) with Mac2 plus `VK_EXT_mesh_shader`,
`VK_KHR_acceleration_structure`, and `VK_KHR_ray_query` (note
`supportsFunctionPointers` remains `NO`). The Apple families are never claimed
(tile memory, imageblocks, programmable blending and memoryless targets are not
translated). Known gap, accepted (2026-11-10): a GPU
without Vulkan's tessellationShader still claims Mac1/Mac2/Common2/3, whose
feature sets include tessellation; there a tessellation pipeline stops
explicitly when it is created, and everything else (Blender's shaders, for
example) works. Apps that require an Apple family take their other path:
Godot's Metal driver supports Apple silicon only (its startup loop over
MTLGPUFamilyApple9..Apple1 wraps around and never ends without one), so
Godot runs on its Vulkan driver (MoltenVK) here, as on Intel Macs.
ALCHEMY_METAL_FAMILIES=<comma-separated values> replaces the list
(diagnostics only).

**Binary archives:** what an archive can hold for VkPipelines is the device's
VkPipelineCache. Adding a compute or render pipeline creates it;
serializeToURL: writes the cache behind an Alchemy header; an archive made
from such a file merges it back, one from anywhere else (macOS, another GPU)
starts empty; a missing file fails with MTLBinaryArchiveErrorInvalidFile.
`addMeshRenderPipelineFunctionsWithDescriptor:error:` delegates to mesh pipeline
creation; tile pipelines and functions fail with CompilationFailure.

**Multisample depth/stencil resolves:** depthResolveFilter Min/Max use the
device's MIN/MAX resolve modes and stop explicitly without them;
stencilResolveFilter DepthResolvedSample is sample 0 with a Sample0 depth
resolve and stops explicitly with Min/Max. setPurgeableState: answers the
previous state; contents are never discarded (Volatile and Empty allow that).

**Unsupported (explicit failures):** for example MTKTextureLoader without a
device; precompiled libraries (`newLibraryWithData:`, `newLibraryWithURL:`/
`newLibraryWithFile:`, `newDefaultLibrary`/`newDefaultLibraryWithBundle:`'s
default.metallib) without the AIR translator DLL (with it they are translated;
a missing file is MTLLibraryErrorFileNotFound, no default.metallib nil);
IOSurface-backed textures other than a 2D single-level, single-sample texture
of plane 0 of a chunky surface or of any plane of a planar one (video
frames: '420v'/'420f' as R8 + RG8, 'x420' as R16 + RG16) whose 1x1-pixel
elements are the format's texel size (nil); a host signal of a cross-process shared event past a GPU signal of
it still pending in the receiving process (Vulkan forbids it; one process
signalling and the other waiting never does it). GPU counters: only the
timestamp counter set, sampled at stage boundaries (encoder starts and ends;
a render pass's vertex and fragment boundaries are its start and end) and at
draw, dispatch and blit boundaries (sampleCountersInBuffer:atSampleIndex:
withBarrier:; inside a render pass the pass is suspended around the sample);
tile dispatch boundaries are not supported. MTLLogState never receives
shader logs (shader logging is not translated).

**Late store actions, step rates, asynchronous pipelines:** a multisample
resolve asked for while encoding (setColor/Depth/StencilStoreAction: on an
encoder made with MTLStoreActionUnknown) runs when the pass ends, as a second
rendering instance that loads the attachments and resolves them; store action
options other than None stop explicitly (no programmable sample positions).
MTLVertexStepFunctionPerInstance with a stepRate above 1 is a vertex
attribute divisor (VK_KHR/EXT_vertex_attribute_divisor) and stops explicitly
without one; stepRate 0 always stops. The ...options:completionHandler:
pipeline forms run their synchronous forms and call the handler before
returning; mesh render pipelines compile when `VK_EXT_mesh_shader` is present
(and otherwise return nil with an error), while tile pipelines answer nil.

**Heaps, buffer-backed textures, dynamic strides:** MTLHeapTypePlacement
heaps own one allocation (PlacementMemory) and bind buffers and textures at
the client's offsets, aliasing as the client arranges; heapBuffer/
TextureSizeAndAlign answer the Vulkan requirements (bufferImageGranularity
included). Sparse heaps stop explicitly. newTextureWithDescriptor:offset:
bytesPerRow: with MTLTextureType2D is a linear image bound to the buffer's
memory: bytesPerRow must be the driver's row pitch (the row bytes rounded up
to minimumLinearTextureAlignmentForPixelFormat:) and the offset must meet the
driver's linear offset alignment (buffers of 64 KiB and more start on it);
otherwise it stops explicitly. Texture buffers have views of another format
of the same texel size (no swizzle) and texture-to-texture copies.
MTLBufferLayoutStrideDynamic layouts take the ...attributeStride: binds'
strides (VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE). Vector function
constants: msl/README.md.

**Translated (AIR) pipelines, indirect:** indirect draws, indexed indirect
draws and indirect dispatches of metallib pipelines run from the arguments
buffer (the translator's DrawIndirect/DrawIndexedIndirect and indirect
regions). The translator's indirect-clamp prepass is not recorded: group
counts above maxComputeWorkGroupCount are not clamped, as for native
pipelines. An indexed indirect draw that needs its arguments on the CPU, and
replayed dispatches, stop explicitly.

**Tessellation (M5):** a render pipeline whose vertex function is a
`[[patch(triangle|quad, N)]]` post-tessellation function runs Metal's
tessellation with Vulkan tessellation shaders (the device feature; without
it pipeline creation stops explicitly). msl::tessellation_stages() generates
a vertex stage and a control stage: Vulkan draws one patch-list vertex per
Metal patch, so drawPatches is vkCmdDraw(patchCount, instanceCount,
patchStart, baseInstance) and the indirect forms use
MTLDrawPatchIndirectArguments as VkDrawIndirectCommand unchanged. The control
stage reads the patch index buffer, the control point index buffer, the
vertex descriptor's attributes (per control point, per patch, per instance,
constant; from memory, at most 12 buffers) and the half-precision factors
(constant / per-patch / per-instance steps, maxTessellationFactor, factor
scale, pow2 rounding) through push constants. The domain origin is lower-left
and tessellationOutputWindingOrder maps to the vertex order. Stops: packed
(10/10/10/2, RG11B10F, RGB9E5F) and dynamic-stride attributes, per-vertex
steps, a `[[patch]]` function without a count that reads control points,
drawPrimitives with such a pipeline, and tessellation in metallib (AIR)
pipelines.

**Mesh shaders and inline ray tracing (Metal 3):** object and mesh pipelines
compile through `VK_EXT_mesh_shader` with per-draw workgroup-size and object
threadgroup-memory specialization plus a 16-byte push-constant grid guard for
non-uniform `drawMeshThreads:`. Inline ray tracing uses
`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`, supporting triangle and
AABB (`boundingBoxBuffer`) BLAS geometries, Default (0) / UserID (1) / Indirect
(3, resolved via `gpuResourceID`) TLAS instance descriptors (motion descriptors
stop explicitly), refit, copy/compact, 32-bit (`MTLDataTypeUInt`) and 64-bit
`writeCompactedAccelerationStructureSize:`, bindless acceleration structures,
and MSL `intersector` / `intersection_query` (multi-ray-query, candidate confirm
and bounding-box intersection generation, `intersection_params`, and non-opaque
triangle confirmation).

**Indirect command buffers (M6):** `newIndirectCommandBufferWithDescriptor:
maxCommandCount:options:` makes a render (draw, indexed, patch, and mesh
`drawMeshThreadgroups`/`drawMeshThreads` commands) or compute (concurrent
dispatch) buffer; render mixed with compute, or unknown bits, answer nil.
`MTLIndirectRenderCommand` / `MTLIndirectComputeCommand` encode on the CPU
(pipelines and vertex/fragment/object/mesh/kernel buffers when not inherited,
object and compute threadgroup memory, barriers).
`executeCommandsInBuffer:withRange:` replays the commands when encoded;
`executeCommandsInBuffer:indirectBuffer:indirectBufferOffset:` reads the
`{location, length}` execution range from the buffer at encoding time and
replays the same way. `supportIndirectCommandBuffers` is `YES` for native MSL, mesh, and precompiled
(AIR) pipelines, and tags pipelines with `VK_PIPELINE_CREATE_2_INDIRECT_BINDABLE_BIT_EXT`
when `VK_EXT_device_generated_commands` and `VK_KHR_maintenance5` are enabled.
GPU encoding (`<metal_command_buffer>` `command_buffer` / `render_command` /
`compute_command` via `MTLIndirectCommandBuffer.gpuResourceID` or
`setIndirectCommandBuffer:atIndex:`) writes fixed-stride GPU command slots
(256-byte render, 64-byte compute, lazily zero-initialized and cleared/copied on
the GPU by `MTLBlitCommandEncoder`). When the device supports
`VK_EXT_device_generated_commands`, execution dispatches through
`vkCmdExecuteGeneratedCommandsEXT` (including `VERTEX_BUFFER_EXT` for up to 8
`[[stage_in]]` bindings, `INDEX_BUFFER_EXT`, compute `PUSH_CONSTANT_EXT` grid
updates, mesh `DRAW_MESH_TASKS_EXT`, and GPU-side `sequenceCountAddress` when
`location == 0`). When `VK_EXT_device_generated_commands` is absent, GPU-encoded
ICBs with `inheritPipelineState` and `inheritBuffers` execute directly on the GPU
via `vkCmdDrawIndirect` / `vkCmdDrawMeshTasksIndirectEXT` /
`vkCmdDispatchIndirect` (same-command-buffer compute ICBs use the pipeline's last
specialized threadgroup size, defaulting to `1x1x1`, since Vulkan cannot vary
`WorkgroupSize` from GPU memory; cross-command-buffer compute ICBs pick up the
recorded `threadsPerThreadgroup`). Stops: GPU-encoded `inheritPipelineState = NO`
(indirect execution sets not yet wired), GPU-encoded `inheritBuffers = NO`
without DGC (or for shader `[[buffer(n)]]` argument-table updates / compute /
mesh), GPU-encoded indexed draws without DGC, mixed render command types in one
range, GPU-encoded patches, kernel stage-in regions, and imageblocks.
**MetalKit's MTKView** (metalkit.cpp): an NSView subclass (AppKit's, so
applications subclass it) backed by QuartzCore's CAMetalLayer through
-makeBackingLayer. Each frame -draw sets currentDrawable and
currentRenderPassDescriptor (colour clear, the depth/stencil and multisample
textures the view owns for depthStencilPixelFormat and sampleCount) and calls
-drawRect:, whose MTKView implementation forwards to the delegate's
-drawInMTKView:; a subclass's override draws itself. Frames come from a
run-loop timer at preferredFramesPerSecond while the view is in a window and
neither paused nor in setNeedsDisplay mode (then AppKit's -drawRect: draws).
With autoResizeDrawable the drawable follows bounds x contentsScale and the
delegate hears -mtkView:drawableSizeWillChange:. Fixture:
alchemy_gui_metalkit_view (cloaked).
## Moved from darwin/identities/

* `stage_input_output_shell.cpp`: the MTLStageInputOutputDescriptor shell (the support kit).
* `base_classes.cpp`: headless, every build: the descriptor and acceleration-structure classes.
