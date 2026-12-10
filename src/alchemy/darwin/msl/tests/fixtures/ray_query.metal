#include <metal_stdlib>
#include <metal_raytracing>

using namespace metal;
using namespace metal::raytracing;

struct RayHit {
    float distance;
    float2 bary;
    uint prim_id;
    uint geom_id;
    uint inst_id;
    uint front_face;
    float3 world_origin;
};

kernel void trace_primary(instance_acceleration_structure accel [[buffer(0)]],
                          device RayHit* hits [[buffer(1)]],
                          constant float4& origin_min [[buffer(2)]],
                          uint gid [[thread_position_in_grid]]) {
    ray r;
    r.origin = origin_min.xyz + float3(float(gid), 0.0f, 0.0f);
    r.direction = float3(0.0f, 0.0f, -1.0f);
    r.min_distance = origin_min.w;
    r.max_distance = 100.0f;

    intersector<triangle_data, instancing> inter;
    inter.assume_geometry_type(geometry_type::triangle);
    inter.force_opacity(forced_opacity::opaque);
    inter.accept_any_intersection(false);

    auto res = inter.intersect(r, accel, 0xffu);
    RayHit out;
    if (res.type == intersection_type::triangle) {
        out.distance = res.distance;
        out.bary = res.triangle_barycentric_coord;
        out.prim_id = res.primitive_id;
        out.geom_id = res.geometry_id;
        out.inst_id = res.instance_id;
        out.front_face = res.triangle_front_facing ? 1u : 0u;
        out.world_origin = res.object_to_world_transform[3];
    } else {
        out.distance = -1.0f;
        out.bary = float2(0.0f);
        out.prim_id = 0u;
        out.geom_id = 0u;
        out.inst_id = 0u;
        out.front_face = 0u;
        out.world_origin = float3(0.0f);
    }
    hits[gid] = out;
}
