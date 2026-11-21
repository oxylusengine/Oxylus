module cloud_shadow_near_volume;

import common;
import gpu;
import scene;
import clouds;
import cloud_shadow;
import cloud_shadow_bake;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(2, 0)]] ConstantBuffer<Atmosphere> atmosphere;
[[vk::binding(3, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(4, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(5, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(6, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(7, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(8, 0)]] StorageImage3D<f32, ImageFormat::R16F> near_volume;
[[vk::binding(9, 0)]] Texture3D<f32> far_volume;

static const f32 BRIDGE_STEP_KM = 0.1;
static const u32 MAX_BRIDGE_STEPS = 16;

// the near cascade sits inside the far one, so past its sunward end a column marches on to the next far slice and reads
// everything beyond from there exactly
[[shader("compute")]]
[[numthreads(8, 8, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id.xy >= u32x2(CLOUD_SHADOW_RESOLUTION))) {
        return;
    }

    let height_range = cloud_shadow_height_range(cloud_params);
    let near_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, cloud_params.sun_direction, height_range,
        CLOUD_SHADOW_NEAR_RADIUS_KM);
    let far_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, cloud_params.sun_direction, height_range,
        CLOUD_SHADOW_FAR_RADIUS_KM);
    CloudShadowBake bake;
    bake.weather_map = weather_map;
    bake.shape_noise = shape_noise;
    bake.detail_noise = detail_noise;
    bake.curl_noise = curl_noise;
    bake.repeat_sampler = linear_repeat_sampler;
    bake.planet_radius = atmosphere.planet_radius;

    let end = cloud_shadow_texel_point(near_frame, thread_id.xy, f32(CLOUD_SHADOW_SLICES - 1));
    let bridge_km = cloud_shadow_next_slice_km(far_frame, end);
    let count = clamp(u32(ceil(bridge_km / BRIDGE_STEP_KM)), 1u, MAX_BRIDGE_STEPS);
    let step = bridge_km / f32(count);
    let filter_radius = max(0.5 * step, bake.lateral_radius(near_frame));
    var tau = 0.0;
    for (u32 s = 0; s < count; s++) {
        tau += bake.extinction(cloud_params, end + near_frame.sun * ((f32(s) + 0.5) * step), filter_radius) * step;
    }

    tau += cloud_shadow_slice_optical_depth(far_volume, far_frame, end + near_frame.sun * bridge_km).x;
    bake.bake_column(cloud_params, near_frame, thread_id.xy, tau, near_volume);
}
