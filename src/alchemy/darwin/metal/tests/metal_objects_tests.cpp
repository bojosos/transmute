// Guest-visible Metal objects (darwin/metal/metal_objects.cpp,
// metal_descriptors.cpp) through the Objective-C runtime, as Chrome's GPU
// process (Dawn, ANGLE) uses them:
//   - the macOS 15 descriptors (MTLCommandQueueDescriptor,
//     MTLLogStateDescriptor) and their defaults, and the counter names;
//   - with a Metal device (skipped without a Vulkan 1.3 GPU): the device's
//     identity agrees with the IORegistry accelerator entry and
//     metal::gpu_identities(); the timestamp counter set (stage-boundary
//     samples, resolveCounters:, resolveCounterRange:);
//     -newCommandQueueWithDescriptor:, -newLogStateWithDescriptor:error:;
//     MTLSharedEvent CPU signals and waits, GPU-side waits for a CPU signal
//     and GPU signals; MTLEvent signal-then-wait across command buffers;
//     MTLFence updates and waits between encoders; MTLResidencySet
//     bookkeeping and the MTLIO factories' MTLIOErrorDomain refusal.
#include "alchemy/gui/tests/fill_fixture.hpp"
#include "alchemy/darwin/metal/bridge.hpp"
#include "alchemy/darwin/metal/gpu_identity.hpp"

#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <thread>

namespace {
using namespace fill_test;

constexpr std::string_view metal = "/System/Library/Frameworks/Metal.framework/Versions/A/Metal";
constexpr std::string_view iokit = "/System/Library/Frameworks/IOKit.framework/Versions/A/IOKit";
constexpr std::string_view cf_library = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";

Address make(Fixture& f, std::string_view cls) { return f.send(f.send(f.cls(cls), "alloc"), "init"); }

void descriptors(Fixture& f) {
    const auto queue = make(f, "MTLCommandQueueDescriptor");
    require(f.send(queue, "maxCommandBufferCount") == 64, "maxCommandBufferCount default");
    require(f.send(queue, "logState") == 0, "logState default");
    static_cast<void>(f.send(queue, "setMaxCommandBufferCount:", {8}));
    const auto copy = f.send(queue, "copy");
    require(copy != queue && f.send(copy, "maxCommandBufferCount") == 8, "queue descriptor copies");
    const auto log = make(f, "MTLLogStateDescriptor");
    require(f.send(log, "level") == 0 && f.send(log, "bufferSize") == 0, "log state descriptor defaults");
    static_cast<void>(f.send(log, "setLevel:", {4}));   // MTLLogLevelError
    require(f.send(log, "level") == 4, "level");

    // Metal 3 mesh pipeline and RT acceleration structure descriptors.
    const auto mesh = make(f, "MTLMeshRenderPipelineDescriptor");
    require(f.send(mesh, "rasterSampleCount") == 1 && f.send(mesh, "isRasterizationEnabled") == 1,
            "MTLMeshRenderPipelineDescriptor defaults");
    static_cast<void>(f.send(mesh, "setPayloadMemoryLength:", {256}));
    const auto mesh_copy = f.send(mesh, "copy");
    require(mesh_copy != mesh && f.send(mesh_copy, "payloadMemoryLength") == 256, "mesh descriptor copies");
    static_cast<void>(f.send(mesh, "reset"));
    require(f.send(mesh, "payloadMemoryLength") == 0, "mesh descriptor resets");

    const auto tri = f.send(f.cls("MTLAccelerationStructureTriangleGeometryDescriptor"), "descriptor");
    require(tri != 0 && f.send(tri, "vertexFormat") == 30 && f.send(tri, "indexType") == 1 &&
            f.send(tri, "allowDuplicateIntersectionFunctionInvocation") == 1,
            "MTLAccelerationStructureTriangleGeometryDescriptor defaults");
    static_cast<void>(f.send(tri, "setOpaque:", {1}));
    static_cast<void>(f.send(tri, "setTriangleCount:", {42}));
    require(f.send(tri, "isOpaque") == 1 && f.send(tri, "triangleCount") == 42, "triangle geometry descriptor properties");

    const auto prim_as = f.send(f.cls("MTLPrimitiveAccelerationStructureDescriptor"), "descriptor");
    require(prim_as != 0 && f.send(prim_as, "motionKeyframeCount") == 1, "MTLPrimitiveAccelerationStructureDescriptor defaults");
    const auto inst_as = f.send(f.cls("MTLInstanceAccelerationStructureDescriptor"), "descriptor");
    require(inst_as != 0 && f.send(inst_as, "instanceDescriptorStride") == 64, "MTLInstanceAccelerationStructureDescriptor defaults");
}

void counter_names(Fixture& f) {
    require(f.string_constant(metal, "_MTLCommonCounterSetTimestamp") == "timestamp", "MTLCommonCounterSetTimestamp");
    require(f.string_constant(metal, "_MTLCommonCounterTimestamp") == "GPUTimestamp", "MTLCommonCounterTimestamp");
    require(f.string_constant(metal, "_MTLCommonCounterSetStatistic") == "statistic", "MTLCommonCounterSetStatistic");
    require(f.string_constant(metal, "_MTLCommonCounterSetStageUtilization") == "stageutilization", "MTLCommonCounterSetStageUtilization");
    require(f.string_constant(metal, "_MTLCommonCounterTotalCycles") == "TotalCycles", "MTLCommonCounterTotalCycles");
    // Error domains equal the domains of the provider's NSErrors.
    for (const auto* domain : {"MTLLibraryErrorDomain", "MTLCommandBufferErrorDomain", "MTLCaptureErrorDomain",
                               "MTLCounterErrorDomain", "MTLBinaryArchiveDomain", "MTLDynamicLibraryDomain", "MTLIOErrorDomain",
                               "MTLLogStateErrorDomain", "MTLTensorDomain", "MTLCommandBufferEncoderInfoErrorKey"})
        require(f.string_constant(metal, std::string("_") + domain) == domain, domain);
}

Address device(Fixture& f);

void texture_subregions(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device: skipped\n"; return; }
    const auto descriptor = f.send(f.cls("MTLTextureDescriptor"),
        "texture2DDescriptorWithPixelFormat:width:height:mipmapped:", {70, 4, 4, 0});
    const auto texture = f.send(d, "newTextureWithDescriptor:", {descriptor});
    require(texture != 0, "RGBA8 texture");
    const auto region = f.block(48), pixels = f.block(16), atlas = f.block(40, 0xab);
    for (const auto offset : {0, 8, 40}) f.engine.write64(region + offset, 1);
    for (const auto offset : {24, 32}) f.engine.write64(region + offset, 2);
    f.engine.write64(pixels, 0x1122334455667788ULL);
    f.engine.write64(pixels + 8, 0x8877665544332211ULL);
    static_cast<void>(f.send(texture, "replaceRegion:mipmapLevel:withBytes:bytesPerRow:", {region, 0, pixels, 8}));
    const auto read = [&](Address row, Address level = 0) {
        static_cast<void>(f.send(texture, "getBytes:bytesPerRow:fromRegion:mipmapLevel:", {atlas + 4, row, region, level}));
    };
    read(16);
    require(f.engine.read64(atlas + 4) == f.engine.read64(pixels) &&
            f.engine.read64(atlas + 20) == f.engine.read64(pixels + 8), "subregion rows in a larger atlas");
    require(f.engine.read32(atlas) == 0xabababab && f.engine.read64(atlas + 12) == 0xababababababababULL &&
            f.engine.read32(atlas + 28) == 0xabababab, "getBytes overwrote pixels outside the region");
    const auto rejected = [&](Address stride, Address level, std::string_view reason) {
        try { read(stride, level); }
        catch (const std::exception& e) { return std::string_view(e.what()).find(reason) != std::string_view::npos; }
        return false;
    };
    require(rejected(7, 0, "bytesPerRow") && rejected(UINT64_MAX, 0, "bytesPerRow"), "invalid Metal row stride");
    require(rejected(16, 1ULL << 32, "levels"), "oversized mipmap level truncated to level zero");
    f.engine.write64(region, (1ULL << 32) + 1);
    require(rejected(16, 0, "MTLRegion"), "oversized x coordinate truncated to one");
    f.engine.write64(region, 3);
    require(rejected(16, 0, "extent"), "subregion crossed the right edge");
    f.engine.write64(region, 1);
    f.engine.write64(region + 32, 0);
    read(8);
    require(f.engine.read64(atlas + 12) == 0xababababababababULL, "empty Metal region touched output");
    static_cast<void>(f.send(texture, "release"));
}

// kernelStartTime/EndTime (host submit and completion) and GPUStartTime/EndTime
// (timestamp queries, recorded once the process asked for GPU times).
void gpu_times(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device: skipped\n"; return; }
    const auto queue = f.send(d, "newCommandQueue");
    const auto seconds = [&](Address buffer, const char* selector) { return f.objc.send(buffer, selector, {}).d(0); };
    const auto run = [&] {
        const auto buffer = f.send(queue, "commandBuffer");
        require(seconds(buffer, "GPUStartTime") == 0.0, "no GPU time before completion");
        const auto target = f.send(d, "newBufferWithLength:options:", {1 << 20, 0});
        const auto blit = f.send(buffer, "blitCommandEncoder");
        alchemy::CallRegs fill{};
        fill.x[2] = target;
        fill.x[3] = 0;          // NSRange {0, length}
        fill.x[4] = 1 << 20;
        fill.x[5] = 0x5a;
        static_cast<void>(f.objc.send(blit, "fillBuffer:range:value:", fill));
        static_cast<void>(f.send(blit, "endEncoding"));
        static_cast<void>(f.send(buffer, "commit"));
        static_cast<void>(f.send(buffer, "waitUntilCompleted"));
        static_cast<void>(f.send(target, "release"));
        return buffer;
    };
    static_cast<void>(run());   // asks for GPU times: later command buffers record them
    const auto measured = run();
    const auto kernel_start = seconds(measured, "kernelStartTime"), kernel_end = seconds(measured, "kernelEndTime");
    const auto gpu_start = seconds(measured, "GPUStartTime"), gpu_end = seconds(measured, "GPUEndTime");
    std::cout << std::fixed << std::setprecision(6) << "  kernel " << kernel_start << " .. " << kernel_end << ", GPU "
              << gpu_start << " .. " << gpu_end << " (GPU " << (gpu_end - gpu_start) * 1e6 << " us)\n"
              << std::defaultfloat;
    require(kernel_start > 0 && kernel_end >= kernel_start, "kernel times are the host's submit and completion");
    require(gpu_end >= gpu_start && gpu_start > 0, "GPU times are ordered");
    // The calibrated device clock and the host clock agree to well within a
    // second; the GPU ran between submission and the observed completion.
    require(gpu_start > kernel_start - 1.0 && gpu_end < kernel_end + 1.0, "GPU times lie near the command buffer's life");
    static_cast<void>(f.send(queue, "release"));
}

// MTLResidencySet bookkeeping (everything is resident on Vulkan) and the
// MTLIO factories' MTLIOErrorDomain refusal.
void residency_and_io(Fixture& f) {
    const auto descriptor = make(f, "MTLResidencySetDescriptor");
    static_cast<void>(f.send(descriptor, "setLabel:", {f.cf.string("frame")}));
    static_cast<void>(f.send(descriptor, "setInitialCapacity:", {4}));
    require(f.send(descriptor, "initialCapacity") == 4, "residency set descriptor keeps its capacity");
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device: skipped\n"; return; }
    const auto set = f.send(d, "newResidencySetWithDescriptor:error:", {descriptor, 0});
    require(set != 0 && f.cf.utf8(f.send(set, "label")) == "frame" && f.send(set, "device") == d, "a labelled residency set");
    const auto a = f.send(d, "newBufferWithLength:options:", {4096, 0});
    const auto b = f.send(d, "newBufferWithLength:options:", {8192, 0});
    static_cast<void>(f.send(set, "addAllocation:", {a}));
    const auto pair = f.block(16);
    f.engine.write64(pair, a);
    f.engine.write64(pair + 8, b);
    static_cast<void>(f.send(set, "addAllocations:count:", {pair, 2}));   // a again: kept once
    require(f.send(set, "allocationCount") == 2 && f.send(set, "containsAllocation:", {b}) == 1, "two allocations");
    require(f.send(set, "allocatedSize") == 0, "nothing committed yet");
    static_cast<void>(f.send(set, "commit"));
    require(f.send(set, "allocatedSize") >= 4096 + 8192, "the committed size covers both buffers");
    static_cast<void>(f.send(set, "requestResidency"));
    const auto queue = f.send(d, "newCommandQueue");
    static_cast<void>(f.send(queue, "addResidencySet:", {set}));
    const auto buffer = f.send(queue, "commandBuffer");
    static_cast<void>(f.send(buffer, "useResidencySet:", {set}));
    static_cast<void>(f.send(buffer, "commit"));
    static_cast<void>(f.send(buffer, "waitUntilCompleted"));
    require(f.send(buffer, "status") == 4, "a command buffer using the set completes");
    static_cast<void>(f.send(queue, "removeResidencySet:", {set}));
    static_cast<void>(f.send(set, "removeAllocation:", {a}));
    require(f.send(set, "allocationCount") == 1 && f.send(set, "containsAllocation:", {a}) == 0, "removed");
    static_cast<void>(f.send(set, "removeAllAllocations"));
    require(f.send(set, "allocationCount") == 0, "emptied");
    for (const auto object : {set, a, b, queue, descriptor}) static_cast<void>(f.send(object, "release"));

    const auto error = f.block(8);
    // Missing or non-URL object fails cleanly in MTLIOErrorDomain.
    require(f.send(d, "newIOHandleWithURL:error:", {f.cf.string("file:///nonexistent.bin"), error}) == 0, "non-URL fails");
    const auto failure = f.engine.read64(error);
    require(failure != 0 && f.cf.utf8(f.send(failure, "domain")) == "MTLIOErrorDomain" && f.send(failure, "code") == 1,
            "MTLIOErrorDomain / MTLIOErrorURLInvalid");

    // Real MTLIOCommandQueue: loadBuffer, loadBytes, loadTexture, signalEvent.
    const auto tag = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const auto host_file = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()) /
                           ("alchemy_metal_io_" + std::to_string(tag) + ".bin");
    std::vector<std::uint8_t> payload(64);
    for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<std::uint8_t>(0x30 + i);
    {
        std::ofstream out(host_file, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(payload.data()), static_cast<std::streamsize>(payload.size()));
    }
    std::string guest_file = host_file.generic_string();
    if (f.process.map_guest_path && !host_file.root_name().empty()) {
        const auto drive = host_file.root_name().string();
        guest_file = "/Volumes/" + drive.substr(0, 1) + "/" + host_file.relative_path().generic_string();
    }
    const auto file_url = f.send(f.cls("NSURL"), "fileURLWithPath:isDirectory:", {f.cf.string(guest_file), 0});
    f.engine.write64(error, 0);
    const auto handle = f.send(d, "newIOFileHandleWithURL:error:", {file_url, error});
    require(handle != 0 && f.engine.read64(error) == 0, "newIOFileHandleWithURL:error: opens file");
    const auto io_q_desc = make(f, "MTLIOCommandQueueDescriptor");
    static_cast<void>(f.send(io_q_desc, "setType:", {1}));   // Serial
    const auto io_q = f.send(d, "newIOCommandQueueWithDescriptor:error:", {io_q_desc, error});
    require(io_q != 0 && f.send(io_q, "device") == d, "newIOCommandQueueWithDescriptor:error:");

    const auto dst_buf = f.send(d, "newBufferWithLength:options:", {64, 0});
    const auto dst_bytes = f.block(32);
    const auto tex_desc = make(f, "MTLTextureDescriptor");
    static_cast<void>(f.send(tex_desc, "setPixelFormat:", {70}));   // RGBA8Unorm
    static_cast<void>(f.send(tex_desc, "setWidth:", {4}));
    static_cast<void>(f.send(tex_desc, "setHeight:", {4}));
    const auto dst_tex = f.send(d, "newTextureWithDescriptor:", {tex_desc});
    const auto io_ev = f.send(d, "newSharedEvent");

    const auto io_cb = f.send(io_q, "commandBuffer");
    require(io_cb != 0 && f.send(io_cb, "status") == 0, "MTLIOCommandBuffer starts pending");
    static_cast<void>(f.send(io_cb, "loadBuffer:offset:size:sourceHandle:sourceHandleOffset:", {dst_buf, 8, 32, handle, 4}));
    static_cast<void>(f.send(io_cb, "loadBytes:size:sourceHandle:sourceHandleOffset:", {dst_bytes, 16, handle, 16}));
    const auto sz = f.block(24), org = f.block(24);
    f.engine.write64(sz, 4); f.engine.write64(sz + 8, 4); f.engine.write64(sz + 16, 1);
    f.engine.write64(org, 0); f.engine.write64(org + 8, 0); f.engine.write64(org + 16, 0);
    alchemy::CallRegs lt{};
    lt.x[2] = dst_tex; lt.x[3] = 0; lt.x[4] = 0; lt.x[5] = sz; lt.x[6] = 16; lt.x[7] = 64;
    lt.push_stack(org);
    lt.push_stack(handle);
    lt.push_stack(0);
    static_cast<void>(f.objc.send(io_cb,
        "loadTexture:slice:level:size:sourceBytesPerRow:sourceBytesPerImage:destinationOrigin:sourceHandle:sourceHandleOffset:", lt));
    static_cast<void>(f.send(io_cb, "signalEvent:value:", {io_ev, 7}));
    static_cast<void>(f.send(io_cb, "commit"));
    static_cast<void>(f.send(io_cb, "waitUntilCompleted"));
    require(f.send(io_cb, "status") == 3 && f.send(io_cb, "error") == 0, "MTLIOCommandBuffer completes cleanly");
    require(f.send(io_ev, "signaledValue") == 7, "MTLIOCommandBuffer signals shared event");

    const auto buf_ptr = f.send(dst_buf, "contents");
    bool buf_ok = true;
    for (std::uint64_t i = 0; i < 32; ++i)
        buf_ok &= f.memory().read8(buf_ptr + 8 + i) == static_cast<std::uint8_t>(0x30 + 4 + i);
    require(buf_ok, "MTLIO loadBuffer: copied exact file slice");
    bool bytes_ok = true;
    for (std::uint64_t i = 0; i < 16; ++i)
        bytes_ok &= f.memory().read8(dst_bytes + i) == static_cast<std::uint8_t>(0x30 + 16 + i);
    require(bytes_ok, "MTLIO loadBytes: copied exact file slice");
    const auto tex_readback = f.block(64);
    const auto reg = f.block(48);
    f.engine.write64(reg, 0); f.engine.write64(reg + 8, 0); f.engine.write64(reg + 16, 0);
    f.engine.write64(reg + 24, 4); f.engine.write64(reg + 32, 4); f.engine.write64(reg + 40, 1);
    alchemy::CallRegs gb{};
    gb.x[2] = tex_readback; gb.x[3] = 16; gb.x[4] = 64; gb.x[5] = reg; gb.x[6] = 0; gb.x[7] = 0;
    static_cast<void>(f.objc.send(dst_tex, "getBytes:bytesPerRow:bytesPerImage:fromRegion:mipmapLevel:slice:", gb));
    bool tex_ok = true;
    for (std::uint64_t i = 0; i < 64; ++i)
        tex_ok &= f.memory().read8(tex_readback + i) == static_cast<std::uint8_t>(0x30 + i);
    require(tex_ok, "MTLIO loadTexture: populated texture texels");

    for (const auto object : {io_ev, dst_tex, tex_desc, dst_buf, io_q, io_q_desc, handle})
        static_cast<void>(f.send(object, "release"));
    std::error_code ignored_ec;
    std::filesystem::remove(host_file, ignored_ec);
}

Address device(Fixture& f) {
    static Address value = f.call(metal, "_MTLCreateSystemDefaultDevice");
    return value;
}

void identity(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const auto registry = f.send(d, "registryID");
    const auto gpus = alchemy::metal::gpu_identities();
    const auto chosen = std::find_if(gpus.begin(), gpus.end(), [](const auto& gpu) { return gpu.metal; });
    require(chosen != gpus.end(), "gpu_identities marks the Metal device");
    require(std::count_if(gpus.begin(), gpus.end(), [](const auto& gpu) { return gpu.metal; }) == 1, "exactly one Metal device");
    require(chosen->registry_id == registry, "identity registry ID == -[MTLDevice registryID]");
    require(f.cf.utf8(f.send(d, "name")) == chosen->name, "identity name == -[MTLDevice name]");
    // Dawn's GetDeviceIORegistryPCIInfo.
    const auto accelerator = f.call(iokit, "_IOServiceGetMatchingService", {0, f.call(iokit, "_IORegistryEntryIDMatching", {registry})});
    require(accelerator != 0, "the IORegistry has the device's accelerator");
    const auto parent = f.block(4);
    require(f.status(iokit, "_IORegistryEntryGetParentEntry", {accelerator, f.text("IOService"), parent}) == 0, "accelerator parent");
    const auto vendor = f.call(iokit, "_IORegistryEntrySearchCFProperty", {f.engine.read32(parent), f.text("IOService"),
                                                                          f.cf.string("vendor-id"), 0, 3});
    require(vendor && f.engine.read32(f.call(cf_library, "_CFDataGetBytePtr", {vendor})) == chosen->vendor_id, "vendor-id");
    // Properties Dawn and ANGLE read.
    require(f.send(d, "hasUnifiedMemory") == (chosen->integrated || chosen->cpu ? 1U : 0U), "hasUnifiedMemory");
    require(f.send(d, "recommendedMaxWorkingSetSize") == chosen->device_local_bytes / 4 * 3, "recommendedMaxWorkingSetSize");
    require(f.send(d, "peerGroupID") == 0 && f.send(d, "peerCount") == 0, "no peer group");
    const auto location = f.send(d, "location");
    require(chosen->integrated ? location == 0 : location == ~0ULL, "location: built-in when integrated, else unspecified");
    require(f.send(d, "supportsFamily:", {3001}) == 1, "MTLGPUFamilyCommon1");
    require(f.send(d, "supportsFamily:", {1001}) == 0, "no Apple families");
    const auto cpu = f.block(8), gpu = f.block(8);
    static_cast<void>(f.send(d, "sampleTimestamps:gpuTimestamp:", {cpu, gpu}));
    require(f.engine.read64(cpu) != 0 && f.engine.read64(gpu) != 0, "sampleTimestamps:gpuTimestamp:");
    const auto cpu_first = f.engine.read64(cpu), gpu_first = f.engine.read64(gpu);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    static_cast<void>(f.send(d, "sampleTimestamps:gpuTimestamp:", {cpu, gpu}));
    require(f.engine.read64(cpu) > cpu_first && f.engine.read64(gpu) > gpu_first, "both clocks advance");
}

// The timestamp counter set at stage boundaries: encoder start/end samples
// through pass descriptors, resolveCounters: and resolveCounterRange:.
void counters(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    const auto sets = f.send(d, "counterSets");
    // Tile dispatch boundaries (3) need tile shaders; draw (1), dispatch (2)
    // and blit (4) boundaries follow the timestamp set.
    require(f.send(d, "supportsCounterSampling:", {3}) == 0, "no tile-dispatch-boundary sampling");
    for (const Address point : {Address{1}, Address{2}, Address{4}})
        require(f.send(d, "supportsCounterSampling:", {point}) == (f.cf.length(sets) ? 1U : 0U), "draw/dispatch/blit sampling");
    if (f.cf.length(sets) == 0) {
        require(f.send(d, "supportsCounterSampling:", {0}) == 0, "no timestamps, no sampling");
        std::cout << "  no timestamp counter set on this GPU\n";
        return;
    }
    require(f.cf.length(sets) == 1 && f.send(d, "supportsCounterSampling:", {0}) == 1, "one counter set, stage-boundary sampling");
    const auto set = f.cf.element(sets, 0);
    require(f.cf.utf8(f.send(set, "name")) == f.string_constant(metal, "_MTLCommonCounterSetTimestamp"), "the timestamp set");
    const auto counters = f.send(set, "counters");
    require(f.cf.length(counters) == 1 &&
            f.cf.utf8(f.send(f.cf.element(counters, 0), "name")) == f.string_constant(metal, "_MTLCommonCounterTimestamp"), "GPUTimestamp");
    const auto descriptor = make(f, "MTLCounterSampleBufferDescriptor");
    static_cast<void>(f.send(descriptor, "setCounterSet:", {set}));
    static_cast<void>(f.send(descriptor, "setSampleCount:", {4}));
    const auto error = f.block(8);
    const auto samples = f.send(d, "newCounterSampleBufferWithDescriptor:error:", {descriptor, error});
    require(samples && f.send(samples, "sampleCount") == 4 && f.send(samples, "device") == d, "newCounterSampleBufferWithDescriptor:");
    // A compute pass sampled at its start and end, then a blit resolving into a buffer.
    const auto pass = f.send(f.cls("MTLComputePassDescriptor"), "computePassDescriptor");
    const auto attachment = f.send(f.send(pass, "sampleBufferAttachments"), "objectAtIndexedSubscript:", {0});
    static_cast<void>(f.send(attachment, "setSampleBuffer:", {samples}));
    static_cast<void>(f.send(attachment, "setStartOfEncoderSampleIndex:", {0}));
    static_cast<void>(f.send(attachment, "setEndOfEncoderSampleIndex:", {1}));
    const auto destination = f.send(d, "newBufferWithLength:options:", {64, 0});
    const auto queue = f.send(d, "newCommandQueue");
    const auto commands = f.send(queue, "commandBuffer");
    const auto compute = f.send(commands, "computeCommandEncoderWithDescriptor:", {pass});
    static_cast<void>(f.send(compute, "sampleCountersInBuffer:atSampleIndex:withBarrier:", {samples, 2, 1}));   // dispatch boundary
    static_cast<void>(f.send(compute, "endEncoding"));
    const auto blit = f.send(commands, "blitCommandEncoder");
    static_cast<void>(f.send(blit, "sampleCountersInBuffer:atSampleIndex:withBarrier:", {samples, 3, 0}));   // blit boundary
    alchemy::CallRegs resolve{};
    resolve.x[2] = samples; resolve.x[3] = 0; resolve.x[4] = 4; resolve.x[5] = destination; resolve.x[6] = 0;
    static_cast<void>(f.objc.send(blit, "resolveCounters:inRange:destinationBuffer:destinationOffset:", resolve));
    static_cast<void>(f.send(blit, "endEncoding"));
    static_cast<void>(f.send(commands, "commit"));
    static_cast<void>(f.send(commands, "waitUntilCompleted"));
    require(f.send(commands, "status") == 4, "the sampled command buffer completes");
    const auto contents = f.send(destination, "contents");
    const auto start = f.engine.read64(contents), end = f.engine.read64(contents + 8);
    require(start != ~0ULL && end != ~0ULL && start <= end, "start and end timestamps");
    const auto dispatch = f.engine.read64(contents + 16), blitted = f.engine.read64(contents + 24);
    require(dispatch != ~0ULL && blitted != ~0ULL && dispatch >= start && blitted >= start,
            "the dispatch- and blit-boundary samples are written");
    const auto data = f.send(samples, "resolveCounterRange:", {0, 2});
    require(data && f.call(cf_library, "_CFDataGetLength", {data}) == 16, "resolveCounterRange: NSData");
    const auto bytes = f.call(cf_library, "_CFDataGetBytePtr", {data});
    require(f.engine.read64(bytes) == start && f.engine.read64(bytes + 8) == end, "the CPU resolve agrees");
    // Another counter set is refused.
    static_cast<void>(f.send(descriptor, "setCounterSet:", {0}));
    require(f.send(d, "newCounterSampleBufferWithDescriptor:error:", {descriptor, error}) == 0 &&
            f.send(f.engine.read64(error), "code") == 2, "MTLCounterErrorInvalid without the timestamp set");
}

// setSamplerState:lodMinClamp:lodMaxClamp:atIndex: and the array form on
// every encoder stage (floats in s0/s1; the Vulkan test checks the sampling).
void sampler_lod_clamps(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    const auto render = f.cls("AlchemyMTLRenderCommandEncoder"), compute_class = f.cls("AlchemyMTLComputeCommandEncoder");
    for (const auto* selector : {"setVertexSamplerState:lodMinClamp:lodMaxClamp:atIndex:", "setFragmentSamplerState:lodMinClamp:lodMaxClamp:atIndex:",
                                 "setVertexSamplerStates:lodMinClamps:lodMaxClamps:withRange:",
                                 "setFragmentSamplerStates:lodMinClamps:lodMaxClamps:withRange:"})
        require(f.send(render, "instancesRespondToSelector:", {f.objc.selector(selector)}) == 1, selector);
    const auto descriptor = make(f, "MTLSamplerDescriptor");
    static_cast<void>(f.send(descriptor, "setMipFilter:", {1}));
    const auto sampler = f.send(d, "newSamplerStateWithDescriptor:", {descriptor});
    require(sampler != 0, "newSamplerStateWithDescriptor:");
    const auto queue = f.send(d, "newCommandQueue");
    const auto commands = f.send(queue, "commandBuffer");
    const auto compute = f.send(commands, "computeCommandEncoder");
    require(f.send(compute_class, "instancesRespondToSelector:", {f.objc.selector("setSamplerState:lodMinClamp:lodMaxClamp:atIndex:")}) == 1,
            "compute setSamplerState:lodMinClamp:lodMaxClamp:atIndex:");
    alchemy::CallRegs one{};
    one.x[2] = sampler; one.x[3] = 3; one.set_s(0, 1.0F); one.set_s(1, 4.0F);
    static_cast<void>(f.objc.send(compute, "setSamplerState:lodMinClamp:lodMaxClamp:atIndex:", one));
    const auto samplers = f.block(16), mins = f.block(8), maxes = f.block(8);
    f.engine.write64(samplers, sampler); f.engine.write64(samplers + 8, sampler);
    f.engine.write32(mins, std::bit_cast<std::uint32_t>(0.0F)); f.engine.write32(mins + 4, std::bit_cast<std::uint32_t>(2.0F));
    f.engine.write32(maxes, std::bit_cast<std::uint32_t>(1.0F)); f.engine.write32(maxes + 4, std::bit_cast<std::uint32_t>(8.0F));
    alchemy::CallRegs many{};
    many.x[2] = samplers; many.x[3] = mins; many.x[4] = maxes; many.x[5] = 4; many.x[6] = 2;
    static_cast<void>(f.objc.send(compute, "setSamplerStates:lodMinClamps:lodMaxClamps:withRange:", many));
    static_cast<void>(f.send(compute, "endEncoding"));
    static_cast<void>(f.send(commands, "commit"));
    static_cast<void>(f.send(commands, "waitUntilCompleted"));
    require(f.send(commands, "status") == 4, "the command buffer with clamped samplers completes");
}

// A compiler-emitted (global) block whose invoke runs `handler`.
Address global_block(Fixture& f, std::string name, transmute::GuestCallHandler handler) {
    const auto invoke = f.process.install_function(std::move(name), std::move(handler), "alchemy.test");
    const auto value = f.process.allocate_guest(32), descriptor = f.process.allocate_guest(16);
    f.engine.write64(descriptor, 0);
    f.engine.write64(descriptor + 8, 32);
    f.engine.write64(value, f.symbol("/usr/lib/libSystem.B.dylib", "__NSConcreteGlobalBlock"));
    f.engine.write32(value + 8, 1U << 28);   // BLOCK_IS_GLOBAL
    f.engine.write32(value + 12, 0);
    f.engine.write64(value + 16, invoke);
    f.engine.write64(value + 24, descriptor);
    return value;
}

// -[MTLSharedEvent notifyListener:atValue:block:]: a listener made with a
// dispatch queue runs the block on that queue (dispatch_get_specific sees
// the queue's key there); one without a queue still runs it; a value already
// reached notifies at once.
void shared_event_listeners(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    constexpr std::string_view sys = "/usr/lib/libSystem.B.dylib";
    const auto key = f.block(8), marker = f.block(8);
    const auto queue = f.call(sys, "_dispatch_queue_create", {f.text("alchemy.test.listener"), 0});
    f.call(sys, "_dispatch_queue_set_specific", {queue, key, marker, 0});
    const auto get_specific = f.symbol(sys, "_dispatch_get_specific");
    struct Seen { std::atomic<int> calls{}; std::atomic<std::uint64_t> event{}, value{}, specific{}; };
    auto queued = std::make_shared<Seen>(), plain = std::make_shared<Seen>();
    auto& process = f.process;
    const auto record = [&process, key, get_specific](std::shared_ptr<Seen> seen) {
        return [&process, key, get_specific, seen](transmute::CpuState& s, transmute::GuestMemory&) {
            seen->event = s.x[1];
            seen->value = s.x[2];
            const std::array<std::uint64_t, 1> arguments{key};
            seen->specific = alchemy::EngineAdapter(process.calling_engine()).call(get_specific, arguments);
            ++seen->calls;
        };
    };
    const auto on_queue = global_block(f, "metal_test_listener_queued", record(queued));
    const auto off_queue = global_block(f, "metal_test_listener_plain", record(plain));
    const auto with_queue = f.send(f.send(f.cls("MTLSharedEventListener"), "alloc"), "initWithDispatchQueue:", {queue});
    require(f.send(with_queue, "dispatchQueue") == queue, "the listener keeps its queue");
    const auto without_queue = make(f, "MTLSharedEventListener");
    const auto event = f.send(d, "newSharedEvent");
    static_cast<void>(f.send(event, "notifyListener:atValue:block:", {with_queue, 3, on_queue}));
    static_cast<void>(f.send(event, "notifyListener:atValue:block:", {without_queue, 2, off_queue}));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(queued->calls == 0 && plain->calls == 0, "no notification before the value");
    static_cast<void>(f.send(event, "setSignaledValue:", {3}));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while ((queued->calls == 0 || plain->calls == 0) && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(queued->calls == 1 && queued->event == event && queued->value == 3, "the queued listener's block ran once");
    require(queued->specific == marker, "the block ran on the listener's dispatch queue");
    require(plain->calls == 1 && plain->event == event && plain->value == 2, "a listener without a queue still runs");
    // Already reached: notified at once (asynchronously, on the queue).
    static_cast<void>(f.send(event, "notifyListener:atValue:block:", {with_queue, 1, on_queue}));
    const auto again = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (queued->calls < 2 && std::chrono::steady_clock::now() < again) std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(queued->calls == 2 && queued->value == 1 && queued->specific == marker, "a reached value notifies on the queue");
}

// -newBufferWithBytesNoCopy:length:options:deallocator: over page-aligned
// guest memory: contents is the client's pointer, the GPU sees its bytes, the
// deallocator runs (pointer, length) after release; a misaligned pointer
// answers nil without calling the deallocator.
void host_buffers(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    constexpr std::uint64_t size = 32768;
    const auto client = f.process.allocate_guest(size, 16384);
    for (std::uint64_t index = 0; index < 64; ++index) f.memory().write8(client + index, static_cast<std::uint8_t>(index + 1));
    struct Seen { std::atomic<int> calls{}; std::atomic<std::uint64_t> pointer{}, length{}; };
    auto seen = std::make_shared<Seen>();
    const auto deallocator = global_block(f, "metal_test_nocopy_deallocator", [seen](transmute::CpuState& s, transmute::GuestMemory&) {
        seen->pointer = s.x[1];
        seen->length = s.x[2];
        ++seen->calls;
    });
    const auto buffer = f.send(d, "newBufferWithBytesNoCopy:length:options:deallocator:", {client, size, 0, deallocator});
    if (!buffer) {
        // Only a device without VK_EXT_external_memory_host answers nil here.
        std::cout << "  no host-pointer import on this device: nil, as Metal fails\n";
        require(seen->calls == 0, "no deallocator call for a failed creation");
        return;
    }
    require(f.send(buffer, "contents") == client && f.send(buffer, "length") == size, "contents is the client's pointer");
    const auto copy = f.send(d, "newBufferWithLength:options:", {64, 0});
    const auto queue = f.send(d, "newCommandQueue");
    const auto commands = f.send(queue, "commandBuffer");
    const auto blit = f.send(commands, "blitCommandEncoder");
    alchemy::CallRegs copy_regs{};
    copy_regs.x[2] = buffer; copy_regs.x[3] = 0; copy_regs.x[4] = copy; copy_regs.x[5] = 0; copy_regs.x[6] = 64;
    static_cast<void>(f.objc.send(blit, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", copy_regs));
    static_cast<void>(f.send(blit, "endEncoding"));
    static_cast<void>(f.send(commands, "commit"));
    static_cast<void>(f.send(commands, "waitUntilCompleted"));
    const auto copied = f.send(copy, "contents");
    bool same = true;
    for (std::uint64_t index = 0; index < 64; ++index) same &= f.memory().read8(copied + index) == static_cast<std::uint8_t>(index + 1);
    require(same, "the GPU reads the client's bytes");
    static_cast<void>(f.send(buffer, "release"));
    // Deferred Vulkan destruction runs after later work completes.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (seen->calls == 0 && std::chrono::steady_clock::now() < deadline) {
        const auto later = f.send(queue, "commandBuffer");
        static_cast<void>(f.send(later, "commit"));
        static_cast<void>(f.send(later, "waitUntilCompleted"));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    require(seen->calls == 1 && seen->pointer == client && seen->length == size, "the deallocator runs once with (pointer, length)");
    const auto misaligned = f.send(d, "newBufferWithBytesNoCopy:length:options:deallocator:", {client + 8, 4096, 0, deallocator});
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(misaligned == 0 && seen->calls == 1, "a misaligned pointer: nil, no deallocator call");
}

void queues_and_logs(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    const auto descriptor = make(f, "MTLCommandQueueDescriptor");
    const auto queue = f.send(d, "newCommandQueueWithDescriptor:", {descriptor});
    require(queue != 0 && f.send(queue, "device") == d, "newCommandQueueWithDescriptor:");
    const auto buffer = f.send(queue, "commandBuffer");
    require(buffer != 0, "a queue from a descriptor makes command buffers");
    static_cast<void>(f.send(buffer, "commit"));
    static_cast<void>(f.send(buffer, "waitUntilCompleted"));
    require(f.send(buffer, "status") == 4, "MTLCommandBufferStatusCompleted");
    require(f.send(d, "newCommandQueueWithDescriptor:", {0}) == 0, "nil descriptor");
    const auto log_descriptor = make(f, "MTLLogStateDescriptor");
    const auto error = f.block(8);
    const auto log = f.send(d, "newLogStateWithDescriptor:error:", {log_descriptor, error});
    require(log != 0 && f.engine.read64(error) == 0, "newLogStateWithDescriptor:error:");
    require(f.send(log, "device") == d, "log state device");
    static_cast<void>(f.send(log, "addLogHandler:", {0}));
    static_cast<void>(f.send(log_descriptor, "setBufferSize:", {static_cast<Address>(-1)}));
    require(f.send(d, "newLogStateWithDescriptor:error:", {log_descriptor, error}) == 0, "negative buffer size fails");
    const auto failure = f.engine.read64(error);
    require(failure && f.send(failure, "code") == 1 && f.cf.utf8(f.send(failure, "domain")) == "MTLLogStateErrorDomain",
            "MTLLogStateErrorInvalidSize");
}

void shared_events(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  skipped\n"; return; }
    const auto event = f.send(d, "newSharedEvent");
    require(event && f.send(event, "signaledValue") == 0, "a new shared event starts at 0");
    static_cast<void>(f.send(event, "setSignaledValue:", {5}));
    require(f.send(event, "signaledValue") == 5, "CPU signal");
    require(f.send(event, "waitUntilSignaledValue:timeoutMS:", {5, 0}) == 1, "a reached value is waited at once");
    require(f.send(event, "waitUntilSignaledValue:timeoutMS:", {6, 20}) == 0, "an unreached value times out");
    // GPU-side: a command buffer that waits for 9 and then signals 10 does
    // not complete until the CPU signals 9.
    const auto queue = f.send(d, "newCommandQueue");
    const auto first = f.send(queue, "commandBuffer");
    static_cast<void>(f.send(first, "encodeWaitForEvent:value:", {event, 9}));
    static_cast<void>(f.send(first, "encodeSignalEvent:value:", {event, 10}));
    static_cast<void>(f.send(first, "commit"));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    require(f.send(event, "signaledValue") == 5 && f.send(first, "status") != 4, "the GPU waits for the event");
    static_cast<void>(f.send(event, "setSignaledValue:", {9}));
    static_cast<void>(f.send(first, "waitUntilCompleted"));
    require(f.send(first, "status") == 4 && f.send(event, "signaledValue") == 10, "the GPU signals after the CPU's signal");
    const auto second = f.send(queue, "commandBuffer");
    static_cast<void>(f.send(second, "encodeSignalEvent:value:", {event, 11}));
    static_cast<void>(f.send(second, "commit"));
    static_cast<void>(f.send(second, "waitUntilCompleted"));
    require(f.send(event, "signaledValue") == 11, "a later command buffer signals");
    // MTLEvent (not shareable) orders command buffers the same way.
    const auto plain = f.send(d, "newEvent");
    require(plain && f.send(plain, "device") == d, "newEvent");
    const auto signal = f.send(queue, "commandBuffer");
    static_cast<void>(f.send(signal, "encodeSignalEvent:value:", {plain, 1}));
    const auto wait = f.send(queue, "commandBuffer");
    static_cast<void>(f.send(wait, "encodeWaitForEvent:value:", {plain, 1}));
    static_cast<void>(f.send(signal, "commit"));
    static_cast<void>(f.send(wait, "commit"));
    static_cast<void>(f.send(wait, "waitUntilCompleted"));
    require(f.send(wait, "status") == 4, "MTLEvent wait after its signal");
    // MTLFence: update in one encoder, wait in the next.
    const auto fence = f.send(d, "newFence");
    require(fence && f.send(fence, "device") == d, "newFence");
    const auto fenced = f.send(queue, "commandBuffer");
    const auto blit = f.send(fenced, "blitCommandEncoder");
    static_cast<void>(f.send(blit, "updateFence:", {fence}));
    static_cast<void>(f.send(blit, "endEncoding"));
    const auto compute = f.send(fenced, "computeCommandEncoder");
    static_cast<void>(f.send(compute, "waitForFence:", {fence}));
    static_cast<void>(f.send(compute, "endEncoding"));
    static_cast<void>(f.send(fenced, "commit"));
    static_cast<void>(f.send(fenced, "waitUntilCompleted"));
    require(f.send(fenced, "status") == 4, "fenced encoders complete");
}

// CVMetalTextureCache end-to-end: default ShaderRead usage (no unnecessary GPU->IOSurface readbacks),
// explicit kCVMetalTextureUsage override, planar 420v IOSurface wrapping, non-IOSurface lock/copy, and CFTypeIDs.
void cv_metal_texture_cache(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device: skipped\n"; return; }
    constexpr std::string_view cv = "/System/Library/Frameworks/CoreVideo.framework/Versions/A/CoreVideo";
    constexpr std::string_view iosurface = "/System/Library/Frameworks/IOSurface.framework/Versions/A/IOSurface";
    const auto out = f.block(8);
    require(f.status(cv, "_CVMetalTextureCacheCreate", {0, 0, d, 0, out}) == 0, "CVMetalTextureCacheCreate");
    const auto cache = f.engine.read64(out);
    require(cache != 0 && f.call(cf_library, "_CFGetTypeID", {cache}) == f.call(cv, "_CVMetalTextureCacheGetTypeID"),
            "cache CFTypeID matches CVMetalTextureCacheGetTypeID");

    // 1. IOSurface-backed BGRA buffer -> default ShaderRead usage (1), 0 GPU->IOSurface downloads on read-only copy.
    const std::array<std::pair<Address, Address>, 1> iosurf_attrs{{{f.cf.string("IOSurfaceProperties"), f.cf.dictionary({})}}};
    require(f.status(cv, "_CVPixelBufferCreate", {0, 8, 8, 0x42475241, f.cf.dictionary(iosurf_attrs), out}) == 0, "IOSurface BGRA pixel buffer");
    const auto bgra = f.engine.read64(out);
    const auto surface = f.call(cv, "_CVPixelBufferGetIOSurface", {bgra});
    require(surface != 0, "CVPixelBuffer has IOSurface");
    const auto base = f.call(cv, "_CVPixelBufferGetBaseAddress", {bgra});
    const auto stride = f.call(cv, "_CVPixelBufferGetBytesPerRow", {bgra});
    for (std::uint64_t y = 0; y < 8; ++y)
        for (std::uint64_t x = 0; x < 8; ++x)
            f.engine.write32(base + y * stride + x * 4, 0xFF112233);
    const auto seed_before = f.call(iosurface, "_IOSurfaceGetSeed", {surface});

    const auto cv_tex_out = f.block(8);
    alchemy::CallRegs create{};
    create.x[1] = cache; create.x[2] = bgra; create.x[3] = 0; create.x[4] = 80; // MTLPixelFormatBGRA8Unorm
    create.x[5] = 8; create.x[6] = 8; create.x[7] = 0;
    create.push_stack(cv_tex_out);
    require(static_cast<std::int32_t>(f.regs(cv, "_CVMetalTextureCacheCreateTextureFromImage", create).x0) == 0,
            "CVMetalTextureCacheCreateTextureFromImage BGRA");
    const auto cv_tex = f.engine.read64(cv_tex_out);
    require(cv_tex != 0 && f.call(cf_library, "_CFGetTypeID", {cv_tex}) == f.call(cv, "_CVMetalTextureGetTypeID"),
            "CVMetalTexture CFTypeID matches CVMetalTextureGetTypeID");
    const auto mtl_tex = f.call(cv, "_CVMetalTextureGetTexture", {cv_tex});
    require(mtl_tex != 0 && f.send(mtl_tex, "usage") == 1, "default CVMetalTexture usage is ShaderRead (1)");

    // Read-only blit from CVMetalTexture to a buffer: must upload once, download 0 times, and leave IOSurface seed unchanged.
    const auto queue = f.send(d, "newCommandQueue");
    const auto dst = f.send(d, "newBufferWithLength:options:", {8 * 8 * 4, 0});
    const auto cb = f.send(queue, "commandBuffer");
    const auto blit = f.send(cb, "blitCommandEncoder");
    const auto origin = f.block(24), size = f.block(24);
    f.engine.write64(origin, 0); f.engine.write64(origin + 8, 0); f.engine.write64(origin + 16, 0);
    f.engine.write64(size, 8); f.engine.write64(size + 8, 8); f.engine.write64(size + 16, 1);
    alchemy::CallRegs copy{};
    copy.x[2] = mtl_tex; copy.x[3] = 0; copy.x[4] = 0; copy.x[5] = origin; copy.x[6] = size; copy.x[7] = dst;
    copy.push_stack(Address{0}); copy.push_stack(Address{8 * 4}); copy.push_stack(Address{8 * 8 * 4});
    static_cast<void>(f.objc.send(blit, "copyFromTexture:sourceSlice:sourceLevel:sourceOrigin:sourceSize:toBuffer:destinationOffset:destinationBytesPerRow:destinationBytesPerImage:", copy));
    static_cast<void>(f.send(blit, "endEncoding"));
    static_cast<void>(f.send(cb, "commit"));
    static_cast<void>(f.send(cb, "waitUntilCompleted"));
    require(f.engine.read32(f.send(dst, "contents")) == 0xFF112233, "read-only CVMetalTexture pixels reach GPU");
    const auto stats = alchemy::metal::bridge::surface_texture_stats(mtl_tex);
    require(stats && stats->downloads == 0, "read-only CVMetalTexture performs 0 unnecessary IOSurface downloads");
    require(f.call(iosurface, "_IOSurfaceGetSeed", {surface}) == seed_before, "read-only use does not bump IOSurface seed");

    // 2. Explicit kCVMetalTextureUsage override (ShaderRead | RenderTarget = 5).
    const auto usage_key = f.engine.read64(f.symbol(cv, "_kCVMetalTextureUsage"));
    const std::array<std::pair<Address, Address>, 1> usage_attrs{{{usage_key, f.cf.integer(5)}}};
    create.x[3] = f.cf.dictionary(usage_attrs);
    require(static_cast<std::int32_t>(f.regs(cv, "_CVMetalTextureCacheCreateTextureFromImage", create).x0) == 0,
            "CVMetalTextureCacheCreateTextureFromImage with explicit usage");
    const auto rt_cv_tex = f.engine.read64(cv_tex_out);
    require(f.send(f.call(cv, "_CVMetalTextureGetTexture", {rt_cv_tex}), "usage") == 5, "explicit kCVMetalTextureUsage applied");

    // 3. Planar 420v IOSurface plane 1 (R8G8Unorm = 30) and non-IOSurface pixel buffer copy.
    require(f.status(cv, "_CVPixelBufferCreate", {0, 16, 16, 0x34323076, f.cf.dictionary(iosurf_attrs), out}) == 0, "IOSurface 420v");
    const auto nv12 = f.engine.read64(out);
    alchemy::CallRegs plane1{};
    plane1.x[1] = cache; plane1.x[2] = nv12; plane1.x[3] = 0; plane1.x[4] = 30; // MTLPixelFormatRG8Unorm
    plane1.x[5] = 8; plane1.x[6] = 8; plane1.x[7] = 1;
    plane1.push_stack(cv_tex_out);
    require(static_cast<std::int32_t>(f.regs(cv, "_CVMetalTextureCacheCreateTextureFromImage", plane1).x0) == 0,
            "CVMetalTextureCacheCreateTextureFromImage 420v plane 1");
    const auto uv_mtl = f.call(cv, "_CVMetalTextureGetTexture", {f.engine.read64(cv_tex_out)});
    require(uv_mtl != 0 && f.send(uv_mtl, "width") == 8 && f.send(uv_mtl, "pixelFormat") == 30 && f.send(uv_mtl, "usage") == 1,
            "420v plane 1 MTLTexture dimensions, format and usage");

    require(f.status(cv, "_CVPixelBufferCreate", {0, 4, 4, 0x42475241, 0, out}) == 0, "non-IOSurface BGRA");
    const auto plain = f.engine.read64(out);
    f.engine.write32(f.call(cv, "_CVPixelBufferGetBaseAddress", {plain}), 0xFF445566);
    alchemy::CallRegs plain_req{};
    plain_req.x[1] = cache; plain_req.x[2] = plain; plain_req.x[3] = 0; plain_req.x[4] = 80;
    plain_req.x[5] = 4; plain_req.x[6] = 4; plain_req.x[7] = 0;
    plain_req.push_stack(cv_tex_out);
    require(static_cast<std::int32_t>(f.regs(cv, "_CVMetalTextureCacheCreateTextureFromImage", plain_req).x0) == 0,
            "non-IOSurface CVMetalTexture copy succeeds");
    static_cast<void>(f.send(queue, "release"));
}

// Placement heap metadata (-[MTLTexture heap], real -[MTLResource heapOffset]) and
// useResource:/useHeap: lifetime retention (releasing bindless buffer before commit).
void heaps_and_use_resource(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device: skipped\n"; return; }
    const auto hd = make(f, "MTLHeapDescriptor");
    static_cast<void>(f.send(hd, "setType:", {1}));         // MTLHeapTypePlacement
    static_cast<void>(f.send(hd, "setStorageMode:", {0}));  // MTLStorageModeShared
    static_cast<void>(f.send(hd, "setSize:", {4 << 20}));   // 4 MiB
    const auto heap = f.send(d, "newHeapWithDescriptor:", {hd});
    require(heap != 0, "placement heap created");

    alchemy::CallRegs buf_req{};
    buf_req.x[2] = 4096; buf_req.x[3] = 0;
    const auto buf_sa = f.objc.send(d, "heapBufferSizeAndAlignWithLength:options:", buf_req);
    const auto buf_align = std::max<std::uint64_t>(buf_sa.x1, 4096);
    const auto buf_offset = buf_align;
    const auto placed_buf = f.send(heap, "newBufferWithLength:options:offset:", {4096, 0, buf_offset});
    require(placed_buf != 0 && f.send(placed_buf, "heap") == heap && f.send(placed_buf, "heapOffset") == buf_offset,
            "placed MTLBuffer reports real heap and non-zero heapOffset");

    const auto td = make(f, "MTLTextureDescriptor");
    static_cast<void>(f.send(td, "setPixelFormat:", {70})); // MTLPixelFormatRGBA8Unorm
    static_cast<void>(f.send(td, "setWidth:", {32}));
    static_cast<void>(f.send(td, "setHeight:", {32}));
    alchemy::CallRegs tex_req{};
    tex_req.x[2] = td;
    const auto tex_sa = f.objc.send(d, "heapTextureSizeAndAlignWithDescriptor:", tex_req);
    const auto tex_align = std::max<std::uint64_t>(tex_sa.x1, 4096);
    const auto tex_offset = ((buf_offset + std::max<std::uint64_t>(buf_sa.x0, 4096) + tex_align - 1) / tex_align) * tex_align;
    const auto placed_tex = f.send(heap, "newTextureWithDescriptor:offset:", {td, tex_offset});
    require(placed_tex != 0 && f.send(placed_tex, "heap") == heap && f.send(placed_tex, "heapOffset") == tex_offset,
            "placed MTLTexture reports real -[MTLTexture heap] and non-zero heapOffset");

    // useResource:usage: and useHeap: retain resources on the command buffer even if released before commit.
    const auto error = f.block(8);
    const auto lib = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
struct Args { device uint* src [[id(0)]]; device uint* dst [[id(1)]]; };
kernel void copy_indirect(constant Args& a [[buffer(0)]]) { a.dst[0] = a.src[0] + 7u; }
)"), 0, error});
    require(lib != 0, "useResource kernel compiles");
    const auto fn = f.send(lib, "newFunctionWithName:", {f.cf.string("copy_indirect")});
    const auto pipe = f.send(d, "newComputePipelineStateWithFunction:error:", {fn, error});
    const auto arg_enc = f.send(fn, "newArgumentEncoderWithBufferIndex:", {0});
    const auto arg_buf = f.send(d, "newBufferWithLength:options:", {f.send(arg_enc, "encodedLength"), 0});
    const auto ephemeral_src = f.send(d, "newBufferWithLength:options:", {64, 0});
    const auto dst = f.send(d, "newBufferWithLength:options:", {64, 0});
    f.engine.write32(f.send(ephemeral_src, "contents"), 35);
    static_cast<void>(f.send(arg_enc, "setArgumentBuffer:offset:", {arg_buf, 0}));
    static_cast<void>(f.send(arg_enc, "setBuffer:offset:atIndex:", {ephemeral_src, 0, 0}));
    static_cast<void>(f.send(arg_enc, "setBuffer:offset:atIndex:", {dst, 0, 1}));

    const auto queue = f.send(d, "newCommandQueue");
    const auto cb = f.send(queue, "commandBuffer");
    const auto enc = f.send(cb, "computeCommandEncoder");
    static_cast<void>(f.send(enc, "setComputePipelineState:", {pipe}));
    static_cast<void>(f.send(enc, "setBuffer:offset:atIndex:", {arg_buf, 0, 0}));
    static_cast<void>(f.send(enc, "useResource:usage:", {ephemeral_src, 1}));
    static_cast<void>(f.send(enc, "useResource:usage:", {dst, 2}));
    static_cast<void>(f.send(enc, "useHeap:", {heap}));
    const auto one = f.block(24);
    f.engine.write64(one, 1); f.engine.write64(one + 8, 1); f.engine.write64(one + 16, 1);
    static_cast<void>(f.send(enc, "dispatchThreadgroups:threadsPerThreadgroup:", {one, one}));
    static_cast<void>(f.send(enc, "endEncoding"));
    // Release ephemeral_src BEFORE commit: useResource: must keep the Vulkan buffer alive until GPU completion.
    static_cast<void>(f.send(ephemeral_src, "release"));
    static_cast<void>(f.send(cb, "commit"));
    static_cast<void>(f.send(cb, "waitUntilCompleted"));
    require(f.send(cb, "status") == 4 && f.engine.read32(f.send(dst, "contents")) == 42,
            "useResource: keeps bindless buffer alive past pre-commit release");
    for (const auto o : {placed_tex, placed_buf, heap, arg_enc, arg_buf, dst, pipe, fn, lib, queue})
        static_cast<void>(f.send(o, "release"));
}

} // namespace

int main() {
    return run("metal objects", {{"descriptors", descriptors}, {"counter names", counter_names}, {"identity", identity}, {"counters", counters},
                                 {"queues and logs", queues_and_logs}, {"shared events", shared_events},
                                 {"sampler lod clamps", sampler_lod_clamps}, {"shared event listeners", shared_event_listeners},
                                 {"host buffers", host_buffers}, {"residency and io", residency_and_io},
                                 {"texture subregions", texture_subregions}, {"gpu times", gpu_times},
                                 {"cv metal texture cache", cv_metal_texture_cache},
                                 {"heaps and useResource", heaps_and_use_resource}});
}
