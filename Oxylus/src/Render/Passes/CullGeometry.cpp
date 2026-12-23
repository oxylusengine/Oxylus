#include "Render/Passes/CullGeometry.hpp"

#include <gir/gir.hpp>
#include <utility>

#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"

namespace ox {
constexpr static auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;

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

auto create_visible_meshlets(gir::Module& module, const SceneValues& scene) -> VisibleMeshlets {
  ZoneScoped;

  return {
    .indices = module.transient_buffer({
      .size = static_cast<u64>(scene.max_meshlet_instance_count) * sizeof(u32),
      .usage = gir::BufferUsage::Storage,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible meshlets",
    }),
    .cull_triangles_command = filled_buffer(
      module,
      COMMAND_USAGE,
      GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
      "cull triangles command"
    ),
  };
}

auto cull_triangles(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleMeshes& meshes,
  const VisibleMeshlets& meshlets,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleGeometry {
  ZoneScoped;

  const auto meshlet_count = static_cast<u64>(scene.max_meshlet_instance_count);
  const auto visible = VisibleGeometry{
    .meshlet_instances = meshes.meshlet_instances,
    .indices = module.transient_buffer({
      .size = meshlet_count * GPU::Mesh::MAX_MESHLET_PRIMITIVES * 3 * sizeof(u32),
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::Index,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "visible indices",
    }),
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

  constexpr auto CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::SelectLOD;

  const auto meshes = cull_meshes(module, render_context, scene, cull_camera, CULL_FLAGS);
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
    .specialize_constant(0, std::to_underlying(CULL_FLAGS))
    .push_constants(cull_camera)
    .dispatch_indirect(meshes.cull_meshlets_command)
    .end_compute();

  return cull_triangles(module, render_context, scene, meshes, meshlets, cull_camera, CULL_FLAGS);
}
} // namespace ox
