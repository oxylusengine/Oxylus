import common;
import gpu;
import scene;
import cull;
import meshlet;
import rmvsm;

#include <defines.slang>

[[vk::binding(0)]] StructuredBuffer<Mesh> meshes;
[[vk::binding(1)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(2)]] StructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(3)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(4)]] StructuredBuffer<Material> materials;
[[vk::binding(5)]] StructuredBuffer<VirtualClipmap> clipmaps;
[[vk::binding(6)]] Texture2DArray<u32> page_tables;
[[vk::binding(7)]] RWTexture2D<u32, 1, ImageFormat::R32UI> physical_pages;
[[vk::binding(8)]] StructuredBuffer<MeshletInstanceVisibility> visibility;
[[vk::binding(9)]] Texture2DArray<u8> hpb;
[[vk::binding(10)]] SamplerState hpb_sampler;
[[vk::binding(11)]] StructuredBuffer<u32> mesh_clipmap_masks;
[[vk::binding(12)]] StructuredBuffer<u32> dirty_tiles;

[[vk::push_constant]] VSMContext ctx;

struct VertexOutput {
    f32x4 position : SV_Position;
    f32x2 tex_coord;
    nointerpolation u32 material_index;
    nointerpolation u32 clipmap_index;
    f32 clip_distance[4] : SV_ClipDistance;
};

struct FragmentInput {
    f32x4 position : SV_Position;
    f32x2 tex_coord;
    nointerpolation u32 material_index;
    nointerpolation u32 clipmap_index;
};

struct PrimitiveOutput {
    bool culled : SV_CullPrimitive;
};

static const u32 VSM_DIRTY_MAX_ENTRIES_PER_PAIR = 4;

func pack_task_entry(u32 local_index, u32 clipmap_index, u32 region) -> u32 {
    return local_index | (clipmap_index << 8u) | (region << 16u);
}

groupshared u32 pair_count;
struct VSMTaskPayload {
    u32 base_meshlet_instance_index;
    u32 pairs[CULLING_MESHLET_COUNT * VSM_MAX_DIRECTIONAL_CLIPMAP_COUNT * VSM_DIRTY_MAX_ENTRIES_PER_PAIR];
};

groupshared VSMTaskPayload payload;

[[shader("task")]]
[[numthreads(CULLING_MESHLET_COUNT, 1, 1)]]
func ts_main(
    u32 meshlet_instance_index : SV_DispatchThreadID,
    u32 local_index : SV_GroupIndex
) -> void {
    if (local_index == 0) {
        pair_count = 0;
        payload.base_meshlet_instance_index = meshlet_instance_index;
    }

    GroupMemoryBarrierWithGroupSync();

    if (meshlet_instance_index < visibility[0].total_visible_meshlet_instances) {
        let meshlet_instance = meshlet_instances[meshlet_instance_index];
        let mesh_instance = mesh_instances[meshlet_instance.mesh_instance_index];
        let mask_word = mesh_clipmap_masks[meshlet_instance.mesh_instance_index];
        let clipmap_bits = mask_word & 0xFFFFu;
        let transform = transforms[mesh_instance.transform_index];

        var mesh = meshes[mesh_instance.mesh_index];
        mesh.apply_skin(mesh_instance);
        let mesh_lod = mesh.lods[mask_word >> 16u];
        let meshlet_bounds = mesh_lod.meshlet_bounds[meshlet_instance.meshlet_index];
        let aabb_center = meshlet_bounds.get_aabb_center(mesh);
        let aabb_extent = meshlet_bounds.get_aabb_extent(mesh);
        let cone_cutoff = meshlet_bounds.get_cone_cutoff();

        let cone_axis = normalize(transform.to_world_normal(meshlet_bounds.get_cone_axis()));
        let view_dir = -ctx.directional_light_dir;
        // bind-pose meshlet bounds are meaningless once the mesh deforms, so a skinned instance
        // skips meshlet-level culling and relies on the per-mesh animated bounds instead
        let skinned = mesh_instance.is_skinned();
        let is_double_sided = materials[mesh_instance.material_index].is_double_sided();
        let cone_visible = skinned || is_double_sided || cone_cutoff >= 1.0 || !test_cone_directional(cone_axis, cone_cutoff, view_dir);

        if (cone_visible) {
            for (var clipmap_index = 0u; clipmap_index < VSM_MAX_DIRECTIONAL_CLIPMAP_COUNT; clipmap_index++) {
                if (((clipmap_bits >> clipmap_index) & 1u) == 0u) {
                    continue;
                }

                let clipmap = clipmaps[clipmap_index];
                let mvp = mul(clipmap.projection_view_mat, transform.world);
                if (!skinned && !test_frustum(mvp, aabb_center, aabb_extent)) {
                    continue;
                }

                var visible = true;
                var is_footprint_known = false;
                var tile_min = u32x2(0u);
                var tile_max = u32x2(0u);
                if (let screen_aabb = project_aabb(mvp, clipmap.z_near, aabb_center, aabb_extent)) {
                    visible = test_vsm_page(screen_aabb, hpb, hpb_sampler, clipmap_index, clipmap.page_offset);

                    let page_count = f32(VSM_DIRTY_MAX_PAGE + 1u);
                    let page_min = u32x2(clamp(floor(screen_aabb.min.xy * page_count), 0.0, f32(VSM_DIRTY_MAX_PAGE)));
                    let page_max = u32x2(clamp(floor(screen_aabb.max.xy * page_count), 0.0, f32(VSM_DIRTY_MAX_PAGE)));
                    tile_min = page_min / VSM_DIRTY_TILE_PAGES;
                    tile_max = page_max / VSM_DIRTY_TILE_PAGES;
                    is_footprint_known = !skinned;
                }

                if (!visible) {
                    continue;
                }

                let clipmap_mask_lo = dirty_tiles[vsm_dirty_mask_word(clipmap_index, 0u)];
                let clipmap_mask_hi = dirty_tiles[vsm_dirty_mask_word(clipmap_index, 1u)];

                if (!is_footprint_known) {
                    if ((clipmap_mask_lo | clipmap_mask_hi) != 0u) {
                        let slot = __atomic_add(pair_count, 1, MemoryOrder::Relaxed);
                        payload.pairs[slot] = pack_task_entry(local_index, clipmap_index, VSM_DIRTY_REGION_CLIPMAP);
                    }

                    continue;
                }

                let column_mask = ((1u << (tile_max.x - tile_min.x + 1u)) - 1u) << tile_min.x;
                var dirty_tile_count = 0u;
                for (var tile_y = tile_min.y; tile_y <= tile_max.y; tile_y++) {
                    let row_bits = select(tile_y < 4u, clipmap_mask_lo >> (tile_y * 8u), clipmap_mask_hi >> ((tile_y - 4u) * 8u));
                    dirty_tile_count += countbits(row_bits & column_mask);
                }

                if (dirty_tile_count == 0u) {
                    continue;
                }

                if (dirty_tile_count > VSM_DIRTY_MAX_ENTRIES_PER_PAIR) {
                    let slot = __atomic_add(pair_count, 1, MemoryOrder::Relaxed);
                    payload.pairs[slot] = pack_task_entry(local_index, clipmap_index, VSM_DIRTY_REGION_CLIPMAP);
                    continue;
                }

                var slot = __atomic_add(pair_count, dirty_tile_count, MemoryOrder::Relaxed);
                for (var tile_y = tile_min.y; tile_y <= tile_max.y; tile_y++) {
                    let row_bits = select(tile_y < 4u, clipmap_mask_lo >> (tile_y * 8u), clipmap_mask_hi >> ((tile_y - 4u) * 8u));
                    for (var tile_x = tile_min.x; tile_x <= tile_max.x; tile_x++) {
                        if (((row_bits >> tile_x) & 1u) != 0u) {
                            let tile_index = tile_y * VSM_DIRTY_TILES_PER_SIDE + tile_x;
                            payload.pairs[slot] = pack_task_entry(local_index, clipmap_index, tile_index);
                            slot++;
                        }
                    }
                }
            }
        }
    }

    GroupMemoryBarrierWithGroupSync();

    DispatchMesh(pair_count, 1, 1, payload);
}

groupshared f32x4 clip_positions_shared[MESHLET_MAX_VERTICES];
groupshared bool is_double_sided_shared;

[[shader("mesh")]]
[[outputtopology("triangle")]]
[[numthreads(64, 1, 1)]]
func ms_main(
    u32x3 group_id : SV_GroupID,
    u32 local_index : SV_GroupIndex,
    in payload VSMTaskPayload payload,
    OutputIndices<u32x3, MESHLET_MAX_PRIMITIVES> triangles,
    OutputVertices<VertexOutput, MESHLET_MAX_VERTICES> vertices,
    OutputPrimitives<PrimitiveOutput, MESHLET_MAX_PRIMITIVES> primitives
) -> void {
    let entry = payload.pairs[group_id.x];
    let clipmap_index = (entry >> 8u) & 0xFFu;
    let region = entry >> 16u;
    let meshlet_instance_index = payload.base_meshlet_instance_index + (entry & 0xFFu);
    let meshlet_instance = meshlet_instances[meshlet_instance_index];
    let mesh_instance = mesh_instances[meshlet_instance.mesh_instance_index];
    var mesh = meshes[mesh_instance.mesh_index];
    mesh.apply_skin(mesh_instance);
    let mesh_lod = mesh.lods[mesh_clipmap_masks[meshlet_instance.mesh_instance_index] >> 16u];
    let meshlet = mesh_lod.meshlets[meshlet_instance.meshlet_index];
    let vertex_count = u32(meshlet.vertex_count);
    let triangle_count = u32(meshlet.triangle_count);

    SetMeshOutputCounts(vertex_count, triangle_count);

    if (local_index == 0) {
        is_double_sided_shared = materials[mesh_instance.material_index].is_double_sided();
    }

    let mvp = mul(clipmaps[clipmap_index].projection_view_mat, transforms[mesh_instance.transform_index].world);
    let region_bounds = vsm_load_dirty_region_bounds(dirty_tiles, clipmap_index, region, ctx.last_virtual_texel());
    let region_uv = f32x4(f32x2(region_bounds.xy), f32x2(region_bounds.zw + 1)) / ctx.virtual_extent;
    let region_ndc = region_uv * 2.0 - 1.0;

    if (local_index < vertex_count) {
        let vertex_index = mesh_lod.indirect_vertex_indices[meshlet.indirect_vertex_index_offset + local_index];
        let clip_pos = mul(mvp, f32x4(meshlet.position(mesh, vertex_index), 1.0));
        clip_positions_shared[local_index] = clip_pos;

        VertexOutput output;
        output.position = clip_pos;
        output.tex_coord = meshlet.tex_coord(mesh, vertex_index);
        output.material_index = mesh_instance.material_index;
        output.clipmap_index = clipmap_index;
        output.clip_distance[0] = clip_pos.x - region_ndc.x * clip_pos.w;
        output.clip_distance[1] = region_ndc.z * clip_pos.w - clip_pos.x;
        output.clip_distance[2] = clip_pos.y - region_ndc.y * clip_pos.w;
        output.clip_distance[3] = region_ndc.w * clip_pos.w - clip_pos.y;
        vertices[local_index] = output;
    }

    GroupMemoryBarrierWithGroupSync();

    if (local_index < triangle_count) {
        let base_triangle_index = meshlet.local_triangle_index_offset + local_index * 3;
        let corners = u32x3(
            Meshlet.get_micro_index(mesh_lod.local_triangle_indices, base_triangle_index + 0),
            Meshlet.get_micro_index(mesh_lod.local_triangle_indices, base_triangle_index + 1),
            Meshlet.get_micro_index(mesh_lod.local_triangle_indices, base_triangle_index + 2)
        );
        triangles[local_index] = corners;
        let clip_pos = f32x4x3(
            clip_positions_shared[corners.x],
            clip_positions_shared[corners.y],
            clip_positions_shared[corners.z]
        );

        PrimitiveOutput output;
        let in_front = clip_pos[0].z >= 0.0 && clip_pos[1].z >= 0.0 && clip_pos[2].z >= 0.0;
        let ndc_x = f32x3(clip_pos[0].x / clip_pos[0].w, clip_pos[1].x / clip_pos[1].w, clip_pos[2].x / clip_pos[2].w);
        let ndc_y = f32x3(clip_pos[0].y / clip_pos[0].w, clip_pos[1].y / clip_pos[1].w, clip_pos[2].y / clip_pos[2].w);
        let is_outside_region = max(ndc_x.x, max(ndc_x.y, ndc_x.z)) < region_ndc.x ||
                                min(ndc_x.x, min(ndc_x.y, ndc_x.z)) > region_ndc.z ||
                                max(ndc_y.x, max(ndc_y.y, ndc_y.z)) < region_ndc.y ||
                                min(ndc_y.x, min(ndc_y.y, ndc_y.z)) > region_ndc.w;
        output.culled = !in_front || is_outside_region || (!is_double_sided_shared && test_triangle_backface(clip_pos));
        primitives[local_index] = output;
    }
}

[[shader("fragment")]]
func fs_main(FragmentInput input) -> void {
    let clipmap_index = input.clipmap_index;
    let clipmap = clipmaps[clipmap_index];
    let page_offset = clipmap.page_offset;

    let virtual_uv = input.position.xy / ctx.virtual_extent;
    let virt_coords = i32x2(floor(virtual_uv * ctx.get_page_table_extent().xy));
    let wrapped_coords = ctx.page_coords_virtual_to_wrapped(virt_coords, page_offset);
    let page_address = i32x3(wrapped_coords, clipmap_index);
    let page = VSMPageMetadata(page_tables.Load(i32x4(page_address, 0)));
    let is_dirty_fragment = page.is_backed() && page.is_dirty();
    if (is_dirty_fragment) {
        let physical_page_coords = page.get_physical_coords(ctx.physcial_page_table_size, ctx.page_size);
        let virtual_texel_coord = i32x2(floor(virtual_uv * ctx.virtual_extent));
        let in_page_texel_coord = i32x2(com::mod(f32x2(virtual_texel_coord), f32x2(ctx.page_size)));
        let in_memory_offset = physical_page_coords * ctx.page_size;
        let physical_texel_coord = in_memory_offset + in_page_texel_coord;

        let material = materials[NonUniformResourceIndex(input.material_index)];
        if (material.is_alpha_tested()) {
            var alpha = material.get_albedo_color().a;
            if (material.flags & MaterialFlag::HasAlbedoImage) {
                UVGradient grad;
                grad.uv = input.tex_coord;
                grad.ddx = ddx(input.tex_coord);
                grad.ddy = ddy(input.tex_coord);
                alpha = material.sample_albedo_color_grad(grad).a;
            }

            if (alpha < clamp(material.get_alpha_cutoff(), 0.001, 1.0)) {
                return;
            }
        }

        __atomic_min(physical_pages[physical_texel_coord], asuint(input.position.z / input.position.w));
    }
}
