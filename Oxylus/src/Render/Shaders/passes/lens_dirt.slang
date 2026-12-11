import common;
import gpu;
import scene;
import lens;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> result_image;
[[vk::binding(1, 0)]] Image2D<f32x4> flare_image;
[[vk::binding(2, 0)]] Image2D<f32x4> bloom_image;
[[vk::binding(3, 0)]] Sampler sampler;

[[vk::push_constant]] LensDirtSettings C;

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

    let uv = (f32x2(pixel) + 0.5) / f32x2(extent);
    let aspect = f32(C.screen_size.x) / f32(C.screen_size.y);

    // fills the screen without stretching
    let mask_index = NonUniformResourceIndex(C.mask_view_index);
    u32 mask_width;
    u32 mask_height;
    global_images[mask_index].GetDimensions(mask_width, mask_height);
    let relative = f32(mask_width) / f32(mask_height) / aspect;
    let mask_uv = (uv - 0.5) * f32x2(min(1.0, 1.0 / relative), min(1.0, relative)) + 0.5;
    let mask = global_images[mask_index].SampleLevel(sampler, mask_uv, 0.0).rgb;

    // the flare forms behind the glass that distorts the frame, the dirt sits in front of it. what lights it is out of
    // focus, so it's a wide mip of the bloom
    let frame_uv = lens_distort(C.distortion, uv, aspect);
    let flare = flare_image.SampleLevel(sampler, frame_uv, 0.0).rgb;
    let glow = bloom_image.SampleLevel(sampler, frame_uv, 4.0).rgb;
    constexpr f32 GLOW_GAIN = 8.0;
    constexpr f32 FLARE_GAIN = 4.0;
    let light = glow * GLOW_GAIN + flare * FLARE_GAIN;
    result_image.Store(pixel, f32x4(flare + light * mask * C.tint, 1.0));
}
