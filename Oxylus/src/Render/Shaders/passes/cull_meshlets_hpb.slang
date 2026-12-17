import common;
import gpu;
import scene;
import cull;
import rmvsm;

#include <defines.slang>

[[vk::binding(0)]] StructuredBuffer<Mesh> meshes;
[[vk::binding(1)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(2)]] StructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(3)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(4)]] RWStructuredBuffer<MeshletInstanceVisibility> visibility;
[[vk::binding(5)]] RWStructuredBuffer<u32> visible_meshlet_instances_indices;
[[vk::binding(6)]] RWStructuredBuffer<DispatchIndirectCommand> cull_triangles_cmd;
[[vk::binding(7)]] Texture2DArray<u8> hpb;
[[vk::binding(8)]] SamplerState hpb_sampler;
[[vk::binding(9)]] StructuredBuffer<VirtualClipmap> clipmaps;
[[vk::binding(10)]] StructuredBuffer<u32> clipmap_dirty_flags;
[[vk::binding(11)]] StructuredBuffer<Material> materials;

groupshared u32 visible_count_shared;
groupshared u32 base_index_shared;
groupshared u32 meshlet_indices_shared[CULLING_MESHLET_COUNT];

[[shader("compute")]]
[[numthreads(CULLING_MESHLET_COUNT, 1, 1)]]
func cs_main(
    uint global_thread_id : SV_DispatchThreadID,
    uint group_thread_id : SV_GroupThreadID,
    uniform CullCamera camera,
    uniform u32 clipmap_count
) -> void {
    if (group_thread_id == 0) {
        visible_count_shared = 0;
    }
    GroupMemoryBarrierWithGroupSync();

    var local_slot = ~0u;
    let meshlet_instance_index = global_thread_id;
    if (meshlet_instance_index < visibility[0].total_visible_meshlet_instances) {
        let meshlet_instance = meshlet_instances[meshlet_instance_index];
        let mesh_instance = mesh_instances[meshlet_instance.mesh_instance_index];
        let transform = transforms[mesh_instance.transform_index];
        let mvp = mul(camera.projection_view, transform.world);

        var mesh = meshes[mesh_instance.mesh_index];
        mesh.apply_skin(mesh_instance);
        let mesh_lod = mesh.lods[mesh_instance.lod_index];
        let meshlet_bounds = mesh_lod.meshlet_bounds[meshlet_instance.meshlet_index];
        let aabb_center = meshlet_bounds.get_aabb_center(mesh);
        let aabb_extent = meshlet_bounds.get_aabb_extent(mesh);
        let cone_cutoff = meshlet_bounds.get_cone_cutoff();

        let cone_axis = normalize(transform.to_world_normal(meshlet_bounds.get_cone_axis()));
        // bind-pose meshlet bounds are meaningless once the mesh deforms, so a skinned instance
        // skips meshlet-level culling and relies on the per-mesh animated bounds instead
        let skinned = mesh_instance.is_skinned();
        let is_double_sided = materials[mesh_instance.material_index].is_double_sided();
        let cone_visible = skinned || is_double_sided || cone_cutoff >= 1.0 || !test_cone_directional(cone_axis, cone_cutoff, camera.position);

        if (cone_visible && (skinned || test_frustum(mvp, aabb_center, aabb_extent))) {
            var visible = false;

            for (var clipmap_index = 0u; clipmap_index < clipmap_count; clipmap_index++) {
                if (clipmap_dirty_flags[clipmap_index] == 0u) {
                    continue;
                }

                let clipmap = clipmaps[clipmap_index];
                let clipmap_mvp = mul(clipmap.projection_view_mat, transform.world);
                if (!test_frustum(clipmap_mvp, aabb_center, aabb_extent)) {
                    continue;
                }

                if (let screen_aabb = project_aabb(clipmap_mvp, clipmap.z_near, aabb_center, aabb_extent)) {
                    visible = test_vsm_page(screen_aabb, hpb, hpb_sampler, clipmap_index, clipmap.page_offset);
                } else {
                    visible = true;
                }

                if (visible) {
                    break;
                }
            }

            if (visible) {
                local_slot = __atomic_add(visible_count_shared, 1, MemoryOrder::Relaxed);
                meshlet_indices_shared[local_slot] = meshlet_instance_index;
            }
        }
    }
    GroupMemoryBarrierWithGroupSync();

    if (visible_count_shared > 0) {
        if (group_thread_id == 0) {
            base_index_shared = __atomic_add(cull_triangles_cmd[0].x, visible_count_shared, MemoryOrder::Relaxed);
        }
        GroupMemoryBarrierWithGroupSync();

        if (local_slot < visible_count_shared) {
            visible_meshlet_instances_indices[base_index_shared + local_slot] = meshlet_indices_shared[local_slot];
        }
    }
}
