module cloud_shadow_volume;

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
[[vk::binding(8, 0)]] StorageImage3D<f32, ImageFormat::R16F> shadow_volume;

// past the sunward end a low sun crosses a few hundred km of layer. the steps grow with distance, even ones long enough
// to get there thinned the clouds the way wide filters do
static const f32 TAIL_FIRST_STEP_KM = 0.25;
static const f32 TAIL_STEP_GROWTH = 1.04;
static const u32 MAX_TAIL_STEPS = 128;

// the far cascade
[[shader("compute")]]
[[numthreads(8, 8, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id.xy >= u32x2(CLOUD_SHADOW_RESOLUTION))) {
        return;
    }

    let frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, cloud_params.sun_direction, cloud_shadow_height_range(cloud_params),
        CLOUD_SHADOW_FAR_RADIUS_KM);
    CloudShadowBake bake;
    bake.weather_map = weather_map;
    bake.shape_noise = shape_noise;
    bake.detail_noise = detail_noise;
    bake.curl_noise = curl_noise;
    bake.repeat_sampler = linear_repeat_sampler;
    bake.planet_radius = atmosphere.planet_radius;
    let lateral_radius = bake.lateral_radius(frame);

    // from the sunward end to where the ray finally leaves the highest layer
    let end = cloud_shadow_texel_point(frame, thread_id.xy, f32(CLOUD_SHADOW_SLICES - 1));
    let exit = ray_sphere_span(end, frame.sun, frame.planet_radius + frame.height_max_km);
    let tail_start = max(exit.x, 0.0);
    let tail_length = select(exit.y > exit.x, max(exit.y - tail_start, 0.0), 0.0);
    var tau = 0.0;
    var t = 0.0;
    for (u32 s = 0; s < MAX_TAIL_STEPS && t < tail_length; s++) {
        let dt = min(TAIL_FIRST_STEP_KM * pow(TAIL_STEP_GROWTH, f32(s)), tail_length - t);
        let p = end + frame.sun * (tail_start + t + 0.5 * dt);
        tau += bake.extinction(cloud_params, p, max(0.5 * dt, lateral_radius)) * dt;
        t += dt;
    }

    bake.bake_column(cloud_params, frame, thread_id.xy, tau, shadow_volume);
}
