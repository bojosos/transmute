// The AIR translator through its C ABI (air_translator.hpp). The entry point
// types below are this file's own declarations of the ABI that
// external/m2v-capi documents; nothing of the translator is compiled in.
#include "alchemy/darwin/metal/air_translator.hpp"

#include "alchemy/host/gpu.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

namespace alchemy::metal::air {

namespace {

constexpr std::uint32_t abi_version = 1;

struct Api {
    std::uint32_t (*abi_version)();
    const char* (*last_error)();
    void (*string_free)(char*);
    DeviceHandle* (*device_create_vulkan)(PFN_vkGetInstanceProcAddr, void* instance, void* physical, std::uint32_t instance_api_version,
                                          const void* enabled_features, const char* const* extensions, std::uint32_t extension_count,
                                          const char* policy_json);
    char* (*device_json)(const DeviceHandle*);
    void (*device_destroy)(DeviceHandle*);
    LibraryHandle* (*library_parse)(const std::uint8_t*, std::size_t);
    char* (*library_json)(const LibraryHandle*);
    void (*library_destroy)(LibraryHandle*);
    PipelineHandle* (*pipeline_compile)(const DeviceHandle*, const LibraryHandle*, const char* descriptor_json);
    char* (*pipeline_json)(const PipelineHandle*);
    const std::uint32_t* (*pipeline_spirv)(const PipelineHandle*, std::uint32_t stage, std::size_t* words);
    const std::uint8_t* (*pipeline_constant_blob)(const PipelineHandle*, std::uint32_t stage, std::size_t* size);
    void (*pipeline_destroy)(PipelineHandle*);
    char* (*metal_enum_name)(const char* type_name, std::uint32_t raw);
    char* (*template_json)(const char* type_name);
    char* (*sampler_desc)(const DeviceHandle*, const char* descriptor_json, const char* use_json, std::int64_t image_format);
    char* (*bind_shape)(const char* state_json);
    PlanHandle* (*plan_create)(const PipelineHandle*, const DeviceHandle*, const char* state_json);
    char* (*plan_json)(const PlanHandle*);
    char* (*plan_dispatch)(const PlanHandle*, const char* state_json, const char* dispatch_json);
    char* (*plan_draw)(const PlanHandle*, const char* state_json, const char* draw_json);
    void (*plan_destroy)(PlanHandle*);
};

struct Loaded {
    Api api{};
    std::string error;   // empty: loaded
};

const Loaded& loaded() {
    static const Loaded result = [] {
        Loaded out;
        const auto resolve = [&out](auto& slot, const char* name) {
            if (!out.error.empty()) return;
            const auto entry = host::gpu::air_translator_symbol(name);
            if (!entry) {
                out.error = entry.error() == host::Error::not_found
#ifdef _WIN32
                                ? "no AIR translator (m2v_capi.dll; set ALCHEMY_M2V_CAPI or place it next to the executable)"
#else
                                ? "no AIR translator (libm2v_capi.so; set ALCHEMY_M2V_CAPI or place it next to the executable)"
#endif
                                : std::string("the AIR translator lacks ") + name;
                return;
            }
            slot = reinterpret_cast<std::remove_reference_t<decltype(slot)>>(*entry);
        };
        auto& a = out.api;
        resolve(a.abi_version, "m2v_abi_version");
        if (out.error.empty() && a.abi_version() != abi_version)
            out.error = "the AIR translator speaks ABI " + std::to_string(a.abi_version()) + ", not " + std::to_string(abi_version);
        resolve(a.last_error, "m2v_last_error");
        resolve(a.string_free, "m2v_string_free");
        resolve(a.device_create_vulkan, "m2v_device_create_vulkan");
        resolve(a.device_json, "m2v_device_json");
        resolve(a.device_destroy, "m2v_device_destroy");
        resolve(a.library_parse, "m2v_library_parse");
        resolve(a.library_json, "m2v_library_json");
        resolve(a.library_destroy, "m2v_library_destroy");
        resolve(a.pipeline_compile, "m2v_pipeline_compile");
        resolve(a.pipeline_json, "m2v_pipeline_json");
        resolve(a.pipeline_spirv, "m2v_pipeline_spirv");
        resolve(a.pipeline_constant_blob, "m2v_pipeline_constant_blob");
        resolve(a.pipeline_destroy, "m2v_pipeline_destroy");
        resolve(a.metal_enum_name, "m2v_metal_enum_name");
        resolve(a.template_json, "m2v_template");
        resolve(a.sampler_desc, "m2v_sampler_desc");
        resolve(a.bind_shape, "m2v_bind_shape");
        resolve(a.plan_create, "m2v_plan_create");
        resolve(a.plan_json, "m2v_plan_json");
        resolve(a.plan_dispatch, "m2v_plan_dispatch");
        resolve(a.plan_draw, "m2v_plan_draw");
        resolve(a.plan_destroy, "m2v_plan_destroy");
        return out;
    }();
    return result;
}

const Api& api() {
    const auto& l = loaded();
    if (!l.error.empty()) throw TranslatorError("unavailable", l.error);
    return l.api;
}

[[noreturn]] void fail(const Api& a, const char* call) {
    const char* text = a.last_error();
    try {
        const auto error = json::Value::parse(text ? text : "");
        const auto* kind = error["kind"].as_string();
        const auto* detail = error["detail"].as_string();
        throw TranslatorError(kind ? *kind : "internal", std::string(call) + ": " + (detail ? *detail : "no detail"));
    } catch (const std::runtime_error& e) {
        if (dynamic_cast<const TranslatorError*>(&e)) throw;
        throw TranslatorError("internal", std::string(call) + ": unreadable error");
    }
}

// Takes a string the translator returned: parsed, then freed.
json::Value take(const Api& a, char* text, const char* call) {
    if (!text) fail(a, call);
    std::string copy(text);
    a.string_free(text);
    return json::Value::parse(copy);
}

} // namespace

bool available(std::string* reason) {
    const auto& l = loaded();
    if (reason) *reason = l.error;
    return l.error.empty();
}

// ---- device --------------------------------------------------------------------------

TranslatorDevice::TranslatorDevice(Device& device) {
    const auto& a = api();
    // The feature chain vkCreateDevice was given (device.cpp), rebuilt from
    // what the Device records.
    VkPhysicalDeviceFeatures2 enabled{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2};
    enabled.features = device.features10;
    auto v11 = device.features11;
    auto v12 = device.features12;
    auto v13 = device.features13;
    VkPhysicalDeviceFragmentShaderBarycentricFeaturesKHR barycentric{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FRAGMENT_SHADER_BARYCENTRIC_FEATURES_KHR};
    VkPhysicalDevicePrimitiveTopologyListRestartFeaturesEXT restart{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRIMITIVE_TOPOLOGY_LIST_RESTART_FEATURES_EXT};
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
    VkPhysicalDeviceDynamicRenderingLocalReadFeaturesKHR local_read{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DYNAMIC_RENDERING_LOCAL_READ_FEATURES_KHR};
#endif
    VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divisor{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR};
#ifdef VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME
    VkPhysicalDeviceShaderAtomicFloatFeaturesEXT atomic_float{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_ATOMIC_FLOAT_FEATURES_EXT};
#endif
#if defined(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && defined(VK_KHR_RAY_QUERY_EXTENSION_NAME)
    VkPhysicalDeviceAccelerationStructureFeaturesKHR accel{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR};
    VkPhysicalDeviceRayQueryFeaturesKHR rq{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR};
#endif
#ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
    VkPhysicalDeviceMeshShaderFeaturesEXT mesh{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MESH_SHADER_FEATURES_EXT};
#endif
    enabled.pNext = &v11;
    v11.pNext = &v12;
    v12.pNext = &v13;
    v13.pNext = nullptr;
    void** tail = &v13.pNext;
    if (device.has_device_extension(VK_KHR_FRAGMENT_SHADER_BARYCENTRIC_EXTENSION_NAME)) {
        barycentric.fragmentShaderBarycentric = device.fragment_shader_barycentric;
        *tail = &barycentric; tail = &barycentric.pNext;
    }
    if (device.has_device_extension(VK_EXT_PRIMITIVE_TOPOLOGY_LIST_RESTART_EXTENSION_NAME)) {
        restart.primitiveTopologyListRestart = device.primitive_topology_list_restart;
        *tail = &restart; tail = &restart.pNext;
    }
#ifdef VK_KHR_DYNAMIC_RENDERING_LOCAL_READ_EXTENSION_NAME
    if (device.dynamic_rendering_local_read) {
        local_read.dynamicRenderingLocalRead = VK_TRUE;
        *tail = &local_read; tail = &local_read.pNext;
    }
#endif
    if (device.vertex_attribute_divisor) {
        divisor.vertexAttributeInstanceRateDivisor = VK_TRUE;
        *tail = &divisor; tail = &divisor.pNext;
    }
#ifdef VK_EXT_SHADER_ATOMIC_FLOAT_EXTENSION_NAME
    if (device.shader_atomic_float) {
        atomic_float = device.shader_atomic_float_features;
        atomic_float.pNext = nullptr;
        *tail = &atomic_float; tail = &atomic_float.pNext;
    }
#endif
#if defined(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) && defined(VK_KHR_RAY_QUERY_EXTENSION_NAME)
    if (device.acceleration_structure && device.ray_query) {
        accel.accelerationStructure = VK_TRUE;
        rq.rayQuery = VK_TRUE;
        *tail = &accel; tail = &accel.pNext;
        *tail = &rq; tail = &rq.pNext;
    }
#endif
#ifdef VK_EXT_MESH_SHADER_EXTENSION_NAME
    if (device.mesh_shader) {
        mesh.taskShader = VK_TRUE;
        mesh.meshShader = VK_TRUE;
        *tail = &mesh; tail = &mesh.pNext;
    }
#endif
    std::vector<const char*> extensions;
    for (const auto& name : device.device_extensions) extensions.push_back(name.c_str());
    handle_ = a.device_create_vulkan(device.vk.vkGetInstanceProcAddr, device.instance, device.physical, VK_API_VERSION_1_3, &enabled,
                                     extensions.data(), static_cast<std::uint32_t>(extensions.size()), nullptr);
    if (!handle_) fail(a, "m2v_device_create_vulkan");
    try {
        info_ = take(a, a.device_json(handle_), "m2v_device_json");
    } catch (...) {
        a.device_destroy(handle_);
        throw;
    }
}

TranslatorDevice::~TranslatorDevice() {
    if (handle_) loaded().api.device_destroy(handle_);
}

const TranslatorDevice& TranslatorDevice::of(Device& device) {
    struct Holder {
        std::shared_ptr<TranslatorDevice> device;
        std::string kind, error;
        void cleanup() { device.reset(); }
    };
    auto& holder = device.extension<Holder>("air-translator", [&device] {
        auto made = std::make_shared<Holder>();
        try {
            made->device = std::make_shared<TranslatorDevice>(device);
        } catch (const TranslatorError& e) {
            made->kind = e.kind();
            made->error = e.what();
        }
        return made;
    });
    if (!holder.device) throw TranslatorError(holder.kind, holder.error);
    return *holder.device;
}

// ---- library -------------------------------------------------------------------------

namespace {

std::uint16_t read_le16(const std::uint8_t* p) noexcept {
    return static_cast<std::uint16_t>(p[0] | (static_cast<std::uint16_t>(p[1]) << 8));
}
std::uint32_t read_le32(const std::uint8_t* p) noexcept {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}
std::uint64_t read_le64(const std::uint8_t* p) noexcept {
    return static_cast<std::uint64_t>(read_le32(p)) | (static_cast<std::uint64_t>(read_le32(p + 4)) << 32);
}
void write_le16(std::vector<std::uint8_t>& out, std::uint16_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xffU));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xffU));
}
void write_le32(std::vector<std::uint8_t>& out, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xffU));
}
void write_le64(std::vector<std::uint8_t>& out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (8 * i)) & 0xffU));
}
void patch_le64(std::uint8_t* dst, std::uint64_t v) noexcept {
    for (int i = 0; i < 8; ++i) dst[i] = static_cast<std::uint8_t>((v >> (8 * i)) & 0xffU);
}

// Metal 1.x containers (e.g. SDL2's embedded MSL 1.1 library) omit the MDSZ
// (bitcode size) tag from function entries; bitcode sizes were implicit from
// adjacent OFFT bitcode offsets. Synthesize MDSZ before ENDT so m2v_capi can
// parse legacy libraries cleanly.
std::optional<std::vector<std::uint8_t>> normalize_legacy_metallib(std::span<const std::uint8_t> bytes) {
    if (bytes.size() < 88 || std::memcmp(bytes.data(), "MTLB", 4) != 0) return std::nullopt;
    const auto fl_off = read_le64(bytes.data() + 24);
    const auto fl_sz = read_le64(bytes.data() + 32);
    const auto pub_off = read_le64(bytes.data() + 40);
    const auto priv_off = read_le64(bytes.data() + 56);
    const auto bc_off = read_le64(bytes.data() + 72);
    const auto bc_sz = read_le64(bytes.data() + 80);
    if (fl_off < 88 || fl_off + 4 > bytes.size() || bc_off > bytes.size() || bc_sz > bytes.size() - bc_off)
        return std::nullopt;
    const auto nfuncs = read_le32(bytes.data() + fl_off);
    if (nfuncs == 0 || nfuncs > 65536) return std::nullopt;

    struct FuncEntry {
        std::size_t tags_off{};
        std::size_t tags_len{};
        std::uint64_t bc_rel{};
        bool has_mdsz{};
    };
    std::vector<FuncEntry> entries;
    entries.reserve(nfuncs);
    std::vector<std::uint64_t> offsets;
    offsets.reserve(nfuncs + 1);
    offsets.push_back(bc_sz);

    std::size_t pos = static_cast<std::size_t>(fl_off) + 4;
    bool any_missing_mdsz = false;
    for (std::uint32_t fi = 0; fi < nfuncs; ++fi) {
        if (pos + 8 > bytes.size()) return std::nullopt;
        const auto entry_sz = read_le32(bytes.data() + pos);
        if (entry_sz < 8 || entry_sz > bytes.size() - pos) return std::nullopt;
        const std::size_t tags_off = pos + 4;
        const std::size_t tags_len = entry_sz - 4;
        if (tags_len < 4 || std::memcmp(bytes.data() + tags_off + tags_len - 4, "ENDT", 4) != 0)
            return std::nullopt;

        bool has_offt = false, has_mdsz = false;
        std::uint64_t bc_rel = 0;
        std::uint16_t air_major = 2;
        std::size_t p = 0;
        while (p + 4 <= tags_len) {
            const auto* tag = bytes.data() + tags_off + p;
            if (std::memcmp(tag, "ENDT", 4) == 0) break;
            if (p + 6 > tags_len) return std::nullopt;
            const auto tlen = read_le16(tag + 4);
            if (p + 6 + tlen > tags_len) return std::nullopt;
            if (std::memcmp(tag, "OFFT", 4) == 0 && tlen >= 24) {
                bc_rel = read_le64(tag + 6 + 16);
                has_offt = true;
            } else if (std::memcmp(tag, "VERS", 4) == 0 && tlen >= 8) {
                air_major = read_le16(tag + 6);
            } else if (std::memcmp(tag, "MDSZ", 4) == 0) {
                has_mdsz = true;
            }
            p += 6 + tlen;
        }
        // m2v_capi only translates AIR 2.0+ (LLVM bitcode v2). Let AIR 1.x
        // (LLVM 3.x bitcode v1, e.g. SDL2's embedded MSL 1.1 library) fail
        // cleanly at newLibraryWithData:error: so callers can fall back to
        // OpenGL or MSL source compilation instead of failing at draw time.
        if (air_major < 2) return std::nullopt;
        if (!has_offt || bc_rel > bc_sz) return std::nullopt;
        if (!has_mdsz) any_missing_mdsz = true;
        entries.push_back({tags_off, tags_len, bc_rel, has_mdsz});
        offsets.push_back(bc_rel);
        pos += entry_sz;
    }
    if (!any_missing_mdsz) return std::nullopt;

    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());

    std::vector<std::uint8_t> new_entries;
    new_entries.reserve((pos - (static_cast<std::size_t>(fl_off) + 4)) + entries.size() * 14);
    for (const auto& e : entries) {
        if (e.has_mdsz) {
            write_le32(new_entries, static_cast<std::uint32_t>(4 + e.tags_len));
            new_entries.insert(new_entries.end(), bytes.begin() + static_cast<std::ptrdiff_t>(e.tags_off),
                               bytes.begin() + static_cast<std::ptrdiff_t>(e.tags_off + e.tags_len));
            continue;
        }
        const auto next_it = std::upper_bound(offsets.begin(), offsets.end(), e.bc_rel);
        const std::uint64_t next_rel = next_it != offsets.end() ? *next_it : bc_sz;
        const std::uint64_t mdsz = next_rel > e.bc_rel ? next_rel - e.bc_rel : 0;
        write_le32(new_entries, static_cast<std::uint32_t>(4 + e.tags_len + 14));
        new_entries.insert(new_entries.end(), bytes.begin() + static_cast<std::ptrdiff_t>(e.tags_off),
                           bytes.begin() + static_cast<std::ptrdiff_t>(e.tags_off + e.tags_len - 4));
        new_entries.insert(new_entries.end(), {'M', 'D', 'S', 'Z'});
        write_le16(new_entries, 8);
        write_le64(new_entries, mdsz);
        new_entries.insert(new_entries.end(), {'E', 'N', 'D', 'T'});
    }

    const std::size_t old_entries_len = pos - (static_cast<std::size_t>(fl_off) + 4);
    if (new_entries.size() < old_entries_len) return std::nullopt;
    const std::uint64_t delta = static_cast<std::uint64_t>(new_entries.size() - old_entries_len);

    std::vector<std::uint8_t> out;
    out.reserve(bytes.size() + static_cast<std::size_t>(delta));
    out.insert(out.end(), bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(fl_off + 4));
    out.insert(out.end(), new_entries.begin(), new_entries.end());
    out.insert(out.end(), bytes.begin() + static_cast<std::ptrdiff_t>(pos), bytes.end());

    patch_le64(out.data() + 16, static_cast<std::uint64_t>(out.size()));
    patch_le64(out.data() + 32, fl_sz + delta);
    if (pub_off >= pos) patch_le64(out.data() + 40, pub_off + delta);
    if (priv_off >= pos) patch_le64(out.data() + 56, priv_off + delta);
    if (bc_off >= pos) patch_le64(out.data() + 72, bc_off + delta);
    return out;
}

} // namespace

Library::Library(std::span<const std::uint8_t> bytes) {
    const auto& a = api();
    handle_ = a.library_parse(bytes.data(), bytes.size());
    if (!handle_) {
        if (const auto normalized = normalize_legacy_metallib(bytes))
            handle_ = a.library_parse(normalized->data(), normalized->size());
    }
    if (!handle_) fail(a, "m2v_library_parse");
    try {
        functions_ = take(a, a.library_json(handle_), "m2v_library_json");
    } catch (...) {
        a.library_destroy(handle_);
        throw;
    }
}

Library::~Library() {
    if (handle_) loaded().api.library_destroy(handle_);
}

const json::Value* Library::function(std::string_view name) const {
    for (const auto& f : functions_.items()) {
        const auto* n = f["name"].as_string();
        if (n && *n == name) return &f;
    }
    return nullptr;
}

// ---- pipeline ------------------------------------------------------------------------

Pipeline::Pipeline(const TranslatorDevice& device, const Library& library, const json::Value& descriptor) {
    const auto& a = api();
    handle_ = a.pipeline_compile(device.handle(), library.handle(), descriptor.dump().c_str());
    if (!handle_) fail(a, "m2v_pipeline_compile");
    try {
        info_ = take(a, a.pipeline_json(handle_), "m2v_pipeline_json");
    } catch (...) {
        a.pipeline_destroy(handle_);
        throw;
    }
}

Pipeline::~Pipeline() {
    if (handle_) loaded().api.pipeline_destroy(handle_);
}

bool Pipeline::compute() const {
    const auto* kind = info_["kind"].as_string();
    return kind && *kind == "compute";
}

std::span<const std::uint32_t> Pipeline::spirv(std::size_t stage) const {
    const auto& a = api();
    std::size_t words{};
    const auto* data = a.pipeline_spirv(handle_, static_cast<std::uint32_t>(stage), &words);
    if (!data) fail(a, "m2v_pipeline_spirv");
    return {data, words};
}

std::span<const std::uint8_t> Pipeline::constant_blob(std::size_t stage) const {
    const auto& a = api();
    std::size_t size{};
    const auto* data = a.pipeline_constant_blob(handle_, static_cast<std::uint32_t>(stage), &size);
    return data ? std::span<const std::uint8_t>(data, size) : std::span<const std::uint8_t>{};
}

// ---- plan ----------------------------------------------------------------------------

Plan::Plan(const Pipeline& pipeline, const TranslatorDevice& device, const json::Value& state) {
    const auto& a = api();
    handle_ = a.plan_create(pipeline.handle(), device.handle(), state.dump().c_str());
    if (!handle_) fail(a, "m2v_plan_create");
    try {
        info_ = take(a, a.plan_json(handle_), "m2v_plan_json");
    } catch (...) {
        a.plan_destroy(handle_);
        throw;
    }
}

Plan::~Plan() {
    if (handle_) loaded().api.plan_destroy(handle_);
}

json::Value Plan::dispatch(const json::Value& state, const json::Value& dispatch) const {
    const auto& a = api();
    return take(a, a.plan_dispatch(handle_, state.dump().c_str(), dispatch.dump().c_str()), "m2v_plan_dispatch");
}

json::Value Plan::draw(const json::Value& state, const json::Value& draw) const {
    const auto& a = api();
    return take(a, a.plan_draw(handle_, state.dump().c_str(), draw.dump().c_str()), "m2v_plan_draw");
}

json::Value metal_enum(const char* type, std::uint32_t raw) {
    static std::mutex mutex;
    static std::map<std::pair<std::string, std::uint32_t>, json::Value> cache;
    std::lock_guard lock(mutex);
    const auto key = std::make_pair(std::string(type), raw);
    if (const auto found = cache.find(key); found != cache.end()) return found->second;
    const auto& a = api();
    auto value = take(a, a.metal_enum_name(type, raw), "m2v_metal_enum_name");
    cache.emplace(key, value);
    return value;
}

json::Value template_of(const char* type) {
    const auto& a = api();
    return take(a, a.template_json(type), "m2v_template");
}

json::Value sampler_desc(const TranslatorDevice& device, const json::Value& descriptor, const json::Value& use,
                         std::int64_t image_format) {
    const auto& a = api();
    return take(a, a.sampler_desc(device.handle(), descriptor.dump().c_str(), use.dump().c_str(), image_format), "m2v_sampler_desc");
}

std::string bind_shape(const json::Value& state) {
    const auto& a = api();
    char* text = a.bind_shape(state.dump().c_str());
    if (!text) fail(a, "m2v_bind_shape");
    std::string out(text);
    a.string_free(text);
    return out;
}

} // namespace alchemy::metal::air
