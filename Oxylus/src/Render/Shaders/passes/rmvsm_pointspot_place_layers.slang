import common;
import gpu;
import scene;
import rmvsm;

#include <rmvsm_pointspot.slang>

[[vk::binding(0)]] StructuredBuffer<u32> active_layers;
[[vk::binding(1)]] StructuredBuffer<DispatchIndirectCommand> cull_meshes_cmd;
// how many chunks a layer has, and then where in the list they start
[[vk::binding(2)]] RWStructuredBuffer<u32> layer_cursors;
[[vk::binding(3)]] RWStructuredBuffer<u32> chunk_count;
[[vk::binding(4)]] RWStructuredBuffer<DispatchIndirectCommand> cull_meshlets_cmd;
[[vk::binding(5)]] RWStructuredBuffer<u32> layer_incomplete_mask;

// a layer is drawn with all of its chunks or not at all. If they shared what room there is, each could miss some of them
// in every frame and none would ever be complete
[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_main(
    u32 thread_id : SV_DispatchThreadID,
    uniform VSMPointSpotContext ctx
) -> void {
    if (thread_id >= cull_meshes_cmd[0].y) {
        return;
    }

    // one that is too large for the list draws what fits, it wouldn't get more room in any other frame
    let layer = active_layers[thread_id];
    let count = min(layer_cursors[layer], VSM_POINT_SPOT_MAX_CHUNKS);
    if (count == 0u) {
        return;
    }

    let base = __atomic_add(chunk_count[0], count, MemoryOrder::Relaxed);
    if (base + count > VSM_POINT_SPOT_MAX_CHUNKS) {
        layer_cursors[layer] = VSM_POINT_SPOT_MAX_CHUNKS;
        vsm_mark_incomplete(layer_incomplete_mask, layer, ctx.curr_mip);
        return;
    }

    layer_cursors[layer] = base;
    __atomic_max(cull_meshlets_cmd[0].x, base + count, MemoryOrder::Relaxed);
}
