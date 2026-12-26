#pragma once

#include <gir/types.hpp>
#include <span>

#include "Render/Fwd.hpp"

namespace ox {
struct VisBuffer;

// an R32Uint image of the transform that the nearest of `surfaces` has at every pixel, as an index into the transforms
// of the scene. ~0 where there is none. `terrain_transform_index` is that of the terrain in them
auto resolve_entity_ids(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const VisBuffer> surfaces,
  u32 terrain_transform_index,
  const gir::Extent3D& extent
) -> gir::ValueId;
} // namespace ox
