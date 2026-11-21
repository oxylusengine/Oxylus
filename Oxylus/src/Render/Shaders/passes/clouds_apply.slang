module clouds_apply;

import common;
import gpu;
import scene;
import sky;
import clouds;
import cloud_shadow;
import cloud_ms_features;
import cloud_ms_weights;

[[vk::binding(0, 0)]] Sampler linear_repeat_sampler;
[[vk::binding(1, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(2, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(3, 0)]] ConstantBuffer<Atmosphere> atmosphere;
[[vk::binding(4, 0)]] ConstantBuffer<Clouds> cloud_params;
[[vk::binding(5, 0)]] Texture2D<f32> depth_image;
[[vk::binding(6, 0)]] Texture2DArray<f32x4> weather_map;
[[vk::binding(7, 0)]] Texture3D<f32x4> shape_noise;
[[vk::binding(8, 0)]] Texture2D<f32x4> sky_transmittance_lut;
[[vk::binding(9, 0)]] TextureCube<f32x4> sky_cubemap;
[[vk::binding(10, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> color_image;
[[vk::binding(11, 0)]] StorageImage2D<f32x2, ImageFormat::RG16F> velocity_image;
[[vk::binding(12, 0)]] Texture3D<f32x4> detail_noise;
[[vk::binding(13, 0)]] Texture2D<f32x4> curl_noise;
[[vk::binding(14, 0)]] Texture2D<f32x4> sky_multiscatter_lut;
[[vk::binding(15, 0)]] Texture2D<f32x4> reference_radiance;
[[vk::binding(16, 0)]] Texture2D<f32x2> reference_distance;
[[vk::binding(17, 0)]] Texture3D<f32> cloud_shadow_volume;
[[vk::binding(18, 0)]] Texture3D<f32> cloud_near_shadow_volume;

static const f32 TRANSMITTANCE_CUTOFF = 0.01;
static const f32 FINE_STEP_MIN_KM = 0.03;
static const f32 FINE_STEP_MAX_KM = 2.0;
static const f32 FINE_STEP_PER_KM = 0.006;
static const f32 COARSE_STEP_SCALE = 4.0;
// longer than the back up after a coarse hit, or detail that erodes the hit away would bounce between modes forever
static const u32 EMPTY_STEPS_TO_COARSE = 8;
static const u32 MS_OCTAVE_MAX = 8;
static const f32 AERIAL_STEP_COUNT = 24.0;
static const f32 SKY_TAP_NEAR_KM = 0.1;
static const f32 SKY_TAP_FAR_KM = 0.4;
static const f32 SKY_TAP_REACH_MAX_KM = 2.0;

func interleaved_gradient_noise(f32x2 p) -> f32 {
    let magic = f32x3(0.06711056, 0.00583715, 52.9829189);
    return frac(magic.z * frac(dot(p, magic.xy)));
}

// same units and sign as visbuffer_decode, previous minus current ndc in pixels
func camera_velocity(f32x3 world_position, f32x3 previous_world_position) -> f32x2 {
    let current_clip = mul(camera.projection_view, f32x4(world_position, 1.0));
    let previous_clip = mul(camera.previous_projection_view, f32x4(previous_world_position, 1.0));
    let is_valid = current_clip.w > 0.0 && previous_clip.w > 0.0;
    let delta_ndc = previous_clip.xy / previous_clip.w - current_clip.xy / current_clip.w;
    return select(is_valid, delta_ndc * 0.5 * camera.resolution, f32x2(0.0));
}

func sample_cloud(CloudLayer layer, f32x3 p_rel, f32 camera_distance_km, bool is_detailed) -> CloudSample {
    let h01 = cloud_height01(p_rel, layer, atmosphere.planet_radius);
    let p_km = p_rel - f32x3(0.0, atmosphere.planet_radius, 0.0);
    return cloud_density(
        weather_map, shape_noise, detail_noise, curl_noise, linear_repeat_sampler, layer, p_km, h01,
        camera_distance_km, is_detailed);
}

func sample_density(CloudLayer layer, f32x3 p_rel, f32 camera_distance_km, bool is_detailed) -> f32 {
    return sample_cloud(layer, p_rel, camera_distance_km, is_detailed).density;
}

func fine_step_km(CloudLayer layer, f32 t) -> f32 {
    return clamp(FINE_STEP_MIN_KM + t * FINE_STEP_PER_KM, FINE_STEP_MIN_KM, FINE_STEP_MAX_KM) * layer.step_scale;
}

func path_optical_depth(CloudLayer layer, f32x3 p_rel, f32x3 direction, f32 near_km, f32 far_km, f32 camera_distance_km) -> f32 {
    let near_density = sample_density(layer, p_rel + direction * near_km, camera_distance_km, false);
    let far_density = sample_density(layer, p_rel + direction * far_km, camera_distance_km, false);
    return (near_density * near_km + far_density * (far_km - near_km)) * layer.extinction_per_km;
}

// taps never reach past the top of the layer, so a sample just under it still sees the cloud between them
func sky_path_optical_depth(CloudLayer layer, f32x3 p_rel, f32x3 direction, f32x3 local_up, f32 to_top_km, f32 camera_distance_km) -> f32 {
    // tall towers need the far tap to reach the overhangs above, or their bases stay as bright as the tops
    let reach_km = clamp(0.25 * layer.layer_thickness_km, SKY_TAP_FAR_KM, SKY_TAP_REACH_MAX_KM);
    let far_km = min(reach_km, to_top_km / max(dot(direction, local_up), 0.1));
    let near_km = min(SKY_TAP_NEAR_KM, 0.5 * far_km);
    return path_optical_depth(layer, p_rel, direction, near_km, far_km, camera_distance_km);
}

struct SkyLight {
    f32x3 zenith;
    f32x3 average;
};

func sun_azimuth_tangent(f32x3 local_up) -> f32x3 {
    let sun_dir = cloud_params.sun_direction;
    let sun_flat = sun_dir - local_up * dot(sun_dir, local_up);
    let helper = select(abs(local_up.x) < 0.9, f32x3(1.0, 0.0, 0.0), f32x3(0.0, 0.0, 1.0));
    return normalize(select(dot(sun_flat, sun_flat) > 1.0e-6, sun_flat, cross(local_up, helper)));
}

// five upward paths (nubis 2023's directional ambient), reduced to the one optical depth a uniform sky would see
// through them, so a point in a uniform environment sees exactly that environment
func sky_optical_depth(CloudLayer layer, f32x3 p_rel, f32x3 local_up, f32 h01, f32 camera_distance_km) -> f32 {
    let toward = sun_azimuth_tangent(local_up);
    let side = cross(local_up, toward);
    let to_top_km = max(1.0 - h01, 0.0) * layer.layer_thickness_km;

    var visibility = exp(-sky_path_optical_depth(layer, p_rel, local_up, local_up, to_top_km, camera_distance_km));
    visibility += exp(-sky_path_optical_depth(layer, p_rel, normalize(local_up + toward), local_up, to_top_km, camera_distance_km));
    visibility += exp(-sky_path_optical_depth(layer, p_rel, normalize(local_up - toward), local_up, to_top_km, camera_distance_km));
    visibility += exp(-sky_path_optical_depth(layer, p_rel, normalize(local_up + side), local_up, to_top_km, camera_distance_km));
    visibility += exp(-sky_path_optical_depth(layer, p_rel, normalize(local_up - side), local_up, to_top_km, camera_distance_km));
    return -log(max(0.2 * visibility, 1.0e-4));
}

// three taps spread over the cloud between the sample and the base. fixed tap distances jumped past it near the
// base and lit the bottom 150 m as a bright band
func ground_optical_depth(CloudLayer layer, f32x3 p_rel, f32x3 local_up, f32 h01, f32 camera_distance_km) -> f32 {
    let to_base_km = max(h01, 0.0) * layer.layer_thickness_km;
    let segment_km = to_base_km / 3.0;
    let density0 = sample_density(layer, p_rel - local_up * (0.5 * segment_km), camera_distance_km, false);
    let density1 = sample_density(layer, p_rel - local_up * (1.5 * segment_km), camera_distance_km, false);
    let density2 = sample_density(layer, p_rel - local_up * (2.5 * segment_km), camera_distance_km, false);
    return (density0 + density1 + density2) * segment_km * layer.extinction_per_km;
}

// light leaving a cloud base reaches the ground over a disc about as wide as the base is high, so the cloud shadow on
// it is averaged over that disc instead of read at the one point straight below
func ground_cloud_transmittance(CloudShadowFrame shadow_frame, f32x3 local_up, f32 altitude_km) -> f32 {
    let center = local_up * atmosphere.planet_radius;
    let toward = sun_azimuth_tangent(local_up);
    let side = cross(local_up, toward);
    let radius = min(altitude_km, 0.5 * CLOUD_SHADOW_FAR_RADIUS_KM);
    var transmittance = exp(-cloud_shadow_optical_depth(cloud_shadow_volume, linear_clamp_sampler, shadow_frame, center));
    transmittance += exp(-cloud_shadow_optical_depth(cloud_shadow_volume, linear_clamp_sampler, shadow_frame, center + toward * radius));
    transmittance += exp(-cloud_shadow_optical_depth(cloud_shadow_volume, linear_clamp_sampler, shadow_frame, center - toward * radius));
    transmittance += exp(-cloud_shadow_optical_depth(cloud_shadow_volume, linear_clamp_sampler, shadow_frame, center + side * radius));
    transmittance += exp(-cloud_shadow_optical_depth(cloud_shadow_volume, linear_clamp_sampler, shadow_frame, center - side * radius));
    return 0.2 * transmittance;
}

struct LayerSegment {
    f32 start;
    f32 end;
    u32 index;
};


// each layer's near sun and sky taps only see its own density, the sun volume past them sees every layer
func march_layer(
    CloudLayer layer,
    f32x2 segment,
    f32x3 origin,
    f32x3 dir,
    f32 jitter,
    SkyLight sky,
    CloudShadowFrame shadow_frame,
    CloudShadowFrame near_shadow_frame,
    bool is_optical_depth,
    inout f32 transmittance,
    inout f32x3 radiance,
    inout f32 weighted_distance
) -> void {
    let t_start = segment.x;
    let t_end = segment.y;
    var t = t_start + jitter * fine_step_km(layer, t_start) * COARSE_STEP_SCALE;
    var is_fine = false;
    var empty_steps = 0u;

    let sun_dir = cloud_params.sun_direction;
    let cos_theta = dot(dir, sun_dir);
    // the droplet size and the phase of water or ice are per layer
    let phase = cloud_layer_phase(layer, cos_theta);
    let forward_peak = cloud_forward_peak(layer, cos_theta);

    // wrenninge's octaves on the mixture's mean cosine, each one more bounce that scatters less, reaches deeper
    // and is more isotropic. the phase of every octave only depends on the pixel
    let asymmetry = cloud_layer_asymmetry(layer);
    let octave_count = min(layer.ms_octave_count, MS_OCTAVE_MAX);
    f32 octave_weight[MS_OCTAVE_MAX];
    f32 octave_occlusion[MS_OCTAVE_MAX];
    var contribution = 1.0;
    var occlusion = 1.0;
    var eccentricity = 1.0;
    for (u32 octave = 0; octave < MS_OCTAVE_MAX; octave++) {
        octave_weight[octave] = contribution * com::henyey_greenstein_phase(eccentricity * asymmetry, cos_theta);
        octave_occlusion[octave] = occlusion;
        contribution *= layer.ms_contribution;
        occlusion *= layer.ms_occlusion;
        eccentricity *= layer.ms_eccentricity;
    }

    let transport = 1.0 - asymmetry;
    let is_neural = cloud_params.ms_model == CloudMsModel::Neural;

    CloudMsField field;
    field.weather_map = weather_map;
    field.shape_noise = shape_noise;
    field.detail_noise = detail_noise;
    field.curl_noise = curl_noise;
    field.shadow_volume = cloud_shadow_volume;
    field.near_shadow_volume = cloud_near_shadow_volume;
    field.repeat_sampler = linear_repeat_sampler;
    field.shadow_frame = shadow_frame;
    field.near_shadow_frame = near_shadow_frame;
    field.layer = layer;
    field.planet_radius = atmosphere.planet_radius;

    // coarse steps only test the base shape. the first hit backs up one coarse step and marches fine with
    // detail and lighting until enough empty samples in a row say the ray left the cloud
    for (u32 i = 0; i < layer.max_steps && t < t_end; i++) {
        let fine_dt = fine_step_km(layer, t);
        if (!is_fine) {
            let coarse_dt = fine_dt * COARSE_STEP_SCALE;
            if (sample_density(layer, origin + dir * t, t, false) <= 0.0) {
                t += coarse_dt;
                continue;
            }

            t = max(t - coarse_dt, t_start);
            is_fine = true;
            empty_steps = 0u;
            continue;
        }

        let sample_distance = t;
        let p_rel = origin + dir * sample_distance;
        let dt = min(fine_dt, t_end - t);
        t += fine_dt;

        let cloud = sample_cloud(layer, p_rel, sample_distance, true);
        let density = cloud.density;
        if (density <= 0.0) {
            empty_steps++;
            is_fine = empty_steps < EMPTY_STEPS_TO_COARSE;
            continue;
        }

        empty_steps = 0u;

        let sigma_t = density * layer.extinction_per_km;
        let step_transmittance = exp(-sigma_t * dt);

        if (!is_optical_depth) {
            field.camera_distance_km = sample_distance;
            let altitude = max(length(p_rel), atmosphere.planet_radius);
            let local_up = p_rel / altitude;
            let sun_cos_theta = dot(sun_dir, local_up);

            let transmittance_uv = transmittance_params_to_lut_uv(
                atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(altitude, sun_cos_theta));
            // the transmittance lut already reddens and dims a low sun. pbr's horizon fade on top of it took the
            // golden light off the clouds at sunset, so they only lose the sun once the planet blocks it
            let is_sun_up = !com::ray_sphere_intersect_nearest(p_rel, sun_dir, atmosphere.planet_radius).hasValue;
            let sun_color = cloud_params.sun_intensity * select(is_sun_up, 1.0, 0.0)
                * sky_transmittance_lut.SampleLevel(linear_clamp_sampler, transmittance_uv, 0.0).rgb;

            // the ground under the sample, lit by the sun through whatever cloud sits above it and by the sky
            let ground_uv = transmittance_params_to_lut_uv(
                atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(atmosphere.planet_radius, sun_cos_theta));
            let ground_irradiance = cloud_params.sun_intensity * saturate(sun_cos_theta)
                * sky_transmittance_lut.SampleLevel(linear_clamp_sampler, ground_uv, 0.0).rgb;
            let ground_radiance = atmosphere.terrain_albedo / PI * (
                ground_irradiance * ground_cloud_transmittance(shadow_frame, local_up, altitude - atmosphere.planet_radius)
                + PI * sky.zenith);

            var scattering = 0.0;
            var ambient = f32x3(0.0);
            if (is_neural) {
                // every escaping path ends in the sky or on the ground, so the ground takes what the sky does not
                let inputs = cloud_ms_inputs(field, p_rel, dir, sun_dir);
                let response = cloud_ms_eval(inputs.features);
                scattering = phase * exp(-inputs.sun_optical_depth)
                    + cloud_forward_peak_scattering(forward_peak, inputs.sun_optical_depth) + response.x / (4.0 * PI);
                ambient = lerp(ground_radiance, sky.average, saturate(response.y));
            } else {
                let tau_sun = cloud_sun_near_optical_depth(field, p_rel, sun_dir) + field.sun_far_optical_depth(p_rel, sun_dir);
                scattering = phase * exp(-tau_sun) + cloud_forward_peak_scattering(forward_peak, tau_sun);
                for (u32 octave = 1; octave < octave_count; octave++) {
                    scattering += octave_weight[octave] * exp(-octave_occlusion[octave] * tau_sun);
                }

                // slab diffusion between the cloud's two faces for an albedo 1 medium, the sky and the ground split
                // the environment by how far each one is in transport depth. an empty path leaves an even split
                let h01 = cloud_height01(p_rel, layer, atmosphere.planet_radius);
                let transport_up = transport * sky_optical_depth(layer, p_rel, local_up, h01, sample_distance);
                let transport_down = transport * ground_optical_depth(layer, p_rel, local_up, h01, sample_distance);
                let up_weight = (transport_down + layer.ms_extrapolation)
                    / (transport_up + transport_down + 2.0 * layer.ms_extrapolation);
                ambient = lerp(ground_radiance, sky.average, up_weight);
            }

            let source = sigma_t * (sun_color * scattering + ambient);
            let integrated = (source - source * step_transmittance) / max(sigma_t, 1.0e-6);
            radiance += transmittance * integrated;
        }

        weighted_distance += sample_distance * transmittance * (1.0 - step_transmittance);
        transmittance *= step_transmittance;
        if (transmittance < TRANSMITTANCE_CUTOFF) {
            break;
        }
    }
}

func composite_clouds(
    u32x2 pixel,
    f32x3 dir,
    f32 depth,
    f32 eye_altitude,
    u32 velocity_layer,
    f32 transmittance,
    f32x3 radiance,
    f32 weighted_distance
) -> void {
    // sky pixels carry no velocity, so reproject them at the clouds' transmittance weighted distance, or
    // as far away as the march reaches when the ray sees no cloud
    let opacity = 1.0 - transmittance;
    if (depth == 0.0) {
        let cloud_distance_km = select(opacity > 1.0e-4, weighted_distance / max(opacity, 1.0e-4), cloud_params.layers[0].max_distance_km);
        let world_position = camera.position.xyz + dir * (cloud_distance_km / CAMERA_SCALE_UNIT);
        // the cloud detail scrolled with the wind since last frame, which the reprojection has to follow
        let wind_delta = f32x3(cloud_params.layers[velocity_layer].wind_frame_delta_km.x, 0.0, cloud_params.layers[velocity_layer].wind_frame_delta_km.y);
        velocity_image[pixel] = camera_velocity(world_position, world_position - wind_delta / CAMERA_SCALE_UNIT);
    }

    // the atmosphere between the eye and the clouds, integrated like the sky view so far clouds fade into the same
    // sky. the background already carries the air in front of it, so only the cloud's own light is attenuated
    var aerial_luminance = f32x3(0.0);
    var aerial_transmittance = f32x3(1.0);
    if (opacity > 1.0e-4) {
        AtmosphereIntegrateInfo info = {};
        info.eye_pos = f32x3(0.0, eye_altitude, 0.0);
        info.eye_dir = dir;
        info.sun_dir = cloud_params.sun_direction;
        info.sun_intensity = cloud_params.sun_intensity;
        info.step_count = AERIAL_STEP_COUNT;
        info.t_max = weighted_distance / opacity;
        info.eval_multiscattering = true;
        let aerial = integrate_single_scattered_luminance(
            info, atmosphere, linear_clamp_sampler, sky_transmittance_lut, sky_multiscatter_lut);
        aerial_luminance = com::sanitize(max(aerial.luminance, 0.0));
        aerial_transmittance = aerial.transmittance;
    }

    let color = color_image[pixel];
    color_image[pixel] = f32x4(color.rgb * transmittance + radiance * aerial_transmittance + aerial_luminance * opacity, 1.0);
}

// bilinear over the accumulated sums, the 1/4 resolution image is far coarser than the render
func reference_texel(f32x2 uv, f32x2 size, i32x2 offset) -> i32x2 {
    let corner = floor(uv * size - 0.5);
    return clamp(i32x2(corner) + offset, i32x2(0), i32x2(size) - 1);
}

func sample_reference(f32x2 uv, out f32x4 radiance_sum, out f32x2 distance_sum) -> void {
    u32 width;
    u32 height;
    reference_radiance.GetDimensions(width, height);
    let size = f32x2(f32(width), f32(height));
    let weight = frac(uv * size - 0.5);
    let w00 = (1.0 - weight.x) * (1.0 - weight.y);
    let w10 = weight.x * (1.0 - weight.y);
    let w01 = (1.0 - weight.x) * weight.y;
    let w11 = weight.x * weight.y;
    let p00 = reference_texel(uv, size, i32x2(0, 0));
    let p10 = reference_texel(uv, size, i32x2(1, 0));
    let p01 = reference_texel(uv, size, i32x2(0, 1));
    let p11 = reference_texel(uv, size, i32x2(1, 1));
    radiance_sum = reference_radiance.Load(i32x3(p00, 0)) * w00 + reference_radiance.Load(i32x3(p10, 0)) * w10
        + reference_radiance.Load(i32x3(p01, 0)) * w01 + reference_radiance.Load(i32x3(p11, 0)) * w11;
    distance_sum = reference_distance.Load(i32x3(p00, 0)) * w00 + reference_distance.Load(i32x3(p10, 0)) * w10
        + reference_distance.Load(i32x3(p01, 0)) * w01 + reference_distance.Load(i32x3(p11, 0)) * w11;
}

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(
    u32x3 thread_id : SV_DispatchThreadID,
    uniform DebugView debug_view,
    uniform u32 reference_sample_index
) -> void {
    u32 width;
    u32 height;
    color_image.GetDimensions(width, height);
    if (any(thread_id.xy >= u32x2(width, height))) {
        return;
    }

    let uv = (f32x2(thread_id.xy) + 0.5) / f32x2(f32(width), f32(height));
    let pixel = thread_id.xy;

    if (debug_view == DebugView::CloudWeatherMap) {
        let weather = weather_map.SampleLevel(linear_repeat_sampler, f32x3(uv, 0.0), 0.0);
        color_image[pixel] = f32x4(weather.r, weather.g, weather.b, 1.0);
        return;
    }

    if (debug_view == DebugView::CloudShapeNoise) {
        let base = shape_noise.SampleLevel(linear_repeat_sampler, f32x3(uv, 0.5), 0.0).r;
        color_image[pixel] = f32x4(base, base, base, 1.0);
        return;
    }

    let is_optical_depth = debug_view == DebugView::CloudOpticalDepth;
    let dir = camera.ray_dir_uv(uv);
    // clamped to the ground like Atmosphere::get_eye_pos, so the clouds agree with the sky view below y = 0
    let camera_km = camera.position.xyz * CAMERA_SCALE_UNIT;
    let eye_altitude = max(camera_km.y, 0.0) + atmosphere.planet_radius + PLANET_RADIUS_OFFSET;
    let origin = f32x3(camera_km.x, eye_altitude, camera_km.z);

    let depth = depth_image.Load(i32x3(i32x2(pixel), 0));
    let scene_distance = select(
        depth > 0.0,
        length(camera.unproject_uv(uv, depth) - camera.position.xyz) * CAMERA_SCALE_UNIT,
        1.0e9);

    let is_split = debug_view == DebugView::CloudReferenceSplit;
    if (is_split && pixel.x == width / 2u) {
        color_image[pixel] = f32x4(1.0);
        return;
    }

    let is_reference = debug_view == DebugView::CloudReference || (is_split && pixel.x > width / 2u);
    if (is_reference) {
        f32x4 radiance_sum;
        f32x2 distance_sum;
        sample_reference(uv, radiance_sum, distance_sum);
        let sample_count = f32(reference_sample_index + 1u);
        let reference_transmittance = saturate(radiance_sum.a / sample_count);
        let mean_distance = select(distance_sum.y > 0.0, distance_sum.x / max(distance_sum.y, 1.0), 0.0);
        let reference_weighted_distance = mean_distance * (1.0 - reference_transmittance);
        composite_clouds(
            pixel, dir, depth, eye_altitude, 0u, reference_transmittance, radiance_sum.rgb / sample_count,
            reference_weighted_distance);
        return;
    }

    // every layer's span along the ray, a layer that never shows gets an empty one that sorts last
    LayerSegment segments[CLOUD_LAYER_COUNT];
    for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
        let layer = cloud_params.layers[i];
        let segment = cloud_shell_segment(
            origin, dir, atmosphere.planet_radius, layer.layer_bottom_km, layer.layer_thickness_km);
        let end = min(min(segment.y, scene_distance), layer.max_distance_km);
        let is_visible = i < cloud_params.layer_count && end > segment.x;
        segments[i].start = select(is_visible, segment.x, 1.0e30);
        segments[i].end = select(is_visible, end, 0.0);
        segments[i].index = i;
    }

    // front to back, an insertion sort is plenty for this few layers
    for (u32 i = 1; i < CLOUD_LAYER_COUNT; i++) {
        for (u32 j = i; j > 0u && segments[j].start < segments[j - 1u].start; j--) {
            let swapped = segments[j];
            segments[j] = segments[j - 1u];
            segments[j - 1u] = swapped;
        }
    }

    var transmittance = 1.0;
    var radiance = f32x3(0.0);
    var weighted_distance = 0.0;
    // the sky velocity follows the wind of the frontmost layer that actually hid something, since that is the
    // cloud the reprojected pixel is mostly made of
    var velocity_layer = 0u;
    var has_velocity_layer = false;

    let frame_offset = 5.588238 * f32(cloud_params.frame_index % 64u);
    let jitter = interleaved_gradient_noise(f32x2(pixel) + frame_offset);
    let sun_dir = cloud_params.sun_direction;
    let world_up = f32x3(0.0, 1.0, 0.0);
    let toward_sun = sun_azimuth_tangent(world_up);
    let sun_side = cross(world_up, toward_sun);
    // the cube bakes a sun term into every direction, subtracted here so the sun is not lit twice
    let eye_sun_uv = transmittance_params_to_lut_uv(
        atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(eye_altitude, sun_dir.y));
    let cube_sun_color = cloud_params.sky_cube_sun_ambient * cloud_params.sun_intensity / PI
        * sky_transmittance_lut.SampleLevel(linear_clamp_sampler, eye_sun_uv, 0.0).rgb;
    let zenith_direction = world_up;
    let toward_direction = normalize(world_up + toward_sun);
    let away_direction = normalize(world_up - toward_sun);
    let left_direction = normalize(world_up + sun_side);
    let right_direction = normalize(world_up - sun_side);
    SkyLight sky;
    sky.zenith = max(sky_cubemap.SampleLevel(linear_clamp_sampler, zenith_direction, 0.0).rgb
        - cube_sun_color * saturate(dot(zenith_direction, sun_dir)), 0.0);
    let toward = max(sky_cubemap.SampleLevel(linear_clamp_sampler, toward_direction, 0.0).rgb
        - cube_sun_color * saturate(dot(toward_direction, sun_dir)), 0.0);
    let away = max(sky_cubemap.SampleLevel(linear_clamp_sampler, away_direction, 0.0).rgb
        - cube_sun_color * saturate(dot(away_direction, sun_dir)), 0.0);
    let left = max(sky_cubemap.SampleLevel(linear_clamp_sampler, left_direction, 0.0).rgb
        - cube_sun_color * saturate(dot(left_direction, sun_dir)), 0.0);
    let right = max(sky_cubemap.SampleLevel(linear_clamp_sampler, right_direction, 0.0).rgb
        - cube_sun_color * saturate(dot(right_direction, sun_dir)), 0.0);
    sky.average = 0.2 * (sky.zenith + toward + away + left + right);
    let shadow_height_range = cloud_shadow_height_range(cloud_params);
    let shadow_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, sun_dir, shadow_height_range, CLOUD_SHADOW_FAR_RADIUS_KM);
    let near_shadow_frame = cloud_shadow_frame(
        camera.position.xyz, atmosphere.planet_radius, sun_dir, shadow_height_range, CLOUD_SHADOW_NEAR_RADIUS_KM);

    for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
        if (transmittance < TRANSMITTANCE_CUTOFF || segments[i].end <= segments[i].start) {
            break;
        }

        let before = transmittance;
        let layer_index = segments[i].index;
        march_layer(
            cloud_params.layers[layer_index], f32x2(segments[i].start, segments[i].end), origin, dir, jitter,
            sky, shadow_frame, near_shadow_frame, is_optical_depth, transmittance, radiance, weighted_distance);

        let is_first_hit = !has_velocity_layer && transmittance < before;
        velocity_layer = select(is_first_hit, layer_index, velocity_layer);
        has_velocity_layer = has_velocity_layer || is_first_hit;
    }

    if (is_optical_depth) {
        let value = 1.0 - transmittance;
        color_image[pixel] = f32x4(value, value, value, 1.0);
        return;
    }

    composite_clouds(pixel, dir, depth, eye_altitude, velocity_layer, transmittance, radiance, weighted_distance);
}
