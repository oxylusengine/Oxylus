import common;
import gpu;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> result_image;
[[vk::binding(1, 0)]] Image2D<f32x4> wide_image;
[[vk::binding(2, 0)]] Image2D<f32x4> source_image;
[[vk::binding(3, 0)]] Sampler sampler;

struct PushConstants {
    u32x2 extent;
    f32 length;
};

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x2 pixel : SV_DispatchThreadID, uniform PushConstants pc) {
    if (any(pixel >= pc.extent)) {
        return;
    }

    let uv = (f32x2(pixel) + 0.5) / f32x2(pc.extent);
    let texel = f32x2(1.5 / f32(pc.extent.x), 0.0);

    let wide = wide_image.SampleLevel(sampler, uv, 0.0).rgb * 0.5
             + wide_image.SampleLevel(sampler, uv - texel, 0.0).rgb * 0.25
             + wide_image.SampleLevel(sampler, uv + texel, 0.0).rgb * 0.25;
    let source = source_image.SampleLevel(sampler, uv, 0.0).rgb;
    result_image.Store(pixel, f32x4(lerp(source, wide, pc.length), 1.0));
}
