import common;
import gpu;
import scene;
import rmvsm;

[[vk::binding(0)]] RWTexture2DArray<u32, ImageFormat::R32UI> page_table;
[[vk::binding(1)]] StructuredBuffer<u32> layer_dirty_mask;
[[vk::binding(2)]] StructuredBuffer<u32> layer_incomplete_mask;

func is_only_dirty_layer(u32 layer, u32 mip_bit) -> bool {
    for (var other = 0u; other < VSM_POINT_SPOT_LAYER_COUNT; other++) {
        if (other != layer && (layer_dirty_mask[other] & mip_bit) != 0u) {
            return false;
        }
    }

    return true;
}

// takes the pages away again that didn't get all of their casters. Lighting uses a coarser one instead of what is missing a
// shadow, and the next frame asks for them again, with more room as the pages that were completed stay
[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform VSMPointSpotContext ctx
) -> void {
    let mip_bit = 1u << u32(ctx.curr_mip);
    let layer = thread_id.z;
    if ((layer_incomplete_mask[layer] & mip_bit) == 0u || any(thread_id.xy >= u32(VSM_POINT_SPOT_PAGE_TABLE_SIZE >> ctx.curr_mip))) {
        return;
    }

    // had all the room there is, so it would never get any better
    if (is_only_dirty_layer(layer, mip_bit)) {
        return;
    }

    let page = VSMPageMetadata(page_table.Load(thread_id));
    if (page.is_backed() && page.is_dirty()) {
        page_table.Store(thread_id, u32(VSMPageState.Visible));
    }
}
