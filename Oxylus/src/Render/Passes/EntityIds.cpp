#include "Render/Passes/EntityIds.hpp"

#include <gir/gir.hpp>

#include "Render/Passes/CullGeometry.hpp"
#include "Render/RenderContext.hpp"

namespace ox {
auto resolve_entity_ids(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const VisBuffer> surfaces,
  u32 terrain_transform_index,
  const gir::Extent3D& extent
) -> gir::ValueId {
  ZoneScoped;

  const auto ids = module.transient_image({
    .extent = extent,
    .format = gir::Format::R32Uint,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc |
             gir::ImageUsage::TransferDst,
    .name = "entity ids",
  });
  // of the surface that is in `ids` so far
  const auto depth = module.transient_image({
    .extent = extent,
    .format = gir::Format::D32Float,
    .usage = gir::ImageUsage::DepthStencilAttachment | gir::ImageUsage::TransferDst,
    .name = "entity depth",
  });
  module.clear(ids, gir::ClearValue::color_u32({~0_u32, ~0_u32, ~0_u32, ~0_u32}))
    .clear(depth, gir::ClearValue::depth_stencil(0.0f));

  for (const auto& surface : surfaces) {
    module //
      .begin_rendering(
        {{ids, gir::Access::ColorRW},
         {depth, gir::Access::DepthStencilRW},
         {surface.ids, gir::Access::FragmentSampled},
         {surface.depth, gir::Access::FragmentSampled},
         {surface.meshlet_instances, gir::Access::FragmentRead},
         {surface.mesh_instances, gir::Access::FragmentRead}}
      )
      .with_name("resolve entity ids")
      .bind_graphics_pipeline(render_context.pipeline("entity_ids"))
      .set_depth(gir::DepthState::testing(gir::CompareOp::GreaterOrEqual))
      .set_viewport(0, gir::Rect2DSpec::framebuffer())
      .set_scissor(0, gir::Rect2DSpec::framebuffer())
      .bind_image(0, 0, surface.ids)
      .bind_image(0, 1, surface.depth)
      .bind_buffer(0, 2, surface.meshlet_instances)
      .bind_buffer(0, 3, surface.mesh_instances)
      .push_constants(terrain_transform_index)
      .draw(3, 1)
      .end_rendering();
  }

  return ids;
}
} // namespace ox
