// Alchemy metal_stdlib: Metal 3 mesh & object shader primitives (<metal_mesh>)
// lowered to SPV_EXT_mesh_shader (VK_EXT_mesh_shader).
// Project-authored (MIT).
#pragma once

namespace metal {

enum class topology : uint {
    point = 0,
    line = 1,
    triangle = 2,
};

struct mesh_grid_properties {
    void set_threadgroups_per_grid(uint3 size) const { __msl_object_set_grid(size.x, size.y, size.z); }
    void set_threadgroups_per_grid(uint2 size) const { __msl_object_set_grid(size.x, size.y, 1u); }
    void set_threadgroups_per_grid(uint size) const { __msl_object_set_grid(size, 1u, 1u); }
};

// Rewriter-generated traits map vertex and primitive output structs to
// __msl_mesh_pos / __msl_mesh_vout / __msl_mesh_pout calls.
template<typename T>
struct __mesh_vertex_writer {
    static void write(uint, const T&) {}
};

template<typename T>
struct __mesh_prim_writer {
    static void write(uint, const T&) {}
};

template<typename T> inline void __msl_mesh_v_field(uint location, uint vertex_index, T value) {
    using IO = __io<remove_cv_t<T>>;
    __msl_mesh_vout<typename IO::raw>(location, __io_sign<remove_cv_t<T>>::value, vertex_index, IO::unwrap(value));
}

template<typename T> inline void __msl_mesh_p_field(uint location, uint prim_index, T value) {
    using IO = __io<remove_cv_t<T>>;
    __msl_mesh_pout<typename IO::raw>(location, __io_sign<remove_cv_t<T>>::value, prim_index, IO::unwrap(value));
}

template<typename VertexType, typename PrimitiveType, size_t MaxVertices, size_t MaxPrimitives,
         topology Topology = topology::triangle>
struct mesh {
    static constexpr uint max_vertices = static_cast<uint>(MaxVertices);
    static constexpr uint max_primitives = static_cast<uint>(MaxPrimitives);
    static constexpr topology primitive_topology = Topology;

    void set_primitive_count(uint count) const {
        __msl_mesh_set_counts(max_vertices, count);
    }

    void set_index(uint index, uint vertex_index) const {
        if constexpr (Topology == topology::triangle) {
            __msl_mesh_set_index(index / 3u, index % 3u, vertex_index);
        } else if constexpr (Topology == topology::line) {
            __msl_mesh_set_index(index / 2u, index % 2u, vertex_index);
        } else {
            __msl_mesh_set_index(index, 0u, vertex_index);
        }
    }

    void set_vertex(uint index, const VertexType& vertex) const {
        __mesh_vertex_writer<remove_cv_t<VertexType>>::write(index, vertex);
    }

    template<typename P = PrimitiveType, typename = enable_if_t<!is_same_v<P, void>>>
    void set_primitive(uint index, const P& primitive) const {
        __mesh_prim_writer<remove_cv_t<P>>::write(index, primitive);
    }
};

} // namespace metal
