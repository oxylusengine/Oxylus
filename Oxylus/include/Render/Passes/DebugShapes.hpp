#pragma once

#include <gir/types.hpp>
#include <vector>

#include "Render/DebugRenderer.hpp"
#include "Render/Fwd.hpp"

namespace ox {
// what a scene's DebugRenderer collected for one frame
struct DebugShapes {
  std::vector<DebugRenderer::Vertex> vertices = {};
  DebugRenderer::DrawRanges ranges = {};
  // holds the vertices on the GPU, and rests at `gir::Access::MemoryRead`
  gir::Buffer buffer = {};

  // takes the shapes out of `debug_renderer` and queues their upload. There are none to draw when that fails
  auto collect(
    this DebugShapes& self,
    RenderContext& render_context,
    DebugRenderer& debug_renderer,
    const DebugRenderer::View& view
  ) -> void;
};

// draws over the finished colors of `target`. What is behind `depth` is dimmed, or left out if it asked for that
auto draw_debug_shapes(
  gir::Module& module,
  RenderContext& render_context,
  const DebugShapes& shapes,
  gir::ValueId camera,
  gir::ValueId depth,
  gir::ValueId target
) -> void;
} // namespace ox
