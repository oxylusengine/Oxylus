#include "Render/RendererInstance.hpp"

#include <algorithm>
#include <gir/gir.hpp>
#include <utility>

#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Memory/Stack.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Renderer.hpp"
#include "Render/Utils/ArrayUpload.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"
#include "Utils/OxMath.hpp"

namespace ox {
constexpr static auto OVERDRAW_HEATMAP_SCALE = 5.0f;

// what every pass over the scene's geometry reads
struct SceneValues {
  gir::ValueId camera = gir::ValueId::Invalid;
  gir::ValueId meshes = gir::ValueId::Invalid;
  // this view's own copy, because culling writes the LOD it picked into it
  gir::ValueId mesh_instances = gir::ValueId::Invalid;
  gir::ValueId transforms = gir::ValueId::Invalid;
  gir::ValueId previous_transforms = gir::ValueId::Invalid;
  gir::ValueId materials = gir::ValueId::Invalid;
};

// what survived culling
struct VisibleGeometry {
  gir::ValueId meshlet_instances = gir::ValueId::Invalid;
  // a visbuffer texel per corner, which the vertex shader pulls the vertex from
  gir::ValueId indices = gir::ValueId::Invalid;
  gir::ValueId draw_command = gir::ValueId::Invalid;
};

struct VisBuffer {
  // R32Uint, 24 bits of meshlet instance and 8 of triangle, ~0 where nothing was drawn
  gir::ValueId ids = gir::ValueId::Invalid;
  // reversed, 0 is far
  gir::ValueId depth = gir::ValueId::Invalid;
  // a single texel unless its view is the one shown
  gir::ValueId overdraw = gir::ValueId::Invalid;
};

struct GBuffer {
  // baked occlusion in alpha
  gir::ValueId albedo = gir::ValueId::Invalid;
  // octahedral, mapped in xy and geometric in zw
  gir::ValueId normal = gir::ValueId::Invalid;
  gir::ValueId emissive = gir::ValueId::Invalid;
  gir::ValueId metallic_roughness = gir::ValueId::Invalid;
  gir::ValueId velocity = gir::ValueId::Invalid;
};

// the views what is drawn so far can fill in. Everything else shows albedo, until there is light to show it in
static auto to_shown_view(GPU::DebugView view) -> GPU::DebugView {
  switch (view) {
    case GPU::DebugView::Triangles      :
    case GPU::DebugView::Meshlets       :
    case GPU::DebugView::Overdraw       :
    case GPU::DebugView::Materials      :
    case GPU::DebugView::MeshInstances  :
    case GPU::DebugView::MeshLods       :
    case GPU::DebugView::Normal         :
    case GPU::DebugView::Emissive       :
    case GPU::DebugView::Metallic       :
    case GPU::DebugView::Roughness      :
    case GPU::DebugView::BakedOcclusion :
    case GPU::DebugView::GeometricNormal: return view;
    default                             : return GPU::DebugView::Albedo;
  }
}

// a buffer that starts out as `value`
template <typename T>
static auto filled_buffer(gir::Module& module, gir::BufferUsage usage, const T& value, std::string_view name)
  -> gir::ValueId {
  const auto buffer = module.transient_buffer({
    .size = sizeof(T),
    .usage = usage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  module.update_buffer(buffer, gir::bytes_of(value));

  return buffer;
}

static auto cull_geometry(
  gir::Module& module, const RenderContext& render_context, const SceneValues& scene, const GPU::CullCamera& cull_camera
) -> VisibleGeometry {
  ZoneScoped;

  constexpr auto CULL_FLAGS = GPU::CullFlag::TestFrustum | GPU::CullFlag::SelectLOD;
  constexpr auto COMMAND_USAGE = gir::BufferUsage::Storage | gir::BufferUsage::Indirect;

  const auto meshlet_count = static_cast<u64>(cull_camera.meshlet_instance_capacity);
  const auto meshlet_instances = module.transient_buffer({
    .size = meshlet_count * sizeof(GPU::MeshletInstance),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "meshlet instances",
  });
  const auto visible_meshlets = module.transient_buffer({
    .size = meshlet_count * sizeof(u32),
    .usage = gir::BufferUsage::Storage,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "visible meshlets",
  });
  const auto indices = module.transient_buffer({
    .size = meshlet_count * GPU::Mesh::MAX_MESHLET_PRIMITIVES * 3 * sizeof(u32),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::Index,
    .location = gir::MemoryLocation::GpuOnly,
    .name = "visible indices",
  });
  const auto
    counts = filled_buffer(module, gir::BufferUsage::Storage, GPU::MeshletInstanceVisibility{}, "meshlet counts");
  const auto cull_meshlets_command = filled_buffer(
    module,
    COMMAND_USAGE,
    GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
    "cull meshlets command"
  );
  const auto cull_triangles_command = filled_buffer(
    module,
    COMMAND_USAGE,
    GPU::DispatchIndirectCommand{.x = 0, .y = 1, .z = 1},
    "cull triangles command"
  );
  const auto draw_command = filled_buffer(
    module,
    COMMAND_USAGE,
    GPU::DrawIndexedIndirectCommand{.instance_count = 1},
    "draw visible geometry command"
  );

  // bindings 7 to 9 are the lists for transparent meshlets. Nothing is routed to them, so transparent meshes land with
  // the opaque ones, and the opaque list stands in
  module //
    .begin_compute(
      {{scene.meshes, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRW},
       {meshlet_instances, gir::Access::ComputeWrite},
       {counts, gir::Access::ComputeRW},
       {cull_meshlets_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull meshes")
    .bind_compute_pipeline(render_context.pipeline("cull_meshes"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.transforms)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, meshlet_instances)
    .bind_buffer(0, 4, counts)
    .bind_buffer(0, 5, cull_meshlets_command)
    .bind_buffer(0, 6, scene.materials)
    .bind_buffer(0, 7, meshlet_instances)
    .bind_buffer(0, 8, cull_meshlets_command)
    .bind_buffer(0, 9, cull_meshlets_command)
    .specialize_constant(0, std::to_underlying(CULL_FLAGS))
    .push_constants(cull_camera)
    .dispatch_invocations(cull_camera.mesh_instance_count)
    .end_compute();

  module //
    .begin_compute(
      {{cull_meshlets_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshlet_instances, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {counts, gir::Access::ComputeRead},
       {visible_meshlets, gir::Access::ComputeWrite},
       {cull_triangles_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull meshlets")
    .bind_compute_pipeline(render_context.pipeline("cull_meshlets"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshlet_instances)
    .bind_buffer(0, 3, scene.transforms)
    .bind_buffer(0, 4, counts)
    .bind_buffer(0, 5, visible_meshlets)
    .bind_buffer(0, 6, cull_triangles_command)
    .bind_buffer(0, 7, scene.materials)
    .specialize_constant(0, std::to_underlying(CULL_FLAGS))
    .push_constants(cull_camera)
    .dispatch_indirect(cull_meshlets_command)
    .end_compute();

  module //
    .begin_compute(
      {{cull_triangles_command, gir::Access::IndirectRead},
       {scene.meshes, gir::Access::ComputeRead},
       {scene.mesh_instances, gir::Access::ComputeRead},
       {meshlet_instances, gir::Access::ComputeRead},
       {counts, gir::Access::ComputeRead},
       {scene.transforms, gir::Access::ComputeRead},
       {visible_meshlets, gir::Access::ComputeRead},
       {indices, gir::Access::ComputeWrite},
       {draw_command, gir::Access::ComputeRW},
       {scene.materials, gir::Access::ComputeRead}}
    )
    .with_name("cull triangles")
    .bind_compute_pipeline(render_context.pipeline("cull_triangles"))
    .bind_buffer(0, 0, scene.meshes)
    .bind_buffer(0, 1, scene.mesh_instances)
    .bind_buffer(0, 2, meshlet_instances)
    .bind_buffer(0, 3, counts)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, visible_meshlets)
    .bind_buffer(0, 6, indices)
    .bind_buffer(0, 7, draw_command)
    .bind_buffer(0, 8, scene.materials)
    .specialize_constant(0, std::to_underlying(CULL_FLAGS))
    .push_constants(cull_camera)
    .dispatch_indirect(cull_triangles_command)
    .end_compute();

  return {.meshlet_instances = meshlet_instances, .indices = indices, .draw_command = draw_command};
}

static auto draw_visbuffer(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const gir::Extent3D& extent,
  bool is_counting_overdraw
) -> VisBuffer {
  ZoneScoped;

  const auto visbuffer = VisBuffer{
    .ids = module.transient_image({
      .extent = extent,
      .format = gir::Format::R32Uint,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
      .name = "visbuffer",
    }),
    .depth = module.transient_image({
      .extent = extent,
      .format = gir::Format::D32Float,
      .usage = gir::ImageUsage::DepthStencilAttachment | gir::ImageUsage::Sampled,
      .name = "depth",
    }),
    .overdraw = module.transient_image({
      .extent = is_counting_overdraw ? extent : gir::Extent3D{1, 1, 1},
      .format = gir::Format::R32Uint,
      .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "overdraw",
    }),
  };

  module.clear(visbuffer.ids, gir::ClearValue::color_u32({~0_u32, ~0_u32, ~0_u32, ~0_u32}))
    .clear(visbuffer.depth, gir::ClearValue::depth_stencil(0.0f))
    .clear(visbuffer.overdraw, gir::ClearValue::color_u32({0, 0, 0, 0}))
    .begin_rendering(
      {{visbuffer.ids, gir::Access::ColorRW},
       {visbuffer.depth, gir::Access::DepthStencilRW},
       {visbuffer.overdraw, gir::Access::FragmentRW},
       {visible.draw_command, gir::Access::IndirectRead},
       {visible.indices, gir::Access::IndexRead},
       {visible.meshlet_instances, gir::Access::VertexRead},
       {scene.camera, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.mesh_instances, gir::Access::VertexRead},
       {scene.transforms, gir::Access::VertexRead},
       {scene.materials, gir::Access::FragmentRead}}
    )
    .with_name("visbuffer encode")
    .bind_graphics_pipeline(render_context.pipeline("visbuffer_encode"))
    .set_depth(gir::DepthState::testing(gir::CompareOp::GreaterOrEqual))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_buffer(0, 1, scene.meshes)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, visible.meshlet_instances)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, scene.materials)
    .bind_image(0, 6, visbuffer.overdraw)
    .specialize_constant(0, is_counting_overdraw)
    .bind_index_buffer(visible.indices, gir::IndexType::U32)
    .draw_indexed_indirect(visible.draw_command, 1)
    .end_rendering();

  return visbuffer;
}

static auto decode_visbuffer(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const VisBuffer& visbuffer,
  const gir::Extent3D& extent
) -> GBuffer {
  ZoneScoped;

  const auto attachment = [&module, &extent](gir::Format format, std::string_view name) -> gir::ValueId {
    const auto image = module.transient_image({
      .extent = extent,
      .format = format,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
      .name = name,
    });
    module.clear(image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

    return image;
  };
  const auto gbuffer = GBuffer{
    .albedo = attachment(gir::Format::RGBA8Srgb, "albedo"),
    .normal = attachment(gir::Format::RGBA8Snorm, "normal"),
    .emissive = attachment(gir::Format::RG11B10Ufloat, "emissive"),
    .metallic_roughness = attachment(gir::Format::RG8Unorm, "metallic roughness"),
    .velocity = attachment(gir::Format::RG16Float, "velocity"),
  };

  module //
    .begin_rendering(
      {{gbuffer.albedo, gir::Access::ColorRW},
       {gbuffer.normal, gir::Access::ColorRW},
       {gbuffer.emissive, gir::Access::ColorRW},
       {gbuffer.metallic_roughness, gir::Access::ColorRW},
       {gbuffer.velocity, gir::Access::ColorRW},
       {visbuffer.ids, gir::Access::FragmentSampled},
       {visible.meshlet_instances, gir::Access::FragmentRead},
       {scene.camera, gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::FragmentRead},
       {scene.mesh_instances, gir::Access::FragmentRead},
       {scene.transforms, gir::Access::FragmentRead},
       {scene.previous_transforms, gir::Access::FragmentRead},
       {scene.materials, gir::Access::FragmentRead}}
    )
    .with_name("visbuffer decode")
    .bind_graphics_pipeline(render_context.pipeline("visbuffer_decode"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_buffer(0, 1, visible.meshlet_instances)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, scene.meshes)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, scene.previous_transforms)
    .bind_buffer(0, 6, scene.materials)
    .bind_image(0, 7, visbuffer.ids)
    // no decals yet, null lists of none
    .push_constants(PushConstants(0_u64, 0_u64, 0_u32))
    .draw(3, 1)
    .end_rendering();

  return gbuffer;
}

static auto draw_debug_view(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const VisBuffer& visbuffer,
  const GBuffer& gbuffer,
  gir::ValueId target,
  GPU::DebugView view
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{target, gir::Access::ColorRW},
       {visbuffer.ids, gir::Access::FragmentSampled},
       {visbuffer.depth, gir::Access::FragmentSampled},
       {visbuffer.overdraw, gir::Access::FragmentSampled},
       {gbuffer.albedo, gir::Access::FragmentSampled},
       {gbuffer.normal, gir::Access::FragmentSampled},
       {gbuffer.emissive, gir::Access::FragmentSampled},
       {gbuffer.metallic_roughness, gir::Access::FragmentSampled},
       {visible.meshlet_instances, gir::Access::FragmentRead},
       {scene.mesh_instances, gir::Access::FragmentRead},
       {scene.meshes, gir::Access::FragmentRead}}
    )
    .with_name("debug view")
    .bind_graphics_pipeline(render_context.pipeline("debug_view"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_sampler(0, 0, render_context.sampler_handle(LinearSamplerRepeated))
    .bind_image(0, 1, visbuffer.ids)
    .bind_image(0, 2, visbuffer.depth)
    .bind_image(0, 3, visbuffer.overdraw)
    .bind_image(0, 4, gbuffer.albedo)
    .bind_image(0, 5, gbuffer.normal)
    .bind_image(0, 6, gbuffer.emissive)
    .bind_image(0, 7, gbuffer.metallic_roughness)
    // ambient occlusion, which nothing computes yet and `to_shown_view` keeps from being read
    .bind_image(0, 8, gbuffer.albedo)
    .bind_buffer(0, 9, visible.meshlet_instances)
    .bind_buffer(0, 10, scene.mesh_instances)
    .bind_buffer(0, 11, scene.meshes)
    .push_constants(PushConstants(std::to_underlying(view), OVERDRAW_HEATMAP_SCALE))
    .draw(3, 1)
    .end_rendering();
}

RendererInstance::RendererInstance(Scene& owner_scene) : scene(owner_scene) {}

RendererInstance::~RendererInstance() {
  auto& render_context = App::get_rendercontext();
  render_context.free(meshes_buffer);
  render_context.free(mesh_instances_buffer);
  render_context.free(transforms_buffer);
  render_context.free(previous_transforms_buffer);
}

auto RendererInstance::update_camera(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  // the override wins, then the last active camera, then the last one of any
  auto found = option<CameraComponent>();
  auto is_override_found = false;
  self.scene.world.each(
    [&self, &found, &is_override_found](flecs::entity entity, const CameraComponent& component) -> void {
      const auto is_override = self.camera_override != 0 && entity.id() == self.camera_override;
      if (is_override || (!is_override_found && (component.active || !found || !found->active))) {
        found = component;
        is_override_found = is_override;
      }
    }
  );
  if (!found) {
    self.camera = nullopt;
    return;
  }

  const auto previous = self.camera.value_or(GPU::Camera{});
  const auto projection = found->get_projection_matrix();
  const auto view = found->get_view_matrix();
  auto camera = GPU::Camera{
    .position = glm::vec4(found->position, 0.0f),
    .projection = projection,
    .inv_projection = found->get_inv_projection_matrix(),
    .view = view,
    .inv_view = found->get_inv_view_matrix(),
    .projection_view = projection * view,
    .inv_projection_view = found->get_inverse_projection_view(),
    .previous_projection = previous.projection,
    .previous_inv_projection = previous.inv_projection,
    .previous_view = previous.view,
    .previous_inv_view = previous.inv_view,
    .previous_projection_view = previous.projection_view,
    .previous_inv_projection_view = previous.inv_projection_view,
    .up = found->up,
    .near_clip = found->near_clip,
    .forward = found->forward,
    .far_clip = found->far_clip,
    .right = found->right,
    .fov = found->fov,
  };
  math::calc_frustum_planes(camera.projection_view, camera.frustum_planes);
  self.camera = camera;

  // there is nothing to stay behind before the first camera
  const auto is_frozen = cvar.cvar_freeze_culling_frustum.as_bool() && self.cull_camera.near_clip != 0.0f;
  if (!is_frozen) {
    self.cull_camera = GPU::CullCamera{
      .projection_view = camera.projection_view,
      .position = found->position,
      .acceptable_lod_error = camera.acceptable_lod_error,
      .near_clip = camera.near_clip,
    };
  }
}

auto RendererInstance::upload_scene(this RendererInstance& self, const RendererInstanceUpdateInfo& info) -> bool {
  ZoneScoped;
  memory::ScopedStack stack;

  auto& render_context = App::get_rendercontext();
  const auto is_full = !self.is_uploaded;

  const auto dirty_transforms = stack.alloc<u32>(info.dirty_transform_ids.size());
  std::ranges::transform(info.dirty_transform_ids, dirty_transforms.begin(), [](GPU::TransformID id) -> u32 {
    return SlotMap_decode_id(id).index;
  });
  const auto dirty_instances = stack.alloc<u32>(info.changed_mesh_instance_indices.size());
  std::ranges::copy(info.changed_mesh_instance_indices, dirty_instances.begin());

  return upload_array<GPU::Transforms>(
           render_context,
           self.transforms_buffer,
           info.gpu_transforms,
           dirty_transforms,
           is_full,
           "transforms",
           [](const GPU::Transforms& transforms) -> GPU::TransformWorld { return {.world = transforms.world}; }
         ) &&
         upload_array<GPU::Transforms>(
           render_context,
           self.previous_transforms_buffer,
           info.gpu_transforms,
           dirty_transforms,
           is_full,
           "previous transforms",
           [](const GPU::Transforms& transforms) -> GPU::TransformPrevious {
             return {.previous_world = transforms.previous_world};
           }
         ) &&
         upload_array<GPU::Mesh>(
           render_context,
           self.meshes_buffer,
           info.gpu_meshes,
           {},
           is_full || info.meshes_dirty || info.is_gpu_meshes_changed,
           "meshes"
         ) &&
         upload_array<GPU::MeshInstance>(
           render_context,
           self.mesh_instances_buffer,
           info.gpu_mesh_instances,
           dirty_instances,
           is_full || info.meshes_dirty,
           "mesh instances"
         );
}

auto RendererInstance::update(
  this RendererInstance& self, const RendererInstanceUpdateInfo& info, const RendererCVar& cvar
) -> void {
  ZoneScoped;

  // nothing draws them yet, and the scene adds more every frame
  self.scene.debug_renderer.discard();

  self.debug_view = to_shown_view(static_cast<GPU::DebugView>(cvar.cvar_debug_view.get()));
  self.update_camera(cvar);
  self.mesh_instance_count = info.mesh_instance_count;
  self.max_meshlet_instance_count = info.max_meshlet_instance_count;
  self.is_uploaded = self.upload_scene(info);
}

auto RendererInstance::render(
  this RendererInstance& self, gir::Module& module, gir::ValueId target, glm::ivec2, glm::ivec2 viewport_size
) -> void {
  ZoneScoped;

  self.viewport_size = viewport_size;

  module.clear(target, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));

  const auto& materials_buffer = App::mod<Renderer>().materials_buffer;
  const auto has_geometry = self.is_uploaded && self.mesh_instance_count != 0 && self.max_meshlet_instance_count != 0;
  if (!self.camera || !has_geometry || materials_buffer.is_null()) {
    return;
  }

  auto& render_context = App::get_rendercontext();
  const auto extent = module.image_info(target).extent;
  const auto resolution = glm::vec2(extent.width, extent.height);

  auto camera = *self.camera;
  camera.resolution = resolution;
  auto cull_camera = self.cull_camera;
  cull_camera.resolution = resolution;
  cull_camera.mesh_instance_count = self.mesh_instance_count;
  cull_camera.meshlet_instance_capacity = self.max_meshlet_instance_count;

  const auto instances_size = static_cast<u64>(self.mesh_instance_count) * sizeof(GPU::MeshInstance);
  const auto scene = SceneValues{
    .camera = filled_buffer(module, gir::BufferUsage::Uniform, camera, "camera"),
    .meshes = module.import_buffer(self.meshes_buffer, gir::Access::MemoryRead),
    .mesh_instances = module.transient_buffer({
      .size = instances_size,
      .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
      .location = gir::MemoryLocation::GpuOnly,
      .name = "view mesh instances",
    }),
    .transforms = module.import_buffer(self.transforms_buffer, gir::Access::MemoryRead),
    .previous_transforms = module.import_buffer(self.previous_transforms_buffer, gir::Access::MemoryRead),
    .materials = module.import_buffer(materials_buffer, gir::Access::MemoryRead),
  };
  module.copy_buffer(
    module.import_buffer(self.mesh_instances_buffer, gir::Access::MemoryRead),
    scene.mesh_instances,
    {.size = instances_size}
  );

  const auto visible = cull_geometry(module, render_context, scene, cull_camera);
  const auto visbuffer =
    draw_visbuffer(module, render_context, scene, visible, extent, self.debug_view == GPU::DebugView::Overdraw);
  const auto gbuffer = decode_visbuffer(module, render_context, scene, visible, visbuffer, extent);
  draw_debug_view(module, render_context, scene, visible, visbuffer, gbuffer, target, self.debug_view);
}
} // namespace ox
