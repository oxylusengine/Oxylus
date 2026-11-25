module sky;

import gpu;
import common;
import scene;

public func from_sub_uvs_to_unit(f32x2 uv, f32x2 res) -> f32x2 {
    return (uv - 0.5 / res) * (res / (res - 1.0));
}

public func from_unit_to_sub_uvs(f32x2 uv, f32x2 res) -> f32x2 {
    return (uv + 0.5 / res) * (res / (res + 1.0));
}

public func transmittance_params_to_lut_uv(f32 atmos_radius, f32 planet_radius, f32x2 p) -> f32x2 {
    f32 h = com::safe_sqrt(
        atmos_radius * atmos_radius -
        planet_radius * planet_radius);
    f32 rho = com::safe_sqrt(p.x * p.x - planet_radius * planet_radius);
    f32 discriminant = p.x * p.x * (p.y * p.y - 1.0) +
        atmos_radius * atmos_radius;
    f32 d = max(0.0, -p.x *  p.y + com::safe_sqrt(discriminant));
    f32 d_min = atmos_radius - p.x;
    f32 d_max = rho + h;
    f32 mu = (d - d_min) / (d_max - d_min);
    f32 r = rho / h;

    return f32x2(mu, r);
}

public func multiscattering_params_to_lut_uv(in Atmosphere atmosphere, f32 altitude, f32 cos_theta) -> f32x2 {
    f32x2 uv = clamp(f32x2(
        cos_theta * 0.5 + 0.5,
        altitude / (atmosphere.atmos_radius - atmosphere.planet_radius)),
        0.0, 1.0);
    return from_unit_to_sub_uvs(uv, f32x2(atmosphere.multiscattering_lut_size.xy));
}

public func sky_view_params_to_lut_uv(
    Atmosphere *atmosphere,
    bool intersect_planet,
    f32 altitude,
    f32 view_zenith_cos_angle,
    f32x2 light_on_plane
) -> f32x2 {
    f32 horizon = com::safe_sqrt(altitude * altitude - atmosphere.planet_radius * atmosphere.planet_radius);
    f32 beta = acos(horizon / altitude);
    f32 zenith_horizon_angle = PI - beta;
    f32 view_zenith_angle = acos(view_zenith_cos_angle);

    f32x2 uv = 0.0;
    if (!intersect_planet) {
        f32 coord = view_zenith_angle / zenith_horizon_angle;
        coord = 1.0 - coord;
        coord = com::safe_sqrt(coord);
        coord = 1.0 - coord;
        uv.y = coord * 0.5;
    } else {
        f32 coord = (view_zenith_angle - zenith_horizon_angle) / beta;
        coord = com::safe_sqrt(coord);
        uv.y = coord * 0.5 + 0.5;
    }

    uv.x = sqrt(acos(clamp(light_on_plane.x, -1.0, 1.0)) / PI);
    return from_unit_to_sub_uvs(uv, f32x2(atmosphere.sky_view_lut_size.xy));
}

public func uv_to_sky_view_lut_params(
    in Atmosphere atmosphere,
    f32x2 uv,
    f32 altitude
) -> f32x3 {
    uv = from_sub_uvs_to_unit(uv, f32x2(atmosphere.sky_view_lut_size.xy));
    f32 horizon = com::safe_sqrt(altitude * altitude - atmosphere.planet_radius * atmosphere.planet_radius);
    f32 beta = acos(horizon / altitude);
    f32 zenith_horizon_angle = PI - beta;

    f32 view_zenith_angle = 0.0;
    if (uv.y < 0.5) {
        f32 coord = uv.y * 2.0;
        coord = 1.0 - coord;
        coord *= coord;
        coord = 1.0 - coord;
        view_zenith_angle = zenith_horizon_angle * coord;
    } else {
        f32 coord = uv.y * 2.0 - 1.0;
        coord *= coord;
        view_zenith_angle = zenith_horizon_angle + beta * coord;
    }

    const f32 azimuth = uv.x * uv.x * PI;
    return f32x3(
        sin(view_zenith_angle) * cos(azimuth),
        cos(view_zenith_angle),
        sin(view_zenith_angle) * sin(azimuth)
    );
}

public func move_to_top_atmosphere(inout f32x3 pos, f32x3 dir, f32 atmos_radius) -> bool {
    f32 h = length(pos);
    if (h > atmos_radius) {
        const let top_intersection = com::ray_sphere_intersect_nearest(pos, dir, atmos_radius);
        if (top_intersection.hasValue) {
            f32x3 up_vec = pos / h;
            f32x3 up_offset = up_vec * -PLANET_RADIUS_OFFSET;
            pos = pos + dir * top_intersection.value + up_offset;
        } else {
            return false;
        }
    }
    return true;
}

public func sample_density_profile(in DensityProfileLayer layer_0, in DensityProfileLayer layer_1, f32 height) -> f32 {
    let is_first_layer = height < layer_0.width;
    let layer_width_sum = layer_0.width + layer_1.width;
    let exp_term = select(is_first_layer, layer_0.exp_term, layer_1.exp_term);
    let exp_scale = select(is_first_layer, layer_0.exp_scale, layer_1.exp_scale);
    let linear_term = select(is_first_layer, layer_0.linear_term, layer_1.linear_term);
    let constant_term = select(is_first_layer, layer_0.constant_term, layer_1.constant_term);
    let density = max(exp_term * exp(exp_scale * height) + linear_term * height + constant_term, 0.0);
    return select(height < layer_width_sum, density, 0.0);
}

func integrate_density_layer(in DensityProfileLayer layer, f32 start, f32 end) -> f32 {
    let is_exponential = abs(layer.exp_scale) > 1e-6;
    let exp_integral = select(
        is_exponential,
        layer.exp_term * (exp(layer.exp_scale * end) - exp(layer.exp_scale * start)) / select(is_exponential, layer.exp_scale, 1.0),
        layer.exp_term * (end - start));
    return exp_integral + 0.5 * layer.linear_term * (end * end - start * start) + layer.constant_term * (end - start);
}

// mean density over the altitudes a march step spans, a point sample jumps whenever a layer edge
// crosses it and that shows up as bands in the sky
public func average_density_profile(
    in DensityProfileLayer layer_0,
    in DensityProfileLayer layer_1,
    f32 altitude_a,
    f32 altitude_b
) -> f32 {
    let low = min(altitude_a, altitude_b);
    let high = max(altitude_a, altitude_b);
    let layer_0_end = layer_0.width;
    let layer_1_end = layer_0.width + layer_1.width;
    let integral = integrate_density_layer(layer_0, min(low, layer_0_end), min(high, layer_0_end)) +
        integrate_density_layer(layer_1, clamp(low, layer_0_end, layer_1_end), clamp(high, layer_0_end, layer_1_end));
    let span = high - low;
    let average = max(integral / max(span, 1e-4), 0.0);
    return select(span > 1e-4, average, sample_density_profile(layer_0, layer_1, 0.5 * (low + high)));
}

public struct MediumScattering {
    public f32x3 rayleigh_scattering;
    public f32x3 rayleigh_extinction;

    public f32x3 mie_scattering;
    public f32x3 mie_extinction;

    public f32x3 ozone_absorption;
    public f32x3 ozone_extinction;

    public f32x3 scattering_sum;
    public f32x3 extinction_sum;

    [ForceInline]
    public __init(in Atmosphere atmosphere, f32 step_start_altitude, f32 step_end_altitude) {
        const f32 start = max(0.0, step_start_altitude);
        const f32 end = max(0.0, step_end_altitude);

        const f32 rayleigh_density = average_density_profile(atmosphere.rayleigh_layer_0, atmosphere.rayleigh_layer_1, start, end);
        const f32 mie_density = average_density_profile(atmosphere.mie_layer_0, atmosphere.mie_layer_1, start, end);
        const f32 ozone_density = average_density_profile(atmosphere.ozone_layer_0, atmosphere.ozone_layer_1, start, end);

        this.rayleigh_scattering = atmosphere.rayleigh_scatter * rayleigh_density;
        this.rayleigh_extinction = this.rayleigh_scattering;  // Rayleigh scattering doesn't have absorption behavior

        this.mie_scattering = atmosphere.mie_scatter * mie_density;
        this.mie_extinction = atmosphere.mie_extinction * mie_density;  // Mie scattering doesn't have absorption behavior

        this.ozone_absorption = atmosphere.ozone_absorption * ozone_density;
        this.ozone_extinction = this.ozone_absorption;

        this.scattering_sum = this.rayleigh_scattering + this.mie_scattering;
        this.extinction_sum = this.rayleigh_extinction + this.mie_extinction + this.ozone_extinction;
    }
};

public struct AtmosphereLuminance {
    public f32x3 luminance = 0.0;
    public f32x3 multiscattering_as_1 = 0.0;
    public f32x3 transmittance = 1.0;
};

public struct AtmosphereIntegrateInfo {
    public f32x3 eye_pos = {};
    public f32x3 eye_dir = {};
    public f32x3 sun_dir = {};
    public f32 sun_intensity = 1.0;
    public f32 step_count = 32.0;
    public f32 t_max = -1.0;
    public bool eval_planet_luminance = false;
    public bool eval_multiscattering = false;
};

public func integrate_single_scattered_luminance(
    in AtmosphereIntegrateInfo info,
    in Atmosphere atmosphere,
    in Sampler lut_sampler,
    in Texture2D<f32x4> transmittance_image,
    in Texture2D<f32x4> multiscattering_image
) -> AtmosphereLuminance {
    AtmosphereLuminance result = {};

    if (dot(info.eye_pos, info.eye_pos) <= atmosphere.planet_radius * atmosphere.planet_radius) {
        return result;
    }

    let planet_intersection = com::ray_sphere_intersect_nearest(info.eye_pos, info.eye_dir, atmosphere.planet_radius);
    var integration_length = 0.0;
    if (info.t_max == -1.0) {
        let atmos_intersection = com::ray_sphere_intersect_nearest(info.eye_pos, info.eye_dir, atmosphere.atmos_radius);
        if (!atmos_intersection.hasValue) {
            // No intersection
            return result;
        } else if (!planet_intersection.hasValue) {
            // Atmosphere only intersection
            integration_length = atmos_intersection.value;
        } else {
            integration_length = max(0.0, planet_intersection.value);
        }
    } else {
        integration_length = info.t_max;
    }

    f32 cos_theta = dot(info.sun_dir, info.eye_dir);
    f32 rayleigh_phase = com::rayleigh_phase(cos_theta);
    f32 mie_phase = com::henyey_greenstein_draine_phase(atmosphere.mie_asymmetry, cos_theta);

    var step_length = integration_length / info.step_count;
    var old_ray_shift = 0.0;
    var old_altitude = length(info.eye_pos) - atmosphere.planet_radius;
    for (f32 step = 0.0; step < info.step_count; step += 1.0) {
        var new_ray_shift = integration_length * (step + 0.3) / info.step_count;
        step_length = new_ray_shift - old_ray_shift;
        old_ray_shift = new_ray_shift;

        let step_pos = info.eye_pos + new_ray_shift * info.eye_dir;
        f32 h = length(step_pos);
        f32 altitude = h - atmosphere.planet_radius;
        let medium_info = MediumScattering(atmosphere, old_altitude, altitude);
        old_altitude = altitude;

        f32x3 up_vec = normalize(step_pos);
        f32x3 up_vec_scaled = PLANET_RADIUS_OFFSET * up_vec;
        f32 sun_theta = dot(info.sun_dir, up_vec);

        f32x2 transmittance_uv = transmittance_params_to_lut_uv(atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(h, sun_theta));
        f32x3 sun_transmittance = transmittance_image.SampleLevel(lut_sampler, transmittance_uv, 0.0).rgb;

        f32x3 MS = 0.0;
        if (info.eval_multiscattering) {
            f32x2 multiscatter_uv = multiscattering_params_to_lut_uv(atmosphere, altitude, sun_theta);
            MS = multiscattering_image.SampleLevel(lut_sampler, multiscatter_uv, 0.0).rgb;
        }

        f32x3 scattering_phase = medium_info.mie_scattering * mie_phase + medium_info.rayleigh_scattering * rayleigh_phase;;
        f32 earth_shadow = com::ray_sphere_intersect_nearest(step_pos - up_vec_scaled, info.sun_dir, atmosphere.planet_radius).hasValue ? 0.0 : 1.0;
        f32x3 sun_luminance = earth_shadow * sun_transmittance * scattering_phase + (MS * medium_info.scattering_sum);
        f32x3 step_transmittance = exp(-step_length * medium_info.extinction_sum);

        const f32x3 safe_extinction = max(medium_info.extinction_sum, 1e-6);
        f32x3 integral = (sun_luminance - sun_luminance * step_transmittance) / safe_extinction;
        f32x3 ms_integral = (medium_info.scattering_sum - medium_info.scattering_sum * step_transmittance) / safe_extinction;

        result.luminance += info.sun_intensity * (integral * result.transmittance);
        result.multiscattering_as_1 += ms_integral * result.transmittance;
        result.transmittance *= step_transmittance;
    }

    // Accumulate light bouncing off planet's ground
    if (info.eval_planet_luminance && planet_intersection.hasValue && integration_length == planet_intersection.value) {
        f32x3 planet_pos = info.eye_pos + integration_length * info.eye_dir;
        f32 h = length(planet_pos);
        f32x3 up_vec = planet_pos / h;
        f32 sun_theta = dot(info.sun_dir, up_vec);
        f32 NoL = saturate(dot(normalize(info.sun_dir), normalize(up_vec)));

        f32x2 transmittance_uv = transmittance_params_to_lut_uv(atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(h, sun_theta));
        f32x3 sun_transmittance = transmittance_image.SampleLevel(lut_sampler, transmittance_uv, 0.0).rgb;

        result.luminance += info.sun_intensity * (sun_transmittance * result.transmittance * NoL * atmosphere.terrain_albedo / PI);
    }

    return result;
}

public func sample_aerial_perspective(
    Atmosphere *atmosphere,
    in Texture3D<f32x4> aerial_perspective_lut,
    in Sampler sampler,
    f32x2 uv,
    f32x3 camera_relative_pos
) -> f32x4 {
    let lut_size = f32x3(atmosphere.aerial_perspective_lut_size);
    let per_slice_depth = f32(lut_size.x / lut_size.z);
    let aerial_perspective_lut_depth = lut_size.z;

    let relative_depth = max(0.0, length(camera_relative_pos) - atmosphere.aerial_perspective_start_km);
    let linear_slice = relative_depth * rcp(per_slice_depth);
    let linear_w = linear_slice * rcp(aerial_perspective_lut_depth);
    let non_linear_w = sqrt(linear_w);
    let non_linear_slice = non_linear_w * aerial_perspective_lut_depth;

    var weight = 1.0;
    let half_slice_depth = 0.70710678118654752440084436210485f;  // sqrt(0.5f)
    if (non_linear_slice < half_slice_depth) {
        weight = saturate(non_linear_slice * non_linear_slice * 2.0);
    }

    let near_depth_fade_out = 1.0 / 0.001;
    weight *= saturate(relative_depth * near_depth_fade_out);

#if 0
    return f32x4(relative_depth, linear_slice, non_linear_w, linear_w);
#endif
    var aerial_perspective = aerial_perspective_lut.SampleLevel(sampler, f32x3(uv, non_linear_w), 0.0);
    aerial_perspective.xyz *= weight;
    aerial_perspective.w = 1.0 - (weight * (1.0 - aerial_perspective.w));
    aerial_perspective.xyz *= atmosphere.aerial_perspective_exposure;

    return aerial_perspective;
}


public struct SkyViewSample {
    public f32x4 value;
    public bool is_planet_hit;
};

public func sample_sky_view(
    Atmosphere *atmosphere,
    in Sampler sampler,
    in Texture2D<f32x4> sky_view_image,
    f32x3 sun_dir,
    f32x3 eye_pos,
    f32x3 eye_dir
) -> SkyViewSample {
    let height = length(eye_pos);
    let up_vec = eye_pos / height;
    let view_zenith_cos_angle = dot(eye_dir, up_vec);

    let side_vec_raw = cross(up_vec, eye_dir);
    let side_vec = length(side_vec_raw) > 1e-5 ? normalize(side_vec_raw) : f32x3(1.0, 0.0, 0.0);
    let forward_vec = normalize(cross(side_vec, up_vec));

    let sun_dir = normalize(sun_dir);
    let light_on_plane = com::safe_normalize(
        f32x2(dot(sun_dir, forward_vec), dot(sun_dir, side_vec)),
        f32x2(1.0, 0.0));

    let intersect_planet = com::ray_sphere_intersect_nearest(eye_pos, eye_dir, atmosphere.planet_radius).hasValue;
    let uv = sky_view_params_to_lut_uv(atmosphere, intersect_planet, height, view_zenith_cos_angle, light_on_plane);

    SkyViewSample result;
    result.value = sky_view_image.SampleLevel(sampler, uv, 0.0);
    result.is_planet_hit = intersect_planet;
    return result;
}

public func get_atmosphere_illuminance_along_ray(
    Atmosphere *atmosphere,
    in Sampler sampler,
    in Texture2D<f32x4> sky_view_image,
    f32x3 sun_dir,
    f32x3 eye_pos,
    f32x3 eye_dir
) -> f32x3 {
    let result = sample_sky_view(atmosphere, sampler, sky_view_image, sun_dir, eye_pos, eye_dir).value;
    return com::sanitize(result.rgb * result.a);
}

public func get_direct_sun_lighting(
    Atmosphere *atmosphere,
    in Sampler sampler,
    in Texture2D<f32x4> transmittance_lut,
    f32 eye_altitude,
    f32 sun_cos_theta
) -> f32x3 {
    let transmittance_uv = transmittance_params_to_lut_uv(
        atmosphere.atmos_radius,
        atmosphere.planet_radius,
        f32x2(eye_altitude, sun_cos_theta));

    return transmittance_lut.SampleLevel(sampler, transmittance_uv, 0.0).rgb;
}
