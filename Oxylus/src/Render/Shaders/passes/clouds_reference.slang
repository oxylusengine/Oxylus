module clouds_reference;

import common;
import gpu;
import scene;
import sky;
import cloud_path_trace;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(2, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(3, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(4, 0)]] Texture2D<f32> depth_image;
[[vk::binding(5, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(6, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(7, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(8, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(9, 0)]] Texture2D<f32x4> sky_transmittance_lut;
[[vk::binding(10, 0)]] Texture2D<f32x4> sky_view_lut;
[[vk::binding(11, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA32F> reference_radiance;
[[vk::binding(12, 0)]] StorageImage2D<f32x2, ImageFormat::RG32F> reference_distance;

[[shader("compute")]]
[[numthreads(8, 8, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform Atmosphere *atmosphere,
    uniform u32 sample_index
) -> void {
    u32 width;
    u32 height;
    reference_radiance.GetDimensions(width, height);
    if (any(thread_id.xy >= u32x2(width, height))) {
        return;
    }

    let pixel = thread_id.xy;
    var rng = cloud_rng_create(pixel, sample_index);
    let jitter = f32x2(cloud_rng_next(rng), cloud_rng_next(rng));
    let uv = (f32x2(pixel) + jitter) / f32x2(f32(width), f32(height));

    u32 depth_width;
    u32 depth_height;
    depth_image.GetDimensions(depth_width, depth_height);
    let depth_pixel = min(u32x2(uv * f32x2(f32(depth_width), f32(depth_height))), u32x2(depth_width - 1u, depth_height - 1u));
    let depth = depth_image.Load(i32x3(i32x2(depth_pixel), 0));
    let scene_distance = select(
        depth > 0.0,
        length(camera.unproject_uv(uv, depth) - camera.position.xyz) * CAMERA_SCALE_UNIT,
        1.0e9);

    let camera_km = camera.position.xyz * CAMERA_SCALE_UNIT;
    let eye_altitude = max(camera_km.y, 0.0) + atmosphere.planet_radius + PLANET_RADIUS_OFFSET;

    CloudPathTraceResources resources;
    resources.weather_map = weather_map;
    resources.shape_noise = shape_noise;
    resources.detail_noise = detail_noise;
    resources.curl_noise = curl_noise;
    resources.sky_transmittance_lut = sky_transmittance_lut;
    resources.sky_view_lut = sky_view_lut;
    resources.repeat_sampler = linear_repeat_sampler;
    resources.clamp_sampler = linear_clamp_sampler;
    resources.cloud_params = cloud_params;
    resources.atmosphere = atmosphere;

    CloudPathTraceRay ray;
    ray.origin = f32x3(camera_km.x, eye_altitude, camera_km.z);
    ray.direction = camera.ray_dir_uv(uv);
    ray.scene_distance_km = scene_distance;
    ray.sky_eye_pos = atmosphere.get_eye_pos(camera.position.xyz);

    let result = trace_cloud_path(resources, ray, rng);

    let is_first_sample = sample_index == 0u;
    let previous_radiance = select(is_first_sample, f32x4(0.0), reference_radiance[pixel]);
    let previous_distance = select(is_first_sample, f32x2(0.0), reference_distance[pixel]);
    let is_collided = result.first_distance_km >= 0.0;
    reference_radiance[pixel] = previous_radiance + f32x4(result.radiance(), result.transmittance);
    reference_distance[pixel] = previous_distance
        + select(is_collided, f32x2(result.first_distance_km, 1.0), f32x2(0.0));
}
