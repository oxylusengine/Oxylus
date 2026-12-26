#pragma once

#include <gir/types.hpp>
#include <string_view>

#include "Core/Option.hpp"
#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
// what every pass over the scene's geometry reads
struct SceneValues {
  gir::ValueId camera = gir::ValueId::Invalid;
  gir::ValueId meshes = gir::ValueId::Invalid;
  // a copy of its own for every view, because culling writes the LOD it picked into it
  gir::ValueId mesh_instances = gir::ValueId::Invalid;
  // what the skinned ones of those point at instead of the vertices of their mesh. `meshes` again while there are
  // none, so every pass that reads vertices can declare it
  gir::ValueId skinned_vertices = gir::ValueId::Invalid;
  gir::ValueId transforms = gir::ValueId::Invalid;
  gir::ValueId previous_transforms = gir::ValueId::Invalid;
  gir::ValueId materials = gir::ValueId::Invalid;
  u32 mesh_instance_count = 0;
  // enough for every instance at its most detailed LOD
  u32 max_meshlet_instance_count = 0;
  // whether a camera keeps what blends and what refracts apart from what is opaque
  bool has_blend_materials = false;
  bool has_refractor_materials = false;
};

// the nearest surface behind every pixel
struct VisBuffer {
  // R32Uint, 24 bits of meshlet instance and 8 of triangle, ~0 where nothing was drawn
  gir::ValueId ids = gir::ValueId::Invalid;
  // reversed, 0 is far
  gir::ValueId depth = gir::ValueId::Invalid;
  // a single texel unless its view is the one shown
  gir::ValueId overdraw = gir::ValueId::Invalid;
  // the list `ids` counts in, and the instances with the LODs that list was made for
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  gir::ValueId mesh_instances = gir::ValueId::Invalid;
};

// the meshlets of every mesh that survived
struct VisibleMeshes {
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  // a GPU::MeshletInstanceVisibility
  gir::ValueId counts = gir::ValueId::Invalid;
  // a group for every 64 of them, of a compute shader or of a task shader
  gir::ValueId cull_meshlets_command = gir::ValueId::Invalid;
  // the ones that aren't opaque share a list, what blends fills it from the front and what refracts from the back.
  // All three are Invalid when their kind isn't kept apart
  gir::ValueId transparent_meshlet_instances = gir::ValueId::Invalid;
  gir::ValueId cull_blend_meshlets_command = gir::ValueId::Invalid;
  gir::ValueId cull_refractor_meshlets_command = gir::ValueId::Invalid;
};

// the ones of those that survived on their own, Invalid when task shaders cull them
struct VisibleMeshlets {
  // into `VisibleMeshes::meshlet_instances`
  gir::ValueId indices = gir::ValueId::Invalid;
  gir::ValueId cull_triangles_command = gir::ValueId::Invalid;
};

// what the task shader of a draw culls meshlets with, its mesh shader does the triangles
struct MeshTasks {
  // `VisibleMeshes::counts`
  gir::ValueId counts = gir::ValueId::Invalid;
  // a bit for every meshlet that was visible in the last frame, which the draw updates. Only there to be bound without
  // `GPU::CullFlag::TestOcclusion`
  gir::ValueId visibility = gir::ValueId::Invalid;
  gir::ValueId hiz = gir::ValueId::Invalid;
  GPU::CullCamera cull_camera = {};
  GPU::CullFlag flags = GPU::CullFlag::None;
};

// what survived culling
struct VisibleGeometry {
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  // a visbuffer texel per corner, which the vertex shader pulls the vertex from. Invalid with `tasks`
  gir::ValueId indices = gir::ValueId::Invalid;
  // draws the indices, or runs `tasks`
  gir::ValueId draw_command = gir::ValueId::Invalid;
  // there when mesh shaders are used, then only whole meshes are culled so far
  option<MeshTasks> tasks = nullopt;
};

// what survived for a camera, with what the draws after it need to go on from there
struct CameraGeometry {
  VisibleMeshes meshes = {};
  VisibleMeshlets meshlets = {};
  VisibleGeometry visible = {};
};

// a bit for everything that was visible in the last frame. It only decides which of the two draws of a frame something
// is in, so it may hold anything
struct VisibilityBits {
  gir::Buffer buffer = {};
  // what culled last, a compute shader or a task shader
  gir::Access access = gir::Access::ComputeRW;
  bool is_cleared = false;

  // makes room for `count` of them. False when out of memory, which is logged
  auto create(this VisibilityBits& self, u64 count, std::string_view name) -> bool;
  auto destroy(this VisibilityBits& self) -> void;
  // only culling writes it, so every module finds it the way that left it. Whoever imports it has to cull with it
  auto import(this VisibilityBits& self, gir::Module& module) -> gir::ValueId;
};

auto cull_meshes(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleMeshes;

// both empty, for the passes that cull meshlets and triangles to fill
auto create_visible_meshlets(gir::Module& module, const SceneValues& scene) -> VisibleMeshlets;
auto create_visible_indices(gir::Module& module, const SceneValues& scene) -> gir::ValueId;

auto cull_triangles(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleMeshes& meshes,
  const VisibleMeshlets& meshlets,
  gir::ValueId indices,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleGeometry;

// all three steps for a camera, which picks the LODs too. With mesh shaders the last two are up to the draw, here and
// in everything below that culls
auto cull_geometry(
  gir::Module& module, const RenderContext& render_context, const SceneValues& scene, const GPU::CullCamera& cull_camera
) -> CameraGeometry;

// a mip chain of the furthest depth, so one texel tells what is hidden behind everything it covers
auto generate_hiz(gir::Module& module, RenderContext& render_context, gir::ValueId depth) -> gir::ValueId;

// one that hides nothing, for shaders that always test against one
auto create_empty_hiz(gir::Module& module) -> gir::ValueId;

// what was visible last frame. Drawing it first gives a depth that hides most of the rest. `visibility` has a bit for
// every meshlet. The shader wants an image to test against, but doesn't at this point, so `hiz` is only there to be
// bound
auto cull_early_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId hiz
) -> CameraGeometry;

// what wasn't in `early` and isn't hidden behind it, so nothing shows up a frame late. Updates `visibility` for the
// next frame, and reuses the indices of `early`, which has to be drawn by now
auto cull_late_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId hiz,
  const CameraGeometry& early
) -> VisibleGeometry;

// what blends or what refracts, which `opaque` kept apart. `hiz` is Invalid when nothing hides it. Reuses the indices
// of `opaque`, so that and whatever else reused them has to be drawn by now
auto cull_transparent_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz,
  const CameraGeometry& opaque,
  GPU::MaterialClass material_class
) -> VisibleGeometry;
} // namespace ox
