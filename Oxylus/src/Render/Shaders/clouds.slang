module clouds;

import common;
import gpu;
import scene;
import cloud_noise;

public struct CloudEnvelope {
    public f32 value;
    public f32 weather_field;
    public f32 type;
    public f32 height_over_top;
};


// (near, far) of the ray against a sphere at the origin, far < near when it misses. the miss test works off the
// closest approach point because radii of thousands of km leave no precision for b * b - c
func ray_sphere_span(f32x3 origin, f32x3 dir, f32 radius) -> f32x2 {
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

public func cloud_envelope(
    Texture2DArray<f32x4> weather_map,
    Sampler repeat_sampler,
    CloudLayer layer,
    f32x2 xz_km,
    f32 h01
) -> CloudEnvelope {
    let weather = weather_map.SampleLevel(repeat_sampler, f32x3(xz_km / layer.weather_extent_km, f32(layer.weather_slice)), 0.0);
    let type = saturate(layer.cloud_type + (weather.g - 0.5) * layer.type_variation);
    let top = lerp(0.2, 1.0, type);
    let x = h01 / top;
    let rise = x * x;
    let thresh = (1.0 - layer.coverage) + layer.coverage * rise;
    let envelope = smoothstep(thresh, thresh + layer.edge_softness, weather.r) * saturate(h01 / 0.05);

    CloudEnvelope result;
    result.value = envelope;
    result.weather_field = weather.r;
    result.type = type;
    result.height_over_top = x;
    return result;
}

func wind_space(f32x2 xz, f32x2 wind, f32x2 wind_across, f32 stretch) -> f32x2 {
    let along = dot(xz, wind) / stretch;
    let across = dot(xz, wind_across);
    return wind * along + wind_across * across;
}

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
    bool is_detailed
) -> f32 {
    if (h01 < 0.0 || h01 > 1.0) {
        return 0.0;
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

    let envelope = cloud_envelope(weather_map, repeat_sampler, layer, cover_xz, h01);
    if (envelope.height_over_top > 1.0 || envelope.value <= 0.0) {
        return 0.0;
    }

    let base = shape_noise.SampleLevel(repeat_sampler, w_km / layer.shape_noise_scale_km, 0.0).r;
    let shape = saturate(remap(base, 1.0 - envelope.value, 1.0, 0.0, 1.0));
    let fade = saturate((layer.detail_distance_km - camera_distance_km) / (0.2 * layer.detail_distance_km));
    let strength = layer.detail_strength * fade;
    if (!is_detailed || shape <= 0.0 || strength <= 0.0) {
        return shape * envelope.value;
    }

    // curl bends only the detail, most at the base (horizon 2015). bending the shape or the envelope dragged round
    // masses into horns. the per-plane 2d curls sum to a divergence free 3d swirl, one xz lookup for both horizontal
    // axes streaked the sides
    let curl_uv = w_km / layer.curl_noise_scale_km;
    let c_xy = curl_noise.SampleLevel(repeat_sampler, curl_uv.xy, 0.0).rg * 2.0 - 1.0;
    let c_yz = curl_noise.SampleLevel(repeat_sampler, curl_uv.yz, 0.0).ba * 2.0 - 1.0;
    let c_xz = curl_noise.SampleLevel(repeat_sampler, curl_uv.xz + 0.37, 0.0).rg * 2.0 - 1.0;
    let swirl = f32x3(c_xy.x + c_xz.x, c_xy.y + c_yz.x, c_yz.y + c_xz.y) * 0.5;
    let q = w_km + swirl * layer.curl_strength_km * (1.0 - h01);
    let d = detail_noise.SampleLevel(repeat_sampler, q / layer.detail_noise_scale_km, 0.0);
    // nubis evolved: thinning cloud turns to curly wisps, dense cloud keeps its billows. the billows erode the
    // worley borders, the wisps erode inside the alligator cells and leave their creases
    let billow = 1.0 - lerp(d.r, d.g, layer.detail_mix);
    let wisp = lerp(d.b, d.a, shape);
    let modifier = lerp(billow, wisp, saturate(layer.wispiness * (1.0 - shape)));
    let eroded = saturate(remap(shape, modifier * strength, 1.0, 0.0, 1.0));
    return eroded * envelope.value;
}
