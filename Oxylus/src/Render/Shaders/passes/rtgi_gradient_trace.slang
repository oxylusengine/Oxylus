import common;
import gpu;
import scene;
import hit;
import pbr;
import sky;
import rmvsm;
import rtgi_common;

#include <passes/rtgi_rt_common.slang>

[[vk::binding(18, 0)]] RWStructuredBuffer<RTGIGradientRecord> gradient_records;
[[vk::binding(19, 0)]] RWTexture2D<f32x4> gradient_image;

static const f32 RTGI_GRADIENT_DEPTH_RELATIVE_TOLERANCE = 0.05;
static const f32 RTGI_GRADIENT_DEPTH_PIXEL_TOLERANCE = 4.0;

[[shader("raygeneration")]]
[[require(spvRayTracingKHR)]]
func rgs_main() -> void {
    let stratum_index = DispatchRaysIndex().y * 128u + DispatchRaysIndex().x;

    u32 half_width;
    u32 half_height;
    half_res_depth.GetDimensions(half_width, half_height);
    let half_size = u32x2(half_width, half_height);
    let strata_size = rtgi_gradient_strata_size(half_size);
    if (stratum_index >= strata_size.x * strata_size.y) {
        return;
    }

    let record = gradient_records[stratum_index];
    gradient_records[stratum_index].is_valid = 0u;
    if (record.is_valid == 0u) {
        return;
    }

    let radiance = rtgi_retrace_radiance(
        record.origin,
        com::decompress_normal_32(record.packed_dir),
        record.t_min,
        record.hit_seed
    );
    let y_new = com::rgb_to_ycocg(radiance).x;

    // the same mapping the reproject pass uses for the previous frame, with this frame's matrices and jitter
    let clip = mul(camera.projection_view, f32x4(record.origin, 1.0));
    let uv = clip.xy / clip.w * 0.5 + 0.5 + camera.temporalaa_jitter / camera.resolution;
    let is_in_screen = and(clip.w > 0.0, and(all(uv > 0.0), all(uv < 1.0)));
    if (!is_in_screen) {
        return;
    }

    let half_pixel = min(u32x2(uv * f32x2(half_size)), half_size - 1u);
    let current_depth = half_res_depth.Load(u32x3(half_pixel, 0u));
    if (current_depth == 0.0) {
        return;
    }

    let pixel_uv = (f32x2(half_pixel) + 0.5) / f32x2(half_size);
    let origin_depth = abs(mul(camera.view, f32x4(record.origin, 1.0)).z);
    let depth_tolerance = RTGI_GRADIENT_DEPTH_RELATIVE_TOLERANCE * origin_depth +
                          RTGI_GRADIENT_DEPTH_PIXEL_TOLERANCE * rtgi_pixel_width_ws(camera, pixel_uv, current_depth);
    if (abs(current_depth - origin_depth) > depth_tolerance) {
        return;
    }

    gradient_image[half_pixel / RTGI_GRADIENT_STRATUM] = f32x4(y_new - record.y, max(y_new, record.y), 1.0, 0.0);
}
