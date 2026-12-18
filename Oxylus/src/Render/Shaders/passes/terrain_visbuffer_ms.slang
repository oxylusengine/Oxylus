import common;
import gpu;
import scene;
import cull;
import terrain_patch;
import visbuffer;

#include <defines.slang>

#define TILE_QUADS 8
#define TILE_MAX_VERTICES ((TILE_QUADS + 1) * (TILE_QUADS + 1))
#define TILE_MAX_TRIANGLES (TILE_QUADS * TILE_QUADS * 2)

[[vk::constant_id(0)]] const u32 CULL_FLAGS;

[[vk::binding(0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1)]] ConstantBuffer<TerrainData> terrain;
[[vk::binding(2)]] Image2D<f32x2> patch_minmax;
[[vk::binding(3)]] Image2D<f32> hiz_image;
[[vk::binding(4)]] RWStructuredBuffer<u32> patch_visibility_mask;
[[vk::binding(5)]] Image2D<f32> heightmap;
[[vk::binding(6)]] SamplerState heightmap_sampler;
[[vk::binding(7)]] Sampler hiz_sampler;

[[vk::push_constant]] CullCamera cull_camera;

struct TerrainTaskPayload {
    // tessellation of the x = 0, z = 0, x = 1 and z = 1 edges
    f32x4 edges[TERRAIN_PATCHES_PER_TASK];
    u32 patch_indices[TERRAIN_PATCHES_PER_TASK];
    // one past a patch's last tile among the tiles of this task
    u32 tile_ends[TERRAIN_PATCHES_PER_TASK];
};

struct VertexOutput {
    f32x4 position : SV_Position;
};

// a patch is a grid of 2^level quads a side, the new vertices of a level slide from the surface of the level below onto
// their own height as the tessellation grows, so no level pops in
struct TerrainLevel {
    u32 segments;
    f32 morph;
};

func terrain_level(f32 tessellation) -> TerrainLevel {
    // powers of two overshoot the segments asked for, this centers them around it
    let wanted = max(tessellation * 0.75, 1.0);
    let level = u32(ceil(log2(wanted)));

    TerrainLevel result;
    result.segments = 1u << level;
    result.morph = level == 0u ? 1.0 : saturate(wanted * 2.0 / f32(result.segments) - 1.0);

    return result;
}

func max_edge(f32x4 edges) -> f32 {
    return max(max(edges.x, edges.y), max(edges.z, edges.w));
}

func tiles_per_side(u32 segments) -> u32 {
    return max(segments / TILE_QUADS, 1u);
}

func sample_height(f32x2 world_xz) -> f32 {
    return terrain.decode_height(heightmap.SampleLevel(heightmap_sampler, terrain.world_to_uv(world_xz), 0.0));
}

func corner_position(u32x2 patch, u32x2 corner) -> f32x3 {
    let world_xz = terrain.patch_corner(patch, corner);

    return f32x3(world_xz.x, sample_height(world_xz), world_xz.y);
}

// segments are powers of two, so the grid coordinate is exact and both patches on an edge land on the same bits
func grid_position(u32x2 patch, u32x2 vertex, u32 segments) -> f32x2 {
    return terrain.grid_to_world(f32x2(patch) + f32x2(vertex) / f32(segments));
}

func vertex_position(u32x2 patch, f32x4 edges, TerrainLevel inner, u32x2 grid_vertex) -> f32x3 {
    var vertex = grid_vertex;
    var level = inner;

    // an edge follows its own tessellation, the vertices it has no use for collapse onto the ones it keeps
    let is_x_edge = vertex.x == 0u || vertex.x == inner.segments;
    let is_z_edge = vertex.y == 0u || vertex.y == inner.segments;
    if (is_x_edge) {
        level = terrain_level(vertex.x == 0u ? edges.x : edges.z);
        let step = inner.segments / level.segments;
        vertex.y = vertex.y / step * step;
    } else if (is_z_edge) {
        level = terrain_level(vertex.y == 0u ? edges.y : edges.w);
        let step = inner.segments / level.segments;
        vertex.x = vertex.x / step * step;
    }

    let world_xz = grid_position(patch, vertex, inner.segments);
    var height = sample_height(world_xz);

    let step = inner.segments / level.segments;
    var odd = (vertex / step) & 1u;
    odd.x = is_x_edge ? 0u : odd.x;
    odd.y = is_z_edge ? 0u : odd.y;
    if (level.morph < 1.0 && any(odd != 0u)) {
        let before = sample_height(grid_position(patch, vertex - odd * step, inner.segments));
        let after = sample_height(grid_position(patch, vertex + odd * step, inner.segments));
        height = lerp((before + after) * 0.5, height, level.morph);
    }

    return f32x3(world_xz.x, height, world_xz.y);
}

groupshared TerrainTaskPayload payload;
groupshared f32x4 patch_edges[TERRAIN_PATCHES_PER_TASK];
groupshared u32 patch_tiles[TERRAIN_PATCHES_PER_TASK];
groupshared u32 tile_total;

[[shader("task")]]
[[numthreads(TERRAIN_PATCHES_PER_TASK, 1, 1)]]
func ts_main(
    u32 patch_index : SV_DispatchThreadID,
    u32 local_index : SV_GroupIndex
) -> void {
    patch_tiles[local_index] = 0u;

    if (patch_index < terrain.patch_count.x * terrain.patch_count.y) {
        let mask_word = patch_index / 32u;
        let mask_bit = 1u << (patch_index % 32u);
        let was_visible = (patch_visibility_mask[mask_word] & mask_bit) != 0u;

        let patch = terrain_patch_coord(terrain, patch_index);
        let bounds = terrain_patch_bounds(terrain, patch_minmax, patch);
        let visible = is_terrain_patch_visible(bounds, cull_camera, CULL_FLAGS, was_visible, hiz_image, hiz_sampler);

        if (visible && (!HAS_FLAG(CULL_FLAGS, CullFlag.LatePass) || !was_visible)) {
            let p00 = corner_position(patch, u32x2(0, 0));
            let p10 = corner_position(patch, u32x2(1, 0));
            let p11 = corner_position(patch, u32x2(1, 1));
            let p01 = corner_position(patch, u32x2(0, 1));
            let edges = f32x4(
                terrain_edge_tessellation(terrain, camera, p00, p01),
                terrain_edge_tessellation(terrain, camera, p00, p10),
                terrain_edge_tessellation(terrain, camera, p10, p11),
                terrain_edge_tessellation(terrain, camera, p01, p11)
            );
            let tiles = tiles_per_side(terrain_level(max_edge(edges)).segments);
            patch_edges[local_index] = edges;
            patch_tiles[local_index] = tiles * tiles;
        }

        if (visible) {
            __atomic_or(patch_visibility_mask[mask_word], mask_bit, MemoryOrder::Relaxed);
        } else {
            __atomic_and(patch_visibility_mask[mask_word], ~mask_bit, MemoryOrder::Relaxed);
        }
    }

    GroupMemoryBarrierWithGroupSync();

    if (local_index == 0u) {
        var slot = 0u;
        var tiles = 0u;
        for (u32 i = 0u; i < TERRAIN_PATCHES_PER_TASK; i++) {
            if (patch_tiles[i] != 0u) {
                tiles += patch_tiles[i];
                payload.edges[slot] = patch_edges[i];
                payload.patch_indices[slot] = patch_index + i;
                payload.tile_ends[slot] = tiles;
                slot += 1u;
            }
        }
        tile_total = tiles;
    }

    GroupMemoryBarrierWithGroupSync();

    DispatchMesh(tile_total, 1, 1, payload);
}

[[shader("mesh")]]
[[outputtopology("triangle")]]
[[numthreads(TILE_MAX_TRIANGLES, 1, 1)]]
func ms_main(
    u32x3 group_id : SV_GroupID,
    u32 local_index : SV_GroupIndex,
    in payload TerrainTaskPayload payload,
    OutputIndices<u32x3, TILE_MAX_TRIANGLES> triangles,
    OutputVertices<VertexOutput, TILE_MAX_VERTICES> vertices
) -> void {
    var slot = 0u;
    var first_tile = 0u;
    while (slot + 1u < TERRAIN_PATCHES_PER_TASK && group_id.x >= payload.tile_ends[slot]) {
        first_tile = payload.tile_ends[slot];
        slot += 1u;
    }

    let edges = payload.edges[slot];
    let patch = terrain_patch_coord(terrain, payload.patch_indices[slot]);
    let inner = terrain_level(max_edge(edges));
    let tiles = tiles_per_side(inner.segments);
    let tile_index = group_id.x - first_tile;
    let tile = u32x2(tile_index % tiles, tile_index / tiles);

    let quads = min(inner.segments, TILE_QUADS);
    let stride = quads + 1u;
    SetMeshOutputCounts(stride * stride, quads * quads * 2u);

    if (local_index < stride * stride) {
        let grid_vertex = tile * TILE_QUADS + u32x2(local_index % stride, local_index / stride);
        let world_position = vertex_position(patch, edges, inner, grid_vertex);

        VertexOutput output;
        output.position = camera.jitter_clip(mul(camera.projection_view, f32x4(world_position, 1.0)));
        vertices[local_index] = output;
    }

    if (local_index < quads * quads * 2u) {
        // the diagonal runs from the low corner to the high one, which is the line the morph of an inner vertex assumes
        let quad = local_index / 2u;
        let low = quad / quads * stride + quad % quads;
        let high = low + stride + 1u;
        triangles[local_index] = (local_index & 1u) == 0u ? u32x3(low, high, low + 1u) : u32x3(low, low + stride, high);
    }
}

[[shader("fragment")]]
func fs_main() -> u32 {
    return VisBufferData(TERRAIN_INSTANCE_ID, 0u).encode();
}
