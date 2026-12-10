#include <metal_stdlib>
#include <metal_mesh>

using namespace metal;

struct MeshPayload {
    float3 offset;
    uint color_id;
};

struct MeshVertex {
    float4 pos [[position]];
    float2 uv;
};

struct MeshPrim {
    float4 color;
    uint prim_id [[flat]];
};

using TriMesh = metal::mesh<MeshVertex, MeshPrim, 3, 1, topology::triangle>;

[[object]] void obj_main(object_data MeshPayload& payload [[payload]],
                         mesh_grid_properties mgp,
                         constant float4& params [[buffer(0)]],
                         uint tid [[thread_index_in_threadgroup]]) {
    if (tid == 0u) {
        payload.offset = params.xyz;
        payload.color_id = uint(params.w);
        mgp.set_threadgroups_per_grid(uint3(1u, 1u, 1u));
    }
}

[[mesh]] void mesh_main(TriMesh out_mesh,
                        const object_data MeshPayload& payload [[payload]],
                        uint tid [[thread_index_in_threadgroup]]) {
    if (tid == 0u) {
        out_mesh.set_primitive_count(1u);
        MeshVertex v0;
        v0.pos = float4(payload.offset + float3(-0.5f, -0.5f, 0.0f), 1.0f);
        v0.uv = float2(0.0f, 0.0f);
        out_mesh.set_vertex(0u, v0);

        MeshVertex v1;
        v1.pos = float4(payload.offset + float3(0.5f, -0.5f, 0.0f), 1.0f);
        v1.uv = float2(1.0f, 0.0f);
        out_mesh.set_vertex(1u, v1);

        MeshVertex v2;
        v2.pos = float4(payload.offset + float3(0.0f, 0.5f, 0.0f), 1.0f);
        v2.uv = float2(0.5f, 1.0f);
        out_mesh.set_vertex(2u, v2);

        MeshPrim p;
        p.color = float4(0.25f, 0.75f, 1.0f, 1.0f);
        p.prim_id = payload.color_id;
        out_mesh.set_primitive(0u, p);

        out_mesh.set_index(0u, 0u);
        out_mesh.set_index(1u, 1u);
        out_mesh.set_index(2u, 2u);
    }
}

struct FragIn {
    float4 pos [[position]];
    float2 uv;
    float4 color [[flat]];
    uint prim_id [[flat]];
};

fragment float4 mesh_frag(FragIn in [[stage_in]]) {
    return in.color * float4(in.uv, float(in.prim_id & 1u), 1.0f);
}
