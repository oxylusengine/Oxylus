module cloud_weather_bake;

import common;
import gpu;
import cloud_noise;

[[vk::binding(0, 0)]] RWTexture2DArray<f32x4> cloud_weather_map;

static const i32 WEATHER_SIZE = 512;

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID, uniform u32x4 seeds_low, uniform u32x4 seeds_high) -> void {
    if (any(thread_id.xy >= u32x2(WEATHER_SIZE)) || thread_id.z >= CLOUD_LAYER_COUNT) {
        return;
    }

    let seed = select(thread_id.z < 4u, seeds_low[thread_id.z & 3u], seeds_high[thread_id.z & 3u]);
    let uv = (f32x2(thread_id.xy) + 0.5) / f32(WEATHER_SIZE);

    let regions = perlin_fbm2(uv, 3, 4, seed);
    let cells = (1.0 - worley2(uv, 6, seed ^ 0x1B873593u)) * 0.625 +
                (1.0 - worley2(uv, 12, seed ^ 0xCC9E2D51u)) * 0.25 +
                (1.0 - worley2(uv, 24, seed ^ 0xE6546B64u)) * 0.125;

    let cloud_field = saturate(remap(cells, 1.0 - regions, 1.0, 0.0, 1.0));
    let cloud_type = perlin_fbm2(uv, 2, 2, seed ^ 0x85EBCA6Bu);

    cloud_weather_map[thread_id] = f32x4(cloud_field, cloud_type, 0.0, 0.0);
}
