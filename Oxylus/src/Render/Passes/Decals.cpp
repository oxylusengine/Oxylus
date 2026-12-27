#include "Render/Passes/Decals.hpp"

#include <gir/gir.hpp>

#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"

namespace ox {
static_assert(GPU::DECAL_TILE_SIZE * GPU::DECAL_TILE_SIZE == GPU::MAX_DECALS);

auto cull_decals(
  gir::Module& module,
  const RenderContext& render_context,
  std::span<const GPU::Decal> decals,
  gir::ValueId camera_buffer,
  gir::ValueId depth
) -> DecalValues {
  ZoneScoped;

  const auto extent = module.image_info(depth).extent;
  const auto tile_count_x = (extent.width + GPU::DECAL_TILE_SIZE - 1) / GPU::DECAL_TILE_SIZE;
  const auto tile_count_y = (extent.height + GPU::DECAL_TILE_SIZE - 1) / GPU::DECAL_TILE_SIZE;
  const auto tile_count = decals.empty() ? 1_u64 : static_cast<u64>(tile_count_x) * tile_count_y;
  const auto values = DecalValues{
    .decals = uploaded_buffer(module, decals, "decals"),
    .tiles = module.transient_buffer({
      .size = tile_count * GPU::DECAL_TILE_WORDS * sizeof(u32),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "decal tiles",
    }),
    .count = static_cast<u32>(decals.size()),
  };
  if (decals.empty()) {
    return values;
  }

  module //
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {depth, gir::Access::ComputeSampled},
       {values.decals, gir::Access::ComputeRead},
       {values.tiles, gir::Access::ComputeWrite}}
    )
    .with_name("decal cull")
    .bind_compute_pipeline(render_context.pipeline("decal_cull"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, depth)
    .bind_buffer(0, 2, values.tiles)
    .push_constant_address(0, values.decals)
    .push_constants_at(8, values.count)
    .dispatch(tile_count_x, tile_count_y, 1)
    .end_compute();

  return values;
}
} // namespace ox
