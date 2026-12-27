#pragma once

#include <gir/types.hpp>
#include <span>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
// the decals of a frame, for the passes that fill the G-buffer. Both buffers are always there to be read, whether or
// not there are any
struct DecalValues {
  // of GPU::Decal, a later one draws over an earlier one
  gir::ValueId decals = gir::ValueId::Invalid;
  // a bit for every decal that may touch a tile, `GPU::DECAL_TILE_WORDS` words per tile
  gir::ValueId tiles = gir::ValueId::Invalid;
  u32 count = 0;
};

// sorts at most `GPU::MAX_DECALS` decals into tiles of the screen, by what `depth` shows in them
auto cull_decals(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const GPU::Decal> decals,
  gir::ValueId camera_buffer,
  gir::ValueId depth
) -> DecalValues;
} // namespace ox
