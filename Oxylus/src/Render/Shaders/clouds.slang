module clouds;

import common;
import gpu;
import scene;
import cloud_noise;
import cloud_cells;
import cloud_cumulus;

public struct CloudSample {
    public f32 density;
    // the density before the detail erodes it, the same as density when no detail was asked for
    public f32 bound;
};

static const f32 WEATHER_TEXELS = 512.0;
static const f32 SHAPE_TEXELS = 128.0;
static const f32 DETAIL_TEXELS = 64.0;
static const f32 CURL_TEXELS = 128.0;
static const f32 CLOUD_SIZE_EXPONENT = 2.0;
static const f32 CLOUD_MAX_COVERAGE = 0.95;
static const f32 REGION_SCALE = 5.3;
static const f32 ICE_ASYMMETRY = 0.75;
// the threshold forms read detail as a fraction, so 0.08 km lands on the old 0.65
static const f32 THRESHOLD_DETAIL_PER_KM = 8.0;
static const f32 THRESHOLD_PROFILE_DEPTH = 0.3;
static const f32 THRESHOLD_MAX_STRENGTH = 0.95;
static const f32 DETAIL_FADE_FRACTION = 0.2;
// a boundary sharper than the march step aliases into rings, so it widens with distance like clouds_apply's fine step
static const f32 EDGE_FILTER_MIN_KM = 0.03;
static const f32 EDGE_FILTER_PER_KM = 0.006;

public func cloud_layer_phase_params(CloudLayer layer) -> com::HenyeyGreensteinDraineParams {
    var params = com::henyey_greenstein_draine_params(layer.droplet_diameter_um);
    if (layer.phase == CloudPhase::Ice) {
        params.g_hg = ICE_ASYMMETRY;
        params.g_d = 0.0;
        params.alpha = 0.0;
        params.w_d = 0.0;
    }

    return params;
}

public func cloud_layer_phase(CloudLayer layer, f32 cos_theta) -> f32 {
    let params = cloud_layer_phase_params(layer);
    return lerp(
        com::draine_phase(0.0, params.g_hg, cos_theta),
        com::draine_phase(params.alpha, params.g_d, cos_theta),
        params.w_d);
}

// the droplets' diffraction peak, the hg part of the mixture, turns light by about a degree. sunlight scattered there
// on its way in still heads almost the same way, so near the sun a cloud passes far more light than its extinction
// says, which is the silver lining. k scatterings in the peak leave a hg lobe of g^(k+1) after the last one toward the
// camera (hg lobes convolve by multiplying g) and k is poisson in the peak's share of the optical depth. k = 0 is
// single scattering, and lobes broader than FORWARD_PEAK_MIN_G are left to the multiple scattering
public static const u32 FORWARD_PEAK_ORDERS = 12;
static const f32 FORWARD_PEAK_MIN_G = 0.9;

public struct CloudForwardPeak {
    public f32 weight;
    public f32 lobes[FORWARD_PEAK_ORDERS];
};

public func cloud_forward_peak(CloudLayer layer, f32 cos_theta) -> CloudForwardPeak {
    let params = cloud_layer_phase_params(layer);
    CloudForwardPeak peak;
    peak.weight = 1.0 - params.w_d;
    var g = params.g_hg;
    for (u32 k = 0; k < FORWARD_PEAK_ORDERS; k++) {
        g *= params.g_hg;
        peak.lobes[k] = select(g >= FORWARD_PEAK_MIN_G, com::henyey_greenstein_phase(g, cos_theta), 0.0);
    }

    return peak;
}

// sun light reaching the camera from p after 1 to FORWARD_PEAK_ORDERS scatterings in the peak, per unit sigma_s
public func cloud_forward_peak_scattering(CloudForwardPeak peak, f32 sun_optical_depth) -> f32 {
    let mean = peak.weight * sun_optical_depth;
    var term = exp(-sun_optical_depth);
    var sum = 0.0;
    for (u32 k = 0; k < FORWARD_PEAK_ORDERS; k++) {
        term *= mean / f32(k + 1u);
        sum += term * peak.lobes[k];
    }

    return peak.weight * sum;
}

// mean cosine of the mixture, which the octaves scale down to stay a plausible phase
public func cloud_layer_asymmetry(CloudLayer layer) -> f32 {
    let params = cloud_layer_phase_params(layer);
    let draine = params.g_d * (1.0 + params.alpha * (3.0 + 2.0 * params.g_d * params.g_d) / 5.0)
        / (1.0 + params.alpha * (1.0 + 2.0 * params.g_d * params.g_d) / 3.0);
    return lerp(params.g_hg, draine, params.w_d);
}

// the bake lays out the most clouds the regional modulation can ask for, density thins them from there
public func cloud_baked_coverage(CloudLayer layer) -> f32 {
    return clamp(layer.coverage * (1.0 + layer.coverage_variation), 0.0, CLOUD_MAX_COVERAGE);
}

public func cloud_cell_params(CloudLayer layer) -> CumulusCellParams {
    CumulusCellParams params;
    params.tile_km = layer.weather_extent_km;
    params.mean_diameter_km = layer.cloud_size_km;
    params.size_spread = layer.size_spread;
    params.size_exponent = CLOUD_SIZE_EXPONENT;
    params.coverage = cloud_baked_coverage(layer);
    params.aspect = layer.aspect;
    params.aspect_spread = layer.aspect_spread;
    params.thickness_km = layer.layer_thickness_km;
    params.dome_roundness = layer.dome_roundness;
    return params;
}

// (near, far) of the ray against a sphere at the origin, far < near when it misses. the miss test works off the
// closest approach point because radii of thousands of km leave no precision for b * b - c
public func ray_sphere_span(f32x3 origin, f32x3 dir, f32 radius) -> f32x2 {
    let t_mid = -dot(origin, dir);
    let closest = origin + dir * t_mid;
    let dist = length(closest);
    let half_chord = sqrt(max((radius - dist) * (radius + dist), 0.0));
    let is_hit = dist < radius;
    return select(is_hit, f32x2(t_mid - half_chord, t_mid + half_chord), f32x2(1.0, -1.0));
}

// start and end distance in km of the ray inside the shell, end <= start when it never sees the layer.
// `origin` is relative to the planet centre
public func cloud_shell_segment(f32x3 origin, f32x3 dir, f32 planet_radius, f32 bottom_km, f32 thickness_km) -> f32x2 {
    let inner_radius = planet_radius + bottom_km;
    let outer_radius = inner_radius + thickness_km;
    let altitude = length(origin);

    let outer = ray_sphere_span(origin, dir, outer_radius);
    if (outer.y <= outer.x || outer.y <= 0.0) {
        return f32x2(0.0, 0.0);
    }

    let inner = ray_sphere_span(origin, dir, inner_radius);
    let is_inner_hit = inner.y > inner.x;

    if (altitude < inner_radius) {
        let planet = ray_sphere_span(origin, dir, planet_radius);
        if (planet.y > planet.x && planet.y > 0.0) {
            return f32x2(0.0, 0.0);
        }

        return f32x2(inner.y, outer.y);
    }

    if (altitude <= outer_radius) {
        let end = select(is_inner_hit && inner.x > 0.0, inner.x, outer.y);
        return f32x2(0.0, end);
    }

    let end = select(is_inner_hit && inner.x > 0.0, inner.x, outer.y);
    return f32x2(outer.x, end);
}

public func cloud_height01(f32x3 origin_relative, CloudLayer layer, f32 planet_radius) -> f32 {
    return (length(origin_relative) - planet_radius - layer.layer_bottom_km) / layer.layer_thickness_km;
}

func filter_level(f32 filter_radius_km, f32 texel_km) -> f32 {
    return max(0.0, log2(max(filter_radius_km, 1.0e-9) / texel_km));
}

func wind_space(f32x2 xz, f32x2 wind, f32x2 wind_across, f32 stretch) -> f32x2 {
    let along = dot(xz, wind) / stretch;
    let across = dot(xz, wind_across);
    return wind * along + wind_across * across;
}

func cloud_region(Texture2DArray<f32x4> weather_map, Sampler repeat_sampler, CloudLayer layer, f32x2 xz_km, f32 lod) -> f32 {
    return weather_map.SampleLevel(
        repeat_sampler,
        f32x3(xz_km / (layer.weather_extent_km * REGION_SCALE), f32(layer.weather_slice)),
        lod
    ).b;
}

func cloud_detail_fade(CloudLayer layer, f32 camera_distance_km) -> f32 {
    return saturate((layer.detail_distance_km - camera_distance_km) / (DETAIL_FADE_FRACTION * layer.detail_distance_km));
}

// curl bends only the detail, most at the base (horizon 2015). bending the shape or the envelope dragged round
// masses into horns. the per-plane 2d curls sum to a divergence free 3d swirl, one xz lookup for both horizontal
// axes streaked the sides
func detail_lookup(
    Texture3D<f32x4> detail_noise,
    Texture2D<f32x4> curl_noise,
    Sampler repeat_sampler,
    CloudLayer layer,
    f32x3 w_km,
    f32 h01,
    f32 filter_radius_km
) -> f32x4 {
    let curl_lod = filter_level(filter_radius_km, layer.curl_scale_km / CURL_TEXELS);
    let curl_uv = w_km / layer.curl_scale_km;
    let c_xy = curl_noise.SampleLevel(repeat_sampler, curl_uv.xy, curl_lod).rg * 2.0 - 1.0;
    let c_yz = curl_noise.SampleLevel(repeat_sampler, curl_uv.yz, curl_lod).ba * 2.0 - 1.0;
    let c_xz = curl_noise.SampleLevel(repeat_sampler, curl_uv.xz + 0.37, curl_lod).rg * 2.0 - 1.0;
    let swirl = f32x3(c_xy.x + c_xz.x, c_xy.y + c_yz.x, c_yz.y + c_xz.y) * 0.5;
    let q = w_km + swirl * layer.curl_strength_km * (1.0 - h01);
    let detail_lod = filter_level(filter_radius_km, layer.detail_scale_km / DETAIL_TEXELS);
    return detail_noise.SampleLevel(repeat_sampler, q / layer.detail_scale_km, detail_lod);
}

func cumulus_layer_density(
    Texture2DArray<f32x4> weather_map,
    Texture3D<f32x4> shape_noise,
    Texture3D<f32x4> detail_noise,
    Texture2D<f32x4> curl_noise,
    Sampler repeat_sampler,
    CloudLayer layer,
    f32x3 w_km,
    f32x2 cover_xz,
    f32 h01,
    f32 camera_distance_km,
    bool is_detailed,
    f32 filter_radius_km
) -> f32x2 {
    let weather_lod = filter_level(filter_radius_km, layer.weather_extent_km / WEATHER_TEXELS);
    let weather = weather_map.SampleLevel(
        repeat_sampler, f32x3(cover_xz / layer.weather_extent_km, f32(layer.weather_slice)), weather_lod);
    if (weather.r <= 0.0) {
        return f32x2(0.0);
    }

    // regional coverage sinks the baked height field, which shrinks every heap from the top and the sides at once
    let region = cloud_region(weather_map, repeat_sampler, layer, cover_xz, weather_lod);
    let coverage = saturate(layer.coverage * lerp(1.0 - layer.coverage_variation, 1.0 + layer.coverage_variation, region));
    let shrink = saturate(coverage / max(cloud_baked_coverage(layer), 1.0e-4));
    let cloud_top_km = weather.a * layer.layer_thickness_km;
    let surface_km = weather.r * layer.layer_thickness_km - (1.0 - shrink) * cloud_top_km;
    if (surface_km <= 0.0) {
        return f32x2(0.0);
    }

    CumulusShapeParams shape_params;
    shape_params.billow_depth_km = layer.billow_depth_km;
    shape_params.detail_depth_km = layer.detail_depth_km;
    // a filtered read spreads the edge over the filter, the mean density of a ball straddling the surface
    shape_params.edge_width_km = max(
        max(layer.edge_width_km, EDGE_FILTER_MIN_KM + EDGE_FILTER_PER_KM * camera_distance_km), filter_radius_km);
    shape_params.base_water_fraction = layer.base_water_fraction;

    let altitude_km = h01 * layer.layer_thickness_km;
    let shape = cumulus_shape(
        surface_km, cumulus_decode_slope(weather.g), cloud_top_km * shrink, altitude_km, shape_params);
    if (shape.s_km <= 0.0) {
        return f32x2(0.0);
    }

    let shape_lod = filter_level(filter_radius_km, layer.billow_scale_km / SHAPE_TEXELS);
    let billow = shape_noise.SampleLevel(repeat_sampler, w_km / layer.billow_scale_km, shape_lod).r;
    let fade = cloud_detail_fade(layer, camera_distance_km);
    shape_params.detail_depth_km = layer.detail_depth_km * fade;
    let bound = cumulus_density_bound(shape, billow, shape_params);
    if (!is_detailed || shape_params.detail_depth_km <= 0.0 || bound <= 0.0) {
        return f32x2(bound);
    }

    let d = detail_lookup(detail_noise, curl_noise, repeat_sampler, layer, w_km, h01, filter_radius_km);
    return f32x2(cumulus_density(shape, billow, lerp(d.r, d.g, 0.5), shape_params), bound);
}

func threshold_layer_density(
    Texture2DArray<f32x4> weather_map,
    Texture3D<f32x4> shape_noise,
    Texture3D<f32x4> detail_noise,
    Texture2D<f32x4> curl_noise,
    Sampler repeat_sampler,
    CloudLayer layer,
    f32x3 w_km,
    f32x2 cover_xz,
    f32 h01,
    f32 camera_distance_km,
    bool is_detailed,
    f32 filter_radius_km
) -> f32x2 {
    let weather_lod = filter_level(filter_radius_km, layer.weather_extent_km / WEATHER_TEXELS);
    let field = weather_map.SampleLevel(
        repeat_sampler, f32x3(cover_xz / layer.weather_extent_km, f32(layer.weather_slice)), weather_lod).r;
    let region = cloud_region(weather_map, repeat_sampler, layer, cover_xz, weather_lod);
    let coverage = saturate(layer.coverage * lerp(1.0 - layer.coverage_variation, 1.0 + layer.coverage_variation, region));
    let threshold = (1.0 - coverage) + coverage * h01 * h01;
    let altitude_km = h01 * layer.layer_thickness_km;
    let envelope = smoothstep(threshold, threshold + layer.edge_softness, field)
        * saturate(altitude_km / max(layer.edge_width_km, 1.0e-3));
    if (envelope <= 0.0) {
        return f32x2(0.0);
    }

    let shape_lod = filter_level(filter_radius_km, layer.billow_scale_km / SHAPE_TEXELS);
    let base = shape_noise.SampleLevel(repeat_sampler, w_km / layer.billow_scale_km, shape_lod).r;
    // the profile reaches full density a short way in, so the detail only erodes the skin. spreading it over the
    // whole cloud carved curly holes through the core and read as cotton candy
    let lower = 1.0 - envelope;
    let shape = saturate(remap(base, lower, lower + THRESHOLD_PROFILE_DEPTH, 0.0, 1.0));
    let lwc = cloud_liquid_water(saturate(h01), layer.base_water_fraction);
    let strength = min(layer.detail_depth_km * THRESHOLD_DETAIL_PER_KM, THRESHOLD_MAX_STRENGTH)
        * cloud_detail_fade(layer, camera_distance_km);
    if (!is_detailed || shape <= 0.0 || strength <= 0.0) {
        return f32x2(shape * envelope * lwc);
    }

    // nubis evolved: thinning cloud turns to curly wisps, dense cloud keeps its billows. cirriform erodes with the
    // wisps alone, the billows erode the worley borders and the wisps leave their creases
    let d = detail_lookup(detail_noise, curl_noise, repeat_sampler, layer, w_km, h01, filter_radius_km);
    let billow = 1.0 - lerp(d.r, d.g, 0.5);
    let wisp = lerp(d.b, d.a, shape);
    let modifier = select(layer.form == CloudForm::Cirriform, wisp, billow);
    let eroded = saturate(remap(shape, modifier * strength, 1.0, 0.0, 1.0));
    return f32x2(eroded, shape) * (envelope * lwc);
}

// density is in [0, 1] and never lower without detail than with it, the reference tracer and the shadow volume
// use that as their majorant. a filter radius above zero reads the matching mip of every texture
public func cloud_density(
    Texture2DArray<f32x4> weather_map,
    Image3D<f32x4> shape_noise,
    Image3D<f32x4> detail_noise,
    Image2D<f32x4> curl_noise,
    Sampler repeat_sampler,
    CloudLayer layer,
    f32x3 p_km,
    f32 h01,
    f32 camera_distance_km,
    bool is_detailed,
    f32 filter_radius_km = 0.0
) -> CloudSample {
    CloudSample result = {};
    if (h01 < 0.0 || h01 > 1.0) {
        return result;
    }

    // wind leans the cloud downwind with height, turning by the veer as it climbs, and stretches everything along
    // its direction. the lookup moves upwind as it climbs, so the tops land downwind of their bases. the noise
    // scrolls with the wind while the coverage drifts slower (nubis 2017), so clouds evolve instead of sliding
    let wind = layer.wind_direction;
    let wind_across = f32x2(-wind.y, wind.x);
    let veer = layer.wind_veer * h01;
    let skew_dir = wind * cos(veer) + wind_across * sin(veer);
    let skewed_xz = p_km.xz - skew_dir * (layer.wind_skew_km * h01);
    let noise_xz = wind_space(skewed_xz - layer.wind_offset_km, wind, wind_across, layer.wind_stretch);
    let cover_xz = wind_space(skewed_xz - layer.weather_offset_km, wind, wind_across, layer.wind_stretch);
    let w_km = f32x3(noise_xz.x, p_km.y, noise_xz.y);

    var densities = f32x2(0.0);
    if (layer.form == CloudForm::Cumuliform) {
        densities = cumulus_layer_density(
            weather_map, shape_noise, detail_noise, curl_noise, repeat_sampler, layer, w_km, cover_xz, h01,
            camera_distance_km, is_detailed, filter_radius_km);
    } else {
        densities = threshold_layer_density(
            weather_map, shape_noise, detail_noise, curl_noise, repeat_sampler, layer, w_km, cover_xz, h01,
            camera_distance_km, is_detailed, filter_radius_km);
    }

    result.density = densities.x;
    result.bound = densities.y;

    return result;
}
