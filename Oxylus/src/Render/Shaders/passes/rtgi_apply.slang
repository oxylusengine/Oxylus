import common;
import gpu;
import pbr;
import scene;

#include <fullscreen.slang>

[[vk::constant_id(0)]] const u32 scene_flags = 0;

[[vk::binding(0, 0)]] Sampler linear_clamp_sampler;
[[vk::binding(1, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(2, 0)]] Texture2D<f32> depth_image;
[[vk::binding(3, 0)]] Texture2D<f32x4> albedo_image;
[[vk::binding(4, 0)]] Texture2D<f32x4> normal_image;
[[vk::binding(5, 0)]] Texture2D<f32x2> metallic_roughness_image;
[[vk::binding(6, 0)]] Texture2D<f32> gtao_image;
[[vk::binding(7, 0)]] Texture2D<f32x4> rtgi_resolved_diffuse;

[[shader("fragment")]]
func fs_main(VertexOutput input, uniform f32 intensity, uniform f32x3 ambient_color) -> f32x4 {
    let pixel_pos = u32x3(u32x2(input.position.xy), 0);
    let depth = depth_image.Load(pixel_pos);
    if (depth == 0.0) {
        return f32x4(0.0);
    }

    let albedo_occlusion = albedo_image.SampleLevel(linear_clamp_sampler, input.tex_coord, 0);
    let albedo_color = albedo_occlusion.rgb;

    let N = normalize(com::oct_to_vec3(normal_image.Load(pixel_pos).rg));

    let metallic_roughness = metallic_roughness_image.Load(pixel_pos);
    let metallic = clamp(metallic_roughness.r, 0.0, 1.0);
    let roughness = clamp(metallic_roughness.g, 0.045, 1.0);
    let occlusion = albedo_occlusion.a * gtao_image.Load(pixel_pos).r;

    let world_position = camera.unproject_uv(input.tex_coord, depth);
    let to_camera = camera.position.xyz - world_position;
    let V = to_camera / max(length(to_camera), 1e-6);

    let is_sssr = (scene_flags & SceneFlags::HasSSSR) != 0;

    let rtgi = rtgi_resolved_diffuse.Load(pixel_pos);
    let diffuse = select(rtgi.a > 0.0, rtgi.rgb / RTGI_RADIANCE_SCALE * intensity, ambient_color);
    let specular = diffuse;

    let NoV = abs(dot(N, V)) + 1e-5;
    let F0 = lerp(f32x3(0.04), albedo_color, metallic);
    let AB = GGX_directional_albedo(NoV, perceptual_roughness_to_alpha(roughness));
    let kS = F0 * AB.x + AB.y;
    let kD = (1.0 - metallic) * (1.0 - kS);
    let spec_occlusion = specular_occlusion_horizon(NoV, occlusion, roughness);

    let indirect_diffuse = kD * diffuse * albedo_color * occlusion;
    let indirect_specular = select(is_sssr, f32x3(0.0), kS * specular * spec_occlusion);

    return f32x4(indirect_diffuse + indirect_specular, 1.0);
}
