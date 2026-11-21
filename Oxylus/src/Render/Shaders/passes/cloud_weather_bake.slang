module cloud_weather_bake;

import common;
import gpu;
import cloud_noise;
import cloud_cells;
import clouds;

[[vk::binding(0, 0)]] RWTexture2DArray<f32x4> cloud_weather_map;
[[vk::binding(1, 0)]] ConstantBuffer<Clouds> cloud_params;

static const i32 WEATHER_SIZE = 512;

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id.xy >= u32x2(WEATHER_SIZE)) || thread_id.z >= cloud_params.layer_count) {
        return;
    }

    let layer = cloud_params.layers[thread_id.z];
    let seed = layer.seed;
    let uv = (f32x2(thread_id.xy) + 0.5) / f32(WEATHER_SIZE);

    // the fbm huddles around 0.5, stretched so whole regions clear out or close in
    let coverage_region = smoothstep(0.25, 0.75, perlin_fbm2(uv, 2, 3, seed ^ 0x27D4EB2Fu));

    var field = f32x4(0.0);
    if (layer.form == CloudForm::Cumuliform) {
        let cell = cumulus_cell_field(uv, cloud_cell_params(layer), seed);
        field = f32x4(cell.height_fraction, cell.slope_code, coverage_region, cell.cloud_top_fraction);
    } else {
        let regions = perlin_fbm2(uv, 3, 4, seed);
        let cells = (1.0 - worley2(uv, 6, seed ^ 0x1B873593u)) * 0.625 +
                    (1.0 - worley2(uv, 12, seed ^ 0xCC9E2D51u)) * 0.25 +
                    (1.0 - worley2(uv, 24, seed ^ 0xE6546B64u)) * 0.125;
        field = f32x4(saturate(remap(cells, 1.0 - regions, 1.0, 0.0, 1.0)), 0.0, coverage_region, 0.0);
    }

    cloud_weather_map[thread_id] = field;
}
