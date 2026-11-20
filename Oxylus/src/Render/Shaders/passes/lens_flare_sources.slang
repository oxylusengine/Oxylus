import common;
import gpu;
import scene;
import sky;
import pbr;

[[vk::binding(0, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(1, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(2, 0)]] ConstantBuffer<Atmosphere> atmosphere;
[[vk::binding(3, 0)]] ConstantBuffer<LensFlareParams> params;
[[vk::binding(4, 0)]] Texture2D<f32> depth_image;
[[vk::binding(5, 0)]] Texture2D<f32x4> final_image;
[[vk::binding(6, 0)]] Texture2D<f32x4> sky_transmittance_lut;
[[vk::binding(7, 0)]] RWStructuredBuffer<LensFlareSource> sources;

static const u32 GROUP_SIZE = 64;
static const u32 LOCAL_TAP_COUNT = 16;
static const f32 LOCAL_TAP_RADIUS_PX = 4.0;
static const f32 SUN_TAP_RADIUS = 0.8 * 3.14159265 / 180.0;
static const f32 GOLDEN_ANGLE = 2.39996323;
static const f32 DEPTH_BIAS = 1e-3;

groupshared f32x3 reduction[GROUP_SIZE];

func reduce_group(u32 thread_index, f32x3 value) -> f32x3 {
    reduction[thread_index] = value;
    GroupMemoryBarrierWithGroupSync();

    for (u32 stride = GROUP_SIZE / 2; stride > 0; stride >>= 1) {
        if (thread_index < stride) {
            reduction[thread_index] += reduction[thread_index + stride];
        }

        GroupMemoryBarrierWithGroupSync();
    }

    let result = reduction[0];
    GroupMemoryBarrierWithGroupSync();
    return result;
}

func vogel_disk(u32 index, u32 count) -> f32x2 {
    let radius = sqrt((f32(index) + 0.5) / f32(count));
    let angle = f32(index) * GOLDEN_ANGLE;
    return f32x2(cos(angle), sin(angle)) * radius;
}

func load_depth(f32x2 uv) -> f32 {
    u32 width;
    u32 height;
    depth_image.GetDimensions(width, height);
    let texel = min(u32x2(uv * f32x2(width, height)), u32x2(width - 1, height - 1));
    return depth_image.Load(u32x3(texel, 0));
}

func load_final(f32x2 uv) -> f32x3 {
    u32 width;
    u32 height;
    final_image.GetDimensions(width, height);
    let texel = min(u32x2(uv * f32x2(width, height)), u32x2(width - 1, height - 1));
    return final_image.Load(u32x3(texel, 0)).rgb;
}

func sun_transmittance(f32 eye_altitude, f32 sun_cos_theta) -> f32x3 {
    let lut_uv = transmittance_params_to_lut_uv(
        atmosphere.atmos_radius, atmosphere.planet_radius, f32x2(eye_altitude, sun_cos_theta));
    return sky_transmittance_lut.SampleLevel(linear_clamp_sampler, lut_uv, 0.0).rgb;
}

func is_inside_screen(f32x2 uv) -> bool {
    return all(uv >= 0.0) && all(uv <= 1.0);
}

func sun_tap_visibility(u32 tap_index, f32x3 sun_direction, f32 sun_cos_theta) -> f32x3 {
    let helper = select(abs(sun_direction.y) < 0.99, f32x3(0.0, 1.0, 0.0), f32x3(1.0, 0.0, 0.0));
    let tangent = normalize(cross(helper, sun_direction));
    let bitangent = cross(sun_direction, tangent);

    let disk = vogel_disk(tap_index, GROUP_SIZE) * SUN_TAP_RADIUS;
    let offset = tangent * disk.x + bitangent * disk.y;
    let tap_direction = normalize(sun_direction + offset);

    let clip = mul(camera.projection_view, f32x4(tap_direction, 0.0));
    let uv = clip.xy / max(clip.w, 1e-6) * 0.5 + 0.5;
    let is_valid = clip.w > 0.0 && is_inside_screen(uv);
    let safe_uv = saturate(uv);

    let world_position = camera.unproject_uv(safe_uv, 0.0);
    let eye_pos = atmosphere.get_eye_pos(world_position);
    let expected = params.sun_intensity * sun_transmittance(eye_pos.y, sun_cos_theta);
    let ratio = saturate(load_final(safe_uv) / max(expected, f32x3(1e-6)));
    let is_sky = load_depth(safe_uv) == 0.0;
    return ratio * select(is_valid && is_sky, 1.0, 0.0);
}

func local_tap_visibility(u32 tap_index, f32x2 uv, f32 light_depth) -> f32 {
    let tap_uv = uv + vogel_disk(tap_index, LOCAL_TAP_COUNT) * LOCAL_TAP_RADIUS_PX / camera.resolution;
    let safe_uv = saturate(tap_uv);
    let is_visible = light_depth >= load_depth(safe_uv) * (1.0 - DEPTH_BIAS);
    return select(is_inside_screen(tap_uv) && is_visible && tap_index < LOCAL_TAP_COUNT, 1.0, 0.0);
}

[[shader("compute")]]
[[numthreads(64, 1, 1)]]
func cs_main(u32 thread_index : SV_GroupIndex) {
    let camera_position = camera.position.xyz;
    let camera_eye_pos = atmosphere.get_eye_pos(camera_position);

    for (u32 slot = 0; slot < LENS_FLARE_MAX_SOURCES; slot++) {
        let is_sun = slot == 0;
        let local_index = max(slot, 1u) - 1u;
        let light = params.local_lights[min(local_index, LENS_FLARE_MAX_LOCAL_LIGHTS - 1)];
        let is_enabled = select(is_sun, params.has_sun != 0, local_index < params.local_light_count);

        let sun_clip = mul(camera.projection_view, f32x4(params.sun_direction, 0.0));
        let light_clip = mul(camera.projection_view, f32x4(light.position, 1.0));
        let clip = select(is_sun, sun_clip, light_clip);
        let is_active = is_enabled && clip.w > 0.0;
        let ndc = clip.xy / max(clip.w, 1e-6);
        let uv = ndc * 0.5 + 0.5;

        let sun_cos_theta = params.sun_direction.y;
        var tap = f32x3(0.0);
        if (is_active) {
            if (is_sun) {
                tap = sun_tap_visibility(thread_index, params.sun_direction, sun_cos_theta);
            } else {
                tap = f32x3(local_tap_visibility(thread_index, uv, clip.z / clip.w));
            }
        }

        let sum = reduce_group(thread_index, tap);

        if (thread_index == 0) {
            let to_light = light.position - camera_position;
            let light_distance = length(to_light);
            let attenuation = lights_attenuate_point(light_distance, light.range);
            let spot = calculate_spot_light_attenuation(
                to_light / max(light_distance, 1e-6), light.direction, light.inner_cone_angle, light.outer_cone_angle);
            let spot_factor = select(light.kind == LightKind::Spot, spot, 1.0);
            let local_irradiance = light.intensity * attenuation * spot_factor * light.color;
            let sun_irradiance = params.sun_intensity * sun_transmittance(camera_eye_pos.y, sun_cos_theta);

            let tap_count = select(is_sun, f32(GROUP_SIZE), f32(LOCAL_TAP_COUNT));
            let irradiance = select(is_sun, sun_irradiance, local_irradiance) * sum / tap_count;

            LensFlareSource source;
            source.ndc = select(is_active, ndc, f32x2(0.0));
            source.tan_angle = select(is_active, ndc * params.tan_half_fov, f32x2(0.0));
            source.irradiance = select(is_active, irradiance, f32x3(0.0));
            source.is_active = select(is_active, 1u, 0u);
            sources[slot] = source;
        }

        GroupMemoryBarrierWithGroupSync();
    }
}
