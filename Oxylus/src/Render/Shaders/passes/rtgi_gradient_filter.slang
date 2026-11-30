import common;
import gpu;
import scene;
import rtgi_common;

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> half_res_depth_image;
[[vk::binding(2, 0)]] Texture2D<u32> half_res_face_normal_image;
[[vk::binding(3, 0)]] Texture2D<f32x4> gradient_image;
[[vk::binding(4, 0)]] RWTexture2D<f32x4> filtered_gradient_image;
[[vk::binding(5, 0)]] RWTexture2D<f32> lambda_image;
[[vk::binding(6, 0)]] ConstantBuffer<HistogramLuminance> exposure_buffer;

static const f32 RTGI_GRADIENT_DEAD_ZONE = 0.05;
// changes are measured against at least this much display brightness, so wiggles too dark to see count for nothing
static const f32 RTGI_GRADIENT_DISPLAY_FLOOR = 0.02;
static const f32 RTGI_GRADIENT_FILTER_EPSILON = 1.0e-6;

func rtgi_gradient_representative(u32x2 stratum, u32x2 half_size) -> u32x2 {
    return min(stratum * RTGI_GRADIENT_STRATUM + RTGI_GRADIENT_STRATUM / 2u, half_size - 1u);
}

[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_main(u32x2 stratum : SV_DispatchThreadID, uniform RTGISettings settings, uniform u32 iteration) {
    let strata_size = rtgi_gradient_strata_size(settings.half_size);
    if (any(stratum >= strata_size)) {
        return;
    }

    let half_size = f32x2(settings.half_size);
    let center_pixel = rtgi_gradient_representative(stratum, settings.half_size);
    let center_depth = half_res_depth_image.Load(u32x3(center_pixel, 0u));
    let center_uv = (f32x2(center_pixel) + 0.5) / half_size;
    let center_position = camera.world_position_from_linear_depth(center_uv, center_depth);
    let center_normal = com::decompress_normal_32(half_res_face_normal_image.Load(u32x3(center_pixel, 0u)));
    let rcp_pixel_width_ws = 1.0 / max(rtgi_pixel_width_ws(camera, center_uv, center_depth), 1.0e-8);

    let step = i32(1u << iteration);
    let px_threshold = 4.0 * f32(step) * 4.0;
    let kernel_weights = f32x3(1.0, 2.0, 1.0);

    var sum_xy = f32x2(0.0);
    var sum_valid = 0.0;
    var sum_kernel = 0.0;
    for (i32 y = -1; y <= 1; y++) {
        for (i32 x = -1; x <= 1; x++) {
            let tap = i32x2(stratum) + i32x2(x, y) * step;
            let is_in_bounds = and(all(tap >= 0), all(tap < i32x2(strata_size)));
            let tap_stratum = u32x2(clamp(tap, i32x2(0), i32x2(strata_size) - 1));
            let tap_pixel = rtgi_gradient_representative(tap_stratum, settings.half_size);
            let tap_depth = half_res_depth_image.Load(u32x3(tap_pixel, 0u));
            let tap_uv = (f32x2(tap_pixel) + 0.5) / half_size;
            let tap_position = camera.world_position_from_linear_depth(tap_uv, tap_depth);
            let tap_normal = com::decompress_normal_32(half_res_face_normal_image.Load(u32x3(tap_pixel, 0u)));

            let edge_weight = rtgi_calc_similar_surface_weight(
                rcp_pixel_width_ws, center_position, center_normal, tap_position, tap_normal, px_threshold
            ) * rtgi_calc_similar_normal_weight(tap_normal, center_normal);
            let is_centre = and(x == 0, y == 0);
            // a stratum whose representative is sky has no surface to compare, it takes every surface tap
            let tap_edge = select(
                is_centre,
                1.0,
                select(tap_depth == 0.0, 0.0, select(center_depth == 0.0, 1.0, edge_weight))
            );
            let weight = select(is_in_bounds, kernel_weights[x + 1] * kernel_weights[y + 1] * tap_edge, 0.0);

            let value = gradient_image.Load(u32x3(tap_stratum, 0u));
            sum_xy += weight * value.z * value.xy;
            sum_valid += weight * value.z;
            sum_kernel += weight;
        }
    }

    filtered_gradient_image[stratum] = f32x4(
        sum_xy / max(sum_valid, RTGI_GRADIENT_FILTER_EPSILON),
        sum_valid / max(sum_kernel, RTGI_GRADIENT_FILTER_EPSILON),
        0.0
    );
}

[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_lambda(u32x2 stratum : SV_DispatchThreadID, uniform RTGISettings settings) {
    let strata_size = rtgi_gradient_strata_size(settings.half_size);
    if (any(stratum >= strata_size)) {
        return;
    }

    let gradient = gradient_image.Load(u32x3(stratum, 0u));
    let exposure = rtgi_current_exposure(settings, exposure_buffer.exposure);
    let relative_change = abs(gradient.x) / max(gradient.y, RTGI_GRADIENT_DISPLAY_FLOOR / exposure);
    lambda_image[stratum] = select(
        gradient.z > 0.0,
        saturate((relative_change - RTGI_GRADIENT_DEAD_ZONE) * settings.temporal_gradient_gain),
        0.0
    );
}
