import common;
import gpu;
import scene;
import cull;
import rmvsm;

#include <defines.slang>
#include <rmvsm_pointspot.slang>

[[vk::binding(0)]] StructuredBuffer<Mesh> meshes;
[[vk::binding(1)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(2)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(3)]] StructuredBuffer<VSMPointSpotView> views;
[[vk::binding(4)]] StructuredBuffer<u32> active_layers;
[[vk::binding(5)]] RWStructuredBuffer<VSMMeshletChunk> chunks;
[[vk::binding(6)]] RWStructuredBuffer<u32> layer_cursors;
[[vk::binding(7)]] StructuredBuffer<Material> materials;
[[vk::binding(8)]] Texture2DArray<u8> hpb;

// runs twice. The first time it only counts the chunks of every layer, for rmvsm_pointspot_place_layers to find a place in
// the list for them. That isn't a specialization constant, as two pipelines could round differently and not agree on what
// is visible, which would leave a chunk that was never written
[[shader("compute")]]
[[numthreads(CULLING_MESH_COUNT, 1, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform VSMPointSpotContext ctx,
    uniform u32 is_counting
) -> void {
    let mesh_instance_index = thread_id.x;
    let layer = active_layers[thread_id.y];

    var mesh_chunk_count = 0u;

    if (mesh_instance_index < ctx.mesh_instance_count) {
        let view = views[layer];
        let mesh_instance = mesh_instances[mesh_instance_index];
        var mesh = meshes[mesh_instance.mesh_index];
        mesh.apply_skin(mesh_instance);
        let transform = transforms[mesh_instance.transform_index];

        let world_center = transform.to_world_position(mesh.bounds.aabb_center).xyz;
        let world_radius = transform.to_world_radius(length(mesh.bounds.aabb_extent * 0.5));
        let in_range = distance(world_center, view.light_position) - world_radius <= view.range;

        let mvp = mul(view.projection_view, transform.world);
        let render_class = materials[mesh_instance.material_index].render_class();
        let is_caster = render_class == MaterialClass::Opaque || render_class == MaterialClass::Blend;
        if (mesh_instance.casts_shadows() && is_caster && in_range && test_frustum(mvp, mesh.bounds.aabb_center, mesh.bounds.aabb_extent)) {
            var visible = true;
            if (let screen_aabb = project_aabb(mvp, view.z_near, mesh.bounds.aabb_center, mesh.bounds.aabb_extent)) {
                visible = test_pointspot_pages(screen_aabb, hpb, layer, ctx.curr_mip);
            }

            if (visible) {
                let meshlet_count = mesh.lods[mesh_instance.lod_index].meshlet_count;
                mesh_chunk_count = (meshlet_count + CULLING_MESHLET_COUNT - 1u) / CULLING_MESHLET_COUNT;
            }
        }
    }

    let lane_chunk_offset = WavePrefixSum(mesh_chunk_count);
    let total_chunk_count = WaveActiveSum(mesh_chunk_count);

    var base = 0u;
    if (WaveIsFirstLane()) {
        base = __atomic_add(layer_cursors[layer], total_chunk_count, MemoryOrder::Relaxed);
    }
    base = WaveReadLaneFirst(base);

    if (is_counting != 0u) {
        return;
    }

    for (var i = 0u; i < mesh_chunk_count; i++) {
        let offset = base + lane_chunk_offset + i;
        if (offset >= VSM_POINT_SPOT_MAX_CHUNKS) {
            break;
        }

        chunks[offset] = { mesh_instance_index, i * CULLING_MESHLET_COUNT, layer };
    }
}
