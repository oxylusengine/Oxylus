module cloud_ms_features;

import common;
import gpu;
import scene;
import clouds;
import cloud_shadow;

// neural multiple scattering contract. at each lit sample p with view direction w and sun direction s the march computes
//   source = sigma_t * [ E_sun(p) * (T_sun(p) * phase(w.s) + f_sun / (4 pi)) + L_sky * f_sky + L_ground * f_ground ]
// single scattering stays analytic, the network maps the features below to (f_sun, f_sky, f_ground) >= 0. targets are
// per unit sigma_s and come from cloud_path_trace.estimate_point_scattering
//   f_sun    4 pi / E_sun * in-scattered sun radiance toward the camera from paths with at least one scattering before p
//   f_sky    paths escaping to a unit uniform sky
//   f_ground paths hitting the ground, a unit emitter that absorbs
//
// features, every optical depth goes through log1p, every density is the marched layer's alone
//   0..5    around, extinction(p, r_k) * r_k with r_k = 0.025 * 2^k km, read at the mip of radius r_k
//   6..10   sun, cumulative optical depth out to 0.08, 0.16, 0.32, 0.64 and 1.28 km, midpoint taps over [0, 0.04],
//           [0.04, 0.08], ..., [0.64, 1.28], the first two with detail as the network was trained
//   11      sun, the 1.28 km value plus the shadow volume past it, which sees every layer
// the lighting itself takes every sun tap with detail. the detail erodes the outer skin of a cloud, and without it
// sunlight grazing along an edge saw solid cloud and the silver lining went dark
//   12..13  up, optical depth to 0.5 km and 2 km, one midpoint tap per interval
//   14..15  down, the same toward the planet
//   16      dot(view_dir, s), view_dir points away from the camera
//   17      dot(s, up), the sun elevation at p
//   18      dot(view_dir, up)
//   19..21  view, cumulative optical depth out to 0.1, 0.4 and 1.6 km, one midpoint tap per interval, the first with detail

public static const u32 CLOUD_MS_FEATURE_COUNT = 22;
public static const u32 CLOUD_MS_TARGET_COUNT = 3;
static const u32 AROUND_COUNT = 6;
static const f32 AROUND_BASE_KM = 0.025;
static const u32 SUN_TAP_COUNT = 6;
static const u32 FEATURE_DETAILED_SUN_TAPS = 2;
static const f32 SUN_STEP_KM = 0.04;
static const f32 GAP_STEP_KM = 0.25;
static const f32 NEAR_GAP_STEP_KM = 0.1;
static const u32 GAP_MAX_TAPS = 3;
// below this much optical depth over q's gap its taps saw nothing and the gap splits evenly
static const f32 GAP_EVEN_DEPTH = 0.01;
// past the volume the far shadow is a coarse march, each tap twice as long as the one before
static const f32 FAR_FALLBACK_KM = 40.0;
static const u32 COARSE_MAX_TAPS = 8;

public struct CloudMsField {
    public Texture2DArray<f32x4> weather_map;
    public Texture3D<f32x4> shape_noise;
    public Texture3D<f32x4> detail_noise;
    public Texture2D<f32x4> curl_noise;
    public Texture3D<f32> shadow_volume;
    public Texture3D<f32> near_shadow_volume;
    public Sampler repeat_sampler;
    public CloudShadowFrame shadow_frame;
    public CloudShadowFrame near_shadow_frame;
    public CloudLayer layer;
    public f32 planet_radius;
    public f32 camera_distance_km;

    public func extinction(f32x3 p_rel, f32 filter_radius_km, bool is_detailed) -> f32 {
        return extinctions(p_rel, filter_radius_km, is_detailed).x;
    }

    // with and without the detail
    public func extinctions(f32x3 p_rel, f32 filter_radius_km, bool is_detailed) -> f32x2 {
        let h01 = cloud_height01(p_rel, layer, planet_radius);
        let p_km = p_rel - f32x3(0.0, planet_radius, 0.0);
        let cloud = cloud_density(
            weather_map, shape_noise, detail_noise, curl_noise, repeat_sampler, layer, p_km, h01, camera_distance_km,
            is_detailed, filter_radius_km);
        return f32x2(cloud.density, cloud.bound) * layer.extinction_per_km;
    }

    // taps doubling in length out to length_km, each filtered over a quarter of its span
    func coarse_optical_depth(f32x3 q, f32x3 sun_dir, f32 first_km, f32 length_km) -> f32 {
        var tau = 0.0;
        var start = 0.0;
        for (u32 i = 0; i < COARSE_MAX_TAPS && start < length_km; i++) {
            let span = min(first_km * exp2(f32(i)), length_km - start);
            tau += extinction(q + sun_dir * (start + 0.5 * span), 0.25 * span, false) * span;
            start += span;
        }

        return tau;
    }

    // each of the four columns around p splits the optical depth between its slices the way p's own taps split p's
    // gap, so a cascade stays exact where it is and the columns can blend as transmittance. one tap only ever sees even
    // density, so a gap that short splits evenly. subtracting p's taps from blended columns instead lit texel shaped
    // holes in shadows whenever a neighbour missed the cloud behind p. (optical depth, weight of the cascade)
    func cascade_optical_depth(
        Texture3D<f32> volume,
        CloudShadowFrame frame,
        f32x3 p_rel,
        f32x3 sun_dir,
        f32 gap_step_km
    ) -> f32x2 {
        let segment = cloud_shadow_segment(volume, frame, p_rel);
        let span_km = segment.down_km + segment.up_km;
        let f = segment.down_km / max(span_km, 1.0e-6);

        let count = min(u32(ceil(span_km / gap_step_km)), GAP_MAX_TAPS);
        let tap_count = select(count >= 2u && segment.weight > 0.0, count, 0u);
        let step = span_km / max(f32(tap_count), 1.0);
        var ahead = 0.0;
        var behind = 0.0;
        for (u32 i = 0; i < tap_count; i++) {
            let near = step * f32(i) - segment.down_km;
            let far = near + step;
            let density = extinction(p_rel + sun_dir * (0.5 * (near + far)), 0.5 * step, false);
            ahead += density * max(far - max(near, 0.0), 0.0);
            behind += density * max(min(far, 0.0) - near, 0.0);
        }

        let share = (ahead + GAP_EVEN_DEPTH * (1.0 - f)) / (ahead + behind + GAP_EVEN_DEPTH);
        let depths = lerp(segment.upper_depths, segment.lower_depths, share);
        let transmittance = cloud_shadow_bilinear(exp(-depths), segment.blend);
        return f32x2(-log(max(transmittance, 1.0e-30)), segment.weight);
    }

    // the near cascade where it reaches, the far one past it. a point past the far one's face away from the sun marches
    // coarsely to where its sun ray enters it, and off its sides it fades into a coarse march alone
    public func sun_far_optical_depth(f32x3 p_rel, f32x3 sun_dir) -> f32 {
        let reach = SUN_STEP_KM * exp2(f32(SUN_TAP_COUNT - 1u));
        let q = p_rel + sun_dir * reach;
        let near = cascade_optical_depth(near_shadow_volume, near_shadow_frame, q, sun_dir, NEAR_GAP_STEP_KM);
        var far_tau = 0.0;
        if (near.y < 1.0) {
            let approach_km = cloud_shadow_approach_km(shadow_frame, q);
            let far = cascade_optical_depth(shadow_volume, shadow_frame, q + sun_dir * approach_km, sun_dir, GAP_STEP_KM);
            let tau = far.x + coarse_optical_depth(q, sun_dir, reach, select(far.y > 0.0, approach_km, 0.0));
            let fallback = coarse_optical_depth(q, sun_dir, reach, select(far.y < 1.0, FAR_FALLBACK_KM, 0.0));
            far_tau = lerp(fallback, tau, far.y);
        }

        return lerp(far_tau, near.x, near.y);
    }
};

public struct CloudMsInputs {
    public f32 features[CLOUD_MS_FEATURE_COUNT];
    public f32 sun_optical_depth;
};

func direction_tap(CloudMsField field, f32x3 p_rel, f32x3 dir, f32 near_km, f32 far_km, bool is_detailed) -> f32 {
    return field.extinction(p_rel + dir * (0.5 * (near_km + far_km)), 0.0, is_detailed) * (far_km - near_km);
}

// optical depth over one sun tap's interval, with and without the detail
func sun_tap(CloudMsField field, f32x3 p_rel, f32x3 sun_dir, u32 index) -> f32x2 {
    let upper = SUN_STEP_KM * exp2(f32(index));
    let lower = select(index == 0u, 0.0, 0.5 * upper);
    return field.extinctions(p_rel + sun_dir * (0.5 * (lower + upper)), 0.0, true) * (upper - lower);
}

// the near taps alone, what the octave lighting adds the shadow volume to
public func cloud_sun_near_optical_depth(CloudMsField field, f32x3 p_rel, f32x3 sun_dir) -> f32 {
    var tau = 0.0;
    for (u32 i = 0; i < SUN_TAP_COUNT; i++) {
        tau += sun_tap(field, p_rel, sun_dir, i).x;
    }

    return tau;
}

public func cloud_ms_inputs(CloudMsField field, f32x3 p_rel, f32x3 view_dir, f32x3 sun_dir) -> CloudMsInputs {
    CloudMsInputs inputs = {};

    for (u32 k = 0; k < AROUND_COUNT; k++) {
        let radius = AROUND_BASE_KM * exp2(f32(k));
        inputs.features[k] = log(1.0 + field.extinction(p_rel, radius, false) * radius);
    }

    var sun_tau = 0.0;
    var feature_tau = 0.0;
    for (u32 i = 0; i < SUN_TAP_COUNT; i++) {
        let tap = sun_tap(field, p_rel, sun_dir, i);
        sun_tau += tap.x;
        feature_tau += select(i < FEATURE_DETAILED_SUN_TAPS, tap.x, tap.y);
        if (i >= 1u) {
            inputs.features[5u + i] = log(1.0 + feature_tau);
        }
    }

    let far_tau = field.sun_far_optical_depth(p_rel, sun_dir);
    inputs.sun_optical_depth = sun_tau + far_tau;
    inputs.features[11] = log(1.0 + feature_tau + far_tau);

    let up = normalize(p_rel);
    let up_near = direction_tap(field, p_rel, up, 0.0, 0.5, false);
    inputs.features[12] = log(1.0 + up_near);
    inputs.features[13] = log(1.0 + up_near + direction_tap(field, p_rel, up, 0.5, 2.0, false));

    let down_near = direction_tap(field, p_rel, -up, 0.0, 0.5, false);
    inputs.features[14] = log(1.0 + down_near);
    inputs.features[15] = log(1.0 + down_near + direction_tap(field, p_rel, -up, 0.5, 2.0, false));

    inputs.features[16] = dot(view_dir, sun_dir);
    inputs.features[17] = dot(sun_dir, up);
    inputs.features[18] = dot(view_dir, up);

    let view_near = direction_tap(field, p_rel, view_dir, 0.0, 0.1, true);
    let view_mid = view_near + direction_tap(field, p_rel, view_dir, 0.1, 0.4, false);
    inputs.features[19] = log(1.0 + view_near);
    inputs.features[20] = log(1.0 + view_mid);
    inputs.features[21] = log(1.0 + view_mid + direction_tap(field, p_rel, view_dir, 0.4, 1.6, false));
    return inputs;
}
