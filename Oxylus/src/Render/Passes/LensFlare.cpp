#include <vir/RenderGraph.hpp>
#include <vir/Types.hpp>

#include "Asset/Texture.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/RenderContext.hpp"
#include "Render/RendererInstance.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
auto RendererInstance::apply_lens_flare(vir::Module& module, RenderContext& render_context, LensFlareContext& context)
  -> void {
  ZoneScoped;
  auto sources = module.transient_buffer({
    .size = GPU::LENS_FLARE_MAX_SOURCES * sizeof(GPU::LensFlareSource),
    .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT,
    .location = vir::MemoryLocation::GpuOnly,
    .name = "lens flare sources",
  });

  std::tie(
    context.final_attachment,
    context.depth_attachment,
    context.sky_transmittance_lut_attachment,
    context.camera_buffer,
    context.atmosphere_buffer,
    context.params_buffer,
    sources
  ) = std::tuple_cat( //
    module
      .begin_compute(
        {{context.final_attachment, vir::Access::ComputeSampled},
         {context.depth_attachment, vir::Access::ComputeSampled},
         {context.sky_transmittance_lut_attachment, vir::Access::ComputeSampled},
         {context.camera_buffer, vir::Access::ComputeUniformRead},
         {context.atmosphere_buffer, vir::Access::ComputeUniformRead},
         {context.params_buffer, vir::Access::ComputeUniformRead},
         {sources, vir::Access::ComputeWrite}}
      )
      .with_name("lens flare sources")
      .bind_compute_pipeline(render_context.pipeline("lens_flare_sources"))
      .bind_sampler(0, 0, render_context.cached_sampler_handle(LinearSamplerClamped))
      .bind_buffer(0, 1, context.camera_buffer)
      .bind_buffer(0, 2, context.atmosphere_buffer)
      .bind_buffer(0, 3, context.params_buffer)
      .bind_image(0, 4, context.depth_attachment)
      .bind_image(0, 5, context.final_attachment)
      .bind_image(0, 6, context.sky_transmittance_lut_attachment)
      .bind_buffer(0, 7, sources)
      .dispatch(1, 1, 1)
      .end_compute()
  );

  static constexpr auto additive_blend = vir::ColorBlendAttachmentState{
    .is_blend_enabled = true,
    .src_color_blend_factor = VK_BLEND_FACTOR_ONE,
    .dst_color_blend_factor = VK_BLEND_FACTOR_ONE,
    .color_blend_op = VK_BLEND_OP_ADD,
    .src_alpha_blend_factor = VK_BLEND_FACTOR_ZERO,
    .dst_alpha_blend_factor = VK_BLEND_FACTOR_ONE,
    .alpha_blend_op = VK_BLEND_OP_ADD,
  };

  constexpr auto vertex_fragment_uniform = vir::Access::VertexUniformRead | vir::Access::FragmentUniformRead;
  constexpr auto vertex_fragment_read = vir::Access::VertexRead | vir::Access::FragmentRead;
  std::tie(
    context.final_attachment,
    context.starburst_attachment,
    context.camera_buffer,
    context.params_buffer,
    context.ghosts_buffer,
    sources
  ) = std::tuple_cat( //
    module
      .begin_rendering(
        {{context.final_attachment, vir::Access::ColorRW},
         {context.starburst_attachment, vir::Access::FragmentSampled},
         {context.camera_buffer, vertex_fragment_uniform},
         {context.params_buffer, vertex_fragment_uniform},
         {context.ghosts_buffer, vertex_fragment_read},
         {sources, vertex_fragment_read}}
      )
      .with_name("lens flare")
      .set_color_blend(0, additive_blend)
      .set_viewport(0, vir::Rect2D::framebuffer())
      .set_scissor(0, vir::Rect2D::framebuffer())
      .bind_graphics_pipeline(render_context.pipeline("lens_flare_ghosts"))
      .bind_buffer(0, 0, context.camera_buffer)
      .bind_buffer(0, 1, context.params_buffer)
      .bind_buffer(0, 2, context.ghosts_buffer)
      .bind_buffer(0, 3, sources)
      .draw(6, GPU::LENS_FLARE_MAX_SOURCES * GPU::LENS_FLARE_MAX_GHOSTS)
      .bind_graphics_pipeline(render_context.pipeline("lens_flare_starburst"))
      .bind_buffer(0, 0, context.camera_buffer)
      .bind_buffer(0, 1, context.params_buffer)
      .bind_buffer(0, 2, sources)
      .bind_image(0, 3, context.starburst_attachment)
      .draw(6, GPU::LENS_FLARE_MAX_SOURCES)
      .end_rendering()
  );
}

auto RendererInstance::apply_lens_flare_halo(
  vir::Module& module, RenderContext& render_context, vir::ValueID bloom_downsampled, vir::ValueID push
) -> std::pair<vir::ValueID, vir::ValueID> {
  ZoneScoped;
  const auto extent = module.image_extent(bloom_downsampled).value_or(vir::Extent3D{1, 1, 1});
  const auto level_count = Texture::calculate_mip_count(extent);
  // the second bloom mip is the thresholded image blurred once, which the ring needs to hide the warp aliasing
  const auto bright = module.mip(bloom_downsampled, std::min(level_count - 1, 1_u32));
  auto halo = module.transient_image(
    {.extent = extent, .format = vir::Format::B10G11R11UfloatPack32, .name = "lens flare halo"}
  );

  auto results = //
    module.begin_compute({{halo, vir::Access::ComputeWrite}, {bright, vir::Access::ComputeSampled}})
      .with_name("lens flare halo")
      .bind_compute_pipeline(render_context.pipeline("lens_flare_halo"))
      .bind_image(0, 0, halo)
      .bind_image(0, 1, bright)
      .bind_sampler(0, 2, render_context.cached_sampler_handle(LinearSamplerBorder))
      .push_constants_from(push)
      .dispatch_invocations(extent.width, extent.height, 1)
      .end_compute();
  return {results[0], module.whole(results[1])};
}
} // namespace ox
