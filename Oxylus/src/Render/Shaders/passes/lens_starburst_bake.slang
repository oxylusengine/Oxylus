import common;
import gpu;

#include <passes/lens_starburst.slang>

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA16F> result_image;
[[vk::binding(1, 0)]] Image2D<f32> aperture_image;
[[vk::binding(2, 0)]] Sampler sampler;

func lobe(f32 wavelength, f32 center, f32 low_width, f32 high_width) -> f32 {
    let t = (wavelength - center) / (wavelength < center ? low_width : high_width);
    return exp(-0.5 * t * t);
}

// Wyman, Sloan and Shirley 2013, "Simple Analytic Approximations to the CIE XYZ Color Matching Functions"
func visible_color(f32 wavelength) -> f32x3 {
    let x = 1.056 * lobe(wavelength, 0.5998, 0.0379, 0.0310) + 0.362 * lobe(wavelength, 0.4420, 0.0160, 0.0267)
          - 0.065 * lobe(wavelength, 0.5011, 0.0204, 0.0262);
    let y = 0.821 * lobe(wavelength, 0.5688, 0.0469, 0.0405) + 0.286 * lobe(wavelength, 0.5309, 0.0163, 0.0311);
    let z = 1.217 * lobe(wavelength, 0.4370, 0.0118, 0.0360) + 0.681 * lobe(wavelength, 0.4590, 0.0260, 0.0138);
    let color = f32x3(
        3.2406 * x - 1.5372 * y - 0.4986 * z,
        -0.9689 * x + 1.8758 * y + 0.0415 * z,
        0.0557 * x - 0.2040 * y + 1.0570 * z);
    return max(color, 0.0);
}

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID) {
    u32 width;
    u32 height;
    result_image.GetDimensions(width, height);
    if (any(pixel >= u32x2(width, height))) {
        return;
    }

    // few enough to count show up as dots along the spikes
    constexpr u32 SAMPLES = 160;

    let position = (f32x2(pixel) + 0.5) / f32x2(width, height) * 2.0 - 1.0;
    var color = f32x3(0.0);
    var white = f32x3(0.0);
    for (u32 i = 0; i < SAMPLES; i++) {
        let wavelength = lerp(STARBURST_WAVELENGTHS.x, STARBURST_WAVELENGTHS.y, (f32(i) + 0.5) / f32(SAMPLES));
        let weight = visible_color(wavelength);
        let scale = STARBURST_GREEN / wavelength;
        let uv = position * (scale / STARBURST_APERTURE_SPAN) * 0.5 + 0.5;
        color += weight * (aperture_image.SampleLevel(sampler, uv, 0.0) * scale * scale);
        white += weight;
    }

    let window = saturate(1.0 - dot(position, position));
    color *= STARBURST_RINGS * STARBURST_RINGS * window * window / white;
    result_image.Store(pixel, f32x4(min(color, 60000.0), 1.0));
}
