#include "Scene/Terrain.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <gir/vulkan.hpp>
#include <span>

#include "Render/RenderContext.hpp"
#include "Utils/Log.hpp"

namespace ox {
static_assert(sizeof(GPU::TerrainGenerate) <= 128, "push constant blocks must fit the guaranteed 128 bytes");
static_assert(sizeof(GPU::TerrainBrushParams) <= 128, "push constant blocks must fit the guaranteed 128 bytes");

auto create_terrain_edit_maps(Terrain& terrain, const gir::Extent3D& extent) -> void {
  terrain.height_edit = Texture::create(
    {.format = gir::Format::R32Float,
     .extent = extent,
     .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage | gir::ImageUsage::TransferSrc}
  );
  terrain.splat_edit = Texture::create(
    {.format = gir::Format::RGBA8Unorm,
     .extent = extent,
     .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage | gir::ImageUsage::TransferSrc}
  );

  terrain.height_edit.set_name("terrain height edit");
  terrain.splat_edit.set_name("terrain splat edit");
}

auto terrain_collision_sample_count(u32 requested) -> u32 {
  return std::bit_ceil(std::clamp(requested, TERRAIN_COLLISION_MIN_SAMPLES, TERRAIN_COLLISION_MAX_SAMPLES));
}

static auto terrain_texel_size(gir::Format format) -> u64 { return format == gir::Format::R16Unorm ? 2 : 4; }

auto record_terrain_generate(
  gir::Module& module,
  const RenderContext& render_context,
  const TerrainMapValues& maps,
  const GPU::TerrainGenerate& settings,
  glm::uvec2 dispatch_texels
) -> void {
  ZoneScoped;

  module
    .begin_compute({
      {maps.heightmap, gir::Access::ComputeRW},
      {maps.ridgemap, gir::Access::ComputeRW},
      {maps.height_edit, gir::Access::ComputeSampled},
      {maps.region, gir::Access::ComputeRead},
      {maps.track, gir::Access::ComputeRead},
      {maps.track_points, gir::Access::ComputeRead},
      {maps.stamps, gir::Access::ComputeRead},
    })
    .with_name("terrain generate")
    .bind_compute_pipeline(render_context.pipeline("terrain_generate"))
    .bind_image(0, 0, maps.heightmap)
    .bind_image(0, 1, maps.ridgemap)
    .bind_image(0, 2, maps.height_edit)
    .bind_buffer(0, 3, maps.region)
    .bind_buffer(0, 4, maps.track)
    .bind_buffer(0, 5, maps.track_points)
    .bind_buffer(0, 6, maps.stamps)
    .push_constants(settings)
    .dispatch_invocations(dispatch_texels.x, dispatch_texels.y)
    .end_compute();
}

auto record_terrain_derive(
  gir::Module& module,
  const RenderContext& render_context,
  const TerrainMapValues& maps,
  const GPU::TerrainDerive& settings,
  glm::uvec2 dispatch_texels
) -> void {
  ZoneScoped;

  module
    .begin_compute({
      {maps.heightmap, gir::Access::ComputeSampled},
      {maps.ridgemap, gir::Access::ComputeSampled},
      {maps.normalmap, gir::Access::ComputeRW},
      {maps.splatmap, gir::Access::ComputeRW},
      {maps.splat_edit, gir::Access::ComputeRW},
      {maps.region, gir::Access::ComputeRead},
    })
    .with_name("terrain derive")
    .bind_compute_pipeline(render_context.pipeline("terrain_derive"))
    .bind_image(0, 0, maps.heightmap)
    .bind_image(0, 1, maps.ridgemap)
    .bind_image(0, 2, maps.normalmap)
    .bind_image(0, 3, maps.splatmap)
    .bind_image(0, 4, maps.splat_edit)
    .bind_buffer(0, 5, maps.region)
    .push_constants(settings)
    .dispatch_invocations(dispatch_texels.x, dispatch_texels.y)
    .end_compute();
}

auto record_terrain_minmax(
  gir::Module& module,
  const RenderContext& render_context,
  const TerrainMapValues& maps,
  const GPU::TerrainMinMax& settings,
  glm::uvec2 dispatch_patches
) -> void {
  ZoneScoped;

  module
    .begin_compute({
      {maps.heightmap, gir::Access::ComputeSampled},
      {maps.patch_minmax, gir::Access::ComputeRW},
      {maps.region, gir::Access::ComputeRead},
    })
    .with_name("terrain minmax")
    .bind_compute_pipeline(render_context.pipeline("terrain_minmax"))
    .bind_image(0, 0, maps.heightmap)
    .bind_image(0, 1, maps.patch_minmax)
    .bind_buffer(0, 2, maps.region)
    .push_constants(settings)
    .dispatch_invocations(dispatch_patches.x, dispatch_patches.y)
    .end_compute();
}

auto Terrain::create(this Terrain& self) -> std::expected<void, std::string> {
  ZoneScoped;

  if (self.resolution.x == 0 || self.resolution.y == 0) {
    return std::unexpected("terrain resolution must be non-zero");
  }
  if (self.patch_count.x == 0 || self.patch_count.y == 0) {
    return std::unexpected("terrain patch count must be non-zero");
  }

  // Brush edits are keyed to the texel grid, so they survive every parameter change except one that
  // moves the grid under them.
  const auto keep_edits = self.height_edit && self.splat_edit &&
                          self.height_edit.image.format == gir::Format::R32Float &&
                          self.height_edit.image.extent.width == self.resolution.x &&
                          self.height_edit.image.extent.height == self.resolution.y;
  auto height_edit = keep_edits ? std::move(self.height_edit) : Texture{};
  auto splat_edit = keep_edits ? std::move(self.splat_edit) : Texture{};

  self.destroy();

  const auto map_extent = gir::Extent3D{.width = self.resolution.x, .height = self.resolution.y, .depth = 1};
  self.heightmap = Texture::create({
    .format = gir::Format::R16Unorm,
    .extent = map_extent,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage | gir::ImageUsage::TransferSrc,
  });
  self.ridgemap = Texture::create({
    .format = gir::Format::R16Float,
    .extent = map_extent,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
  });
  self.normalmap = Texture::create({
    .format = gir::Format::RG16Float,
    .extent = map_extent,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
  });
  self.splatmap = Texture::create({
    .format = gir::Format::RGBA8Unorm,
    .extent = map_extent,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
  });
  self.patch_minmax = Texture::create({
    .format = gir::Format::RG16Unorm,
    .extent = {.width = self.patch_count.x, .height = self.patch_count.y, .depth = 1},
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
  });

  if (keep_edits) {
    self.height_edit = std::move(height_edit);
    self.splat_edit = std::move(splat_edit);
  } else {
    create_terrain_edit_maps(self, map_extent);
    self.edits_uninitialized = true;
  }

  if (
    !self.heightmap || !self.ridgemap || !self.normalmap || !self.splatmap || !self.patch_minmax || !self.height_edit ||
    !self.splat_edit
  ) {
    self.destroy();
    return std::unexpected("failed to allocate terrain maps");
  }

  self.heightmap.set_name("terrain heightmap");
  self.ridgemap.set_name("terrain ridgemap");
  self.normalmap.set_name("terrain normalmap");
  self.splatmap.set_name("terrain splatmap");
  self.patch_minmax.set_name("terrain patch minmax");

  return {};
}

auto Terrain::destroy(this Terrain& self) -> void {
  ZoneScoped;

  self.heightmap.destroy();
  self.ridgemap.destroy();
  self.normalmap.destroy();
  self.splatmap.destroy();
  self.patch_minmax.destroy();
  self.height_edit.destroy();
  self.splat_edit.destroy();
}

auto Terrain::clone_edits_from(this Terrain& self, const Terrain& src, RenderContext& render_context) -> void {
  ZoneScoped;

  if (src.edits_uninitialized || !src.height_edit || !src.splat_edit) {
    return;
  }

  const auto extent = src.height_edit.image.extent;
  const auto is_same_extent = self.height_edit && self.height_edit.image.extent.width == extent.width &&
                              self.height_edit.image.extent.height == extent.height;
  if (!self.height_edit || !self.splat_edit || !is_same_extent) {
    create_terrain_edit_maps(self, extent);
  }

  if (!self.height_edit || !self.splat_edit) {
    OX_LOG_ERROR("Failed to allocate terrain edit maps to clone into.");
    return;
  }

  auto module = render_context.begin_upload();
  if (!module) {
    return;
  }

  const auto copy_edit_map = [&module](const Texture& source_map, Texture& target_map) -> void {
    const auto source = module->import_image(source_map.image, source_map.access);
    const auto target = module->import_image(target_map.image, target_map.access);
    module->copy_image(source, target).export_to(source, source_map.access).export_to(target, gir::Access::ComputeRW);
    target_map.access = gir::Access::ComputeRW;
  };
  copy_edit_map(src.height_edit, self.height_edit);
  copy_edit_map(src.splat_edit, self.splat_edit);
  if (!render_context.end_upload(std::move(*module))) {
    OX_LOG_ERROR("Failed to copy terrain edit maps.");
    return;
  }

  self.edits_uninitialized = false;
}

static auto download_terrain_map(const Texture& map, RenderContext& render_context) -> std::vector<u8> {
  ZoneScoped;

  const auto& extent = map.image.extent;
  const auto texel_size = terrain_texel_size(map.image.format);
  auto downloaded = std::vector<u8>(static_cast<u64>(extent.width) * extent.height * extent.depth * texel_size);
  const auto readback = render_context.allocator().allocate_buffer({
    .size = downloaded.size(),
    .usage = gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuToCpu,
    .name = "terrain map readback",
  });
  if (!readback) {
    OX_LOG_ERROR("Failed to allocate a terrain map readback buffer ({}).", gir::to_string(readback.error()));
    return {};
  }

  OX_DEFER(&) { render_context.free(*readback); };

  auto module = render_context.begin_upload();
  if (!module) {
    return {};
  }

  const auto source = module->import_image(map.image, map.access);
  const auto target = module->import_buffer(*readback, gir::Access::None);
  module->copy_image_to_buffer(source, target).export_to(source, map.access).export_to(target, gir::Access::HostRead);
  if (!render_context.end_upload(std::move(*module)) || !readback->read(0, downloaded)) {
    OX_LOG_ERROR("Failed to read back a terrain map.");
    return {};
  }

  return downloaded;
}

auto Terrain::download_edits(this const Terrain& self, RenderContext& render_context) -> TerrainEdits {
  ZoneScoped;

  if (self.edits_uninitialized || !self.height_edit || !self.splat_edit) {
    return {};
  }

  const auto extent = self.height_edit.image.extent;

  return TerrainEdits{
    .resolution = {extent.width, extent.height},
    .height = download_terrain_map(self.height_edit, render_context),
    .splat = download_terrain_map(self.splat_edit, render_context),
  };
}

auto Terrain::upload_edits(this Terrain& self, const TerrainEdits& edits) -> void {
  ZoneScoped;

  if (edits.is_empty() || !self.height_edit || !self.splat_edit) {
    return;
  }

  const auto extent = self.height_edit.image.extent;
  if (edits.resolution.x != extent.width || edits.resolution.y != extent.height) {
    OX_LOG_WARN(
      "Terrain edits were authored at {}x{} but the terrain is {}x{}; discarding them.",
      edits.resolution.x,
      edits.resolution.y,
      extent.width,
      extent.height
    );
    return;
  }

  self.height_edit.upload(edits.height, gir::Access::ComputeRW);
  self.splat_edit.upload(edits.splat, gir::Access::ComputeRW);
  self.edits_uninitialized = false;
}

auto Terrain::bake(this Terrain& self, RenderContext& render_context) -> void {
  ZoneScoped;

  if (!self.is_baked()) {
    OX_LOG_ERROR("Terrain::bake called before Terrain::create.");
    return;
  }

  auto generate_settings = self.generate_settings;
  generate_settings.resolution = self.resolution;

  auto derive_settings = self.derive_settings;
  derive_settings.resolution = self.resolution;
  derive_settings.texel_world_size = self.texel_world_size();
  derive_settings.height_range = self.height_range.y - self.height_range.x;

  const auto minmax_settings = GPU::TerrainMinMax{
    .resolution = self.resolution,
    .patch_count = self.patch_count,
  };

  const auto region = GPU::TerrainRegion{};
  const auto track = self.track();
  // a buffer can't be empty, and the shader reads none of them below two points
  const auto no_track_points = std::array{GPU::TerrainTrackPoint{}};
  const auto track_points = self.track_points.empty() ? std::span<const GPU::TerrainTrackPoint>(no_track_points)
                                                      : std::span<const GPU::TerrainTrackPoint>(self.track_points);
  const auto no_stamps = std::array{GPU::TerrainStamp{}};
  const auto stamps = self.stamps.empty() ? std::span<const GPU::TerrainStamp>(no_stamps)
                                          : std::span<const GPU::TerrainStamp>(self.stamps);
  auto module = render_context.begin_upload();
  if (!module) {
    return;
  }

  const auto region_buffer = module->transient_buffer({
    .size = sizeof(region),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .name = "terrain region",
  });
  module->update_buffer(region_buffer, std::span(reinterpret_cast<const u8*>(&region), sizeof(region)));

  const auto track_buffer = module->transient_buffer({
    .size = sizeof(track),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .name = "terrain track",
  });
  module->update_buffer(track_buffer, std::span(reinterpret_cast<const u8*>(&track), sizeof(track)));

  const auto track_points_buffer = module->transient_buffer({
    .size = track_points.size_bytes(),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .name = "terrain track points",
  });
  module->update_buffer(
    track_points_buffer,
    std::span(reinterpret_cast<const u8*>(track_points.data()), track_points.size_bytes())
  );

  const auto stamps_buffer = module->transient_buffer({
    .size = stamps.size_bytes(),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .name = "terrain stamps",
  });
  module->update_buffer(stamps_buffer, std::span(reinterpret_cast<const u8*>(stamps.data()), stamps.size_bytes()));

  const auto maps = TerrainMapValues{
    .heightmap = module->import_image(self.heightmap.image, self.heightmap.access),
    .ridgemap = module->import_image(self.ridgemap.image, self.ridgemap.access),
    .normalmap = module->import_image(self.normalmap.image, self.normalmap.access),
    .splatmap = module->import_image(self.splatmap.image, self.splatmap.access),
    .patch_minmax = module->import_image(self.patch_minmax.image, self.patch_minmax.access),
    .height_edit = module->import_image(self.height_edit.image, self.height_edit.access),
    .splat_edit = module->import_image(self.splat_edit.image, self.splat_edit.access),
    .region = region_buffer,
    .track = track_buffer,
    .track_points = track_points_buffer,
    .stamps = stamps_buffer,
  };
  if (self.edits_uninitialized) {
    // alpha of the splat edits is how much a texel was painted, so it has to start at zero
    module->clear(maps.height_edit, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));
    module->clear(maps.splat_edit, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));
  }

  record_terrain_generate(*module, render_context, maps, generate_settings, self.resolution);
  record_terrain_derive(*module, render_context, maps, derive_settings, self.resolution);
  record_terrain_minmax(*module, render_context, maps, minmax_settings, self.patch_count);

  const auto leave_at = [&module](Texture& texture, gir::ValueId map, gir::Access rests_at) -> void {
    module->export_to(map, rests_at);
    texture.access = rests_at;
  };
  leave_at(self.heightmap, maps.heightmap, gir::Access::ComputeSampled);
  leave_at(self.ridgemap, maps.ridgemap, gir::Access::FragmentSampled);
  leave_at(self.normalmap, maps.normalmap, gir::Access::FragmentSampled);
  leave_at(self.splatmap, maps.splatmap, gir::Access::FragmentSampled);
  leave_at(self.patch_minmax, maps.patch_minmax, gir::Access::ComputeSampled);
  leave_at(self.height_edit, maps.height_edit, gir::Access::ComputeRW);
  leave_at(self.splat_edit, maps.splat_edit, gir::Access::ComputeRW);
  if (!render_context.end_upload(std::move(*module))) {
    OX_LOG_ERROR("Failed to bake terrain.");
    return;
  }

  self.edits_uninitialized = false;
}

auto Terrain::download_collision_heights(this Terrain& self, RenderContext& render_context) -> void {
  ZoneScoped;

  self.collision_heights.clear();
  self.collision_sample_count = 0;

  if (!self.is_baked()) {
    return;
  }

  const auto extent = self.heightmap.image.extent;
  const auto downloaded = download_terrain_map(self.heightmap, render_context);
  if (downloaded.size() < static_cast<usize>(extent.width) * extent.height * sizeof(u16)) {
    return;
  }

  const auto* texels = reinterpret_cast<const u16*>(downloaded.data());

  const auto sample_count = terrain_collision_sample_count(self.collision_resolution);
  const auto width = static_cast<i32>(extent.width);
  const auto height = static_cast<i32>(extent.height);

  const auto texel = [texels, width, height](i32 x, i32 y) -> f32 {
    const auto cx = std::clamp(x, 0, width - 1);
    const auto cy = std::clamp(y, 0, height - 1);
    return static_cast<f32>(texels[static_cast<usize>(cy) * static_cast<usize>(width) + static_cast<usize>(cx)]) /
           65535.0f;
  };

  self.collision_heights.resize(static_cast<usize>(sample_count) * sample_count);
  self.collision_sample_count = sample_count;

  const auto base = self.base_height();
  const auto scale = self.height_scale();
  const auto map_size = glm::vec2(extent.width, extent.height);
  const auto inv_last_sample = 1.0f / static_cast<f32>(sample_count - 1);

  for (auto y = 0_u32; y < sample_count; y++) {
    for (auto x = 0_u32; x < sample_count; x++) {
      const auto uv = glm::vec2(x, y) * inv_last_sample;
      const auto coord = uv * map_size - 0.5f;
      const auto lo = glm::ivec2(glm::floor(coord));
      const auto frac = coord - glm::vec2(lo);

      const auto top = glm::mix(texel(lo.x, lo.y), texel(lo.x + 1, lo.y), frac.x);
      const auto bottom = glm::mix(texel(lo.x, lo.y + 1), texel(lo.x + 1, lo.y + 1), frac.x);

      self.collision_heights[static_cast<usize>(y) * sample_count + x] = base + glm::mix(top, bottom, frac.y) * scale;
    }
  }
}
} // namespace ox
