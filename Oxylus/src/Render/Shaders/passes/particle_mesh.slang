import common;
import gpu;
import scene;
import particles;
import fog;
import reactive;

#include <defines.slang>

struct PushConstants {
    Material* materials;
    // the ones of all emitters that draw one
    Mesh* meshes;
    u32 mesh_index;
    u32 emitter_index;
};
[[vk::push_constant]] PushConstants C;

[[vk::binding(0, 0)]] StructuredBuffer<ParticleSortKey> sort_keys;
[[vk::binding(1, 0)]] StructuredBuffer<Particle> particles;
[[vk::binding(2, 0)]] StructuredBuffer<ParticleEmitter> emitters;
[[vk::binding(3, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(5, 0)]] Texture3D<f32x4> froxels;
[[vk::binding(6, 0)]] SamplerState froxel_sampler;

struct VOutput {
    f32x4 position : SV_Position;
    f32x2 uv;
    f32x3 normal;
    f32x4 color;
    u32 material_index;
    u32 flags;
};

func particle_basis(in Particle particle) -> f32x3x3 {
    let c = cos(particle.rotation);
    let s = sin(particle.rotation);

    return f32x3x3(
        f32x3(c, 0.0, -s) * particle.size.x,
        f32x3(0.0, 1.0, 0.0) * particle.size.y,
        f32x3(s, 0.0, c) * particle.size.x
    );
}

[[shader("vertex")]]
func vs_main(u32 vertex_index : SV_VertexID, u32 instance_id : SV_InstanceID) -> VOutput {
    VOutput output = (VOutput)0;

    let particle = particles[sort_keys[instance_id].index];
    if (particle.emitter_index != C.emitter_index) {
        return output;
    }

    let emitter = emitters[particle.emitter_index];

    let mesh = C.meshes[C.mesh_index];
    let local_position = mesh.decode_position(vertex_index);
    let local_normal = mesh.decode_normal(vertex_index);

    let basis = particle_basis(particle);
    var world = mul(local_position, basis) + particle.position;
    var normal = normalize(mul(local_normal, basis));

    if (HAS_FLAG(emitter.flags, ParticleEmitterFlags.LocalSpace)) {
        world = mul(emitter.transform, f32x4(world, 1.0)).xyz;
        normal = normalize(mul(emitter.transform, f32x4(normal, 0.0)).xyz);
    }

    let clip = camera.jitter_clip(mul(camera.projection_view, f32x4(world, 1.0)));

    output.position = clip;
    output.uv = mesh.texture_coords == nullptr ? f32x2(0.0) : mesh.decode_texcoord(vertex_index);
    output.normal = normal;
    output.color = particle_unpack_rgba8(particle.color);
    output.material_index = emitter.material_index;
    output.flags = u32(emitter.flags);

    return output;
}

struct FragmentOutput {
    f32x4 color : SV_Target0;
    f32 reactive : SV_Target1;
};

[[shader("fragment")]]
func fs_main(VOutput input) -> FragmentOutput {
    let material = C.materials[input.material_index];

    UVGradient grad;
    grad.uv = input.uv;
    grad.ddx = ddx(input.uv);
    grad.ddy = ddy(input.uv);
    grad.apply_mip_bias(camera.texture_mip_bias);

    var color = material.sample_albedo_color(grad) * input.color;

    let shade = saturate(dot(normalize(input.normal), f32x3(0.0, 1.0, 0.0)) * 0.5 + 0.5);
    color.rgb *= lerp(0.6, 1.0, shade);

    if (color.a <= 0.001) {
        discard;
    }

    FragmentOutput output;
    output.reactive = to_reactive(color.a);

    color.rgb *= color.a;
    // what lies behind is already fogged. An additive particle covers nothing, so it only loses light to the fog
    let screen_uv = input.position.xy / max(camera.resolution, f32x2(1.0));
    let fog = evaluate_fog(camera, camera.unproject_uv(screen_uv, input.position.z), screen_uv, froxels, froxel_sampler);
    color.rgb *= fog.transmittance;
    if (HAS_FLAG(input.flags, ParticleEmitterFlags.Additive)) {
        color.a = 0.0;
    } else {
        color.rgb += fog.inscatter * color.a;
    }

    output.color = color;

    return output;
}
