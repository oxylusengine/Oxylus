// where a pixel looks when no ray found anything, shared by classify and intersect
// SSSR_CLASSIFY selects the lookup for pixels above the roughness threshold, SSSR_ENV_SKY reads the sky and
// without it they fall back to flat ambient

#if defined(SSSR_ENV_SKY)
[[vk::binding(20, 0)]] Sampler environment_sampler;
#else
[[vk::constant_id(0)]] const u32 scene_flags = 0;
#endif

#if defined(SSSR_CLASSIFY)
    #if defined(SSSR_ENV_SKY)
[[vk::binding(21, 0)]] TextureCube<f32x4> sky_cubemap;
    #endif

func sssr_rough_environment(in SSSRSettings settings, f32x3 N, f32x3 R, f32 perceptual_roughness) -> f32x3 {
    #if defined(SSSR_ENV_SKY)
    return sky_cubemap_specular(sky_cubemap, environment_sampler, N, R, perceptual_roughness, settings.horizon_darkening);
    #else
    let has_sky = (scene_flags & SceneFlags::HasSky) != 0;
    return has_sky ? settings.sky_ambient_color : settings.base_ambient_color;
    #endif
}
#else
    #if defined(SSSR_ENV_SKY)
[[vk::binding(21, 0)]] Texture2D<f32x4> sky_view_lut;
    #endif

// a ray that misses must not leak light into corners, and one that hits a lit pixel must stay undarkened, so
// the occlusion scales the fallback only
func sssr_ray_environment(
    in SSSRSettings settings,
    #if defined(SSSR_ENV_SKY)
    Atmosphere *atmosphere,
    #endif
    f32x3 direction,
    i32x2 texel
) -> f32x3 {
    #if defined(SSSR_ENV_SKY)
    let radiance = get_atmosphere_illuminance_along_ray(
        atmosphere,
        environment_sampler,
        sky_view_lut,
        settings.sun_direction,
        atmosphere.get_eye_pos(camera.position.xyz),
        direction
    );
    #else
    let has_sky = (scene_flags & SceneFlags::HasSky) != 0;
    let radiance = has_sky ? settings.sky_ambient_color : settings.base_ambient_color;
    #endif

    return radiance * specular_occlusion_image.Load(i32x3(texel, 0));
}
#endif
