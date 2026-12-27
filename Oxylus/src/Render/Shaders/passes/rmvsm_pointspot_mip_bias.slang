import common;
import gpu;
import scene;
import rmvsm;

[[vk::binding(0)]] RWStructuredBuffer<VSMMipBias> mip_bias;
[[vk::binding(1)]] StructuredBuffer<VSMPageAllocator> allocator;
[[vk::binding(2)]] RWStructuredBuffer<VSMPointSpotView> views;

constexpr static f32 BIAS_STEP = 0.25;
// a page that finds no memory lets light through walls, so there is some left for what a frame adds
constexpr static f32 MAX_USED_PAGES = 0.9 * f32(VSM_PHYSICAL_PAGE_COUNT);
// what the pages in use have to drop to before a finer mip gets another try. A camera that stands still never gets there,
// so it can't go back and forth between two mips
constexpr static f32 RETRY_RATIO = 0.8;

[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_apply(u32 thread_id : SV_DispatchThreadID) -> void {
    if (thread_id < VSM_POINT_SPOT_LAYER_COUNT) {
        views[thread_id].mip_bias = mip_bias[0].value;
    }
}

// runs after the pages were allocated, and picks the bias of the next frame
[[shader("compute")]]
[[numthreads(1, 1, 1)]]
func cs_update() -> void {
    // everything on screen, with what got no memory
    let kept_page_count = VSM_PHYSICAL_PAGE_COUNT - allocator[0].free_page_count - allocator[0].evictable_page_count;
    let page_count = kept_page_count + allocator[0].active_request_count;

    var bias = mip_bias[0];
    if (f32(page_count) > MAX_USED_PAGES) {
        // no mip takes less than a quarter of the pages of the one before, so this never goes too far
        let excess = log2(f32(page_count) / MAX_USED_PAGES) * 0.5;
        bias.value += max(ceil(excess / BIAS_STEP), 1.0) * BIAS_STEP;
        bias.fitting_page_count = 0u;
    } else if (bias.fitting_page_count == 0u) {
        bias.fitting_page_count = page_count;
    } else if (f32(page_count) < f32(bias.fitting_page_count) * RETRY_RATIO) {
        bias.value -= BIAS_STEP;
    }

    bias.value = clamp(bias.value, 0.0, f32(VSM_POINT_SPOT_MIP_COUNT - 1));
    mip_bias[0] = bias;
}
