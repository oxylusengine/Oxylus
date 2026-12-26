#pragma once

#include <gir/types.hpp>
#include <span>

#include "Render/Fwd.hpp"

namespace ox {
struct RenderedView;

// lines on the ground up to `distance` from the origin, wherever nothing is in front of them
auto draw_grid(
  gir::Module& module, const RenderContext& render_context, const RenderedView& view, f32 distance, gir::ValueId target
) -> void;

// a line around whatever shows one of `transform_indices` in `entity_ids`, which is from
// `RendererInstance::draw_entity_ids`
auto draw_highlight(
  gir::Module& module,
  const RenderContext& render_context,
  gir::ValueId entity_ids,
  std::span<const u32> transform_indices,
  gir::ValueId target
) -> void;
} // namespace ox
