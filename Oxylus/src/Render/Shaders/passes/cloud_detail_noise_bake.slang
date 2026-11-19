module cloud_detail_noise_bake;

import common;
import gpu;
import cloud_noise;

[[vk::binding(0, 0)]] StorageImage3D<f32x4, ImageFormat::RGBA8> cloud_detail_noise;

static const u32 DETAIL_SEED = 4242u;
static const i32 DETAIL_SIZE = 64;
// 1st and 99th percentile of each raw fBm, which otherwise only spans about 0.37 to 0.92
static const f32 LOW_MIN = 0.369;
static const f32 LOW_MAX = 0.922;
static const f32 HIGH_MIN = 0.365;
static const f32 HIGH_MAX = 0.922;
// same for the wisps, whose alligator gaps rarely pass 0.47
static const f32 WISP_MIN = 0.016;
static const f32 WISP_MAX = 0.47;

func inverted_worley(f32x3 coord, i32 cell_count) -> f32 {
    return 1.0 - worley3(coord, cell_count, DETAIL_SEED + u32(cell_count));
}

func worley_fbm(f32x3 coord, i32 a, i32 b, i32 c) -> f32 {
    return inverted_worley(coord, a) * 0.625 + inverted_worley(coord, b) * 0.25 + inverted_worley(coord, c) * 0.125;
}

[[shader("compute")]]
[[numthreads(4, 4, 4)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id >= u32x3(DETAIL_SIZE))) {
        return;
    }

    let coord = (f32x3(thread_id) + 0.5) / f32(DETAIL_SIZE);
    let low = saturate(remap(worley_fbm(coord, 4, 8, 16), LOW_MIN, LOW_MAX, 0.0, 1.0));
    let high = saturate(remap(worley_fbm(coord, 8, 16, 32), HIGH_MIN, HIGH_MAX, 0.0, 1.0));

    // nubis' curly wisps: alligator creases pulled through a curl warp, so the filaments curl and tear
    let wisp_low_raw = alligator_fbm3(coord + curl3(coord, 2, DETAIL_SEED) * (0.6 / 4.0), 4, 3, DETAIL_SEED ^ 0xA5A5u);
    let wisp_high_raw = alligator_fbm3(coord + curl3(coord, 4, DETAIL_SEED ^ 7u) * (0.6 / 8.0), 8, 3, DETAIL_SEED ^ 0x5A5Au);
    let wisp_low = saturate(remap(wisp_low_raw, WISP_MIN, WISP_MAX, 0.0, 1.0));
    let wisp_high = saturate(remap(wisp_high_raw, WISP_MIN, WISP_MAX, 0.0, 1.0));

    cloud_detail_noise[thread_id] = f32x4(low, high, wisp_low, wisp_high);
}
