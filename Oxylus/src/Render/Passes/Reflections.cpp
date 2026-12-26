#include "Render/Passes/Reflections.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <gir/gir.hpp>

#include "Core/App.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// SSSR_DEPTH_HIERARCHY_MAX_MIP in sssr_lib.slang and the first one
constexpr static auto DEPTH_LEVELS = 7_u32;
// what the hiz shader has bindings for
constexpr static auto MAX_HIZ_LEVELS = 13_u32;
// the denoiser works on squares of this many pixels
constexpr static auto TILE_SIZE = 8_u32;
constexpr static auto ADDITIVE_BLEND = gir::ColorBlendState{
  .is_blend_enabled = true,
  .src_color_factor = gir::BlendFactor::One,
  .dst_color_factor = gir::BlendFactor::One,
  .src_alpha_factor = gir::BlendFactor::Zero,
  .dst_alpha_factor = gir::BlendFactor::One,
};
// the longest push constant block has an address in front of them
static_assert(sizeof(u64) + sizeof(GPU::SSSRSettings) <= 128);

// `ReflectionHistory::Images` in a module
struct ReflectionHistoryValues {
  gir::ValueId depth_levels = gir::ValueId::Invalid;
  gir::ValueId radiance = gir::ValueId::Invalid;
  gir::ValueId variance = gir::ValueId::Invalid;
  gir::ValueId sample_count = gir::ValueId::Invalid;
  gir::ValueId roughness = gir::ValueId::Invalid;
  gir::ValueId normal = gir::ValueId::Invalid;
};

// what is left to do after every pixel was looked at
struct ReflectionWork {
  gir::ValueId ray_counts = gir::ValueId::Invalid;
  // the pixels that get a ray, and the tiles that need denoising
  gir::ValueId rays = gir::ValueId::Invalid;
  gir::ValueId tiles = gir::ValueId::Invalid;
  // a dispatch for each of the two
  gir::ValueId commands = gir::ValueId::Invalid;
};

constexpr static auto RAY_COMMAND = 0_u64;
constexpr static auto TILE_COMMAND = sizeof(GPU::DispatchIndirectCommand);

auto ReflectionHistory::prepare(this ReflectionHistory& self, glm::uvec2 render_size, bool is_cut) -> bool {
  ZoneScoped;

  const auto is_complete = [](const Images& images) -> bool {
    return images.depth_levels && images.radiance && images.variance && images.sample_count && images.roughness &&
           images.normal;
  };
  const auto& render_context = App::get_rendercontext();
  // anything but the frame right before this one shows another place or time
  if (is_cut || self.drawn_frame + 1 != render_context.num_frames) {
    self.is_valid = false;
  }
  // a frame that was dropped may have been the first one to use them, which then never happened
  const auto is_dropped = self.drawn_frame == render_context.last_dropped_frame;
  if (!is_dropped && self.size == render_size && std::ranges::all_of(self.images, is_complete)) {
    return true;
  }

  const auto create = [](gir::Format format, glm::uvec2 size, u32 level_count = 1) -> Texture {
    return Texture::create({
      .format = format,
      .extent = {size.x, size.y, 1},
      .level_count = level_count,
      .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    });
  };
  // whole squares of the last level, so that every texel of any level covers as many pixels
  constexpr auto LEVELS_ALIGNMENT = 1_u64 << (DEPTH_LEVELS - 1);
  const auto levels_size = glm::uvec2(
    ox::align_up(render_size.x, LEVELS_ALIGNMENT),
    ox::align_up(render_size.y, LEVELS_ALIGNMENT)
  );
  for (auto& images : self.images) {
    images = {
      .depth_levels = create(gir::Format::R32Float, levels_size, DEPTH_LEVELS),
      .radiance = create(gir::Format::RGBA16Float, render_size),
      .variance = create(gir::Format::R16Float, render_size),
      .sample_count = create(gir::Format::R16Float, render_size),
      .roughness = create(gir::Format::R8Unorm, render_size),
      .normal = create(gir::Format::RGBA16Float, render_size),
    };
  }
  self.size = render_size;
  self.is_valid = false;

  return std::ranges::all_of(self.images, is_complete);
}

static auto import_history(gir::Module& module, ReflectionHistory::Images& images) -> ReflectionHistoryValues {
  const auto import_image = [&module](Texture& texture) -> gir::ValueId {
    const auto access = texture.access;
    // everything the passes below may use it for
    texture.access = gir::Access::ComputeRW | gir::Access::ComputeSampled | gir::Access::FragmentSampled;

    return module.import_image(texture.image, access);
  };
  return {
    .depth_levels = import_image(images.depth_levels),
    .radiance = import_image(images.radiance),
    .variance = import_image(images.variance),
    .sample_count = import_image(images.sample_count),
    .roughness = import_image(images.roughness),
    .normal = import_image(images.normal),
  };
}

static auto create_image(gir::Module& module, gir::Format format, const gir::Extent3D& extent, std::string_view name)
  -> gir::ValueId {
  return module.transient_image({
    .extent = extent,
    .format = format,
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc |
             gir::ImageUsage::TransferDst,
    .name = name,
  });
}

static auto create_list(gir::Module& module, u64 count, std::string_view name) -> gir::ValueId {
  return module.transient_buffer({
    .size = count * sizeof(u32),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
}

static auto reduce_depth(gir::Module& module, RenderContext& render_context, gir::ValueId depth, gir::ValueId levels)
  -> void {
  ZoneScoped;

  const auto extent = module.image_info(depth).extent;
  const auto levels_extent = module.image_info(levels).extent;
  // only counted for levels past the ones this has
  const auto finished_groups = filled_buffer(module, gir::BufferUsage::Storage, 0_u32, "finished depth groups");
  const auto groups_x = levels_extent.width >> (DEPTH_LEVELS - 1);
  const auto groups_y = levels_extent.height >> (DEPTH_LEVELS - 1);

  auto pass = //
    module
      .begin_compute(
        {{finished_groups, gir::Access::ComputeRW},
         {depth, gir::Access::ComputeSampled},
         {levels, gir::Access::ComputeRW}}
      )
      .with_name("reduce reflected depth")
      .bind_compute_pipeline(render_context.pipeline("hiz"))
      .specialize_constant(1, extent.width)
      .specialize_constant(2, extent.height)
      // the nearest depth, and the first level is a copy of all of it
      .specialize_constant(3, 1_u32)
      .specialize_constant(4, 1_u32)
      .bind_buffer(0, 0, finished_groups)
      .bind_sampler(0, 1, render_context.sampler_handle(NearestSamplerClamped))
      .bind_image(0, 2, depth)
      .push_constants(PushConstants(DEPTH_LEVELS, groups_x * groups_y, glm::mat2(1.0f)));
  // the last level fills in for the ones that don't exist
  for (auto level = 0_u32; level < MAX_HIZ_LEVELS; level++) {
    pass.bind_image(0, 3 + level, module.mip(levels, std::min(level, DEPTH_LEVELS - 1)));
  }
  pass.dispatch(groups_x, groups_y).end_compute();
}

auto trace_reflections(
  gir::Module& module,
  RenderContext& render_context,
  ReflectionHistory& history,
  const GPU::SSSRSettings& settings,
  const Texture& blue_noise,
  gir::ValueId camera_buffer,
  const GBuffer& gbuffer,
  const SkyValues& sky,
  bool has_atmosphere,
  const ReflectionInputs& inputs
) -> ReflectionValues {
  ZoneScoped;

  const auto previous = import_history(module, history.images[history.last]);
  const auto current = import_history(module, history.images[1 - history.last]);
  if (!history.is_valid) {
    // nothing is where the sky is, so no pixel finds itself in there
    const auto black = gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f);
    module.clear(previous.depth_levels, black)
      .clear(previous.radiance, black)
      .clear(previous.variance, black)
      .clear(previous.sample_count, black)
      .clear(previous.roughness, black)
      .clear(previous.normal, black);
  }
  history.last = 1 - history.last;
  history.drawn_frame = render_context.num_frames;
  history.is_valid = true;

  const auto extent = module.image_info(inputs.depth).extent;
  const auto tiles_extent = gir::Extent3D{
    .width = (extent.width + TILE_SIZE - 1) / TILE_SIZE,
    .height = (extent.height + TILE_SIZE - 1) / TILE_SIZE,
    .depth = 1,
  };
  auto push = settings;
  push.render_size = {extent.width, extent.height};
  push.frame_index = static_cast<u32>(render_context.num_frames);

  const auto linear_clamped = render_context.sampler_handle(LinearSamplerClamped);
  const auto noise = module.import_image(blue_noise.image, blue_noise.access);
  auto ambient_occlusion = inputs.ambient_occlusion;
  if (ambient_occlusion == gir::ValueId::Invalid) {
    ambient_occlusion = create_image(module, gir::Format::R8Unorm, extent, "no ambient occlusion");
    module.clear(ambient_occlusion, gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f));
  }

  reduce_depth(module, render_context, inputs.depth, current.depth_levels);

  // what is smooth enough gets rays, and the rest looks its reflection up in the sky right away
  const auto work = ReflectionWork{
    .ray_counts = filled_buffer(module, gir::BufferUsage::Storage, glm::uvec4(0), "reflection ray counts"),
    .rays = create_list(module, static_cast<u64>(extent.width) * extent.height, "reflection rays"),
    .tiles = create_list(module, static_cast<u64>(tiles_extent.width) * tiles_extent.height, "reflection tiles"),
    .commands = create_list(module, 2 * sizeof(GPU::DispatchIndirectCommand) / sizeof(u32), "reflection commands"),
  };
  // the exposed light every ray found, and how far away that was
  const auto traced = create_image(module, gir::Format::RGBA16Float, extent, "traced reflections");
  const auto confidence = create_image(module, gir::Format::R8Unorm, extent, "reflection confidence");
  const auto specular_occlusion = create_image(module, gir::Format::R8Unorm, extent, "specular occlusion");
  auto classify = //
    module
      .begin_compute(
        {{camera_buffer, gir::Access::ComputeUniformRead},
         {inputs.depth, gir::Access::ComputeSampled},
         {gbuffer.normal, gir::Access::ComputeSampled},
         {gbuffer.metallic_roughness, gir::Access::ComputeSampled},
         {gbuffer.albedo, gir::Access::ComputeSampled},
         {ambient_occlusion, gir::Access::ComputeSampled},
         {work.ray_counts, gir::Access::ComputeRW},
         {work.rays, gir::Access::ComputeWrite},
         {work.tiles, gir::Access::ComputeWrite},
         {traced, gir::Access::ComputeWrite},
         {confidence, gir::Access::ComputeWrite},
         {current.roughness, gir::Access::ComputeWrite},
         {previous.variance, gir::Access::ComputeSampled},
         {current.normal, gir::Access::ComputeWrite},
         {current.radiance, gir::Access::ComputeWrite},
         {current.variance, gir::Access::ComputeWrite},
         {current.sample_count, gir::Access::ComputeWrite},
         {specular_occlusion, gir::Access::ComputeWrite},
         {inputs.exposure, gir::Access::ComputeUniformRead},
         {sky.cubemap, gir::Access::ComputeSampled}}
      )
      .with_name("classify reflections")
      .bind_compute_pipeline(render_context.pipeline(has_atmosphere ? "sssr_classify_sky" : "sssr_classify_ambient"))
      .bind_buffer(0, 0, camera_buffer)
      .bind_image(0, 1, inputs.depth)
      .bind_image(0, 2, gbuffer.normal)
      .bind_image(0, 3, gbuffer.metallic_roughness)
      .bind_image(0, 4, gbuffer.albedo)
      .bind_image(0, 5, ambient_occlusion)
      .bind_buffer(0, 6, work.ray_counts)
      .bind_buffer(0, 7, work.rays)
      .bind_buffer(0, 8, work.tiles)
      .bind_image(0, 9, traced)
      .bind_image(0, 10, confidence)
      .bind_image(0, 11, current.roughness)
      .bind_image(0, 12, previous.variance)
      .bind_image(0, 13, current.normal)
      .bind_image(0, 14, current.radiance)
      .bind_image(0, 15, current.variance)
      .bind_image(0, 16, current.sample_count)
      .bind_image(0, 17, specular_occlusion)
      .bind_buffer(0, 18, inputs.exposure);
  // the other pipeline has neither
  if (has_atmosphere) {
    classify.bind_sampler(0, 20, linear_clamped).bind_image(0, 21, sky.cubemap);
  }
  classify.push_constants(push).dispatch(tiles_extent.width, tiles_extent.height).end_compute();

  module //
    .begin_compute({{work.ray_counts, gir::Access::ComputeRW}, {work.commands, gir::Access::ComputeWrite}})
    .with_name("prepare reflection commands")
    .bind_compute_pipeline(render_context.pipeline("sssr_indirect_args"))
    .bind_buffer(0, 0, work.ray_counts)
    .bind_buffer(0, 1, work.commands)
    .dispatch(1)
    .end_compute();

  auto intersect = //
    module
      .begin_compute(
        {{camera_buffer, gir::Access::ComputeUniformRead},
         {inputs.color, gir::Access::ComputeSampled},
         {current.depth_levels, gir::Access::ComputeSampled},
         {gbuffer.normal, gir::Access::ComputeSampled},
         {current.roughness, gir::Access::ComputeSampled},
         {noise, gir::Access::ComputeSampled},
         {work.rays, gir::Access::ComputeRead},
         {work.ray_counts, gir::Access::ComputeRead},
         {work.commands, gir::Access::IndirectRead},
         {traced, gir::Access::ComputeRW},
         {confidence, gir::Access::ComputeRW},
         {specular_occlusion, gir::Access::ComputeSampled},
         {inputs.exposure, gir::Access::ComputeUniformRead},
         {sky.environment, gir::Access::ComputeRead},
         {sky.view, gir::Access::ComputeSampled}}
      )
      .with_name("trace reflections")
      .bind_compute_pipeline(render_context.pipeline(has_atmosphere ? "sssr_intersect_sky" : "sssr_intersect_ambient"))
      .bind_buffer(0, 0, camera_buffer)
      .bind_image(0, 1, inputs.color)
      .bind_image(0, 2, current.depth_levels)
      .bind_image(0, 3, gbuffer.normal)
      .bind_image(0, 4, current.roughness)
      .bind_image(0, 5, noise)
      .bind_buffer(0, 6, work.rays)
      .bind_buffer(0, 7, work.ray_counts)
      .bind_image(0, 8, traced)
      .bind_image(0, 9, confidence)
      .bind_image(0, 10, specular_occlusion)
      .bind_buffer(0, 11, inputs.exposure);
  if (has_atmosphere) {
    intersect.bind_sampler(0, 20, linear_clamped)
      .bind_image(0, 21, sky.view)
      .push_constant_address(0, sky.environment)
      .push_constants_at(sizeof(u64), push);
  } else {
    intersect.push_constants(push);
  }
  intersect.dispatch_indirect(work.commands, RAY_COMMAND).end_compute();

  // where the history of every pixel is, and how much it is worth
  const auto reprojected = create_image(module, gir::Format::RGBA16Float, extent, "reprojected reflections");
  const auto average = create_image(module, gir::Format::RGBA16Float, tiles_extent, "average reflections");
  // the tiles that aren't denoised have none, but the ones next to them blend it in
  module.clear(average, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f))
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {inputs.exposure, gir::Access::ComputeUniformRead},
       {inputs.depth, gir::Access::ComputeSampled},
       {previous.depth_levels, gir::Access::ComputeSampled},
       {current.roughness, gir::Access::ComputeSampled},
       {previous.roughness, gir::Access::ComputeSampled},
       {current.normal, gir::Access::ComputeSampled},
       {previous.normal, gir::Access::ComputeSampled},
       {traced, gir::Access::ComputeSampled},
       {previous.radiance, gir::Access::ComputeSampled},
       {gbuffer.velocity, gir::Access::ComputeSampled},
       {previous.variance, gir::Access::ComputeSampled},
       {previous.sample_count, gir::Access::ComputeSampled},
       {work.tiles, gir::Access::ComputeRead},
       {work.commands, gir::Access::IndirectRead},
       {reprojected, gir::Access::ComputeWrite},
       {average, gir::Access::ComputeRW},
       {current.variance, gir::Access::ComputeRW},
       {current.sample_count, gir::Access::ComputeRW}}
    )
    .with_name("reproject reflections")
    .bind_compute_pipeline(render_context.pipeline("sssr_reproject"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, inputs.exposure)
    .bind_image(0, 2, inputs.depth)
    .bind_image(0, 3, previous.depth_levels)
    .bind_image(0, 4, current.roughness)
    .bind_image(0, 5, previous.roughness)
    .bind_image(0, 6, current.normal)
    .bind_image(0, 7, previous.normal)
    .bind_image(0, 8, traced)
    .bind_image(0, 9, previous.radiance)
    .bind_image(0, 10, gbuffer.velocity)
    .bind_image(0, 11, previous.variance)
    .bind_image(0, 12, previous.sample_count)
    .bind_sampler(0, 13, linear_clamped)
    .bind_buffer(0, 14, work.tiles)
    .bind_image(0, 15, reprojected)
    .bind_image(0, 16, average)
    .bind_image(0, 17, current.variance)
    .bind_image(0, 18, current.sample_count)
    .push_constants(push)
    .dispatch_indirect(work.commands, TILE_COMMAND)
    .end_compute();

  // blurs what is noisy across surfaces that face the same way
  const auto filtered = create_image(module, gir::Format::RGBA16Float, extent, "filtered reflections");
  const auto filtered_variance = create_image(module, gir::Format::R16Float, extent, "filtered reflection variance");
  // the last pass looks at the pixels around every tile, even where nothing gets denoised
  module.copy_image(traced, filtered)
    .begin_compute(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {inputs.depth, gir::Access::ComputeSampled},
       {current.roughness, gir::Access::ComputeSampled},
       {current.normal, gir::Access::ComputeSampled},
       {traced, gir::Access::ComputeSampled},
       {current.variance, gir::Access::ComputeSampled},
       {average, gir::Access::ComputeSampled},
       {work.tiles, gir::Access::ComputeRead},
       {work.commands, gir::Access::IndirectRead},
       {filtered, gir::Access::ComputeRW},
       {filtered_variance, gir::Access::ComputeWrite}}
    )
    .with_name("filter reflections")
    .bind_compute_pipeline(render_context.pipeline("sssr_prefilter"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, inputs.depth)
    .bind_image(0, 2, current.roughness)
    .bind_image(0, 3, current.normal)
    .bind_image(0, 4, traced)
    .bind_image(0, 5, current.variance)
    .bind_image(0, 6, average)
    .bind_sampler(0, 7, linear_clamped)
    .bind_buffer(0, 8, work.tiles)
    .bind_image(0, 9, filtered)
    .bind_image(0, 10, filtered_variance)
    .push_constants(push)
    .dispatch_indirect(work.commands, TILE_COMMAND)
    .end_compute();

  module //
    .begin_compute(
      {{inputs.exposure, gir::Access::ComputeUniformRead},
       {current.roughness, gir::Access::ComputeSampled},
       {filtered, gir::Access::ComputeSampled},
       {filtered_variance, gir::Access::ComputeSampled},
       {current.sample_count, gir::Access::ComputeSampled},
       {reprojected, gir::Access::ComputeSampled},
       {average, gir::Access::ComputeSampled},
       {work.tiles, gir::Access::ComputeRead},
       {work.commands, gir::Access::IndirectRead},
       {current.radiance, gir::Access::ComputeRW},
       {current.variance, gir::Access::ComputeRW}}
    )
    .with_name("resolve reflections")
    .bind_compute_pipeline(render_context.pipeline("sssr_resolve_temporal"))
    .bind_buffer(0, 0, inputs.exposure)
    .bind_image(0, 1, current.roughness)
    .bind_image(0, 2, filtered)
    .bind_image(0, 3, filtered_variance)
    .bind_image(0, 4, current.sample_count)
    .bind_image(0, 5, reprojected)
    .bind_image(0, 6, average)
    .bind_sampler(0, 7, linear_clamped)
    .bind_buffer(0, 8, work.tiles)
    .bind_image(0, 9, current.radiance)
    .bind_image(0, 10, current.variance)
    .push_constants(push)
    .dispatch_indirect(work.commands, TILE_COMMAND)
    .end_compute();

  return {
    .settings = push,
    .radiance = current.radiance,
    .confidence = confidence,
    .variance = current.variance,
    .sample_count = current.sample_count,
    .depth_levels = current.depth_levels,
  };
}

auto draw_reflections(
  gir::Module& module,
  const RenderContext& render_context,
  const ReflectionValues& reflections,
  gir::ValueId camera_buffer,
  const GBuffer& gbuffer,
  const ReflectionInputs& inputs
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{inputs.color, gir::Access::ColorRW},
       {camera_buffer, gir::Access::FragmentUniformRead},
       {inputs.depth, gir::Access::FragmentSampled},
       {gbuffer.albedo, gir::Access::FragmentSampled},
       {gbuffer.normal, gir::Access::FragmentSampled},
       {gbuffer.metallic_roughness, gir::Access::FragmentSampled},
       {reflections.radiance, gir::Access::FragmentSampled}}
    )
    .with_name("draw reflections")
    .bind_graphics_pipeline(render_context.pipeline("sssr_composite"))
    .set_color_blend(0, ADDITIVE_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera_buffer)
    .bind_image(0, 1, inputs.depth)
    .bind_image(0, 2, gbuffer.albedo)
    .bind_image(0, 3, gbuffer.normal)
    .bind_image(0, 4, gbuffer.metallic_roughness)
    .bind_image(0, 5, reflections.radiance)
    .draw(3, 1)
    .end_rendering();
}

auto trace_refractor_reflections(
  gir::Module& module,
  const RenderContext& render_context,
  const ReflectionValues& reflections,
  const SceneValues& scene,
  const VisBuffer& refractors,
  gir::ValueId depth,
  gir::ValueId normal,
  gir::ValueId lighting
) -> gir::ValueId {
  ZoneScoped;

  const auto
    hits = create_image(module, gir::Format::RGBA16Uint, module.image_info(depth).extent, "refractor reflections");
  module.clear(hits, gir::ClearValue::color_u32({0, 0, 0, 0}))
    .begin_compute(
      {{scene.camera, gir::Access::ComputeUniformRead},
       {refractors.ids, gir::Access::ComputeSampled},
       {refractors.depth, gir::Access::ComputeSampled},
       {depth, gir::Access::ComputeSampled},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.skinned_vertices, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {refractors.meshlet_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.materials, gir::Access::ComputeRead},
       {reflections.depth_levels, gir::Access::ComputeSampled},
       {normal, gir::Access::ComputeSampled},
       {lighting, gir::Access::ComputeRead},
       {hits, gir::Access::ComputeRW}}
    )
    .with_name("trace refractor reflections")
    .bind_compute_pipeline(render_context.pipeline("sssr_refractor_trace"))
    .bind_buffer(0, 0, scene.camera)
    .bind_image(0, 1, refractors.ids)
    .bind_image(0, 2, refractors.depth)
    .bind_image(0, 3, depth)
    .bind_buffer(0, 4, scene.meshes)
    .bind_buffer(0, 5, scene.mesh_instances)
    .bind_buffer(0, 6, refractors.meshlet_instances)
    .bind_buffer(0, 7, scene.transforms)
    .bind_buffer(0, 8, scene.materials)
    .bind_image(0, 9, reflections.depth_levels)
    .bind_image(0, 10, normal)
    .bind_image(0, 11, hits)
    .push_constant_address(0, lighting)
    .push_constants_at(sizeof(u64), reflections.settings)
    .dispatch_invocations_per_pixel(hits)
    .end_compute();

  return hits;
}

auto draw_reflection_view(
  gir::Module& module,
  RenderContext& render_context,
  const ReflectionValues& reflections,
  gir::ValueId target,
  GPU::DebugView view
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {reflections.radiance, gir::Access::FragmentSampled},
       {reflections.confidence, gir::Access::FragmentSampled},
       {reflections.variance, gir::Access::FragmentSampled},
       {reflections.sample_count, gir::Access::FragmentSampled}}
    )
    .with_name("reflection view")
    .bind_graphics_pipeline(render_context.pipeline("sssr_debug"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerClamped))
    .bind_image(0, 1, reflections.radiance)
    .bind_image(0, 2, reflections.confidence)
    .bind_image(0, 3, reflections.variance)
    .bind_image(0, 4, reflections.sample_count)
    .push_constants(PushConstants(std::to_underlying(view)))
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
