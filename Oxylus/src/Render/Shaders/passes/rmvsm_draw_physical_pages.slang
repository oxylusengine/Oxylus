import common;
import gpu;
import scene;
import visbuffer;
import rmvsm;

[[vk::binding(0)]] StructuredBuffer<Mesh> meshes;
[[vk::binding(1)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(2)]] StructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(3)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(4)]] StructuredBuffer<Material> materials;
[[vk::binding(5)]] StructuredBuffer<VirtualClipmap> clipmaps;
[[vk::binding(6)]] Texture2DArray<u32> page_tables;
[[vk::binding(7)]] RWTexture2D<u32, 1, ImageFormat::R32UI> physical_pages;
[[vk::binding(8)]] StructuredBuffer<u32> draw_clipmaps;
[[vk::binding(9)]] StructuredBuffer<u32> dirty_tiles;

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

[[shader("vertex")]]
func vs_main(u32 vertex_index : SV_VertexID, u32 draw_id : SV_DrawIndex) -> VertexOutput {
    let clipmap_index = draw_clipmaps[draw_id];
    let vis = VisBufferData(vertex_index);
    let meshlet_instance = meshlet_instances[vis.meshlet_instance_index];
    let mesh_instance = mesh_instances[meshlet_instance.mesh_instance_index];
    var mesh = meshes[mesh_instance.mesh_index];
    mesh.apply_skin(mesh_instance);
    let mesh_lod = mesh.lods[mesh_instance.lod_index];
    let transform = transforms[mesh_instance.transform_index];
    let meshlet = mesh_lod.meshlets[meshlet_instance.meshlet_index];

    let index = meshlet.index(mesh_lod, vis.triangle_index);
    let vertex_pos = meshlet.position(mesh, index);
    let tex_coord = meshlet.tex_coord(mesh, index);
    let world_pos = transform.to_world_position(vertex_pos);

    let projection_view_mat = clipmaps[clipmap_index].projection_view_mat;
    let clip_pos = mul(projection_view_mat, f32x4(world_pos.xyz, 1.0));

    // a vertex is shared between triangles, so it can only be clipped to the dirty bounds of its whole clipmap
    let region_bounds = vsm_load_dirty_region_bounds(dirty_tiles, clipmap_index, VSM_DIRTY_REGION_CLIPMAP, ctx.last_virtual_texel());
    let region_uv = f32x4(f32x2(region_bounds.xy), f32x2(region_bounds.zw + 1)) / ctx.virtual_extent;
    let region_ndc = region_uv * 2.0 - 1.0;

    VertexOutput output;
    output.position = clip_pos;
    output.tex_coord = tex_coord;
    output.material_index = mesh_instance.material_index;
    output.clipmap_index = clipmap_index;
    output.clip_distance[0] = clip_pos.x - region_ndc.x * clip_pos.w;
    output.clip_distance[1] = region_ndc.z * clip_pos.w - clip_pos.x;
    output.clip_distance[2] = clip_pos.y - region_ndc.y * clip_pos.w;
    output.clip_distance[3] = region_ndc.w * clip_pos.w - clip_pos.y;

    return output;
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
    if (page.is_backed() && page.is_dirty()) {
        let physical_page_coords = page.get_physical_coords(ctx.physcial_page_table_size, ctx.page_size);
        let virtual_texel_coord = i32x2(floor(virtual_uv * ctx.virtual_extent));
        let in_page_texel_coord = i32x2(com::mod(f32x2(virtual_texel_coord), f32x2(ctx.page_size)));
        let in_memory_offset = physical_page_coords * ctx.page_size;
        let physical_texel_coord = in_memory_offset + in_page_texel_coord;

#if 1
        let material = materials[input.material_index];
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
#endif
        __atomic_min(physical_pages[physical_texel_coord], asuint(input.position.z / input.position.w));
    }
}
