module cloud_density_probe;

import common;
import gpu;
import clouds;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(2, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(3, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(4, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(5, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(6, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA32F> probe_image;

func probe_hash(u32 x) -> u32 {
    var v = x * 747796405u + 2891336453u;
    v = ((v >> ((v >> 28u) + 4u)) ^ v) * 277803737u;
    return (v >> 22u) ^ v;
}

func probe_unit(u32 x) -> f32 {
    return f32(probe_hash(x) >> 8u) * (1.0 / 16777216.0);
}

// one random point inside the first layer per texel, with and without detail
[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID, uniform u32 salt) -> void {
    u32 width;
    u32 height;
    probe_image.GetDimensions(width, height);
    if (any(thread_id.xy >= u32x2(width, height))) {
        return;
    }

    let layer = cloud_params.layers[0];
    let index = thread_id.y * width + thread_id.x;
    let key = index * 4u + salt * 0x9E3779B9u;
    let xz = f32x2(probe_unit(key), probe_unit(key + 1u)) * layer.weather_extent_km;
    let h01 = probe_unit(key + 2u);
    let distance_km = probe_unit(key + 3u) * layer.detail_distance_km;
    let p_km = f32x3(xz.x, layer.layer_bottom_km + h01 * layer.layer_thickness_km, xz.y);

    let detailed = cloud_density(
        weather_map, shape_noise, detail_noise, curl_noise, linear_repeat_sampler, layer, p_km, h01, distance_km, true);
    let bound = cloud_density(
        weather_map, shape_noise, detail_noise, curl_noise, linear_repeat_sampler, layer, p_km, h01, distance_km, false);
    probe_image[thread_id.xy] = f32x4(detailed.density, bound.density, h01, 1.0);
}
