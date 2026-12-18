#include <ankerl/svector.h>
#include <ranges>
#include <span>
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

struct VisbufferBinding {
  vir::ValueID* value = nullptr;
  vir::Access access = vir::Access::Empty;
};

auto RendererInstance::draw_for_visbuffer(
  this RendererInstance& self, vir::Module& module, FrameRecording& recording, MainGeometryContext& context
) -> void {
  ZoneScoped;
  auto& prepared = recording.prepared;
  auto& values = recording.values;
  auto& render_context = *self.renderer.render_context;
  memory::ScopedStack stack;

  const auto is_late = static_cast<bool>(context.cull_flags & GPU::CullFlag::LatePass);
  const auto is_refractor = static_cast<bool>(context.cull_flags & GPU::CullFlag::RefractorList);
  const auto is_blend = !is_refractor && static_cast<bool>(context.cull_flags & GPU::CullFlag::Transparent);
  const auto has_meshes = recording.shape.has_meshes;
  const auto use_mesh_shaders = recording.shape.use_mesh_shaders;
  auto* terrain = context.terrain;

  auto bindings = ankerl::svector<VisbufferBinding, 24>{
    {&context.visbuffer_attachment, vir::Access::ColorRW},
    {&context.depth_attachment, vir::Access::DepthStencilRW},
  };
  auto camera_access = vir::Access::Empty;
  if (has_meshes) {
    const auto scene_access = use_mesh_shaders ? vir::Access::TaskRead | vir::Access::MeshRead
                                               : vir::Access::VertexRead;
    bindings.push_back({&context.draw_geometry_cmd_buffer, vir::Access::IndirectRead});
    bindings.push_back({&values.meshes, scene_access});
    bindings.push_back({&values.mesh_instances, scene_access});
    bindings.push_back({&values.meshlet_instances, scene_access});
    bindings.push_back({&values.transforms_world, scene_access});
    bindings.push_back({&context.overdraw_attachment, vir::Access::FragmentRW});
    if (use_mesh_shaders) {
      bindings.push_back({&values.materials, scene_access | vir::Access::FragmentRead});
      bindings.push_back({&context.hiz_attachment, vir::Access::TaskSampled});
      bindings.push_back({&context.visibility_buffer, vir::Access::TaskRead});
      bindings.push_back({&values.meshlet_instance_visibility_mask, vir::Access::TaskRW});
    } else {
      bindings.push_back({&values.materials, vir::Access::FragmentRead});
      bindings.push_back({&values.reordered_indices, vir::Access::IndexRead});
      camera_access |= vir::Access::VertexUniformRead | vir::Access::FragmentUniformRead;
    }
  }

  if (terrain != nullptr && use_mesh_shaders) {
    static constexpr auto uniform_access = vir::Access::TaskUniformRead | vir::Access::MeshUniformRead;
    bindings.push_back({&terrain->terrain_buffer, uniform_access});
    bindings.push_back({&terrain->patch_minmax_attachment, vir::Access::TaskSampled});
    bindings.push_back({&terrain->patch_visibility_mask_buffer, vir::Access::TaskRW});
    bindings.push_back({&terrain->heightmap_attachment, vir::Access::TaskSampled | vir::Access::MeshSampled});
    if (!has_meshes) {
      bindings.push_back({&context.hiz_attachment, vir::Access::TaskSampled});
    }
    camera_access |= uniform_access;
  } else if (terrain != nullptr) {
    static constexpr auto uniform_access = vir::Access::VertexUniformRead |
                                           vir::Access::TessellationControlUniformRead |
                                           vir::Access::TessellationEvaluationUniformRead;
    bindings.push_back({&terrain->draw_cmd_buffer, vir::Access::IndirectRead});
    bindings.push_back({&terrain->terrain_buffer, uniform_access});
    bindings.push_back({&terrain->visible_patches_buffer, vir::Access::VertexRead});
    bindings.push_back(
      {&terrain->heightmap_attachment, vir::Access::VertexSampled | vir::Access::TessellationEvaluationSampled}
    );
    camera_access |= uniform_access;
  }

  if (camera_access != vir::Access::Empty) {
    bindings.push_back({&values.camera, camera_access});
  }

  auto accesses = ankerl::svector<vir::ResourceAccess, 24>{};
  for (const auto& binding : bindings) {
    accesses.push_back({*binding.value, binding.access});
  }

  auto& pass = //
    module.begin_rendering(std::span<const vir::ResourceAccess>(accesses))
      .with_name(
        stack.format("vis encode {}", is_refractor ? "refractor" : (is_blend ? "blend" : (is_late ? "late" : "early")))
      )
      .set_depth(VISBUFFER_DEPTH)
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer());

  if (use_mesh_shaders && prepared.cull.camera == vir::ValueID::Invalid) {
    prepared.cull.camera = module.declare_bytes_var("cull camera", sizeof(GPU::CullCamera));
  }

  if (has_meshes && use_mesh_shaders) {
    pass.bind_graphics_pipeline(render_context.pipeline("visbuffer_encode_ms"))
      .set_rasterization(VISBUFFER_RASTERIZATION)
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
      .draw_mesh_tasks_indirect(context.draw_geometry_cmd_buffer, 1);
  } else if (has_meshes) {
    pass.bind_graphics_pipeline(render_context.pipeline("visbuffer_encode"))
      .set_rasterization(VISBUFFER_RASTERIZATION)
      .bind_buffer(0, 0, values.camera)
      .bind_buffer(0, 1, values.meshes)
      .bind_buffer(0, 2, values.mesh_instances)
      .bind_buffer(0, 3, values.meshlet_instances)
      .bind_buffer(0, 4, values.transforms_world)
      .bind_buffer(0, 5, values.materials)
      .bind_image(0, 6, context.overdraw_attachment)
      .specialize_constant(0, context.draw_overdraw)
      .bind_index_buffer(values.reordered_indices, VK_INDEX_TYPE_UINT32)
      .draw_indexed_indirect(context.draw_geometry_cmd_buffer, 1);
  }

  // amd on windows drops every tessellated draw but the first in a frame with mesh shaders, so a frame that has mesh
  // shaders never falls back to tessellation here
  if (terrain != nullptr && use_mesh_shaders) {
    if (prepared.terrain.task_groups == vir::ValueID::Invalid) {
      prepared.terrain.task_groups = module.declare_u32_var("terrain task groups", 0);
    }

    pass.bind_graphics_pipeline(render_context.pipeline("terrain_visbuffer_ms"))
      .set_rasterization({.cull_mode = VK_CULL_MODE_BACK_BIT})
      .bind_buffer(0, 0, values.camera)
      .bind_buffer(0, 1, terrain->terrain_buffer)
      .bind_image(0, 2, terrain->patch_minmax_attachment)
      .bind_image(0, 3, context.hiz_attachment)
      .bind_buffer(0, 4, terrain->patch_visibility_mask_buffer)
      .bind_image(0, 5, terrain->heightmap_attachment)
      .bind_sampler(0, 6, render_context.cached_sampler_handle(LinearSamplerClamped))
      .bind_sampler(0, 7, render_context.cached_sampler_handle(MinReductionSamplerClamped))
      .specialize_constant(0, std::to_underlying(context.cull_flags))
      .push_constants_from(prepared.cull.camera)
      .draw_mesh_tasks(prepared.terrain.task_groups, 1, 1);
  } else if (terrain != nullptr) {
    pass.bind_graphics_pipeline(render_context.pipeline("terrain_visbuffer"))
      .set_rasterization({.cull_mode = VK_CULL_MODE_BACK_BIT})
      .set_primitive_topology(VK_PRIMITIVE_TOPOLOGY_PATCH_LIST)
      .set_patch_control_points(4)
      .bind_buffer(0, 0, values.camera)
      .bind_buffer(0, 1, terrain->terrain_buffer)
      .bind_buffer(0, 2, terrain->visible_patches_buffer)
      .bind_image(0, 3, terrain->heightmap_attachment)
      .bind_sampler(0, 4, render_context.cached_sampler_handle(LinearSamplerClamped))
      .draw_indirect(terrain->draw_cmd_buffer, 1);
  }

  const auto results = pass.end_rendering_values();
  for (const auto& [binding, result] : std::views::zip(bindings, results)) {
    *binding.value = result;
  }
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
