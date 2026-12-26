#include "Render/Passes/Particles.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <bit>
#include <gir/gir.hpp>
#include <span>

#include "Core/App.hpp"
#include "Render/Passes/Lighting.hpp"
#include "Render/Passes/Upscale.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"

namespace ox {
constexpr static auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;
// they are hidden by what is opaque, but not by each other
constexpr static auto PARTICLE_DEPTH = gir::DepthState{
  .is_test_enabled = true,
  .is_write_enabled = false,
  .compare_op = gir::CompareOp::GreaterOrEqual,
};

auto Particles::create(this Particles& self) -> bool {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  const auto reserve = [&self, &render_context](gir::Buffer& buffer, u64 size, std::string_view name) -> bool {
    if (buffer.size >= size) {
      return true;
    }

    const auto grown = render_context.allocator().allocate_buffer({
      .size = size,
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferSrc | gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuOnly,
      .name = name,
    });
    if (!grown) {
      return false;
    }

    render_context.free(buffer);
    buffer = *grown;
    self.is_stale = true;
    return true;
  };

  return reserve(self.particles, self.capacity * sizeof(GPU::Particle), "particles") &&
         reserve(self.alive_list, self.capacity * sizeof(u32), "alive particles") &&
         reserve(self.dead_list, self.capacity * sizeof(u32), "dead particles") &&
         reserve(self.dead_counts, self.emitters.size() * sizeof(u32), "dead particle counts") &&
         reserve(self.counters, sizeof(GPU::ParticleCounters), "particle counters");
}

auto Particles::destroy(this Particles& self) -> void {
  ZoneScoped;

  for (auto* buffer : {&self.particles, &self.alive_list, &self.dead_list, &self.dead_counts, &self.counters}) {
    App::get_rendercontext().free(*buffer);
    *buffer = {};
  }
  self.is_stale = true;
}

static auto storage_buffer(gir::Module& module, u64 size, std::string_view name, gir::BufferUsage usage = {})
  -> gir::ValueId {
  return module.transient_buffer({
    .size = size,
    .usage = gir::BufferUsage::Storage | usage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
}

// from the farthest to the nearest. A bitonic sort, so it works on a power of two and the rest of `order` is filled up
// with what sorts last
static auto sort_particles(
  gir::Module& module, const RenderContext& render_context, gir::ValueId order, gir::ValueId counters, u32 sorted_count
) -> void {
  ZoneScoped;

  module //
    .begin_compute({{order, gir::Access::ComputeRW}, {counters, gir::Access::ComputeRead}})
    .with_name("sort particle groups")
    .bind_compute_pipeline(render_context.pipeline("particle_sort_local"))
    .bind_buffer(0, 0, order)
    .bind_buffer(0, 1, counters)
    .push_constants(PushConstants(sorted_count))
    .dispatch_invocations(sorted_count, 1, 1)
    .end_compute();

  for (auto length = GPU::PARTICLE_SORT_GROUP * 2; length <= sorted_count; length *= 2) {
    for (auto distance = length / 2; distance >= GPU::PARTICLE_SORT_GROUP; distance /= 2) {
      module //
        .begin_compute({{order, gir::Access::ComputeRW}})
        .with_name("sort distant particles")
        .bind_compute_pipeline(render_context.pipeline("particle_sort_step"))
        .bind_buffer(0, 0, order)
        .push_constants(PushConstants(sorted_count, length, distance))
        .dispatch_invocations(sorted_count, 1, 1)
        .end_compute();
    }

    module //
      .begin_compute({{order, gir::Access::ComputeRW}})
      .with_name("merge particle groups")
      .bind_compute_pipeline(render_context.pipeline("particle_sort_merge"))
      .bind_buffer(0, 0, order)
      .push_constants(PushConstants(sorted_count, length))
      .dispatch_invocations(sorted_count, 1, 1)
      .end_compute();
  }
}

auto simulate_particles(
  gir::Module& module,
  const RenderContext& render_context,
  Particles& particles,
  gir::ValueId camera_buffer,
  gir::ValueId depth
) -> ParticleValues {
  ZoneScoped;

  const auto pool = module.import_buffer(particles.particles, gir::Access::VertexRead);
  const auto alive_list = module.import_buffer(particles.alive_list, gir::Access::ComputeWrite);
  const auto dead_list = module.import_buffer(particles.dead_list, gir::Access::ComputeRW);
  const auto dead_counts = module.import_buffer(particles.dead_counts, gir::Access::ComputeRW);
  const auto counters = module.import_buffer(particles.counters, gir::Access::ComputeRead);
  const auto emitters = uploaded_buffer<GPU::ParticleEmitter>(module, particles.emitters, "particle emitters");
  const auto instructions = uploaded_buffer<GPU::ParticleInstruction>(
    module,
    particles.instructions,
    "particle instructions"
  );
  const auto constants = uploaded_buffer<glm::vec4>(module, particles.constants, "particle constants");

  // a frame that was dropped didn't start anything over
  const auto is_reset_dropped = render_context.last_dropped_frame != 0 &&
                                particles.reset_frame == render_context.last_dropped_frame;
  if (particles.is_stale || is_reset_dropped) {
    auto capacities = ankerl::svector<u32, 32>{};
    for (const auto& emitter : particles.emitters) {
      capacities.push_back(emitter.capacity);
    }

    module.fill_buffer(counters, 0).update_buffer(dead_counts, gir::bytes_of(capacities));
    module //
      .begin_compute({{dead_list, gir::Access::ComputeWrite}, {pool, gir::Access::ComputeWrite}})
      .with_name("start particles over")
      .bind_compute_pipeline(render_context.pipeline("particle_init"))
      .bind_buffer(0, 0, dead_list)
      .bind_buffer(0, 1, pool)
      .push_constants(PushConstants(particles.capacity))
      .dispatch_invocations(particles.capacity, 1, 1)
      .end_compute();

    particles.is_stale = false;
    particles.reset_frame = render_context.num_frames;
  }

  // the list is written anew below while the one of the last frame is still read
  const auto alive_list_size = particles.capacity * sizeof(u32);
  const auto
    was_alive_list = storage_buffer(module, alive_list_size, "last alive particles", gir::BufferUsage::TransferDst);
  module.copy_buffer(alive_list, was_alive_list, {.size = alive_list_size});

  module //
    .begin_compute({{counters, gir::Access::ComputeRW}})
    .with_name("prepare particle counters")
    .bind_compute_pipeline(render_context.pipeline("particle_prepare"))
    .bind_buffer(0, 0, counters)
    .dispatch(1, 1, 1)
    .end_compute();

  if (particles.spawn_count > 0) {
    module //
      .begin_compute(
        {{pool, gir::Access::ComputeRW},
         {dead_list, gir::Access::ComputeRead},
         {dead_counts, gir::Access::ComputeRW},
         {was_alive_list, gir::Access::ComputeWrite},
         {counters, gir::Access::ComputeRW},
         {emitters, gir::Access::ComputeRead},
         {instructions, gir::Access::ComputeRead},
         {constants, gir::Access::ComputeRead}}
      )
      .with_name("spawn particles")
      .bind_compute_pipeline(render_context.pipeline("particle_emit"))
      .bind_buffer(0, 0, pool)
      .bind_buffer(0, 1, dead_list)
      .bind_buffer(0, 2, dead_counts)
      .bind_buffer(0, 3, was_alive_list)
      .bind_buffer(0, 4, counters)
      .bind_buffer(0, 5, emitters)
      .bind_buffer(0, 6, instructions)
      .bind_buffer(0, 7, constants)
      .push_constants(PushConstants(particles.spawn_count, static_cast<u32>(particles.emitters.size())))
      .dispatch_invocations(particles.spawn_count, 1, 1)
      .end_compute();
  }

  const auto simulate_command = storage_buffer(
    module,
    sizeof(GPU::DispatchIndirectCommand),
    "simulate particles command",
    gir::BufferUsage::Indirect
  );
  module //
    .begin_compute({{counters, gir::Access::ComputeRead}, {simulate_command, gir::Access::ComputeWrite}})
    .with_name("build simulate particles command")
    .bind_compute_pipeline(render_context.pipeline("particle_build_dispatch_args"))
    .bind_buffer(0, 0, counters)
    .bind_buffer(0, 1, simulate_command)
    .dispatch(1, 1, 1)
    .end_compute();

  const auto sorted_count = std::bit_ceil(std::max(particles.capacity, GPU::PARTICLE_SORT_GROUP));
  const auto order = storage_buffer(
    module,
    (particles.is_sorted ? sorted_count : particles.capacity) * sizeof(GPU::ParticleSortKey),
    "particle order"
  );
  module //
    .begin_compute(
      {{simulate_command, gir::Access::IndirectRead},
       {pool, gir::Access::ComputeRW},
       {was_alive_list, gir::Access::ComputeRead},
       {alive_list, gir::Access::ComputeWrite},
       {dead_list, gir::Access::ComputeRW},
       {dead_counts, gir::Access::ComputeRW},
       {counters, gir::Access::ComputeRW},
       {emitters, gir::Access::ComputeRead},
       {instructions, gir::Access::ComputeRead},
       {constants, gir::Access::ComputeRead},
       {order, gir::Access::ComputeWrite},
       {camera_buffer, gir::Access::ComputeUniformRead},
       {depth, gir::Access::ComputeSampled}}
    )
    .with_name("simulate particles")
    .bind_compute_pipeline(render_context.pipeline("particle_simulate"))
    .bind_buffer(0, 0, pool)
    .bind_buffer(0, 1, was_alive_list)
    .bind_buffer(0, 2, alive_list)
    .bind_buffer(0, 3, dead_list)
    .bind_buffer(0, 4, dead_counts)
    .bind_buffer(0, 5, counters)
    .bind_buffer(0, 6, emitters)
    .bind_buffer(0, 7, instructions)
    .bind_buffer(0, 8, constants)
    .bind_buffer(0, 9, order)
    .bind_buffer(0, 10, camera_buffer)
    .bind_image(0, 11, depth)
    .dispatch_indirect(simulate_command)
    .end_compute();

  if (particles.is_sorted) {
    sort_particles(module, render_context, order, counters, sorted_count);
  }

  auto index_counts = ankerl::svector<u32, 16>{};
  for (const auto& mesh : particles.meshes) {
    index_counts.push_back(mesh.index_count);
  }

  const auto mesh_count = static_cast<u32>(particles.meshes.size());
  const auto index_counts_buffer = uploaded_buffer<u32>(module, index_counts, "particle mesh index counts");
  const auto draw_command = storage_buffer(
    module,
    sizeof(GPU::DrawIndirectCommand),
    "draw particles command",
    gir::BufferUsage::Indirect
  );
  const auto mesh_draw_commands = storage_buffer(
    module,
    std::max(mesh_count, 1_u32) * sizeof(GPU::DrawIndexedIndirectCommand),
    "draw particle meshes commands",
    gir::BufferUsage::Indirect
  );
  module //
    .begin_compute(
      {{counters, gir::Access::ComputeRead},
       {draw_command, gir::Access::ComputeWrite},
       {mesh_draw_commands, gir::Access::ComputeWrite},
       {index_counts_buffer, gir::Access::ComputeRead}}
    )
    .with_name("build draw particles commands")
    .bind_compute_pipeline(render_context.pipeline("particle_build_draw_args"))
    .bind_buffer(0, 0, counters)
    .bind_buffer(0, 1, draw_command)
    .bind_buffer(0, 2, mesh_draw_commands)
    .bind_buffer(0, 3, index_counts_buffer)
    .push_constants(PushConstants(mesh_count))
    .dispatch_invocations(std::max(mesh_count, 1_u32), 1, 1)
    .end_compute();

  return {
    .particles = pool,
    .order = order,
    .emitters = emitters,
    .draw_command = draw_command,
    .mesh_draw_commands = mesh_draw_commands,
  };
}

static auto draw_billboards(
  gir::Module& module,
  RenderContext& render_context,
  const ParticleValues& values,
  gir::ValueId froxels,
  gir::ValueId camera_buffer,
  gir::ValueId materials,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{scene_color.color, gir::Access::ColorRW},
       {scene_color.reactive, gir::Access::ColorRW},
       {depth, gir::Access::DepthStencilRead | gir::Access::FragmentSampled},
       {values.draw_command, gir::Access::IndirectRead},
       {values.order, gir::Access::VertexRead},
       {values.particles, gir::Access::VertexRead},
       {values.emitters, gir::Access::VertexRead},
       {camera_buffer, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead},
       {materials, gir::Access::FragmentRead},
       {froxels, gir::Access::FragmentSampled}}
    )
    .with_name("particle billboards")
    .bind_graphics_pipeline(render_context.pipeline("particle_billboard"))
    .set_depth(PARTICLE_DEPTH)
    .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
    .set_color_blend(1, REACTIVE_BLEND)
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, values.order)
    .bind_buffer(0, 1, values.particles)
    .bind_buffer(0, 2, values.emitters)
    .bind_buffer(0, 3, camera_buffer)
    .bind_image(0, 4, depth)
    .bind_image(0, 5, froxels)
    .bind_sampler(0, 6, render_context.sampler_handle(LinearSamplerClamped))
    .push_constant_address(0, materials)
    .draw_indirect(values.draw_command, 1)
    .end_rendering();
}

static auto draw_meshes(
  gir::Module& module,
  RenderContext& render_context,
  std::span<const ParticleMesh> meshes,
  const ParticleValues& values,
  gir::ValueId froxels,
  gir::ValueId camera_buffer,
  gir::ValueId materials,
  gir::ValueId depth,
  const SceneColor& scene_color
) -> void {
  ZoneScoped;

  auto gpu_meshes = ankerl::svector<GPU::Mesh, 4>{};
  auto index_buffers = ankerl::svector<gir::ValueId, 16>{};
  for (const auto& mesh : meshes) {
    gpu_meshes.push_back(mesh.mesh);
    // emitters may share one, which is imported once
    index_buffers.push_back(module.import_buffer(mesh.buffer, gir::Access::MemoryRead));
  }

  const auto meshes_buffer = uploaded_buffer<GPU::Mesh>(module, gpu_meshes, "particle meshes");
  auto accesses = ankerl::svector<gir::ResourceAccess, 16>{
    {scene_color.color, gir::Access::ColorRW},
    {scene_color.reactive, gir::Access::ColorRW},
    {depth, gir::Access::DepthStencilRead},
    {values.mesh_draw_commands, gir::Access::IndirectRead},
    {values.order, gir::Access::VertexRead},
    {values.particles, gir::Access::VertexRead},
    {values.emitters, gir::Access::VertexRead},
    {meshes_buffer, gir::Access::VertexRead},
    {camera_buffer, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead},
    {materials, gir::Access::FragmentRead},
    {froxels, gir::Access::FragmentSampled},
  };
  for (const auto index_buffer : index_buffers) {
    accesses.push_back({index_buffer, gir::Access::IndexRead | gir::Access::VertexRead});
  }

  auto pass = module //
                .begin_rendering(accesses)
                .with_name("particle meshes")
                .bind_graphics_pipeline(render_context.pipeline("particle_mesh"))
                .set_depth(PARTICLE_DEPTH)
                .set_rasterization({.cull_mode = gir::CullMode::Back})
                .set_color_blend(0, gir::BlendPreset::PremultipliedAlphaBlend)
                .set_color_blend(1, REACTIVE_BLEND)
                .set_viewport(0, gir::Rect2DSpec::framebuffer())
                .set_scissor(0, gir::Rect2DSpec::framebuffer())
                .bind_buffer(0, 0, values.order)
                .bind_buffer(0, 1, values.particles)
                .bind_buffer(0, 2, values.emitters)
                .bind_buffer(0, 3, camera_buffer)
                .bind_image(0, 5, froxels)
                .bind_sampler(0, 6, render_context.sampler_handle(LinearSamplerClamped))
                .push_constant_address(0, materials)
                .push_constant_address(8, meshes_buffer);
  for (auto i = 0_u32; i < meshes.size(); i++) {
    pass //
      .push_constants_at(16, PushConstants(i, meshes[i].emitter_index))
      .bind_index_buffer(index_buffers[i], gir::IndexType::U32, meshes[i].index_offset)
      .draw_indexed_indirect(values.mesh_draw_commands, 1, i * sizeof(GPU::DrawIndexedIndirectCommand));
  }
  pass.end_rendering();
}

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
) -> void {
  ZoneScoped;

  // even when every emitter draws meshes, the next frame counts on this being the last use of the particles
  draw_billboards(module, render_context, values, lighting.froxels, camera_buffer, materials, depth, scene_color);
  if (!particles.meshes.empty()) {
    draw_meshes(
      module,
      render_context,
      particles.meshes,
      values,
      lighting.froxels,
      camera_buffer,
      materials,
      depth,
      scene_color
    );
  }
}
} // namespace ox
