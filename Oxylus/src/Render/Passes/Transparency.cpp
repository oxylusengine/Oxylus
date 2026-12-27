#include "Render/Passes/Transparency.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <gir/gir.hpp>
#include <utility>

#include "Asset/Texture.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/Passes/Upscale.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// adds up
constexpr static auto ACCUMULATION_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::One,
  .dst_color_factor = gir::BlendFactor::One,
  .src_alpha_factor = gir::BlendFactor::One,
  .dst_alpha_factor = gir::BlendFactor::One,
};
// every surface lets through what its alpha leaves
constexpr static auto REVEALAGE_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::Zero,
  .dst_color_factor = gir::BlendFactor::OneMinusSrcColor,
};
// they are hidden by what is opaque, but not by each other
constexpr static auto BLEND_DEPTH = gir::DepthState{
  .is_test_enabled = true,
  .is_write_enabled = false,
  .compare_op = gir::CompareOp::GreaterOrEqual,
};
// the shader blurs no further than this
constexpr static auto MAX_TRANSMISSION_LEVELS = 8_u32;

static auto create_blended_surfaces(gir::Module& module, const gir::Extent3D& extent) -> BlendedSurfaces {
  const auto surfaces = BlendedSurfaces{
    .accumulation = module.transient_image({
      .extent = extent,
      .format = gir::Format::RGBA16Float,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "blend accumulation",
    }),
    .revealage = module.transient_image({
      .extent = extent,
      .format = gir::Format::R8Unorm,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "blend revealage",
    }),
  };
  module.clear(surfaces.accumulation, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f))
    .clear(surfaces.revealage, gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f));

  return surfaces;
}

auto accumulate_blended_surfaces(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisibleGeometry& visible,
  gir::ValueId depth,
  gir::ValueId refractor_depth
) -> BlendedLayers {
  ZoneScoped;

  const auto extent = module.image_info(depth).extent;
  const auto has_refractors = refractor_depth != gir::ValueId::Invalid;
  auto layers = BlendedLayers{.back = create_blended_surfaces(module, extent)};

  const auto& [flags, settings, lights, shadows, sky, froxels] = lighting;
  auto accesses = ankerl::svector<gir::ResourceAccess, 32>{
    {layers.back.accumulation, gir::Access::ColorRW},
    {layers.back.revealage, gir::Access::ColorRW},
    {depth, gir::Access::DepthStencilRead | gir::Access::FragmentSampled},
    {visible.draw_command, gir::Access::IndirectRead},
    {scene.camera, gir::Access::FragmentUniformRead},
    {scene.materials, gir::Access::FragmentRead},
    {settings, gir::Access::FragmentRead},
    {lights.lights, gir::Access::FragmentRead},
    {lights.grid, gir::Access::FragmentRead},
    {shadows.sun_pages, gir::Access::FragmentSampled},
    {shadows.pointspot_pages, gir::Access::FragmentSampled},
    {shadows.physical_pages, gir::Access::FragmentSampled},
    {shadows.clipmaps, gir::Access::FragmentRead},
    {shadows.pointspot_views, gir::Access::FragmentRead},
    {sky.environment, gir::Access::FragmentRead},
    {sky.transmittance, gir::Access::FragmentSampled},
    {sky.aerial_perspective, gir::Access::FragmentSampled},
    {sky.cubemap, gir::Access::FragmentSampled},
    {froxels, gir::Access::FragmentSampled},
  };
  if (has_refractors) {
    layers.front = create_blended_surfaces(module, extent);
    accesses.push_back({layers.front.accumulation, gir::Access::ColorRW});
    accesses.push_back({layers.front.revealage, gir::Access::ColorRW});
    accesses.push_back({refractor_depth, gir::Access::FragmentSampled});
  }

  auto pipeline = has_refractors ? "transparent_forward_split" : "transparent_forward";
  auto cull_camera = gir::ValueId::Invalid;
  if (visible.tasks) {
    pipeline = has_refractors ? "transparent_forward_split_ms" : "transparent_forward_ms";
    // the lighting leaves no room for it in the push constants
    cull_camera = filled_buffer(module, gir::BufferUsage::Storage, visible.tasks->cull_camera, "blend cull camera");
    accesses.insert(
      accesses.end(),
      {{cull_camera, gir::Access::TaskRead},
       {visible.tasks->counts, gir::Access::TaskRead},
       {visible.tasks->hiz, gir::Access::TaskSampled},
       {visible.meshlet_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.camera, gir::Access::MeshUniformRead},
       {scene.meshes, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.skinned_vertices, gir::Access::MeshRead},
       {scene.mesh_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.transforms, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.materials, gir::Access::TaskRead | gir::Access::MeshRead}}
    );
  } else {
    accesses.insert(
      accesses.end(),
      {{visible.indices, gir::Access::IndexRead},
       {visible.meshlet_instances, gir::Access::VertexRead},
       {scene.camera, gir::Access::VertexUniformRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.skinned_vertices, gir::Access::VertexRead},
       {scene.mesh_instances, gir::Access::VertexRead},
       {scene.transforms, gir::Access::VertexRead}}
    );
  }

  auto pass = //
    module.begin_rendering(accesses)
      .with_name("accumulate blended surfaces")
      .bind_graphics_pipeline(render_context.pipeline(pipeline))
      .set_depth(BLEND_DEPTH)
      .set_color_blend(0, ACCUMULATION_BLEND)
      .set_color_blend(1, REVEALAGE_BLEND)
      .set_viewport(0, gir::Rect2DSpec::framebuffer())
      .set_scissor(0, gir::Rect2DSpec::framebuffer());
  // the other pipeline has neither
  if (has_refractors) {
    pass.set_color_blend(2, ACCUMULATION_BLEND).set_color_blend(3, REVEALAGE_BLEND).bind_image(0, 20, refractor_depth);
  }

  // the address of the cull camera goes in front of the others
  const auto addresses = visible.tasks ? 8_u32 : 0_u32;
  pass.bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
    .bind_sampler(0, 1, render_context.sampler_handle(NearestSamplerClamped))
    .bind_buffer(0, 2, scene.camera)
    .bind_buffer(0, 3, scene.materials)
    .bind_image(0, 4, shadows.sun_pages)
    .bind_image(0, 5, shadows.pointspot_pages)
    .bind_image(0, 6, shadows.physical_pages)
    .bind_image(0, 7, sky.transmittance)
    .bind_image(0, 8, sky.aerial_perspective)
    .bind_image(0, 9, sky.cubemap)
    .bind_buffer(0, 14, scene.meshes)
    .bind_buffer(0, 15, scene.mesh_instances)
    .bind_buffer(0, 16, visible.meshlet_instances)
    .bind_buffer(0, 17, scene.transforms)
    .bind_image(0, 23, depth)
    .bind_image(0, 24, froxels)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, shadows.has_sun ? 1_u32 : 0_u32)
    .push_constant_address(addresses, sky.environment)
    .push_constant_address(addresses + 8, settings)
    .push_constant_address(addresses + 16, lights.lights)
    .push_constant_address(addresses + 24, lights.grid)
    .push_constant_address(addresses + 32, shadows.pointspot_views)
    .push_constant_address(addresses + 40, shadows.clipmaps);
  if (visible.tasks) {
    pass.bind_image(0, 18, visible.tasks->hiz)
      .bind_buffer(0, 19, visible.tasks->counts)
      .bind_sampler(0, 25, render_context.sampler_handle(MinReductionSamplerClamped))
      .specialize_constant(2, std::to_underlying(visible.tasks->flags))
      .push_constant_address(0, cull_camera)
      .draw_mesh_tasks_indirect(visible.draw_command, 1);
  } else {
    pass.bind_index_buffer(visible.indices, gir::IndexType::U32).draw_indexed_indirect(visible.draw_command, 1);
  }
  pass.end_rendering();

  return layers;
}

auto resolve_blended_surfaces(
  gir::Module& module,
  const RenderContext& render_context,
  const BlendedSurfaces& surfaces,
  const SceneColor& scene_color
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{scene_color.color, gir::Access::ColorRW},
       {scene_color.reactive, gir::Access::ColorRW},
       {surfaces.accumulation, gir::Access::FragmentSampled},
       {surfaces.revealage, gir::Access::FragmentSampled}}
    )
    .with_name("resolve blended surfaces")
    .bind_graphics_pipeline(render_context.pipeline("wboit_resolve"))
    .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
    .set_color_blend(1, REACTIVE_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, surfaces.accumulation)
    .bind_image(0, 1, surfaces.revealage)
    .draw(3, 1)
    .end_rendering();
}

// a copy of the lit scene that gets blurrier with every level, because a pass can't sample what it draws into
static auto create_transmission_source(gir::Module& module, RenderContext& render_context, gir::ValueId color)
  -> gir::ValueId {
  ZoneScoped;

  const auto info = module.image_info(color);
  const auto level_count = std::min(Texture::calculate_mip_count(info.extent), MAX_TRANSMISSION_LEVELS);
  const auto levels = module.transient_image({
    .extent = info.extent,
    .format = info.format,
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .mip_levels = level_count,
    .name = "transmission source",
  });
  module.copy_image(color, module.mip(levels, 0));

  for (auto level = 1_u32; level < level_count; level++) {
    const auto source = module.mip(levels, level - 1);
    const auto target = module.mip(levels, level);
    const auto target_extent = module.image_info(target).extent;
    module //
      .begin_compute({{source, gir::Access::ComputeSampled}, {target, gir::Access::ComputeWrite}})
      .with_name("downsample transmission source")
      .bind_compute_pipeline(render_context.pipeline("transmission_downsample"))
      .bind_image(0, 0, target)
      .bind_image(0, 1, source)
      .bind_sampler(0, 2, render_context.sampler_handle(LinearSamplerClamped))
      .push_constants(PushConstants(target_extent.width, target_extent.height))
      .dispatch_invocations_per_pixel(target)
      .end_compute();
  }

  return levels;
}

auto draw_refractors(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisBuffer& refractors,
  gir::ValueId reflections,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void {
  ZoneScoped;

  const auto transmission_source = create_transmission_source(module, render_context, scene_color.color);

  const auto& [flags, settings, lights, shadows, sky, froxels] = lighting;
  if (reflections == gir::ValueId::Invalid) {
    // nothing else has the right format to stand in for them
    reflections = module.transient_image({
      .extent = {1, 1, 1},
      .format = gir::Format::RGBA16Uint,
      .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "no reflections",
    });
    module.clear(reflections, gir::ClearValue::color_u32({0, 0, 0, 0}));
  }

  module //
    .begin_rendering(
      {{scene_color.color, gir::Access::ColorRW},
       {scene_color.reactive, gir::Access::ColorRW},
       {depth, gir::Access::FragmentSampled},
       {refractors.ids, gir::Access::FragmentSampled},
       {refractors.depth, gir::Access::FragmentSampled},
       {refractors.meshlet_instances, gir::Access::FragmentRead},
       {transmission_source, gir::Access::FragmentSampled},
       {reflections, gir::Access::FragmentSampled},
       {scene.camera, gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::FragmentRead},
       {scene.skinned_vertices, gir::Access::FragmentRead},
       {scene.mesh_instances, gir::Access::FragmentRead},
       {scene.transforms, gir::Access::FragmentRead},
       {scene.materials, gir::Access::FragmentRead},
       {settings, gir::Access::FragmentRead},
       {lights.lights, gir::Access::FragmentRead},
       {lights.grid, gir::Access::FragmentRead},
       {shadows.sun_pages, gir::Access::FragmentSampled},
       {shadows.pointspot_pages, gir::Access::FragmentSampled},
       {shadows.physical_pages, gir::Access::FragmentSampled},
       {shadows.clipmaps, gir::Access::FragmentRead},
       {shadows.pointspot_views, gir::Access::FragmentRead},
       {sky.environment, gir::Access::FragmentRead},
       {sky.transmittance, gir::Access::FragmentSampled},
       {sky.aerial_perspective, gir::Access::FragmentSampled},
       {sky.cubemap, gir::Access::FragmentSampled},
       {froxels, gir::Access::FragmentSampled}}
    )
    .with_name("draw refractors")
    .bind_graphics_pipeline(render_context.pipeline("refractor_shade"))
    .set_color_blend(1, REACTIVE_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
    .bind_sampler(0, 1, render_context.sampler_handle(NearestSamplerClamped))
    .bind_buffer(0, 2, scene.camera)
    .bind_buffer(0, 3, scene.materials)
    .bind_image(0, 4, shadows.sun_pages)
    .bind_image(0, 5, shadows.pointspot_pages)
    .bind_image(0, 6, shadows.physical_pages)
    .bind_image(0, 7, sky.transmittance)
    .bind_image(0, 8, sky.aerial_perspective)
    .bind_image(0, 9, sky.cubemap)
    .bind_buffer(0, 14, scene.meshes)
    .bind_buffer(0, 15, scene.mesh_instances)
    .bind_buffer(0, 16, refractors.meshlet_instances)
    .bind_buffer(0, 17, scene.transforms)
    .bind_image(0, 18, refractors.ids)
    .bind_image(0, 20, refractors.depth)
    .bind_image(0, 21, transmission_source)
    .bind_image(0, 22, reflections)
    .bind_image(0, 23, depth)
    .bind_image(0, 24, froxels)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, shadows.has_sun ? 1_u32 : 0_u32)
    .push_constant_address(0, sky.environment)
    .push_constant_address(8, settings)
    .push_constant_address(16, lights.lights)
    .push_constant_address(24, lights.grid)
    .push_constant_address(32, shadows.pointspot_views)
    .push_constant_address(40, shadows.clipmaps)
    .draw(3, 1)
    .end_rendering();
}

auto draw_transparency_view(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const BlendedLayers& blended,
  const option<VisBuffer>& refractors,
  gir::ValueId reactive,
  gir::ValueId target,
  GPU::DebugView view
) -> void {
  ZoneScoped;

  // the shader has bindings for every view at once, these are for the ones that aren't shown
  const auto white = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R8Unorm,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "white",
  });
  const auto no_ids = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R32Uint,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "no refractors",
  });
  module.clear(white, gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f))
    .clear(no_ids, gir::ClearValue::color_u32({~0_u32, ~0_u32, ~0_u32, ~0_u32}));
  const auto or_white = [white](gir::ValueId image) -> gir::ValueId {
    return image != gir::ValueId::Invalid ? image : white;
  };
  const auto back = or_white(blended.back.revealage);
  const auto front = or_white(blended.front.revealage);
  const auto reactive_or_white = or_white(reactive);
  const auto ids = refractors ? refractors->ids : no_ids;
  const auto refractor_depth = refractors ? refractors->depth : white;
  const auto meshlet_instances = refractors ? refractors->meshlet_instances : scene.mesh_instances;

  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {scene.camera, gir::Access::FragmentUniformRead},
       {back, gir::Access::FragmentSampled},
       {front, gir::Access::FragmentSampled},
       {ids, gir::Access::FragmentSampled},
       {refractor_depth, gir::Access::FragmentSampled},
       {reactive_or_white, gir::Access::FragmentSampled},
       {meshlet_instances, gir::Access::FragmentRead}}
    )
    .with_name("transparency view")
    .bind_graphics_pipeline(render_context.pipeline("transparency_debug"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_image(0, 1, back)
    .bind_image(0, 2, front)
    .bind_image(0, 3, ids)
    .bind_image(0, 4, refractor_depth)
    .bind_image(0, 5, reactive_or_white)
    .bind_buffer(0, 6, meshlet_instances)
    .push_constants(PushConstants(std::to_underlying(view)))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
