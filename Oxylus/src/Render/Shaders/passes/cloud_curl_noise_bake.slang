module cloud_curl_noise_bake;

import common;
import gpu;
import cloud_noise;

[[vk::binding(0, 0)]] StorageImage2D<f32x4, ImageFormat::RGBA8> cloud_curl_noise;

static const i32 CURL_SIZE = 128;
static const u32 CURL_SEED_A = 9001u;
static const u32 CURL_SEED_B = 31337u;
// 99th percentile of |curl| over both potentials, so most texels use the whole encoded range
static const f32 CURL_SCALE = 3.9;

func potential(f32x2 uv, u32 seed) -> f32 {
    return perlin_fbm2(uv, 3, 2, seed);
}

// finite differences of the wrapped potential, so the curl tiles like the noise does
func curl(f32x2 uv, u32 seed) -> f32x2 {
    let e = 1.0 / f32(CURL_SIZE);
    let dx = (potential(uv + f32x2(e, 0.0), seed) - potential(uv - f32x2(e, 0.0), seed)) / (2.0 * e);
    let dy = (potential(uv + f32x2(0.0, e), seed) - potential(uv - f32x2(0.0, e), seed)) / (2.0 * e);
    return f32x2(dy, -dx);
}

[[shader("compute")]]
[[numthreads(16, 16, 1)]]
func cs_main(u32x3 thread_id : SV_DispatchThreadID) -> void {
    if (any(thread_id.xy >= u32x2(CURL_SIZE))) {
        return;
    }

    let uv = (f32x2(thread_id.xy) + 0.5) / f32(CURL_SIZE);
    let a = curl(uv, CURL_SEED_A);
    let b = curl(uv, CURL_SEED_B);
    cloud_curl_noise[thread_id.xy] = saturate(0.5 + 0.5 * f32x4(a, b) / CURL_SCALE);
}
