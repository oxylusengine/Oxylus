import common;
import gpu;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA8> result_image;

func hash(f32x2 p) -> f32x3 {
    var h = frac(f32x3(p.xyx) * f32x3(0.1031, 0.1030, 0.0973));
    h += dot(h, h.yxz + 33.33);
    return frac((h.xxy + h.yzz) * h.zyx);
}

func noise(f32x2 p) -> f32 {
    let cell = floor(p);
    let f = p - cell;
    let w = f * f * (3.0 - 2.0 * f);
    return lerp(
        lerp(hash(cell).x, hash(cell + f32x2(1.0, 0.0)).x, w.x),
        lerp(hash(cell + f32x2(0.0, 1.0)).x, hash(cell + f32x2(1.0, 1.0)).x, w.x),
        w.y);
}

func fbm(f32x2 p) -> f32 {
    var value = 0.0;
    var amplitude = 0.5;
    for (u32 octave = 0; octave < 5; octave++) {
        value += noise(p) * amplitude;
        p = f32x2(p.x * 1.6 - p.y * 1.2, p.x * 1.2 + p.y * 1.6) + 17.3;
        amplitude *= 0.5;
    }

    return value;
}

// out of focus specks: flat discs with a brighter rim, at most one a cell
func specks(f32x2 p, f32 cell_size, f32 density, f32x2 radius, f32 softness, f32 seed) -> f32 {
    let q = p / cell_size;
    let cell = floor(q);
    var brightest = 0.0;
    for (i32 y = -1; y <= 1; y++) {
        for (i32 x = -1; x <= 1; x++) {
            let neighbour = cell + f32x2(f32(x), f32(y));
            let random = hash(neighbour + seed);
            if (random.z > density) {
                continue;
            }

            let shape = hash(neighbour + seed + 51.7);
            let offset = q - (neighbour + random.xy);
            let size = lerp(radius.x, radius.y, shape.x * shape.x);
            // not quite round
            let angle = atan2(offset.y, offset.x);
            let distance = length(offset) / (size * (1.0 + 0.06 * sin(angle * 3.0 + shape.y * 40.0)));
            let disc = 1.0 - smoothstep(1.0 - softness, 1.0, distance);
            let rim = lerp(0.6, 1.0, smoothstep(0.4, 1.0, distance));
            brightest = max(brightest, disc * rim * lerp(0.15, 1.0, shape.z * shape.z));
        }
    }

    return brightest;
}

func hairs(f32x2 p) -> f32 {
    var value = 0.0;
    for (u32 i = 0; i < 22; i++) {
        let random = hash(f32x2(f32(i) * 7.31, 3.7));
        let shape = hash(f32x2(f32(i) * 3.17, 91.2));
        let angle = random.z * TAU;
        let axis = f32x2(cos(angle), sin(angle));
        let offset = p - random.xy * f32x2(16.0 / 9.0, 1.0);
        let along = dot(offset, axis);
        let across = dot(offset, f32x2(-axis.y, axis.x));
        let half_length = lerp(0.015, 0.09, shape.x);
        let bend = (shape.y - 0.5) * 9.0 * along * along;
        let line = 1.0 - smoothstep(0.0, 0.0022, abs(across - bend));
        value = max(value, line * (1.0 - smoothstep(half_length * 0.6, half_length, abs(along))) * (0.15 + 0.45 * shape.z));
    }

    return value;
}

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID) {
    u32 width;
    u32 height;
    result_image.GetDimensions(width, height);
    let extent = u32x2(width, height);
    if (any(pixel >= extent)) {
        return;
    }

    let p = (f32x2(pixel) + 0.5) / f32(height);

    // where someone wiped it
    let warp = f32x2(fbm(p * 2.1), fbm(p * 2.1 + 31.0)) - 0.5;
    let wiped = p + warp * 0.35;
    let stroke = f32x2(dot(wiped, f32x2(0.93, 0.37)) * 1.6, dot(wiped, f32x2(-0.37, 0.93)) * 15.0);
    let patch = smoothstep(0.42, 0.72, fbm(p * 1.7 + 5.0));
    let smudge = (pow(fbm(stroke), 2.0) * 0.75 + fbm(p * 6.0) * 0.14) * patch;

    var value = smudge * 0.55;
    value += specks(p, 0.19, 0.34, f32x2(0.10, 0.34), 0.10, 11.0) * 0.34;
    value += specks(p, 0.11, 0.38, f32x2(0.08, 0.36), 0.16, 23.0) * 0.42;
    value += specks(p, 0.05, 0.30, f32x2(0.08, 0.34), 0.30, 37.0) * 0.55;
    value += specks(p, 0.017, 0.22, f32x2(0.08, 0.30), 0.60, 59.0) * 0.7;
    value += hairs(p) * 0.5;

    // a cloth never reaches the corners
    let from_center = (f32x2(pixel) + 0.5) / f32x2(extent) - 0.5;
    value *= lerp(0.6, 1.25, smoothstep(0.05, 0.6, length(from_center)));
    // noise as fine as one step of the format, so the smudges don't band
    value = saturate(value + (hash(f32x2(pixel)).x - 0.5) / 255.0);
    result_image.Store(pixel, f32x4(value, value, value, 1.0));
}
