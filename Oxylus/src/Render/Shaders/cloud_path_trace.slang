module cloud_path_trace;

import common;
import gpu;
import scene;
import sky;
import clouds;

public static const u32 REFERENCE_MAX_BOUNCES = 65536;
// a training path runs inside one thread of a dispatch, so its tail has to fit under the driver's timeout. the walks
// cut here are deep inside dense cloud and carry almost no sun
static const u32 CAPTURE_MAX_BOUNCES = 8192;
static const u32 CAPTURE_TRACK_BUDGET = 1u << 21;
public static const f32 REFERENCE_MAX_PATH_KM = 150.0;
static const u32 MAX_SEGMENTS = CLOUD_LAYER_COUNT * 2;
static const u32 MAX_BOUNDS = MAX_SEGMENTS * 2;
public static const u32 MAX_TRACK_STEPS = 16384;
static const f32 RATIO_CUTOFF = 1.0e-3;
static const f32 GROUND_OFFSET_KM = 0.005;
static const f32 FAR_AWAY_KM = 1.0e30;

public struct CloudPathTraceResources {
    public Texture2DArray<f32x4> weather_map;
    public Texture3D<f32x4> shape_noise;
    public Texture3D<f32x4> detail_noise;
    public Texture2D<f32x4> curl_noise;
    public Texture2D<f32x4> sky_transmittance_lut;
    public Texture2D<f32x4> sky_view_lut;
    public Sampler repeat_sampler;
    public Sampler clamp_sampler;
    public ConstantBuffer<Clouds> cloud_params;
    public Atmosphere *atmosphere;
};

// origin is planet centre relative in km, sky_eye_pos is what atmosphere.get_eye_pos gives for the camera
public struct CloudPathTraceRay {
    public f32x3 origin;
    public f32x3 direction;
    public f32 scene_distance_km;
    public f32x3 sky_eye_pos;
};

public struct CloudPathTraceResult {
    public f32x3 sun_single;
    public f32x3 sun_multiple;
    public f32x3 sky;
    public f32x3 ground;
    public f32 transmittance;
    public f32 first_distance_km;

    public f32x3 radiance() {
        return sun_single + sun_multiple + sky + ground;
    }
};

// pcg32 stream, seeded by hashing the pixel and then the sample index so every (pixel, sample) pair gets its own
// sequence and consecutive dispatches never repeat numbers
public struct CloudRng {
    public u32 state;
};

func pcg_hash(u32 value) -> u32 {
    let state = value * 747796405u + 2891336453u;
    let word = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
    return (word >> 22u) ^ word;
}

public func cloud_rng_create(u32x2 pixel, u32 sample_index) -> CloudRng {
    CloudRng rng;
    rng.state = pcg_hash(pixel.x + pcg_hash(pixel.y + pcg_hash(sample_index)));
    return rng;
}

// [0, 1). an lcg step with the pcg output permutation, re-hashing the state instead cycles after ~2^16 draws, which
// a deep path with many null collisions reaches
public func cloud_rng_next(inout CloudRng rng) -> f32 {
    rng.state = rng.state * 747796405u + 2891336453u;
    let word = ((rng.state >> ((rng.state >> 28u) + 4u)) ^ rng.state) * 277803737u;
    return f32(((word >> 22u) ^ word) >> 8u) * (1.0 / 16777216.0);
}

public struct CloudIntervals {
    public u32 count;
    public f32 low[MAX_BOUNDS];
    public f32 high[MAX_BOUNDS];
    public f32 majorant[MAX_BOUNDS];
    public u32 layer_mask[MAX_BOUNDS];
};

public struct CloudCollision {
    public bool is_hit;
    public f32 t;
    public u32 layer;
};

func ground_distance(f32x3 origin, f32x3 dir, f32 planet_radius) -> f32 {
    let span = ray_sphere_span(origin, dir, planet_radius);
    let is_hit = span.y > span.x && span.x > 0.0;
    return select(is_hit, span.x, FAR_AWAY_KM);
}

func layer_density(CloudPathTraceResources res, u32 layer_index, f32x3 p_rel, f32 camera_distance_km) -> f32 {
    let layer = res.cloud_params.layers[layer_index];
    let h01 = cloud_height01(p_rel, layer, res.atmosphere.planet_radius);
    let p_km = p_rel - f32x3(0.0, res.atmosphere.planet_radius, 0.0);
    let cloud = cloud_density(
        res.weather_map, res.shape_noise, res.detail_noise, res.curl_noise, res.repeat_sampler, layer, p_km, h01,
        camera_distance_km, true);
    return cloud.density * layer.extinction_per_km;
}

// the shell of every active layer along the ray, split at every crossing so the majorant is constant between two
// bounds. primary rays keep the real time per layer limits, the rest stop at the path cap
public func build_intervals(
    CloudPathTraceResources res,
    f32x3 origin,
    f32x3 dir,
    f32 scene_distance_km,
    bool is_primary
) -> CloudIntervals {
    let planet_radius = res.atmosphere.planet_radius;
    let t_ground = ground_distance(origin, dir, planet_radius);

    f32 seg_start[MAX_SEGMENTS];
    f32 seg_end[MAX_SEGMENTS];
    u32 seg_layer[MAX_SEGMENTS];
    u32 seg_count = 0u;

    for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
        if (i >= res.cloud_params.layer_count) {
            break;
        }

        let layer = res.cloud_params.layers[i];
        let inner_radius = planet_radius + layer.layer_bottom_km;
        let outer_radius = inner_radius + layer.layer_thickness_km;
        let outer = ray_sphere_span(origin, dir, outer_radius);
        if (outer.y <= outer.x || outer.y <= 0.0) {
            continue;
        }

        let inner = ray_sphere_span(origin, dir, inner_radius);
        let is_inner_hit = inner.y > inner.x;
        let t_limit = min(
            t_ground,
            select(is_primary, min(scene_distance_km, layer.max_distance_km), REFERENCE_MAX_PATH_KM));

        let first_end = select(is_inner_hit, inner.x, outer.y);
        f32x2 parts[2];
        parts[0] = f32x2(max(outer.x, 0.0), min(first_end, t_limit));
        parts[1] = select(is_inner_hit, f32x2(max(inner.y, 0.0), min(outer.y, t_limit)), f32x2(0.0));
        for (u32 j = 0; j < 2; j++) {
            if (parts[j].y > parts[j].x) {
                seg_start[seg_count] = parts[j].x;
                seg_end[seg_count] = parts[j].y;
                seg_layer[seg_count] = i;
                seg_count++;
            }
        }
    }

    CloudIntervals intervals;
    intervals.count = 0u;
    u32 bound_count = seg_count * 2u;
    f32 sorted[MAX_BOUNDS];
    for (u32 i = 0; i < seg_count; i++) {
        sorted[i * 2u] = seg_start[i];
        sorted[i * 2u + 1u] = seg_end[i];
    }

    for (u32 i = 1; i < bound_count; i++) {
        for (u32 j = i; j > 0u && sorted[j] < sorted[j - 1u]; j--) {
            let swapped = sorted[j];
            sorted[j] = sorted[j - 1u];
            sorted[j - 1u] = swapped;
        }
    }

    for (u32 k = 0; k + 1u < bound_count; k++) {
        let low = sorted[k];
        let high = sorted[k + 1u];
        if (high <= low) {
            continue;
        }

        let mid = 0.5 * (low + high);
        f32 majorant = 0.0;
        u32 mask = 0u;
        for (u32 s = 0; s < seg_count; s++) {
            let is_covering = seg_start[s] <= mid && mid < seg_end[s];
            let layer_bit = 1u << seg_layer[s];
            let is_new = is_covering && (mask & layer_bit) == 0u;
            majorant += select(is_new, res.cloud_params.layers[seg_layer[s]].extinction_per_km, 0.0);
            mask |= select(is_covering, layer_bit, 0u);
        }

        intervals.low[intervals.count] = low;
        intervals.high[intervals.count] = high;
        intervals.majorant[intervals.count] = majorant;
        intervals.layer_mask[intervals.count] = mask;
        intervals.count++;
    }

    return intervals;
}

struct LayerSigmas {
    f32 values[CLOUD_LAYER_COUNT];
    f32 sum;
};

func interval_sigmas(CloudPathTraceResources res, u32 mask, f32x3 p_rel, f32x3 camera_rel) -> LayerSigmas {
    let camera_distance_km = length(p_rel - camera_rel);
    LayerSigmas result;
    result.sum = 0.0;
    for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
        var sigma = 0.0;
        if ((mask & (1u << i)) != 0u) {
            sigma = layer_density(res, i, p_rel, camera_distance_km);
        }

        result.values[i] = sigma;
        result.sum += sigma;
    }

    return result;
}

// delta tracking, a null collision keeps going and a real one picks its layer by its share of the extinction
public func sample_free_flight(
    CloudPathTraceResources res,
    CloudIntervals intervals,
    f32x3 origin,
    f32x3 dir,
    f32x3 camera_rel,
    inout u32 steps_left,
    inout CloudRng rng
) -> CloudCollision {
    CloudCollision result;
    result.is_hit = false;
    result.t = 0.0;
    result.layer = 0u;

    for (u32 k = 0; k < intervals.count; k++) {
        let majorant = intervals.majorant[k];
        if (majorant <= 0.0) {
            continue;
        }

        let high = intervals.high[k];
        var t = intervals.low[k];
        while (steps_left > 0u) {
            steps_left--;
            t += -log(1.0 - cloud_rng_next(rng)) / majorant;
            if (t >= high) {
                break;
            }

            let sigmas = interval_sigmas(res, intervals.layer_mask[k], origin + dir * t, camera_rel);
            if (cloud_rng_next(rng) * majorant >= sigmas.sum) {
                continue;
            }

            let pick = cloud_rng_next(rng) * sigmas.sum;
            var accumulated = 0.0;
            var layer = 0u;
            for (u32 i = 0; i < CLOUD_LAYER_COUNT; i++) {
                accumulated += sigmas.values[i];
                if (sigmas.values[i] > 0.0) {
                    layer = i;
                    if (pick < accumulated) {
                        break;
                    }
                }
            }

            result.is_hit = true;
            result.t = t;
            result.layer = layer;
            return result;
        }
    }

    return result;
}

// ratio tracking, an unbiased transmittance estimate that never stops at the first collision. below the cutoff it
// plays roulette so the estimate stays unbiased
func ratio_transmittance(
    CloudPathTraceResources res,
    CloudIntervals intervals,
    f32x3 origin,
    f32x3 dir,
    f32x3 camera_rel,
    inout u32 steps_left,
    inout CloudRng rng
) -> f32 {
    var transmittance = 1.0;
    for (u32 k = 0; k < intervals.count; k++) {
        let majorant = intervals.majorant[k];
        if (majorant <= 0.0) {
            continue;
        }

        let high = intervals.high[k];
        var t = intervals.low[k];
        while (steps_left > 0u) {
            steps_left--;
            t += -log(1.0 - cloud_rng_next(rng)) / majorant;
            if (t >= high) {
                break;
            }

            let sigmas = interval_sigmas(res, intervals.layer_mask[k], origin + dir * t, camera_rel);
            transmittance *= max(1.0 - sigmas.sum / majorant, 0.0);
            if (transmittance < RATIO_CUTOFF) {
                if (cloud_rng_next(rng) * RATIO_CUTOFF >= transmittance) {
                    return 0.0;
                }

                transmittance = RATIO_CUTOFF;
            }
        }
    }

    return transmittance;
}

func sun_illuminance(CloudPathTraceResources res, f32x3 p_rel) -> f32x3 {
    let atmosphere = res.atmosphere;
    let sun_dir = res.cloud_params.sun_direction;
    let altitude = max(length(p_rel), atmosphere.planet_radius);
    let sun_cos_theta = dot(sun_dir, p_rel / altitude);
    let transmittance_uv = transmittance_params_to_lut_uv(
        atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(altitude, sun_cos_theta));
    let is_sun_up = !com::ray_sphere_intersect_nearest(p_rel, sun_dir, atmosphere.planet_radius).hasValue;
    return res.cloud_params.sun_intensity * select(is_sun_up, 1.0, 0.0)
        * res.sky_transmittance_lut.SampleLevel(res.clamp_sampler, transmittance_uv, 0.0).rgb;
}

func sun_visibility(
    CloudPathTraceResources res,
    f32x3 p_rel,
    f32x3 camera_rel,
    inout u32 steps_left,
    inout CloudRng rng
) -> f32 {
    let sun_dir = res.cloud_params.sun_direction;
    let intervals = build_intervals(res, p_rel, sun_dir, REFERENCE_MAX_PATH_KM, false);
    return ratio_transmittance(res, intervals, p_rel, sun_dir, camera_rel, steps_left, rng);
}

func orthonormal_basis(f32x3 n, out f32x3 tangent, out f32x3 bitangent) -> void {
    let helper = select(abs(n.y) < 0.999, f32x3(0.0, 1.0, 0.0), f32x3(1.0, 0.0, 0.0));
    tangent = normalize(cross(helper, n));
    bitangent = cross(n, tangent);
}

func sample_hg_cos(f32 g, f32 u) -> f32 {
    let g_safe = clamp(g, -0.9995, 0.9995);
    let is_isotropic = abs(g_safe) < 1.0e-3;
    let ratio = (1.0 - g_safe * g_safe) / (1.0 - g_safe + 2.0 * g_safe * u);
    let anisotropic = (1.0 + g_safe * g_safe - ratio * ratio) / (2.0 * g_safe + select(is_isotropic, 1.0, 0.0));
    return clamp(select(is_isotropic, 1.0 - 2.0 * u, anisotropic), -1.0, 1.0);
}

// draine is hg times (1 + alpha cos^2) over a constant, so hg samples kept with probability (1 + alpha cos^2) /
// (1 + alpha) follow it exactly
func sample_draine_cos(f32 alpha, f32 g, inout CloudRng rng) -> f32 {
    for (u32 attempt = 0; attempt < 64u; attempt++) {
        let cos_theta = sample_hg_cos(g, cloud_rng_next(rng));
        if (cloud_rng_next(rng) * (1.0 + alpha) <= 1.0 + alpha * cos_theta * cos_theta) {
            return cos_theta;
        }
    }

    return sample_hg_cos(g, cloud_rng_next(rng));
}

// sampled exactly, so the throughput never changes. weighting an approximate proposal by p / q is unbiased per
// scatter, but a product of thousands of those weights is so heavy tailed that dense clouds came out ~10% dark
func sample_droplet_phase(CloudLayer layer, f32x3 dir, inout CloudRng rng, out f32x3 new_dir) -> void {
    let params = cloud_layer_phase_params(layer);
    let is_draine_lobe = cloud_rng_next(rng) < params.w_d;
    var cos_theta = 0.0;
    if (is_draine_lobe) {
        cos_theta = sample_draine_cos(params.alpha, params.g_d, rng);
    } else {
        cos_theta = sample_hg_cos(params.g_hg, cloud_rng_next(rng));
    }

    let sin_theta = sqrt(max(1.0 - cos_theta * cos_theta, 0.0));
    let phi = TAU * cloud_rng_next(rng);

    f32x3 tangent;
    f32x3 bitangent;
    orthonormal_basis(dir, tangent, bitangent);
    new_dir = normalize(dir * cos_theta + (tangent * cos(phi) + bitangent * sin(phi)) * sin_theta);
}

func sample_cosine_hemisphere(f32x3 n, inout CloudRng rng) -> f32x3 {
    let u1 = cloud_rng_next(rng);
    let phi = TAU * cloud_rng_next(rng);
    let r = sqrt(u1);
    f32x3 tangent;
    f32x3 bitangent;
    orthonormal_basis(n, tangent, bitangent);
    return normalize(tangent * (r * cos(phi)) + bitangent * (r * sin(phi)) + n * sqrt(max(1.0 - u1, 0.0)));
}

struct CloudPathState {
    f32x3 pos;
    f32x3 dir;
    f32x3 throughput;
    f32x3 camera_rel;
    f32x3 sky_eye_pos;
    f32 scene_distance_km;
    bool is_primary;
    bool is_capture;
    bool has_touched_ground;
    bool is_truncated;
    u32 vertex_count;
    u32 budget;
};

func call_allowance(CloudPathState state) -> u32 {
    return select(state.is_capture, min(state.budget, MAX_TRACK_STEPS), MAX_TRACK_STEPS);
}

func spend_budget(inout CloudPathState state, u32 allowance, u32 steps_left) -> void {
    state.budget -= select(state.is_capture, allowance - steps_left, 0u);
}

// capture mode is the training estimator, the sun is white, a ground hit ends the path and counts 1 and so does
// escaping to the sky
func path_sun_illuminance(CloudPathTraceResources res, f32x3 p_rel, bool is_capture) -> f32x3 {
    if (is_capture) {
        return f32x3(res.cloud_params.sun_intensity);
    }

    return sun_illuminance(res, p_rel);
}

func continue_cloud_path(
    CloudPathTraceResources res,
    CloudIntervals primary_intervals,
    inout CloudPathState state,
    inout CloudPathTraceResult result,
    inout CloudRng rng
) -> void {
    let atmosphere = res.atmosphere;
    let sun_dir = res.cloud_params.sun_direction;
    let camera_rel = state.camera_rel;

    for (u32 iteration = 0; iteration < REFERENCE_MAX_BOUNCES * 2u; iteration++) {
        var intervals = primary_intervals;
        if (!state.is_primary) {
            intervals = build_intervals(res, state.pos, state.dir, state.scene_distance_km, false);
        }

        let flight_allowance = call_allowance(state);
        var flight_steps_left = flight_allowance;
        let collision = sample_free_flight(res, intervals, state.pos, state.dir, camera_rel, flight_steps_left, rng);
        spend_budget(state, flight_allowance, flight_steps_left);
        if (state.is_capture && flight_steps_left == 0u) {
            state.is_truncated = true;
            break;
        }

        if (collision.is_hit) {
            let p_rel = state.pos + state.dir * collision.t;
            if (state.is_primary) {
                result.first_distance_km = collision.t;
            }

            let layer = res.cloud_params.layers[collision.layer];
            let phase = cloud_layer_phase(layer, dot(state.dir, sun_dir));
            let sun = path_sun_illuminance(res, p_rel, state.is_capture);
            var sun_light = f32x3(0.0);
            if (any(sun > 0.0)) {
                let sun_allowance = call_allowance(state);
                var sun_steps_left = sun_allowance;
                let visibility = sun_visibility(res, p_rel, camera_rel, sun_steps_left, rng);
                spend_budget(state, sun_allowance, sun_steps_left);
                if (state.is_capture && sun_steps_left == 0u) {
                    state.is_truncated = true;
                    break;
                }

                sun_light = state.throughput * phase * sun * visibility;
            }

            if (state.has_touched_ground) {
                result.ground += sun_light;
            } else if (state.vertex_count == 0u) {
                result.sun_single += sun_light;
            } else {
                result.sun_multiple += sun_light;
            }

            state.vertex_count++;
            if (state.vertex_count >= select(state.is_capture, CAPTURE_MAX_BOUNCES, REFERENCE_MAX_BOUNCES)) {
                state.is_truncated = state.is_capture;
                break;
            }

            f32x3 new_dir;
            sample_droplet_phase(layer, state.dir, rng, new_dir);
            state.pos = p_rel;
            state.dir = new_dir;
            state.is_primary = false;
            continue;
        }

        if (state.is_primary) {
            break;
        }

        let t_ground = ground_distance(state.pos, state.dir, atmosphere.planet_radius);
        if (t_ground < REFERENCE_MAX_PATH_KM) {
            if (state.is_capture) {
                result.ground += state.throughput;
                break;
            }

            let hit = state.pos + state.dir * t_ground;
            let normal = normalize(hit);
            let albedo = atmosphere.terrain_albedo;
            let sun_cos = dot(normal, sun_dir);
            let sun = sun_illuminance(res, hit);
            let origin_above = hit + normal * GROUND_OFFSET_KM;
            if (sun_cos > 0.0 && any(sun > 0.0)) {
                var ground_steps_left = MAX_TRACK_STEPS;
                let visibility = sun_visibility(res, origin_above, camera_rel, ground_steps_left, rng);
                result.ground += state.throughput * albedo / PI * sun_cos * sun * visibility;
            }

            let survival = max(max(albedo.x, albedo.y), max(albedo.z, 1.0e-4));
            if (cloud_rng_next(rng) >= survival) {
                break;
            }

            state.throughput *= albedo / survival;
            state.has_touched_ground = true;
            state.pos = origin_above;
            state.dir = sample_cosine_hemisphere(normal, rng);
            continue;
        }

        var sky_light = state.throughput;
        if (!state.is_capture) {
            sky_light = state.throughput * get_atmosphere_illuminance_along_ray(
                atmosphere, res.clamp_sampler, res.sky_view_lut, sun_dir, state.sky_eye_pos, state.dir);
        }

        if (state.has_touched_ground) {
            result.ground += sky_light;
        } else {
            result.sky += sky_light;
        }

        break;
    }
}

// one unbiased path from the camera through the clouds only, the air in between is left to the caller
public func trace_cloud_path(CloudPathTraceResources res, CloudPathTraceRay ray, inout CloudRng rng) -> CloudPathTraceResult {
    let camera_rel = ray.origin;

    CloudPathTraceResult result = {};
    result.first_distance_km = -1.0;

    let primary_intervals = build_intervals(res, ray.origin, ray.direction, ray.scene_distance_km, true);
    var transmittance_steps_left = MAX_TRACK_STEPS;
    result.transmittance = ratio_transmittance(
        res, primary_intervals, ray.origin, ray.direction, camera_rel, transmittance_steps_left, rng);

    CloudPathState state = {};
    state.pos = ray.origin;
    state.dir = ray.direction;
    state.throughput = f32x3(1.0);
    state.camera_rel = camera_rel;
    state.sky_eye_pos = ray.sky_eye_pos;
    state.scene_distance_km = ray.scene_distance_km;
    state.is_primary = true;
    continue_cloud_path(res, primary_intervals, state, result, rng);

    result.sun_single = com::sanitize(result.sun_single);
    result.sun_multiple = com::sanitize(result.sun_multiple);
    result.sky = com::sanitize(result.sky);
    result.ground = com::sanitize(result.ground);
    return result;
}

public struct CloudMsTargets {
    public f32 sun;
    public f32 sky;
    public f32 ground;
    public f32 truncated;
};

// one monte carlo path of the multiple scattering targets per unit sigma_s at p, see cloud_ms_features.slang. the
// capture averages many of these per point
public func trace_point_scattering(
    CloudPathTraceResources res,
    f32x3 p_rel,
    f32x3 view_dir,
    u32 layer_index,
    f32x3 camera_rel,
    inout CloudRng rng
) -> CloudMsTargets {
    let layer = res.cloud_params.layers[layer_index];
    let sun_intensity = res.cloud_params.sun_intensity;

    f32x3 first_dir;
    sample_droplet_phase(layer, view_dir, rng, first_dir);

    CloudPathState state = {};
    state.pos = p_rel;
    state.dir = first_dir;
    state.throughput = f32x3(1.0);
    state.camera_rel = camera_rel;
    state.is_capture = true;
    state.vertex_count = 1u;
    state.budget = CAPTURE_TRACK_BUDGET;

    CloudIntervals no_intervals = {};
    CloudPathTraceResult result = {};
    continue_cloud_path(res, no_intervals, state, result, rng);

    let sun_scale = select(sun_intensity > 0.0, 4.0 * PI / max(sun_intensity, 1.0e-6), 0.0);
    CloudMsTargets targets;
    targets.sun = com::sanitize(result.sun_multiple).x * sun_scale;
    targets.sky = com::sanitize(result.sky).x;
    targets.ground = com::sanitize(result.ground).x;
    targets.truncated = select(state.is_truncated, 1.0, 0.0);
    return targets;
}
