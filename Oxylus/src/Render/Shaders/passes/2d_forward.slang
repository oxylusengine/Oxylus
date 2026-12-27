import common;

import scene;
import reactive;

struct PushConstants {
  Material* materials;
  Camera* camera_buffer;
  TransformWorld* transforms;
  SpriteGPUData* sprites;
};
[[vk::push_constant]] PushConstants C;

struct VOutput {
  f32x4 position : SV_Position;
  f32x2 uv;
  u32 material_index;
  u32 transform_id;
};

// six vertices for every sprite
[[shader("vertex")]]
VOutput vs_main(u32 vertex_id : SV_VertexID) {
  const SpriteGPUData input = C.sprites[vertex_id / 6];

  const u32 flags = com::unpack_u32_low(input.flags16_distance16);
  const u32 material_index = com::unpack_u32_low(input.material_id16_ypos16);
  const Material material = C.materials[material_index];
  const mat4 transform = C.transforms[input.transform_id].world;

  const u32 vertex_index = vertex_id % 6;
  const f32x2 positions[6] =
    {f32x2(-0.5, -0.5), f32x2(0.5, -0.5), f32x2(0.5, 0.5), f32x2(0.5, 0.5), f32x2(-0.5, 0.5), f32x2(-0.5, -0.5)};
  const f32x2 uvs[6] = {f32x2(0.0, 1.0), f32x2(1.0, 1.0), f32x2(1.0, 0.0), f32x2(1.0, 0.0), f32x2(0.0, 0.0), f32x2(0.0, 1.0)};

  // the animation frame picks a rect of the texture first, then the material tiles and offsets that
  const f32x2 frame_uv_size = f32x2(f16tof32(input.frame_uv_size16x2), f16tof32(input.frame_uv_size16x2 >> 16));
  const f32x2 frame_uv_offset = f32x2(f16tof32(input.frame_uv_offset16x2), f16tof32(input.frame_uv_offset16x2 >> 16));
  const f32x2 frame_uv = uvs[vertex_index] * frame_uv_size + frame_uv_offset;

  const f32 flip = (flags & RENDER_FLAGS_2D_FLIP_X) != 0 ? -1.0 : 1.0;
  const f32x4 local_position = f32x4(positions[vertex_index] * f32x2(flip, 1.0), 0.0, 1.0);
  const f32x4 world_position = mul(transform, local_position);

  VOutput output;
  output.position = C.camera_buffer.jitter_clip(
    mul(C.camera_buffer.projection_view, f32x4(world_position.xyz, 1.0))
  );
  output.uv = frame_uv * material.get_uv_size() + material.get_uv_offset();
  output.material_index = material_index;
  output.transform_id = input.transform_id;

  return output;
}

f32x4 sample_color(VOutput input) {
  const Material material = C.materials[input.material_index];

  UVGradient grad;
  grad.uv = input.uv;
  grad.ddx = ddx(input.uv);
  grad.ddy = ddy(input.uv);
  grad.apply_mip_bias(C.camera_buffer.texture_mip_bias);

  const f32x4 color = material.sample_albedo_color(grad);
  if (color.w <= material.get_alpha_cutoff()) {
    discard;
  }

  return color;
}

struct FragmentOutput {
  f32x4 color : SV_Target0;
  f32 reactive : SV_Target1;
};

[[shader("fragment")]]
FragmentOutput fs_main(VOutput input) {
  FragmentOutput output;
  output.color = sample_color(input);
  output.reactive = to_reactive(output.color.a);

  return output;
}

// which transform it is instead of what it looks like
[[shader("fragment")]]
u32 fs_entity_ids(VOutput input) : SV_Target0 {
  sample_color(input);

  return input.transform_id;
}

