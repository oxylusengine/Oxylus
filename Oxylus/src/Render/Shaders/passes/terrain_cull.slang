import common;
import gpu;
import scene;
import cull;
import terrain_patch;

#include <defines.slang>

// the patch cull for devices without mesh shaders, `terrain_visbuffer_ms` culls in its task shader
[[vk::constant_id(0)]] const u32 CULL_FLAGS = 0;

[[vk::binding(0)]] ConstantBuffer<TerrainData> terrain;
[[vk::binding(1)]] Image2D<f32x2> patch_minmax;
[[vk::binding(2)]] Image2D<f32> hiz_image;
[[vk::binding(3)]] RWStructuredBuffer<u32> visible_patches;
[[vk::binding(4)]] RWStructuredBuffer<u32> patch_visibility_mask;
[[vk::binding(5)]] RWStructuredBuffer<DrawIndirectCommand> draw_cmd;
[[vk::binding(6)]] Sampler hiz_sampler;

[[shader("compute")]]
[[numthreads(CULLING_MESH_COUNT, 1, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID, uniform CullCamera camera) -> void {
    let patch_index = thread_id.x;
    let patch_total = terrain.patch_count.x * terrain.patch_count.y;

    var emit = false;
    if (patch_index < patch_total) {
        let mask_word = patch_index / 32u;
        let mask_bit = 1u << (patch_index % 32u);
        let was_visible = (patch_visibility_mask[mask_word] & mask_bit) != 0u;

        let bounds = terrain_patch_bounds(terrain, patch_minmax, terrain_patch_coord(terrain, patch_index));
        let visible = is_terrain_patch_visible(bounds, camera, CULL_FLAGS, was_visible, hiz_image, hiz_sampler);
        emit = visible && (!HAS_FLAG(CULL_FLAGS, CullFlag.LatePass) || !was_visible);

        if (visible) {
            __atomic_or(patch_visibility_mask[mask_word], mask_bit, MemoryOrder::Relaxed);
        } else {
            __atomic_and(patch_visibility_mask[mask_word], ~mask_bit, MemoryOrder::Relaxed);
        }
    }

    let lane_count = emit ? 1u : 0u;
    let lane_offset = WavePrefixSum(lane_count);
    let wave_count = WaveActiveSum(lane_count);

    var base = 0u;
    if (WaveIsFirstLane() && wave_count > 0u) {
        base = __atomic_add(draw_cmd[0].instance_count, wave_count, MemoryOrder::Relaxed);
    }
    base = WaveReadLaneFirst(base);

    if (emit) {
        visible_patches[base + lane_offset] = patch_index;
    }
}
