import common;
import gpu;
import scene;

#include <passes/histogram.slang>

[[vk::constant_id(0)]] const u32 scene_flags = 0;

[[vk::binding(0, 0)]] RWStructuredBuffer<LensFlareSources> result;
[[vk::binding(1, 0)]] StructuredBuffer<LensFlareLight> lights;
[[vk::binding(2, 0)]] ConstantBuffer<HistogramLuminance> histogram_luminance;
[[vk::binding(3, 0)]] Image2D<f32> depth_image;
[[vk::binding(4, 0)]] Image2D<f32x4> frame_image;
[[vk::binding(5, 0)]] Sampler nearest_sampler;
[[vk::binding(6, 0)]] Sampler linear_sampler;

[[vk::push_constant]] LensFlareSettings C;

func disc_sample(u32 index, u32 count, f32 radius) -> f32x2 {
    let angle = f32(index) * 2.39996323;
    return f32x2(cos(angle), sin(angle)) * sqrt((f32(index) + 0.5) / f32(count)) * radius;
}

// how much of a small disc around the light the scene leaves uncovered
func light_visibility(LensFlareLight light, f32 aspect) -> f32 {
    constexpr u32 SAMPLES = 32;
    constexpr f32 RADIUS = 0.014;

    var visible = 0.0;
    for (u32 i = 0; i < SAMPLES; i++) {
        let position = light.position + disc_sample(i, SAMPLES, RADIUS) / f32x2(aspect, 1.0);
        let depth = depth_image.SampleLevel(nearest_sampler, position * 0.5 + 0.5, 0.0);
        visible += depth <= light.depth ? 1.0 : 0.0;
    }

    return visible / f32(SAMPLES);
}

// mean luminance of a ring in the sky, below 0 when none of it can be seen
func sky_ring(f32x2 center, f32 radius, f32 aspect) -> f32 {
    constexpr u32 SAMPLES = 12;

    var total = 0.0;
    var count = 0.0;
    for (u32 i = 0; i < SAMPLES; i++) {
        let angle = TAU * f32(i) / f32(SAMPLES);
        let uv = (center + f32x2(cos(angle) / aspect, sin(angle)) * radius) * 0.5 + 0.5;
        let is_on_screen = all(uv >= 0.0) && all(uv <= 1.0);
        if (is_on_screen && depth_image.SampleLevel(nearest_sampler, uv, 0.0) <= 0.0) {
            total += com::luminance(frame_image.SampleLevel(linear_sampler, uv, 0.0).rgb);
            count += 1.0;
        }
    }

    return count > 0.0 ? total / count : -1.0;
}

// how far the sun's disc still stands out from the sky around it, for what's too thin to show up in the depth
func sun_transmission(LensFlareLight light, f32 aspect, f32 previous) -> f32 {
    // antialiasing and upscaling blur the disc
    constexpr f32 MARGIN = 2.0;

    if (light.sun_contrast <= 0.0) {
        return 1.0;
    }

    let disc = sky_ring(light.position, light.sun_radius * 0.5, aspect);
    let sky = sky_ring(light.position, light.sun_radius * 2.2, aspect);
    if (disc < 0.0 || sky < 0.0) {
        return previous;
    }

    return saturate(MARGIN * (disc / max(sky, 1e-6) - 1.0) / light.sun_contrast);
}

[[shader("compute")]]
[[numthreads(MAX_LENS_FLARE_LIGHTS, 1, 1)]]
func cs_main(u32 index : SV_DispatchThreadID) {
    if (index >= C.light_count) {
        return;
    }

    let light = lights[index];
    let aspect = f32(C.extent.x) / f32(C.extent.y);

    var exposure = C.exposure;
    if ((scene_flags & SceneFlags::HasEyeAdaptation) != 0) {
        exposure = histogram_luminance.exposure;
    }

    var illuminance = light.illuminance * (exposure * light_visibility(light, aspect));
    if (light.sun_radius > 0.0) {
        let previous = C.is_sun_transmission_stale != 0 ? 1.0 : result[0].sun_transmission;
        let transmission = sun_transmission(light, aspect, previous);
        result[0].sun_transmission = transmission;
        illuminance *= transmission;
    }

    // a sensor clips, and an eye adapted to the dark would otherwise turn one lamp into a white screen
    constexpr f32 CLIP = 4.0;
    illuminance /= 1.0 + com::luminance(illuminance) / CLIP;

    LensFlareSource source;
    source.position = light.position * f32x2(aspect, 1.0);
    source.illuminance = illuminance;
    result[0].sources[index] = source;
}
