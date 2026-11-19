module clouds_apply;

import common;
import gpu;
import scene;
import sky;
import clouds;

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

static const f32 TRANSMITTANCE_CUTOFF = 0.01;
static const f32 FINE_STEP_MIN_KM = 0.03;
static const f32 FINE_STEP_MAX_KM = 0.4;
static const f32 FINE_STEP_PER_KM = 0.006;
static const f32 COARSE_STEP_SCALE = 4.0;
// longer than the back up after a coarse hit, or detail that erodes the hit away would bounce between modes forever
static const u32 EMPTY_STEPS_TO_COARSE = 8;
static const u32 LIGHT_TAP_COUNT = 6;
static const f32 POWDER_DEPTH_KM = 0.05;
static const u32 MS_OCTAVE_COUNT = 4;
static const f32 AERIAL_STEP_COUNT = 24.0;
static const f32 SKY_TAP_NEAR_KM = 0.1;
static const f32 SKY_TAP_FAR_KM = 0.4;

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

func sample_density(CloudLayer layer, f32x3 p_rel, f32 camera_distance_km, bool is_detailed) -> f32 {
    let h01 = cloud_height01(p_rel, layer, atmosphere.planet_radius);
    let p_km = p_rel - f32x3(0.0, atmosphere.planet_radius, 0.0);
    return cloud_density(
        weather_map, shape_noise, detail_noise, curl_noise, linear_repeat_sampler, layer, p_km, h01,
        camera_distance_km, is_detailed);
}

func sun_optical_depth(CloudLayer layer, f32x3 p_rel, f32 camera_distance_km) -> f32 {
    var tau = 0.0;
    var previous = 0.0;
    for (u32 i = 0; i < LIGHT_TAP_COUNT; i++) {
        let distance = layer.light_step_km * exp2(f32(i));
        tau += sample_density(layer, p_rel + cloud_params.sun_direction * distance, camera_distance_km, i < 2) * layer.extinction_per_km * (distance - previous);
        previous = distance;
    }

    return tau;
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
    let far_km = min(SKY_TAP_FAR_KM, to_top_km / max(dot(direction, local_up), 0.1));
    let near_km = min(SKY_TAP_NEAR_KM, 0.5 * far_km);
    return path_optical_depth(layer, p_rel, direction, near_km, far_km, camera_distance_km);
}

// sky light takes the clearest of five upward paths, straight up alone leaves walls under overhangs black
func sky_optical_depth(CloudLayer layer, f32x3 p_rel, f32x3 local_up, f32 h01, f32 camera_distance_km) -> f32 {
    let helper = select(abs(local_up.x) < 0.9, f32x3(1.0, 0.0, 0.0), f32x3(0.0, 0.0, 1.0));
    let tangent = normalize(cross(local_up, helper));
    let bitangent = cross(local_up, tangent);
    let to_top_km = max(1.0 - h01, 0.0) * layer.layer_thickness_km;

    var tau = sky_path_optical_depth(layer, p_rel, local_up, local_up, to_top_km, camera_distance_km);
    tau = min(tau, sky_path_optical_depth(layer, p_rel, normalize(local_up + tangent), local_up, to_top_km, camera_distance_km));
    tau = min(tau, sky_path_optical_depth(layer, p_rel, normalize(local_up - tangent), local_up, to_top_km, camera_distance_km));
    tau = min(tau, sky_path_optical_depth(layer, p_rel, normalize(local_up + bitangent), local_up, to_top_km, camera_distance_km));
    tau = min(tau, sky_path_optical_depth(layer, p_rel, normalize(local_up - bitangent), local_up, to_top_km, camera_distance_km));
    return tau;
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

struct LayerSegment {
    f32 start;
    f32 end;
    u32 index;
};


// no cross layer shadows, each layer's sun and sky taps only see its own density
func march_layer(
    CloudLayer layer,
    f32x2 segment,
    f32x3 origin,
    f32x3 dir,
    f32 jitter,
    f32x3 sky_light,
    f32x3 ground_sun,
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
    // the droplet size is per layer, so the phase is too
    let phase = com::henyey_greenstein_draine_phase(layer.droplet_diameter_um, cos_theta);

    // the cubemap holds cosine weighted sky light, an isotropic medium sees half of it from each hemisphere.
    // the sky view lut carries no ground, so the bounce is the terrain lit by the sun and that same sky
    let sky_ambient = 0.5 * layer.ambient_strength * sky_light;
    let ground_sun_ambient = 0.5 * layer.ambient_strength * atmosphere.terrain_albedo * ground_sun;
    let ground_sky_ambient = 0.5 * layer.ambient_strength * atmosphere.terrain_albedo * sky_light;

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

        let density = sample_density(layer, p_rel, sample_distance, true);
        if (density <= 0.0) {
            empty_steps++;
            is_fine = empty_steps < EMPTY_STEPS_TO_COARSE;
            continue;
        }

        empty_steps = 0u;

        let sigma_t = density * layer.extinction_per_km;
        let step_transmittance = exp(-sigma_t * dt);

        if (!is_optical_depth) {
            let altitude = max(length(p_rel), atmosphere.planet_radius);
            let local_up = p_rel / altitude;
            let sun_cos_theta = dot(sun_dir, local_up);
            let tau_sun = sun_optical_depth(layer, p_rel, sample_distance);

            // wrenninge's octaves, each one more bounce that scatters less and reaches deeper. the droplet phase
            // is a spike within a degree of the sun and almost zero elsewhere, so the later octaves carry a broad
            // forward lobe for the silver lining and a backward one for front lit faces (frostbite 5.7)
            var scattering = 0.0;
            var sun_transmission = 0.0;
            var contribution_sum = 0.0;
            var contribution = 1.0;
            var occlusion = 1.0;
            var forward_g = layer.ms_forward_g;
            var backward_g = layer.ms_backward_g;
            for (u32 octave = 0; octave < MS_OCTAVE_COUNT; octave++) {
                let is_single = octave == 0u;
                let dual_phase = lerp(
                    com::henyey_greenstein_phase(forward_g, cos_theta),
                    com::henyey_greenstein_phase(-backward_g, cos_theta),
                    layer.ms_backward_weight);
                let octave_phase = select(is_single, phase, dual_phase);
                let octave_transmittance = exp(-tau_sun * occlusion);
                scattering += contribution * octave_phase * octave_transmittance;
                sun_transmission += contribution * octave_transmittance;
                contribution_sum += contribution;
                contribution *= layer.ms_contribution;
                occlusion *= layer.ms_occlusion;
                forward_g *= select(is_single, 1.0, layer.ms_eccentricity);
                backward_g *= select(is_single, 1.0, layer.ms_eccentricity);
            }

            // powder (horizon 2015): thin fringes in-scatter less than the inside. it keys off local extinction
            // over a short path rather than the sun path, which would dim every face toward the sun
            let powder = 1.0 - exp(-2.0 * sigma_t * POWDER_DEPTH_KM);
            let powder_view = saturate(0.5 - 0.5 * cos_theta);
            scattering *= lerp(1.0, powder, layer.powder_strength * powder_view);

            let transmittance_uv = transmittance_params_to_lut_uv(
                atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(altitude, sun_cos_theta));
            // the transmittance lut already reddens and dims a low sun. pbr's horizon fade on top of it took the
            // golden light off the clouds at sunset, so they only lose the sun once the planet blocks it
            let is_sun_up = !com::ray_sphere_intersect_nearest(p_rel, sun_dir, atmosphere.planet_radius).hasValue;
            let sun_color = cloud_params.sun_intensity * select(is_sun_up, 1.0, 0.0)
                * sky_transmittance_lut.SampleLevel(linear_clamp_sampler, transmittance_uv, 0.0).rgb;

            let h01 = cloud_height01(p_rel, layer, atmosphere.planet_radius);
            let sky_visibility = exp(-sky_optical_depth(layer, p_rel, local_up, h01, sample_distance));
            let ground_visibility = exp(-ground_optical_depth(layer, p_rel, local_up, h01, sample_distance));
            // the ground under a cloud sits in its shadow, which the sample's own sun path stands in for. lit
            // ground bounce left bases brighter than the rest of the cloud
            let ground_shadow = sun_transmission / contribution_sum;
            let ground_ambient = ground_sun_ambient * ground_shadow + ground_sky_ambient;
            let ambient = sky_ambient * sky_visibility + ground_ambient * ground_visibility;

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

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID, uniform DebugView debug_view) -> void {
    u32 width;
    u32 height;
    color_image.GetDimensions(width, height);
    if (any(thread_id.xy >= u32x2(width, height))) {
        return;
    }

    let uv = (f32x2(thread_id.xy) + 0.5) / f32x2(f32(width), f32(height));
    let pixel = thread_id.xy;

    if (debug_view == DebugView::CloudWeatherMap) {
        let envelope = cloud_envelope(weather_map, linear_repeat_sampler, cloud_params.layers[0], uv * cloud_params.layers[0].weather_extent_km, 0.3);
        color_image[pixel] = f32x4(envelope.value, envelope.weather_field, envelope.type, 1.0);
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
    let sky_light = sky_cubemap.SampleLevel(linear_clamp_sampler, f32x3(0.0, 1.0, 0.0), 0.0).rgb;
    let ground_sun_uv = transmittance_params_to_lut_uv(
        atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(atmosphere.planet_radius, sun_dir.y));
    let ground_sun = cloud_params.sun_intensity * smoothstep(-0.1, 0.3, sun_dir.y) * saturate(sun_dir.y) / PI
        * sky_transmittance_lut.SampleLevel(linear_clamp_sampler, ground_sun_uv, 0.0).rgb;

    for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
        if (transmittance < TRANSMITTANCE_CUTOFF || segments[i].end <= segments[i].start) {
            break;
        }

        let before = transmittance;
        let layer_index = segments[i].index;
        march_layer(
            cloud_params.layers[layer_index], f32x2(segments[i].start, segments[i].end), origin, dir, jitter,
            sky_light, ground_sun, is_optical_depth, transmittance, radiance, weighted_distance);

        let is_first_hit = !has_velocity_layer && transmittance < before;
        velocity_layer = select(is_first_hit, layer_index, velocity_layer);
        has_velocity_layer = has_velocity_layer || is_first_hit;
    }

    if (is_optical_depth) {
        let value = 1.0 - transmittance;
        color_image[pixel] = f32x4(value, value, value, 1.0);
        return;
    }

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
