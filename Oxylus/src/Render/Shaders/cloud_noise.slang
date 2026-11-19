module cloud_noise;

import common;

func pcg3d(u32x3 input) -> u32x3 {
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

func hash_cell3(i32x3 cell, u32 seed) -> f32x3 {
    let salt = u32x3(seed * 0x9E3779B1u, seed * 0x85EBCA77u + 0x27D4EB2Fu, seed * 0xC2B2AE3Du + 0x165667B1u);
    return f32x3(pcg3d(u32x3(cell) ^ salt) >> 8u) * (1.0 / 16777216.0);
}

func hash_cell2(i32x2 cell, u32 seed) -> f32x2 {
    return hash_cell3(i32x3(cell, 0), seed ^ 0x5BD1E995u).xy;
}

func wrap_cell(i32 c, i32 period) -> i32 {
    return ((c % period) + period) % period;
}

func fade(f32x3 t) -> f32x3 {
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

func fade2(f32x2 t) -> f32x2 {
    return t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
}

func gradient3(i32x3 cell, u32 seed) -> f32x3 {
    let h = hash_cell3(cell, seed);
    let z = h.x * 2.0 - 1.0;
    let angle = h.y * 6.28318530718;
    let r = sqrt(max(1.0 - z * z, 0.0));
    return f32x3(r * cos(angle), r * sin(angle), z);
}

func gradient2(i32x2 cell, u32 seed) -> f32x2 {
    let angle = hash_cell2(cell, seed).x * 6.28318530718;
    return f32x2(cos(angle), sin(angle));
}

public func remap(f32 v, f32 lo, f32 hi, f32 new_lo, f32 new_hi) -> f32 {
    return new_lo + (v - lo) * (new_hi - new_lo) / (hi - lo);
}

public func perlin3(f32x3 p, i32 period, u32 seed) -> f32 {
    let x = p * f32(period);
    let base = floor(x);
    let f = x - base;
    let cell = i32x3(base);
    let w = fade(f);

    f32 corners[8];
    [unroll]
    for (i32 i = 0; i < 8; i++) {
        let offset = i32x3(i & 1, (i >> 1) & 1, (i >> 2) & 1);
        let c = cell + offset;
        let wrapped = i32x3(wrap_cell(c.x, period), wrap_cell(c.y, period), wrap_cell(c.z, period));
        corners[i] = dot(gradient3(wrapped, seed), f - f32x3(offset));
    }

    let x0 = lerp(corners[0], corners[1], w.x);
    let x1 = lerp(corners[2], corners[3], w.x);
    let x2 = lerp(corners[4], corners[5], w.x);
    let x3 = lerp(corners[6], corners[7], w.x);
    return lerp(lerp(x0, x1, w.y), lerp(x2, x3, w.y), w.z);
}

public func perlin_fbm3(f32x3 p, i32 frequency, u32 octaves, u32 seed) -> f32 {
    var sum = 0.0;
    var weight = 0.5;
    var weight_sum = 0.0;
    var freq = frequency;
    for (u32 i = 0; i < octaves; i++) {
        sum += perlin3(p, freq, seed ^ (i * 0x68E31DA4u)) * weight;
        weight_sum += weight;
        weight *= weight;
        freq *= 2;
    }

    return saturate((sum / weight_sum) * 0.5 + 0.5);
}

public func worley3(f32x3 p, i32 cell_count, u32 seed) -> f32 {
    let x = p * f32(cell_count);
    let base = floor(x);
    let f = x - base;
    let cell = i32x3(base);

    var min_dist = 1.0e9;
    [unroll]
    for (i32 i = 0; i < 27; i++) {
        let offset = i32x3(i % 3 - 1, (i / 3) % 3 - 1, i / 9 - 1);
        let c = cell + offset;
        let wrapped = i32x3(wrap_cell(c.x, cell_count), wrap_cell(c.y, cell_count), wrap_cell(c.z, cell_count));
        let d = f32x3(offset) + hash_cell3(wrapped, seed) - f;
        min_dist = min(min_dist, dot(d, d));
    }

    return saturate(min_dist);
}

public func perlin2(f32x2 p, i32 period, u32 seed) -> f32 {
    let x = p * f32(period);
    let base = floor(x);
    let f = x - base;
    let cell = i32x2(base);
    let w = fade2(f);

    f32 corners[4];
    [unroll]
    for (i32 i = 0; i < 4; i++) {
        let offset = i32x2(i & 1, (i >> 1) & 1);
        let c = cell + offset;
        let wrapped = i32x2(wrap_cell(c.x, period), wrap_cell(c.y, period));
        corners[i] = dot(gradient2(wrapped, seed), f - f32x2(offset));
    }

    // a unit gradient in 2D peaks at 1/sqrt(2), so scale back to roughly [-1, 1]
    return lerp(lerp(corners[0], corners[1], w.x), lerp(corners[2], corners[3], w.x), w.y) * 1.41421356;
}

public func perlin_fbm2(f32x2 p, i32 frequency, u32 octaves, u32 seed) -> f32 {
    var sum = 0.0;
    var weight = 0.5;
    var weight_sum = 0.0;
    var freq = frequency;
    for (u32 i = 0; i < octaves; i++) {
        sum += perlin2(p, freq, seed ^ (i * 0x68E31DA4u)) * weight;
        weight_sum += weight;
        weight *= weight;
        freq *= 2;
    }

    return saturate((sum / weight_sum) * 0.5 + 0.5);
}

public func worley2(f32x2 p, i32 cell_count, u32 seed) -> f32 {
    let x = p * f32(cell_count);
    let base = floor(x);
    let f = x - base;
    let cell = i32x2(base);

    var min_dist = 1.0e9;
    [unroll]
    for (i32 i = 0; i < 9; i++) {
        let offset = i32x2(i % 3 - 1, i / 3 - 1);
        let c = cell + offset;
        let wrapped = i32x2(wrap_cell(c.x, cell_count), wrap_cell(c.y, cell_count));
        let d = f32x2(offset) + hash_cell2(wrapped, seed) - f;
        min_dist = min(min_dist, dot(d, d));
    }

    return saturate(min_dist);
}

// alligator noise as houdini does it: each cell holds a sphere of random peak density and the result is the gap
// between the strongest and second strongest at the point, which leaves creases where spheres meet
public func alligator3(f32x3 p, i32 cell_count, u32 seed) -> f32 {
    let x = p * f32(cell_count);
    let base = floor(x);
    let f = x - base;
    let cell = i32x3(base);

    var first = 0.0;
    var second = 0.0;
    [unroll]
    for (i32 i = 0; i < 27; i++) {
        let offset = i32x3(i % 3 - 1, (i / 3) % 3 - 1, i / 9 - 1);
        let c = cell + offset;
        let wrapped = i32x3(wrap_cell(c.x, cell_count), wrap_cell(c.y, cell_count), wrap_cell(c.z, cell_count));
        let dist = length(f32x3(offset) + hash_cell3(wrapped, seed) - f);
        let density = hash_cell3(wrapped, seed ^ 0x2C1B3C6Du).x * smoothstep(0.0, 1.0, 1.0 - dist);
        second = select(density > first, first, max(second, density));
        first = max(first, density);
    }

    return first - second;
}

public func alligator_fbm3(f32x3 p, i32 cell_count, u32 octaves, u32 seed) -> f32 {
    var sum = 0.0;
    var weight = 1.0;
    var weight_sum = 0.0;
    var cells = cell_count;
    for (u32 i = 0; i < octaves; i++) {
        sum += alligator3(p, cells, seed ^ (i * 0x68E31DA4u)) * weight;
        weight_sum += weight;
        weight *= 0.5;
        cells *= 2;
    }

    return sum / weight_sum;
}

// curl of three wrapped gradient noise potentials by central differences, in cells of the given period, so it
// tiles like the noise does
public func curl3(f32x3 p, i32 period, u32 seed) -> f32x3 {
    let e = 0.25 / f32(period * 8);
    let dx = f32x3(e, 0.0, 0.0);
    let dy = f32x3(0.0, e, 0.0);
    let dz = f32x3(0.0, 0.0, e);
    let seed_y = seed ^ 0x51ED27Bu;
    let seed_z = seed ^ 0x1B873593u;

    let px_dy = perlin3(p + dy, period, seed) - perlin3(p - dy, period, seed);
    let px_dz = perlin3(p + dz, period, seed) - perlin3(p - dz, period, seed);
    let py_dx = perlin3(p + dx, period, seed_y) - perlin3(p - dx, period, seed_y);
    let py_dz = perlin3(p + dz, period, seed_y) - perlin3(p - dz, period, seed_y);
    let pz_dx = perlin3(p + dx, period, seed_z) - perlin3(p - dx, period, seed_z);
    let pz_dy = perlin3(p + dy, period, seed_z) - perlin3(p - dy, period, seed_z);

    return f32x3(pz_dy - py_dz, px_dz - pz_dx, py_dx - px_dy) / (2.0 * e * f32(period));
}
