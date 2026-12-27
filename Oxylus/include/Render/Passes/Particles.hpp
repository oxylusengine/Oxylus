#pragma once

#include <gir/types.hpp>
#include <glm/vec4.hpp>
#include <vector>

#include "Render/Fwd.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct LightingValues;
struct SceneColor;

// what every particle of an emitter is drawn as, instead of a billboard
struct ParticleMesh {
  GPU::Mesh mesh = {};
  u32 emitter_index = 0;
  // where in the buffer of its model the triangles are
  gir::Buffer buffer = {};
  u64 index_offset = 0;
  u32 index_count = 0;
};

// the particles of a scene. The GPU moves them by the programs of their emitters, the CPU only decides how many are
// born
struct Particles {
  // the emitters of this frame, each with a range of the buffers below to itself
  std::vector<GPU::ParticleEmitter> emitters = {};
  std::vector<GPU::ParticleInstruction> instructions = {};
  std::vector<glm::vec4> constants = {};
  std::vector<ParticleMesh> meshes = {};
  // of all emitters together
  u32 capacity = 0;
  u32 spawn_count = 0;
  bool is_sorted = false;

  // what the GPU keeps between frames. Every frame ends with the same last use of each, which is what the next one
  // imports it at
  gir::Buffer particles = {};
  // indices into it, of the ones that live and of the ones that are free
  gir::Buffer alive_list = {};
  gir::Buffer dead_list = {};
  // how many are free, for every emitter
  gir::Buffer dead_counts = {};
  gir::Buffer counters = {};
  // whether the ranges aren't the ones the buffers were filled for, which starts all particles over
  bool is_stale = true;
  // the frame that did so last
  u64 reset_frame = 0;

  // room for `capacity` particles. Does nothing when there already is, false when out of memory
  auto create(this Particles& self) -> bool;
  auto destroy(this Particles& self) -> void;
};

// the particles as this frame draws them
struct ParticleValues {
  gir::ValueId particles = gir::ValueId::Invalid;
  // which one to draw when, from the farthest to the nearest if they are sorted
  gir::ValueId order = gir::ValueId::Invalid;
  gir::ValueId emitters = gir::ValueId::Invalid;
  gir::ValueId draw_command = gir::ValueId::Invalid;
  // one for each of `Particles::meshes`
  gir::ValueId mesh_draw_commands = gir::ValueId::Invalid;
};

// moves the particles on by a frame, with the new ones added and the dead ones removed. Some bounce off what is in
// `depth`. The particles have to be created
auto simulate_particles(
  gir::Module& module,
  const RenderContext& render_context,
  Particles& particles,
  gir::ValueId camera_buffer,
  gir::ValueId depth
) -> ParticleValues;

// draws over the lit scene, glass and what blends included, wherever nothing in `depth` is in front
auto draw_particles(
  gir::Module& module,
  RenderContext& render_context,
  const Particles& particles,
  const ParticleValues& values,
  const LightingValues& lighting,
  gir::ValueId camera_buffer,
  gir::ValueId materials,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void;
} // namespace ox
