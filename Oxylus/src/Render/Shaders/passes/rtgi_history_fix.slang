import common;
import gpu;
import scene;
import rtgi_common;

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> half_res_depth_image;
[[vk::binding(2, 0)]] Texture2D<u32> half_res_face_normal_image;
[[vk::binding(3, 0)]] [[format("r16ui")]] Texture2D<u32> sample_count_image;
[[vk::binding(4, 0)]] Texture2D<f32x4> diffuse_image;
[[vk::binding(5, 0)]] Texture2D<f32x2> diffuse2_image;
[[vk::binding(6, 0)]] RWTexture2D<f32x4> fixed_diffuse_image;
[[vk::binding(7, 0)]] RWTexture2D<f32x2> fixed_diffuse2_image;

static const f32 RTGI_HISTORY_FIX_MAX_STRIDE = 4.0;
static const i32 RTGI_HISTORY_FIX_RADIUS = 2;

// a pixel with little history is replaced by a sparse 5x5 reconstruction of its surface. the stride grows as the
// history gets shorter and taps with longer history weigh more, so a disocclusion borrows from its converged edge
[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_main(u32x2 half_pixel : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (any(half_pixel >= settings.half_size)) {
        return;
    }

    let load = u32x3(half_pixel, 0u);
    let own_sh_y = diffuse_image.Load(load);
    let own_co_cg = diffuse2_image.Load(load);
    let depth = half_res_depth_image.Load(load);
    let sample_count = max(rtgi_unpack_normal_count(sample_count_image.Load(load)), 0.0);
    let youth = saturate(1.0 - sample_count / max(settings.fast_convergence_samples, 1.0));
    let is_enabled = (settings.flags & RTGI_SETTINGS_FLAG_HISTORY_FIX) != 0u;
    let stride = select(is_enabled, RTGI_HISTORY_FIX_MAX_STRIDE * youth, 0.0);
    if (or(depth == 0.0, stride < 1.0)) {
        fixed_diffuse_image[half_pixel] = own_sh_y;
        fixed_diffuse2_image[half_pixel] = own_co_cg;
        return;
    }

    let half_size = f32x2(settings.half_size);
    let max_texel = i32x2(settings.half_size) - 1;
    let uv = (f32x2(half_pixel) + 0.5) / half_size;
    let position = camera.world_position_from_linear_depth(uv, depth);
    let normal = com::decompress_normal_32(half_res_face_normal_image.Load(load));
    let rcp_pixel_width_ws = 1.0 / max(rtgi_pixel_width_ws(camera, uv, depth), 1.0e-8);
    let plane_threshold_px = 2.0 + stride;

    var sh_y_sum = f32x4(0.0);
    var co_cg_sum = f32x2(0.0);
    var weight_sum = 0.0;
    for (i32 y = -RTGI_HISTORY_FIX_RADIUS; y <= RTGI_HISTORY_FIX_RADIUS; y++) {
        for (i32 x = -RTGI_HISTORY_FIX_RADIUS; x <= RTGI_HISTORY_FIX_RADIUS; x++) {
            let tap = i32x2(round(f32x2(half_pixel) + f32x2(f32(x), f32(y)) * stride));
            let is_in_bounds = and(all(tap >= 0), all(tap <= max_texel));
            let tap_load = u32x3(u32x2(clamp(tap, i32x2(0), max_texel)), 0u);
            let tap_depth = half_res_depth_image.Load(tap_load);
            let tap_uv = (f32x2(tap_load.xy) + 0.5) / half_size;
            let tap_position = camera.world_position_from_linear_depth(tap_uv, tap_depth);
            let tap_normal = com::decompress_normal_32(half_res_face_normal_image.Load(tap_load));
            let tap_count = max(rtgi_unpack_normal_count(sample_count_image.Load(tap_load)), 0.0);
            let tap_sh_y = diffuse_image.Load(tap_load);
            let tap_co_cg = diffuse2_image.Load(tap_load);

            let geometry_weight = rtgi_calc_similar_surface_weight(
                rcp_pixel_width_ws, position, normal, tap_position, tap_normal, plane_threshold_px
            ) * rtgi_calc_similar_normal_weight(normal, tap_normal);
            let is_valid = and(
                and(is_in_bounds, tap_depth != 0.0),
                and(all(isfinite(tap_sh_y)), all(isfinite(tap_co_cg)))
            );
            let weight = select(is_valid, geometry_weight * (1.0 + tap_count), 0.0);
            sh_y_sum += tap_sh_y * weight;
            co_cg_sum += tap_co_cg * weight;
            weight_sum += weight;
        }
    }

    let has_weight = weight_sum > 1.0e-6;
    fixed_diffuse_image[half_pixel] = select(has_weight, sh_y_sum / max(weight_sum, 1.0e-6), own_sh_y);
    fixed_diffuse2_image[half_pixel] = select(has_weight, co_cg_sum / max(weight_sum, 1.0e-6), own_co_cg);
}
