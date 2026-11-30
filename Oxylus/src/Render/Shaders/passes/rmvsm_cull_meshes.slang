import common;
import gpu;
import scene;
import cull;
import rmvsm;

#include <defines.slang>

[[vk::binding(0)]] StructuredBuffer<Mesh> meshes;
[[vk::binding(1)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(2)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(3)]] RWStructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(4)]] RWStructuredBuffer<MeshletInstanceVisibility> visibility;
[[vk::binding(5)]] RWStructuredBuffer<DispatchIndirectCommand> cull_meshlets_cmd;
[[vk::binding(6)]] StructuredBuffer<Material> materials;
[[vk::binding(7)]] Texture2DArray<u8> hpb;
[[vk::binding(8)]] SamplerState hpb_sampler;
[[vk::binding(9)]] StructuredBuffer<VirtualClipmap> clipmaps;
[[vk::binding(10)]] StructuredBuffer<u32> clipmap_dirty_flags;
[[vk::binding(11)]] RWStructuredBuffer<u32> mesh_clipmap_masks;

[[shader("compute")]]
[[numthreads(CULLING_MESH_COUNT, 1, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform CullCamera camera,
    uniform u32 clipmap_count
) -> void {
    let mesh_instance_index = thread_id.x;

    var meshlet_count = 0u;

    if (mesh_instance_index < camera.mesh_instance_count) {
        let mesh_instance = mesh_instances[mesh_instance_index];
        var mesh = meshes[mesh_instance.mesh_index];
        mesh.apply_skin(mesh_instance);
        let transform = transforms[mesh_instance.transform_index];

        let render_class = materials[mesh_instance.material_index].render_class();
        let is_caster = mesh_instance.casts_shadows() && (render_class == MaterialClass::Opaque || render_class == MaterialClass::Blend);

        var clipmap_bits = 0u;
        if (is_caster) {
            for (var clipmap_index = 0u; clipmap_index < clipmap_count; clipmap_index++) {
                if (clipmap_dirty_flags[clipmap_index] == 0u) {
                    continue;
                }

                let clipmap = clipmaps[clipmap_index];
                let clipmap_mvp = mul(clipmap.projection_view_mat, transform.world);
                if (!test_frustum(clipmap_mvp, mesh.bounds.aabb_center, mesh.bounds.aabb_extent)) {
                    continue;
                }

                var is_visible = true;
                if (let screen_aabb = project_aabb(clipmap_mvp, clipmap.z_near, mesh.bounds.aabb_center, mesh.bounds.aabb_extent)) {
                    is_visible = test_vsm_page(screen_aabb, hpb, hpb_sampler, clipmap_index, clipmap.page_offset);
                }

                clipmap_bits |= select(is_visible, 1u << clipmap_index, 0u);
            }
        }

        let lod_index = 0u;
        let is_any_visible = clipmap_bits != 0u;
        meshlet_count = select(is_any_visible, mesh.lods[lod_index].meshlet_count, 0u);
        mesh_clipmap_masks[mesh_instance_index] = select(is_any_visible, clipmap_bits | (lod_index << 16u), 0u);
    }

    let lane_meshlet_offset = WavePrefixSum(meshlet_count);
    let total_meshlet_count = WaveActiveSum(meshlet_count);

    var base = 0u;
    if (WaveIsFirstLane()) {
        base = __atomic_add(visibility[0].total_visible_meshlet_instances, total_meshlet_count, MemoryOrder::Relaxed);
        let new_total = base + total_meshlet_count;
        let needed_groups = (new_total + CULLING_MESHLET_COUNT - 1u) / CULLING_MESHLET_COUNT;
        __atomic_max(cull_meshlets_cmd[0].x, needed_groups, MemoryOrder::Relaxed);
    }
    base = WaveReadLaneFirst(base);

    for (u32 i = 0u; i < meshlet_count; i++) {
        let offset = base + lane_meshlet_offset + i;
        meshlet_instances[offset].mesh_instance_index = mesh_instance_index;
        meshlet_instances[offset].meshlet_index = i;
    }
}
