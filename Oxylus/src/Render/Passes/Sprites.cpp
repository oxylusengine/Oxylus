#include "Render/Passes/Sprites.hpp"

#include <algorithm>
#include <gir/gir.hpp>

#include "Render/RenderContext.hpp"
#include "Render/Utils/ArrayUpload.hpp"
#include "Scene/SceneGPU.hpp"

namespace ox {
constexpr static auto VERTICES_PER_SPRITE = 6_u32;

auto Sprites::upload(this Sprites& self, RenderContext& render_context) -> void {
  ZoneScoped;

  std::ranges::sort(self.sprites, GPU::SpriteGreater());
  const auto sprites = std::span<const GPU::SpriteGPUData>(self.sprites);
  if (!upload_array(render_context, self.buffer, sprites, {}, true, "sprites")) {
    self.sprites.clear();
  }
}

auto draw_sprites(
  gir::Module& module,
  const RenderContext& render_context,
  const Sprites& sprites,
  gir::ValueId camera_buffer,
  gir::ValueId transforms,
  gir::ValueId materials,
  gir::ValueId depth,
  gir::ValueId color
) -> void {
  ZoneScoped;

  const auto buffer = module.import_buffer(sprites.buffer, gir::Access::MemoryRead);
  const auto vertex_count = static_cast<u32>(sprites.sprites.size()) * VERTICES_PER_SPRITE;
  module //
    .begin_rendering(
      {{color, gir::Access::ColorRW},
       {depth, gir::Access::DepthStencilRW},
       {buffer, gir::Access::VertexRead},
       {transforms, gir::Access::VertexRead},
       {materials, gir::Access::VertexRead | gir::Access::FragmentRead},
       {camera_buffer, gir::Access::VertexRead | gir::Access::FragmentRead}}
    )
    .with_name("sprites")
    .bind_graphics_pipeline(render_context.pipeline("2d_forward"))
    .set_depth({
      .is_test_enabled = true,
      .is_write_enabled = true,
      .compare_op = gir::CompareOp::GreaterOrEqual,
    })
    .set_color_blend(0, gir::BlendPreset::AlphaBlend)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .push_constant_address(0, materials)
    .push_constant_address(8, camera_buffer)
    .push_constant_address(16, transforms)
    .push_constant_address(24, buffer)
    .draw(vertex_count, 1)
    .end_rendering();
}
} // namespace ox
