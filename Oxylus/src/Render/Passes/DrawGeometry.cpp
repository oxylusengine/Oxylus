#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Core/Enum.hpp"
#include "Memory/Stack.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
static constexpr auto VISBUFFER_RASTERIZATION = vir::RasterizationState{.cull_mode = VK_CULL_MODE_NONE};
static constexpr auto VISBUFFER_DEPTH = vir::DepthState{
  .is_test_enabled = true,
  .is_write_enabled = true,
  .compare_op = VK_COMPARE_OP_GREATER_OR_EQUAL,
};

auto RendererInstance::draw_for_visbuffer_ms(
  this RendererInstance& self, vir::Module& module, FrameRecording& recording, MainGeometryContext& context
) -> void {
  ZoneScoped;
  auto& prepared = recording.prepared;
  auto& values = recording.values;
  memory::ScopedStack stack;

  if (prepared.cull.camera == vir::ValueID::Invalid) {
    prepared.cull.camera = module.declare_bytes_var("cull camera", sizeof(GPU::CullCamera));
  }

  auto& render_context = *self.renderer.render_context;
  const auto is_late = static_cast<bool>(context.cull_flags & GPU::CullFlag::LatePass);
  const auto is_refractor = static_cast<bool>(context.cull_flags & GPU::CullFlag::RefractorList);
  const auto is_blend = !is_refractor && static_cast<bool>(context.cull_flags & GPU::CullFlag::Transparent);
  const auto name = stack.format(
    "vis encode ms {}",
    is_refractor ? "refractor" : (is_blend ? "blend" : (is_late ? "late" : "early"))
  );
  static constexpr auto scene_access = vir::Access::TaskRead | vir::Access::MeshRead;

  std::tie(
    std::ignore,
    context.hiz_attachment,
    values.meshes,
    values.mesh_instances,
    values.meshlet_instances,
    values.transforms_world,
    context.visibility_buffer,
    values.meshlet_instance_visibility_mask,
    values.materials,
    context.visbuffer_attachment,
    context.depth_attachment,
    context.overdraw_attachment
  ) = std::tuple_cat( //
    module
      .begin_rendering(
        {{context.draw_geometry_cmd_buffer, vir::Access::IndirectRead},
         {context.hiz_attachment, vir::Access::TaskSampled},
         {values.meshes, scene_access},
         {values.mesh_instances, scene_access},
         {values.meshlet_instances, scene_access},
         {values.transforms_world, scene_access},
         {context.visibility_buffer, vir::Access::TaskRead},
         {values.meshlet_instance_visibility_mask, vir::Access::TaskRW},
         {values.materials, scene_access | vir::Access::FragmentRead},
         {context.visbuffer_attachment, vir::Access::ColorRW},
         {context.depth_attachment, vir::Access::DepthStencilRW},
         {context.overdraw_attachment, vir::Access::FragmentRW}}
      )
      .with_name(name)
      .bind_graphics_pipeline(render_context.pipeline("visbuffer_encode_ms"))
      .set_rasterization(VISBUFFER_RASTERIZATION)
      .set_depth(VISBUFFER_DEPTH)
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer())
      .bind_image(0, 0, context.hiz_attachment)
      .bind_buffer(0, 1, values.meshes)
      .bind_buffer(0, 2, values.mesh_instances)
      .bind_buffer(0, 3, values.meshlet_instances)
      .bind_buffer(0, 4, values.transforms_world)
      .bind_buffer(0, 5, context.visibility_buffer)
      .bind_buffer(0, 6, values.meshlet_instance_visibility_mask)
      .bind_buffer(0, 7, values.materials)
      .bind_image(0, 8, context.overdraw_attachment)
      .bind_sampler(0, 9, render_context.cached_sampler_handle(MinReductionSamplerClamped))
      .specialize_constant(0, std::to_underlying(context.cull_flags))
      .specialize_constant(1, context.draw_overdraw)
      .push_constants_from(prepared.cull.camera)
      .draw_mesh_tasks_indirect(context.draw_geometry_cmd_buffer, 1)
      .end_rendering()
  );
}

auto RendererInstance::draw_for_visbuffer(
  this RendererInstance& self, vir::Module& module, FrameRecording& recording, MainGeometryContext& context
) -> void {
  ZoneScoped;
  auto& prepared = recording.prepared;
  auto& values = recording.values;

  if (recording.shape.use_mesh_shaders) {
    self.draw_for_visbuffer_ms(module, recording, context);
    return;
  }

  auto& render_context = *self.renderer.render_context;
  const auto is_refractor = static_cast<bool>(context.cull_flags & GPU::CullFlag::RefractorList);
  const auto is_blend = !is_refractor && static_cast<bool>(context.cull_flags & GPU::CullFlag::Transparent);
  std::tie(
    std::ignore,
    values.reordered_indices,
    values.camera,
    values.meshes,
    values.mesh_instances,
    values.meshlet_instances,
    values.transforms_world,
    values.materials,
    context.visbuffer_attachment,
    context.depth_attachment,
    context.overdraw_attachment
  ) = std::tuple_cat( //
    module
      .begin_rendering(
        {{context.draw_geometry_cmd_buffer, vir::Access::IndirectRead},
         {values.reordered_indices, vir::Access::IndexRead},
         {values.camera, vir::Access::VertexUniformRead | vir::Access::FragmentUniformRead},
         {values.meshes, vir::Access::VertexRead},
         {values.mesh_instances, vir::Access::VertexRead},
         {values.meshlet_instances, vir::Access::VertexRead},
         {values.transforms_world, vir::Access::VertexRead},
         {values.materials, vir::Access::FragmentRead},
         {context.visbuffer_attachment, vir::Access::ColorRW},
         {context.depth_attachment, vir::Access::DepthStencilRW},
         {context.overdraw_attachment, vir::Access::FragmentRW}}
      )
      .with_name(is_refractor ? "vis encode refractor" : (is_blend ? "vis encode blend" : "vis encode"))
      .bind_graphics_pipeline(render_context.pipeline("visbuffer_encode"))
      .set_rasterization(VISBUFFER_RASTERIZATION)
      .set_depth(VISBUFFER_DEPTH)
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer())
      .bind_buffer(0, 0, values.camera)
      .bind_buffer(0, 1, values.meshes)
      .bind_buffer(0, 2, values.mesh_instances)
      .bind_buffer(0, 3, values.meshlet_instances)
      .bind_buffer(0, 4, values.transforms_world)
      .bind_buffer(0, 5, values.materials)
      .bind_image(0, 6, context.overdraw_attachment)
      .specialize_constant(0, context.draw_overdraw)
      .bind_index_buffer(values.reordered_indices, VK_INDEX_TYPE_UINT32)
      .draw_indexed_indirect(context.draw_geometry_cmd_buffer, 1)
      .end_rendering()
  );
}

auto RendererInstance::draw_transparent_visbuffer(
  this RendererInstance& self,
  vir::Module& module,
  FrameRecording& recording,
  CullGeometryContext& cull_context,
  MainGeometryContext& main_context,
  bool is_refractor_list
) -> std::pair<vir::ValueID, vir::ValueID> {
  ZoneScoped;
  auto& values = recording.values;
  auto& render_context = *self.renderer.render_context;
  const auto render_extent = vir::Extent3D{recording.shape.render_size.x, recording.shape.render_size.y, 1};

  cull_context.hiz_attachment = main_context.hiz_attachment;
  cull_context.visibility_buffer = main_context.visibility_buffer;
  const auto draw_cmd_buffer = cull_transparent(module, render_context, recording, cull_context, is_refractor_list);

  auto depth = module.transient_image(
    {.extent = render_extent,
     .format = vir::Format::D32Sfloat,
     .name = is_refractor_list ? "refractor depth" : "blend depth"}
  );
  depth = module.copy_image(main_context.depth_attachment, depth);
  auto visbuffer = module.transient_image(
    {.extent = render_extent,
     .format = vir::Format::R32Uint,
     .name = is_refractor_list ? "refractor visbuffer" : "blend visbuffer"}
  );
  visbuffer = module.clear(visbuffer, vir::ClearValue::rgba_u32(~0_u32, ~0_u32, ~0_u32, ~0_u32));

  auto refractor_context = MainGeometryContext{
    .draw_overdraw = false,
    .cull_flags = GPU::CullFlag::Transparent | GPU::CullFlag::TestFrustum |
                  (is_refractor_list ? GPU::CullFlag::RefractorList : GPU::CullFlag::None),
    .depth_attachment = depth,
    .hiz_attachment = cull_context.hiz_attachment,
    .visbuffer_attachment = visbuffer,
    .overdraw_attachment = main_context.overdraw_attachment,
    .draw_geometry_cmd_buffer = draw_cmd_buffer,
    .visibility_buffer = cull_context.visibility_buffer,
  };

  // the encoders read their meshlets from the opaque list's slot
  std::swap(values.meshlet_instances, cull_context.transparent_meshlet_instances);
  self.draw_for_visbuffer(module, recording, refractor_context);
  std::swap(values.meshlet_instances, cull_context.transparent_meshlet_instances);
  values.transparent_meshlet_instances = cull_context.transparent_meshlet_instances;

  main_context.hiz_attachment = refractor_context.hiz_attachment;
  main_context.overdraw_attachment = refractor_context.overdraw_attachment;
  main_context.visibility_buffer = refractor_context.visibility_buffer;
  cull_context.hiz_attachment = refractor_context.hiz_attachment;
  cull_context.visibility_buffer = refractor_context.visibility_buffer;

  return {refractor_context.visbuffer_attachment, refractor_context.depth_attachment};
}

auto RendererInstance::decode_visbuffer(
  this RendererInstance& self, vir::Module& module, FrameRecording& recording, MainGeometryContext& context
) -> void {
  ZoneScoped;
  auto& values = recording.values;

  auto& render_context = *self.renderer.render_context;
  std::tie(
    values.camera,
    values.meshlet_instances,
    values.mesh_instances,
    values.meshes,
    values.transforms_world,
    values.transforms_previous,
    values.materials,
    values.decals,
    values.decal_tiles,
    context.visbuffer_attachment,
    context.albedo_attachment,
    context.normal_attachment,
    context.emissive_attachment,
    context.metallic_roughness_occlusion_attachment,
    context.velocity_attachment
  ) = std::tuple_cat( //
    module
      .begin_rendering(
        {{values.camera, vir::Access::FragmentUniformRead},
         {values.meshlet_instances, vir::Access::FragmentRead},
         {values.mesh_instances, vir::Access::FragmentRead},
         {values.meshes, vir::Access::FragmentRead},
         {values.transforms_world, vir::Access::FragmentRead},
         {values.transforms_previous, vir::Access::FragmentRead},
         {values.materials, vir::Access::FragmentRead},
         {values.decals, vir::Access::FragmentRead},
         {values.decal_tiles, vir::Access::FragmentRead},
         {context.visbuffer_attachment, vir::Access::FragmentSampled},
         {context.albedo_attachment, vir::Access::ColorRW},
         {context.normal_attachment, vir::Access::ColorRW},
         {context.emissive_attachment, vir::Access::ColorRW},
         {context.metallic_roughness_occlusion_attachment, vir::Access::ColorRW},
         {context.velocity_attachment, vir::Access::ColorRW}}
      )
      .with_name("vis decode")
      .bind_graphics_pipeline(render_context.pipeline("visbuffer_decode"))
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer())
      .bind_buffer(0, 0, values.camera)
      .bind_buffer(0, 1, values.meshlet_instances)
      .bind_buffer(0, 2, values.mesh_instances)
      .bind_buffer(0, 3, values.meshes)
      .bind_buffer(0, 4, values.transforms_world)
      .bind_buffer(0, 5, values.transforms_previous)
      .bind_buffer(0, 6, values.materials)
      .bind_image(0, 7, context.visbuffer_attachment)
      .push_constant_address(0, values.decals)
      .push_constant_address(8, values.decal_tiles)
      .push_constants_from_at(16, recording.prepared.decal_count)
      .draw_range(3, 1, 0, 1)
      .end_rendering()
  );
}
} // namespace ox
