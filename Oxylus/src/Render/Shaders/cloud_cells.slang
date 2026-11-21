module cloud_cells;

import common;
import cloud_noise;

public struct CumulusCellParams {
    public f32 tile_km;
    public f32 mean_diameter_km;
    public f32 size_spread;
    public f32 size_exponent;
    public f32 coverage;
    public f32 aspect;
    public f32 aspect_spread;
    public f32 thickness_km;
    public f32 dome_roundness;
};

// a height field over the cloud base, the union of every turret's dome. one surface instead of one blob per texel,
// so turrets merge into a heap with creases between them instead of stepping where the owning blob changes
public struct CumulusCell {
    public f32 height_fraction;
    public f32 slope_code;
    public f32 cloud_top_fraction;
};

static const f32 MAX_SIZE_RATIO = 8.0;
static const f32 TARGET_OCCUPANCY = 0.6;
static const f32 MAX_OCCUPANCY = 0.85;
static const f32 MAX_COVERAGE = 0.95;
static const f32 SHAPE_FACTOR = 1.15;
static const f32 JITTER = 0.7;
static const f32 WARP_AMPLITUDE = 0.15;
static const f32 MIN_TOP_KM = 0.1;
static const i32 MAX_SEARCH = 6;
static const f32 TWO_PI = 6.28318530718;

static const u32 SALT_OCCUPANCY = 0x2545F491u;
static const u32 SALT_JITTER = 0x4F6CDD1Du;
static const u32 SALT_SHAPE = 0x9E3779B9u;
static const u32 SALT_SATELLITE_A = 0x7FEB352Du;
static const u32 SALT_SATELLITE_B = 0x846CA68Bu;
static const u32 SALT_WARP_X = 0x1B873593u;
static const u32 SALT_WARP_Y = 0xCC9E2D51u;

// cloud_noise keeps its hashes internal, so this is the same pcg3d construction on a 2d cell with a free salt
func cell_pcg(u32x3 input) -> u32x3 {
    var v = input * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return v;
}

func cell_hash(i32x2 cell, u32 seed) -> f32x3 {
    let salt = u32x3(seed * 0x9E3779B1u, seed * 0x85EBCA77u + 0x27D4EB2Fu, seed * 0xC2B2AE3Du + 0x165667B1u);
    return f32x3(cell_pcg(u32x3(i32x3(cell, 0)) ^ salt) >> 8u) * (1.0 / 16777216.0);
}

func power_integral(f32 k, f32 lo, f32 hi) -> f32 {
    let e = k + 1.0;
    let is_log = abs(e) < 1.0e-4;
    let safe_e = select(is_log, 1.0, e);
    return select(is_log, log(hi / lo), (pow(hi, e) - pow(lo, e)) / safe_e);
}

struct CellGrid {
    i32 cells;
    f32 spacing;
    f32 occupancy;
    f32 d_min;
    f32 ratio;
    f32 exponent;
    i32 reach;
};

func make_grid(CumulusCellParams params) -> CellGrid {
    let raw_exponent = max(params.size_exponent, 0.0);
    let exponent = select(abs(raw_exponent - 1.0) < 1.0e-3, 1.001, raw_exponent);
    let ratio = 1.0 + (MAX_SIZE_RATIO - 1.0) * saturate(params.size_spread);

    // median of the truncated power law is d_min * m, solved for d_min so the median lands on mean_diameter_km
    let e1 = 1.0 - exponent;
    let m = pow((1.0 + pow(ratio, e1)) * 0.5, 1.0 / e1);
    let d_min = params.mean_diameter_km / m;
    let d_max = d_min * ratio;

    let mean_d2 = power_integral(2.0 - exponent, d_min, d_max) / power_integral(-exponent, d_min, d_max);
    let cloud_area = 0.78539816339 * mean_d2 * SHAPE_FACTOR;

    // footprints overlap like random discs, so ask for -ln(1 - coverage) of raw area to land on the coverage
    let raw_cover = -log(1.0 - clamp(params.coverage, 0.0, MAX_COVERAGE));
    let target_spacing = sqrt(TARGET_OCCUPANCY * cloud_area / max(raw_cover, 1.0e-4));

    CellGrid grid;
    grid.cells = max(i32(round(params.tile_km / target_spacing)), 4);
    grid.spacing = params.tile_km / f32(grid.cells);
    grid.occupancy = min(raw_cover * grid.spacing * grid.spacing / cloud_area, MAX_OCCUPANCY);
    grid.d_min = d_min;
    grid.ratio = ratio;
    grid.exponent = exponent;
    grid.reach = min(i32(ceil(d_max * 1.0 / grid.spacing + 0.5 + 0.5 * JITTER)), MAX_SEARCH);
    return grid;
}

// superellipse dome over a disc, height and the magnitude of its slope in km per km
func blob_dome(f32x2 p, f32x2 centre, f32 radius, f32 top_km, f32 roundness) -> f32x2 {
    let u = length(p - centre) / radius;
    let t = clamp(u, 1.0e-4, 0.999);
    let inner = max(1.0 - pow(t, roundness), 1.0e-3);
    let height = top_km * pow(inner, 1.0 / roundness);
    let slope = top_km * pow(t, roundness - 1.0) * pow(inner, 1.0 / roundness - 1.0) / radius;
    let is_inside = u < 1.0;
    return select(is_inside, f32x2(height, slope), f32x2(0.0));
}

// slope as atan over a quarter turn, so a vertical wall still fits in [0, 1)
public func cumulus_encode_slope(f32 slope) -> f32 {
    return atan(slope) * (2.0 / PI);
}

public func cumulus_decode_slope(f32 code) -> f32 {
    return tan(min(code, 0.999) * (0.5 * PI));
}

public func cumulus_cell_field(f32x2 uv, CumulusCellParams params, u32 seed) -> CumulusCell {
    let grid = make_grid(params);
    let p = uv * params.tile_km;
    let base = i32x2(floor(p / grid.spacing));

    let warp_freq = clamp(i32(round(params.tile_km / params.mean_diameter_km)), 2, 64);
    let warp = f32x2(
        perlin2(uv, warp_freq, seed ^ SALT_WARP_X) + 0.5 * perlin2(uv, warp_freq * 2, seed ^ SALT_WARP_X ^ 1u),
        perlin2(uv, warp_freq, seed ^ SALT_WARP_Y) + 0.5 * perlin2(uv, warp_freq * 2, seed ^ SALT_WARP_Y ^ 1u)
    ) * (1.0 / 1.5);

    let e1 = 1.0 - grid.exponent;
    let size_scale = 1.0 - pow(grid.ratio, e1);
    let roundness = max(params.dome_roundness, 1.0);

    var height = 0.0;
    var slope = 0.0;
    var cloud_top = 0.0;
    for (i32 dy = -grid.reach; dy <= grid.reach; dy++) {
        for (i32 dx = -grid.reach; dx <= grid.reach; dx++) {
            let cell = base + i32x2(dx, dy);
            let wrapped = i32x2(wrap_cell_index(cell.x, grid.cells), wrap_cell_index(cell.y, grid.cells));

            let occupy = cell_hash(wrapped, seed ^ SALT_OCCUPANCY);
            if (occupy.x >= grid.occupancy) {
                continue;
            }

            let diameter = grid.d_min * pow(1.0 - occupy.y * size_scale, 1.0 / e1);
            let radius = 0.5 * diameter;
            let jitter = cell_hash(wrapped, seed ^ SALT_JITTER);
            let centre = (f32x2(cell) + 0.5 + (jitter.xy - 0.5) * JITTER) * grid.spacing;

            let shape = cell_hash(wrapped, seed ^ SALT_SHAPE);
            let sat_a = cell_hash(wrapped, seed ^ SALT_SATELLITE_A);
            let sat_b = cell_hash(wrapped, seed ^ SALT_SATELLITE_B);
            let dir_a = f32x2(cos(sat_a.x * TWO_PI), sin(sat_a.x * TWO_PI));
            let dir_b = f32x2(cos(sat_b.x * TWO_PI), sin(sat_b.x * TWO_PI));
            let centre_a = centre + dir_a * diameter * lerp(0.25, 0.4, sat_a.y);
            let centre_b = centre + dir_b * diameter * lerp(0.25, 0.4, sat_b.y);
            let radius_a = radius * lerp(0.5, 0.7, sat_a.z);
            let radius_b = radius * lerp(0.5, 0.7, sat_b.z);
            let has_b = shape.y < 0.5;

            // every turret keeps the cloud's aspect, so the satellites stand lower than the main tower
            let aspect = params.aspect * exp2((shape.x * 2.0 - 1.0) * params.aspect_spread);
            let top_main = clamp(aspect * 2.0 * radius, MIN_TOP_KM, params.thickness_km);
            let top_a = clamp(aspect * 2.0 * radius_a, MIN_TOP_KM, params.thickness_km);
            let top_b = select(has_b, clamp(aspect * 2.0 * radius_b, MIN_TOP_KM, params.thickness_km), 0.0);

            let q = p + warp * (WARP_AMPLITUDE * diameter);
            var dome = blob_dome(q, centre, radius, top_main, roundness);
            let dome_a = blob_dome(q, centre_a, radius_a, top_a, roundness);
            let dome_b = blob_dome(q, centre_b, radius_b, max(top_b, 1.0e-4), roundness) * select(has_b, 1.0, 0.0);
            dome = select(dome_a.x > dome.x, dome_a, dome);
            dome = select(dome_b.x > dome.x, dome_b, dome);

            let is_winner = dome.x > height;
            height = select(is_winner, dome.x, height);
            slope = select(is_winner, dome.y, slope);
            cloud_top = select(is_winner, top_main, cloud_top);
        }
    }

    CumulusCell result;
    result.height_fraction = height / params.thickness_km;
    result.slope_code = cumulus_encode_slope(slope);
    result.cloud_top_fraction = cloud_top / params.thickness_km;
    return result;
}

func wrap_cell_index(i32 c, i32 period) -> i32 {
    return ((c % period) + period) % period;
}
