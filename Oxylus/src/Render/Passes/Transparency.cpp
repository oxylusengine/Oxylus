#include "Render/Passes/Transparency.hpp"

#include <gir/gir.hpp>
#include <utility>

#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/RenderContext.hpp"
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

auto accumulate_blended_surfaces(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const LightingValues& lighting,
  const VisibleGeometry& visible,
  gir::ValueId depth
) -> BlendedSurfaces {
  ZoneScoped;

  const auto extent = module.image_info(depth).extent;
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

  const auto& [flags, settings, lights, shadows, sky] = lighting;
  // there are no probes or froxels yet, so something of the right kind stands in for them
  const auto no_probes = scene.materials;
  const auto no_atlas = sky.transmittance;
  const auto no_froxels = sky.aerial_perspective;

  module //
    .begin_rendering(
      {{surfaces.accumulation, gir::Access::ColorRW},
       {surfaces.revealage, gir::Access::ColorRW},
       {depth, gir::Access::DepthStencilRead | gir::Access::FragmentSampled},
       {visible.draw_command, gir::Access::IndirectRead},
       {visible.indices, gir::Access::IndexRead},
       {visible.meshlet_instances, gir::Access::VertexRead},
       {scene.camera, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.mesh_instances, gir::Access::VertexRead},
       {scene.transforms, gir::Access::VertexRead},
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
       {sky.cubemap, gir::Access::FragmentSampled}}
    )
    .with_name("accumulate blended surfaces")
    .bind_graphics_pipeline(render_context.pipeline("transparent_forward"))
    .set_depth(BLEND_DEPTH)
    .set_color_blend(0, ACCUMULATION_BLEND)
    .set_color_blend(1, REVEALAGE_BLEND)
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
    .bind_buffer(0, 10, no_probes)
    .bind_buffer(0, 11, no_probes)
    .bind_image(0, 12, no_atlas)
    .bind_image(0, 13, no_atlas)
    .bind_buffer(0, 14, scene.meshes)
    .bind_buffer(0, 15, scene.mesh_instances)
    .bind_buffer(0, 16, visible.meshlet_instances)
    .bind_buffer(0, 17, scene.transforms)
    .bind_image(0, 23, depth)
    .bind_image(0, 24, no_froxels)
    .specialize_constant(0, std::to_underlying(flags))
    .specialize_constant(1, shadows.has_sun ? 1_u32 : 0_u32)
    .push_constant_address(0, sky.environment)
    .push_constant_address(8, settings)
    .push_constant_address(16, lights.lights)
    .push_constant_address(24, lights.grid)
    .push_constant_address(32, shadows.pointspot_views)
    .push_constant_address(40, shadows.clipmaps)
    // the probe volumes, how many there are and how to sample them
    .push_constants_at(48, PushConstants(0_u32, 0.0f, 0.0f, 0.0f, glm::vec3(0.0f)))
    .bind_index_buffer(visible.indices, gir::IndexType::U32)
    .draw_indexed_indirect(visible.draw_command, 1)
    .end_rendering();

  return surfaces;
}

auto resolve_blended_surfaces(
  gir::Module& module, const RenderContext& render_context, const BlendedSurfaces& surfaces, gir::ValueId color
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{color, gir::Access::ColorRW},
       {surfaces.accumulation, gir::Access::FragmentSampled},
       {surfaces.revealage, gir::Access::FragmentSampled}}
    )
    .with_name("resolve blended surfaces")
    .bind_graphics_pipeline(render_context.pipeline("wboit_resolve"))
    .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, surfaces.accumulation)
    .bind_image(0, 1, surfaces.revealage)
    .draw(3, 1)
    .end_rendering();
}

auto draw_blend_coverage_view(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const BlendedSurfaces& surfaces,
  gir::ValueId visbuffer_ids,
  gir::ValueId target
) -> void {
  ZoneScoped;

  // what is in front of a refractor has a revealage of its own, and there are none yet
  const auto no_front = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R8Unorm,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "no front revealage",
  });
  module.clear(no_front, gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f));

  // the bindings after the second one are for the other views
  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {scene.camera, gir::Access::FragmentUniformRead},
       {surfaces.revealage, gir::Access::FragmentSampled},
       {no_front, gir::Access::FragmentSampled},
       {visbuffer_ids, gir::Access::FragmentSampled},
       {visible.meshlet_instances, gir::Access::FragmentRead}}
    )
    .with_name("blend coverage view")
    .bind_graphics_pipeline(render_context.pipeline("transparency_debug"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_image(0, 1, surfaces.revealage)
    .bind_image(0, 2, no_front)
    .bind_image(0, 3, visbuffer_ids)
    .bind_image(0, 4, no_front)
    .bind_image(0, 5, no_front)
    .bind_buffer(0, 6, visible.meshlet_instances)
    .push_constants(PushConstants(std::to_underlying(GPU::DebugView::TransparencyCoverage)))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
