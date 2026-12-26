#include "ViewportPasses.hpp"

#include <algorithm>
#include <gir/gir.hpp>
#include <glm/gtc/color_space.hpp>
#include <glm/vec4.hpp>

#include "Memory/Stack.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"

namespace ox {
// adds light to what is there, and leaves its alpha alone
constexpr static auto GRID_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::SrcAlpha,
  .dst_color_factor = gir::BlendFactor::One,
  .src_alpha_factor = gir::BlendFactor::Zero,
  .dst_alpha_factor = gir::BlendFactor::One,
};
constexpr static auto HIGHLIGHT_COLOR = glm::vec3(1.0f, 0.53f, 0.0f);
// in pixels
constexpr static auto HIGHLIGHT_WIDTH = 4_i32;

auto draw_grid(
  gir::Module& module, const RenderContext& render_context, const RenderedView& view, f32 distance, gir::ValueId target
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {view.depth, gir::Access::DepthStencilRead},
       {view.camera, gir::Access::VertexUniformRead}}
    )
    .with_name("grid")
    .bind_graphics_pipeline(render_context.pipeline("grid"))
    .set_depth({
      .is_test_enabled = true,
      .is_write_enabled = false,
      .compare_op = gir::CompareOp::GreaterOrEqual,
    })
    // a hair farther, so a floor at the same height hides all of it instead of flickering
    .set_rasterization({.is_depth_bias_enabled = true, .depth_bias_constant = -16.0f, .depth_bias_slope = -1.0f})
    .set_color_blend(0, GRID_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, view.camera)
    .push_constants(PushConstants(distance))
    .draw(6, 1)
    .end_rendering();
}

auto draw_highlight(
  gir::Module& module,
  const RenderContext& render_context,
  gir::ValueId entity_ids,
  std::span<const u32> transform_indices,
  gir::ValueId target
) -> void {
  ZoneScoped;
  memory::ScopedStack stack;

  if (transform_indices.empty()) {
    return;
  }

  // a bit for every transform, so a pixel is looked up at once no matter how many are selected
  const auto word_count = std::ranges::max(transform_indices) / 32 + 1;
  const auto words = stack.alloc<u32>(word_count);
  std::ranges::fill(words, 0_u32);
  for (const auto transform_index : transform_indices) {
    words[transform_index / 32] |= 1_u32 << (transform_index % 32);
  }

  const auto selected = uploaded_buffer<u32>(module, words, "selected transforms");
  const auto mask = module.transient_image({
    .extent = module.image_info(entity_ids).extent,
    .format = gir::Format::RG8Unorm,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
    .name = "highlight mask",
  });
  module //
    .begin_rendering(
      {{mask, gir::Access::ColorWrite},
       {entity_ids, gir::Access::FragmentSampled},
       {selected, gir::Access::FragmentRead}}
    )
    .with_name("highlight mask")
    .bind_graphics_pipeline(render_context.pipeline("highlight_mask"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, entity_ids)
    .bind_buffer(0, 1, selected)
    .push_constants(PushConstants(word_count, HIGHLIGHT_WIDTH))
    .draw(3, 1)
    .end_rendering();

  module //
    .begin_rendering({{target, gir::Access::ColorRW}, {mask, gir::Access::FragmentSampled}})
    .with_name("highlight outline")
    .bind_graphics_pipeline(render_context.pipeline("highlight_outline"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, mask)
    .push_constants(PushConstants(glm::vec4(glm::convertSRGBToLinear(HIGHLIGHT_COLOR), 1.0f), HIGHLIGHT_WIDTH))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
