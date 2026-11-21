module cloud_ms_capture;

import common;
import gpu;
import scene;
import clouds;
import cloud_shadow;
import cloud_path_trace;
import cloud_ms_features;

// one thread traces one path of one record, every path of a record finds the same point from the record's own random
// stream. the buffer holds the features and group id of each record, path 0 writes those, then the sun, sky, ground
// and truncated flag of every path, which the host averages. a ray that never collides writes a group id of -1 so the
// host drops it
static const u32 FEATURE_FLOATS = CLOUD_MS_FEATURE_COUNT + 1u;
static const u32 PATH_FLOATS = CLOUD_MS_TARGET_COUNT + 1u;
static const f32 NO_SCENE_LIMIT_KM = 1.0e9;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(2, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(3, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(4, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(5, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(6, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(7, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(8, 0)]] Texture2D<f32x4> sky_transmittance_lut;
[[vk::binding(9, 0)]] Texture2D<f32x4> sky_view_lut;
[[vk::binding(10, 0)]] Texture3D<f32> cloud_shadow_volume;
[[vk::binding(11, 0)]] RWStructuredBuffer<f32> records;
[[vk::binding(12, 0)]] Texture3D<f32> cloud_near_shadow_volume;

[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform Atmosphere *atmosphere,
    uniform u32 record_offset,
    uniform u32 record_count,
    uniform u32 group_id,
    uniform u32 path_count,
    uniform u32 seed
) -> void {
    if (thread_id.x >= record_count * path_count) {
        return;
    }

    let record = thread_id.x / path_count;
    let path = thread_id.x % path_count;
    let record_index = record_offset + record;
    var rng = cloud_rng_create(u32x2(record_index, seed), group_id);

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

    // the same eye and rays as clouds_apply
    let uv = f32x2(cloud_rng_next(rng), cloud_rng_next(rng));
    let view_dir = camera.ray_dir_uv(uv);
    let camera_km = camera.position.xyz * CAMERA_SCALE_UNIT;
    let camera_rel = f32x3(camera_km.x, max(camera_km.y, 0.0) + atmosphere.planet_radius + PLANET_RADIUS_OFFSET, camera_km.z);

    let intervals = build_intervals(resources, camera_rel, view_dir, NO_SCENE_LIMIT_KM, true);
    var flight_steps_left = MAX_TRACK_STEPS;
    let collision = sample_free_flight(resources, intervals, camera_rel, view_dir, camera_rel, flight_steps_left, rng);

    let targets_base = record_count * FEATURE_FLOATS + (record * path_count + path) * PATH_FLOATS;
    if (!collision.is_hit) {
        if (path == 0u) {
            records[record * FEATURE_FLOATS + CLOUD_MS_FEATURE_COUNT] = -1.0;
        }

        return;
    }

    let p_rel = camera_rel + view_dir * collision.t;
    if (path == 0u) {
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
            camera.position.xyz, atmosphere.planet_radius, cloud_params.sun_direction, height_range,
            CLOUD_SHADOW_FAR_RADIUS_KM);
        field.near_shadow_frame = cloud_shadow_frame(
            camera.position.xyz, atmosphere.planet_radius, cloud_params.sun_direction, height_range,
            CLOUD_SHADOW_NEAR_RADIUS_KM);
        field.layer = cloud_params.layers[collision.layer];
        field.planet_radius = atmosphere.planet_radius;
        field.camera_distance_km = collision.t;

        let inputs = cloud_ms_inputs(field, p_rel, view_dir, cloud_params.sun_direction);
        for (u32 i = 0; i < CLOUD_MS_FEATURE_COUNT; i++) {
            records[record * FEATURE_FLOATS + i] = inputs.features[i];
        }

        records[record * FEATURE_FLOATS + CLOUD_MS_FEATURE_COUNT] = f32(group_id);
    }

    var path_rng = cloud_rng_create(u32x2(record_index, path + 1u), seed ^ group_id ^ 0xA511E9B3u);
    let targets = trace_point_scattering(resources, p_rel, view_dir, collision.layer, camera_rel, path_rng);
    records[targets_base] = targets.sun;
    records[targets_base + 1u] = targets.sky;
    records[targets_base + 2u] = targets.ground;
    records[targets_base + 3u] = targets.truncated;
}
