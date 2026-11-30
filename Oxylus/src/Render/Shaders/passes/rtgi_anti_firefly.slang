import common;
import gpu;
import scene;
import rtgi_common;

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> half_res_depth_image;
[[vk::binding(2, 0)]] Texture2D<u32> half_res_face_normal_image;
[[vk::binding(3, 0)]] Texture2D<f32x4> diffuse_image;
[[vk::binding(4, 0)]] Texture2D<f32x2> diffuse2_image;
[[vk::binding(5, 0)]] RWTexture2D<f32x4> clamped_diffuse_image;
[[vk::binding(6, 0)]] RWTexture2D<f32x2> clamped_diffuse2_image;

static const f32 RTGI_ANTI_FIREFLY_RATIO = 2.0;
static const f32 RTGI_ANTI_FIREFLY_SURFACE_THRESHOLD = 0.5;

// the temporal result of a pixel may not be brighter than RTGI_ANTI_FIREFLY_RATIO times its brightest same surface
// neighbour. the history itself keeps the value, only what the post blur spreads is clamped
[[shader("compute")]]
[numthreads(8, 8, 1)]
func cs_main(u32x2 half_pixel : SV_DispatchThreadID, uniform RTGISettings settings) {
    if (any(half_pixel >= settings.half_size)) {
        return;
    }

    let load = u32x3(half_pixel, 0u);
    let sh_y = diffuse_image.Load(load);
    let co_cg = diffuse2_image.Load(load);
    let depth = half_res_depth_image.Load(load);

    let half_size = f32x2(settings.half_size);
    let max_texel = i32x2(settings.half_size) - 1;
    let uv = (f32x2(half_pixel) + 0.5) / half_size;
    let position = camera.world_position_from_linear_depth(uv, depth);
    let normal = com::decompress_normal_32(half_res_face_normal_image.Load(load));
    let rcp_pixel_width_ws = 1.0 / max(rtgi_pixel_width_ws(camera, uv, depth), 1.0e-8);

    var neighbour_max = 0.0;
    var neighbour_count = 0.0;
    for (i32 y = -1; y <= 1; y++) {
        for (i32 x = -1; x <= 1; x++) {
            let tap = i32x2(half_pixel) + i32x2(x, y);
            let is_in_bounds = and(all(tap >= 0), all(tap <= max_texel));
            let tap_load = u32x3(u32x2(clamp(tap, i32x2(0), max_texel)), 0u);
            let tap_depth = half_res_depth_image.Load(tap_load);
            let tap_uv = (f32x2(tap_load.xy) + 0.5) / half_size;
            let tap_position = camera.world_position_from_linear_depth(tap_uv, tap_depth);
            let tap_normal = com::decompress_normal_32(half_res_face_normal_image.Load(tap_load));
            let surface_weight = rtgi_calc_similar_surface_weight(
                rcp_pixel_width_ws, position, normal, tap_position, tap_normal, 4.0
            );

            let tap_y = diffuse_image.Load(tap_load).w;
            let is_neighbour = and(
                and(is_in_bounds, or(x != 0, y != 0)),
                and(tap_depth != 0.0, and(surface_weight > RTGI_ANTI_FIREFLY_SURFACE_THRESHOLD, isfinite(tap_y)))
            );
            neighbour_max = select(is_neighbour, max(neighbour_max, tap_y), neighbour_max);
            neighbour_count += f32(is_neighbour);
        }
    }

    let ceiling = RTGI_ANTI_FIREFLY_RATIO * neighbour_max;
    let is_firefly = and(and(depth != 0.0, neighbour_count > 0.0), sh_y.w > ceiling);
    let scale = select(is_firefly, ceiling / max(sh_y.w, 1.0e-8), 1.0);
    clamped_diffuse_image[half_pixel] = sh_y * scale;
    clamped_diffuse2_image[half_pixel] = co_cg * scale;
}
