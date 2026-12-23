#pragma once

#include <gir/types.hpp>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
// what every pass over the scene's geometry reads
struct SceneValues {
  gir::ValueId camera = gir::ValueId::Invalid;
  gir::ValueId meshes = gir::ValueId::Invalid;
  // a copy of its own for every view, because culling writes the LOD it picked into it
  gir::ValueId mesh_instances = gir::ValueId::Invalid;
  gir::ValueId transforms = gir::ValueId::Invalid;
  gir::ValueId previous_transforms = gir::ValueId::Invalid;
  gir::ValueId materials = gir::ValueId::Invalid;
  u32 mesh_instance_count = 0;
  // enough for every instance at its most detailed LOD
  u32 max_meshlet_instance_count = 0;
};

// what the camera sees
struct VisBuffer {
  // R32Uint, 24 bits of meshlet instance and 8 of triangle, ~0 where nothing was drawn
  gir::ValueId ids = gir::ValueId::Invalid;
  // reversed, 0 is far
  gir::ValueId depth = gir::ValueId::Invalid;
  // a single texel unless its view is the one shown
  gir::ValueId overdraw = gir::ValueId::Invalid;
};

// the meshlets of every mesh that survived
struct VisibleMeshes {
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  // a GPU::MeshletInstanceVisibility
  gir::ValueId counts = gir::ValueId::Invalid;
  gir::ValueId cull_meshlets_command = gir::ValueId::Invalid;
};

// the ones of those that survived on their own
struct VisibleMeshlets {
  // into `VisibleMeshes::meshlet_instances`
  gir::ValueId indices = gir::ValueId::Invalid;
  gir::ValueId cull_triangles_command = gir::ValueId::Invalid;
};

// what survived culling
struct VisibleGeometry {
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  // a visbuffer texel per corner, which the vertex shader pulls the vertex from
  gir::ValueId indices = gir::ValueId::Invalid;
  gir::ValueId draw_command = gir::ValueId::Invalid;
};

auto cull_meshes(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleMeshes;

// empty, for the pass that culls meshlets to fill
auto create_visible_meshlets(gir::Module& module, const SceneValues& scene) -> VisibleMeshlets;

auto cull_triangles(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleMeshes& meshes,
  const VisibleMeshlets& meshlets,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleGeometry;

// all three steps for a camera, which picks the LODs too
auto cull_geometry(
  gir::Module& module, const RenderContext& render_context, const SceneValues& scene, const GPU::CullCamera& cull_camera
) -> VisibleGeometry;
} // namespace ox
