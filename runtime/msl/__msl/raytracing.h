// Alchemy metal_stdlib: inline ray tracing (<metal_raytracing>, MSL 2.3+ / Metal 3)
// lowered to SPV_KHR_ray_query (VK_KHR_acceleration_structure + VK_KHR_ray_query).
// Project-authored (MIT).
#pragma once

namespace metal {
namespace raytracing {

enum class intersection_type : uint {
    none = 0,
    triangle = 1,
    bounding_box = 2,
};

enum class triangle_cull_mode : uint {
    none = 0,
    front = 1,
    back = 2,
};

enum class opacity_cull_mode : uint {
    none = 0,
    opaque = 1,
    non_opaque = 2,
};

enum class forced_opacity : uint {
    none = 0,
    opaque = 1,
    non_opaque = 2,
};
using geometry_opacity = forced_opacity;

enum class geometry_type : uint {
    none = 0,
    triangle = 1,
    bounding_box = 2,
    all = 3,
};

struct triangle_data {};
struct instancing {};
struct world_space_data {};
struct primitive_motion {};
struct instance_motion {};
struct extended_limits {};

struct ray {
    float3 origin;
    float3 direction;
    float min_distance;
    float max_distance;

    ray() : origin(0.0f), direction(0.0f, 0.0f, 1.0f), min_distance(0.0f), max_distance(INFINITY) {}
    ray(float3 o, float3 d, float min_d = 0.0f, float max_d = INFINITY)
        : origin(o), direction(d), min_distance(min_d), max_distance(max_d) {}
};

struct intersection_params {
    uint __flags{0u};

    void accept_any_intersection(bool accept) {
        if (accept) __flags |= 0x4u;   // TerminateOnFirstHitKHR
        else __flags &= ~0x4u;
    }
    void force_opacity(geometry_opacity opacity) {
        __flags &= ~0x3u;
        if (opacity == geometry_opacity::opaque) __flags |= 0x1u;        // OpaqueKHR
        else if (opacity == geometry_opacity::non_opaque) __flags |= 0x2u; // NoOpaqueKHR
    }
    void set_triangle_cull_mode(triangle_cull_mode mode) {
        __flags &= ~0x30u;
        if (mode == triangle_cull_mode::back) __flags |= 0x10u;       // CullBackFacingTrianglesKHR
        else if (mode == triangle_cull_mode::front) __flags |= 0x20u; // CullFrontFacingTrianglesKHR
    }
    void set_opacity_cull_mode(opacity_cull_mode mode) {
        __flags &= ~0xc0u;
        if (mode == opacity_cull_mode::opaque) __flags |= 0x40u;          // CullOpaqueKHR
        else if (mode == opacity_cull_mode::non_opaque) __flags |= 0x80u; // CullNoOpaqueKHR
    }
    void set_geometry_cull_mode(geometry_type mode) {
        __flags &= ~0x300u;
        if (mode == geometry_type::triangle) __flags |= 0x100u;           // SkipTrianglesKHR
        else if (mode == geometry_type::bounding_box) __flags |= 0x200u;  // SkipAABBsKHR
    }
};

template<typename... Tags>
struct alignas(8) acceleration_structure {
    uint __h{0u};
    uint __hi{0u};
};

using primitive_acceleration_structure = acceleration_structure<>;
using instance_acceleration_structure = acceleration_structure<instancing>;

template<typename... Tags>
struct intersection_result {
    intersection_type type{intersection_type::none};
    float distance{0.0f};
    uint primitive_id{0u};
    uint geometry_id{0u};
    float2 triangle_barycentric_coord{0.0f, 0.0f};
    bool triangle_front_facing{false};
    uint instance_id{0u};
    uint user_instance_id{0u};
    float4x3 object_to_world_transform{};
    float4x3 world_to_object_transform{};
};

template<typename... Tags>
struct intersector {
    using result_type = intersection_result<Tags...>;
    uint __flags{0u};

    void accept_any_intersection(bool accept) {
        if (accept) __flags |= 0x4u;
        else __flags &= ~0x4u;
    }
    void force_opacity(geometry_opacity opacity) {
        __flags &= ~0x3u;
        if (opacity == geometry_opacity::opaque) __flags |= 0x1u;
        else if (opacity == geometry_opacity::non_opaque) __flags |= 0x2u;
    }
    void assume_geometry_type(geometry_type) {}
    void set_triangle_cull_mode(triangle_cull_mode mode) {
        __flags &= ~0x30u;
        if (mode == triangle_cull_mode::back) __flags |= 0x10u;
        else if (mode == triangle_cull_mode::front) __flags |= 0x20u;
    }
    void set_opacity_cull_mode(opacity_cull_mode mode) {
        __flags &= ~0xc0u;
        if (mode == opacity_cull_mode::opaque) __flags |= 0x40u;
        else if (mode == opacity_cull_mode::non_opaque) __flags |= 0x80u;
    }
    void set_geometry_cull_mode(geometry_type mode) {
        __flags &= ~0x300u;
        if (mode == geometry_type::triangle) __flags |= 0x100u;
        else if (mode == geometry_type::bounding_box) __flags |= 0x200u;
    }

    template<typename... AccelTags>
    result_type intersect(ray r, acceleration_structure<AccelTags...> accel, uint mask = 0xffu) const {
        return __trace(r, accel, __flags, mask);
    }

    template<typename... AccelTags>
    result_type intersect(ray r, acceleration_structure<AccelTags...> accel, intersection_params params,
                          uint mask = 0xffu) const {
        return __trace(r, accel, __flags | params.__flags, mask);
    }

private:
    template<typename... AccelTags>
    static result_type __trace(ray r, acceleration_structure<AccelTags...> accel, uint flags, uint mask) {
        __msl_rq_init(0u, accel.__h, flags, mask, r.origin.v, r.min_distance, r.direction.v, r.max_distance);
        while (__msl_rq_proceed(0u)) {
            if (__msl_rq_candidate_type(0u) == 0u) __msl_rq_confirm(0u);
        }
        result_type out;
        const uint ty = __msl_rq_type(0u);
        out.type = ty == 1u ? intersection_type::triangle
                 : ty == 2u ? intersection_type::bounding_box
                            : intersection_type::none;
        if (ty != 0u) {
            out.distance = __msl_rq_t(0u);
            out.primitive_id = __msl_rq_prim_id(0u);
            out.geometry_id = __msl_rq_geom_id(0u);
            out.triangle_barycentric_coord = float2(__msl_rq_bary(0u));
            out.triangle_front_facing = __msl_rq_front_face(0u);
            out.instance_id = __msl_rq_inst_id(0u);
            out.user_instance_id = __msl_rq_inst_custom_id(0u);
            out.object_to_world_transform = float4x3(
                float3(__msl_rq_obj_to_world_col(0u, 0u)),
                float3(__msl_rq_obj_to_world_col(0u, 1u)),
                float3(__msl_rq_obj_to_world_col(0u, 2u)),
                float3(__msl_rq_obj_to_world_col(0u, 3u)));
            out.world_to_object_transform = float4x3(
                float3(__msl_rq_world_to_obj_col(0u, 0u)),
                float3(__msl_rq_world_to_obj_col(0u, 1u)),
                float3(__msl_rq_world_to_obj_col(0u, 2u)),
                float3(__msl_rq_world_to_obj_col(0u, 3u)));
        }
        return out;
    }
};

template<typename... Tags>
struct intersection_query {
    uint __slot;

    intersection_query(uint slot = __builtin_LINE()) : __slot(slot) {}

    template<typename... AccelTags>
    intersection_query(ray r, acceleration_structure<AccelTags...> accel, intersection_params params = {},
                       uint mask = 0xffu, uint slot = __builtin_LINE()) : __slot(slot) {
        reset(r, accel, params, mask);
    }

    template<typename... AccelTags>
    void reset(ray r, acceleration_structure<AccelTags...> accel, intersection_params params = {},
               uint mask = 0xffu) {
        __msl_rq_init(__slot, accel.__h, params.__flags, mask, r.origin.v, r.min_distance, r.direction.v, r.max_distance);
    }

    bool next() { return __msl_rq_proceed(__slot); }
    void abort() { __msl_rq_terminate(__slot); }
    void commit_triangle_intersection() { __msl_rq_confirm(__slot); }
    void commit_bounding_box_intersection(float distance) { __msl_rq_generate_intersection(__slot, distance); }

    intersection_type get_candidate_intersection_type() const {
        return __msl_rq_candidate_type(__slot) == 0u ? intersection_type::triangle : intersection_type::bounding_box;
    }
    float get_candidate_triangle_distance() const { return __msl_rq_candidate_t(__slot); }
    float2 get_candidate_triangle_barycentric_coord() const { return float2(__msl_rq_candidate_bary(__slot)); }
    bool is_candidate_triangle_front_facing() const { return __msl_rq_candidate_front_face(__slot); }
    uint get_candidate_primitive_id() const { return __msl_rq_candidate_prim_id(__slot); }
    uint get_candidate_geometry_id() const { return __msl_rq_candidate_geom_id(__slot); }
    uint get_candidate_instance_id() const { return __msl_rq_candidate_inst_id(__slot); }
    uint get_candidate_user_instance_id() const { return __msl_rq_candidate_inst_custom_id(__slot); }

    intersection_type get_committed_intersection_type() const {
        const uint ty = __msl_rq_type(__slot);
        return ty == 1u ? intersection_type::triangle
             : ty == 2u ? intersection_type::bounding_box
                        : intersection_type::none;
    }
    float get_committed_distance() const { return __msl_rq_t(__slot); }
    float2 get_committed_triangle_barycentric_coord() const { return float2(__msl_rq_bary(__slot)); }
    bool is_committed_triangle_front_facing() const { return __msl_rq_front_face(__slot); }
    uint get_committed_primitive_id() const { return __msl_rq_prim_id(__slot); }
    uint get_committed_geometry_id() const { return __msl_rq_geom_id(__slot); }
    uint get_committed_instance_id() const { return __msl_rq_inst_id(__slot); }
    uint get_committed_user_instance_id() const { return __msl_rq_inst_custom_id(__slot); }
    float4x3 get_committed_object_to_world_transform() const {
        return float4x3(float3(__msl_rq_obj_to_world_col(__slot, 0u)),
                        float3(__msl_rq_obj_to_world_col(__slot, 1u)),
                        float3(__msl_rq_obj_to_world_col(__slot, 2u)),
                        float3(__msl_rq_obj_to_world_col(__slot, 3u)));
    }
    float4x3 get_committed_world_to_object_transform() const {
        return float4x3(float3(__msl_rq_world_to_obj_col(__slot, 0u)),
                        float3(__msl_rq_world_to_obj_col(__slot, 1u)),
                        float3(__msl_rq_world_to_obj_col(__slot, 2u)),
                        float3(__msl_rq_world_to_obj_col(__slot, 3u)));
    }
};

} // namespace raytracing
} // namespace metal
