module cloud_shadow_bake;

import common;
import gpu;
import scene;
import clouds;
import cloud_shadow;

// reads are filtered a quarter texel wide. wider ones thinned the clouds and lit everything behind them
static const f32 SHADOW_STEP_KM = 0.2;
static const u32 MAX_SUBSAMPLES_PER_SLICE = 4;
// r16f tops out at 65504, an infinity there turns the lookup into nan
static const f32 MAX_OPTICAL_DEPTH = 6.0e4;

public struct CloudShadowBake {
    public Texture2DArray<f32x4> weather_map;
    public Texture3D<f32x4> shape_noise;
    public Texture3D<f32x4> detail_noise;
    public Texture2D<f32x4> curl_noise;
    public Sampler repeat_sampler;
    public f32 planet_radius;

    // every layer at once, without detail
    public func extinction(ConstantBuffer<Clouds> clouds, f32x3 p_rel, f32 filter_radius_km) -> f32 {
        var sum = 0.0;
        for (u32 i = 0; i < clouds.layer_count; i++) {
            let layer = clouds.layers[i];
            let h01 = cloud_height01(p_rel, layer, planet_radius);
            let p_km = p_rel - f32x3(0.0, planet_radius, 0.0);
            let sample = cloud_density(
                weather_map, shape_noise, detail_noise, curl_noise, repeat_sampler, layer, p_km, h01, 0.0, false,
                filter_radius_km);
            sum += sample.density * layer.extinction_per_km;
        }

        return sum;
    }

    public func lateral_radius(CloudShadowFrame frame) -> f32 {
        return 0.25 * max(frame.texel_km.x, frame.texel_km.y);
    }

    // a column from its sunward end, past which tau lies already, back through every slice
    public func bake_column(
        ConstantBuffer<Clouds> clouds,
        CloudShadowFrame frame,
        u32x2 texel,
        f32 tau,
        StorageImage3D<f32, ImageFormat::R16F> volume
    ) -> void {
        var depth = tau;
        volume[u32x3(texel, CLOUD_SHADOW_SLICES - 1)] = min(depth, MAX_OPTICAL_DEPTH);
        let count = clamp(u32(ceil(frame.texel_km.z / SHADOW_STEP_KM)), 1u, MAX_SUBSAMPLES_PER_SLICE);
        let step = frame.texel_km.z / f32(count);
        let filter_radius = max(0.5 * step, lateral_radius(frame));
        for (u32 k = CLOUD_SHADOW_SLICES - 1; k > 0; k--) {
            let lower = cloud_shadow_texel_point(frame, texel, f32(k - 1));
            var segment = 0.0;
            for (u32 s = 0; s < count; s++) {
                segment += extinction(clouds, lower + frame.sun * ((f32(s) + 0.5) * step), filter_radius);
            }

            depth += segment * step;
            volume[u32x3(texel, k - 1)] = min(depth, MAX_OPTICAL_DEPTH);
        }
    }
};
