#include "Render/Passes/DebugShapes.hpp"

#include <gir/gir.hpp>
#include <span>

#include "Render/RenderContext.hpp"
#include "Render/Utils/ArrayUpload.hpp"
#include "Render/Utils/PushConstants.hpp"

namespace ox {
auto DebugShapes::collect(
  this DebugShapes& self, RenderContext& render_context, DebugRenderer& debug_renderer, const DebugRenderer::View& view
) -> void {
  ZoneScoped;

  self.vertices.clear();
  self.ranges = debug_renderer.flush(view, self.vertices);
  const auto vertices = std::span<const DebugRenderer::Vertex>(self.vertices);
  if (!upload_array(render_context, self.buffer, vertices, {}, true, "debug vertices")) {
    self.ranges = {};
  }
}

static auto to_constants(u64 address, const DebugRenderer::VertexRange& range, GPU::DebugShapeFlags flags)
  -> PushConstants<u64, GPU::DebugShapeFlags> {
  return PushConstants(address + range.offset * sizeof(DebugRenderer::Vertex), flags);
}

auto draw_debug_shapes(
  gir::Module& module,
  RenderContext& render_context,
  const DebugShapes& shapes,
  gir::ValueId camera,
  gir::ValueId depth,
  gir::ValueId target
) -> void {
  ZoneScoped;

  using enum GPU::DebugShapeFlags;
  const auto address = render_context.device_address(shapes.buffer);
  // lines go over triangles, and what is never hidden goes over what may be
  const auto& [lines, triangles] = shapes.ranges;
  const auto vertices = module.import_buffer(shapes.buffer, gir::Access::MemoryRead);
  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {depth, gir::Access::FragmentSampled},
       {vertices, gir::Access::VertexRead},
       {camera, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead}}
    )
    .with_name("debug shapes")
    .bind_graphics_pipeline(render_context.pipeline("debug_mesh"))
    .set_color_blend(0, gir::BlendPreset::AlphaBlend)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera)
    .bind_image(0, 1, depth)
    .set_rasterization({.cull_mode = gir::CullMode::Back})
    .push_constants(to_constants(address, triangles[1], Shaded | DepthTested))
    .draw(triangles[1].count, 1)
    .push_constants(to_constants(address, triangles[0], Shaded))
    .draw(triangles[0].count, 1)
    .set_rasterization({.cull_mode = gir::CullMode::None})
    .set_primitive_topology(gir::PrimitiveTopology::LineList)
    .push_constants(to_constants(address, lines[1], DepthTested))
    .draw(lines[1].count, 1)
    .push_constants(to_constants(address, lines[0], None))
    .draw(lines[0].count, 1)
    .end_rendering();
}
} // namespace ox
