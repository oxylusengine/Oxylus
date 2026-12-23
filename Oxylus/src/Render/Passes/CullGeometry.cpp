#include "Render/Passes/CullGeometry.hpp"

#include <algorithm>
#include <bit>
#include <gir/gir.hpp>
#include <utility>

#include "Asset/Texture.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
constexpr static auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;
constexpr static auto CAMERA_CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::SelectLOD;
// what the shader has bindings for
constexpr static auto MAX_HIZ_LEVELS = 13_u32;

auto cull_meshes(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleMeshes {
  ZoneScoped;

  const auto visible = VisibleMeshes{
    .meshlet_instances = module.transient_buffer({
      .size = static_cast<u64>(scene.max_meshlet_instance_count) * sizeof(GPU::MeshletInstance),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "meshlet instances",
    }),
    .counts = filled_buffer(module, gir::BufferUsage::Storage, GPU::MeshletInstanceVisibility{}, "meshlet counts"),
    .cull_meshlets_command = filled_buffer(
      module,
      COMMAND_USAGE,
      GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
      "cull meshlets command"
    ),
  };

  // bindings 7 to 9 are the lists for transparent meshlets. Nothing is routed to them, so transparent meshes land with
  // the opaque ones, and the opaque list stands in
  module //
    .begin_compute(
      {{scene.meshes, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRW},
       {visible.meshlet_instances, gir::Access::ComputeWrite},
       {visible.counts, gir::Access::ComputeRW},
       {visible.cull_meshlets_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull meshes")
    .bind_compute_pipeline(render_context.pipeline("cull_meshes"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.transforms)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, visible.meshlet_instances)
    .bind_buffer(0, 4, visible.counts)
    .bind_buffer(0, 5, visible.cull_meshlets_command)
    .bind_buffer(0, 6, scene.materials)
    .bind_buffer(0, 7, visible.meshlet_instances)
    .bind_buffer(0, 8, visible.cull_meshlets_command)
    .bind_buffer(0, 9, visible.cull_meshlets_command)
    .specialize_constant(0, std::to_underlying(flags))
    .push_constants(cull_camera)
    .dispatch_invocations(scene.mesh_instance_count)
    .end_compute();

  return visible;
}

static auto create_cull_triangles_command(gir::Module& module) -> gir::ValueId {
  return filled_buffer(
    module,
    COMMAND_USAGE,
    GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
    "cull triangles command"
  );
}

auto create_visible_meshlets(gir::Module& module, const SceneValues& scene) -> VisibleMeshlets {
  ZoneScoped;

  return {
    .indices = module.transient_buffer({
      .size = static_cast<u64>(scene.max_meshlet_instance_count) * sizeof(u32),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible meshlets",
    }),
    .cull_triangles_command = create_cull_triangles_command(module),
  };
}

auto create_visible_indices(gir::Module& module, const SceneValues& scene) -> gir::ValueId {
  return module.transient_buffer({
    .size = static_cast<u64>(scene.max_meshlet_instance_count) * GPU::Mesh::MAX_MESHLET_PRIMITIVES * 3 * sizeof(u32),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::Index,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "visible indices",
  });
}

auto cull_triangles(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleMeshes& meshes,
  const VisibleMeshlets& meshlets,
  gir::ValueId indices,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleGeometry {
  ZoneScoped;

  const auto visible = VisibleGeometry{
    .meshlet_instances = meshes.meshlet_instances,
    .indices = indices,
    .draw_command = filled_buffer(
      module,
      COMMAND_USAGE,
      GPU::DrawIndexedIndirectCommand{.instance_count = 1},
      "draw visible geometry command"
    ),
  };

  module //
    .begin_compute(
      {{meshlets.cull_triangles_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshes.meshlet_instances, gir::Access::ComputeRead},
       {meshes.counts, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {meshlets.indices, gir::Access::ComputeRead},
       {visible.indices, gir::Access::ComputeWrite},
       {visible.draw_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull triangles")
    .bind_compute_pipeline(render_context.pipeline("cull_triangles"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshes.meshlet_instances)
    .bind_buffer(0, 3, meshes.counts)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, meshlets.indices)
    .bind_buffer(0, 6, visible.indices)
    .bind_buffer(0, 7, visible.draw_command)
    .bind_buffer(0, 8, scene.materials)
    .specialize_constant(0, std::to_underlying(flags))
    .push_constants(cull_camera)
    .dispatch_indirect(meshlets.cull_triangles_command)
    .end_compute();

  return visible;
}

auto cull_geometry(
  gir::Module& module, const RenderContext& render_context, const SceneValues& scene, const GPU::CullCamera& cull_camera
) -> VisibleGeometry {
  ZoneScoped;

  const auto meshes = cull_meshes(module, render_context, scene, cull_camera, CAMERA_CULL_FLAGS);
  const auto meshlets = create_visible_meshlets(module, scene);

  module //
    .begin_compute(
      {{meshes.cull_meshlets_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshes.meshlet_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {meshes.counts, gir::Access::ComputeRead},
       {meshlets.indices, gir::Access::ComputeWrite},
       {meshlets.cull_triangles_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull meshlets")
    .bind_compute_pipeline(render_context.pipeline("cull_meshlets"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshes.meshlet_instances)
    .bind_buffer(0, 3, scene.transforms)
    .bind_buffer(0, 4, meshes.counts)
    .bind_buffer(0, 5, meshlets.indices)
    .bind_buffer(0, 6, meshlets.cull_triangles_command)
    .bind_buffer(0, 7, scene.materials)
    .specialize_constant(0, std::to_underlying(CAMERA_CULL_FLAGS))
    .push_constants(cull_camera)
    .dispatch_indirect(meshes.cull_meshlets_command)
    .end_compute();

  const auto indices = create_visible_indices(module, scene);
  return cull_triangles(module, render_context, scene, meshes, meshlets, indices, cull_camera, CAMERA_CULL_FLAGS);
}

auto generate_hiz(gir::Module& module, RenderContext& render_context, gir::ValueId depth) -> gir::ValueId {
  ZoneScoped;

  // about half as large as the depth and a power of two, so that every texel is made of exactly four of the level above
  const auto depth_extent = module.image_info(depth).extent;
  const auto extent = gir::Extent3D{
    .width = std::bit_ceil((depth_extent.width + 1) / 2),
    .height = std::bit_ceil((depth_extent.height + 1) / 2),
    .depth = 1,
  };
  const auto level_count = std::min(Texture::calculate_mip_count(extent), MAX_HIZ_LEVELS);
  const auto levels = module.transient_image({
    .extent = extent,
    .format = gir::Format::R32Float,
    // copied out of by its test
    .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferSrc,
    .mip_levels = level_count,
    .name = "hiz",
  });
  // a group covers 64x64 texels of the first level, and the last one to finish makes the levels past the 7th
  const auto finished_groups = filled_buffer(module, gir::BufferUsage::Storage, 0_u32, "finished hiz groups");
  const auto groups_x = (extent.width + 63) / 64;
  const auto groups_y = (extent.height + 63) / 64;

  auto pass = module
                .begin_compute({
                  {finished_groups, gir::Access::ComputeRW},
                  {depth, gir::Access::ComputeSampled},
                  {levels, gir::Access::ComputeRW},
                })
                .with_name("generate hiz")
                .bind_compute_pipeline(render_context.pipeline("hiz"))
                .specialize_constant(1, extent.width)
                .specialize_constant(2, extent.height)
                .bind_buffer(0, 0, finished_groups)
                .bind_sampler(0, 1, render_context.sampler_handle(MinReductionSamplerClamped))
                .bind_image(0, 2, depth)
                .push_constants(PushConstants(level_count, groups_x * groups_y, glm::mat2(1.0f)));
  // the last level fills in for the ones that don't exist
  for (auto level = 0_u32; level < MAX_HIZ_LEVELS; level++) {
    pass.bind_image(0, 3 + level, module.mip(levels, std::min(level, level_count - 1)));
  }

  const auto [counted, reduced, hiz] = pass.dispatch(groups_x, groups_y).end_compute();

  return hiz;
}

static auto cull_meshlets_by_occlusion(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisibleMeshes& meshes,
  const VisibleMeshlets& meshlets,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId hiz,
  GPU::CullFlag flags,
  std::string_view name
) -> void {
  ZoneScoped;

  module //
    .begin_compute(
      {{meshes.cull_meshlets_command, gir::Access::IndirectRead},
       {hiz, gir::Access::ComputeSampled},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshes.meshlet_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {meshes.counts, gir::Access::ComputeRW},
       {meshlets.indices, gir::Access::ComputeWrite},
       {visibility, gir::Access::ComputeRW},
       {meshlets.cull_triangles_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name(name)
    .bind_compute_pipeline(render_context.pipeline("cull_meshlets_hiz"))
    .bind_image(0, 0, hiz)
    .bind_buffer(0, 1, scene.meshes)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, meshes.meshlet_instances)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, meshes.counts)
    .bind_buffer(0, 6, meshlets.indices)
    .bind_buffer(0, 7, visibility)
    .bind_buffer(0, 8, meshlets.cull_triangles_command)
    .bind_buffer(0, 9, scene.materials)
    .bind_sampler(0, 10, render_context.sampler_handle(MinReductionSamplerClamped))
    .specialize_constant(0, std::to_underlying(flags))
    .push_constants(cull_camera)
    .dispatch_indirect(meshes.cull_meshlets_command)
    .end_compute();
}

auto cull_early_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId depth
) -> EarlyGeometry {
  ZoneScoped;

  constexpr auto CULL_FLAGS = CAMERA_CULL_FLAGS | GPU::CullFlag::TestOcclusion;

  const auto meshes = cull_meshes(module, render_context, scene, cull_camera, CULL_FLAGS);
  const auto meshlets = create_visible_meshlets(module, scene);
  cull_meshlets_by_occlusion(
    module,
    render_context,
    scene,
    meshes,
    meshlets,
    cull_camera,
    visibility,
    depth,
    CULL_FLAGS,
    "cull early meshlets"
  );

  const auto indices = create_visible_indices(module, scene);
  return {
    .meshes = meshes,
    .meshlets = meshlets,
    .visible = cull_triangles(module, render_context, scene, meshes, meshlets, indices, cull_camera, CULL_FLAGS),
  };
}

auto cull_late_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId hiz,
  const EarlyGeometry& early
) -> VisibleGeometry {
  ZoneScoped;

  constexpr auto CULL_FLAGS = CAMERA_CULL_FLAGS | GPU::CullFlag::TestOcclusion | GPU::CullFlag::LatePass;

  // they go behind the early ones in the same list, but are counted on their own
  const auto meshlets = VisibleMeshlets{
    .indices = early.meshlets.indices,
    .cull_triangles_command = create_cull_triangles_command(module),
  };
  cull_meshlets_by_occlusion(
    module,
    render_context,
    scene,
    early.meshes,
    meshlets,
    cull_camera,
    visibility,
    hiz,
    CULL_FLAGS,
    "cull late meshlets"
  );

  return cull_triangles(
    module,
    render_context,
    scene,
    early.meshes,
    meshlets,
    early.visible.indices,
    cull_camera,
    CULL_FLAGS
  );
}
} // namespace ox
