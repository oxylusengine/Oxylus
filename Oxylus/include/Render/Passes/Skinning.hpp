#pragma once

#include <gir/types.hpp>
#include <vector>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct SceneValues;

// the vertices of every mesh a skeleton bends, which its instances use instead of the ones of their mesh. They only
// change with the pose
struct Skinning {
  // one for every mesh with a new pose, gone once a frame has moved its vertices
  std::vector<GPU::SkinJob> jobs = {};
  // of all skinned meshes together, 0 when there is no memory for them
  u32 vertex_count = 0;

  // the bones of every skeleton, only written by uploads
  gir::Buffer bones = {};
  // the same for the pose they were last drawn in, null until one has moved
  gir::Buffer previous_bones = {};
  // all positions, then all normals, then all positions of the last frame, only written by `skin_vertices`
  gir::Buffer vertices = {};
  // whether what is in there is of no use to the instances
  bool is_stale = true;
  // the last frame that wrote to it
  u64 skinned_frame = 0;

  // room for `vertex_count` vertices. Does nothing when there already is, false when out of memory
  auto create(this Skinning& self) -> bool;
  auto destroy(this Skinning& self) -> void;

  // where in `vertices` the normals start
  auto normals_offset(this const Skinning& self) -> u64;
  auto previous_positions_offset(this const Skinning& self) -> u64;
};

// moves the vertices of the jobs to where the bones are now. Every pass that reads vertices has to declare what this
// returns. The buffers have to be created
auto skin_vertices(
  gir::Module& module, const RenderContext& render_context, Skinning& skinning, const SceneValues& scene
) -> gir::ValueId;
} // namespace ox
