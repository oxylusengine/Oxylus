#include "UI/RmlRenderer.hpp"

#include <RmlUi/Core.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <gir/vulkan.hpp>
#include <ranges>
#include <span>

#include "Asset/AssetFile.hpp"
#include "Asset/AssetManager.hpp"
#include "Core/App.hpp"
#include "Core/Base.hpp"
#include "Memory/SlotMap.hpp"
#include "Memory/Stack.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Render/Utils/TextureFormat.hpp"
#include "UI/RmlFileInterface.hpp"
#include "Utils/Log.hpp"

namespace ox {
// geometry is a text run or a box, a few hundred bytes, so one page holds a whole UI's worth
constexpr static auto RML_GEOMETRY_PAGE_SIZE = 1_u64 << 20;
constexpr static auto RML_GEOMETRY_ALIGNMENT = 16_u64;
constexpr static auto RML_LAYER_SAMPLES = gir::Samples::e4;
// blur taps either side of the centre, a wider blur spaces them out instead
constexpr static auto RML_MAX_BLUR_TAPS = 32.0f;

struct RmlDrawPush {
  f32 transform[16] = {};
  u64 vertices = 0;
  u64 indices = 0;
  u64 gradient = 0;
  f32 translation[2] = {};
  u32 image_index = 0;
  u32 sampler_index = 0;
  u32 is_texture_srgb = 0;
  u32 is_texture_premultiplied = 0;
};

struct RmlDraw {
  gir::Rect2DSpec scissor = {};
  u32 index_count = 0;
  RmlDrawPush push = {};
};

struct RmlPassthroughPush {
  glm::vec2 uv_offset = {0.0f, 0.0f};
  glm::vec2 uv_scale = {1.0f, 1.0f};
  f32 factor = 1.0f;
};

struct RmlColorMatrixPush {
  f32 color_matrix[16] = {};
};

struct RmlBlurPush {
  glm::vec2 texel = {};
  glm::vec2 uv_min = {};
  glm::vec2 uv_max = {};
  f32 sigma = 0.0f;
  i32 radius = 0;
  i32 step = 1;
};

struct RmlDropShadowPush {
  glm::vec4 color = {};
  glm::vec2 uv_offset = {};
  glm::vec2 uv_min = {};
  glm::vec2 uv_max = {};
};

static auto stencil_test_state(u8 reference) -> gir::StencilState {
  const auto face = gir::StencilFaceState{
    .compare_op = gir::CompareOp::Equal,
    .compare_mask = 0xFF,
    .reference = reference,
  };

  return {.is_test_enabled = true, .front = face, .back = face};
}

static auto stencil_write_state(RmlClipWrite write, u8 stencil) -> gir::StencilState {
  const auto is_increment = write == RmlClipWrite::Increment;
  const auto face = gir::StencilFaceState{
    .pass_op = is_increment ? gir::StencilOp::IncrementAndClamp : gir::StencilOp::Replace,
    .compare_op = is_increment ? gir::CompareOp::Equal : gir::CompareOp::Always,
    .compare_mask = 0xFF,
    .write_mask = 0xFF,
    .reference = stencil,
  };

  return {.is_test_enabled = true, .front = face, .back = face};
}

static auto to_rect(glm::ivec4 scissor) -> gir::Rect2DSpec {
  return gir::Rect2DSpec::absolute(scissor.x, scissor.y, static_cast<u32>(scissor.z), static_cast<u32>(scissor.w));
}

// half a texel inside the scissor, so bilinear taps never pull in what lies outside it
static auto region_uv(glm::ivec4 scissor, glm::ivec2 extent) -> std::pair<glm::vec2, glm::vec2> {
  const auto size = glm::vec2(extent);
  const auto min = (glm::vec2(scissor.x, scissor.y) + 0.5f) / size;
  const auto max = (glm::vec2(scissor.x + scissor.z, scissor.y + scissor.w) - 0.5f) / size;

  return {min, max};
}

static auto blur_push(f32 sigma, glm::vec2 direction, glm::ivec4 scissor, glm::ivec2 extent) -> RmlBlurPush {
  const auto [uv_min, uv_max] = region_uv(scissor, extent);
  auto push = RmlBlurPush{
    .texel = direction / glm::vec2(extent),
    .uv_min = uv_min,
    .uv_max = uv_max,
    .sigma = sigma,
  };
  if (sigma < 0.1f) {
    return push;
  }

  const auto reach = std::ceil(3.0f * sigma);
  push.step = static_cast<i32>(std::max(1.0f, std::ceil(reach / RML_MAX_BLUR_TAPS)));
  push.radius = static_cast<i32>(std::ceil(reach / static_cast<f32>(push.step)));

  return push;
}

static auto to_color(Rml::ColourbPremultiplied color) -> glm::vec4 {
  return glm::vec4(color.red, color.green, color.blue, color.alpha) / 255.0f;
}

auto rml_projection(const f32 width, const f32 height) -> Rml::Matrix4f {
  // RmlUi's ortho is GL's, Vulkan's clip space has y pointing down and depth in 0..1
  const auto correction = Rml::Matrix4f::FromColumns(
    {1.0f, 0.0f, 0.0f, 0.0f},
    {0.0f, -1.0f, 0.0f, 0.0f},
    {0.0f, 0.0f, 0.5f, 0.0f},
    {0.0f, 0.0f, 0.5f, 1.0f}
  );

  return correction * Rml::Matrix4f::ProjectOrtho(0.0f, width, height, 0.0f, -10000.0f, 10000.0f);
}

static auto is_same_gradients(std::span<const GPU::RmlGradient> lhs, std::span<const GPU::RmlGradient> rhs) -> bool {
  return lhs.size() == rhs.size() && std::memcmp(lhs.data(), rhs.data(), lhs.size_bytes()) == 0;
}

RmlRenderer::RmlRenderer() {
  ZoneScoped;

  const u8 white_pixel[] = {0xFF, 0xFF, 0xFF, 0xFF};
  this->white_texture = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = {1, 1, 1},
    .usage = gir::ImageUsage::Sampled,
  });
  this->white_texture.upload(white_pixel, gir::Access::FragmentSampled);
}

RmlRenderer::~RmlRenderer() {
  auto& context = App::get_rendercontext();
  for (const auto& page : this->geometry_pages) {
    context.free(page->buffer);
  }
}

auto RmlRenderer::begin_frame(this RmlRenderer& self, glm::ivec2 extent) -> void {
  ZoneScoped;

  self.builder.begin(extent);
  self.frame_gradients.clear();
  self.current_transform = Rml::Matrix4f::Identity();
  self.collect_geometry(App::get_rendercontext());

  const auto output_extent = gir::Extent3D{static_cast<u32>(extent.x), static_cast<u32>(extent.y), 1};
  if (self.output && self.output.image.extent == output_extent) {
    return;
  }

  self.output = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = output_extent,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferDst,
  });
  self.output.set_name("rmlui output");
  // so it rests at the same access whether or not the frame that draws it runs
  self.output.clear(gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f), gir::Access::FragmentSampled);
  self.output_frame = 0;
}

auto RmlRenderer::render(this RmlRenderer& self, gir::Module& module, gir::ValueId target) -> void {
  ZoneScoped;

  const auto& plan = self.builder.plan;
  if (plan != self.drawn || !is_same_gradients(self.frame_gradients, self.drawn_gradients)) {
    self.drawn = plan;
    self.drawn_gradients = self.frame_gradients;
    self.output_frame = 0;
  }

  auto& render_context = App::get_rendercontext();
  if (self.output_frame == render_context.last_dropped_frame) {
    self.output_frame = 0;
  }

  if (!self.output || self.drawn.passes.empty()) {
    return;
  }

  const auto output_image = module.import_image(self.output.image, self.output.access);
  if (self.output_frame == 0) {
    if (!self.draw_plan(module, output_image)) {
      return;
    }

    self.output_frame = render_context.num_frames;
  }

  struct CompositePush {
    u32 is_target_srgb = 0;
  };

  const auto target_info = module.image_info(target);
  const auto scene_copy = module.transient_image({
    .extent = target_info.extent,
    .format = target_info.format,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "rmlui scene",
  });
  module.copy_image(target, scene_copy);
  module
    .begin_rendering({
      {target, gir::Access::ColorWrite},
      {scene_copy, gir::Access::FragmentSampled},
      {output_image, gir::Access::FragmentSampled},
    })
    .with_name("rmlui composite")
    .bind_graphics_pipeline(render_context.pipeline("rmlui_composite"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, scene_copy)
    .bind_image(0, 1, output_image)
    .bind_sampler(0, 2, render_context.sampler_handle(LinearSamplerClamped))
    .push_constants(CompositePush{.is_target_srgb = is_srgb_format(target_info.format) ? 1_u32 : 0_u32})
    .draw(3, 1)
    .end_rendering();

  render_context.leave_at(output_image, gir::Access::FragmentSampled);
}

auto RmlRenderer::geometry_page(this RmlRenderer& self, RenderContext& context, u64 size) -> RmlGeometryPage* {
  for (const auto& page : self.geometry_pages) {
    if (std::ranges::any_of(page->ranges.free, [size](const RmlRange& range) { return range.size >= size; })) {
      return page.get();
    }
  }

  // geometry bigger than a page gets one of its own
  const auto capacity = std::max(size, RML_GEOMETRY_PAGE_SIZE);
  const auto buffer = context.allocator().allocate_buffer({
    .size = capacity,
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::CpuToGpu,
    .alignment = RML_GEOMETRY_ALIGNMENT,
    .name = "rmlui geometry",
  });
  if (!buffer) {
    OX_LOG_ERROR("failed to allocate rmlui geometry ({})", gir::to_string(buffer.error()));
    return nullptr;
  }

  auto page = std::make_unique<RmlGeometryPage>();
  page->buffer = *buffer;
  page->address = context.device_address(*buffer);
  page->ranges.reset(capacity);
  return self.geometry_pages.emplace_back(std::move(page)).get();
}

auto RmlRenderer::collect_geometry(this RmlRenderer& self, RenderContext& context) -> void {
  ZoneScoped;

  // between frames, so the last one submitted is the last that can read what RmlUi released since
  const auto last_frame = context.frame_context->last_sync_point().value_or(gir::SyncPoint{});
  std::erase_if(self.retired_ranges, [&context, last_frame](RetiredRange& retired) {
    if (!retired.last_use) {
      retired.last_use = last_frame;
    }

    if (!context.is_reached(*retired.last_use)) {
      return false;
    }

    retired.page->ranges.release(retired.range);
    return true;
  });

  // one empty page stays for what comes next, the rest go back
  auto is_spare_kept = false;
  std::erase_if(self.geometry_pages, [&context, &is_spare_kept](const std::unique_ptr<RmlGeometryPage>& page) {
    if (!page->ranges.is_empty()) {
      return false;
    }

    if (!is_spare_kept && page->ranges.capacity == RML_GEOMETRY_PAGE_SIZE) {
      is_spare_kept = true;
      return false;
    }

    context.free(page->buffer);
    return true;
  });
}

auto RmlRenderer::draw_plan(this RmlRenderer& self, gir::Module& module, gir::ValueId output_image) -> bool {
  ZoneScoped;

  auto& context = App::get_rendercontext();
  const auto& plan = self.drawn;
  const auto size = glm::vec2(plan.extent);
  const auto extent = gir::Extent3D{static_cast<u32>(plan.extent.x), static_cast<u32>(plan.extent.y), 1};
  const auto linear_sampler = context.sampler_handle(LinearSamplerClamped);
  const auto sampler_index = SlotMap_decode_id(context.sampler(LinearSamplerClamped)).index;

  // the host wrote geometry and gradients before the submit, which makes them visible to the whole frame, so neither is
  // declared to the passes that read them by address
  auto gradient_address = 0_u64;
  if (!self.drawn_gradients.empty()) {
    const auto gradients = context.frame_context->frame_allocator()
                             .upload(gir::BufferUsage::Storage, self.drawn_gradients, "rmlui gradients");
    if (!gradients) {
      OX_LOG_ERROR("failed to upload the rmlui gradients ({})", gir::to_string(gradients.error()));
      return false;
    }

    gradient_address = context.device_address(*gradients);
  }

  auto saved = ankerl::svector<gir::ValueId, 4>{};
  for (const auto handle : plan.saved_textures) {
    auto* texture = self.loaded_textures.slot(static_cast<RmlTextureID>(handle));
    if (!texture) {
      OX_LOG_ERROR("rmlui saved a layer into a texture it already released");
      return false;
    }

    saved.push_back(module.import_image(texture->texture.image, texture->texture.access));
  }

  // resolved here rather than while the frame is submitted, a scene stopped until then takes this renderer with it
  const auto projection = rml_projection(size.x, size.y);
  const auto draw_commands = [&](const RmlPass& pass) {
    auto draws = std::vector<RmlDraw>();
    draws.reserve(pass.draw_count);
    for (const auto& cmd : std::span(plan.draws).subspan(pass.first_draw, pass.draw_count)) {
      const auto* texture = cmd.texture ? self.loaded_textures.slot(static_cast<RmlTextureID>(cmd.texture)) : nullptr;
      auto& draw = draws.emplace_back();
      draw.scissor = to_rect(cmd.scissor);
      draw.index_count = cmd.index_count;
      draw.push = {
        .vertices = cmd.vertices,
        .indices = cmd.indices,
        .gradient = cmd.gradient ? gradient_address + *cmd.gradient * sizeof(GPU::RmlGradient) : 0_u64,
        .translation = {cmd.translation.x, cmd.translation.y},
        .image_index = (texture ? texture->texture : self.white_texture).view_index(),
        .sampler_index = sampler_index,
        .is_texture_srgb = texture && is_srgb_format(texture->texture.image.format) ? 1_u32 : 0_u32,
        .is_texture_premultiplied = texture && texture->is_premultiplied ? 1_u32 : 0_u32,
      };
      const auto transform = projection * cmd.transform;
      std::memcpy(draw.push.transform, transform.data(), sizeof(draw.push.transform));
    }

    return [recorded = std::move(draws)](gir::Recorder& recorder) -> void {
      for (const auto& draw : recorded) {
        // the vertex shader reads the indices itself, so a draw needs no index buffer of its own bound
        recorder.set_scissor(0, draw.scissor).push_constants(draw.push).draw(draw.index_count, 1);
      }
    };
  };

  auto layers = ankerl::svector<gir::ValueId, 8>(plan.layer_count, gir::ValueId::Invalid);
  layers[0] = module.transient_image({
    .extent = extent,
    .format = gir::Format::RGBA8Unorm,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
    .samples = RML_LAYER_SAMPLES,
    .name = "rmlui layer",
  });
  module.clear(layers[0], gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  auto stencil = gir::ValueId::Invalid;
  if (plan.uses_stencil) {
    stencil = module.transient_image({
      .extent = extent,
      .format = gir::Format::D32FloatS8Uint,
      .usage = gir::ImageUsage::DepthStencilAttachment | gir::ImageUsage::TransferDst,
      .samples = RML_LAYER_SAMPLES,
      .name = "rmlui clip mask",
    });
    module.clear(stencil, gir::ClearValue::depth_stencil(0.0f, 0));
  }

  auto masks = ankerl::svector<gir::ValueId, 2>(plan.mask_count, gir::ValueId::Invalid);

  for (const auto& pass : plan.passes) {
    const auto layer = static_cast<usize>(pass.layer);

    switch (pass.kind) {
      case RmlPassKind::Draw: {
        auto accesses = ankerl::svector<gir::ResourceAccess, 8>{{layers[layer], gir::Access::ColorRW}};
        if (pass.stencil != 0) {
          accesses.push_back({stencil, gir::Access::DepthStencilRead});
        }

        for (const auto slot : std::span(plan.texture_reads).subspan(pass.first_read, pass.read_count)) {
          accesses.push_back({saved[static_cast<usize>(slot)], gir::Access::FragmentSampled});
        }

        auto rendering = module.begin_rendering(accesses)
                           .with_name("rmlui")
                           .bind_graphics_pipeline(context.pipeline("rmlui"))
                           .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
                           .set_viewport(0, gir::Rect2DSpec::framebuffer())
                           .set_scissor(0, gir::Rect2DSpec::framebuffer());
        if (pass.stencil != 0) {
          rendering.set_stencil(stencil_test_state(pass.stencil));
        }

        rendering.record(draw_commands(pass)).end_rendering();
      } break;
      case RmlPassKind::ClipClear: {
        module.clear(stencil, gir::ClearValue::depth_stencil(0.0f, pass.stencil));
      } break;
      case RmlPassKind::ClipDraw: {
        module.begin_rendering({{stencil, gir::Access::DepthStencilRW}})
          .with_name("rmlui clip mask")
          .bind_graphics_pipeline(context.pipeline("rmlui_clip"))
          .set_stencil(stencil_write_state(pass.clip_write, pass.stencil))
          .set_viewport(0, gir::Rect2DSpec::framebuffer())
          .set_scissor(0, gir::Rect2DSpec::framebuffer())
          .record(draw_commands(pass))
          .end_rendering();
      } break;
      case RmlPassKind::PushLayer: {
        layers[layer] = module.transient_image({
          .extent = extent,
          .format = gir::Format::RGBA8Unorm,
          .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferSrc | gir::ImageUsage::TransferDst,
          .samples = RML_LAYER_SAMPLES,
          .name = "rmlui layer",
        });
        module.clear(layers[layer], gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));
      } break;
      case RmlPassKind::Composite: {
        const auto scissor = to_rect(pass.scissor);
        auto current = module.transient_image({
          .extent = extent,
          .format = gir::Format::RGBA8Unorm,
          .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
          .name = "rmlui filter source",
        });
        module.resolve(layers[static_cast<usize>(pass.source)], current);

        for (const auto& filter : std::span(plan.filters).subspan(pass.first_filter, pass.filter_count)) {
          switch (filter.kind) {
            case RmlFilterKind::Opacity: {
              const auto faded = module.transient_image({
                .extent = extent,
                .format = gir::Format::RGBA8Unorm,
                .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                .name = "rmlui opacity",
              });
              module.begin_rendering({{faded, gir::Access::ColorWrite}, {current, gir::Access::FragmentSampled}})
                .with_name("rmlui opacity")
                .bind_graphics_pipeline(context.pipeline("rmlui_passthrough"))
                .set_color_blend(0, gir::BlendPreset::Off)
                .set_viewport(0, gir::Rect2DSpec::framebuffer())
                .set_scissor(0, scissor)
                .bind_image(0, 0, current)
                .bind_sampler(0, 1, linear_sampler)
                .push_constants(RmlPassthroughPush{.factor = filter.value})
                .draw(3, 1)
                .end_rendering();
              current = faded;
            } break;
            case RmlFilterKind::ColorMatrix: {
              auto push = RmlColorMatrixPush{};
              std::memcpy(push.color_matrix, filter.color_matrix.data(), sizeof(push));

              const auto recolored = module.transient_image({
                .extent = extent,
                .format = gir::Format::RGBA8Unorm,
                .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                .name = "rmlui color matrix",
              });
              module.begin_rendering({{recolored, gir::Access::ColorWrite}, {current, gir::Access::FragmentSampled}})
                .with_name("rmlui color matrix")
                .bind_graphics_pipeline(context.pipeline("rmlui_color_matrix"))
                .set_color_blend(0, gir::BlendPreset::Off)
                .set_viewport(0, gir::Rect2DSpec::framebuffer())
                .set_scissor(0, scissor)
                .bind_image(0, 0, current)
                .bind_sampler(0, 1, linear_sampler)
                .push_constants(push)
                .draw(3, 1)
                .end_rendering();
              current = recolored;
            } break;
            case RmlFilterKind::MaskImage: {
              const auto mask = static_cast<usize>(filter.mask);
              if (mask >= masks.size() || masks[mask] == gir::ValueId::Invalid) {
                break;
              }

              const auto masked = module.transient_image({
                .extent = extent,
                .format = gir::Format::RGBA8Unorm,
                .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                .name = "rmlui masked",
              });
              module
                .begin_rendering({
                  {masked, gir::Access::ColorWrite},
                  {current, gir::Access::FragmentSampled},
                  {masks[mask], gir::Access::FragmentSampled},
                })
                .with_name("rmlui mask")
                .bind_graphics_pipeline(context.pipeline("rmlui_mask"))
                .set_color_blend(0, gir::BlendPreset::Off)
                .set_viewport(0, gir::Rect2DSpec::framebuffer())
                .set_scissor(0, scissor)
                .bind_image(0, 0, current)
                .bind_image(0, 1, masks[mask])
                .bind_sampler(0, 2, linear_sampler)
                .draw(3, 1)
                .end_rendering();
              current = masked;
            } break;
            case RmlFilterKind::Blur      :
            case RmlFilterKind::DropShadow: {
              const auto is_shadow = filter.kind == RmlFilterKind::DropShadow;
              const auto source = current;
              if (is_shadow) {
                const auto [uv_min, uv_max] = region_uv(pass.scissor, plan.extent);
                const auto shadow = module.transient_image({
                  .extent = extent,
                  .format = gir::Format::RGBA8Unorm,
                  .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                  .name = "rmlui drop shadow",
                });
                module.begin_rendering({{shadow, gir::Access::ColorWrite}, {source, gir::Access::FragmentSampled}})
                  .with_name("rmlui drop shadow")
                  .bind_graphics_pipeline(context.pipeline("rmlui_drop_shadow"))
                  .set_color_blend(0, gir::BlendPreset::Off)
                  .set_viewport(0, gir::Rect2DSpec::framebuffer())
                  .set_scissor(0, scissor)
                  .bind_image(0, 0, source)
                  .bind_sampler(0, 1, linear_sampler)
                  .push_constants(
                    RmlDropShadowPush{
                      .color = filter.color,
                      .uv_offset = filter.offset / size,
                      .uv_min = uv_min,
                      .uv_max = uv_max,
                    }
                  )
                  .draw(3, 1)
                  .end_rendering();
                current = shadow;
              }

              if (filter.is_blurred()) {
                for (const auto direction : {glm::vec2(1.0f, 0.0f), glm::vec2(0.0f, 1.0f)}) {
                  const auto blurred = module.transient_image({
                    .extent = extent,
                    .format = gir::Format::RGBA8Unorm,
                    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                    .name = "rmlui blur",
                  });
                  module.begin_rendering({{blurred, gir::Access::ColorWrite}, {current, gir::Access::FragmentSampled}})
                    .with_name("rmlui blur")
                    .bind_graphics_pipeline(context.pipeline("rmlui_blur"))
                    .set_color_blend(0, gir::BlendPreset::Off)
                    .set_viewport(0, gir::Rect2DSpec::framebuffer())
                    .set_scissor(0, scissor)
                    .bind_image(0, 0, current)
                    .bind_sampler(0, 1, linear_sampler)
                    .push_constants(blur_push(filter.value, direction, pass.scissor, plan.extent))
                    .draw(3, 1)
                    .end_rendering();
                  current = blurred;
                }
              }

              if (is_shadow) {
                // the element over its own shadow
                module.begin_rendering({{current, gir::Access::ColorRW}, {source, gir::Access::FragmentSampled}})
                  .with_name("rmlui drop shadow source")
                  .bind_graphics_pipeline(context.pipeline("rmlui_passthrough"))
                  .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
                  .set_viewport(0, gir::Rect2DSpec::framebuffer())
                  .set_scissor(0, scissor)
                  .bind_image(0, 0, source)
                  .bind_sampler(0, 1, linear_sampler)
                  .push_constants(RmlPassthroughPush{})
                  .draw(3, 1)
                  .end_rendering();
              }
            } break;
          }
        }

        auto accesses = ankerl::svector<gir::ResourceAccess, 3>{
          {layers[layer], gir::Access::ColorRW},
          {current, gir::Access::FragmentSampled},
        };
        if (pass.stencil != 0) {
          accesses.push_back({stencil, gir::Access::DepthStencilRead});
        }

        auto rendering = module.begin_rendering(accesses)
                           .with_name("rmlui composite layers")
                           .bind_graphics_pipeline(context.pipeline("rmlui_passthrough"))
                           .set_color_blend(
                             0,
                             pass.blend_mode == Rml::BlendMode::Replace ? gir::BlendPreset::Off
                                                                        : gir::BlendPreset::PremultipliedAlphaBlend
                           )
                           .set_viewport(0, gir::Rect2DSpec::framebuffer())
                           .set_scissor(0, scissor)
                           .bind_image(0, 0, current)
                           .bind_sampler(0, 1, linear_sampler);
        if (pass.stencil != 0) {
          rendering.set_stencil(stencil_test_state(pass.stencil));
        }

        rendering.push_constants(RmlPassthroughPush{}).draw(3, 1).end_rendering();
      } break;
      case RmlPassKind::SaveTexture: {
        const auto resolved = module.transient_image({
          .extent = extent,
          .format = gir::Format::RGBA8Unorm,
          .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
          .name = "rmlui saved layer",
        });
        module.resolve(layers[layer], resolved);

        const auto texture = saved[static_cast<usize>(pass.saved_texture)];
        module.begin_rendering({{texture, gir::Access::ColorWrite}, {resolved, gir::Access::FragmentSampled}})
          .with_name("rmlui save texture")
          .bind_graphics_pipeline(context.pipeline("rmlui_passthrough"))
          .set_color_blend(0, gir::BlendPreset::Off)
          .set_viewport(0, gir::Rect2DSpec::framebuffer())
          .set_scissor(0, gir::Rect2DSpec::framebuffer())
          .bind_image(0, 0, resolved)
          .bind_sampler(0, 1, linear_sampler)
          .push_constants(
            RmlPassthroughPush{
              .uv_offset = glm::vec2(pass.scissor.x, pass.scissor.y) / size,
              .uv_scale = glm::vec2(pass.scissor.z, pass.scissor.w) / size,
            }
          )
          .draw(3, 1)
          .end_rendering();
      } break;
      case RmlPassKind::SaveMask: {
        const auto mask = module.transient_image({
          .extent = extent,
          .format = gir::Format::RGBA8Unorm,
          .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
          .name = "rmlui mask",
        });
        module.resolve(layers[layer], mask);
        masks[static_cast<usize>(pass.mask)] = mask;
      } break;
    }
  }

  module.resolve(layers[0], output_image);
  for (const auto [handle, image] : std::views::zip(plan.saved_textures, saved)) {
    context.leave_at(image, gir::Access::FragmentSampled);
    self.loaded_textures.slot(static_cast<RmlTextureID>(handle))->texture.access = gir::Access::FragmentSampled;
  }

  return true;
}

auto RmlRenderer::stage_geometry(
  this RmlRenderer& self, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle texture
) -> option<RmlDrawCmd> {
  const auto* compiled = self.compiled_geometries.slot(static_cast<RmlGeometryID>(geometry));
  if (!compiled) {
    return nullopt;
  }

  return RmlDrawCmd{
    .geometry = geometry,
    .vertices = compiled->vertices,
    .indices = compiled->indices,
    .index_count = compiled->index_count,
    .texture = texture,
    .translation = translation,
    .transform = self.current_transform,
  };
}

auto RmlRenderer::CompileGeometry(Rml::Span<const Rml::Vertex> vertices, Rml::Span<const int> indices)
  -> Rml::CompiledGeometryHandle {
  ZoneScoped;

  if (vertices.empty() || indices.empty()) {
    return 0;
  }

  // RmlUi compiles a geometry once and draws it every frame until it changes, so it is written here and only here
  auto& context = App::get_rendercontext();
  const auto vertex_bytes = vertices.size() * sizeof(Rml::Vertex);
  const auto index_bytes = indices.size() * sizeof(i32);
  const auto size = (vertex_bytes + index_bytes + RML_GEOMETRY_ALIGNMENT - 1) & ~(RML_GEOMETRY_ALIGNMENT - 1);
  auto* page = this->geometry_page(context, size);
  const auto offset = page ? page->ranges.allocate(size) : nullopt;
  if (!offset) {
    return 0;
  }

  auto* mapped = static_cast<u8*>(page->buffer.mapped) + *offset;
  std::memcpy(mapped, vertices.data(), vertex_bytes);
  std::memcpy(mapped + vertex_bytes, indices.data(), index_bytes);

  const auto id = this->compiled_geometries.create_slot({
    .page = page,
    .range = {.offset = *offset, .size = size},
    .vertices = page->address + *offset,
    .indices = page->address + *offset + vertex_bytes,
    .index_count = static_cast<u32>(indices.size()),
  });
  return static_cast<Rml::CompiledGeometryHandle>(id);
}

auto RmlRenderer::RenderGeometry(
  Rml::CompiledGeometryHandle geometry_handle, Rml::Vector2f translation, Rml::TextureHandle texture_handle
) -> void {
  ZoneScoped;

  if (auto cmd = this->stage_geometry(geometry_handle, translation, texture_handle)) {
    this->builder.draw(*cmd);
  }
}

auto RmlRenderer::ReleaseGeometry(Rml::CompiledGeometryHandle geometry) -> void {
  ZoneScoped;

  const auto id = static_cast<RmlGeometryID>(geometry);
  if (const auto* compiled = this->compiled_geometries.slot(id)) {
    this->retired_ranges.push_back({.page = compiled->page, .range = compiled->range});
    this->compiled_geometries.destroy_slot(id);
  }
}

auto RmlRenderer::LoadTexture(Rml::Vector2i& texture_dimensions, const Rml::String& source) -> Rml::TextureHandle {
  ZoneScoped;

  // joined against the document's own path by RmlUi, so as virtual as the document was. The source image while it is
  // there, its cooked pack once it isn't, as `RmlFileInterface` reads documents: a shipped game strips the image
  const auto& vfs = App::get_vfs();
  const auto path = resolve_rml_path(&vfs, source);
  auto texture = Texture{};
  if (std::filesystem::exists(path)) {
    texture = Texture::create({.source = path});
  } else if (App::has_mod<AssetManager>()) {
    const auto pack_path = find_rml_pack(App::mod<AssetManager>(), &vfs, source, {AssetType::Texture});
    if (auto pack = pack_path.empty() ? nullopt : AssetFile::unpack(pack_path)) {
      for (const auto& entry : pack->entries) {
        if (const auto* texture_data = std::get_if<TextureData>(&entry.data)) {
          texture = Texture::create(*texture_data, TextureLoadInfo{});
          break;
        }
      }
    }
  }

  if (!texture) {
    OX_LOG_WARN("RmlUi couldn't load the image '{}' ({}).", source, path);
    return 0;
  }

  texture_dimensions.x = texture.image.extent.width;
  texture_dimensions.y = texture.image.extent.height;

  auto id = this->loaded_textures.create_slot({.texture = std::move(texture)});
  return static_cast<Rml::TextureHandle>(id);
}

auto RmlRenderer::GenerateTexture(Rml::Span<const Rml::byte> source, Rml::Vector2i source_dimensions)
  -> Rml::TextureHandle {
  ZoneScoped;

  // already premultiplied, uploaded as it is rather than divided back out and multiplied again in the shader
  auto texture = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = {static_cast<u32>(source_dimensions.x), static_cast<u32>(source_dimensions.y), 1_u32},
    .usage = gir::ImageUsage::Sampled,
  });
  texture.upload(std::span(source.data(), source.size()), gir::Access::FragmentSampled);

  auto id = this->loaded_textures.create_slot({.texture = std::move(texture), .is_premultiplied = true});
  return static_cast<Rml::TextureHandle>(id);
}

auto RmlRenderer::ReleaseTexture(Rml::TextureHandle texture_handle) -> void {
  ZoneScoped;

  auto id = static_cast<RmlTextureID>(texture_handle);
  this->loaded_textures.destroy_slot(id);
}

auto RmlRenderer::EnableScissorRegion(bool enable) -> void { this->builder.set_scissor_enabled(enable); }

auto RmlRenderer::SetScissorRegion(Rml::Rectanglei region) -> void {
  this->builder.set_scissor({region.Left(), region.Top(), region.Width(), region.Height()});
}

auto RmlRenderer::SetTransform(const Rml::Matrix4f* transform) -> void {
  this->current_transform = transform ? *transform : Rml::Matrix4f::Identity();
}

auto RmlRenderer::EnableClipMask(bool enable) -> void { this->builder.set_clip_mask_enabled(enable); }

auto RmlRenderer::RenderToClipMask(
  Rml::ClipMaskOperation operation, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation
) -> void {
  ZoneScoped;

  if (auto cmd = this->stage_geometry(geometry, translation, 0)) {
    this->builder.clip(operation, *cmd);
  }
}

auto RmlRenderer::PushLayer() -> Rml::LayerHandle { return static_cast<Rml::LayerHandle>(this->builder.push_layer()); }

auto RmlRenderer::CompositeLayers(
  Rml::LayerHandle source,
  Rml::LayerHandle destination,
  Rml::BlendMode blend_mode,
  Rml::Span<const Rml::CompiledFilterHandle> filters
) -> void {
  ZoneScoped;

  memory::ScopedStack stack;
  auto resolved = stack.alloc<RmlFilter>(filters.size());
  auto count = 0_sz;
  for (const auto handle : filters) {
    if (const auto* filter = this->compiled_filters.slot(static_cast<RmlFilterID>(handle))) {
      resolved[count++] = *filter;
    }
  }

  this->builder.composite(
    static_cast<RmlLayerID>(source),
    static_cast<RmlLayerID>(destination),
    blend_mode,
    resolved.first(count)
  );
}

auto RmlRenderer::PopLayer() -> void { this->builder.pop_layer(); }

auto RmlRenderer::SaveLayerAsTexture() -> Rml::TextureHandle {
  ZoneScoped;

  const auto scissor = this->builder.scissor();
  if (scissor.z <= 0 || scissor.w <= 0) {
    return 0;
  }

  auto texture = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = {static_cast<u32>(scissor.z), static_cast<u32>(scissor.w), 1},
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::ColorAttachment | gir::ImageUsage::TransferDst,
  });
  // a plan that never runs leaves it unwritten, and RmlUi may still draw it
  texture.clear(gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f), gir::Access::FragmentSampled);

  const auto handle = static_cast<Rml::TextureHandle>(
    this->loaded_textures.create_slot({.texture = std::move(texture), .is_premultiplied = true})
  );
  this->builder.save_texture(handle);

  return handle;
}

auto RmlRenderer::SaveLayerAsMaskImage() -> Rml::CompiledFilterHandle {
  ZoneScoped;

  const auto mask = this->builder.save_mask();
  const auto id = this->compiled_filters.create_slot(RmlFilter{.kind = RmlFilterKind::MaskImage, .mask = mask});

  return static_cast<Rml::CompiledFilterHandle>(id);
}

auto RmlRenderer::CompileFilter(const Rml::String& name, const Rml::Dictionary& parameters)
  -> Rml::CompiledFilterHandle {
  ZoneScoped;

  // the colour matrices are RmlUi's GL3 backend's, which take them from the filter effects spec
  auto filter = RmlFilter{};
  const auto value = Rml::Get(parameters, "value", 1.0f);
  if (name == "opacity") {
    filter.kind = RmlFilterKind::Opacity;
    filter.value = value;
  } else if (name == "blur") {
    filter.kind = RmlFilterKind::Blur;
    filter.value = Rml::Get(parameters, "sigma", 1.0f);
  } else if (name == "drop-shadow") {
    filter.kind = RmlFilterKind::DropShadow;
    filter.value = Rml::Get(parameters, "sigma", 0.0f);
    filter.color = to_color(Rml::Get(parameters, "color", Rml::Colourb()).ToPremultiplied());
    const auto offset = Rml::Get(parameters, "offset", Rml::Vector2f(0.0f));
    filter.offset = {offset.x, offset.y};
  } else if (name == "brightness") {
    filter.kind = RmlFilterKind::ColorMatrix;
    filter.color_matrix = Rml::Matrix4f::Diag(value, value, value, 1.0f);
  } else if (name == "contrast") {
    filter.kind = RmlFilterKind::ColorMatrix;
    const auto grayness = 0.5f - 0.5f * value;
    filter.color_matrix = Rml::Matrix4f::Diag(value, value, value, 1.0f);
    filter.color_matrix.SetColumn(3, Rml::Vector4f(grayness, grayness, grayness, 1.0f));
  } else if (name == "invert") {
    filter.kind = RmlFilterKind::ColorMatrix;
    const auto amount = std::clamp(value, 0.0f, 1.0f);
    const auto inverted = 1.0f - 2.0f * amount;
    filter.color_matrix = Rml::Matrix4f::Diag(inverted, inverted, inverted, 1.0f);
    filter.color_matrix.SetColumn(3, Rml::Vector4f(amount, amount, amount, 1.0f));
  } else if (name == "grayscale") {
    filter.kind = RmlFilterKind::ColorMatrix;
    const auto rest = 1.0f - value;
    const auto gray = value * Rml::Vector3f(0.2126f, 0.7152f, 0.0722f);
    filter.color_matrix = Rml::Matrix4f::FromRows(
      {gray.x + rest, gray.y, gray.z, 0.0f},
      {gray.x, gray.y + rest, gray.z, 0.0f},
      {gray.x, gray.y, gray.z + rest, 0.0f},
      {0.0f, 0.0f, 0.0f, 1.0f}
    );
  } else if (name == "sepia") {
    filter.kind = RmlFilterKind::ColorMatrix;
    const auto rest = 1.0f - value;
    const auto r = value * Rml::Vector3f(0.393f, 0.769f, 0.189f);
    const auto g = value * Rml::Vector3f(0.349f, 0.686f, 0.168f);
    const auto b = value * Rml::Vector3f(0.272f, 0.534f, 0.131f);
    filter.color_matrix = Rml::Matrix4f::FromRows(
      {r.x + rest, r.y, r.z, 0.0f},
      {g.x, g.y + rest, g.z, 0.0f},
      {b.x, b.y, b.z + rest, 0.0f},
      {0.0f, 0.0f, 0.0f, 1.0f}
    );
  } else if (name == "hue-rotate") {
    filter.kind = RmlFilterKind::ColorMatrix;
    const auto s = std::sin(value);
    const auto c = std::cos(value);
    filter.color_matrix = Rml::Matrix4f::FromRows(
      {0.213f + 0.787f * c - 0.213f * s, 0.715f - 0.715f * c - 0.715f * s, 0.072f - 0.072f * c + 0.928f * s, 0.0f},
      {0.213f - 0.213f * c + 0.143f * s, 0.715f + 0.285f * c + 0.140f * s, 0.072f - 0.072f * c - 0.283f * s, 0.0f},
      {0.213f - 0.213f * c - 0.787f * s, 0.715f - 0.715f * c + 0.715f * s, 0.072f + 0.928f * c + 0.072f * s, 0.0f},
      {0.0f, 0.0f, 0.0f, 1.0f}
    );
  } else if (name == "saturate") {
    filter.kind = RmlFilterKind::ColorMatrix;
    filter.color_matrix = Rml::Matrix4f::FromRows(
      {0.213f + 0.787f * value, 0.715f - 0.715f * value, 0.072f - 0.072f * value, 0.0f},
      {0.213f - 0.213f * value, 0.715f + 0.285f * value, 0.072f - 0.072f * value, 0.0f},
      {0.213f - 0.213f * value, 0.715f - 0.715f * value, 0.072f + 0.928f * value, 0.0f},
      {0.0f, 0.0f, 0.0f, 1.0f}
    );
  } else {
    OX_LOG_WARN("RmlUi filter '{}' isn't supported.", name);
    return 0;
  }

  return static_cast<Rml::CompiledFilterHandle>(this->compiled_filters.create_slot(std::move(filter)));
}

auto RmlRenderer::ReleaseFilter(Rml::CompiledFilterHandle filter) -> void {
  this->compiled_filters.destroy_slot(static_cast<RmlFilterID>(filter));
}

auto RmlRenderer::CompileShader(const Rml::String& name, const Rml::Dictionary& parameters)
  -> Rml::CompiledShaderHandle {
  ZoneScoped;

  const auto is_repeating = Rml::Get(parameters, "repeating", false);
  auto gradient = GPU::RmlGradient{};
  if (name == "linear-gradient") {
    gradient.function = is_repeating ? GPU::RmlGradientFunction::RepeatingLinear : GPU::RmlGradientFunction::Linear;
    const auto p0 = Rml::Get(parameters, "p0", Rml::Vector2f(0.0f));
    const auto p1 = Rml::Get(parameters, "p1", Rml::Vector2f(0.0f));
    gradient.p = {p0.x, p0.y};
    gradient.v = {p1.x - p0.x, p1.y - p0.y};
  } else if (name == "radial-gradient") {
    gradient.function = is_repeating ? GPU::RmlGradientFunction::RepeatingRadial : GPU::RmlGradientFunction::Radial;
    const auto center = Rml::Get(parameters, "center", Rml::Vector2f(0.0f));
    const auto radius = Rml::Get(parameters, "radius", Rml::Vector2f(1.0f));
    gradient.p = {center.x, center.y};
    gradient.v = {1.0f / radius.x, 1.0f / radius.y};
  } else if (name == "conic-gradient") {
    gradient.function = is_repeating ? GPU::RmlGradientFunction::RepeatingConic : GPU::RmlGradientFunction::Conic;
    const auto center = Rml::Get(parameters, "center", Rml::Vector2f(0.0f));
    const auto angle = Rml::Get(parameters, "angle", 0.0f);
    gradient.p = {center.x, center.y};
    gradient.v = {std::cos(angle), std::sin(angle)};
  } else {
    OX_LOG_WARN("RmlUi shader '{}' isn't supported.", name);
    return 0;
  }

  const auto it = parameters.find("color_stop_list");
  if (it == parameters.end() || it->second.GetType() != Rml::Variant::COLORSTOPLIST) {
    return 0;
  }

  const auto& stops = it->second.GetReference<Rml::ColorStopList>();
  gradient.stop_count = static_cast<u32>(std::min<usize>(stops.size(), GPU::RML_GRADIENT_MAX_STOPS));
  if (gradient.stop_count == 0) {
    return 0;
  }

  for (u32 i = 0; i < gradient.stop_count; i++) {
    gradient.stop_positions[i] = stops[i].position.number;
    gradient.stop_colors[i] = to_color(stops[i].color);
  }

  return static_cast<Rml::CompiledShaderHandle>(this->compiled_shaders.create_slot(std::move(gradient)));
}

auto RmlRenderer::RenderShader(
  Rml::CompiledShaderHandle shader, Rml::CompiledGeometryHandle geometry, Rml::Vector2f translation, Rml::TextureHandle
) -> void {
  ZoneScoped;

  const auto* gradient = this->compiled_shaders.slot(static_cast<RmlShaderID>(shader));
  if (!gradient) {
    return;
  }

  if (auto cmd = this->stage_geometry(geometry, translation, 0)) {
    cmd->gradient = static_cast<u32>(this->frame_gradients.size());
    this->frame_gradients.push_back(*gradient);
    this->builder.draw(*cmd);
  }
}

auto RmlRenderer::ReleaseShader(Rml::CompiledShaderHandle shader) -> void {
  this->compiled_shaders.destroy_slot(static_cast<RmlShaderID>(shader));
}
} // namespace ox
