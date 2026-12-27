#include "Render/Passes/Terrain.hpp"

#include <algorithm>
#include <cmath>
#include <gir/gir.hpp>
#include <glm/common.hpp>
#include <utility>

#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Decals.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
// a long frame doesn't dig a hole
constexpr static auto MAX_BRUSH_STEP = 1.0f / 30.0f;

static auto get_brush_radius_texels(const Terrain& terrain) -> f32 {
  const auto texel_size = terrain.texel_world_size();
  return terrain.brush.radius_world / std::max(texel_size.x, texel_size.y);
}

static auto to_gpu_brush(const Terrain& terrain, f32 delta_time) -> GPU::TerrainBrushParams {
  const auto& brush = terrain.brush;
  const auto height_scale = std::max(terrain.height_scale(), 1e-3f);
  const auto step = std::clamp(delta_time, 0.0f, MAX_BRUSH_STEP);
  const auto is_displacing = brush.mode == GPU::TerrainBrushMode::Raise || brush.mode == GPU::TerrainBrushMode::Noise;
  const auto strength = is_displacing ? brush.height_rate * step / height_scale
                                      : std::clamp(brush.blend_rate * step, 0.0f, 1.0f);

  return {
    .ray_origin = brush.ray_origin,
    .radius_texels = get_brush_radius_texels(terrain),
    .ray_direction = brush.ray_direction,
    .strength = brush.invert ? -strength : strength,
    .resolution = terrain.resolution,
    .world_min = terrain.world_min(),
    .world_size = terrain.world_size,
    .inv_world_size = 1.0f / terrain.world_size,
    .patch_count = terrain.patch_count,
    .base_height = terrain.base_height(),
    .height_scale = terrain.height_scale(),
    .falloff = brush.falloff,
    .flatten_height = std::clamp((brush.flatten_height_world - terrain.base_height()) / height_scale, 0.0f, 1.0f),
    .mode = std::to_underlying(brush.mode),
    .layer = brush.layer,
  };
}

static auto to_gpu_terrain(const Terrain& terrain, u32 layer_mask) -> GPU::TerrainData {
  return {
    .world_min = terrain.world_min(),
    .world_size = terrain.world_size,
    .inv_world_size = 1.0f / terrain.world_size,
    .patch_count = terrain.patch_count,
    .base_height = terrain.base_height(),
    .height_scale = terrain.height_scale(),
    .target_edge_pixels = terrain.target_edge_pixels,
    .max_tessellation = terrain.max_tessellation,
    .layer_tiling = terrain.layer_tiling,
    .triplanar_begin = terrain.triplanar_begin,
    .layer_material_indices = terrain.layer_material_indices,
    .brush_radius = terrain.brush.active ? terrain.brush.radius_world : 0.0f,
    .layer_mask = layer_mask,
  };
}

// finds where the brush points, and the `region` of the maps it reaches from there
static auto trace_brush(
  gir::Module& module,
  RenderContext& render_context,
  const GPU::TerrainBrushParams& brush,
  gir::ValueId heightmap,
  gir::ValueId hit,
  gir::ValueId region
) -> void {
  ZoneScoped;

  module //
    .begin_compute(
      {{heightmap, gir::Access::ComputeSampled}, {hit, gir::Access::ComputeWrite}, {region, gir::Access::ComputeWrite}}
    )
    .with_name("terrain brush trace")
    .bind_compute_pipeline(render_context.pipeline("terrain_brush_trace"))
    .bind_image(0, 0, heightmap)
    .bind_sampler(0, 1, render_context.sampler_handle(LinearSamplerClamped))
    .bind_buffer(0, 2, hit)
    .bind_buffer(0, 3, region)
    .push_constants(brush)
    .dispatch(1, 1, 1)
    .end_compute();
}

static auto paint_terrain(
  gir::Module& module,
  RenderContext& render_context,
  Terrain& terrain,
  const GPU::TerrainBrushParams& brush,
  const TerrainMapValues& maps,
  gir::ValueId hit,
  gir::ValueId region
) -> void {
  ZoneScoped;

  const auto radius = get_brush_radius_texels(terrain);
  const auto painted = 2 * static_cast<u32>(std::ceil(radius)) + 1;
  module //
    .begin_compute(
      {{maps.heightmap, gir::Access::ComputeSampled},
       {maps.height_edit, gir::Access::ComputeRW},
       {maps.splat_edit, gir::Access::ComputeRW},
       {hit, gir::Access::ComputeRead}}
    )
    .with_name("terrain brush apply")
    .bind_compute_pipeline(render_context.pipeline("terrain_brush_apply"))
    .bind_image(0, 0, maps.heightmap)
    .bind_image(0, 1, maps.height_edit)
    .bind_image(0, 2, maps.splat_edit)
    .bind_buffer(0, 3, hit)
    .push_constants(brush)
    .dispatch_invocations(painted, painted)
    .end_compute();

  // a texel more on every side, as a normal is made of the heights around it
  const auto texels = glm::uvec2(2 * static_cast<u32>(std::ceil(radius + 1.0f)) + 1);
  const auto patch_texels = glm::vec2(terrain.resolution) / glm::vec2(terrain.patch_count);
  const auto patches = glm::uvec2(glm::ceil(glm::vec2(texels) / patch_texels)) + 1_u32;
  terrain.record_bake(module, render_context, maps, region, texels, patches);
  terrain.edits_dirty = true;

  // every other frame only reads them, and finds them where the bake left them
  render_context.leave_at(maps.heightmap, terrain.heightmap.access);
  render_context.leave_at(maps.ridgemap, terrain.ridgemap.access);
  render_context.leave_at(maps.normalmap, terrain.normalmap.access);
  render_context.leave_at(maps.splatmap, terrain.splatmap.access);
  render_context.leave_at(maps.patch_minmax, terrain.patch_minmax.access);
  render_context.leave_at(maps.height_edit, terrain.height_edit.access);
  render_context.leave_at(maps.splat_edit, terrain.splat_edit.access);
}

static auto cull_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz,
  GPU::CullFlag flags,
  std::string_view name
) -> VisiblePatches {
  ZoneScoped;

  // amd on windows drops every tessellated draw but the first in a frame that has mesh shaders too, so nothing falls
  // back to tessellation while they are used
  if (render_context.use_mesh_shaders()) {
    return {.tasks = PatchTasks{.hiz = hiz, .cull_camera = cull_camera, .flags = flags}};
  }

  const auto visible = VisiblePatches{
    .patches = module.transient_buffer({
      .size = static_cast<u64>(terrain.patch_count) * sizeof(u32),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible patches",
    }),
    .draw_command = filled_buffer(
      module,
      gir::BufferUsage::Storage | gir::BufferUsage::Indirect,
      GPU::DrawIndirectCommand{.vertex_count = 4},
      "draw visible patches command"
    ),
  };

  module //
    .begin_compute(
      {{terrain.data, gir::Access::ComputeUniformRead},
       {terrain.maps.patch_minmax, gir::Access::ComputeSampled},
       {hiz, gir::Access::ComputeSampled},
       {visible.patches, gir::Access::ComputeWrite},
       {terrain.patch_visibility, gir::Access::ComputeRW},
       {visible.draw_command, gir::Access::ComputeRW}}
    )
    .with_name(name)
    .bind_compute_pipeline(render_context.pipeline("terrain_cull"))
    .bind_buffer(0, 0, terrain.data)
    .bind_image(0, 1, terrain.maps.patch_minmax)
    .bind_image(0, 2, hiz)
    .bind_buffer(0, 3, visible.patches)
    .bind_buffer(0, 4, terrain.patch_visibility)
    .bind_buffer(0, 5, visible.draw_command)
    .bind_sampler(0, 6, render_context.sampler_handle(MinReductionSamplerClamped))
    .specialize_constant(0, std::to_underlying(flags))
    .push_constants(cull_camera)
    .dispatch_invocations(terrain.patch_count)
    .end_compute();

  return visible;
}

auto prepare_terrain(
  gir::Module& module,
  RenderContext& render_context,
  Terrain& terrain,
  f32 delta_time,
  u32 layer_mask,
  gir::ValueId patch_visibility
) -> TerrainValues {
  ZoneScoped;

  const auto values = TerrainValues{
    .maps = terrain.import_maps(module),
    .data = filled_buffer(module, gir::BufferUsage::Uniform, to_gpu_terrain(terrain, layer_mask), "terrain"),
    .brush_hit = filled_buffer(module, gir::BufferUsage::Storage, GPU::TerrainBrushHit{}, "terrain brush hit"),
    .patch_visibility = patch_visibility,
    .patch_count = terrain.patch_count.x * terrain.patch_count.y,
  };
  if (terrain.brush.active) {
    const auto brush = to_gpu_brush(terrain, delta_time);
    const auto region = filled_buffer(module, gir::BufferUsage::Storage, GPU::TerrainRegion{}, "terrain brush region");
    trace_brush(module, render_context, brush, values.maps.heightmap, values.brush_hit, region);
    if (terrain.brush.painting) {
      paint_terrain(module, render_context, terrain, brush, values.maps, values.brush_hit, region);
    }
  }

  // whoever paints says so again every frame
  terrain.brush.active = false;
  terrain.brush.painting = false;

  return values;
}

auto cull_early_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz
) -> VisiblePatches {
  return cull_terrain(
    module,
    render_context,
    terrain,
    cull_camera,
    hiz,
    GPU::CullFlag::TestFrustum,
    "cull early terrain"
  );
}

auto cull_late_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz
) -> VisiblePatches {
  constexpr auto CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::TestOcclusion | GPU::CullFlag::LatePass;
  return cull_terrain(module, render_context, terrain, cull_camera, hiz, CULL_FLAGS, "cull late terrain");
}

static auto draw_terrain_tasks(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const PatchTasks& tasks,
  gir::ValueId camera_buffer,
  const VisBuffer& visbuffer
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{visbuffer.ids, gir::Access::ColorRW},
       {visbuffer.depth, gir::Access::DepthStencilRW},
       {camera_buffer, gir::Access::TaskUniformRead | gir::Access::MeshUniformRead},
       {terrain.data, gir::Access::TaskUniformRead | gir::Access::MeshUniformRead},
       {terrain.maps.patch_minmax, gir::Access::TaskSampled},
       {tasks.hiz, gir::Access::TaskSampled},
       {terrain.patch_visibility, gir::Access::TaskRW},
       {terrain.maps.heightmap, gir::Access::TaskSampled | gir::Access::MeshSampled}}
    )
    .with_name("visbuffer encode terrain")
    .bind_graphics_pipeline(render_context.pipeline("terrain_visbuffer_ms"))
    .set_rasterization({.cull_mode = gir::CullMode::Back})
    .set_depth(gir::DepthState::testing(gir::CompareOp::GreaterOrEqual))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, terrain.data)
    .bind_image(0, 2, terrain.maps.patch_minmax)
    .bind_image(0, 3, tasks.hiz)
    .bind_buffer(0, 4, terrain.patch_visibility)
    .bind_image(0, 5, terrain.maps.heightmap)
    .bind_sampler(0, 6, render_context.sampler_handle(LinearSamplerClamped))
    .bind_sampler(0, 7, render_context.sampler_handle(MinReductionSamplerClamped))
    .specialize_constant(0, std::to_underlying(tasks.flags))
    .push_constants(tasks.cull_camera)
    .draw_mesh_tasks((terrain.patch_count + GPU::TERRAIN_PATCHES_PER_TASK - 1) / GPU::TERRAIN_PATCHES_PER_TASK, 1, 1)
    .end_rendering();
}

auto draw_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const VisiblePatches& visible,
  gir::ValueId camera_buffer,
  const VisBuffer& visbuffer
) -> void {
  ZoneScoped;

  if (visible.tasks) {
    draw_terrain_tasks(module, render_context, terrain, *visible.tasks, camera_buffer, visbuffer);
    return;
  }

  module //
    .begin_rendering(
      {{visbuffer.ids, gir::Access::ColorRW},
       {visbuffer.depth, gir::Access::DepthStencilRW},
       {visible.draw_command, gir::Access::IndirectRead},
       {visible.patches, gir::Access::VertexRead},
       {camera_buffer,
        gir::Access::VertexUniformRead | gir::Access::TessellationControlUniformRead |
          gir::Access::TessellationEvaluationUniformRead},
       {terrain.data,
        gir::Access::VertexUniformRead | gir::Access::TessellationControlUniformRead |
          gir::Access::TessellationEvaluationUniformRead},
       {terrain.maps.heightmap, gir::Access::VertexSampled | gir::Access::TessellationEvaluationSampled}}
    )
    .with_name("visbuffer encode terrain")
    .bind_graphics_pipeline(render_context.pipeline("terrain_visbuffer"))
    .set_primitive_topology(gir::PrimitiveTopology::PatchList)
    .set_patch_control_points(4)
    .set_rasterization({.cull_mode = gir::CullMode::Back})
    .set_depth(gir::DepthState::testing(gir::CompareOp::GreaterOrEqual))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, camera_buffer)
    .bind_buffer(0, 1, terrain.data)
    .bind_buffer(0, 2, visible.patches)
    .bind_image(0, 3, terrain.maps.heightmap)
    .bind_sampler(0, 4, render_context.sampler_handle(LinearSamplerClamped))
    .draw_indirect(visible.draw_command, 1)
    .end_rendering();
}

auto decode_terrain(
  gir::Module& module,
  RenderContext& render_context,
  const TerrainValues& terrain,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  const DecalValues& decals,
  const GBuffer& gbuffer
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{gbuffer.albedo, gir::Access::ColorRW},
       {gbuffer.normal, gir::Access::ColorRW},
       {gbuffer.emissive, gir::Access::ColorRW},
       {gbuffer.metallic_roughness, gir::Access::ColorRW},
       {gbuffer.velocity, gir::Access::ColorRW},
       {visbuffer.ids, gir::Access::FragmentSampled},
       {visbuffer.depth, gir::Access::FragmentSampled},
       {scene.camera, gir::Access::FragmentUniformRead},
       {scene.materials, gir::Access::FragmentRead},
       {terrain.data, gir::Access::FragmentUniformRead},
       {terrain.maps.normalmap, gir::Access::FragmentSampled},
       {terrain.maps.splatmap, gir::Access::FragmentSampled},
       {terrain.brush_hit, gir::Access::FragmentRead},
       {decals.decals, gir::Access::FragmentRead},
       {decals.tiles, gir::Access::FragmentRead}}
    )
    .with_name("visbuffer decode terrain")
    .bind_graphics_pipeline(render_context.pipeline("terrain_decode"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_buffer(0, 1, scene.materials)
    .bind_buffer(0, 2, terrain.data)
    .bind_image(0, 3, visbuffer.ids)
    .bind_image(0, 4, visbuffer.depth)
    .bind_image(0, 5, terrain.maps.normalmap)
    .bind_image(0, 6, terrain.maps.splatmap)
    .bind_sampler(0, 7, render_context.sampler_handle(LinearSamplerClamped))
    .bind_buffer(0, 8, terrain.brush_hit)
    .push_constant_address(0, decals.decals)
    .push_constant_address(8, decals.tiles)
    .push_constants_at(16, decals.count)
    .draw(3, 1)
    .end_rendering();
}
} // namespace ox
