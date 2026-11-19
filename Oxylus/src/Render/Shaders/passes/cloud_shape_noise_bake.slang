module cloud_shape_noise_bake;

import common;
import gpu;
import cloud_noise;

[[vk::binding(0, 0)]] StorageImage3D<f32x4, ImageFormat::RGBA8> cloud_shape_noise;

static const u32 SHAPE_SEED = 1337u;
static const i32 SHAPE_SIZE = 128;
// 1st and 99th percentile of the raw base, which otherwise only spans about 0.24 to 0.55
static const f32 BASE_LOW = 0.24;
static const f32 BASE_HIGH = 0.55;
static const f32 BILLOW_DEPTH = 0.35;

func inverted_worley(f32x3 coord, i32 cell_count) -> f32 {
    return 1.0 - worley3(coord, cell_count, SHAPE_SEED + u32(cell_count));
}

[[shader("compute")]]
[[numthreads(8, 8, 8)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id >= u32x3(SHAPE_SIZE))) {
        return;
    }

    let coord = (f32x3(thread_id) + 0.5) / f32(SHAPE_SIZE);

    let g = inverted_worley(coord, 8) * 0.625 + inverted_worley(coord, 16) * 0.25 + inverted_worley(coord, 32) * 0.125;
    let b = inverted_worley(coord, 16) * 0.625 + inverted_worley(coord, 32) * 0.25 + inverted_worley(coord, 64) * 0.125;
    let a = inverted_worley(coord, 32) * 0.75 + inverted_worley(coord, 64) * 0.25;

    // perlin keeps the lumps connected and varied, the worley borders cut creases into them at three sizes.
    // the textbook remap(perlin, 0, 1, worley, 1) let worley dominate and gave every cloud the same bubbles
    let perlin = perlin_fbm3(coord, 4, 4, SHAPE_SEED);
    let billows = inverted_worley(coord, 4) * 0.5 + inverted_worley(coord, 8) * 0.3 + inverted_worley(coord, 16) * 0.2;
    let raw = perlin - (1.0 - billows) * BILLOW_DEPTH;
    let r = saturate(remap(raw, BASE_LOW, BASE_HIGH, 0.0, 1.0));

    cloud_shape_noise[thread_id] = f32x4(r, g, b, a);
}
