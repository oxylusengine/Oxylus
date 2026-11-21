module cloud_cumulus;

import common;

public struct CumulusShapeParams {
    public f32 billow_depth_km;
    public f32 detail_depth_km;
    public f32 edge_width_km;
    public f32 base_water_fraction;
};

public struct CumulusShape {
    public f32 s_km;
    public f32 altitude_km;
    public f32 height_fraction;
    public f32 cloud_top_km;
    public f32 lwc;
};

static const f32 PEAK_WATER_AT = 0.7;
static const f32 ENTRAINMENT = 0.15;
// lobes reach about a third of a heap's radius, about a fifth of its height at the usual aspect. deeper and small
// clouds fall apart
static const f32 MAX_BILLOW_TOP_FRACTION = 0.2;
static const f32 MIN_EDGE_WIDTH_KM = 1.0e-3;
static const f32 BASE_BILLOW_LIFT = 0.5;
static const f32 BASE_CORNER_FRACTION = 0.4;
static const f32 MIN_BASE_CORNER_KM = 0.03;
static const f32 MAX_BASE_CORNER_KM = 0.6;

public func cloud_liquid_water(f32 x, f32 base_water_fraction) -> f32 {
    let rise = lerp(base_water_fraction, 1.0, saturate(x / PEAK_WATER_AT));
    let fall = 1.0 - ENTRAINMENT * saturate((x - PEAK_WATER_AT) / (1.0 - PEAK_WATER_AT));
    return rise * fall;
}

// first order distance below the height field surface, the slope turns the vertical gap into a normal one
public func cumulus_shape(
    f32 surface_km,
    f32 slope,
    f32 cloud_top_km,
    f32 altitude_km,
    CumulusShapeParams params
) -> CumulusShape {
    let is_inside = surface_km > 0.0;
    let top_km = max(cloud_top_km, 1.0e-3);

    CumulusShape shape;
    shape.s_km = select(is_inside, (surface_km - altitude_km) * rsqrt(1.0 + slope * slope), -1.0);
    shape.altitude_km = altitude_km;
    shape.height_fraction = altitude_km / top_km;
    shape.cloud_top_km = top_km;
    shape.lwc = cloud_liquid_water(saturate(shape.height_fraction), params.base_water_fraction);
    return shape;
}

public func cumulus_density(CumulusShape shape, f32 billow_noise, f32 detail_noise, CumulusShapeParams params) -> f32 {
    // the sides erode evenly all the way down, weaker billows near the base left the base sticking out as a brim
    let billow_depth = min(params.billow_depth_km, MAX_BILLOW_TOP_FRACTION * shape.cloud_top_km);
    let billow_erosion = billow_depth * (1.0 - saturate(billow_noise));
    let detail_erosion = params.detail_depth_km * (1.0 - saturate(detail_noise));
    let side = shape.s_km - billow_erosion - detail_erosion;

    // a base the noise never touched met the sides in a square corner on one plane for every cloud, which read as the
    // whole layer cut off with a knife. the base now lifts a little with the billows and curls up into the sides
    let base = shape.altitude_km - BASE_BILLOW_LIFT * billow_erosion - detail_erosion;
    let corner = clamp(BASE_CORNER_FRACTION * shape.cloud_top_km, MIN_BASE_CORNER_KM, MAX_BASE_CORNER_KM);
    let rounding = max(f32x2(corner - side, corner - base), 0.0);
    let s = max(corner, min(side, base)) - length(rounding);
    return saturate(s / max(params.edge_width_km, MIN_EDGE_WIDTH_KM)) * shape.lwc;
}

// detail only removes density, so this never reads lower than cumulus_density
public func cumulus_density_bound(CumulusShape shape, f32 billow_noise, CumulusShapeParams params) -> f32 {
    return cumulus_density(shape, billow_noise, 1.0, params);
}
