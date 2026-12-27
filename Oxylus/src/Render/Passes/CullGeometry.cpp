#include "Render/Passes/CullGeometry.hpp"

#include <algorithm>
#include <bit>
#include <gir/gir.hpp>
#include <utility>

#include "Asset/Texture.hpp"
#include "Core/App.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Utils/Log.hpp"

namespace ox {
constexpr static auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;
constexpr static auto CAMERA_CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::SelectLOD;
// what the shader has bindings for
constexpr static auto MAX_HIZ_LEVELS = 13_u32;

auto VisibilityBits::create(this VisibilityBits& self, u64 count, std::string_view name) -> bool {
  ZoneScoped;

  const auto size = ox::align_up(count, 32_u64) / 8;
  if (self.buffer.size >= size) {
    return true;
  }

  const auto grown = App::get_rendercontext().allocator().allocate_buffer({
    .size = std::max(size, self.buffer.size * 2),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  if (!grown) {
    OX_LOG_ERROR("Failed to allocate the {} buffer ({}).", name, gir::to_string(grown.error()));
    return false;
  }

  self.destroy();
  self.buffer = *grown;
  self.is_cleared = false;

  return true;
}

auto VisibilityBits::destroy(this VisibilityBits& self) -> void { App::get_rendercontext().free(self.buffer); }

auto VisibilityBits::import(this VisibilityBits& self, gir::Module& module) -> gir::ValueId {
  const auto bits = module.import_buffer(self.buffer, self.access);
  self.access = App::get_rendercontext().use_mesh_shaders() ? gir::Access::TaskRW : gir::Access::ComputeRW;
  if (!self.is_cleared) {
    module.fill_buffer(bits, 0);
    self.is_cleared = true;
  }

  return bits;
}

static auto create_meshlet_list(gir::Module& module, const SceneValues& scene, std::string_view name) -> gir::ValueId {
  return module.transient_buffer({
    .size = static_cast<u64>(scene.max_meshlet_instance_count) * sizeof(GPU::MeshletInstance),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
}

// runs nothing until the pass before it counted something
static auto create_dispatch_command(gir::Module& module, std::string_view name) -> gir::ValueId {
  return filled_buffer(module, COMMAND_USAGE, GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1}, name);
}

auto cull_meshes(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  GPU::CullFlag flags
) -> VisibleMeshes {
  ZoneScoped;

  auto visible = VisibleMeshes{
    .meshlet_instances = create_meshlet_list(module, scene, "meshlet instances"),
    .counts = filled_buffer(module, gir::BufferUsage::Storage, GPU::MeshletInstanceVisibility{}, "meshlet counts"),
    .cull_meshlets_command = create_dispatch_command(module, "cull meshlets command"),
  };

  // what isn't routed lands with the opaque ones, whose list and command stand in then
  auto transparent_list = visible.meshlet_instances;
  auto blend_command = visible.cull_meshlets_command;
  auto refractor_command = visible.cull_meshlets_command;
  if (flags & (GPU::CullFlag::RouteBlend | GPU::CullFlag::RouteRefractors)) {
    transparent_list = create_meshlet_list(module, scene, "transparent meshlet instances");
    visible.transparent_meshlet_instances = transparent_list;
  }
  if (flags & GPU::CullFlag::RouteBlend) {
    blend_command = create_dispatch_command(module, "cull blend meshlets command");
    visible.cull_blend_meshlets_command = blend_command;
  }
  if (flags & GPU::CullFlag::RouteRefractors) {
    refractor_command = create_dispatch_command(module, "cull refractor meshlets command");
    visible.cull_refractor_meshlets_command = refractor_command;
  }

  module //
    .begin_compute(
      {{scene.meshes, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRW},
       {visible.meshlet_instances, gir::Access::ComputeWrite},
       {visible.counts, gir::Access::ComputeRW},
       {visible.cull_meshlets_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead},
       {transparent_list, gir::Access::ComputeWrite},
       {blend_command, gir::Access::ComputeRW},
       {refractor_command, gir::Access::ComputeRW}}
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
    .bind_buffer(0, 7, transparent_list)
    .bind_buffer(0, 8, blend_command)
    .bind_buffer(0, 9, refractor_command)
    .specialize_constant(0, std::to_underlying(flags))
    .push_constants(cull_camera)
    .dispatch_invocations(scene.mesh_instance_count)
    .end_compute();

  return visible;
}

// leaves the meshlets to whoever draws them
static auto to_mesh_tasks(
  const VisibleMeshes& meshes,
  const GPU::CullCamera& cull_camera,
  gir::ValueId visibility,
  gir::ValueId hiz,
  GPU::CullFlag flags
) -> VisibleGeometry {
  return {
    .meshlet_instances = meshes.meshlet_instances,
    .draw_command = meshes.cull_meshlets_command,
    .tasks = MeshTasks{
      .counts = meshes.counts,
      .visibility = visibility,
      .hiz = hiz,
      .cull_camera = cull_camera,
      .flags = flags,
    },
  };
}

// a camera's flags for `cull_meshes`
static auto with_routes(GPU::CullFlag flags, const SceneValues& scene) -> GPU::CullFlag {
  flags |= scene.has_blend_materials ? GPU::CullFlag::RouteBlend : GPU::CullFlag::None;
  flags |= scene.has_refractor_materials ? GPU::CullFlag::RouteRefractors : GPU::CullFlag::None;

  return flags;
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
    .cull_triangles_command = create_dispatch_command(module, "cull triangles command"),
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
       {scene.skinned_vertices, gir::Access::ComputeRead},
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
) -> CameraGeometry {
  ZoneScoped;

  const auto meshes = cull_meshes(module, render_context, scene, cull_camera, with_routes(CAMERA_CULL_FLAGS, scene));
  if (render_context.use_mesh_shaders()) {
    // nothing remembers what was visible, so the counts are only there to be bound
    const auto hiz = create_empty_hiz(module);
    return {
      .meshes = meshes,
      .visible = to_mesh_tasks(meshes, cull_camera, meshes.counts, hiz, CAMERA_CULL_FLAGS),
    };
  }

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
  return {
    .meshes = meshes,
    .meshlets = meshlets,
    .visible = cull_triangles(module, render_context, scene, meshes, meshlets, indices, cull_camera, CAMERA_CULL_FLAGS),
  };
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

  auto pass = //
    module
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

auto create_empty_hiz(gir::Module& module) -> gir::ValueId {
  const auto hiz = module.transient_image({
    .extent = {1, 1, 1},
    .format = gir::Format::R32Float,
    .usage = gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "empty hiz",
  });
  // nothing is behind the furthest depth
  module.clear(hiz, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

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
  gir::ValueId hiz
) -> CameraGeometry {
  ZoneScoped;

  constexpr auto CULL_FLAGS = CAMERA_CULL_FLAGS | GPU::CullFlag::TestOcclusion;

  const auto meshes = cull_meshes(module, render_context, scene, cull_camera, with_routes(CULL_FLAGS, scene));
  if (render_context.use_mesh_shaders()) {
    return {.meshes = meshes, .visible = to_mesh_tasks(meshes, cull_camera, visibility, hiz, CULL_FLAGS)};
  }

  const auto meshlets = create_visible_meshlets(module, scene);
  cull_meshlets_by_occlusion(
    module,
    render_context,
    scene,
    meshes,
    meshlets,
    cull_camera,
    visibility,
    hiz,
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
  const CameraGeometry& early
) -> VisibleGeometry {
  ZoneScoped;

  constexpr auto CULL_FLAGS = CAMERA_CULL_FLAGS | GPU::CullFlag::TestOcclusion | GPU::CullFlag::LatePass;

  if (render_context.use_mesh_shaders()) {
    return to_mesh_tasks(early.meshes, cull_camera, visibility, hiz, CULL_FLAGS);
  }

  // they go behind the early ones in the same list, but are counted on their own
  const auto meshlets = VisibleMeshlets{
    .indices = early.meshlets.indices,
    .cull_triangles_command = create_dispatch_command(module, "cull late triangles command"),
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

auto cull_transparent_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const GPU::CullCamera& cull_camera,
  gir::ValueId hiz,
  const CameraGeometry& opaque,
  GPU::MaterialClass material_class
) -> VisibleGeometry {
  ZoneScoped;

  const auto is_refractor = material_class == GPU::MaterialClass::Refractor;
  const auto cull_flags = GPU::CullFlag::TestFrustum | GPU::CullFlag::Transparent |
                          (is_refractor ? GPU::CullFlag::RefractorList : GPU::CullFlag::None);

  if (hiz == gir::ValueId::Invalid) {
    hiz = create_empty_hiz(module);
  }

  const auto meshes = VisibleMeshes{
    .meshlet_instances = opaque.meshes.transparent_meshlet_instances,
    .counts = opaque.meshes.counts,
    .cull_meshlets_command = is_refractor ? opaque.meshes.cull_refractor_meshlets_command
                                          : opaque.meshes.cull_blend_meshlets_command,
  };
  // it has no visibility from the last frame, so the counts are only there to be bound
  const auto visibility = meshes.counts;
  if (render_context.use_mesh_shaders()) {
    return to_mesh_tasks(meshes, cull_camera, visibility, hiz, cull_flags);
  }

  const auto meshlets = VisibleMeshlets{
    .indices = opaque.meshlets.indices,
    .cull_triangles_command = create_dispatch_command(module, "cull transparent triangles command"),
  };
  cull_meshlets_by_occlusion(
    module,
    render_context,
    scene,
    meshes,
    meshlets,
    cull_camera,
    visibility,
    hiz,
    cull_flags,
    is_refractor ? "cull refractor meshlets" : "cull blend meshlets"
  );

  return cull_triangles(
    module,
    render_context,
    scene,
    meshes,
    meshlets,
    opaque.visible.indices,
    cull_camera,
    cull_flags
  );
}
} // namespace ox
