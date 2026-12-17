// Shader libraries, functions and pipelines through the Objective-C runtime
// (darwin/metal/metal_objects.cpp, "functions, libraries, pipelines" and
// "argument encoders"; owner: Chrome stage 4 g2), as Chrome's GPU process
// (Dawn, ANGLE) uses them. With a Metal device (skipped without a Vulkan 1.3
// GPU):
//   - -newLibraryWithSource:options:error: with MTLCompileOptions
//     (preprocessorMacros, languageVersion) and its failure (an NSError in
//     MTLLibraryErrorDomain, MTLLibraryErrorCompileFailure);
//   - an argument buffer of buffer pointers (ANGLE's uniform-block argument
//     buffer, design): -newArgumentEncoderWithBufferIndex: gives the
//     [[id(n)]] layout (encodedLength, an array member's later ids), the
//     encoder writes device addresses, and a compute dispatch reads through
//     them.
#include "alchemy/gui/tests/fill_fixture.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>
#ifdef _WIN32
#include <process.h>
#else
#include <unistd.h>
#endif
#include <fstream>
#include <iterator>

namespace {
using namespace fill_test;

constexpr std::string_view metal = "/System/Library/Frameworks/Metal.framework/Versions/A/Metal";

Address make(Fixture& f, std::string_view cls) { return f.send(f.send(f.cls(cls), "alloc"), "init"); }

Address device(Fixture& f) {
    static Address value = f.call(metal, "_MTLCreateSystemDefaultDevice");
    return value;
}

// The source compiles with a macro from MTLCompileOptions.preprocessorMacros
// (ANGLE passes its configuration that way) and fails without it.
constexpr const char* argument_source = R"(
#include <metal_stdlib>
using namespace metal;
#ifndef SCALE
#error SCALE comes from MTLCompileOptions.preprocessorMacros
#endif
struct Block { float4 value; uint count; };
struct Arguments {
    constant Block* first [[id(0)]];
    device float* out [[id(1)]];
    constant Block* pair[2] [[id(2)]];
};
kernel void read_arguments(constant Arguments& args [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    constant Block& b = *args.pair[i & 1u];
    args.out[i] = (args.first->value.x + b.value.y) * SCALE + float(b.count);
}
)";

void libraries(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const auto error = f.block(8);
    // Without the macro: the compile error comes back as an NSError.
    const auto options = make(f, "MTLCompileOptions");
    require(f.send(options, "languageVersion") != 0, "MTLCompileOptions.languageVersion has a default");
    const auto failed = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(argument_source), options, error});
    const auto failure = f.engine.read64(error);
    require(failed == 0 && failure && f.send(failure, "code") == 3 &&
                f.cf.utf8(f.send(failure, "domain")) == "MTLLibraryErrorDomain",
            "a compile error is MTLLibraryErrorCompileFailure");
    // With it (an NSDictionary of NSString -> NSString).
    const auto key = f.cf.string("SCALE");
    const auto two = f.cf.string("2.0f");
    const auto keys = f.block(8), values = f.block(8);
    f.engine.write64(keys, key);
    f.engine.write64(values, two);
    const auto dictionary = f.send(f.cls("NSDictionary"), "dictionaryWithObjects:forKeys:count:", {values, keys, 1});
    static_cast<void>(f.send(options, "setPreprocessorMacros:", {dictionary}));
    f.engine.write64(error, 0);
    const auto library = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(argument_source), options, error});
    require(library != 0 && f.engine.read64(error) == 0,
            "newLibraryWithSource: with preprocessorMacros: " +
                (f.engine.read64(error) ? f.cf.utf8(f.send(f.engine.read64(error), "localizedDescription")) : std::string()));
    const auto function = f.send(library, "newFunctionWithName:", {f.cf.string("read_arguments")});
    require(function != 0 && f.send(function, "functionType") == 3, "newFunctionWithName: finds the kernel");

    // The argument encoder: ids 0, 1, 2 and 3 (pair[1]) at 0, 8, 16, 24.
    const auto encoder = f.send(function, "newArgumentEncoderWithBufferIndex:", {0});
    require(encoder != 0 && f.send(encoder, "encodedLength") == 32 && f.send(encoder, "alignment") == 8,
            "argument encoder length and alignment from the [[id]] layout");
    const auto arguments = f.send(d, "newBufferWithLength:options:", {32, 0});
    auto block = [&](float x, float y, std::uint32_t count) {
        const auto buffer = f.send(d, "newBufferWithLength:options:", {32, 0});
        const auto contents = f.send(buffer, "contents");
        float values4[4] = {x, y, 0, 0};
        std::uint8_t bytes[20]{};
        std::memcpy(bytes, values4, 16);
        std::memcpy(bytes + 16, &count, 4);
        f.engine.write_bytes(contents, std::vector<std::uint8_t>(bytes, bytes + sizeof(bytes)));
        return buffer;
    };
    const auto first = block(1.5f, 0, 0), even = block(0, 10.0f, 100), odd = block(0, 20.0f, 200);
    constexpr std::uint32_t threads = 8;
    const auto out = f.send(d, "newBufferWithLength:options:", {threads * 4, 0});
    static_cast<void>(f.send(encoder, "setArgumentBuffer:offset:", {arguments, 0}));
    static_cast<void>(f.send(encoder, "setBuffer:offset:atIndex:", {first, 0, 0}));
    static_cast<void>(f.send(encoder, "setBuffer:offset:atIndex:", {out, 0, 1}));
    static_cast<void>(f.send(encoder, "setBuffer:offset:atIndex:", {even, 0, 2}));
    static_cast<void>(f.send(encoder, "setBuffer:offset:atIndex:", {odd, 0, 3}));   // pair[1]
    const auto encoded = f.send(arguments, "contents");
    require(f.engine.read64(encoded + 24) == f.send(odd, "gpuAddress") && f.engine.read64(encoded) == f.send(first, "gpuAddress"),
            "the encoder writes device addresses at the member offsets");

    const auto pipeline = f.send(d, "newComputePipelineStateWithFunction:error:", {function, error});
    require(pipeline != 0, "compute pipeline");
    const auto table = f.send(f.cls("MTLVisibleFunctionTableDescriptor"), "visibleFunctionTableDescriptor");
    f.send(table, "setFunctionCount:", {7});
    const auto copy = f.send(table, "copy");
    f.send(table, "setFunctionCount:", {1});
    require(copy != table && f.send(copy, "functionCount") == 7, "visible function table descriptor copy");
    require(!f.send(d, "supportsFunctionPointers"), "supportsFunctionPointers stays NO without indirect callable dispatch");
    const auto handle = f.send(pipeline, "functionHandleWithFunction:", {function});
    const auto vft = f.send(pipeline, "newVisibleFunctionTableWithDescriptor:", {copy});
    require(handle != 0 && vft != 0 && f.send(vft, "gpuResourceID") != 0, "function handle and visible function table bookkeeping");
    f.send(vft, "setFunction:atIndex:", {handle, 0});
    f.send(vft, "release");
    const auto ift_desc = f.send(f.cls("MTLIntersectionFunctionTableDescriptor"), "intersectionFunctionTableDescriptor");
    f.send(ift_desc, "setFunctionCount:", {2});
    const auto ift = f.send(pipeline, "newIntersectionFunctionTableWithDescriptor:", {ift_desc});
    require(ift != 0 && f.send(ift, "gpuResourceID") != 0, "intersection function table bookkeeping");
    f.send(ift, "setOpaqueTriangleIntersectionFunctionWithSignature:atIndex:", {0, 0});
    f.send(ift, "release");
    // Argument encoder accepts compute pipeline / ICB / function table IDs, and
    // mesh ICB descriptors (drawMeshThreadgroups | drawMeshThreads = 128 | 256) succeed.
    const auto mesh_icb_desc = f.send(f.cls("MTLIndirectCommandBufferDescriptor"), "new");
    f.send(mesh_icb_desc, "setCommandTypes:", {128 | 256});
    const auto mesh_icb = f.send(d, "newIndirectCommandBufferWithDescriptor:maxCommandCount:options:", {mesh_icb_desc, 2, 0});
    require(mesh_icb != 0 && f.send(mesh_icb, "size") == 2, "mesh indirect command buffer allocation");
    require(f.send(mesh_icb, "allocatedSize") == 512, "mesh ICB allocatedSize uses 256-byte GPU slot stride");
    const auto mesh_icb_id = f.send(mesh_icb, "gpuResourceID");
    require(mesh_icb_id != 0 && mesh_icb_id != mesh_icb, "ICB gpuResourceID returns backing GPU buffer device address");
    const auto mcmd = f.send(mesh_icb, "indirectRenderCommandAtIndex:", {0});
    f.send(mcmd, "setObjectThreadgroupMemoryLength:atIndex:", {64, 0});
    f.send(mesh_icb, "release");
    f.send(mesh_icb_desc, "release");
    f.send(copy, "release");
    const auto queue = f.send(d, "newCommandQueue");
    const auto commands = f.send(queue, "commandBuffer");
    const auto compute = f.send(commands, "computeCommandEncoder");
    static_cast<void>(f.send(compute, "setComputePipelineState:", {pipeline}));
    static_cast<void>(f.send(compute, "setBuffer:offset:atIndex:", {arguments, 0, 0}));
    for (const auto used : {first, out, even, odd}) static_cast<void>(f.send(compute, "useResource:usage:", {used, 3}));
    const auto groups = f.block(24), size = f.block(24);
    f.engine.write64(groups, 1); f.engine.write64(groups + 8, 1); f.engine.write64(groups + 16, 1);
    f.engine.write64(size, threads); f.engine.write64(size + 8, 1); f.engine.write64(size + 16, 1);
    static_cast<void>(f.send(compute, "dispatchThreadgroups:threadsPerThreadgroup:", {groups, size}));
    static_cast<void>(f.send(compute, "endEncoding"));
    static_cast<void>(f.send(commands, "commit"));
    static_cast<void>(f.send(commands, "waitUntilCompleted"));
    require(f.send(commands, "status") == 4, "the dispatch completes");
    const auto results = f.send(out, "contents");
    for (std::uint32_t i = 0; i < threads; ++i) {
        const auto bits = static_cast<std::uint32_t>(f.engine.read64(results + 4 * i));
        float value;
        std::memcpy(&value, &bits, 4);
        const float want = (1.5f + (i & 1 ? 20.0f : 10.0f)) * 2.0f + (i & 1 ? 200.0f : 100.0f);
        require(value == want, "out[" + std::to_string(i) + "] = " + std::to_string(value) + ", expected " +
                                   std::to_string(want));
    }
}

// Pipeline reflection: MTLArgument and macOS 13's MTLBinding view of a
// kernel's buffer and integer texture.
void reflection(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const auto error = f.block(8);
    const auto library = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
kernel void reflected(device float* out [[buffer(2)]], texture2d<uint, access::read> counts [[texture(1)]],
                      uint2 gid [[thread_position_in_grid]]) {
    out[gid.x] = float(counts.read(gid).x);
}
)"), 0, error});
    require(library != 0, "reflection kernel compiles");
    const auto function = f.send(library, "newFunctionWithName:", {f.cf.string("reflected")});
    const auto out = f.block(8);
    // MTLPipelineOptionArgumentInfo | MTLPipelineOptionBufferTypeInfo
    const auto pipeline = f.send(d, "newComputePipelineStateWithFunction:options:reflection:error:", {function, 3, out, error});
    const auto reflected = f.engine.read64(out);
    require(pipeline != 0 && reflected != 0, "a pipeline with reflection");
    const auto bindings = f.send(reflected, "bindings");
    const auto arguments = f.send(reflected, "arguments");
    require(bindings == arguments && f.cf.length(bindings) == 2, "bindings and arguments list the buffer and the texture");
    bool buffer = false, texture = false;
    for (std::size_t i = 0; i < 2; ++i) {
        const auto binding = f.cf.element(bindings, i);
        const auto type = f.send(binding, "type");
        const auto name = f.cf.utf8(f.send(binding, "name"));
        require(f.send(binding, "isUsed") == 1 && f.send(binding, "isArgument") == 0, "used, not an argument buffer member");
        if (type == 0) buffer = name == "out" && f.send(binding, "index") == 2 && f.send(binding, "access") == 1;
        if (type == 2) texture = name == "counts" && f.send(binding, "index") == 1 && f.send(binding, "textureType") == 2 &&
                                 f.send(binding, "textureDataType") == 33;   // MTLDataTypeUInt
    }
    require(buffer && texture, "MTLBindingTypeBuffer out at 2 (read-write), MTLBindingTypeTexture counts at 1 (uint)");
}

// A precompiled library (newLibraryWithData:, ANGLE's built-in shaders) when
// the AIR translator and a dumped metallib are present (ALCHEMY_M2V_CAPI,
// ALCHEMY_M2V_TEST_LIBRARY; air_translator.hpp): its functions, function
// constants, and render and compute pipeline states. Without them the call
// fails explicitly, as Metal reports an unsupported library.
void precompiled(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const char* path = std::getenv("ALCHEMY_M2V_TEST_LIBRARY");
    std::vector<std::uint8_t> bytes;
    if (path && *path) {
        std::ifstream file(path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    }
    if (bytes.empty()) {
        // Any bytes: without a translator (or a library) the call fails.
        bytes = {'M', 'T', 'L', 'B', 0, 0, 0, 0};
    }
    // The file forms: a missing file is MTLLibraryErrorFileNotFound (6); the
    // test process's main bundle has no default.metallib.
    const auto file_error = f.block(8);
    f.engine.write64(file_error, 0);
    const auto from_file = f.send(d, "newLibraryWithFile:error:", {f.cf.string("/no/such/dir/default.metallib"), file_error});
    require(from_file == 0 && f.engine.read64(file_error) && f.send(f.engine.read64(file_error), "code") == 6,
            "newLibraryWithFile: of a missing file fails with MTLLibraryErrorFileNotFound");
    require(f.send(d, "newDefaultLibrary") == 0, "newDefaultLibrary without a default.metallib is nil");

    const auto source = f.block(bytes.size());
    f.engine.write_bytes(source, bytes);
    const auto data = f.call("/usr/lib/libSystem.B.dylib", "_dispatch_data_create", {source, bytes.size(), 0, 0});
    const auto error = f.block(8);
    const auto library = f.send(d, "newLibraryWithData:error:", {data, error});
    const bool translator = std::getenv("ALCHEMY_M2V_CAPI") && *std::getenv("ALCHEMY_M2V_CAPI") &&
                            std::filesystem::exists(std::getenv("ALCHEMY_M2V_CAPI"));
    if (!translator || !path || !*path) {
        const auto failure = f.engine.read64(error);
        require(library == 0 && failure && f.cf.utf8(f.send(failure, "domain")) == "MTLLibraryErrorDomain",
                "without the AIR translator and a library, newLibraryWithData: fails in MTLLibraryErrorDomain");
        std::cout << "  no AIR translator or dumped library: only the failure checked\n";
        return;
    }
    require(library != 0, "newLibraryWithData: through the AIR translator: " +
                              (f.engine.read64(error) ? f.cf.utf8(f.send(f.engine.read64(error), "localizedDescription")) : std::string()));
    require(f.cf.length(f.send(library, "functionNames")) == 40, "ANGLE's library has 40 functions");
    const auto missing = f.send(library, "newFunctionWithName:", {f.cf.string("noSuchFunction")});
    require(missing == 0, "an unknown function name gives nil");

    // Function constants: MTLFunctionConstantValues by index.
    const auto constants = make(f, "MTLFunctionConstantValues");
    const auto value = f.block(4);
    const auto set = [&](std::uint32_t bits, std::uint64_t type, std::uint64_t index) {
        f.engine.write64(value, bits);
        static_cast<void>(f.send(constants, "setConstantValue:type:atIndex:", {value, type, index}));
    };
    set(1, 33, 0);   // kNumColorOutputs: uint 1
    set(0, 53, 1);   // kPremultiplyAlpha: bool
    set(0, 53, 2);   // kUnmultiplyAlpha
    set(0, 53, 3);   // kTransformLinearToSrgb
    set(0, 29, 4);   // kSourceTextureType: int (2D)
    const auto vertex = f.send(library, "newFunctionWithName:", {f.cf.string("blitVS")});
    f.engine.write64(error, 0);
    const auto fragment = f.send(library, "newFunctionWithName:constantValues:error:", {f.cf.string("blitFloatFS"), constants, error});
    require(vertex != 0 && f.send(vertex, "functionType") == 1 && fragment != 0 && f.send(fragment, "functionType") == 2,
            "blitVS (vertex) and blitFloatFS (fragment, specialized)");
    require(f.cf.utf8(f.send(fragment, "name")) == "blitFloatFS", "a precompiled function's name");
    const auto unspecialized = f.send(library, "newFunctionWithName:constantValues:error:",
                                      {f.cf.string("convertIndexU16"), make(f, "MTLFunctionConstantValues"), error});
    require(unspecialized == 0 && f.engine.read64(error) != 0, "a required function constant without a value is an error");

    const auto descriptor = make(f, "MTLRenderPipelineDescriptor");
    static_cast<void>(f.send(descriptor, "setVertexFunction:", {vertex}));
    static_cast<void>(f.send(descriptor, "setFragmentFunction:", {fragment}));
    const auto color = f.send(f.send(descriptor, "colorAttachments"), "objectAtIndexedSubscript:", {0});
    static_cast<void>(f.send(color, "setPixelFormat:", {70}));   // RGBA8Unorm
    f.engine.write64(error, 0);
    const auto render_refl_out = f.block(8);
    f.engine.write64(render_refl_out, 0);
    const auto render = f.send(d, "newRenderPipelineStateWithDescriptor:options:reflection:error:",
                               {descriptor, 3, render_refl_out, error});
    require(render != 0, "a render pipeline state of precompiled functions: " +
                             (f.engine.read64(error) ? f.cf.utf8(f.send(f.engine.read64(error), "localizedDescription")) : std::string()));
    require(f.engine.read64(render_refl_out) != 0, "precompiled render pipeline synthesizes MTLRenderPipelineReflection");
    require(f.send(render, "supportIndirectCommandBuffers") == 1, "precompiled render pipeline supports ICBs");

    const auto kernel = f.send(library, "newFunctionWithName:", {f.cf.string("generate2DMipmaps")});
    require(kernel != 0 && f.send(kernel, "functionType") == 3, "generate2DMipmaps (kernel)");
    f.engine.write64(error, 0);
    const auto compute_desc = make(f, "MTLComputePipelineDescriptor");
    static_cast<void>(f.send(compute_desc, "setComputeFunction:", {kernel}));
    static_cast<void>(f.send(compute_desc, "setThreadGroupSizeIsMultipleOfThreadExecutionWidth:", {1}));
    const auto compute_refl_out = f.block(8);
    f.engine.write64(compute_refl_out, 0);
    const auto compute = f.send(d, "newComputePipelineStateWithDescriptor:options:reflection:error:",
                                {compute_desc, 3, compute_refl_out, error});
    require(compute != 0 && f.send(compute, "maxTotalThreadsPerThreadgroup") >= 32 && f.send(compute, "threadExecutionWidth") == 32,
            "a compute pipeline state of a precompiled kernel answers its thread limits");
    require(f.engine.read64(compute_refl_out) != 0 && f.send(compute, "supportIndirectCommandBuffers") == 1,
            "precompiled compute pipeline synthesizes reflection and supports ICBs");
}

// MTLBinaryArchive: adding a compute pipeline creates it (into the device's
// pipeline cache), tile/mesh pipelines and functions are refused with
// MTLBinaryArchiveErrorCompilationFailure, serializeToURL: writes a file an
// archive made from that URL loads, and a missing file fails InvalidFile.
void archives(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const auto error = f.block(8);
    const auto library = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
kernel void archived(device uint* out [[buffer(0)]], uint i [[thread_position_in_grid]]) { out[i] = i * 3u; }
)"), 0, error});
    require(library != 0, "archive kernel compiles");
    const auto pipeline = make(f, "MTLComputePipelineDescriptor");
    static_cast<void>(f.send(pipeline, "setComputeFunction:", {f.send(library, "newFunctionWithName:", {f.cf.string("archived")})}));
    const auto empty = make(f, "MTLBinaryArchiveDescriptor");
    const auto archive = f.send(d, "newBinaryArchiveWithDescriptor:error:", {empty, error});
    require(archive != 0, "an empty archive");
    require(f.send(archive, "addComputePipelineFunctionsWithDescriptor:error:", {pipeline, error}) == 1, "a compute pipeline is added");
    f.engine.write64(error, 0);
    require(f.send(archive, "addMeshRenderPipelineFunctionsWithDescriptor:error:", {make(f, "MTLBinaryArchiveDescriptor"), error}) == 0,
            "a mesh pipeline is refused");
    const auto refusal = f.engine.read64(error);
    require(refusal != 0 && f.cf.utf8(f.send(refusal, "domain")) == "MTLBinaryArchiveDomain" && f.send(refusal, "code") == 3,
            "MTLBinaryArchiveDomain / CompilationFailure");
#ifdef _WIN32
    const auto pid = _getpid();
#else
    const auto pid = getpid();
#endif
    const auto host = std::filesystem::weakly_canonical(std::filesystem::temp_directory_path()) /
                      ("alchemy_metal_archive_" + std::to_string(pid) + ".bin");
    std::filesystem::remove(host);
    // The guest path of the host file: as is without a mapping, else
    // /Volumes/<drive>/<rest>, checked against the mapping.
    std::string guest = host.generic_string();
    if (f.process.map_guest_path && !host.root_name().empty()) {
        const auto drive = host.root_name().string();
        guest = "/Volumes/" + drive.substr(0, 1) + "/" + host.relative_path().generic_string();
        std::error_code ignored;
        if (std::filesystem::weakly_canonical(f.process.map_guest_path(guest), ignored) != host) {
            std::cout << "  " << guest << " does not map to " << host.string() << ": file round trip skipped\n";
            return;
        }
    }
    const auto url = f.send(f.cls("NSURL"), "fileURLWithPath:isDirectory:", {f.cf.string(guest), 0});
    require(f.send(archive, "serializeToURL:error:", {url, error}) == 1 && std::filesystem::file_size(host) > 25,
            "serializeToURL: writes the archive file");
    const auto loading = make(f, "MTLBinaryArchiveDescriptor");
    static_cast<void>(f.send(loading, "setUrl:", {url}));
    require(f.send(d, "newBinaryArchiveWithDescriptor:error:", {loading, error}) != 0, "the written archive loads");
    std::filesystem::remove(host);
    f.engine.write64(error, 0);
    require(f.send(d, "newBinaryArchiveWithDescriptor:error:", {loading, error}) == 0 && f.engine.read64(error) != 0 &&
                f.send(f.engine.read64(error), "code") == 1,
            "a missing archive file fails with MTLBinaryArchiveErrorInvalidFile");
}

// Tier 2 argument buffers: an encoder made from a function's argument
// buffer of a texture, a sampler and a buffer writes the texture's and the
// sampler's gpuResourceID (bindless slots) and the buffer's address at the
// members' offsets; one made from MTLArgumentDescriptors lays a texture out
// the same way.
void tier2_arguments(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    if (f.send(d, "argumentBuffersSupport") != 1) { std::cout << "  argumentBuffersSupport is Tier1: skipped\n"; return; }
    const auto error = f.block(8);
    const auto library = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
struct Material { texture2d<float> image [[id(0)]]; sampler nearest [[id(1)]]; device float* out [[id(2)]]; };
kernel void tier2(constant Material& m [[buffer(0)]], uint i [[thread_position_in_grid]]) {
    m.out[i] = m.image.sample(m.nearest, float2(0.5), level(0)).x;
}
)"), 0, error});
    require(library != 0, "tier 2 kernel compiles");
    const auto function = f.send(library, "newFunctionWithName:", {f.cf.string("tier2")});
    const auto encoder = f.send(function, "newArgumentEncoderWithBufferIndex:", {0});
    require(encoder != 0 && f.send(encoder, "encodedLength") == 24, "a 24-byte argument buffer (three 8-byte members)");
    const auto arguments = f.send(d, "newBufferWithLength:options:", {24, 0});
    static_cast<void>(f.send(encoder, "setArgumentBuffer:offset:", {arguments, 0}));
    const auto texture_descriptor = make(f, "MTLTextureDescriptor");
    static_cast<void>(f.send(texture_descriptor, "setWidth:", {4}));
    static_cast<void>(f.send(texture_descriptor, "setHeight:", {4}));
    const auto texture = f.send(d, "newTextureWithDescriptor:", {texture_descriptor});
    const auto sampler = f.send(d, "newSamplerStateWithDescriptor:", {make(f, "MTLSamplerDescriptor")});
    const auto out = f.send(d, "newBufferWithLength:options:", {64, 0});
    static_cast<void>(f.send(encoder, "setTexture:atIndex:", {texture, 0}));
    static_cast<void>(f.send(encoder, "setSamplerState:atIndex:", {sampler, 1}));
    static_cast<void>(f.send(encoder, "setBuffer:offset:atIndex:", {out, 0, 2}));
    const auto contents = f.send(arguments, "contents");
    const auto texture_id = f.send(texture, "gpuResourceID"), sampler_id = f.send(sampler, "gpuResourceID");
    require(texture_id != 0 && sampler_id != 0, "the texture and the sampler have MTLResourceIDs");
    require(f.engine.read64(contents) == texture_id && f.engine.read64(contents + 8) == sampler_id &&
                f.engine.read64(contents + 16) == f.send(out, "gpuAddress"),
            "setTexture:/setSamplerState:/setBuffer: write the resource IDs and the address");
    // MTLArgumentDescriptor: a texture member is an 8-byte MTLResourceID too.
    const auto texture_argument = make(f, "MTLArgumentDescriptor");
    static_cast<void>(f.send(texture_argument, "setDataType:", {58}));   // MTLDataTypeTexture
    static_cast<void>(f.send(texture_argument, "setIndex:", {0}));
    const std::array<Address, 1> descriptors{texture_argument};
    const auto by_descriptor = f.send(d, "newArgumentEncoderWithArguments:", {f.cf.array(descriptors)});
    require(by_descriptor != 0 && f.send(by_descriptor, "encodedLength") == 8, "an MTLArgumentDescriptor texture takes 8 bytes");
    static_cast<void>(f.send(by_descriptor, "setArgumentBuffer:offset:", {arguments, 0}));
    static_cast<void>(f.send(by_descriptor, "setTexture:atIndex:", {texture, 0}));
    require(f.engine.read64(contents) == texture_id, "the descriptor-made encoder writes the same ID");
    for (const auto object : {encoder, by_descriptor, arguments, texture, sampler, out, function, library})
        static_cast<void>(f.send(object, "release"));
}

// Documented refusals: a dynamic library (supportsDynamicLibraries is NO)
// fails with MTLLibraryErrorUnsupported, and a texture of a pixel format the
// device has no format for (ASTC) is nil.
void refusals(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    const auto error = f.block(8);
    const auto options = make(f, "MTLCompileOptions");
    static_cast<void>(f.send(options, "setLibraryType:", {1}));   // MTLLibraryTypeDynamic
    const auto library = f.send(d, "newLibraryWithSource:options:error:",
                                {f.cf.string("kernel void k(device uint* p [[buffer(0)]]) { p[0] = 1; }\n"), options, error});
    require(library == 0 && f.engine.read64(error) != 0 && f.send(f.engine.read64(error), "code") == 1,
            "a dynamic library fails with MTLLibraryErrorUnsupported");
    require(!f.send(d, "supportsDynamicLibraries"), "unsupported dynamic linking must not be advertised");
    for (const auto* selector : {"newDynamicLibrary:error:", "newDynamicLibraryWithURL:error:"}) {
        f.engine.write64(error, 0);
        require(!f.send(d, selector, {0, error}), "cannot create a dynamic library");
        const auto failure = f.engine.read64(error);
        require(failure && f.cf.utf8(f.send(failure, "domain")) == "MTLDynamicLibraryDomain" &&
                    f.send(failure, "code") == 5, "MTLDynamicLibraryErrorUnsupported");
    }
    const auto descriptor = make(f, "MTLTextureDescriptor");
    static_cast<void>(f.send(descriptor, "setPixelFormat:", {204}));   // MTLPixelFormatASTC_4x4_LDR
    static_cast<void>(f.send(descriptor, "setWidth:", {16}));
    static_cast<void>(f.send(descriptor, "setHeight:", {16}));
    require(f.send(d, "newTextureWithDescriptor:", {descriptor}) == 0, "an ASTC texture is nil");
    // Tile and mesh render pipelines: nil with an MTLLibraryErrorDomain error.
    for (const auto* selector : {"newRenderPipelineStateWithTileDescriptor:options:reflection:error:",
                                 "newRenderPipelineStateWithMeshDescriptor:options:reflection:error:"}) {
        f.engine.write64(error, 0);
        require(f.send(d, selector, {0, 0, 0, error}) == 0 && f.engine.read64(error) != 0 &&
                    f.send(f.engine.read64(error), "code") == 1,
                std::string(selector) + " refuses with an error");
    }
}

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

// Asynchronous library and compute pipeline compilation via completionHandler: runs off-thread
// and delivers valid ObjC library/pipeline/reflection objects on the completion thread.
void async_compilation(Fixture& f) {
    const auto d = device(f);
    if (!d) { std::cout << "  no Metal device (no Vulkan 1.3 GPU): skipped\n"; return; }
    static std::atomic<Address> async_lib{0}, async_lib_err{0};
    static std::atomic<bool> lib_done{false};
    async_lib = 0; async_lib_err = 0; lib_done = false;
    const auto lib_block = global_block(f, "_alchemy_test_async_lib_cb", [&f](transmute::CpuState& s, transmute::GuestMemory&) {
        async_lib = s.x[1] ? f.send(s.x[1], "retain") : 0;
        async_lib_err = s.x[2];
        lib_done = true;
    });
    const auto source = f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
kernel void add_ten(device uint* out [[buffer(0)]]) { out[0] = 32u + 10u; }
)");
    static_cast<void>(f.send(d, "newLibraryWithSource:options:completionHandler:", {source, 0, lib_block}));
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!lib_done.load() && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(lib_done.load() && async_lib.load() != 0 && async_lib_err.load() == 0,
            "async newLibraryWithSource:options:completionHandler: succeeds");
    const auto fn = f.send(async_lib.load(), "newFunctionWithName:", {f.cf.string("add_ten")});
    require(fn != 0, "async library yields kernel function");

    static std::atomic<Address> async_pipe{0}, async_refl{0}, async_pipe_err{0};
    static std::atomic<bool> pipe_done{false};
    async_pipe = 0; async_refl = 0; async_pipe_err = 0; pipe_done = false;
    const auto pipe_block = global_block(f, "_alchemy_test_async_pipe_cb", [&f](transmute::CpuState& s, transmute::GuestMemory&) {
        async_pipe = s.x[1] ? f.send(s.x[1], "retain") : 0;
        async_refl = s.x[2] ? f.send(s.x[2], "retain") : 0;
        async_pipe_err = s.x[3];
        pipe_done = true;
    });
    static_cast<void>(f.send(d, "newComputePipelineStateWithFunction:options:completionHandler:", {fn, 3, pipe_block}));
    const auto pipe_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!pipe_done.load() && std::chrono::steady_clock::now() < pipe_deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    require(pipe_done.load() && async_pipe.load() != 0 && async_refl.load() != 0 && async_pipe_err.load() == 0,
            "async newComputePipelineStateWithFunction:options:completionHandler: produces pipeline and reflection");

    // Dispatch the asynchronously compiled pipeline and verify its output.
    const auto out = f.send(d, "newBufferWithLength:options:", {16, 0});
    const auto queue = f.send(d, "newCommandQueue");
    const auto cb = f.send(queue, "commandBuffer");
    const auto enc = f.send(cb, "computeCommandEncoder");
    static_cast<void>(f.send(enc, "setComputePipelineState:", {async_pipe.load()}));
    static_cast<void>(f.send(enc, "setBuffer:offset:atIndex:", {out, 0, 0}));
    const auto one = f.block(24);
    f.engine.write64(one, 1); f.engine.write64(one + 8, 1); f.engine.write64(one + 16, 1);
    static_cast<void>(f.send(enc, "dispatchThreadgroups:threadsPerThreadgroup:", {one, one}));
    static_cast<void>(f.send(enc, "endEncoding"));
    static_cast<void>(f.send(cb, "commit"));
    static_cast<void>(f.send(cb, "waitUntilCompleted"));
    require(f.send(cb, "status") == 4 && f.engine.read32(f.send(out, "contents")) == 42,
            "asynchronously compiled pipeline executes correctly");
    for (const auto o : {queue, out, async_refl.load(), async_pipe.load(), fn, async_lib.load()})
        static_cast<void>(f.send(o, "release"));

    // Post-tessellation vertex function patchType / patchControlPointCount.
    const auto patch_err = f.block(8);
    f.engine.write64(patch_err, 0);
    const auto patch_lib = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
struct CP { float4 pos [[attribute(0)]]; };
struct PatchIn { patch_control_point<CP> cp; };
[[patch(quad, 4)]] vertex float4 patch_vs(PatchIn in [[stage_in]], float2 uv [[position_in_patch]]) {
    return in.cp[0].pos * (1.0f - uv.x) + in.cp[1].pos * uv.x;
}
)"), 0, patch_err});
    require(patch_lib != 0, "patch vertex function compiles");
    const auto patch_fn = f.send(patch_lib, "newFunctionWithName:", {f.cf.string("patch_vs")});
    require(patch_fn != 0 && f.send(patch_fn, "patchType") == 2 && f.send(patch_fn, "patchControlPointCount") == 4,
            "MTLFunction reports patchType=Quad(2) and patchControlPointCount=4");
    for (const auto o : {patch_fn, patch_lib}) static_cast<void>(f.send(o, "release"));

    // MTLFunction.functionConstantsDictionary returns MTLFunctionConstant entries with Apple MTLDataType values.
    const auto fc_err = f.block(8);
    f.engine.write64(fc_err, 0);
    const auto fc_lib = f.send(d, "newLibraryWithSource:options:error:", {f.cf.string(R"(
#include <metal_stdlib>
using namespace metal;
constant bool kFlag [[function_constant(1)]];
constant uint kScale [[function_constant(7)]];
kernel void fc_main(device uint* out [[buffer(0)]]) { out[0] = kFlag ? kScale : 0u; }
)"), 0, fc_err});
    require(fc_lib != 0, "function constant kernel compiles");
    const auto fc_fn = f.send(fc_lib, "newFunctionWithName:", {f.cf.string("fc_main")});
    const auto fc_dict = f.send(fc_fn, "functionConstantsDictionary");
    require(fc_dict != 0 && f.send(fc_dict, "count") == 2, "functionConstantsDictionary contains both function constants");
    const auto c_flag = f.send(fc_dict, "objectForKey:", {f.cf.string("kFlag")});
    const auto c_scale = f.send(fc_dict, "objectForKey:", {f.cf.string("kScale")});
    require(c_flag != 0 && f.send(c_flag, "index") == 1 && f.send(c_flag, "type") == 53 /* MTLDataTypeBool */ &&
                f.send(c_flag, "required") == 1,
            "kFlag reports index=1, MTLDataTypeBool(53), required=YES");
    require(c_scale != 0 && f.send(c_scale, "index") == 7 && f.send(c_scale, "type") == 33 /* MTLDataTypeUInt */ &&
                f.send(c_scale, "required") == 1,
            "kScale reports index=7, MTLDataTypeUInt(33), required=YES");
    for (const auto o : {fc_fn, fc_lib}) static_cast<void>(f.send(o, "release"));
}

} // namespace

int main() {
    return run("metal libraries", {{"libraries and argument buffers", libraries}, {"reflection", reflection},
                                    {"precompiled libraries", precompiled}, {"binary archives", archives},
                                    {"refusals", refusals}, {"tier 2 argument buffers", tier2_arguments},
                                    {"async compilation", async_compilation}});
}
