import common;
import gpu;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> result_image;
[[vk::binding(1, 0)]] Image2D<f32x4> source_image;
[[vk::binding(2, 0)]] Sampler sampler;

// every level is half as wide and just as tall, so a highlight only ever spreads sideways
[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID, uniform u32x2 extent) {
    if (any(pixel >= extent)) {
        return;
    }

    let uv = (f32x2(pixel) + 0.5) / f32x2(extent);
    let texel = 1.0 / f32(extent.x);

    let near = source_image.SampleLevel(sampler, uv - f32x2(0.5 * texel, 0.0), 0.0).rgb
             + source_image.SampleLevel(sampler, uv + f32x2(0.5 * texel, 0.0), 0.0).rgb;
    let middle = source_image.SampleLevel(sampler, uv - f32x2(1.5 * texel, 0.0), 0.0).rgb
               + source_image.SampleLevel(sampler, uv + f32x2(1.5 * texel, 0.0), 0.0).rgb;
    let far = source_image.SampleLevel(sampler, uv - f32x2(2.5 * texel, 0.0), 0.0).rgb
            + source_image.SampleLevel(sampler, uv + f32x2(2.5 * texel, 0.0), 0.0).rgb;

    result_image.Store(pixel, f32x4((near * 3.0 + middle * 2.0 + far) / 12.0, 1.0));
}
