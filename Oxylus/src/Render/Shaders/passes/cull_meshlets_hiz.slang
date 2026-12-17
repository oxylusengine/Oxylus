import common;
import gpu;
import scene;
import cull;

#include <defines.slang>

[[vk::constant_id(0)]] const u32 CULL_FLAGS;
[[vk::binding(0)]] Image2D<f32> hiz_image;
[[vk::binding(1)]] StructuredBuffer<Mesh, ScalarDataLayout> meshes;
[[vk::binding(2)]] StructuredBuffer<MeshInstance> mesh_instances;
[[vk::binding(3)]] StructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(4)]] StructuredBuffer<TransformWorld> transforms;
[[vk::binding(5)]] RWStructuredBuffer<MeshletInstanceVisibility> visibility;
[[vk::binding(6)]] RWStructuredBuffer<u32> visible_meshlet_instances_indices;
[[vk::binding(7)]] RWStructuredBuffer<u32> meshlet_instance_visibility_mask;
[[vk::binding(8)]] RWStructuredBuffer<DispatchIndirectCommand> cull_triangles_cmd;
[[vk::binding(9)]] StructuredBuffer<Material> materials;
[[vk::binding(10)]] Sampler hiz_sampler;

[[shader("compute")]]
[[numthreads(CULLING_MESHLET_COUNT, 1, 1)]]
func cs_main(
    uint global_thread_id : SV_DispatchThreadID,
    uniform CullCamera camera
) -> void {
    let is_transparent = HAS_FLAG(CULL_FLAGS, CullFlag.Transparent);
    let is_refractor_list = HAS_FLAG(CULL_FLAGS, CullFlag.RefractorList);
    let transparent_count = select(is_refractor_list, visibility[0].total_refractor_meshlet_instances, visibility[0].total_blend_meshlet_instances);
    let list_count = select(is_transparent, transparent_count, visibility[0].total_visible_meshlet_instances);
    if (global_thread_id >= list_count) {
        return;
    }

    let list_offset = select(is_transparent && is_refractor_list, camera.meshlet_instance_capacity - list_count, 0u);
    let meshlet_instance_index = list_offset + global_thread_id;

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

    var visibility_mask_index = 0;
    var visibility_bit = 0;
    var was_visible = true;
    if (HAS_FLAG(CULL_FLAGS, CullFlag.TestOcclusion) && !is_transparent) {
        let meshlet_instance_visibility_index = mesh_instance.meshlet_instance_visibility_offset + meshlet_instance.meshlet_index;
        visibility_mask_index = meshlet_instance_visibility_index / 32;
        let bit_index = meshlet_instance_visibility_index - visibility_mask_index * 32;
        visibility_bit = 1 << bit_index;
        was_visible = (meshlet_instance_visibility_mask[visibility_mask_index] & visibility_bit) != 0;
    }

    let cone_axis = normalize(transform.to_world_normal(meshlet_bounds.get_cone_axis()));
    let world_center = transform.to_world_position(aabb_center).xyz;
    let world_radius = transform.to_world_radius(length(aabb_extent * 0.5));

    var visible = HAS_FLAG(CULL_FLAGS, CullFlag.LatePass) ? true : was_visible;
    // bind-pose meshlet bounds are meaningless once the mesh deforms, so a skinned instance
    // skips meshlet-level culling and relies on the per-mesh animated bounds instead
    let skinned = mesh_instance.is_skinned();
    let is_double_sided = materials[mesh_instance.material_index].is_double_sided();

    visible = visible && (skinned || is_double_sided || cone_cutoff >= 1.0 || !test_cone(world_center, world_radius, cone_axis, cone_cutoff, camera.position));
    visible = visible && (skinned || test_frustum(mvp, aabb_center, aabb_extent));

    if ((HAS_FLAG(CULL_FLAGS, CullFlag.LatePass) || is_transparent) && visible && !skinned) {
        if (let screen_aabb = project_aabb(mvp, camera.near_clip, aabb_center, aabb_extent)) {
            visible = !test_occlusion(screen_aabb, hiz_image, hiz_sampler);
        }
    }

    if (visible && (!HAS_FLAG(CULL_FLAGS, CullFlag.LatePass) || !was_visible)) {
        var index = 0;
        if (is_transparent) {
            if (is_refractor_list) {
                index = __atomic_add(visibility[0].visible_refractor_meshlet_instances, 1, MemoryOrder::Relaxed);
            } else {
                index = __atomic_add(visibility[0].visible_blend_meshlet_instances, 1, MemoryOrder::Relaxed);
            }
        } else if (!HAS_FLAG(CULL_FLAGS, CullFlag.LatePass)) {
            index = __atomic_add(visibility[0].early_visible_meshlet_instances, 1, MemoryOrder::Relaxed);
        } else {
            let late_offset = __atomic_add(visibility[0].late_visible_meshlet_instances, 1, MemoryOrder::Relaxed);
            index = late_offset + visibility[0].early_visible_meshlet_instances;
        }

        visible_meshlet_instances_indices[index] = meshlet_instance_index;

        __atomic_add(cull_triangles_cmd[0].x, 1, MemoryOrder::Relaxed);
    }

    if (HAS_FLAG(CULL_FLAGS, CullFlag.TestOcclusion | CullFlag.LatePass) && !is_transparent) {
        if (visible) {
            __atomic_or(meshlet_instance_visibility_mask[visibility_mask_index], visibility_bit, MemoryOrder::Relaxed);
        } else {
            __atomic_and(meshlet_instance_visibility_mask[visibility_mask_index], ~visibility_bit, MemoryOrder::Relaxed);
        }
    }
}
