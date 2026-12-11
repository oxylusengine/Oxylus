import common;
import gpu;
import scene;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> result_image;
[[vk::binding(1, 0)]] Image2D<f32x4> bright_image;
[[vk::binding(2, 0)]] Image2D<f32x4> streak_image;
[[vk::binding(3, 0)]] Sampler sampler;

[[vk::push_constant]] LensFlareSettings C;

struct Reflection {
    // how much smaller than the screen the image is, mirrored through the middle below 0
    f32 scale;
    f32 lod;
    f32x3 tint;
};

static const Reflection REFLECTIONS[] = {
    { -4.2, 2.5, f32x3(0.45, 0.60, 1.00) },
    { -2.4, 2.5, f32x3(0.50, 1.00, 0.75) },
    { -1.5, 3.0, f32x3(1.00, 0.70, 0.40) },
    { -0.8, 3.0, f32x3(0.85, 0.45, 0.70) },
    { 1.9, 3.0, f32x3(0.45, 0.85, 1.00) },
    { 3.4, 2.5, f32x3(1.00, 0.85, 0.50) },
};

func sample_dispersed(f32x2 uv, f32x2 offset, f32 lod) -> f32x3 {
    return f32x3(
        bright_image.SampleLevel(sampler, uv - offset, lod).r,
        bright_image.SampleLevel(sampler, uv, lod).g,
        bright_image.SampleLevel(sampler, uv + offset, lod).b);
}

// fades to nothing before the edge of the frame, which would otherwise show up as a hard line
func edge_falloff(f32x2 uv) -> f32 {
    let edge = saturate(1.0 - abs(uv * 2.0 - 1.0));
    return smoothstep(0.0, 0.35, edge.x) * smoothstep(0.0, 0.35, edge.y);
}

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID) {
    if (any(pixel >= C.extent)) {
        return;
    }

    let uv = (f32x2(pixel) + 0.5) / f32x2(C.extent);
    let aspect = f32(C.extent.x) / f32(C.extent.y);
    let from_center = uv - 0.5;
    let distance = length(from_center * f32x2(aspect, 1.0)) * 2.0;
    let direction = com::safe_normalize(from_center * f32x2(aspect, 1.0), f32x2(0.0)) / f32x2(aspect, 1.0);

    var color = f32x3(0.0);
    if (C.reflection_intensity > 0.0) {
        for (u32 i = 0; i < REFLECTIONS.getCount(); i++) {
            let reflection = REFLECTIONS[i];
            let source = from_center * reflection.scale + 0.5;
            let spread = direction * (0.005 * C.dispersion * abs(reflection.scale));
            color += sample_dispersed(source, spread, reflection.lod) * reflection.tint
                   * (edge_falloff(source) * C.reflection_intensity);
        }
    }

    // the barrel's ring, each point of it pulled from the far side of the middle
    if (C.halo_intensity > 0.0) {
        let source = uv - direction * (C.halo_radius * 0.5);
        let spread = direction * (0.022 * C.dispersion);
        let ring = 1.0 - saturate(abs(distance - C.halo_radius) / 0.45);
        color += sample_dispersed(source, spread, 2.0) * (ring * ring * edge_falloff(source) * C.halo_intensity);
    }

    // the pyramid spreads a highlight over the whole width
    constexpr f32 STREAK_GAIN = 3.0;
    color += streak_image.SampleLevel(sampler, uv, 0.0).rgb * C.streak_color * STREAK_GAIN;

    result_image.Store(pixel, f32x4(color, 1.0));
}
