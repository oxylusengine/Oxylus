import common;
import gpu;

#include <passes/lens_starburst.slang>

[[vk::binding(0, 0)]] StorageImage2D<f32, ImageFormat::R32F> result_image;

struct PushConstants {
    u32 blade_count;
    f32 roundness;
};
[[vk::push_constant]] PushConstants C;

static const u32 POINTS_PER_BLADE = 8;

func outline(u32 point, u32 blade_count, f32 roundness) -> f32x2 {
    let sector = TAU / f32(blade_count);
    let angle = sector * (f32(point) / f32(POINTS_PER_BLADE) - 0.5);
    let nearest = angle - sector * floor(angle / sector + 0.5);
    return f32x2(cos(angle), sin(angle)) / lerp(cos(nearest) / cos(sector * 0.5), 1.0, roundness);
}

func sinc(f32 x) -> f32 { return abs(x) < 1e-3 ? 1.0 : sin(x) / x; }

// far field diffraction of the aperture at one wavelength. the fourier transform of a polygon is a sum over its edges
[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID) {
    u32 width;
    u32 height;
    result_image.GetDimensions(width, height);
    if (any(pixel >= u32x2(width, height))) {
        return;
    }

    let is_round = C.blade_count < 3;
    let blade_count = is_round ? 16u : C.blade_count;
    let roundness = is_round ? 1.0 : C.roundness;

    // an even size never samples the exact middle, where the sum is 0 over 0
    let position = (f32x2(pixel) + 0.5) / f32x2(width, height) * 2.0 - 1.0;
    let k = position * (PI * STARBURST_RINGS * STARBURST_APERTURE_SPAN);

    var sum = f32x2(0.0);
    var area = 0.0;
    let point_count = blade_count * POINTS_PER_BLADE;
    for (u32 i = 0; i < point_count; i++) {
        let from = outline(i, blade_count, roundness);
        let to = outline(i + 1, blade_count, roundness);
        let edge = to - from;
        let phase = dot(k, from + to) * 0.5;
        sum += f32x2(cos(phase), sin(phase)) * ((k.x * edge.y - k.y * edge.x) * sinc(dot(k, edge) * 0.5));
        area += 0.5 * (from.x * to.y - from.y * to.x);
    }

    let amplitude = sum / (dot(k, k) * area);
    var intensity = dot(amplitude, amplitude);
    // the core is the image of the light itself, which the frame already has
    constexpr f32 CORE = 0.03;
    intensity /= 1.0 + intensity / CORE;
    result_image.Store(pixel, intensity * area * 0.25);
}
