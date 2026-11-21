module cloud_sun_probe;

import common;
import gpu;
import scene;
import clouds;
import cloud_shadow;
import cloud_ms_features;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(2, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(3, 0)]] ConstantBuffer<Atmosphere> atmosphere;
[[vk::binding(4, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(5, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(6, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(7, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(8, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(9, 0)]] Texture3D<f32> cloud_shadow_volume;
[[vk::binding(10, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA32F> probe_image;
[[vk::binding(11, 0)]] Texture3D<f32> cloud_near_shadow_volume;

static const u32 MAX_ATTEMPTS = 32;
static const u32 MAX_EXACT_STEPS = 16384;

func probe_hash(u32 x) -> u32 {
    var v = x * 747796405u + 2891336453u;
    v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    return (v >> 22u) ^ v;
}

func probe_unit(u32 x) -> f32 {
    return f32(probe_hash(x) >> 8u) * (1.0 / 16777216.0);
}

// the sun optical depth marched finely all the way out of the layer, with detail everywhere like the path tracer
func exact_optical_depth(CloudMsField field, f32x3 p_rel, f32x3 sun_dir) -> f32 {
    let layer_top = field.planet_radius + field.layer.layer_bottom_km + field.layer.layer_thickness_km;
    let top = ray_sphere_span(p_rel, sun_dir, layer_top).y;
    var tau = 0.0;
    var t = 0.0;
    for (u32 i = 0; i < MAX_EXACT_STEPS && t < top; i++) {
        let dt = select(t < 0.08, 0.01, select(t < 2.0, 0.02, 0.04));
        tau += field.extinction(p_rel + sun_dir * (t + 0.5 * dt), 0.0, true) * dt;
        t += dt;
    }

    return tau;
}

// one random point inside a cloud of the first layer per texel, between min_km and max_km from the camera.
// (realtime, exact, distance, 1) as transmittances, the last channel is 0 when no point was found
[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID, uniform u32 salt, uniform f32 min_km, uniform f32 max_km) -> void {
    u32 width;
    u32 height;
    probe_image.GetDimensions(width, height);
    if (any(thread_id.xy >= u32x2(width, height))) {
        return;
    }

    let layer = cloud_params.layers[0];
    let sun_dir = cloud_params.sun_direction;
    let camera_km = camera.position.xyz * CAMERA_SCALE_UNIT;

    CloudMsField field;
    field.weather_map = weather_map;
    field.shape_noise = shape_noise;
    field.detail_noise = detail_noise;
    field.curl_noise = curl_noise;
    field.shadow_volume = cloud_shadow_volume;
    field.near_shadow_volume = cloud_near_shadow_volume;
    field.repeat_sampler = linear_repeat_sampler;
    let height_range = cloud_shadow_height_range(cloud_params);
    field.shadow_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, sun_dir, height_range, CLOUD_SHADOW_FAR_RADIUS_KM);
    field.near_shadow_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, sun_dir, height_range, CLOUD_SHADOW_NEAR_RADIUS_KM);
    field.layer = layer;
    field.planet_radius = atmosphere.planet_radius;

    let index = thread_id.y * width + thread_id.x;
    var result = f32x4(0.0);
    for (u32 attempt = 0; attempt < MAX_ATTEMPTS && result.w == 0.0; attempt++) {
        let key = (index * MAX_ATTEMPTS + attempt) * 4u + salt * 0x9E3779B9u;
        let angle = 2.0 * PI * probe_unit(key);
        let distance_km = sqrt(lerp(min_km * min_km, max_km * max_km, probe_unit(key + 1u)));
        let h01 = probe_unit(key + 2u);
        let xz = camera_km.xz + f32x2(cos(angle), sin(angle)) * distance_km;
        let altitude = atmosphere.planet_radius + layer.layer_bottom_km + h01 * layer.layer_thickness_km;
        let p_rel = normalize(f32x3(xz.x, atmosphere.planet_radius, xz.y)) * altitude;
        field.camera_distance_km = distance_km;

        let is_cloud = field.extinction(p_rel, 0.0, true) > 0.0;
        let is_sun_up = !com::ray_sphere_intersect_nearest(p_rel, sun_dir, atmosphere.planet_radius).hasValue;
        if (is_cloud && is_sun_up) {
            let realtime =
                cloud_sun_near_optical_depth(field, p_rel, sun_dir) + field.sun_far_optical_depth(p_rel, sun_dir);
            result = f32x4(exp(-realtime), exp(-exact_optical_depth(field, p_rel, sun_dir)), distance_km, 1.0);
        }
    }

    probe_image[thread_id.xy] = result;
}
