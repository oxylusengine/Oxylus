import common;
import gpu;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::R11F_G11F_B10F> halo_image;
[[vk::binding(1, 0)]] Image2D<f32x4> bright_image;
[[vk::binding(2, 0)]] SamplerState border_sampler;

static const f32 EDGE_FADE = 0.1;
static const f32 HALF_DIAGONAL = 1.41421356;

// the ring from john chapman's pseudo lens flare as froyok's ue4 flare builds it, with the fisheye of
// https://www.shadertoy.com/view/tstBDl. p is the uv centred to [-1, 1], and the warp runs on p over the half
// diagonal so tan never wraps in the corners
func fisheye(f32x2 p, f32 k) -> f32x2 {
    let radius = length(p) / HALF_DIAGONAL;
    let warped = k * tan(radius * atan(1.0 / k));
    return p * (warped / max(radius, 1e-6));
}

func edge_fade(f32x2 uv) -> f32 {
    let fade = smoothstep(f32x2(0.0), f32x2(EDGE_FADE), uv) * smoothstep(f32x2(0.0), f32x2(EDGE_FADE), 1.0 - uv);
    return fade.x * fade.y;
}

func sample_channel(f32x2 p, u32 channel) -> f32 {
    let uv = p * 0.5 + 0.5;
    return bright_image.SampleLevel(border_sampler, uv, 0.0)[channel] * edge_fade(uv);
}

[[shader("compute")]]
[[numthreads(8, 8, 1)]]
func cs_main(
    u32x2 thread_id : SV_DispatchThreadID,
    uniform u32x2 extent,
    uniform f32 intensity,
    uniform f32 width,
    uniform f32 mask,
    uniform f32 compression,
    uniform f32 chroma_shift
) -> void {
    if (any(thread_id >= extent)) {
        return;
    }

    let uv = (f32x2(thread_id) + 0.5) / f32x2(extent);
    let p = uv * 2.0 - 1.0;
    let distance = length(p);

    let to_center = -p / max(distance, 1e-6) * (2.0 * width);
    let warped = fisheye(p, compression);
    let red = sample_channel(warped * (1.0 + chroma_shift) + to_center, 0);
    let green = sample_channel(warped + to_center, 1);
    let blue = sample_channel(warped * (1.0 - chroma_shift) + to_center, 2);

    let ring_mask = smoothstep(mask, 1.0, saturate(distance));
    halo_image.Store(thread_id, f32x4(f32x3(red, green, blue) * ring_mask * intensity, 1.0));
}
