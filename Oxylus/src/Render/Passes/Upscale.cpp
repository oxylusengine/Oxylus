#include "Render/Passes/Upscale.hpp"

#include <algorithm>
#include <cmath>
#include <gir/gir.hpp>
#include <glm/ext/vector_int2.hpp>
#include <glm/trigonometric.hpp>

#include "Core/App.hpp"
#include "Render/GPU/Shared.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// what fsr3_shading_change.slang looks at
constexpr static auto SHADING_CHANGE_LEVELS = 3_u32;

// `UpscalerHistory::Images` in a module
struct UpscalerHistoryValues {
  gir::ValueId color = gir::ValueId::Invalid;
  gir::ValueId accumulation = gir::ValueId::Invalid;
  gir::ValueId luma = gir::ValueId::Invalid;
  gir::ValueId luma_history = gir::ValueId::Invalid;
};

// what is behind the edges of a frame, and how far it moved
struct PreparedInputs {
  gir::ValueId motion = gir::ValueId::Invalid;
  gir::ValueId nearest_depth = gir::ValueId::Invalid;
  gir::ValueId previous_nearest_depth = gir::ValueId::Invalid;
  gir::ValueId farthest_depth = gir::ValueId::Invalid;
};

struct Reactivity {
  gir::ValueId masks = gir::ValueId::Invalid;
  // what is too thin for every frame to hit it
  gir::ValueId new_locks = gir::ValueId::Invalid;
};

static auto create_history_image(gir::Format format, glm::uvec2 size) -> Texture {
  return Texture::create({
    .format = format,
    .extent = {size.x, size.y, 1},
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
  });
}

auto UpscalerHistory::prepare(this UpscalerHistory& self, glm::uvec2 render_size, glm::uvec2 display_size, bool is_cut)
  -> bool {
  ZoneScoped;

  const auto fits = [render_size, display_size](const Images& images) -> bool {
    return images.color && images.accumulation && images.luma && images.luma_history &&
           images.color.image.extent == gir::Extent3D{display_size.x, display_size.y, 1} &&
           images.luma.image.extent == gir::Extent3D{render_size.x, render_size.y, 1};
  };
  const auto& render_context = App::get_rendercontext();
  // anything but the frame right before this one shows another place or time
  if (is_cut || self.drawn_frame + 1 != render_context.num_frames) {
    self.frame_count = 0;
  }
  // a frame that was dropped may have been the first one to use them, which then never happened
  const auto is_dropped = self.drawn_frame == render_context.last_dropped_frame;
  if (!is_dropped && std::ranges::all_of(self.images, fits)) {
    return true;
  }

  self.frame_count = 0;
  for (auto& images : self.images) {
    images = {
      .color = create_history_image(gir::Format::RGBA16Float, display_size),
      .accumulation = create_history_image(gir::Format::R8Unorm, render_size),
      .luma = create_history_image(gir::Format::R16Float, render_size),
      .luma_history = create_history_image(gir::Format::RGBA16Float, render_size),
    };
  }

  return std::ranges::all_of(self.images, fits);
}

static auto import_history(gir::Module& module, const UpscalerHistory::Images& images) -> UpscalerHistoryValues {
  const auto import_image = [&module](const Texture& texture) -> gir::ValueId {
    return module.import_image(texture.image, texture.access);
  };
  return {
    .color = import_image(images.color),
    .accumulation = import_image(images.accumulation),
    .luma = import_image(images.luma),
    .luma_history = import_image(images.luma_history),
  };
}

static auto create_image(
  gir::Module& module, gir::Format format, const gir::Extent3D& extent, std::string_view name, u32 mip_levels = 1
) -> gir::ValueId {
  return module.transient_image({
    .extent = extent,
    .format = format,
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .mip_levels = mip_levels,
    .name = name,
  });
}

static auto to_constants(
  const GPU::Camera& camera, const UpscalerHistory& history, const gir::Extent3D& display_extent, f32 delta_time
) -> GPU::FSR3Constants {
  const auto render_size = glm::ivec2(camera.resolution);
  const auto display_size = glm::ivec2(display_extent.width, display_extent.height);
  // reversed, with a far plane
  const auto farthest = std::max(camera.near_clip, camera.far_clip);
  const auto nearest = std::min(camera.near_clip, camera.far_clip);
  const auto depth_scale = nearest / (farthest - nearest);
  const auto tan_half_fov = std::tan(0.5f * glm::radians(camera.fov));
  const auto aspect = camera.resolution.x / camera.resolution.y;

  return {
    .render_size = render_size,
    .previous_frame_render_size = render_size,
    .upscale_size = display_size,
    .previous_frame_upscale_size = display_size,
    .max_render_size = render_size,
    .max_upscale_size = display_size,
    .device_to_view_depth = {-depth_scale, depth_scale * farthest, aspect * tan_half_fov, tan_half_fov},
    .jitter_offset = camera.temporalaa_jitter,
    .previous_frame_jitter_offset = history.frame_count != 0 ? camera.temporalaa_jitter_prev : camera.temporalaa_jitter,
    // from pixels to the whole picture
    .motion_vector_scale = 1.0f / camera.resolution,
    .downscale_factor = camera.resolution / glm::vec2(display_size),
    .tan_half_fov = tan_half_fov,
    .jitter_phase_count = static_cast<f32>(
      upscaler_jitter_phase_count(static_cast<u32>(render_size.x), display_extent.width)
    ),
    .delta_time = delta_time,
    .frame_index = static_cast<f32>(history.frame_count),
  };
}

static auto prepare_inputs(
  gir::Module& module,
  const RenderContext& render_context,
  const UpscalerInputs& inputs,
  gir::ValueId constants,
  gir::ValueId luma
) -> PreparedInputs {
  ZoneScoped;

  const auto extent = module.image_info(inputs.depth).extent;
  const auto prepared = PreparedInputs{
    .motion = create_image(module, gir::Format::RG16Float, extent, "dilated motion"),
    .nearest_depth = create_image(module, gir::Format::R32Float, extent, "nearest depth"),
    .previous_nearest_depth = create_image(module, gir::Format::R32Uint, extent, "previous nearest depth"),
    .farthest_depth = create_image(module, gir::Format::R16Float, extent, "farthest depth"),
  };
  // the shader keeps the largest of what lands on a texel
  module.clear(prepared.previous_nearest_depth, gir::ClearValue::color_u32({0, 0, 0, 0}));

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {inputs.velocity, gir::Access::ComputeSampled},
       {inputs.depth, gir::Access::ComputeSampled},
       {inputs.scene.color, gir::Access::ComputeSampled},
       {prepared.motion, gir::Access::ComputeWrite},
       {prepared.nearest_depth, gir::Access::ComputeWrite},
       {prepared.previous_nearest_depth, gir::Access::ComputeRW},
       {prepared.farthest_depth, gir::Access::ComputeWrite},
       {luma, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 prepare inputs")
    .bind_compute_pipeline(render_context.pipeline("fsr3_prepare_inputs"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, inputs.velocity)
    .bind_image(0, 2, inputs.depth)
    .bind_image(0, 3, inputs.scene.color)
    .bind_image(0, 4, prepared.motion)
    .bind_image(0, 5, prepared.nearest_depth)
    .bind_image(0, 6, prepared.previous_nearest_depth)
    .bind_image(0, 7, prepared.farthest_depth)
    .bind_image(0, 8, luma)
    .dispatch_invocations_per_pixel(prepared.nearest_depth)
    .end_compute();

  return prepared;
}

static auto halve_farthest_depth(
  gir::Module& module, const RenderContext& render_context, gir::ValueId constants, gir::ValueId farthest_depth
) -> gir::ValueId {
  ZoneScoped;

  const auto extent = module.image_info(farthest_depth).extent;
  const auto half = gir::Extent3D{std::max(extent.width / 2, 1_u32), std::max(extent.height / 2, 1_u32), 1};
  const auto halved = create_image(module, gir::Format::R16Float, half, "half farthest depth");
  // the shader skips the only row or column of a picture that is a pixel wide
  module.clear(halved, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {farthest_depth, gir::Access::ComputeSampled},
       {halved, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 farthest depth")
    .bind_compute_pipeline(render_context.pipeline("fsr3_farthest_depth_mip1"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, farthest_depth)
    .bind_image(0, 2, halved)
    .dispatch_invocations_per_pixel(halved)
    .end_compute();

  return halved;
}

// where the light changed since the last frame, instead of what is lit
static auto find_shading_change(
  gir::Module& module,
  RenderContext& render_context,
  gir::ValueId constants,
  gir::ValueId exposure,
  gir::ValueId motion,
  gir::ValueId luma,
  gir::ValueId previous_luma
) -> gir::ValueId {
  ZoneScoped;

  const auto extent = module.image_info(luma).extent;
  const auto half = gir::Extent3D{std::max(extent.width / 2, 1_u32), std::max(extent.height / 2, 1_u32), 1};
  const auto level_count = std::min(Texture::calculate_mip_count(half), SHADING_CHANGE_LEVELS);
  const auto changes = create_image(module, gir::Format::RG16Float, half, "luma changes", level_count);
  const auto shading_change = create_image(module, gir::Format::R8Unorm, half, "shading change");
  module.clear(changes, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f))
    .clear(shading_change, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  const auto finest = module.mip(changes, 0);
  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {luma, gir::Access::ComputeSampled},
       {previous_luma, gir::Access::ComputeSampled},
       {motion, gir::Access::ComputeSampled},
       {exposure, gir::Access::ComputeUniformRead},
       {finest, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 luma changes")
    .bind_compute_pipeline(render_context.pipeline("fsr3_shading_change_pyramid"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, luma)
    .bind_image(0, 2, previous_luma)
    .bind_image(0, 3, motion)
    .bind_buffer(0, 4, exposure)
    .bind_image(0, 5, finest)
    .dispatch_invocations_per_pixel(finest)
    .end_compute();

  for (auto level = 1_u32; level < level_count; level++) {
    const auto source = module.mip(changes, level - 1);
    const auto target = module.mip(changes, level);
    const auto source_extent = module.image_info(source).extent;
    const auto target_extent = module.image_info(target).extent;
    module //
      .begin_compute({{source, gir::Access::ComputeSampled}, {target, gir::Access::ComputeWrite}})
      .with_name("fsr3 downsample")
      .bind_compute_pipeline(render_context.pipeline("fsr3_downsample"))
      .bind_image(0, 0, source)
      .bind_image(0, 1, target)
      .push_constants(PushConstants(
        glm::ivec2(target_extent.width, target_extent.height),
        glm::ivec2(source_extent.width, source_extent.height)
      ))
      .dispatch_invocations_per_pixel(target)
      .end_compute();
  }

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {changes, gir::Access::ComputeSampled},
       {shading_change, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 shading change")
    .bind_compute_pipeline(render_context.pipeline("fsr3_shading_change"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, changes)
    .bind_sampler(0, 2, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 3, shading_change)
    .dispatch_invocations_per_pixel(shading_change)
    .end_compute();

  return shading_change;
}

static auto prepare_reactivity(
  gir::Module& module,
  RenderContext& render_context,
  const UpscalerInputs& inputs,
  const PreparedInputs& prepared,
  const UpscalerHistoryValues& current,
  const UpscalerHistoryValues& previous,
  gir::ValueId constants,
  gir::ValueId shading_change
) -> Reactivity {
  ZoneScoped;

  const auto reactivity = Reactivity{
    .masks = create_image(
      module,
      gir::Format::RGBA8Unorm,
      module.image_info(inputs.depth).extent,
      "dilated reactive masks"
    ),
    .new_locks = create_image(module, gir::Format::R8Unorm, module.image_info(current.color).extent, "new locks"),
  };
  // a second mask the original has and nothing here writes
  const auto composition = create_image(module, gir::Format::R8Unorm, {1, 1, 1}, "no composition mask");
  module.clear(reactivity.new_locks, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f))
    .clear(composition, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {prepared.motion, gir::Access::ComputeSampled},
       {prepared.nearest_depth, gir::Access::ComputeSampled},
       {prepared.previous_nearest_depth, gir::Access::ComputeSampled},
       {current.luma, gir::Access::ComputeSampled},
       {shading_change, gir::Access::ComputeSampled},
       {previous.accumulation, gir::Access::ComputeSampled},
       {inputs.scene.reactive, gir::Access::ComputeSampled},
       {composition, gir::Access::ComputeSampled},
       {inputs.exposure, gir::Access::ComputeUniformRead},
       {reactivity.masks, gir::Access::ComputeWrite},
       {current.accumulation, gir::Access::ComputeWrite},
       {reactivity.new_locks, gir::Access::ComputeRW}}
    )
    .with_name("fsr3 prepare reactivity")
    .bind_compute_pipeline(render_context.pipeline("fsr3_prepare_reactivity"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, prepared.motion)
    .bind_image(0, 2, prepared.nearest_depth)
    .bind_image(0, 3, prepared.previous_nearest_depth)
    .bind_image(0, 4, current.luma)
    .bind_image(0, 5, shading_change)
    .bind_image(0, 6, previous.accumulation)
    .bind_image(0, 7, inputs.scene.reactive)
    .bind_image(0, 8, composition)
    .bind_buffer(0, 9, inputs.exposure)
    .bind_sampler(0, 10, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 11, reactivity.masks)
    .bind_image(0, 12, current.accumulation)
    .bind_image(0, 13, reactivity.new_locks)
    .dispatch_invocations_per_pixel(reactivity.masks)
    .end_compute();

  return reactivity;
}

// what flickers from the jitter instead of changing for good
static auto find_luma_instability(
  gir::Module& module,
  RenderContext& render_context,
  const UpscalerInputs& inputs,
  const PreparedInputs& prepared,
  const UpscalerHistoryValues& current,
  const UpscalerHistoryValues& previous,
  gir::ValueId constants,
  gir::ValueId reactive_masks,
  gir::ValueId farthest_depth
) -> gir::ValueId {
  ZoneScoped;

  const auto instability = create_image(
    module,
    gir::Format::R16Float,
    module.image_info(inputs.depth).extent,
    "luma instability"
  );
  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {prepared.motion, gir::Access::ComputeSampled},
       {reactive_masks, gir::Access::ComputeSampled},
       {current.luma, gir::Access::ComputeSampled},
       {previous.luma_history, gir::Access::ComputeSampled},
       {farthest_depth, gir::Access::ComputeSampled},
       {inputs.exposure, gir::Access::ComputeUniformRead},
       {current.luma_history, gir::Access::ComputeWrite},
       {instability, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 luma instability")
    .bind_compute_pipeline(render_context.pipeline("fsr3_luma_instability"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, prepared.motion)
    .bind_image(0, 2, reactive_masks)
    .bind_image(0, 3, current.luma)
    .bind_image(0, 4, previous.luma_history)
    .bind_image(0, 5, farthest_depth)
    .bind_buffer(0, 6, inputs.exposure)
    .bind_sampler(0, 7, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 8, current.luma_history)
    .bind_image(0, 9, instability)
    .dispatch_invocations_per_pixel(instability)
    .end_compute();

  return instability;
}

static auto sharpen(
  gir::Module& module,
  const RenderContext& render_context,
  gir::ValueId constants,
  gir::ValueId color,
  gir::ValueId exposure,
  gir::ValueId output,
  f32 sharpness
) -> void {
  ZoneScoped;

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {color, gir::Access::ComputeSampled},
       {exposure, gir::Access::ComputeUniformRead},
       {output, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 sharpen")
    .bind_compute_pipeline(render_context.pipeline("fsr3_rcas"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, color)
    .bind_buffer(0, 2, exposure)
    .bind_image(0, 3, output)
    .push_constants(sharpness)
    .dispatch_invocations_per_pixel(output)
    .end_compute();
}

static auto draw_upscaler_view(
  gir::Module& module,
  RenderContext& render_context,
  const PreparedInputs& prepared,
  gir::ValueId constants,
  gir::ValueId reactive_masks,
  gir::ValueId instability,
  gir::ValueId output,
  u32 view
) -> void {
  ZoneScoped;

  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {prepared.motion, gir::Access::ComputeSampled},
       {reactive_masks, gir::Access::ComputeSampled},
       {instability, gir::Access::ComputeSampled},
       {prepared.nearest_depth, gir::Access::ComputeSampled},
       {output, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 debug view")
    .bind_compute_pipeline(render_context.pipeline("fsr3_debug_view"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, prepared.motion)
    .bind_image(0, 2, reactive_masks)
    .bind_image(0, 3, instability)
    .bind_image(0, 4, prepared.nearest_depth)
    .bind_sampler(0, 5, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 6, output)
    .push_constants(view)
    .dispatch_invocations_per_pixel(output)
    .end_compute();
}

auto upscale(
  gir::Module& module,
  RenderContext& render_context,
  UpscalerHistory& history,
  const UpscalerSettings& settings,
  const GPU::Camera& camera,
  const UpscalerInputs& inputs,
  f32 delta_time
) -> gir::ValueId {
  ZoneScoped;

  auto& previous_images = history.images[history.last];
  auto& current_images = history.images[1 - history.last];
  const auto previous = import_history(module, previous_images);
  const auto current = import_history(module, current_images);
  if (history.frame_count == 0) {
    const auto black = gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f);
    module.clear(previous.color, black)
      .clear(previous.accumulation, black)
      .clear(previous.luma, black)
      .clear(previous.luma_history, black);
  }

  const auto display_extent = module.image_info(current.color).extent;
  const auto constants = filled_buffer(
    module,
    gir::BufferUsage::Uniform,
    to_constants(camera, history, display_extent, delta_time),
    "fsr3 constants"
  );
  const auto prepared = prepare_inputs(module, render_context, inputs, constants, current.luma);
  const auto farthest_depth = halve_farthest_depth(module, render_context, constants, prepared.farthest_depth);
  const auto shading_change = find_shading_change(
    module,
    render_context,
    constants,
    inputs.exposure,
    prepared.motion,
    current.luma,
    previous.luma
  );
  const auto [masks, new_locks] =
    prepare_reactivity(module, render_context, inputs, prepared, current, previous, constants, shading_change);
  const auto instability = find_luma_instability(
    module,
    render_context,
    inputs,
    prepared,
    current,
    previous,
    constants,
    masks,
    farthest_depth
  );

  const auto is_sharpening = settings.sharpness > 0.0f;
  const auto output = create_image(module, gir::Format::RGBA16Float, display_extent, "upscaled");
  module //
    .begin_compute(
      {{constants, gir::Access::ComputeUniformRead},
       {inputs.scene.color, gir::Access::ComputeSampled},
       {prepared.motion, gir::Access::ComputeSampled},
       {masks, gir::Access::ComputeSampled},
       {instability, gir::Access::ComputeSampled},
       {farthest_depth, gir::Access::ComputeSampled},
       {previous.color, gir::Access::ComputeSampled},
       {inputs.exposure, gir::Access::ComputeUniformRead},
       {new_locks, gir::Access::ComputeRW},
       {current.color, gir::Access::ComputeWrite},
       {output, gir::Access::ComputeWrite}}
    )
    .with_name("fsr3 accumulate")
    .bind_compute_pipeline(render_context.pipeline("fsr3_accumulate"))
    .bind_buffer(0, 0, constants)
    .bind_image(0, 1, inputs.scene.color)
    .bind_image(0, 2, prepared.motion)
    .bind_image(0, 3, masks)
    .bind_image(0, 4, instability)
    .bind_image(0, 5, farthest_depth)
    .bind_image(0, 6, previous.color)
    .bind_buffer(0, 7, inputs.exposure)
    .bind_sampler(0, 8, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 9, new_locks)
    .bind_image(0, 10, current.color)
    .bind_image(0, 11, output)
    // sharpening writes the output instead
    .push_constants(is_sharpening ? 1_u32 : 0_u32)
    .dispatch_invocations_per_pixel(current.color)
    .end_compute();
  if (is_sharpening) {
    sharpen(module, render_context, constants, current.color, inputs.exposure, output, settings.sharpness);
  }
  if (settings.debug_view != 0) {
    draw_upscaler_view(module, render_context, prepared, constants, masks, instability, output, settings.debug_view);
  }

  // how the passes above use them last
  previous_images.color.access = gir::Access::ComputeSampled;
  previous_images.accumulation.access = gir::Access::ComputeSampled;
  previous_images.luma.access = gir::Access::ComputeSampled;
  previous_images.luma_history.access = gir::Access::ComputeSampled;
  current_images.color.access = is_sharpening ? gir::Access::ComputeSampled : gir::Access::ComputeWrite;
  current_images.accumulation.access = gir::Access::ComputeWrite;
  current_images.luma.access = gir::Access::ComputeSampled;
  current_images.luma_history.access = gir::Access::ComputeWrite;

  history.last = 1 - history.last;
  history.drawn_frame = render_context.num_frames;
  history.frame_count += 1;
  history.jitter = camera.temporalaa_jitter;

  return output;
}

auto upscale_depth(gir::Module& module, RenderContext& render_context, gir::ValueId depth, const gir::Extent3D& extent)
  -> gir::ValueId {
  ZoneScoped;

  const auto upscaled = module.transient_image({
    .extent = extent,
    .format = gir::Format::D32Float,
    .usage = gir::ImageUsage::DepthStencilAttachment | gir::ImageUsage::Sampled,
    .name = "upscaled depth",
  });
  module //
    .begin_rendering({{upscaled, gir::Access::DepthStencilWrite}, {depth, gir::Access::FragmentSampled}})
    .with_name("upscale depth")
    .bind_graphics_pipeline(render_context.pipeline("depth_upscale"))
    .set_depth(gir::DepthState::testing(gir::CompareOp::Always))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, depth)
    .bind_sampler(0, 1, render_context.sampler_handle(NearestSamplerClamped))
    .draw(3, 1)
    .end_rendering();

  return upscaled;
}
} // namespace ox
