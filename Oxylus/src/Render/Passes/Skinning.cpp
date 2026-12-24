#include "Render/Passes/Skinning.hpp"

#include <algorithm>
#include <gir/gir.hpp>
#include <glm/ext/vector_uint4_sized.hpp>

#include "Core/App.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"

namespace ox {
// the most any device asks of where a bound range starts
constexpr static auto RANGE_ALIGNMENT = 256_u64;
// the least any device allows
constexpr static auto MAX_GROUPS_X = 65535_u32;
// everything the last frame may have used it for
constexpr static auto VERTICES_ACCESS = gir::Access::ComputeWrite | gir::Access::ComputeRead | gir::Access::VertexRead |
                                        gir::Access::FragmentRead;

auto Skinning::normals_offset(this const Skinning& self) -> u64 {
  return ox::align_up(self.vertex_count * sizeof(glm::u16vec4), RANGE_ALIGNMENT);
}

auto Skinning::create(this Skinning& self) -> bool {
  ZoneScoped;

  const auto size = self.normals_offset() + self.vertex_count * sizeof(u32);
  if (self.vertices.size >= size) {
    return true;
  }

  auto& render_context = App::get_rendercontext();
  const auto grown = render_context.allocator().allocate_buffer({
    .size = std::max(size, self.vertices.size * 2),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "skinned vertices",
  });
  if (!grown) {
    return false;
  }

  render_context.free(self.vertices);
  self.vertices = *grown;
  self.is_stale = true;
  return true;
}

auto Skinning::destroy(this Skinning& self) -> void {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  render_context.free(self.bones);
  render_context.free(self.vertices);
  self = {};
}

auto skin_vertices(
  gir::Module& module, const RenderContext& render_context, Skinning& skinning, const SceneValues& scene
) -> gir::ValueId {
  ZoneScoped;

  const auto vertices = module.import_buffer(skinning.vertices, VERTICES_ACCESS);
  if (skinning.jobs.empty()) {
    return vertices;
  }

  const auto bones = module.import_buffer(skinning.bones, gir::Access::MemoryRead);
  const auto jobs = uploaded_buffer<GPU::SkinJob>(module, skinning.jobs, "skin jobs");
  const auto& last_job = skinning.jobs.back();
  const auto group_count = last_job.first_group +
                           (last_job.vertex_count + GPU::SKIN_GROUP_SIZE - 1) / GPU::SKIN_GROUP_SIZE;
  const auto push = GPU::SkinPush{
    .job_count = static_cast<u32>(skinning.jobs.size()),
    .groups_x = std::min(group_count, MAX_GROUPS_X),
  };

  module //
    .begin_compute(
      {{scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {bones, gir::Access::ComputeRead},
       {vertices, gir::Access::ComputeWrite},
       {jobs, gir::Access::ComputeRead}}
    )
    .with_name("skin vertices")
    .bind_compute_pipeline(render_context.pipeline("skin_vertices"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, bones)
    .bind_buffer_range(0, 3, vertices, 0, skinning.vertex_count * sizeof(glm::u16vec4))
    .bind_buffer_range(0, 4, vertices, skinning.normals_offset(), skinning.vertex_count * sizeof(u32))
    .bind_buffer(0, 5, jobs)
    .push_constants(push)
    .dispatch(push.groups_x, (group_count + push.groups_x - 1) / push.groups_x)
    .end_compute();

  skinning.jobs.clear();
  skinning.skinned_frame = render_context.num_frames;
  return vertices;
}
} // namespace ox
