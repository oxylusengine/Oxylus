#include "Render/Passes/Shadows.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <bit>
#include <cmath>
#include <gir/gir.hpp>
#include <glm/gtc/matrix_transform.hpp>
#include <limits>
#include <tuple>
#include <utility>

#include "Core/App.hpp"
#include "Memory/Stack.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
constexpr static auto CLIPMAP_COUNT = GPU::VSM_MAX_DIRECTIONAL_CLIPMAP_COUNT;
constexpr static auto LAYER_COUNT = GPU::VSM_POINT_SPOT_LAYER_COUNT;
constexpr static auto PAGE_COUNT = GPU::VSM_PHYSICAL_PAGE_COUNT;
constexpr static auto SUN_TABLE_SIZE = static_cast<u32>(GPU::VSM_DIRECTIONAL_PAGE_TABLE_SIZE);
constexpr static auto POINT_SPOT_TABLE_SIZE = static_cast<u32>(GPU::VSM_POINT_SPOT_PAGE_TABLE_SIZE);
constexpr static auto MIP_COUNT = static_cast<u32>(GPU::VSM_POINT_SPOT_MIP_COUNT);
constexpr static auto PHYSICAL_SIZE = static_cast<u32>(GPU::VSM_PHYSICAL_PAGE_TABLE_SIZE);
constexpr static auto SUN_VIRTUAL_SIZE = SUN_TABLE_SIZE * static_cast<u32>(GPU::VSM_PAGE_SIZE);
constexpr static auto SUN_HPB_LEVELS = static_cast<u32>(std::bit_width(SUN_TABLE_SIZE));
constexpr static auto POINT_SPOT_HPB_LEVELS = static_cast<u32>(std::bit_width(POINT_SPOT_TABLE_SIZE));
// a frame that needs more pages than this gets the rest in the next ones
constexpr static auto MAX_PAGE_REQUESTS = PAGE_COUNT * 2;

// a texel rect per page of the sun, and per clipmap the bounds of its dirty pages and of each tile of them
constexpr static auto PAGE_RECT_WORDS = CLIPMAP_COUNT * SUN_TABLE_SIZE * SUN_TABLE_SIZE * 4;
constexpr static auto DIRTY_TILE_WORDS = CLIPMAP_COUNT *
                                         (6 + GPU::VSM_DIRTY_TILES_PER_SIDE * GPU::VSM_DIRTY_TILES_PER_SIDE * 4);

// casters further than this from the origin, along the direction of the sun, cast no shadow
constexpr static auto MAX_SUN_SHADOW_DISTANCE = 1000.0f;
constexpr static auto POINT_SPOT_NEAR = 0.05f;
// past 90 degrees, so that filtering near the edge of a face stays on it
constexpr static auto POINT_FACE_FOV = glm::radians(95.0f);
// CULLING_MESH_COUNT in defines.slang
constexpr static auto CULL_MESHES_GROUP_SIZE = 64_u32;
// what every device can dispatch along one axis, and each changed caster is one group of it
constexpr static auto MAX_CHANGED_CASTERS = 65535_sz;

static_assert(GPU::VSM_PAGE_SIZE * GPU::VSM_POINT_SPOT_PAGE_TABLE_SIZE == GPU::VSM_POINT_SPOT_VIRTUAL_SIZE);
static_assert(GPU::VSM_DIRTY_TILE_PAGES * GPU::VSM_DIRTY_TILES_PER_SIDE == GPU::VSM_DIRECTIONAL_PAGE_TABLE_SIZE);
static_assert((PHYSICAL_SIZE / GPU::VSM_PAGE_SIZE) * (PHYSICAL_SIZE / GPU::VSM_PAGE_SIZE) == PAGE_COUNT);
static_assert(MIP_COUNT <= POINT_SPOT_HPB_LEVELS);

// cube face order {+X, -X, +Y, -Y, +Z, -Z}, has to match `vsm_point_face_index` in rmvsm.slang
constexpr static auto POINT_FACE_DIRECTIONS = std::array{
  glm::vec3(1.0f, 0.0f, 0.0f),
  glm::vec3(-1.0f, 0.0f, 0.0f),
  glm::vec3(0.0f, 1.0f, 0.0f),
  glm::vec3(0.0f, -1.0f, 0.0f),
  glm::vec3(0.0f, 0.0f, 1.0f),
  glm::vec3(0.0f, 0.0f, -1.0f),
};
constexpr static auto POINT_FACE_UPS = std::array{
  glm::vec3(0.0f, 0.0f, 1.0f),
  glm::vec3(0.0f, 0.0f, 1.0f),
  glm::vec3(0.0f, 0.0f, 1.0f),
  glm::vec3(0.0f, 0.0f, 1.0f),
  glm::vec3(0.0f, 1.0f, 0.0f),
  glm::vec3(0.0f, 1.0f, 0.0f),
};

using PassAccesses = ankerl::svector<gir::ResourceAccess, 24>;

// everything a frame gives memory to pages with
struct PageAllocator {
  // a GPU::VSMPageAllocator, which shaders reach the lists below through
  gir::ValueId state = gir::ValueId::Invalid;
  gir::ValueId requests = gir::ValueId::Invalid;
  gir::ValueId dirty_coords = gir::ValueId::Invalid;
  gir::ValueId dirty_rects = gir::ValueId::Invalid;
  gir::ValueId free_pages = gir::ValueId::Invalid;
  gir::ValueId evictable_pages = gir::ValueId::Invalid;
  gir::ValueId owners = gir::ValueId::Invalid;
  // clears every dirty page
  gir::ValueId clear_command = gir::ValueId::Invalid;
};

struct SunValues {
  GPU::VSMContext context = {};
  // sees all of the largest clipmap
  GPU::CullCamera cull_camera = {};
  gir::ValueId pages = gir::ValueId::Invalid;
  gir::ValueId clipmaps = gir::ValueId::Invalid;
  // how many pages each clipmap moved since the last frame
  gir::ValueId scroll_deltas = gir::ValueId::Invalid;
  // the part of every page that a caster moved in
  gir::ValueId page_rects = gir::ValueId::Invalid;
  gir::ValueId dirty_clipmaps = gir::ValueId::Invalid;
  gir::ValueId dirty_tiles = gir::ValueId::Invalid;
};

struct PointSpotValues {
  GPU::VSMPointSpotContext context = {};
  gir::ValueId pages = gir::ValueId::Invalid;
  std::array<gir::ValueId, MIP_COUNT> mips = {};
  gir::ValueId views = gir::ValueId::Invalid;
  // a bit per mip that has dirty pages
  gir::ValueId dirty_layers = gir::ValueId::Invalid;
  // a bit per mip that there was no room for all casters of
  gir::ValueId incomplete_layers = gir::ValueId::Invalid;
};

// the casters whose old and new place has to be drawn again
struct ChangedCasters {
  gir::ValueId dirty_instances = gir::ValueId::Invalid;
  gir::ValueId removed_bounds = gir::ValueId::Invalid;
  u32 dirty_count = 0;
  u32 removed_count = 0;
};

static auto zeroed_buffer(gir::Module& module, u64 size, std::string_view name) -> gir::ValueId {
  const auto buffer = module.transient_buffer({
    .size = size,
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::Indirect | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  module.fill_buffer(buffer, 0);

  return buffer;
}

// the shaders bind every mip on its own
static auto with_mips(PassAccesses accesses, const PointSpotValues& pointspot, gir::Access access) -> PassAccesses {
  for (const auto mip : pointspot.mips) {
    accesses.push_back({mip, access});
  }

  return accesses;
}

// the lists are only reached through their addresses, so nothing but the pass itself can tell that it uses them
static auto with_page_lists(PassAccesses accesses, const PageAllocator& allocator, gir::Access access) -> PassAccesses {
  for (const auto list : {
         allocator.requests,
         allocator.dirty_coords,
         allocator.dirty_rects,
         allocator.free_pages,
         allocator.evictable_pages,
       }) {
    accesses.push_back({list, access});
  }

  return accesses;
}

auto ShadowMaps::create(this ShadowMaps& self) -> bool {
  ZoneScoped;

  const auto has_buffers = !self.page_owners.is_null() && !self.mip_bias.is_null();
  if (self.sun_pages && self.pointspot_pages && self.physical_pages && has_buffers) {
    return true;
  }

  // a part of them that there was memory for is of no use on its own
  self.destroy();

  constexpr auto USAGE = gir::ImageUsage::Sampled | gir::ImageUsage::Storage;
  self.sun_pages = Texture::create({
    .format = gir::Format::R32Uint,
    .extent = {SUN_TABLE_SIZE, SUN_TABLE_SIZE, 1},
    .layer_count = CLIPMAP_COUNT,
    .usage = USAGE,
    .view_type = gir::ImageViewType::e2DArray,
  });
  self.pointspot_pages = Texture::create({
    .format = gir::Format::R32Uint,
    .extent = {POINT_SPOT_TABLE_SIZE, POINT_SPOT_TABLE_SIZE, 1},
    .layer_count = LAYER_COUNT,
    .level_count = MIP_COUNT,
    .usage = USAGE,
    .view_type = gir::ImageViewType::e2DArray,
  });
  // drawn as uint, because only those have an atomic minimum everywhere
  self.physical_pages = Texture::create({
    .format = gir::Format::R32Float,
    .extent = {PHYSICAL_SIZE, PHYSICAL_SIZE, 1},
    .image_flags = gir::ImageFlags::MutableFormat,
    .usage = USAGE,
  });
  const auto allocator = App::get_rendercontext().allocator();
  self.page_owners = allocator
                       .allocate_buffer({
                         .size = PAGE_COUNT * sizeof(u32),
                         .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
                         .location = gir::MemoryLocation::GpuOnly,
                         .name = "shadow page owners",
                       })
                       .value_or(gir::Buffer{});
  // written once from here and only by the GPU after
  self.mip_bias = allocator
                    .allocate_buffer({
                      .size = sizeof(GPU::VSMMipBias),
                      .usage = gir::BufferUsage::Storage,
                      .location = gir::MemoryLocation::CpuToGpu,
                      .name = "point and spot shadow mip bias",
                    })
                    .value_or(gir::Buffer{});
  const auto has_images = self.sun_pages && self.pointspot_pages && self.physical_pages;
  if (
    !has_images || self.page_owners.is_null() || self.mip_bias.is_null() ||
    !self.mip_bias.write(0, gir::bytes_of(GPU::VSMMipBias{}))
  ) {
    self.destroy();
    return false;
  }

  self.sun_pages.clear(
    gir::ClearValue::color_u32({0, 0, 0, 0}),
    gir::Access::ComputeSampled | gir::Access::FragmentSampled
  );
  self.pointspot_pages.clear(
    gir::ClearValue::color_u32({0, 0, 0, 0}),
    gir::Access::ComputeSampled | gir::Access::FragmentSampled
  );
  self.physical_pages.clear(
    gir::ClearValue::color(1.0f, 1.0f, 1.0f, 1.0f),
    gir::Access::ComputeSampled | gir::Access::FragmentSampled
  );

  return true;
}

auto ShadowMaps::destroy(this ShadowMaps& self) -> void {
  ZoneScoped;

  self.sun_pages = {};
  self.pointspot_pages = {};
  self.physical_pages = {};
  App::get_rendercontext().free(self.page_owners);
  self.page_owners = {};
  App::get_rendercontext().free(self.mip_bias);
  self.mip_bias = {};
  self.is_stale = true;
}

// returns a bit for every slot whose pages were drawn for something else
static auto assign_slots_to(SceneLighting& lighting, GPU::LightKind kind, std::span<ShadowSlot> slots) -> u64 {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& lights = lighting.lights;
  const auto& casters = lighting.shadow_casters;

  // not how close the camera is, or a light would lose its pages by looking away from it
  const auto priority_of = [&lights](u32 light_index) -> f32 {
    const auto& light = lights[light_index];
    return light.range * std::sqrt(std::max(light.intensity, 0.0f));
  };
  const auto candidates = stack.alloc<u32>(lights.size());
  auto candidate_count = 0_sz;
  for (auto i = 0_u32; i < lights.size(); i++) {
    // one that reaches everywhere has no volume to put a shadow map around
    if (casters[i] != 0 && lights[i].kind == kind && priority_of(i) > 0.0f) {
      candidates[candidate_count++] = i;
    }
  }

  auto chosen = candidates.first(candidate_count);
  std::ranges::sort(chosen, {}, [&priority_of, &casters](u32 light_index) -> std::tuple<f32, u64> {
    return {-priority_of(light_index), casters[light_index]};
  });
  chosen = chosen.first(std::min(chosen.size(), slots.size()));

  // a light keeps the slot it has, its pages are still good
  auto taken = 0_u64;
  for (const auto light_index : chosen) {
    const auto slot = std::ranges::find(slots, casters[light_index], &ShadowSlot::entity);
    if (slot != slots.end()) {
      const auto slot_index = static_cast<i32>(slot - slots.begin());
      lights[light_index].shadow_map_index = slot_index;
      taken |= 1_u64 << slot_index;
    }
  }

  auto moved = 0_u64;
  for (const auto light_index : chosen) {
    auto& light = lights[light_index];
    if (light.shadow_map_index < 0) {
      light.shadow_map_index = std::countr_one(taken);
      taken |= 1_u64 << light.shadow_map_index;
    }

    const auto current = ShadowSlot{
      .entity = casters[light_index],
      .position = light.position,
      .direction = light.direction,
      .range = light.range,
      .outer_cone_angle = light.outer_cone_angle,
    };
    auto& slot = slots[light.shadow_map_index];
    if (slot != current) {
      slot = current;
      moved |= 1_u64 << light.shadow_map_index;
    }
  }

  for (auto i = 0_sz; i < slots.size(); i++) {
    if ((taken >> i & 1) == 0) {
      slots[i] = {};
    }
  }

  return moved;
}

auto ShadowMaps::assign_slots(this ShadowMaps& self, SceneLighting& lighting) -> void {
  ZoneScoped;

  static_assert(GPU::MAX_SHADOW_POINT_LIGHTS <= 64 && GPU::MAX_SHADOW_SPOT_LIGHTS <= 64);
  self.moved_point_slots |= assign_slots_to(lighting, GPU::LightKind::Point, self.point_slots);
  self.moved_spot_slots |= assign_slots_to(lighting, GPU::LightKind::Spot, self.spot_slots);
}

auto ShadowMaps::set_changes(
  this ShadowMaps& self, std::span<const u32> dirty_instances, std::span<const GPU::MeshBounds> removed_bounds
) -> void {
  ZoneScoped;

  // the last ones were never drawn, and where those casters were before is forgotten by now
  const auto is_missed = !self.dirty_mesh_instances.empty() || !self.removed_mesh_bounds.empty();
  const auto is_too_many = dirty_instances.size() > MAX_CHANGED_CASTERS || removed_bounds.size() > MAX_CHANGED_CASTERS;
  self.is_stale |= is_missed || is_too_many;
  self.dirty_mesh_instances.assign(dirty_instances.begin(), dirty_instances.end());
  self.removed_mesh_bounds.assign(removed_bounds.begin(), removed_bounds.end());
}

static auto to_pointspot_views(std::span<const GPU::Light> lights, std::span<GPU::VSMPointSpotView> views) -> void {
  ZoneScoped;

  for (auto light_index = 0_u32; light_index < lights.size(); light_index++) {
    const auto& light = lights[light_index];
    if (light.shadow_map_index < 0) {
      continue;
    }

    const auto is_spot = light.kind == GPU::LightKind::Spot;
    const auto fov = is_spot ? glm::clamp(light.outer_cone_angle * 2.0f, glm::radians(1.0f), glm::radians(170.0f))
                             : POINT_FACE_FOV;
    auto projection = glm::perspectiveRH_ZO(fov, 1.0f, POINT_SPOT_NEAR, light.range);
    projection[1][1] *= -1.0f;

    const auto to_view = [&light, &projection, fov, light_index](glm::vec3 direction, glm::vec3 up) {
      return GPU::VSMPointSpotView{
        .projection_view = projection * glm::lookAtRH(light.position, light.position + direction, up),
        .light_position = light.position,
        .range = light.range,
        .light_index = light_index,
        .z_near = POINT_SPOT_NEAR,
        .texel_world_scale = std::tan(fov * 0.5f),
      };
    };
    if (is_spot) {
      const auto is_vertical = 1.0f - std::abs(light.direction.y) < 1e-5f;
      const auto up = is_vertical ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
      views[GPU::VSM_SPOT_LAYER_OFFSET + light.shadow_map_index] = to_view(light.direction, up);
      continue;
    }

    for (auto face = 0_sz; face < POINT_FACE_DIRECTIONS.size(); face++) {
      views[light.shadow_map_index * 6 + face] = to_view(POINT_FACE_DIRECTIONS[face], POINT_FACE_UPS[face]);
    }
  }
}

// the matrices don't move with the camera, only which pages of the endless plane they look at do. So a page that stays
// in view is the same page in every frame, and keeps what was drawn into it
static auto to_clipmaps(
  const SunShadow& shadow, glm::vec3 sun_direction, glm::vec3 camera_position, std::span<GPU::VirtualClipmap> clipmaps
) -> void {
  ZoneScoped;

  const auto is_vertical = 1.0f - std::abs(sun_direction.y) < 1e-5f;
  const auto up = is_vertical ? glm::vec3(0.0f, 0.0f, 1.0f) : glm::vec3(0.0f, 1.0f, 0.0f);
  const auto view = glm::lookAtRH(glm::vec3(0.0f), -sun_direction, up);
  for (auto i = 0_sz; i < clipmaps.size(); i++) {
    const auto half_width = shadow.first_clipmap_width * static_cast<f32>(1_u32 << i);
    auto projection = glm::orthoRH_ZO(
      -half_width,
      half_width,
      -half_width,
      half_width,
      -MAX_SUN_SHADOW_DISTANCE,
      MAX_SUN_SHADOW_DISTANCE
    );
    projection[1][1] *= -1.0f;

    constexpr auto TABLE_SIZE = static_cast<f32>(SUN_TABLE_SIZE);
    const auto center = glm::vec2(projection * view * glm::vec4(camera_position, 1.0f));
    const auto page_offset = glm::ivec2(center * 0.5f * TABLE_SIZE);
    const auto shift = glm::vec3(-glm::vec2(page_offset) / TABLE_SIZE * 2.0f, 0.0f);
    clipmaps[i] = GPU::VirtualClipmap{
      .projection_view_mat = glm::translate(glm::mat4(1.0f), shift) * projection * view,
      .page_offset = page_offset,
      .z_near = -MAX_SUN_SHADOW_DISTANCE,
    };
  }
}

static auto create_page_allocator(gir::Module& module, const RenderContext& render_context, gir::ValueId owners)
  -> PageAllocator {
  ZoneScoped;

  const auto create_list = [&module](u64 count, u64 element_size, std::string_view name) -> gir::ValueId {
    return module.transient_buffer({
      .size = count * element_size,
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = name,
    });
  };
  const auto allocator = PageAllocator{
    .state = module.transient_buffer({
      .size = sizeof(GPU::VSMPageAllocator),
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::Uniform | gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "shadow page allocator",
    }),
    .requests = create_list(MAX_PAGE_REQUESTS, sizeof(GPU::VSMAllocRequest), "shadow page requests"),
    .dirty_coords = create_list(PAGE_COUNT, sizeof(glm::uvec2), "dirty shadow pages"),
    .dirty_rects = create_list(PAGE_COUNT, sizeof(u32), "dirty shadow page rects"),
    .free_pages = create_list(PAGE_COUNT, sizeof(u32), "free shadow pages"),
    .evictable_pages = create_list(PAGE_COUNT, sizeof(u32), "evictable shadow pages"),
    .owners = owners,
    .clear_command = filled_buffer(
      module,
      gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
      GPU::DispatchIndirectCommand{.x = GPU::VSM_PAGE_SIZE / 16, .y = GPU::VSM_PAGE_SIZE / 16, .z = 0},
      "clear shadow pages command"
    ),
  };

  // the lists only have an address once the frame gave them memory
  module //
    .begin_compute(with_page_lists({{allocator.state, gir::Access::CopyWrite}}, allocator, gir::Access::CopyRead))
    .with_name("write shadow page allocator")
    .record([&render_context, allocator](gir::Recorder& recorder) -> void {
      const auto address_of = [&render_context, &recorder](gir::ValueId list) -> u64 {
        return render_context.device_address(recorder.buffer(list).value_or(gir::Buffer{}));
      };
      const auto state = recorder.buffer(allocator.state);
      if (!state) {
        return;
      }

      recorder.update_buffer(
        *state,
        gir::bytes_of(
          GPU::VSMPageAllocator{
            .request_capacity = MAX_PAGE_REQUESTS,
            .requests = address_of(allocator.requests),
            .dirty_physical_page_coords = address_of(allocator.dirty_coords),
            .free_page_list = address_of(allocator.free_pages),
            .evictable_page_list = address_of(allocator.evictable_pages),
            .dirty_physical_page_rects = address_of(allocator.dirty_rects),
          }
        )
      );
    })
    .end_compute();

  return allocator;
}

static auto create_sun_values(
  gir::Module& module,
  ShadowMaps& maps,
  const SceneLighting& lighting,
  const SceneValues& scene,
  gir::ValueId pages,
  glm::vec3 camera_position,
  glm::ivec2 depth_extent,
  bool is_cleared
) -> SunValues {
  ZoneScoped;

  auto clipmaps = std::array<GPU::VirtualClipmap, CLIPMAP_COUNT>{};
  to_clipmaps(*lighting.sun_shadow, lighting.sun->direction, camera_position, clipmaps);

  // the rows and columns that scrolled into view hold what was drawn on the other side of the clipmap
  auto scroll_deltas = std::array<glm::ivec2, CLIPMAP_COUNT>{};
  for (auto i = 0_sz; i < CLIPMAP_COUNT; i++) {
    scroll_deltas[i] = is_cleared ? glm::ivec2(0) : clipmaps[i].page_offset - maps.clipmap_offsets[i];
    maps.clipmap_offsets[i] = clipmaps[i].page_offset;
  }

  return {
    .context =
      {
        .page_size = GPU::VSM_PAGE_SIZE,
        .page_table_size = GPU::VSM_DIRECTIONAL_PAGE_TABLE_SIZE,
        .physcial_page_table_size = GPU::VSM_PHYSICAL_PAGE_TABLE_SIZE,
        .clipmap_count = CLIPMAP_COUNT,
        .depth_extent = depth_extent,
        .first_clipmap_width = lighting.sun_shadow->first_clipmap_width,
        .clipmap_selection_bias = lighting.sun_shadow->clipmap_selection_bias,
        .virtual_extent = static_cast<f32>(SUN_VIRTUAL_SIZE),
        .z_length = MAX_SUN_SHADOW_DISTANCE * 2.0f,
        .directional_light_dir = lighting.sun->direction,
      },
    .cull_camera =
      {
        .projection_view = clipmaps.back().projection_view_mat,
        // the way it looks, there is no place it looks from
        .position = -lighting.sun->direction,
        .near_clip = clipmaps.back().z_near,
        .mesh_instance_count = scene.mesh_instance_count,
        .meshlet_instance_capacity = scene.max_meshlet_instance_count,
      },
    .pages = pages,
    .clipmaps = uploaded_buffer<GPU::VirtualClipmap>(module, clipmaps, "sun clipmaps"),
    .scroll_deltas = uploaded_buffer<glm::ivec2>(module, scroll_deltas, "sun clipmap scroll deltas"),
    .page_rects = zeroed_buffer(module, PAGE_RECT_WORDS * sizeof(u32), "changed sun page rects"),
    .dirty_clipmaps = zeroed_buffer(module, CLIPMAP_COUNT * sizeof(u32), "dirty sun clipmaps"),
    .dirty_tiles = zeroed_buffer(module, DIRTY_TILE_WORDS * sizeof(u32), "dirty sun tiles"),
  };
}

static auto create_pointspot_values(
  gir::Module& module,
  const ShadowMaps& maps,
  const SceneLighting& lighting,
  const SceneValues& scene,
  gir::ValueId pages,
  glm::ivec2 depth_extent
) -> PointSpotValues {
  ZoneScoped;
  memory::ScopedStack stack;

  // one past the last slot that is taken
  const auto count_slots = [](std::span<const ShadowSlot> slots) -> u32 {
    auto count = slots.size();
    while (count != 0 && slots[count - 1].entity == 0) {
      count--;
    }

    return static_cast<u32>(count);
  };

  const auto views = stack.alloc<GPU::VSMPointSpotView>(LAYER_COUNT);
  std::ranges::fill(views, GPU::VSMPointSpotView{});
  to_pointspot_views(lighting.lights, views);

  auto pointspot = PointSpotValues{
    .context =
      {
        .layer_count = LAYER_COUNT,
        .mesh_instance_count = scene.mesh_instance_count,
        .depth_extent = depth_extent,
        .shadow_point_light_count = count_slots(maps.point_slots),
        .shadow_spot_light_count = count_slots(maps.spot_slots),
      },
    .pages = pages,
    .views = uploaded_buffer<GPU::VSMPointSpotView>(module, views, "point and spot shadow views"),
    .dirty_layers = zeroed_buffer(module, LAYER_COUNT * sizeof(u32), "dirty point and spot layers"),
    .incomplete_layers = zeroed_buffer(module, LAYER_COUNT * sizeof(u32), "incomplete point and spot layers"),
  };
  for (auto mip = 0_u32; mip < MIP_COUNT; mip++) {
    pointspot.mips[mip] = module.mip(pages, mip);
  }

  return pointspot;
}

// makes every page of the sun invisible and older, and drops the ones whose place now shows another part of the world
// or that a caster moved in
static auto invalidate_sun_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const SunValues& sun,
  const SceneValues& scene,
  const ChangedCasters& changed
) -> void {
  ZoneScoped;

  module //
    .begin_compute(
      {{sun.pages, gir::Access::ComputeRW},
       {sun.clipmaps, gir::Access::ComputeRead},
       {sun.scroll_deltas, gir::Access::ComputeRead}}
    )
    .with_name("reset sun pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_reset_page_visibility"))
    .bind_image(0, 0, sun.pages)
    .bind_buffer(0, 1, sun.clipmaps)
    .bind_buffer(0, 2, sun.scroll_deltas)
    .push_constants(sun.context)
    .dispatch_invocations(SUN_TABLE_SIZE, SUN_TABLE_SIZE, CLIPMAP_COUNT)
    .end_compute();

  if (changed.dirty_count != 0) {
    module //
      .begin_compute(
        {{sun.pages, gir::Access::ComputeRW},
         {changed.dirty_instances, gir::Access::ComputeRead},
         {scene.mesh_instances, gir::Access::ComputeRead},
         {scene.meshes, gir::Access::ComputeRead},
         {scene.transforms, gir::Access::ComputeRead},
         {sun.clipmaps, gir::Access::ComputeRead},
         {scene.previous_transforms, gir::Access::ComputeRead},
         {sun.page_rects, gir::Access::ComputeRW}}
      )
      .with_name("invalidate sun pages of moved casters")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_invalidate_pages"))
      .bind_image(0, 0, sun.pages)
      .bind_buffer(0, 1, changed.dirty_instances)
      .bind_buffer(0, 2, scene.mesh_instances)
      .bind_buffer(0, 3, scene.meshes)
      .bind_buffer(0, 4, scene.transforms)
      .bind_buffer(0, 5, sun.clipmaps)
      .bind_buffer(0, 6, scene.previous_transforms)
      .bind_buffer(0, 8, sun.page_rects)
      .push_constants(sun.context)
      .dispatch_invocations(changed.dirty_count, SUN_TABLE_SIZE, CLIPMAP_COUNT)
      .end_compute();
  }

  if (changed.removed_count != 0) {
    module //
      .begin_compute(
        {{sun.pages, gir::Access::ComputeRW},
         {sun.clipmaps, gir::Access::ComputeRead},
         {changed.removed_bounds, gir::Access::ComputeRead},
         {sun.page_rects, gir::Access::ComputeRW}}
      )
      .with_name("invalidate sun pages of removed casters")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_invalidate_pages_bounds"))
      .bind_image(0, 0, sun.pages)
      .bind_buffer(0, 5, sun.clipmaps)
      .bind_buffer(0, 7, changed.removed_bounds)
      .bind_buffer(0, 8, sun.page_rects)
      .push_constants(sun.context)
      .dispatch_invocations(changed.removed_count, SUN_TABLE_SIZE, CLIPMAP_COUNT)
      .end_compute();
  }
}

static auto invalidate_pointspot_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const ShadowMaps& maps,
  const PointSpotValues& pointspot,
  const SceneValues& scene,
  const ChangedCasters& changed
) -> void {
  ZoneScoped;

  const auto to_words = [](u64 mask) -> glm::uvec2 {
    return {static_cast<u32>(mask), static_cast<u32>(mask >> 32)};
  };
  module //
    .begin_compute(with_mips({}, pointspot, gir::Access::ComputeRW))
    .with_name("reset point and spot pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_reset_page_visibility"))
    .bind_image(0, 0, pointspot.mips[0])
    .bind_image(0, 1, pointspot.mips[1])
    .bind_image(0, 2, pointspot.mips[2])
    .bind_image(0, 3, pointspot.mips[3])
    .bind_image(0, 4, pointspot.mips[4])
    .bind_image(0, 5, pointspot.mips[5])
    .push_constants(PushConstants(to_words(maps.moved_point_slots), to_words(maps.moved_spot_slots)))
    .dispatch_invocations(POINT_SPOT_TABLE_SIZE, POINT_SPOT_TABLE_SIZE, LAYER_COUNT)
    .end_compute();

  if (changed.dirty_count != 0) {
    module //
      .begin_compute(with_mips(
        {{changed.dirty_instances, gir::Access::ComputeRead},
         {scene.mesh_instances, gir::Access::ComputeRead},
         {scene.meshes, gir::Access::ComputeRead},
         {scene.transforms, gir::Access::ComputeRead},
         {scene.previous_transforms, gir::Access::ComputeRead},
         {pointspot.views, gir::Access::ComputeRead}},
        pointspot,
        gir::Access::ComputeRW
      ))
      .with_name("invalidate point and spot pages of moved casters")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_invalidate_pages"))
      .bind_image(0, 0, pointspot.mips[0])
      .bind_image(0, 1, pointspot.mips[1])
      .bind_image(0, 2, pointspot.mips[2])
      .bind_image(0, 3, pointspot.mips[3])
      .bind_image(0, 4, pointspot.mips[4])
      .bind_image(0, 5, pointspot.mips[5])
      .bind_buffer(0, 6, changed.dirty_instances)
      .bind_buffer(0, 7, scene.mesh_instances)
      .bind_buffer(0, 8, scene.meshes)
      .bind_buffer(0, 9, scene.transforms)
      .bind_buffer(0, 10, scene.previous_transforms)
      .bind_buffer(0, 11, pointspot.views)
      .push_constants(pointspot.context)
      .dispatch_invocations(changed.dirty_count, 16, LAYER_COUNT)
      .end_compute();
  }

  if (changed.removed_count != 0) {
    module //
      .begin_compute(with_mips(
        {{pointspot.views, gir::Access::ComputeRead}, {changed.removed_bounds, gir::Access::ComputeRead}},
        pointspot,
        gir::Access::ComputeRW
      ))
      .with_name("invalidate point and spot pages of removed casters")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_invalidate_pages_bounds"))
      .bind_image(0, 0, pointspot.mips[0])
      .bind_image(0, 1, pointspot.mips[1])
      .bind_image(0, 2, pointspot.mips[2])
      .bind_image(0, 3, pointspot.mips[3])
      .bind_image(0, 4, pointspot.mips[4])
      .bind_image(0, 5, pointspot.mips[5])
      .bind_buffer(0, 11, pointspot.views)
      .bind_buffer(0, 12, changed.removed_bounds)
      .push_constants(pointspot.context)
      .dispatch_invocations(changed.removed_count, 16, LAYER_COUNT)
      .end_compute();
  }
}

// tells every view how much coarser its pages are this frame, before anything looks for one
static auto apply_mip_bias(
  gir::Module& module, const RenderContext& render_context, const PointSpotValues& pointspot, gir::ValueId mip_bias
) -> void {
  ZoneScoped;

  module //
    .begin_compute({{mip_bias, gir::Access::ComputeRead}, {pointspot.views, gir::Access::ComputeRW}})
    .with_name("apply point and spot mip bias")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_apply_mip_bias"))
    .bind_buffer(0, 0, mip_bias)
    .bind_buffer(0, 2, pointspot.views)
    .dispatch_invocations(LAYER_COUNT)
    .end_compute();
}

// makes the pages of the next frame coarser when the ones of this frame hardly fit, and finer when there is room again
static auto update_mip_bias(
  gir::Module& module, const RenderContext& render_context, const PageAllocator& allocator, gir::ValueId mip_bias
) -> void {
  ZoneScoped;

  module //
    .begin_compute({{mip_bias, gir::Access::ComputeRW}, {allocator.state, gir::Access::ComputeRead}})
    .with_name("update point and spot mip bias")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_update_mip_bias"))
    .bind_buffer(0, 0, mip_bias)
    .bind_buffer(0, 1, allocator.state)
    .dispatch(1)
    .end_compute();
}

// asks for every page that lighting `surface` is going to sample. One that blends finds its normal through its ids, and
// skips the pixels where `opaque_depth` is all there is
static auto mark_sun_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const SunValues& sun,
  const PageAllocator& allocator,
  const SceneValues& scene,
  const VisBuffer& surface,
  gir::ValueId opaque_depth,
  const GBuffer& gbuffer
) -> void {
  ZoneScoped;

  const auto is_transparent = surface.depth != opaque_depth;
  module //
    .begin_compute(with_page_lists(
      {{scene.camera, gir::Access::ComputeUniformRead},
       {sun.clipmaps, gir::Access::ComputeRead},
       {surface.depth, gir::Access::ComputeSampled},
       {gbuffer.normal, gir::Access::ComputeSampled},
       {sun.pages, gir::Access::ComputeRW},
       {allocator.state, gir::Access::ComputeRW},
       {surface.ids, gir::Access::ComputeSampled},
       {opaque_depth, gir::Access::ComputeSampled},
       {surface.meshlet_instances, gir::Access::ComputeRead},
       {surface.mesh_instances, gir::Access::ComputeRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.skinned_vertices, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.materials, gir::Access::ComputeRead}},
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name(is_transparent ? "mark transparent sun pages" : "mark visible sun pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_mark_visible_pages"))
    .bind_buffer(0, 0, scene.camera)
    .bind_buffer(0, 1, sun.clipmaps)
    .bind_image(0, 2, surface.depth)
    .bind_image(0, 3, gbuffer.normal)
    .bind_image(0, 4, sun.pages)
    .bind_buffer(0, 6, allocator.state)
    .bind_image(0, 7, surface.ids)
    .bind_image(0, 8, opaque_depth)
    .bind_buffer(0, 9, surface.meshlet_instances)
    .bind_buffer(0, 10, surface.mesh_instances)
    .bind_buffer(0, 11, scene.meshes)
    .bind_buffer(0, 12, scene.transforms)
    .bind_buffer(0, 13, scene.materials)
    .specialize_constant(0, is_transparent)
    .push_constants(sun.context)
    .dispatch_invocations_per_pixel(surface.depth)
    .end_compute();
}

static auto mark_pointspot_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const PageAllocator& allocator,
  const LightValues& lights,
  gir::ValueId camera_buffer,
  const VisBuffer& surface,
  gir::ValueId opaque_depth
) -> void {
  ZoneScoped;

  const auto is_transparent = surface.depth != opaque_depth;
  module //
    .begin_compute(with_page_lists(
      with_mips(
        {{camera_buffer, gir::Access::ComputeUniformRead},
         {pointspot.views, gir::Access::ComputeRead},
         {lights.grid, gir::Access::ComputeRead},
         {surface.depth, gir::Access::ComputeSampled},
         {allocator.state, gir::Access::ComputeRW},
         {surface.ids, gir::Access::ComputeSampled},
         {opaque_depth, gir::Access::ComputeSampled}},
        pointspot,
        gir::Access::ComputeRW
      ),
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name(is_transparent ? "mark transparent point and spot pages" : "mark visible point and spot pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_mark_visible_pages_pointspot"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, pointspot.views)
    .bind_buffer(0, 2, lights.grid)
    .bind_image(0, 3, surface.depth)
    .bind_image(0, 4, pointspot.mips[0])
    .bind_image(0, 5, pointspot.mips[1])
    .bind_image(0, 6, pointspot.mips[2])
    .bind_image(0, 7, pointspot.mips[3])
    .bind_image(0, 8, pointspot.mips[4])
    .bind_image(0, 9, pointspot.mips[5])
    .bind_buffer(0, 11, allocator.state)
    .bind_image(0, 12, surface.ids)
    .bind_image(0, 13, opaque_depth)
    .specialize_constant(0, is_transparent)
    .push_constants(PushConstants(pointspot.context, lights.grid_origin))
    .dispatch_invocations_per_pixel(surface.depth)
    .end_compute();
}

// the same for the places where volumetric fog looks for the sun, which no surface asks for
static auto mark_froxel_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const SunValues& sun,
  const PageAllocator& allocator,
  gir::ValueId camera_buffer,
  gir::ValueId froxel_depths
) -> void {
  ZoneScoped;

  const auto grid = module.image_info(froxel_depths).extent;
  module //
    .begin_compute(with_page_lists(
      {{camera_buffer, gir::Access::ComputeUniformRead},
       {sun.clipmaps, gir::Access::ComputeRead},
       {sun.pages, gir::Access::ComputeRW},
       {allocator.state, gir::Access::ComputeRW},
       {froxel_depths, gir::Access::ComputeSampled}},
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name("mark sun pages in fog")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_mark_froxel_pages"))
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, sun.clipmaps)
    .bind_image(0, 2, sun.pages)
    .bind_buffer(0, 4, allocator.state)
    .bind_image(0, 5, froxel_depths)
    .push_constants(sun.context)
    .dispatch_invocations(grid.width, grid.height, GPU::FROXEL_DEPTH_SLICES)
    .end_compute();
}

// the last mip is always there, for what found no memory in a better one
static auto mark_coarse_pointspot_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const PageAllocator& allocator
) -> void {
  ZoneScoped;

  module //
    .begin_compute(with_page_lists(
      {{pointspot.views, gir::Access::ComputeRead},
       {pointspot.mips.back(), gir::Access::ComputeRW},
       {allocator.state, gir::Access::ComputeRW}},
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name("mark coarse point and spot pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_mark_coarse_pages"))
    .bind_buffer(0, 0, pointspot.views)
    .bind_image(0, 1, pointspot.mips.back())
    .bind_buffer(0, 3, allocator.state)
    .dispatch_invocations(LAYER_COUNT)
    .end_compute();
}

// gives every page that was asked for memory, first what nobody has and then what was out of sight the longest
static auto allocate_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const PageAllocator& allocator,
  gir::ValueId sun_pages,
  const PointSpotValues& pointspot
) -> void {
  ZoneScoped;

  const auto age_buckets = zeroed_buffer(
    module,
    2 * GPU::VSM_EVICTION_BUCKET_COUNT * sizeof(u32),
    "shadow page age buckets"
  );
  // counts the pages of every age, then sorts them by it
  for (const auto is_sorting : {false, true}) {
    module //
      .begin_compute(with_page_lists(
        with_mips(
          {{allocator.state, gir::Access::ComputeRW},
           {allocator.owners, gir::Access::ComputeRead},
           {age_buckets, gir::Access::ComputeRW},
           {sun_pages, gir::Access::ComputeSampled}},
          pointspot,
          gir::Access::ComputeSampled
        ),
        allocator,
        gir::Access::ComputeRW
      ))
      .with_name(is_sorting ? "sort evictable shadow pages" : "find free shadow pages")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_build_free_page_list"))
      .bind_buffer(0, 0, allocator.state)
      .bind_buffer(0, 1, allocator.owners)
      .bind_buffer(0, 2, age_buckets)
      .bind_image(0, 3, sun_pages)
      .bind_image(0, 4, pointspot.mips[0])
      .bind_image(0, 5, pointspot.mips[1])
      .bind_image(0, 6, pointspot.mips[2])
      .bind_image(0, 7, pointspot.mips[3])
      .bind_image(0, 8, pointspot.mips[4])
      .bind_image(0, 9, pointspot.mips[5])
      .specialize_constant(0, is_sorting)
      .push_constants(PAGE_COUNT)
      .dispatch_invocations(PAGE_COUNT)
      .end_compute();
  }

  module //
    .begin_compute(with_page_lists(
      with_mips(
        {{allocator.state, gir::Access::ComputeRW},
         {sun_pages, gir::Access::ComputeRW},
         {allocator.owners, gir::Access::ComputeRW}},
        pointspot,
        gir::Access::ComputeRW
      ),
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name("allocate shadow pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_allocate_pages"))
    .bind_buffer(0, 0, allocator.state)
    .bind_image(0, 1, sun_pages)
    .bind_image(0, 2, pointspot.mips[0])
    .bind_image(0, 3, pointspot.mips[1])
    .bind_image(0, 4, pointspot.mips[2])
    .bind_image(0, 5, pointspot.mips[3])
    .bind_image(0, 6, pointspot.mips[4])
    .bind_image(0, 7, pointspot.mips[5])
    .bind_buffer(0, 8, allocator.owners)
    .dispatch_invocations(MAX_PAGE_REQUESTS)
    .end_compute();
}

// lists the pages that have to be drawn
static auto collect_dirty_sun_pages(
  gir::Module& module, const RenderContext& render_context, const SunValues& sun, const PageAllocator& allocator
) -> void {
  ZoneScoped;

  module //
    .begin_compute(with_page_lists(
      {{sun.pages, gir::Access::ComputeRW},
       {allocator.clear_command, gir::Access::ComputeRW},
       {allocator.state, gir::Access::ComputeRW},
       {sun.dirty_clipmaps, gir::Access::ComputeRW},
       {sun.clipmaps, gir::Access::ComputeRead},
       {sun.dirty_tiles, gir::Access::ComputeRW},
       {sun.page_rects, gir::Access::ComputeRead}},
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name("collect dirty sun pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_mark_dirty_pages"))
    .bind_image(0, 0, sun.pages)
    .bind_buffer(0, 1, allocator.clear_command)
    .bind_buffer(0, 2, allocator.state)
    .bind_buffer(0, 3, sun.dirty_clipmaps)
    .bind_buffer(0, 4, sun.clipmaps)
    .bind_buffer(0, 5, sun.dirty_tiles)
    .bind_buffer(0, 6, sun.page_rects)
    .push_constants(sun.context)
    .dispatch_invocations(SUN_TABLE_SIZE, SUN_TABLE_SIZE, CLIPMAP_COUNT)
    .end_compute();
}

static auto collect_dirty_pointspot_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const PageAllocator& allocator
) -> void {
  ZoneScoped;

  module //
    .begin_compute(with_page_lists(
      {{pointspot.pages, gir::Access::ComputeSampled},
       {allocator.clear_command, gir::Access::ComputeRW},
       {allocator.state, gir::Access::ComputeRW},
       {pointspot.dirty_layers, gir::Access::ComputeRW}},
      allocator,
      gir::Access::ComputeRW
    ))
    .with_name("collect dirty point and spot pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_mark_dirty_pages"))
    .bind_image(0, 0, pointspot.pages)
    .bind_buffer(0, 1, allocator.clear_command)
    .bind_buffer(0, 2, allocator.state)
    .bind_buffer(0, 3, pointspot.dirty_layers)
    .push_constants(pointspot.context)
    .dispatch_invocations(POINT_SPOT_TABLE_SIZE, POINT_SPOT_TABLE_SIZE, LAYER_COUNT)
    .end_compute();
}

static auto clear_dirty_pages(
  gir::Module& module, const RenderContext& render_context, const PageAllocator& allocator, gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  // it only takes the size of a page from it, which is the same for every kind of light
  module //
    .begin_compute(with_page_lists(
      {{allocator.clear_command, gir::Access::IndirectRead},
       {allocator.state, gir::Access::ComputeUniformRead},
       {physical_pages, gir::Access::ComputeWrite}},
      allocator,
      gir::Access::ComputeRead
    ))
    .with_name("clear dirty shadow pages")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_clear_dirty_pages"))
    .bind_buffer(0, 0, allocator.state)
    .bind_image(0, 1, physical_pages)
    .push_constants(GPU::VSMContext{.page_size = GPU::VSM_PAGE_SIZE})
    .dispatch_indirect(allocator.clear_command)
    .end_compute();
}

// a pyramid per clipmap that tells whether any page in an area is dirty, which meshlets are culled against
static auto build_sun_hpb(gir::Module& module, const RenderContext& render_context, const SunValues& sun)
  -> gir::ValueId {
  ZoneScoped;

  const auto hpb = module.transient_image({
    .extent = {SUN_TABLE_SIZE, SUN_TABLE_SIZE, 1},
    .format = gir::Format::R8Uint,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
    .view_type = gir::ImageViewType::e2DArray,
    .mip_levels = SUN_HPB_LEVELS,
    .array_layers = CLIPMAP_COUNT,
    .name = "sun hpb",
  });
  for (auto level = 0_u32; level < SUN_HPB_LEVELS; level++) {
    const auto size = SUN_TABLE_SIZE >> level;
    const auto target = module.mip(hpb, level);
    // the first level is built from the pages and has none before it, so it stands in for that itself
    const auto source = level == 0 ? target : module.mip(hpb, level - 1);
    module //
      .begin_compute(
        {{sun.pages, gir::Access::ComputeSampled},
         {source, gir::Access::ComputeSampled},
         {target, gir::Access::ComputeRW}}
      )
      .with_name("build sun hpb")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_downsample_hpb"))
      .bind_image(0, 0, sun.pages)
      .bind_image(0, 1, source)
      .bind_image(0, 2, target)
      .specialize_constant(0, level == 0)
      .push_constants(glm::uvec3(size, size, CLIPMAP_COUNT))
      .dispatch_invocations(size, size, CLIPMAP_COUNT)
      .end_compute();
  }

  return hpb;
}

// a task shader finds the clipmaps every meshlet is in, so each of them only draws what it has dirty pages for
static auto draw_sun_page_tasks(
  gir::Module& module,
  RenderContext& render_context,
  const SunValues& sun,
  const SceneValues& scene,
  gir::ValueId hpb,
  gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  const auto meshlet_instances = module.transient_buffer({
    .size = static_cast<u64>(scene.max_meshlet_instance_count) * sizeof(GPU::MeshletInstance),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "sun meshlet instances",
  });
  // a bit per clipmap an instance is in, and its LOD above those
  const auto clipmap_masks = module.transient_buffer({
    .size = static_cast<u64>(scene.mesh_instance_count) * sizeof(u32),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "sun clipmap masks",
  });
  const auto
    counts = filled_buffer(module, gir::BufferUsage::Storage, GPU::MeshletInstanceVisibility{}, "sun meshlet counts");
  const auto draw_command = filled_buffer(
    module,
    gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
    GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
    "draw sun pages command"
  );

  module //
    .begin_compute(
      {{scene.meshes, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshlet_instances, gir::Access::ComputeWrite},
       {counts, gir::Access::ComputeRW},
       {draw_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead},
       {hpb, gir::Access::ComputeSampled},
       {sun.clipmaps, gir::Access::ComputeRead},
       {sun.dirty_clipmaps, gir::Access::ComputeRead},
       {clipmap_masks, gir::Access::ComputeWrite}}
    )
    .with_name("cull sun meshes")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_cull_meshes"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.transforms)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, meshlet_instances)
    .bind_buffer(0, 4, counts)
    .bind_buffer(0, 5, draw_command)
    .bind_buffer(0, 6, scene.materials)
    .bind_image(0, 7, hpb)
    .bind_sampler(0, 8, render_context.sampler_handle(NearestSamplerClamped))
    .bind_buffer(0, 9, sun.clipmaps)
    .bind_buffer(0, 10, sun.dirty_clipmaps)
    .bind_buffer(0, 11, clipmap_masks)
    .push_constants(PushConstants(sun.cull_camera, CLIPMAP_COUNT))
    .dispatch_invocations(scene.mesh_instance_count)
    .end_compute();

  module //
    .begin_rendering_area(
      {{draw_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.skinned_vertices, gir::Access::MeshRead},
       {scene.mesh_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {meshlet_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.transforms, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.materials, gir::Access::TaskRead | gir::Access::MeshRead | gir::Access::FragmentRead},
       {sun.clipmaps, gir::Access::TaskRead | gir::Access::MeshRead | gir::Access::FragmentRead},
       {sun.pages, gir::Access::FragmentSampled},
       {physical_pages, gir::Access::FragmentRW},
       {counts, gir::Access::TaskRead},
       {hpb, gir::Access::TaskSampled},
       {clipmap_masks, gir::Access::TaskRead | gir::Access::MeshRead},
       {sun.dirty_tiles, gir::Access::TaskRead | gir::Access::MeshRead}},
      {SUN_VIRTUAL_SIZE, SUN_VIRTUAL_SIZE}
    )
    .with_name("draw sun pages")
    .bind_graphics_pipeline(render_context.pipeline("rmvsm_draw_physical_pages_ms"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshlet_instances)
    .bind_buffer(0, 3, scene.transforms)
    .bind_buffer(0, 4, scene.materials)
    .bind_buffer(0, 5, sun.clipmaps)
    .bind_image(0, 6, sun.pages)
    .bind_image(0, 7, physical_pages, gir::Format::R32Uint)
    .bind_buffer(0, 8, counts)
    .bind_image(0, 9, hpb)
    .bind_sampler(0, 10, render_context.sampler_handle(NearestSamplerClamped))
    .bind_buffer(0, 11, clipmap_masks)
    .bind_buffer(0, 12, sun.dirty_tiles)
    .push_constants(sun.context)
    .draw_mesh_tasks_indirect(draw_command, 1)
    .end_rendering();
}

static auto draw_sun_pages(
  gir::Module& module,
  RenderContext& render_context,
  const SunValues& sun,
  const SceneValues& scene,
  gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  constexpr auto CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::ShadowCastersOnly;

  const auto hpb = build_sun_hpb(module, render_context, sun);
  if (render_context.use_mesh_shaders()) {
    draw_sun_page_tasks(module, render_context, sun, scene, hpb, physical_pages);
    return;
  }

  const auto meshes = cull_meshes(module, render_context, scene, sun.cull_camera, CULL_FLAGS);
  const auto meshlets = create_visible_meshlets(module, scene);

  module //
    .begin_compute(
      {{meshes.cull_meshlets_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshes.meshlet_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {meshes.counts, gir::Access::ComputeRW},
       {meshlets.indices, gir::Access::ComputeWrite},
       {meshlets.cull_triangles_command, gir::Access::ComputeRW},
       {hpb, gir::Access::ComputeSampled},
       {sun.clipmaps, gir::Access::ComputeRead},
       {sun.dirty_clipmaps, gir::Access::ComputeRead},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull sun meshlets")
    .bind_compute_pipeline(render_context.pipeline("cull_meshlets_hpb"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshes.meshlet_instances)
    .bind_buffer(0, 3, scene.transforms)
    .bind_buffer(0, 4, meshes.counts)
    .bind_buffer(0, 5, meshlets.indices)
    .bind_buffer(0, 6, meshlets.cull_triangles_command)
    .bind_image(0, 7, hpb)
    .bind_sampler(0, 8, render_context.sampler_handle(NearestSamplerClamped))
    .bind_buffer(0, 9, sun.clipmaps)
    .bind_buffer(0, 10, sun.dirty_clipmaps)
    .bind_buffer(0, 11, scene.materials)
    .push_constants(PushConstants(sun.cull_camera, CLIPMAP_COUNT))
    .dispatch_indirect(meshes.cull_meshlets_command)
    .end_compute();

  const auto visible = cull_triangles(
    module,
    render_context,
    scene,
    meshes,
    meshlets,
    create_visible_indices(module, scene),
    sun.cull_camera,
    CULL_FLAGS
  );

  // the same triangles once for every clipmap that has something to draw
  constexpr auto COMMAND_SIZE = sizeof(GPU::DrawIndexedIndirectCommand);
  const auto commands = zeroed_buffer(module, CLIPMAP_COUNT * COMMAND_SIZE, "draw sun clipmaps commands");
  const auto command_count = zeroed_buffer(module, sizeof(u32), "draw sun clipmaps count");
  const auto drawn_clipmaps = zeroed_buffer(module, CLIPMAP_COUNT * sizeof(u32), "drawn sun clipmaps");
  module //
    .begin_compute(
      {{visible.draw_command, gir::Access::ComputeRead},
       {sun.dirty_clipmaps, gir::Access::ComputeRead},
       {commands, gir::Access::ComputeRW},
       {command_count, gir::Access::ComputeRW},
       {drawn_clipmaps, gir::Access::ComputeRW}}
    )
    .with_name("build sun clipmap draws")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_build_draw_commands"))
    .bind_buffer(0, 0, visible.draw_command)
    .bind_buffer(0, 1, sun.dirty_clipmaps)
    .bind_buffer(0, 2, commands)
    .bind_buffer(0, 3, command_count)
    .bind_buffer(0, 4, drawn_clipmaps)
    .push_constants(PushConstants(CLIPMAP_COUNT, static_cast<u32>(COMMAND_SIZE / sizeof(u32))))
    .dispatch(1)
    .end_compute();

  module //
    .begin_rendering_area(
      {{commands, gir::Access::IndirectRead},
       {command_count, gir::Access::IndirectRead},
       {visible.indices, gir::Access::IndexRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.skinned_vertices, gir::Access::VertexRead},
       {scene.mesh_instances, gir::Access::VertexRead},
       {visible.meshlet_instances, gir::Access::VertexRead},
       {scene.transforms, gir::Access::VertexRead},
       {scene.materials, gir::Access::FragmentRead},
       {sun.clipmaps, gir::Access::VertexRead | gir::Access::FragmentRead},
       {sun.pages, gir::Access::FragmentSampled},
       {physical_pages, gir::Access::FragmentRW},
       {drawn_clipmaps, gir::Access::VertexRead},
       {sun.dirty_tiles, gir::Access::VertexRead}},
      {SUN_VIRTUAL_SIZE, SUN_VIRTUAL_SIZE}
    )
    .with_name("draw sun pages")
    .bind_graphics_pipeline(render_context.pipeline("rmvsm_draw_physical_pages"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, visible.meshlet_instances)
    .bind_buffer(0, 3, scene.transforms)
    .bind_buffer(0, 4, scene.materials)
    .bind_buffer(0, 5, sun.clipmaps)
    .bind_image(0, 6, sun.pages)
    .bind_image(0, 7, physical_pages, gir::Format::R32Uint)
    .bind_buffer(0, 8, drawn_clipmaps)
    .bind_buffer(0, 9, sun.dirty_tiles)
    .push_constants(sun.context)
    .bind_index_buffer(visible.indices, gir::IndexType::U32)
    .draw_indexed_indirect_count(commands, 0, command_count, 0, CLIPMAP_COUNT)
    .end_rendering();
}

// the meshlets of everything that casts a shadow into the dirty pages of a mip of the point and spot lights
struct PointSpotCasters {
  // a GPU::VSMMeshletChunk each
  gir::ValueId chunks = gir::ValueId::Invalid;
  // a group for every one of them, of a compute shader or of a task shader
  gir::ValueId cull_meshlets_command = gir::ValueId::Invalid;
  gir::ValueId hpb = gir::ValueId::Invalid;
  // room for the meshlets that are left of them after culling, Invalid with mesh shaders
  gir::ValueId visible_meshlets = gir::ValueId::Invalid;
  gir::ValueId indices = gir::ValueId::Invalid;
};

static auto draw_pointspot_mip(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const GPU::VSMPointSpotContext& context,
  const SceneValues& scene,
  const PointSpotCasters& casters,
  gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  const auto cull_triangles_command = filled_buffer(
    module,
    gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
    GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
    "cull point and spot triangles command"
  );
  const auto draw_command = filled_buffer(
    module,
    gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
    GPU::DrawIndexedIndirectCommand{.instance_count = 1},
    "draw point and spot pages command"
  );

  module //
    .begin_compute(
      {{casters.cull_meshlets_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {pointspot.views, gir::Access::ComputeRead},
       {casters.chunks, gir::Access::ComputeRead},
       {pointspot.incomplete_layers, gir::Access::ComputeRW},
       {casters.hpb, gir::Access::ComputeSampled},
       {casters.visible_meshlets, gir::Access::ComputeWrite},
       {cull_triangles_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull point and spot meshlets")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_cull_meshlets"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, scene.transforms)
    .bind_buffer(0, 3, pointspot.views)
    .bind_buffer(0, 4, casters.chunks)
    .bind_buffer(0, 5, pointspot.incomplete_layers)
    .bind_image(0, 6, casters.hpb)
    .bind_buffer(0, 7, casters.visible_meshlets)
    .bind_buffer(0, 8, cull_triangles_command)
    .bind_buffer(0, 9, scene.materials)
    .push_constants(context)
    .dispatch_indirect(casters.cull_meshlets_command)
    .end_compute();

  module //
    .begin_compute(
      {{cull_triangles_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.skinned_vertices, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {pointspot.views, gir::Access::ComputeRead},
       {casters.chunks, gir::Access::ComputeRead},
       {casters.visible_meshlets, gir::Access::ComputeRead},
       {casters.indices, gir::Access::ComputeWrite},
       {draw_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead},
       {pointspot.incomplete_layers, gir::Access::ComputeRW}}
    )
    .with_name("cull point and spot triangles")
    .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_cull_triangles"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, scene.transforms)
    .bind_buffer(0, 3, pointspot.views)
    .bind_buffer(0, 4, casters.chunks)
    .bind_buffer(0, 5, casters.visible_meshlets)
    .bind_buffer(0, 6, casters.indices)
    .bind_buffer(0, 7, draw_command)
    .bind_buffer(0, 8, scene.materials)
    .bind_buffer(0, 9, pointspot.incomplete_layers)
    .push_constants(context)
    .dispatch_indirect(cull_triangles_command)
    .end_compute();

  const auto virtual_size = static_cast<u32>(GPU::VSM_POINT_SPOT_VIRTUAL_SIZE) >> context.curr_mip;
  module //
    .begin_rendering_area(
      {{draw_command, gir::Access::IndirectRead},
       {casters.indices, gir::Access::IndexRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.skinned_vertices, gir::Access::VertexRead},
       {scene.mesh_instances, gir::Access::VertexRead},
       {scene.transforms, gir::Access::VertexRead},
       {scene.materials, gir::Access::FragmentRead},
       {pointspot.views, gir::Access::VertexRead},
       {casters.chunks, gir::Access::VertexRead},
       {pointspot.pages, gir::Access::FragmentSampled},
       {physical_pages, gir::Access::FragmentRW}},
      {virtual_size, virtual_size}
    )
    .with_name("draw point and spot pages")
    .bind_graphics_pipeline(render_context.pipeline("rmvsm_pointspot_draw_pages"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, scene.transforms)
    .bind_buffer(0, 3, scene.materials)
    .bind_buffer(0, 4, pointspot.views)
    .bind_buffer(0, 5, casters.chunks)
    .bind_image(0, 6, pointspot.pages)
    .bind_image(0, 7, physical_pages, gir::Format::R32Uint)
    .push_constants(context)
    .bind_index_buffer(casters.indices, gir::IndexType::U32)
    .draw_indexed_indirect(draw_command, 1)
    .end_rendering();
}

// the same with the meshlets and triangles culled by the draw itself
static auto draw_pointspot_mip_tasks(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const GPU::VSMPointSpotContext& context,
  const SceneValues& scene,
  const PointSpotCasters& casters,
  gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  const auto virtual_size = static_cast<u32>(GPU::VSM_POINT_SPOT_VIRTUAL_SIZE) >> context.curr_mip;
  module //
    .begin_rendering_area(
      {{casters.cull_meshlets_command, gir::Access::IndirectRead},
       {casters.chunks, gir::Access::TaskRead | gir::Access::MeshRead},
       {casters.hpb, gir::Access::TaskSampled},
       {scene.meshes, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.skinned_vertices, gir::Access::MeshRead},
       {scene.mesh_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.transforms, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.materials, gir::Access::TaskRead | gir::Access::MeshRead | gir::Access::FragmentRead},
       {pointspot.views, gir::Access::TaskRead | gir::Access::MeshRead},
       {pointspot.pages, gir::Access::FragmentSampled},
       {physical_pages, gir::Access::FragmentRW}},
      {virtual_size, virtual_size}
    )
    .with_name("draw point and spot pages")
    .bind_graphics_pipeline(render_context.pipeline("rmvsm_pointspot_draw_pages_ms"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, scene.transforms)
    .bind_buffer(0, 3, scene.materials)
    .bind_buffer(0, 4, pointspot.views)
    .bind_buffer(0, 5, casters.chunks)
    .bind_image(0, 6, casters.hpb)
    .bind_image(0, 7, pointspot.pages)
    .bind_image(0, 8, physical_pages, gir::Format::R32Uint)
    .push_constants(context)
    .draw_mesh_tasks_indirect(casters.cull_meshlets_command, 1)
    .end_rendering();
}

// draws the dirty pages of every point and spot light, one mip at a time because each has its own resolution
static auto draw_pointspot_pages(
  gir::Module& module,
  const RenderContext& render_context,
  const PointSpotValues& pointspot,
  const SceneValues& scene,
  gir::ValueId physical_pages
) -> void {
  ZoneScoped;

  constexpr auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;

  const auto chunks = module.transient_buffer({
    .size = GPU::VSM_POINT_SPOT_MAX_CHUNKS * sizeof(GPU::VSMMeshletChunk),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "point and spot meshlet chunks",
  });
  auto visible_meshlets = gir::ValueId::Invalid;
  auto indices = gir::ValueId::Invalid;
  if (!render_context.use_mesh_shaders()) {
    visible_meshlets = module.transient_buffer({
      .size = GPU::VSM_POINT_SPOT_MAX_VISIBLE_MESHLETS * sizeof(u32),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible point and spot meshlets",
    });
    indices = module.transient_buffer({
      .size = GPU::VSM_POINT_SPOT_MAX_INDEX_COUNT * sizeof(u32),
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::Index,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible point and spot indices",
    });
  }
  const auto active_layers = module.transient_buffer({
    .size = LAYER_COUNT * sizeof(u32),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "active point and spot layers",
  });
  const auto hpb = module.transient_image({
    .extent = {POINT_SPOT_TABLE_SIZE, POINT_SPOT_TABLE_SIZE, 1},
    .format = gir::Format::R8Uint,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::Storage,
    .view_type = gir::ImageViewType::e2DArray,
    .mip_levels = POINT_SPOT_HPB_LEVELS,
    .array_layers = LAYER_COUNT,
    .name = "point and spot hpb",
  });
  auto hpb_levels = std::array<gir::ValueId, POINT_SPOT_HPB_LEVELS>{};
  for (auto level = 0_u32; level < POINT_SPOT_HPB_LEVELS; level++) {
    hpb_levels[level] = module.mip(hpb, level);
  }

  for (auto mip = 0_u32; mip < MIP_COUNT; mip++) {
    auto context = pointspot.context;
    context.curr_mip = static_cast<i32>(mip);

    const auto chunk_count = zeroed_buffer(module, sizeof(u32), "point and spot chunk count");
    const auto layer_cursors = zeroed_buffer(module, LAYER_COUNT * sizeof(u32), "point and spot layer cursors");
    // the layers it is run for are counted in y
    const auto cull_meshes_command = filled_buffer(
      module,
      COMMAND_USAGE,
      GPU::DispatchIndirectCommand{
        .x = (scene.mesh_instance_count + CULL_MESHES_GROUP_SIZE - 1) / CULL_MESHES_GROUP_SIZE,
        .y = 0,
        .z = 1,
      },
      "cull point and spot meshes command"
    );
    const auto cull_meshlets_command = filled_buffer(
      module,
      COMMAND_USAGE,
      GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
      "cull point and spot meshlets command"
    );

    module //
      .begin_compute(
        {{pointspot.views, gir::Access::ComputeRead},
         {pointspot.dirty_layers, gir::Access::ComputeRead},
         {active_layers, gir::Access::ComputeWrite},
         {cull_meshes_command, gir::Access::ComputeRW}}
      )
      .with_name("find active point and spot layers")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_build_active_layers"))
      .bind_buffer(0, 0, pointspot.views)
      .bind_buffer(0, 1, pointspot.dirty_layers)
      .bind_buffer(0, 2, active_layers)
      .bind_buffer(0, 3, cull_meshes_command)
      .push_constants(context)
      .dispatch_invocations(LAYER_COUNT)
      .end_compute();

    // the same pyramid as the sun's, over the pages of this mip
    for (auto level = 0_u32; level < POINT_SPOT_HPB_LEVELS - mip; level++) {
      const auto size = POINT_SPOT_TABLE_SIZE >> (mip + level);
      const auto target = hpb_levels[level];
      const auto source = level == 0 ? target : hpb_levels[level - 1];
      module //
        .begin_compute(
          {{pointspot.pages, gir::Access::ComputeSampled},
           {source, gir::Access::ComputeSampled},
           {target, gir::Access::ComputeRW}}
        )
        .with_name("build point and spot hpb")
        .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_downsample_hpb"))
        .bind_image(0, 0, pointspot.pages)
        .bind_image(0, 1, source)
        .bind_image(0, 2, target)
        .specialize_constant(0, level == 0)
        .push_constants(PushConstants(glm::uvec3(size, size, LAYER_COUNT), context.curr_mip))
        .dispatch_invocations(size, size, LAYER_COUNT)
        .end_compute();
    }

    const auto cull_meshes = [&](bool is_counting) -> void {
      module //
        .begin_compute(
          {{cull_meshes_command, gir::Access::IndirectRead},
           {scene.meshes, gir::Access::ComputeRead},
           {scene.transforms, gir::Access::ComputeRead},
           {scene.mesh_instances, gir::Access::ComputeRead},
           {pointspot.views, gir::Access::ComputeRead},
           {active_layers, gir::Access::ComputeRead},
           {chunks, gir::Access::ComputeWrite},
           {layer_cursors, gir::Access::ComputeRW},
           {scene.materials, gir::Access::ComputeRead},
           {hpb, gir::Access::ComputeSampled}}
        )
        .with_name(is_counting ? "count point and spot meshes" : "cull point and spot meshes")
        .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_cull_meshes"))
        .bind_buffer(0, 0, scene.meshes)
        .bind_buffer(0, 1, scene.transforms)
        .bind_buffer(0, 2, scene.mesh_instances)
        .bind_buffer(0, 3, pointspot.views)
        .bind_buffer(0, 4, active_layers)
        .bind_buffer(0, 5, chunks)
        .bind_buffer(0, 6, layer_cursors)
        .bind_buffer(0, 7, scene.materials)
        .bind_image(0, 8, hpb)
        .push_constants(PushConstants(context, static_cast<u32>(is_counting)))
        .dispatch_indirect(cull_meshes_command)
        .end_compute();
    };
    cull_meshes(true);

    module //
      .begin_compute(
        {{active_layers, gir::Access::ComputeRead},
         {cull_meshes_command, gir::Access::ComputeRead},
         {layer_cursors, gir::Access::ComputeRW},
         {chunk_count, gir::Access::ComputeRW},
         {cull_meshlets_command, gir::Access::ComputeRW},
         {pointspot.incomplete_layers, gir::Access::ComputeRW}}
      )
      .with_name("place point and spot layers")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_place_layers"))
      .bind_buffer(0, 0, active_layers)
      .bind_buffer(0, 1, cull_meshes_command)
      .bind_buffer(0, 2, layer_cursors)
      .bind_buffer(0, 3, chunk_count)
      .bind_buffer(0, 4, cull_meshlets_command)
      .bind_buffer(0, 5, pointspot.incomplete_layers)
      .push_constants(context)
      .dispatch_invocations(LAYER_COUNT)
      .end_compute();

    cull_meshes(false);

    const auto casters = PointSpotCasters{
      .chunks = chunks,
      .cull_meshlets_command = cull_meshlets_command,
      .hpb = hpb,
      .visible_meshlets = visible_meshlets,
      .indices = indices,
    };
    if (render_context.use_mesh_shaders()) {
      draw_pointspot_mip_tasks(module, render_context, pointspot, context, scene, casters, physical_pages);
    } else {
      draw_pointspot_mip(module, render_context, pointspot, context, scene, casters, physical_pages);
    }
  }
}

// the pages that there wasn't enough room to draw all of are not kept, so that the next frame draws them again
static auto drop_incomplete_pages(
  gir::Module& module, const RenderContext& render_context, const PointSpotValues& pointspot
) -> void {
  ZoneScoped;

  for (auto mip = 0_u32; mip < MIP_COUNT; mip++) {
    auto context = pointspot.context;
    context.curr_mip = static_cast<i32>(mip);

    module //
      .begin_compute(
        {{pointspot.mips[mip], gir::Access::ComputeRW},
         {pointspot.dirty_layers, gir::Access::ComputeRead},
         {pointspot.incomplete_layers, gir::Access::ComputeRead}}
      )
      .with_name("drop incomplete point and spot pages")
      .bind_compute_pipeline(render_context.pipeline("rmvsm_pointspot_drop_pages"))
      .bind_image(0, 0, pointspot.mips[mip])
      .bind_buffer(0, 1, pointspot.dirty_layers)
      .bind_buffer(0, 2, pointspot.incomplete_layers)
      .push_constants(context)
      .dispatch_invocations(POINT_SPOT_TABLE_SIZE >> mip, POINT_SPOT_TABLE_SIZE >> mip, LAYER_COUNT)
      .end_compute();
  }
}

auto create_empty_shadows(gir::Module& module) -> ShadowValues {
  ZoneScoped;

  const auto no_pages = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R32Uint,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .view_type = gir::ImageViewType::e2DArray,
    .name = "no shadow pages",
  });
  const auto no_depth = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R32Float,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "no shadow depth",
  });
  module.clear(no_pages, gir::ClearValue::color_u32({0, 0, 0, 0}))
    .clear(no_depth, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  return {
    .sun_pages = no_pages,
    .pointspot_pages = no_pages,
    .physical_pages = no_depth,
    .clipmaps = zeroed_buffer(module, CLIPMAP_COUNT * sizeof(GPU::VirtualClipmap), "no sun clipmaps"),
    .pointspot_views = zeroed_buffer(module, sizeof(GPU::VSMPointSpotView), "no point and spot views"),
  };
}

auto draw_shadows(
  gir::Module& module,
  RenderContext& render_context,
  ShadowMaps& maps,
  const SceneLighting& lighting,
  const LightValues& lights,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  std::span<const VisBuffer> transparent_surfaces,
  const GBuffer& gbuffer,
  gir::ValueId froxel_depths,
  glm::vec3 camera_position
) -> ShadowValues {
  ZoneScoped;

  const auto has_sun = lighting.sun && lighting.sun_shadow;
  const auto has_pointspot = std::ranges::any_of(lighting.lights, [](const GPU::Light& light) -> bool {
    return light.shadow_map_index >= 0;
  });

  // a frame that was dropped drew none of the pages it left behind
  const auto is_reset = maps.is_stale || maps.drawn_frame == render_context.last_dropped_frame;
  const auto is_same_sun = maps.sun == lighting.sun_shadow &&
                           (!has_sun || maps.sun_direction == lighting.sun->direction);
  const auto is_sun_cleared = is_reset || !is_same_sun;
  // pages without a light would keep their memory, as nothing ages them any more
  const auto is_pointspot_cleared = is_reset || (maps.has_pointspot && !has_pointspot);

  const auto sun_pages = module.import_image(maps.sun_pages.image, maps.sun_pages.access);
  const auto pointspot_pages = module.import_image(maps.pointspot_pages.image, maps.pointspot_pages.access);
  const auto physical_pages = module.import_image(maps.physical_pages.image, maps.physical_pages.access);
  const auto page_owners = module.import_buffer(maps.page_owners, gir::Access::ComputeRW);
  const auto mip_bias = module.import_buffer(maps.mip_bias, gir::Access::ComputeRW);
  if (is_reset) {
    module.fill_buffer(page_owners, ~0_u32);
  }
  if (is_sun_cleared) {
    module.clear(sun_pages, gir::ClearValue::color_u32({0, 0, 0, 0}));
  }
  if (is_pointspot_cleared) {
    module.clear(pointspot_pages, gir::ClearValue::color_u32({0, 0, 0, 0}));
  }

  const auto depth_info = module.image_info(visbuffer.depth);
  const auto depth_extent = glm::ivec2(depth_info.extent.width, depth_info.extent.height);
  const auto allocator = create_page_allocator(module, render_context, page_owners);
  const auto pointspot = create_pointspot_values(module, maps, lighting, scene, pointspot_pages, depth_extent);
  auto sun = SunValues{.pages = sun_pages};
  if (has_sun) {
    sun = create_sun_values(module, maps, lighting, scene, sun_pages, camera_position, depth_extent, is_sun_cleared);
  }

  auto changed = ChangedCasters{};
  if (!is_reset) {
    changed = {
      .dirty_instances = uploaded_buffer<u32>(module, maps.dirty_mesh_instances, "moved shadow casters"),
      .removed_bounds = uploaded_buffer<GPU::MeshBounds>(module, maps.removed_mesh_bounds, "removed shadow casters"),
      .dirty_count = static_cast<u32>(maps.dirty_mesh_instances.size()),
      .removed_count = static_cast<u32>(maps.removed_mesh_bounds.size()),
    };
  }

  auto surfaces = ankerl::svector<VisBuffer, 3>{visbuffer};
  surfaces.insert(surfaces.end(), transparent_surfaces.begin(), transparent_surfaces.end());

  if (has_sun) {
    invalidate_sun_pages(module, render_context, sun, scene, changed);
    for (const auto& surface : surfaces) {
      mark_sun_pages(module, render_context, sun, allocator, scene, surface, visbuffer.depth, gbuffer);
    }
    if (froxel_depths != gir::ValueId::Invalid) {
      mark_froxel_pages(module, render_context, sun, allocator, scene.camera, froxel_depths);
    }
  }
  if (has_pointspot) {
    invalidate_pointspot_pages(module, render_context, maps, pointspot, scene, changed);
    apply_mip_bias(module, render_context, pointspot, mip_bias);
    for (const auto& surface : surfaces) {
      mark_pointspot_pages(
        module,
        render_context,
        pointspot,
        allocator,
        lights,
        scene.camera,
        surface,
        visbuffer.depth
      );
    }
    mark_coarse_pointspot_pages(module, render_context, pointspot, allocator);
  }

  allocate_pages(module, render_context, allocator, sun_pages, pointspot);
  if (has_sun) {
    collect_dirty_sun_pages(module, render_context, sun, allocator);
  }
  if (has_pointspot) {
    update_mip_bias(module, render_context, allocator, mip_bias);
    collect_dirty_pointspot_pages(module, render_context, pointspot, allocator);
  }

  clear_dirty_pages(module, render_context, allocator, physical_pages);
  if (has_sun) {
    draw_sun_pages(module, render_context, sun, scene, physical_pages);
  }
  if (has_pointspot) {
    draw_pointspot_pages(module, render_context, pointspot, scene, physical_pages);
    drop_incomplete_pages(module, render_context, pointspot);
  }

  maps.sun = lighting.sun_shadow;
  maps.sun_direction = has_sun ? lighting.sun->direction : glm::vec3(0.0f);
  maps.has_pointspot = has_pointspot;
  maps.drawn_frame = render_context.num_frames;
  maps.moved_point_slots = 0;
  maps.moved_spot_slots = 0;
  maps.dirty_mesh_instances.clear();
  maps.removed_mesh_bounds.clear();
  maps.is_stale = false;

  return {
    .sun_pages = sun_pages,
    .pointspot_pages = pointspot_pages,
    .physical_pages = physical_pages,
    // lighting declares them whether or not there is a sun
    .clipmaps = has_sun ? sun.clipmaps
                        : zeroed_buffer(module, CLIPMAP_COUNT * sizeof(GPU::VirtualClipmap), "no sun clipmaps"),
    .pointspot_views = pointspot.views,
    .sun_context = sun.context,
    .has_sun = has_sun,
    .has_pointspot = has_pointspot,
  };
}

auto draw_shadow_debug_view(
  gir::Module& module,
  const RenderContext& render_context,
  const ShadowValues& shadows,
  const LightValues& lights,
  gir::ValueId camera_buffer,
  const VisBuffer& visbuffer,
  const GBuffer& gbuffer,
  gir::ValueId target,
  GPU::DebugView view
) -> void {
  ZoneScoped;

  // the images it doesn't sample are declared too, because the next frame looks for them where lighting leaves them
  if (view == GPU::DebugView::RMVSM) {
    module //
      .begin_rendering(
        {{target, gir::Access::ColorRW},
         {camera_buffer, gir::Access::FragmentUniformRead},
         {shadows.clipmaps, gir::Access::FragmentRead},
         {visbuffer.depth, gir::Access::FragmentSampled},
         {gbuffer.normal, gir::Access::FragmentSampled},
         {shadows.sun_pages, gir::Access::FragmentSampled},
         {shadows.pointspot_pages, gir::Access::FragmentSampled},
         {shadows.physical_pages, gir::Access::FragmentSampled}}
      )
      .with_name("sun page debug view")
      .bind_graphics_pipeline(render_context.pipeline("rmvsm_debug"))
      .set_viewport(0, gir::Rect2DSpec::framebuffer())
      .set_scissor(0, gir::Rect2DSpec::framebuffer())
      .bind_buffer(0, 0, camera_buffer)
      .bind_buffer(0, 1, shadows.clipmaps)
      .bind_image(0, 2, visbuffer.depth)
      .bind_image(0, 3, gbuffer.normal)
      .bind_image(0, 4, shadows.sun_pages)
      .push_constants(shadows.sun_context)
      .draw(3, 1)
      .end_rendering();
    return;
  }

  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {camera_buffer, gir::Access::FragmentUniformRead},
       {shadows.pointspot_views, gir::Access::FragmentRead},
       {lights.grid, gir::Access::FragmentRead},
       {lights.lights, gir::Access::FragmentRead},
       {visbuffer.depth, gir::Access::FragmentSampled},
       {gbuffer.normal, gir::Access::FragmentSampled},
       {shadows.sun_pages, gir::Access::FragmentSampled},
       {shadows.pointspot_pages, gir::Access::FragmentSampled},
       {shadows.physical_pages, gir::Access::FragmentSampled}}
    )
    .with_name("point and spot page debug view")
    .bind_graphics_pipeline(render_context.pipeline("rmvsm_debug_pointspot"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, shadows.pointspot_views)
    .bind_buffer(0, 2, lights.grid)
    .bind_image(0, 3, visbuffer.depth)
    .bind_image(0, 4, shadows.pointspot_pages)
    .bind_image(0, 5, gbuffer.normal)
    .bind_buffer(0, 6, lights.lights)
    .push_constants(lights.grid_origin)
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
