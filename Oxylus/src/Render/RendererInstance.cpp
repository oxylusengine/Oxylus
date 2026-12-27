#include "Render/RendererInstance.hpp"

#include <algorithm>
#include <ankerl/svector.h>
#include <array>
#include <cmath>
#include <gir/gir.hpp>
#include <glm/ext/vector_uint4_sized.hpp>
#include <glm/gtc/packing.hpp>
#include <glm/gtc/quaternion.hpp>
#include <iterator>
#include <utility>

#include "Asset/AssetManager.hpp"
#include "Asset/Material.hpp"
#include "Asset/ParticleEmitterProgram.hpp"
#include "Asset/ParticleSystem.hpp"
#include "Core/App.hpp"
#include "Core/Enum.hpp"
#include "Memory/Stack.hpp"
#include "Render/BoundingVolume.hpp"
#include "Render/Camera.hpp"
#include "Render/Passes/AmbientOcclusion.hpp"
#include "Render/Passes/CullGeometry.hpp"
#include "Render/Passes/Decals.hpp"
#include "Render/Passes/EntityIds.hpp"
#include "Render/Passes/Terrain.hpp"
#include "Render/Passes/Transparency.hpp"
#include "Render/RenderContext.hpp"
#include "Render/Renderer.hpp"
#include "Render/Utils/ArrayUpload.hpp"
#include "Render/Utils/FilledBuffer.hpp"
#include "Render/Utils/PushConstants.hpp"
#include "Render/Utils/Samplers.hpp"
#include "Render/Utils/TextureFormat.hpp"
#include "Scene/Components.hpp"
#include "Scene/Scene.hpp"
#include "Utils/OxMath.hpp"

namespace ox {
constexpr static auto OVERDRAW_HEATMAP_SCALE = 5.0f;
// further than this in one frame, the camera shows another place instead of having moved there
constexpr static auto CAMERA_CUT_DISTANCE = 5.0f;
// how many frames film grain takes to repeat
constexpr static auto FILM_GRAIN_FRAMES = 16_u64;
// how far away the first slice of the froxels starts
constexpr static auto VOLUMETRIC_FOG_NEAR = 0.25f;
// how many spots of a froxel are looked at before it starts over
constexpr static auto VOLUMETRIC_FOG_JITTERS = 64_u64;

// more would only get the GPU stuck
constexpr static auto MAX_REFLECTION_STEPS = 1024;
// the coarsest level of the depth a ray can start at
constexpr static auto MAX_REFLECTION_START_LEVEL = 6;

struct AmbientOcclusionQuality {
  u32 slice_count = 0;
  u32 samples_per_slice_side = 0;
};
// low, medium, high and ultra
constexpr static auto AMBIENT_OCCLUSION_QUALITIES = std::array{
  AmbientOcclusionQuality{.slice_count = 1, .samples_per_slice_side = 2},
  AmbientOcclusionQuality{.slice_count = 2, .samples_per_slice_side = 2},
  AmbientOcclusionQuality{.slice_count = 3, .samples_per_slice_side = 3},
  AmbientOcclusionQuality{.slice_count = 9, .samples_per_slice_side = 3},
};

// the views what is drawn so far can fill in. Everything else shows the lit scene
static auto to_shown_view(
  GPU::DebugView view,
  bool has_ambient_occlusion,
  bool has_reflections,
  bool has_blend_materials,
  bool has_refractor_materials
) -> GPU::DebugView {
  switch (view) {
    case GPU::DebugView::Triangles           :
    case GPU::DebugView::Meshlets            :
    case GPU::DebugView::Overdraw            :
    case GPU::DebugView::Materials           :
    case GPU::DebugView::MeshInstances       :
    case GPU::DebugView::MeshLods            :
    case GPU::DebugView::Albedo              :
    case GPU::DebugView::Normal              :
    case GPU::DebugView::Emissive            :
    case GPU::DebugView::Metallic            :
    case GPU::DebugView::Roughness           :
    case GPU::DebugView::BakedOcclusion      :
    case GPU::DebugView::GeometricNormal     :
    case GPU::DebugView::RMVSM               :
    case GPU::DebugView::RMVSMPointSpot      :
    case GPU::DebugView::ReactiveMask        :
    case GPU::DebugView::Motion              : return view;
    case GPU::DebugView::GTAO                : return has_ambient_occlusion ? view : GPU::DebugView::None;
    case GPU::DebugView::SSSRReflection      :
    case GPU::DebugView::SSSRConfidence      :
    case GPU::DebugView::SSSRVariance        :
    case GPU::DebugView::SSSRSampleCount     : return has_reflections ? view : GPU::DebugView::None;
    case GPU::DebugView::TransparencyCoverage: return has_blend_materials ? view : GPU::DebugView::None;
    case GPU::DebugView::Refractors          :
    case GPU::DebugView::RefractorDepth      : return has_refractor_materials ? view : GPU::DebugView::None;
    default                                  : return GPU::DebugView::None;
  }
}

static auto to_gpu_layer(const DensityProfileLayer& layer) -> GPU::DensityProfileLayer {
  return {
    .width = layer.width,
    .exp_term = layer.exp_term,
    .exp_scale = layer.exp_scale,
    .linear_term = layer.linear_term,
    .constant_term = layer.constant_term,
  };
}

static auto to_gpu_atmosphere(const AtmosphereComponent& component) -> GPU::Atmosphere {
  // the component counts scattering per megameter, the shaders per kilometer
  constexpr auto PER_KILOMETER = 1e-3f;

  return {
    .rayleigh_scatter = component.rayleigh_scattering * PER_KILOMETER,
    .base_altitude_km = component.base_altitude_km,
    .mie_scatter = component.mie_scattering * PER_KILOMETER,
    .mie_extinction = component.mie_extinction * PER_KILOMETER,
    .mie_asymmetry = component.mie_asymmetry,
    .ozone_absorption = component.ozone_absorption * PER_KILOMETER,
    .aerial_perspective_start_km = component.aerial_perspective_start_km,
    .aerial_perspective_exposure = component.aerial_perspective_exposure,
    .rayleigh_layer_0 = to_gpu_layer(component.rayleigh_layer_0),
    .rayleigh_layer_1 = to_gpu_layer(component.rayleigh_layer_1),
    .mie_layer_0 = to_gpu_layer(component.mie_layer_0),
    .mie_layer_1 = to_gpu_layer(component.mie_layer_1),
    .ozone_layer_0 = to_gpu_layer(component.ozone_layer_0),
    .ozone_layer_1 = to_gpu_layer(component.ozone_layer_1),
  };
}

static auto to_gpu_fog_volume(const FogVolumeComponent& component, const glm::mat4& world, f64 time) -> GPU::FogVolume {
  constexpr auto PERIOD = static_cast<f64>(GPU::FOG_NOISE_PERIOD);

  // in cells of the noise, which moves against where the wind carries it
  const auto noise_frequency = component.noise_scale > 0.0f ? 1.0f / component.noise_scale : 0.0f;
  const auto drift = glm::dvec3(component.wind) * static_cast<f64>(noise_frequency) * time;
  return {
    .world_to_volume = glm::inverse(world),
    .albedo = component.albedo,
    .density = component.density,
    .emissive = component.emissive,
    // the shader counts it from the middle of the box
    .edge_fade = std::clamp(component.edge_fade, 0.0f, 1.0f) * 0.5f,
    .noise_offset = glm::vec3(glm::mod(-drift, PERIOD)),
    .noise_frequency = noise_frequency,
    .noise_strength = std::clamp(component.noise_strength, 0.0f, 1.0f),
  };
}

static auto to_gpu_decal(const DecalComponent& component, const glm::mat4& world) -> GPU::Decal {
  using enum GPU::DecalFlag;

  auto flags = None;
  flags |= component.affect_albedo ? AffectAlbedo : None;
  flags |= component.affect_normal ? AffectNormal : None;
  flags |= component.affect_metallic_roughness ? AffectMetallicRoughness : None;
  flags |= component.affect_emissive ? AffectEmissive : None;

  const auto fade_start = std::clamp(component.angle_fade_start, 0.0f, 180.0f);
  const auto fade_end = std::clamp(component.angle_fade_end, fade_start, 180.0f);
  return {
    .world_to_decal = glm::inverse(world),
    .world_axis_z = glm::normalize(glm::vec3(world[2])),
    .material_index = SlotMap_decode_id(static_cast<MaterialID>(component.material.payload_id())).index,
    .opacity = std::min(component.opacity, 1.0f),
    .angle_fade_start_cos = std::cos(glm::radians(fade_start)),
    .angle_fade_end_cos = std::cos(glm::radians(fade_end)),
    .depth_fade = std::clamp(component.depth_fade, 0.0f, 0.5f),
    .flags = flags,
    .layer_mask = component.layer_mask,
  };
}

// how far a frame moves what moves by itself. A running scene goes by its own clock, which stands still with it. One
// that is only being edited always moves
static auto get_time_step(const Scene& scene) -> f64 {
  return scene.is_running() ? static_cast<f64>(scene.last_step_delta) : App::get_timestep().get_seconds();
}

// moves an emitter on by `step` and returns how many particles it adds
static auto run_emitter(
  ParticleEmitterState& state,
  const ParticleSystem& system,
  const ParticleSystemComponent& component,
  std::span<const glm::vec4> parameters,
  f32 step
) -> u32 {
  ZoneScoped;

  // bursts wait until time moves on
  if (step <= 0.0f) {
    return 0;
  }

  const auto& settings = system.emitter;
  const auto& programs = system.programs;
  state.time += step;
  const auto time = state.time - settings.start_delay;
  if (settings.looping && settings.duration > 0.0f && time > settings.duration) {
    state.time -= settings.duration;
  }

  auto count = 0_u32;
  const auto is_over = !settings.looping && time > settings.duration;
  if (state.playing && time >= 0.0f && !is_over) {
    const auto emitted = run_particle_emitter_program(
      programs.emitter_instructions,
      programs.emitter_constants,
      {
        .time = time,
        .cycle_time = settings.duration > 0.0f ? std::min(time / settings.duration, 1.0f) : 0.0f,
        .delta_time = step,
        .pulse = static_cast<f32>(state.pending_burst),
        .spawn_rate = settings.spawn_rate,
        .seed = settings.seed ^ component.seed ^ static_cast<u32>(state.time * 1000.0f),
        .user_params = parameters,
        .curves = system.curves,
        .gradients = system.gradients,
      },
      state.program_state
    );

    // what is less than a whole particle waits for the next frame
    state.spawn_accumulator += emitted.spawn_rate * std::max(component.emission_rate_scale, 0.0f) * step;
    count = static_cast<u32>(state.spawn_accumulator);
    state.spawn_accumulator -= static_cast<f32>(count);
    count += static_cast<u32>(emitted.spawn + 0.5f);
  }

  // a program with a Pulse node has already decided what the bursts mean. Without one they are added as they are, and
  // whether or not the emitter is playing
  if (!programs.emitter_consumes_pulse) {
    count += state.pending_burst;
  }
  state.pending_burst = 0;

  return count;
}

static auto to_emitter_flags(const ParticleSystem& system) -> GPU::ParticleEmitterFlags {
  using enum GPU::ParticleEmitterFlags;

  const auto& render = system.render;
  auto flags = None;
  flags |= system.emitter.simulation_space == ParticleSimulationSpace::Local ? LocalSpace : None;
  flags |= render.blend == ParticleBlendMode::Additive ? Additive : None;
  flags |= render.soft_particle_distance > 0.0f ? SoftParticles : None;
  flags |= render.depth_collision ? DepthCollision : None;
  // it also draws nothing until its mesh has loaded
  flags |= render.render_mode == ParticleRenderMode::Mesh && render.mesh ? MeshRenderer : None;
  switch (render.billboard) {
    case ParticleBillboardMode::FaceCamera       : break;
    case ParticleBillboardMode::VelocityStretched: flags |= VelocityStretched; break;
    case ParticleBillboardMode::HorizontalPlane  : flags |= HorizontalPlane; break;
    case ParticleBillboardMode::VerticalPlane    : flags |= VerticalPlane; break;
  }

  return flags;
}

// of the plain white one for as long as there is no other
static auto find_material_index(AssetManager& asset_man, const UUID& uuid) -> u32 {
  if (uuid) {
    const auto asset = asset_man.get_asset(uuid);
    if (asset && asset->type == AssetType::Material && asset->is_loaded()) {
      return SlotMap_decode_id(asset->material_id).index;
    }
  }

  return SlotMap_decode_id(asset_man.get_null_material()->material_id).index;
}

// the first mesh of the model, empty until it has loaded
static auto to_particle_mesh(const Model& model, u32 emitter_index) -> option<ParticleMesh> {
  if (model.gpu_meshes.empty() || !model.is_mesh_ready(0) || model.lod0_index_ranges[0].count == 0) {
    return nullopt;
  }

  const auto& buffer = model.gpu_mesh_buffers[0];
  const auto& indices = model.lod0_index_ranges[0];
  return ParticleMesh{
    .mesh = model.gpu_meshes[0],
    .emitter_index = emitter_index,
    .buffer = buffer,
    .index_offset = indices.device_address - App::get_rendercontext().device_address(buffer),
    .index_count = indices.count,
  };
}

// only the rotation of `world`, whatever its scale. An axis that is scaled to nothing counts as unrotated
static auto to_rotation(const glm::mat4& world) -> glm::quat {
  auto basis = glm::mat3(1.0f);
  for (auto axis = 0; axis < 3; axis++) {
    const auto direction = glm::vec3(world[axis]);
    const auto length = glm::length(direction);
    if (length > 1e-6f) {
      basis[axis] = direction / length;
    }
  }

  return glm::normalize(glm::quat_cast(basis));
}

// how the shaders turn a depth into a position doesn't hold for an orthographic camera
static auto is_perspective(const GPU::Camera& camera) -> bool { return camera.projection[2][3] != 0.0f; }

// the digits of `index` mirrored at the point, which spreads any run of indices evenly over [0, 1)
static auto radical_inverse(u64 index, u64 base) -> f32 {
  auto result = 0.0f;
  auto digit = 1.0f / static_cast<f32>(base);
  for (; index > 0; index /= base) {
    result += static_cast<f32>(index % base) * digit;
    digit /= static_cast<f32>(base);
  }

  return result;
}

static auto create_visbuffer_ids(gir::Module& module, const gir::Extent3D& extent, std::string_view name)
  -> gir::ValueId {
  const auto ids = module.transient_image({
    .extent = extent,
    .format = gir::Format::R32Uint,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = name,
  });
  module.clear(ids, gir::ClearValue::color_u32({~0_u32, ~0_u32, ~0_u32, ~0_u32}));

  return ids;
}

static auto create_depth(gir::Module& module, const gir::Extent3D& extent, std::string_view name) -> gir::ValueId {
  return module.transient_image({
    .extent = extent,
    .format = gir::Format::D32Float,
    .usage = gir::ImageUsage::DepthStencilAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst |
             gir::ImageUsage::TransferSrc,
    .name = name,
  });
}

// cleared, so what is behind the geometry reads as nothing
static auto create_reactive_mask(gir::Module& module, const gir::Extent3D& extent) -> gir::ValueId {
  const auto mask = module.transient_image({
    .extent = extent,
    .format = gir::Format::R8Unorm,
    .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
    .name = "reactive mask",
  });
  module.clear(mask, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

  return mask;
}

static auto create_visbuffer(gir::Module& module, const gir::Extent3D& extent, bool is_counting_overdraw) -> VisBuffer {
  const auto visbuffer = VisBuffer{
    .ids = create_visbuffer_ids(module, extent, "visbuffer"),
    .depth = create_depth(module, extent, "depth"),
    .overdraw = module.transient_image({
      .extent = is_counting_overdraw ? extent : gir::Extent3D{1, 1, 1},
      .format = gir::Format::R32Uint,
      .usage = gir::ImageUsage::Storage | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = "overdraw",
    }),
  };
  module.clear(visbuffer.depth, gir::ClearValue::depth_stencil(0.0f))
    .clear(visbuffer.overdraw, gir::ClearValue::color_u32({0, 0, 0, 0}));

  return visbuffer;
}

// cleared too, by the pass that decodes into it or on its own when there is no geometry
// 8 bits of a normal are enough to light a surface, but bend what it mirrors
static auto create_gbuffer(gir::Module& module, const gir::Extent3D& extent, bool has_reflections) -> GBuffer {
  const auto attachment = [&module, &extent](gir::Format format, std::string_view name) -> gir::ValueId {
    const auto image = module.transient_image({
      .extent = extent,
      .format = format,
      .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled | gir::ImageUsage::TransferDst,
      .name = name,
    });
    module.clear(image, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 0.0f));

    return image;
  };

  return {
    .albedo = attachment(gir::Format::RGBA8Srgb, "albedo"),
    .normal = attachment(has_reflections ? gir::Format::RGBA16Float : gir::Format::RGBA8Snorm, "normal"),
    .emissive = attachment(gir::Format::RG11B10Ufloat, "emissive"),
    .metallic_roughness = attachment(gir::Format::RG8Unorm, "metallic roughness"),
    .velocity = attachment(gir::Format::RG16Float, "velocity"),
  };
}

static auto copy_mesh_instances(gir::Module& module, gir::ValueId mesh_instances, u32 count, std::string_view name)
  -> gir::ValueId {
  const auto size = static_cast<u64>(count) * sizeof(GPU::MeshInstance);
  const auto copy = module.transient_buffer({
    .size = size,
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::TransferDst,
    .location = gir::MemoryLocation::GpuOnly,
    .name = name,
  });
  module.copy_buffer(mesh_instances, copy, {.size = size});

  return copy;
}

static auto draw_visbuffer_tasks(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const VisBuffer& visbuffer,
  bool is_counting_overdraw
) -> void {
  ZoneScoped;

  const auto& tasks = *visible.tasks;
  module //
    .begin_rendering(
      {{visbuffer.ids, gir::Access::ColorRW},
       {visbuffer.depth, gir::Access::DepthStencilRW},
       {visbuffer.overdraw, gir::Access::FragmentRW},
       {visible.draw_command, gir::Access::IndirectRead},
       {visible.meshlet_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {tasks.counts, gir::Access::TaskRead},
       {tasks.visibility, gir::Access::TaskRW},
       {tasks.hiz, gir::Access::TaskSampled},
       {scene.camera, gir::Access::MeshUniformRead | gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.skinned_vertices, gir::Access::MeshRead},
       {scene.mesh_instances, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.transforms, gir::Access::TaskRead | gir::Access::MeshRead},
       {scene.materials, gir::Access::TaskRead | gir::Access::MeshRead | gir::Access::FragmentRead}}
    )
    .with_name("visbuffer encode")
    .bind_graphics_pipeline(render_context.pipeline("visbuffer_encode_ms"))
    .set_depth(gir::DepthState::testing(gir::CompareOp::GreaterOrEqual))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_image(0, 0, tasks.hiz)
    .bind_buffer(0, 1, scene.meshes)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, visible.meshlet_instances)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, tasks.counts)
    .bind_buffer(0, 6, tasks.visibility)
    .bind_buffer(0, 7, scene.materials)
    .bind_image(0, 8, visbuffer.overdraw)
    .bind_sampler(0, 9, render_context.sampler_handle(MinReductionSamplerClamped))
    .bind_buffer(0, 10, scene.camera)
    .specialize_constant(0, std::to_underlying(tasks.flags))
    .specialize_constant(1, is_counting_overdraw)
    .push_constants(tasks.cull_camera)
    .draw_mesh_tasks_indirect(visible.draw_command, 1)
    .end_rendering();
}

static auto draw_visbuffer(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const VisBuffer& visbuffer,
  bool is_counting_overdraw
) -> void {
  ZoneScoped;

  if (visible.tasks) {
    draw_visbuffer_tasks(module, render_context, scene, visible, visbuffer, is_counting_overdraw);
    return;
  }

  module //
    .begin_rendering(
      {{visbuffer.ids, gir::Access::ColorRW},
       {visbuffer.depth, gir::Access::DepthStencilRW},
       {visbuffer.overdraw, gir::Access::FragmentRW},
       {visible.draw_command, gir::Access::IndirectRead},
       {visible.indices, gir::Access::IndexRead},
       {visible.meshlet_instances, gir::Access::VertexRead},
       {scene.camera, gir::Access::VertexUniformRead | gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::VertexRead},
       {scene.skinned_vertices, gir::Access::VertexRead},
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
}

// the nearest of the surfaces that aren't opaque, where that isn't behind one that is
static auto draw_transparent_visbuffer(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisibleGeometry& visible,
  const VisBuffer& opaque
) -> VisBuffer {
  ZoneScoped;

  const auto extent = module.image_info(opaque.depth).extent;
  const auto visbuffer = VisBuffer{
    .ids = create_visbuffer_ids(module, extent, "transparent visbuffer"),
    .depth = create_depth(module, extent, "transparent depth"),
    // only there to be bound
    .overdraw = opaque.overdraw,
    .meshlet_instances = visible.meshlet_instances,
    .mesh_instances = scene.mesh_instances,
  };
  module.copy_image(opaque.depth, visbuffer.depth);
  draw_visbuffer(module, render_context, scene, visible, visbuffer, false);

  return visbuffer;
}

// everything opaque is in the visbuffer after it
struct OpaqueGeometry {
  // empty when there are no meshes
  CameraGeometry meshes = {};
  // Invalid without occlusion culling
  gir::ValueId hiz = gir::ValueId::Invalid;
};

// `meshlet_visibility` is only there while occlusion is culled
static auto draw_opaque_geometry(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const option<TerrainValues>& terrain,
  const GPU::CullCamera& cull_camera,
  gir::ValueId meshlet_visibility,
  const VisBuffer& visbuffer,
  bool is_culling_occlusion,
  bool is_counting_overdraw
) -> OpaqueGeometry {
  ZoneScoped;

  const auto has_meshes = scene.mesh_instance_count != 0;
  auto opaque = OpaqueGeometry{};
  if (!is_culling_occlusion) {
    if (has_meshes) {
      opaque.meshes = cull_geometry(module, render_context, scene, cull_camera);
      draw_visbuffer(module, render_context, scene, opaque.meshes.visible, visbuffer, is_counting_overdraw);
    }
    if (terrain) {
      // all of it is new then, with nothing to hide it
      module.fill_buffer(terrain->patch_visibility, 0);
      const auto visible = cull_late_terrain(module, render_context, *terrain, cull_camera, create_empty_hiz(module));
      draw_terrain(module, render_context, *terrain, visible, scene.camera, visbuffer);
    }

    return opaque;
  }

  // there is nothing to test against yet
  const auto no_hiz = create_empty_hiz(module);
  if (has_meshes) {
    opaque.meshes = cull_early_geometry(module, render_context, scene, cull_camera, meshlet_visibility, no_hiz);
    draw_visbuffer(module, render_context, scene, opaque.meshes.visible, visbuffer, is_counting_overdraw);
  }
  if (terrain) {
    const auto visible = cull_early_terrain(module, render_context, *terrain, cull_camera, no_hiz);
    draw_terrain(module, render_context, *terrain, visible, scene.camera, visbuffer);
  }

  opaque.hiz = generate_hiz(module, render_context, visbuffer.depth);
  if (has_meshes) {
    const auto visible =
      cull_late_geometry(module, render_context, scene, cull_camera, meshlet_visibility, opaque.hiz, opaque.meshes);
    draw_visbuffer(module, render_context, scene, visible, visbuffer, is_counting_overdraw);
  }
  if (terrain) {
    const auto visible = cull_late_terrain(module, render_context, *terrain, cull_camera, opaque.hiz);
    draw_terrain(module, render_context, *terrain, visible, scene.camera, visbuffer);
  }

  return opaque;
}

static auto decode_visbuffer(
  gir::Module& module,
  const RenderContext& render_context,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  const DecalValues& decals,
  const GBuffer& gbuffer
) -> void {
  ZoneScoped;

  module //
    .begin_rendering(
      {{gbuffer.albedo, gir::Access::ColorRW},
       {gbuffer.normal, gir::Access::ColorRW},
       {gbuffer.emissive, gir::Access::ColorRW},
       {gbuffer.metallic_roughness, gir::Access::ColorRW},
       {gbuffer.velocity, gir::Access::ColorRW},
       {visbuffer.ids, gir::Access::FragmentSampled},
       {visbuffer.meshlet_instances, gir::Access::FragmentRead},
       {scene.camera, gir::Access::FragmentUniformRead},
       {scene.meshes, gir::Access::FragmentRead},
       {scene.skinned_vertices, gir::Access::FragmentRead},
       {scene.mesh_instances, gir::Access::FragmentRead},
       {scene.transforms, gir::Access::FragmentRead},
       {scene.previous_transforms, gir::Access::FragmentRead},
       {scene.materials, gir::Access::FragmentRead},
       {decals.decals, gir::Access::FragmentRead},
       {decals.tiles, gir::Access::FragmentRead}}
    )
    .with_name("visbuffer decode")
    .bind_graphics_pipeline(render_context.pipeline("visbuffer_decode"))
    .set_viewport(0, gir::Rect2DSpec::framebuffer())
    .set_scissor(0, gir::Rect2DSpec::framebuffer())
    .bind_buffer(0, 0, scene.camera)
    .bind_buffer(0, 1, visbuffer.meshlet_instances)
    .bind_buffer(0, 2, scene.mesh_instances)
    .bind_buffer(0, 3, scene.meshes)
    .bind_buffer(0, 4, scene.transforms)
    .bind_buffer(0, 5, scene.previous_transforms)
    .bind_buffer(0, 6, scene.materials)
    .bind_image(0, 7, visbuffer.ids)
    .push_constant_address(0, decals.decals)
    .push_constant_address(8, decals.tiles)
    .push_constants_at(16, decals.count)
    .draw(3, 1)
    .end_rendering();
}

static auto draw_debug_view(
  gir::Module& module,
  RenderContext& render_context,
  const SceneValues& scene,
  const VisBuffer& visbuffer,
  const GBuffer& gbuffer,
  gir::ValueId ambient_occlusion,
  gir::ValueId target,
  GPU::DebugView view
) -> void {
  ZoneScoped;

  // only its own view reads it, which isn't shown without it
  if (ambient_occlusion == gir::ValueId::Invalid) {
    ambient_occlusion = gbuffer.albedo;
  }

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
       {ambient_occlusion, gir::Access::FragmentSampled},
       {gbuffer.velocity, gir::Access::FragmentSampled},
       {visbuffer.meshlet_instances, gir::Access::FragmentRead},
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
    .bind_image(0, 8, ambient_occlusion)
    .bind_image(0, 9, gbuffer.velocity)
    .bind_buffer(0, 10, visbuffer.meshlet_instances)
    .bind_buffer(0, 11, scene.mesh_instances)
    .bind_buffer(0, 12, scene.meshes)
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
  render_context.free(exposure_buffer);
  render_context.free(sprites.buffer);
  render_context.free(debug_shapes.buffer);
  meshlet_visibility.destroy();
  patch_visibility.destroy();
  particles.destroy();
  shadow_maps.destroy();
  skinning.destroy();
}

auto RendererInstance::update_camera(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  // the override wins, then the last active camera, then the last one of any
  auto found = option<CameraComponent>();
  auto found_entity = flecs::entity_t{0};
  auto is_override_found = false;
  self.scene.world.each(
    [&self, &found, &found_entity, &is_override_found](flecs::entity entity, const CameraComponent& component) -> void {
      const auto is_override = self.camera_override != 0 && entity.id() == self.camera_override;
      if (is_override || (!is_override_found && (component.active || !found || !found->active))) {
        found = component;
        found_entity = entity.id();
        is_override_found = is_override;
      }
    }
  );
  if (!found) {
    self.camera = nullopt;
    return;
  }

  const auto previous = self.camera.value_or(GPU::Camera{});
  self.is_camera_cut = found_entity != self.camera_entity ||
                       glm::distance(found->position, glm::vec3(previous.position)) > CAMERA_CUT_DISTANCE;
  self.camera_entity = found_entity;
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

auto RendererInstance::update_lighting(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  auto& lighting = self.lighting;
  lighting.sun = nullopt;
  lighting.sun_shadow = nullopt;
  lighting.sun_contact_shadow_strength = 0.0f;
  lighting.lights.clear();
  lighting.shadow_casters.clear();
  self.scene.world.each([&self, &lighting](flecs::entity entity, const LightComponent& component) -> void {
    const auto world = self.scene.get_resolved_world_transform(entity);
    const auto forward = glm::normalize(glm::mat3(world) * glm::vec3(0.0f, 0.0f, -1.0f));
    const auto* contact_shadows = entity.try_get<ContactShadowsComponent>();
    const auto contact_shadow_strength = component.cast_shadows && contact_shadows
                                           ? std::clamp(contact_shadows->strength, 0.0f, 1.0f)
                                           : 0.0f;
    if (component.type == LightComponent::LightType::Directional) {
      lighting.sun = GPU::DirectionalLight{
        .color = component.color,
        .intensity = component.intensity,
        .direction = forward,
      };
      lighting.sun_shadow = nullopt;
      if (component.cast_shadows) {
        lighting.sun_shadow = SunShadow{
          .first_clipmap_width = component.first_clipmap_width,
          .clipmap_selection_bias = component.clipmap_selection_bias,
        };
      }
      lighting.sun_contact_shadow_strength = contact_shadow_strength;
      return;
    }

    const auto is_spot = component.type == LightComponent::LightType::Spot;
    lighting.lights.push_back({
      .position = glm::vec3(world[3]),
      .intensity = component.intensity,
      .color = component.color,
      .range = component.radius,
      .direction = is_spot ? forward : glm::vec3(0.0f),
      .inner_cone_angle = component.inner_cone_angle,
      .outer_cone_angle = component.outer_cone_angle,
      .kind = is_spot ? GPU::LightKind::Spot : GPU::LightKind::Point,
      .contact_shadow_strength = contact_shadow_strength,
    });
    lighting.shadow_casters.push_back(component.cast_shadows ? entity.id() : 0);
  });

  if (lighting.lights.size() > GPU::MAX_LIGHTS) {
    if (!self.has_warned_light_limit) {
      OX_LOG_WARN("The scene has {} lights, only {} of them are drawn.", lighting.lights.size(), GPU::MAX_LIGHTS);
      self.has_warned_light_limit = true;
    }

    lighting.lights.resize(GPU::MAX_LIGHTS);
    lighting.shadow_casters.resize(GPU::MAX_LIGHTS);
  }

  lighting.atmosphere = nullopt;
  self.scene.world.each([&lighting](const AtmosphereComponent& component) -> void {
    lighting.atmosphere = to_gpu_atmosphere(component);
  });
  if (lighting.atmosphere && !self.atmosphere_images.create()) {
    lighting.atmosphere = nullopt;
  }

  lighting.sky = nullopt;
  self.scene.world.each([&lighting](const SkyComponent& component) -> void {
    lighting.sky = GPU::Sky{
      .solid_color = component.solid_color,
      .ambient_color = component.ambient_color,
      .has_texture = static_cast<bool>(component.texture) ? 1_u32 : 0_u32,
    };
  });

  lighting.is_background_transparent = cvar.cvar_transparent_background.as_bool();

  lighting.time += get_time_step(self.scene);
}

auto RendererInstance::update_fog(this RendererInstance& self) -> void {
  ZoneScoped;

  self.volumetric_fog.volumes.clear();
  if (!self.camera || !is_perspective(*self.camera)) {
    return;
  }

  // one that isn't dense itself can still be there for the fog volumes
  auto component = option<HeightFogComponent>();
  auto base_height = 0.0f;
  self.scene.world.each(
    [&self, &component, &base_height](flecs::entity entity, const HeightFogComponent& candidate) -> void {
      if (!component && (candidate.density > 0.0f || candidate.volumetric)) {
        component = candidate;
        base_height = self.scene.get_resolved_world_transform(entity)[3].y;
      }
    }
  );
  if (!component) {
    return;
  }

  const auto& lighting = self.lighting;
  const auto ambient_intensity = std::max(component->ambient_intensity, 0.0f);
  const auto sun_illuminance = get_sun_illuminance(lighting, self.camera->position.y) *
                               std::max(component->sun_scattering, 0.0f);
  auto& fog = self.camera->fog;
  fog = GPU::HeightFog{
    .ambient_radiance = component->albedo * ambient_intensity,
    .density = std::max(component->density, 0.0f),
    .sun_radiance = component->albedo * sun_illuminance,
    .height_falloff = std::max(component->height_falloff, 0.0f),
    .sun_direction = lighting.sun ? lighting.sun->direction : glm::vec3(0.0f, 1.0f, 0.0f),
    .base_height = base_height,
    .start_distance = std::max(component->start_distance, 0.0f),
    .max_opacity = std::clamp(component->max_opacity, 0.0f, 1.0f),
    .anisotropy = std::clamp(component->anisotropy, -0.95f, 0.95f),
    .sky_distance = std::max(component->sky_distance, 0.0f),
  };
  if (!component->volumetric || component->volumetric_distance <= VOLUMETRIC_FOG_NEAR * 2.0f) {
    return;
  }

  self.fog_history.is_valid &= !self.is_camera_cut;

  const auto jitter = App::get_rendercontext().num_frames % VOLUMETRIC_FOG_JITTERS + 1;
  fog.volumetric_distance = component->volumetric_distance;
  fog.volumetric_near = VOLUMETRIC_FOG_NEAR;
  fog.volumetric_jitter = {radical_inverse(jitter, 2), radical_inverse(jitter, 3), radical_inverse(jitter, 5)};
  self.volumetric_fog.params = GPU::VolumetricFogParams{
    .height_albedo = component->albedo,
    .ambient_intensity = ambient_intensity,
    .sun_illuminance = sun_illuminance,
    .local_light_scattering = std::max(component->local_light_scattering, 0.0f),
    .history_weight = std::clamp(component->volumetric_history_weight, 0.0f, 0.98f),
    .sky_ambient = lighting.sky ? lighting.sky->ambient_color : BASE_AMBIENT_COLOR,
    .horizon_darkening = get_horizon_darkening(lighting),
  };

  // the froxels end before the camera does
  auto froxel_camera = self.scene.world.entity(self.camera_entity).get<CameraComponent>();
  froxel_camera.far_clip = std::min(froxel_camera.far_clip, fog.volumetric_distance);
  const auto frustum = Camera::get_frustum(froxel_camera, froxel_camera.position);
  struct VisibleVolume {
    f32 distance = 0.0f;
    GPU::FogVolume volume = {};
  };
  auto visible = ankerl::svector<VisibleVolume, 4>{};
  self.scene.world.each(
    [&self, &froxel_camera, &frustum, &visible](flecs::entity entity, const FogVolumeComponent& volume) -> void {
      const auto world = self.scene.get_resolved_world_transform(entity);
      // a flat box has no inside
      if (volume.density <= 0.0f || std::abs(glm::determinant(glm::mat3(world))) < 1e-8f) {
        return;
      }

      const auto bounds = AABB(glm::vec3(-0.5f), glm::vec3(0.5f)).get_transformed(world);
      if (!bounds.is_on_frustum(frustum)) {
        return;
      }

      const auto nearest = glm::clamp(froxel_camera.position, bounds.min, bounds.max);
      visible.push_back({
        .distance = glm::distance(nearest, froxel_camera.position),
        .volume = to_gpu_fog_volume(volume, world, self.lighting.time),
      });
    }
  );

  if (visible.size() > GPU::MAX_FOG_VOLUMES) {
    if (!self.has_warned_fog_volume_limit) {
      OX_LOG_WARN("{} fog volumes are in view, only the nearest {} are drawn.", visible.size(), GPU::MAX_FOG_VOLUMES);
      self.has_warned_fog_volume_limit = true;
    }

    std::ranges::nth_element(visible, visible.begin() + GPU::MAX_FOG_VOLUMES, {}, &VisibleVolume::distance);
    visible.resize(GPU::MAX_FOG_VOLUMES);
  }
  for (const auto& [distance, volume] : visible) {
    self.volumetric_fog.volumes.push_back(volume);
  }
}

auto RendererInstance::update_ambient_occlusion(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  self.ambient_occlusion = nullopt;
  if (!cvar.cvar_vbgtao_enable.as_bool() || !self.camera || !is_perspective(*self.camera)) {
    return;
  }

  constexpr auto BEST_QUALITY = static_cast<i32>(AMBIENT_OCCLUSION_QUALITIES.size()) - 1;
  const auto& quality = AMBIENT_OCCLUSION_QUALITIES[std::clamp(cvar.cvar_vbgtao_quality_level.get(), 0, BEST_QUALITY)];
  self.ambient_occlusion = GPU::VBGTAOSettings{
    .thickness = cvar.cvar_vbgtao_thickness.get(),
    .slice_count = quality.slice_count,
    .samples_per_slice_side = quality.samples_per_slice_side,
    // the shader divides by it, so zero would turn the frame into NaN
    .effect_radius = std::max(cvar.cvar_vbgtao_radius.get(), 1e-3f),
    .final_power = cvar.cvar_vbgtao_final_power.get(),
  };
}

auto RendererInstance::update_reflections(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  self.reflections = nullopt;
  if (!cvar.cvar_sssr_enable.as_bool() || !self.camera || !is_perspective(*self.camera)) {
    self.reflection_history = {};
    return;
  }

  // the only ones the shaders know how to share between pixels
  const auto samples = cvar.cvar_sssr_samples_per_quad.get();
  const auto samples_per_quad = samples >= 4 ? 4_u32 : samples >= 2 ? 2_u32 : 1_u32;
  self.reflections = GPU::SSSRSettings{
    .roughness_threshold = cvar.cvar_sssr_roughness_threshold.get(),
    .depth_thickness = cvar.cvar_sssr_depth_thickness.get(),
    .max_traversal_intersections = static_cast<u32>(
      std::clamp(cvar.cvar_sssr_max_traversal_intersections.get(), 1, MAX_REFLECTION_STEPS)
    ),
    .min_traversal_occupancy = static_cast<u32>(std::max(cvar.cvar_sssr_min_traversal_occupancy.get(), 0)),
    .most_detailed_mip = static_cast<u32>(
      std::clamp(cvar.cvar_sssr_most_detailed_mip.get(), 0, MAX_REFLECTION_START_LEVEL)
    ),
    .samples_per_quad = samples_per_quad,
    .is_temporal_variance_guided = cvar.cvar_sssr_temporal_variance_guided.as_bool() ? 1_u32 : 0_u32,
    .variance_threshold = cvar.cvar_sssr_variance_threshold.get(),
    .temporal_stability = cvar.cvar_sssr_temporal_stability.get(),
    .horizon_darkening = get_horizon_darkening(self.lighting),
    .ambient_color = self.lighting.sky ? glm::vec3(self.lighting.sky->ambient_color) : BASE_AMBIENT_COLOR,
    .sun_direction = self.lighting.sun ? self.lighting.sun->direction : glm::vec3(0.0f),
  };
}

auto RendererInstance::update_upscaler(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  self.upscaler = nullopt;
  const auto backend = static_cast<UpscalerBackend>(
    std::clamp(cvar.cvar_upscaler_backend.get(), 0, static_cast<i32>(UpscalerBackend::Count) - 1)
  );
  // it only knows colors, so it would lose what shows through the background
  if (backend == UpscalerBackend::None || cvar.cvar_transparent_background.as_bool()) {
    return;
  }

  self.upscaler = UpscalerSettings{
    .backend = backend,
    .quality = static_cast<UpscalerQuality>(
      std::clamp(cvar.cvar_upscaler_quality.get(), 0, static_cast<i32>(UpscalerQuality::Count) - 1)
    ),
    .sharpness = std::clamp(cvar.cvar_upscaler_sharpness.get(), 0.0f, 1.0f),
    .is_jittering = !cvar.cvar_upscaler_disable_jitter.as_bool(),
    .debug_view = static_cast<u32>(std::max(cvar.cvar_upscaler_debug_view.get(), 0)),
  };
}

auto RendererInstance::update_post_process(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  self.post_process = PostProcess{
    .exposure = cvar.cvar_exposure.get(),
    // the upscaler already smooths edges, and FXAA would only smear what it returns
    .has_fxaa = cvar.cvar_fxaa_enable.as_bool() && !self.upscaler,
    .is_background_transparent = cvar.cvar_transparent_background.as_bool(),
  };
  self.scene.world.each([&self](const TonemappingComponent& component) -> void {
    self.post_process.tonemap_type = component.tonemap_type;
    self.post_process.settings.filmic = {
      .max_brightness = component.max_brightness,
      .contrast = component.contrast,
      .linear_start = component.linear_start,
      .linear_length = component.linear_length,
      .black_tightness = component.black_tightness,
      .pedestal = component.pedestal,
      .hue_preservation = component.hue_preservation,
    };
  });

  if (cvar.cvar_bloom_enable.as_bool() && cvar.cvar_bloom_intensity.get() > 0.0f) {
    self.post_process.bloom = BloomSettings{
      .threshold = cvar.cvar_bloom_threshold.get(),
      .soft_threshold = cvar.cvar_bloom_soft_threshold.get(),
      .clamp = cvar.cvar_bloom_clamp.get(),
      .radius = cvar.cvar_bloom_radius.get(),
      .intensity = cvar.cvar_bloom_intensity.get(),
    };
  }

  self.scene.world.each([&self](const ColorGradingComponent& component) -> void {
    auto grading = ColorGrading{
      .settings = {
        .temperature = component.temperature,
        .tint = component.tint,
        .saturation = component.saturation,
        .contrast = component.contrast,
        .lift = component.lift,
        .gamma = component.gamma,
        .gain = component.gain,
        .lut_contribution = component.lut_contribution,
        // the tonemap curve is baked into the same lookup
        .filmic = self.post_process.settings.filmic,
      },
    };
    if (const auto lut = component.lut.get()) {
      grading.settings.user_lut_view_index = lut->view_index();
      grading.settings.is_user_lut_srgb = is_srgb_format(lut->image.format) ? 1_u32 : 0_u32;
      grading.user_lut = lut->image;
      grading.user_lut_view = lut->view_id;
    }
    self.post_process.color_grading = grading;
  });
  if (self.post_process.color_grading && !self.color_grading_lut.create()) {
    self.post_process.color_grading = nullopt;
  }

  self.eye_adaptation = nullopt;
  self.scene.world.each([&self](const AutoExposureComponent& component) -> void {
    self.eye_adaptation = GPU::EyeAdaptationSettings{
      .min_exposure = component.min_exposure,
      .max_exposure = component.max_exposure,
      .adaptation_speed = component.adaptation_speed,
      // it scales the luminance inside a log, so zero or less would turn the frame into NaN
      .ev100_bias = std::max(component.ev100_bias, 1e-3f),
    };
  });
  if (!self.eye_adaptation || !self.exposure_buffer.is_null()) {
    return;
  }

  // written once from here and only by the GPU after
  const auto buffer = App::get_rendercontext().allocator().allocate_buffer({
    .size = sizeof(GPU::HistogramLuminance),
    .usage = gir::BufferUsage::Storage | gir::BufferUsage::Uniform,
    .location = gir::MemoryLocation::CpuToGpu,
    .name = "exposure",
  });
  if (!buffer || !buffer->write(0, gir::bytes_of(GPU::HistogramLuminance{}))) {
    OX_LOG_ERROR("Failed to allocate the exposure buffer, the scene keeps a fixed exposure.");
    self.eye_adaptation = nullopt;
    return;
  }

  self.exposure_buffer = *buffer;
}

auto RendererInstance::update_lens_effects(this RendererInstance& self) -> void {
  ZoneScoped;

  auto& settings = self.post_process.settings;
  auto& effects = self.post_process.lens_effects;
  const auto& world = self.scene.world;
  world.each([&settings, &effects](const ChromaticAberrationComponent& component) -> void {
    settings.chromatic_aberration_amount = component.amount;
    effects |= GPU::SceneFlags::HasChromaticAberration;
  });
  world.each([&settings, &effects](const VignetteComponent& component) -> void {
    settings.vignette_amount = component.amount;
    effects |= GPU::SceneFlags::HasVignette;
  });
  world.each([&settings, &effects](const FilmGrainComponent& component) -> void {
    settings.film_grain_amount = component.amount;
    // the shader divides by it
    settings.film_grain_scale = std::max(component.scale, 1e-2f);
    settings.film_grain_seed = static_cast<u32>(App::get_rendercontext().num_frames % FILM_GRAIN_FRAMES);
    effects |= GPU::SceneFlags::HasFilmGrain;
  });
  world.each([&settings, &effects](const LetterboxComponent& component) -> void {
    settings.letterbox_amount = component.amount;
    settings.letterbox_aspect = component.target_aspect;
    settings.letterbox_color = component.color;
    effects |= GPU::SceneFlags::HasLetterbox;
  });
  world.each([&settings, &effects](const ScreenFadeComponent& component) -> void {
    settings.fade_amount = component.amount;
    settings.fade_color = component.color;
    effects |= GPU::SceneFlags::HasScreenFade;
  });
}

auto RendererInstance::update_skinning(this RendererInstance& self, const RendererInstanceUpdateInfo& info) -> void {
  ZoneScoped;

  auto& skinning = self.skinning;
  auto& render_context = App::get_rendercontext();
  // jobs that are still here were never drawn, and what a dropped frame did never happened
  const auto is_dropped = skinning.skinned_frame != 0 && render_context.last_dropped_frame >= skinning.skinned_frame;
  skinning.is_stale |= !skinning.jobs.empty() || is_dropped;
  skinning.jobs.clear();
  skinning.vertex_count = info.skinned_vertex_total;
  if (skinning.vertex_count == 0) {
    return;
  }

  if (!skinning.create()) {
    if (!self.has_warned_skinning_memory) {
      OX_LOG_ERROR("Failed to allocate {} skinned vertices, their meshes don't move.", skinning.vertex_count);
      self.has_warned_skinning_memory = true;
    }

    skinning.vertex_count = 0;
    return;
  }

  // the ones without a skeleton stay the way they were made until it has loaded
  const auto is_posed = [&skinning](const SkinnedMeshInstance& skinned) -> bool {
    return skinned.bone_count != 0 && (skinning.is_stale || skinned.needs_skinning);
  };
  if (std::ranges::none_of(info.skinned_mesh_instances, is_posed)) {
    return;
  }

  // all of the bones, as most of what is animated moves every frame
  const auto bones = std::span<const GPU::SkinningTransform>(info.skinning_transforms);
  const auto is_queued = upload_array(render_context, skinning.bones, bones, {}, true, "bones") &&
                         upload_array(
                           render_context,
                           skinning.previous_bones,
                           info.previous_skinning_transforms,
                           {},
                           true,
                           "previous bones"
                         );
  if (!is_queued) {
    skinning.is_stale = true;
    return;
  }

  const auto positions = render_context.device_address(skinning.vertices);
  const auto normals = positions + skinning.normals_offset();
  const auto previous_positions = positions + skinning.previous_positions_offset();
  auto group_count = 0_u32;
  for (const auto& skinned : info.skinned_mesh_instances) {
    if (!is_posed(skinned)) {
      continue;
    }

    auto& mesh_instance = info.gpu_mesh_instances[skinned.gpu_instance_index];
    mesh_instance.skinned_vertex_positions = positions + skinned.vertex_offset * sizeof(glm::u16vec4);
    mesh_instance.skinned_vertex_normals = normals + skinned.vertex_offset * sizeof(u32);
    mesh_instance.previous_skinned_positions = previous_positions + skinned.vertex_offset * sizeof(glm::u16vec4);
    skinning.jobs.push_back({
      .mesh_instance_index = skinned.gpu_instance_index,
      .vertex_offset = skinned.vertex_offset,
      .bone_offset = skinned.bone_offset,
      .previous_bone_offset = skinned.previous_bone_offset,
      .vertex_count = skinned.vertex_count,
      .bone_count = skinned.bone_count,
      .first_group = group_count,
    });
    group_count += (skinned.vertex_count + GPU::SKIN_GROUP_SIZE - 1) / GPU::SKIN_GROUP_SIZE;
  }

  skinning.is_stale = false;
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
  // a new pose changes the bounds of its instances too
  const auto& skin_jobs = self.skinning.jobs;
  const auto dirty_instances = stack.alloc<u32>(info.changed_mesh_instance_indices.size() + skin_jobs.size());
  const auto changed_end = std::ranges::copy(info.changed_mesh_instance_indices, dirty_instances.begin()).out;
  std::ranges::transform(skin_jobs, changed_end, &GPU::SkinJob::mesh_instance_index);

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

auto RendererInstance::update_occlusion_culling(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  // a frozen frustum looks from another place than the depth it would be tested against
  self.is_culling_occlusion = (self.has_geometry || self.has_terrain) && cvar.cvar_culling_occlusion.as_bool() &&
                              !cvar.cvar_freeze_culling_frustum.as_bool();
  if (self.is_culling_occlusion && self.has_geometry) {
    self.is_culling_occlusion = self.meshlet_visibility.create(self.max_meshlet_instance_count, "meshlet visibility");
  }
}

auto RendererInstance::update_contact_shadows(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  self.lighting.contact_shadows = nullopt;
  const auto length = cvar.cvar_contact_shadows_length.get();
  const auto thickness = cvar.cvar_contact_shadows_thickness.get();
  const auto is_enabled = cvar.cvar_contact_shadows_enabled.as_bool() && length > 0.0f && thickness > 0.0f;
  if (!is_enabled || !self.camera || (!self.has_geometry && !self.has_terrain)) {
    return;
  }

  // enough of it to tell how far apart two depths are, whatever the projection
  const auto& inverse = self.camera->inv_projection;
  const auto determinant = inverse[2][2] * inverse[3][3] - inverse[3][2] * inverse[2][3];
  constexpr auto MAX_STEPS = static_cast<i32>(GPU::CONTACT_SHADOW_MAX_STEPS);
  self.lighting.contact_shadows = GPU::ContactShadowTraceSettings{
    .depth_unpack = {inverse[2][3], inverse[3][3], std::abs(determinant)},
    .length_ws = length,
    .thickness = thickness,
    .steps = static_cast<u32>(std::clamp(cvar.cvar_contact_shadows_steps.get(), 1, MAX_STEPS)),
  };
}

auto RendererInstance::update_shadows(
  this RendererInstance& self, const RendererInstanceUpdateInfo& info, const RendererCVar& cvar
) -> void {
  ZoneScoped;

  const auto is_caster = [](u64 entity) -> bool {
    return entity != 0;
  };
  self.has_shadows = self.has_geometry &&
                     (self.lighting.sun_shadow || std::ranges::any_of(self.lighting.shadow_casters, is_caster));
  if (self.has_shadows && !self.shadow_maps.create()) {
    if (!self.has_warned_shadow_memory) {
      OX_LOG_ERROR("Failed to allocate the shadow maps, the scene is lit without shadows.");
      self.has_warned_shadow_memory = true;
    }

    self.has_shadows = false;
  }

  if (!self.has_shadows) {
    // nobody follows what changes until there are shadows again
    self.shadow_maps.is_stale = true;
    return;
  }

  self.shadow_maps.assign_slots(self.lighting);
  self.shadow_maps.set_changes(info.dirty_mesh_instance_indices, info.removed_mesh_bounds);
  self.shadow_maps.is_stale |= cvar.cvar_vsm_force_invalidate.as_bool();
}

auto RendererInstance::update_decals(this RendererInstance& self) -> void {
  ZoneScoped;

  self.decals.clear();
  if (!self.camera) {
    return;
  }

  // which an orthographic camera doesn't have
  auto frustum = option<Frustum>();
  if (is_perspective(*self.camera)) {
    const auto& component = self.scene.world.entity(self.camera_entity).get<CameraComponent>();
    frustum = Camera::get_frustum(component, component.position);
  }
  struct VisibleDecal {
    i32 sort_order = 0;
    flecs::entity_t entity = 0;
    GPU::Decal decal = {};
  };
  auto visible = std::vector<VisibleDecal>{};
  self.scene.world.each(
    [&self, &frustum, &visible](flecs::entity entity, const TransformComponent&, const DecalComponent& decal) -> void {
      if (decal.opacity <= 0.0f || decal.layer_mask == 0 || !decal.material.is_loaded()) {
        return;
      }

      // a flat box has no inside
      const auto world = self.scene.get_resolved_world_transform(entity);
      if (std::abs(glm::determinant(glm::mat3(world))) < 1e-8f) {
        return;
      }

      const auto bounds = AABB(glm::vec3(-0.5f), glm::vec3(0.5f)).get_transformed(world);
      if (frustum && !bounds.is_on_frustum(*frustum)) {
        return;
      }

      visible.push_back({
        .sort_order = decal.sort_order,
        .entity = entity.id(),
        .decal = to_gpu_decal(decal, world),
      });
    }
  );

  // by entity when the order says nothing, so they don't swap places from one frame to the next
  std::ranges::sort(visible, {}, [](const VisibleDecal& decal) -> std::pair<i32, flecs::entity_t> {
    return {decal.sort_order, decal.entity};
  });
  if (visible.size() > GPU::MAX_DECALS) {
    if (!self.has_warned_decal_limit) {
      OX_LOG_WARN("{} decals are in view, only the lowest {} are drawn.", visible.size(), GPU::MAX_DECALS);
      self.has_warned_decal_limit = true;
    }

    visible.resize(GPU::MAX_DECALS);
  }
  std::ranges::transform(visible, std::back_inserter(self.decals), &VisibleDecal::decal);
}

auto RendererInstance::update_sprites(this RendererInstance& self) -> void {
  ZoneScoped;

  auto& sprites = self.sprites;
  sprites.sprites.clear();
  if (!self.camera || !self.is_uploaded || App::mod<Renderer>().materials_buffer.is_null()) {
    return;
  }

  self.scene.world.each(
    [&self, &sprites](flecs::entity entity, const TransformComponent&, const SpriteComponent& sprite) -> void {
      const auto transform_id = self.scene.get_entity_transform_id(entity);
      const auto* transform = transform_id ? self.scene.get_entity_transform(*transform_id) : nullptr;
      if (transform == nullptr || !sprite.material.is_loaded()) {
        return;
      }

      auto flags = GPU::RENDER_FLAGS_2D_NONE;
      flags |= sprite.sort_y ? GPU::RENDER_FLAGS_2D_SORT_Y : 0;
      flags |= sprite.flip_x ? GPU::RENDER_FLAGS_2D_FLIP_X : 0;

      // as half floats, so sprites that were meant to be at the same distance stay that and get sorted by height
      const auto position = glm::vec3(transform->world[3]);
      const auto distance = std::max(glm::dot(position - glm::vec3(self.camera->position), self.camera->forward), 0.0f);
      const auto material_index = SlotMap_decode_id(static_cast<MaterialID>(sprite.material.payload_id())).index;
      const auto* animation = entity.try_get<SpriteAnimationComponent>();
      const auto frame_uv_size = animation != nullptr ? animation->frame_uv_size : glm::vec2(1.0f);
      const auto frame_uv_offset = animation != nullptr ? animation->frame_uv_offset : glm::vec2(0.0f);
      sprites.sprites.push_back({
        .material_id16_ypos16 = math::pack_u16(static_cast<u16>(material_index), glm::packHalf1x16(position.y)),
        .flags16_distance16 = math::pack_u16(static_cast<u16>(flags), glm::packHalf1x16(distance)),
        .transform_id = SlotMap_decode_id(*transform_id).index,
        .frame_uv_size16x2 = glm::packHalf2x16(frame_uv_size),
        .frame_uv_offset16x2 = glm::packHalf2x16(frame_uv_offset),
      });
    }
  );

  sprites.upload(App::get_rendercontext());
}

auto RendererInstance::update_particles(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  auto& particles = self.particles;
  particles.emitters.clear();
  particles.instructions.clear();
  particles.constants.clear();
  particles.meshes.clear();
  particles.spawn_count = 0;
  particles.is_sorted = false;
  if (
    !self.camera || self.debug_view != GPU::DebugView::None || !cvar.cvar_particles_enable.as_bool() ||
    App::mod<Renderer>().materials_buffer.is_null()
  ) {
    return;
  }

  auto& asset_man = App::mod<AssetManager>();
  const auto time_step = static_cast<f32>(get_time_step(self.scene));
  const auto curve_sampler = SlotMap_decode_id(App::get_rendercontext().sampler(LinearSamplerClamped)).index;

  // where the programs of a system start, which all of its emitters run
  struct ProgramOffsets {
    ParticleSystemID system_id = ParticleSystemID::Invalid;
    u32 instructions = 0;
    u32 constants = 0;
  };
  auto uploaded_programs = ankerl::svector<ProgramOffsets, 8>{};
  auto pool_offset = 0_u32;
  self.scene.world.each(
    [&](flecs::entity entity, const TransformComponent&, const ParticleSystemComponent& component) -> void {
      auto* state = self.scene.particle_emitter_state(entity);
      if (state == nullptr || !state->asset) {
        return;
      }

      const auto system = asset_man.get_particle_system(state->asset_id);
      if (!system || !system->compile_error.empty()) {
        return;
      }

      auto offsets = std::ranges::find(uploaded_programs, state->asset_id, &ProgramOffsets::system_id);
      if (offsets == uploaded_programs.end()) {
        uploaded_programs.push_back({
          .system_id = state->asset_id,
          .instructions = static_cast<u32>(particles.instructions.size()),
          .constants = static_cast<u32>(particles.constants.size()),
        });
        offsets = uploaded_programs.end() - 1;

        const auto& programs = system->programs;
        particles.instructions
          .insert(particles.instructions.end(), programs.instructions.begin(), programs.instructions.end());
        particles.constants.insert(particles.constants.end(), programs.constants.begin(), programs.constants.end());
      }

      const auto& settings = system->emitter;
      const auto& render = system->render;
      const auto capacity = std::max(settings.capacity, 1_u32);
      particles.is_stale |= !state->pool_valid || state->pool_offset != pool_offset || state->capacity != capacity;
      state->pool_offset = pool_offset;
      state->capacity = capacity;
      state->pool_valid = true;

      const auto emitter_index = static_cast<u32>(particles.emitters.size());
      const auto has_curves = system->curve_atlas != nullptr && *system->curve_atlas;
      const auto step = time_step * std::max(component.simulation_speed, 0.0f);
      const auto world = self.scene.get_resolved_world_transform(entity);
      const auto rotation = to_rotation(world);
      auto emitter = GPU::ParticleEmitter{
        .transform = world,
        .rotation = {rotation.x, rotation.y, rotation.z, rotation.w},
        .pool_offset = pool_offset,
        .capacity = capacity,
        .spawn_offset = particles.spawn_count,
        .spawn_program_offset = offsets->instructions + system->programs.spawn_offset,
        .spawn_program_count = system->programs.spawn_count,
        .update_program_offset = offsets->instructions + system->programs.update_offset,
        .update_program_count = system->programs.update_count,
        .constants_offset = offsets->constants,
        .curve_atlas_index = has_curves ? system->curve_atlas->view_index() : ~0_u32,
        .curve_sampler_index = curve_sampler,
        .curve_row_count = system->curve_row_count(),
        .atlas_row_count = system->atlas_row_count(),
        .material_index = find_material_index(asset_man, render.material),
        .flipbook_x = std::max(render.flipbook.x, 1_u32),
        .flipbook_y = std::max(render.flipbook.y, 1_u32),
        .flags = to_emitter_flags(*system),
        .shape = settings.shape,
        // different for every emitter of the same system
        .seed = settings.seed ^ component.seed ^ (emitter_index * 2654435761_u32),
        .delta_time = step,
        .restitution = render.restitution,
        .soft_particle_distance = render.soft_particle_distance,
        .velocity_stretch = render.velocity_stretch,
        .lifetime = settings.lifetime,
        .shape_params = {settings.shape_size, settings.shape_angle},
        .velocity_offset = glm::vec4(component.velocity_offset, 0.0f),
      };
      for (auto i = 0_u32; i < GPU::PARTICLE_USER_PARAM_COUNT; i++) {
        const auto default_value = i < system->parameters.size() ? system->parameters[i].default_value
                                                                 : glm::vec4(0.0f);
        emitter.user_params[i] = component.override_parameters ? component.parameter(i) : default_value;
      }

      emitter.spawn_count = std::min(run_emitter(*state, *system, component, emitter.user_params, step), capacity);
      emitter.time = state->time;
      if (static_cast<bool>(emitter.flags & GPU::ParticleEmitterFlags::MeshRenderer)) {
        const auto model = asset_man.get_model(render.mesh);
        if (const auto mesh = model ? to_particle_mesh(*model, emitter_index) : nullopt) {
          particles.meshes.push_back(*mesh);
        }
      }

      particles.emitters.push_back(emitter);
      particles.spawn_count += emitter.spawn_count;
      particles.is_sorted |= render.sort;
      pool_offset += capacity;
    }
  );
  if (particles.emitters.empty()) {
    return;
  }

  particles.is_stale |= particles.capacity != pool_offset;
  particles.capacity = pool_offset;
  particles.is_sorted &= cvar.cvar_particle_sort.as_bool();
  if (!particles.create()) {
    if (!self.has_warned_particle_memory) {
      OX_LOG_ERROR("Failed to allocate memory for {} particles, none are drawn.", particles.capacity);
      self.has_warned_particle_memory = true;
    }

    particles.emitters.clear();
  }
}

auto RendererInstance::update_debug_shapes(this RendererInstance& self, const RendererCVar& cvar) -> void {
  ZoneScoped;

  auto& debug_renderer = self.scene.debug_renderer;
  self.debug_shapes.ranges = {};
  if (!self.camera || !cvar.cvar_enable_debug_renderer.as_bool()) {
    // the scene adds more every frame, whether they are drawn or not
    debug_renderer.discard();
    return;
  }

  if (cvar.cvar_freeze_culling_frustum.as_bool() && cvar.cvar_draw_camera_frustum.as_bool()) {
    const auto& frozen = self.cull_camera;
    debug_renderer
      .draw_frustum(frozen.projection_view, glm::vec4(0.0f, 1.0f, 0.0f, 1.0f), frozen.near_clip, self.camera->far_clip);
  }

  self.debug_shapes.collect(
    App::get_rendercontext(),
    debug_renderer,
    {.position = glm::vec3(self.camera->position), .right = self.camera->right, .up = self.camera->up}
  );
}

auto RendererInstance::update(
  this RendererInstance& self, const RendererInstanceUpdateInfo& info, const RendererCVar& cvar
) -> void {
  ZoneScoped;

  self.update_camera(cvar);
  self.update_lighting(cvar);
  self.update_fog();
  self.update_ambient_occlusion(cvar);
  self.update_reflections(cvar);
  self.update_upscaler(cvar);
  self.update_post_process(cvar);
  self.update_lens_effects();
  self.mesh_instance_count = info.mesh_instance_count;
  self.max_meshlet_instance_count = info.max_meshlet_instance_count;
  // what loaded after the renderer's own update, like the model of a thumbnail, isn't in the buffer yet
  App::mod<Renderer>().sync_materials();
  self.update_skinning(info);
  self.is_uploaded = self.upload_scene(info);
  self.has_geometry = self.is_uploaded && info.mesh_instance_count != 0 && info.max_meshlet_instance_count != 0 &&
                      !App::mod<Renderer>().materials_buffer.is_null();
  const auto* terrain = self.scene.terrain.get();
  self.has_terrain = terrain != nullptr && terrain->is_baked() && !App::mod<Renderer>().materials_buffer.is_null() &&
                     self.patch_visibility.create(
                       static_cast<u64>(terrain->patch_count.x) * terrain->patch_count.y,
                       "terrain patch visibility"
                     );
  self.has_blend_materials = self.has_geometry && App::mod<Renderer>().blend_material_count != 0;
  self.has_refractor_materials = self.has_geometry && App::mod<Renderer>().refractor_material_count != 0;
  self.debug_view = to_shown_view(
    static_cast<GPU::DebugView>(cvar.cvar_debug_view.get()),
    self.ambient_occlusion.has_value(),
    self.reflections && (self.has_geometry || self.has_terrain),
    self.has_blend_materials,
    self.has_refractor_materials
  );
  self.update_occlusion_culling(cvar);
  self.update_contact_shadows(cvar);
  self.update_shadows(info, cvar);
  self.update_decals();
  self.update_sprites();
  self.update_particles(cvar);
  self.update_debug_shapes(cvar);
}

auto RendererInstance::prepare_camera(this RendererInstance& self, glm::uvec2 target_size) -> GPU::Camera {
  ZoneScoped;

  auto camera = *self.camera;
  camera.resolution = target_size;
  // a debug view is about single pixels
  self.lighting.is_upscaled = false;
  if (self.upscaler && self.debug_view == GPU::DebugView::None) {
    const auto render_size = upscaler_render_extent(target_size, self.upscaler->quality);
    self.lighting.is_upscaled = self.upscaler_history.prepare(render_size, target_size, self.is_camera_cut);
    if (self.lighting.is_upscaled) {
      camera.resolution = render_size;
      camera.texture_mip_bias = upscaler_mip_bias(render_size, target_size);
      camera.temporalaa_jitter_prev = self.upscaler_history.jitter;
      if (self.upscaler->is_jittering) {
        const auto phase_count = upscaler_jitter_phase_count(render_size.x, target_size.x);
        camera.temporalaa_jitter = upscaler_jitter_offset(self.upscaler_history.frame_count, phase_count);
      }
    }
  }

  if (camera.fog.volumetric_distance > 0.0f && !self.fog_history.create(glm::uvec2(camera.resolution))) {
    // what doesn't need any memory covers all of it instead
    camera.fog.volumetric_distance = 0.0f;
  }

  // the jitter of the last frame is only known while the upscaler goes on
  const auto is_history_cut = self.is_camera_cut ||
                              (self.lighting.is_upscaled && self.upscaler_history.frame_count == 0);
  self.lighting.has_reflections = self.reflections && (self.has_geometry || self.has_terrain) &&
                                  self.reflection_history.prepare(glm::uvec2(camera.resolution), is_history_cut);

  return camera;
}

auto RendererInstance::render(
  this RendererInstance& self, gir::Module& module, gir::ValueId target, glm::ivec2, glm::ivec2 viewport_size
) -> option<RenderedView> {
  ZoneScoped;

  self.viewport_size = viewport_size;

  module.clear(target, gir::ClearValue::color(0.0f, 0.0f, 0.0f, 1.0f));
  if (!self.camera) {
    return nullopt;
  }

  auto& render_context = App::get_rendercontext();
  const auto target_extent = module.image_info(target).extent;
  const auto camera = self.prepare_camera({target_extent.width, target_extent.height});
  const auto extent = gir::Extent3D{static_cast<u32>(camera.resolution.x), static_cast<u32>(camera.resolution.y), 1};
  const auto camera_buffer = filled_buffer(module, gir::BufferUsage::Uniform, camera, "camera");
  const auto visbuffer = create_visbuffer(module, extent, self.debug_view == GPU::DebugView::Overdraw);
  auto view = RenderedView{.camera = camera_buffer, .depth = visbuffer.depth, .scene_depth = visbuffer.depth};
  self.draw_scene(module, camera, camera_buffer, visbuffer, target, view);
  if (extent != target_extent) {
    view.depth = upscale_depth(module, render_context, view.scene_depth, target_extent);
  }
  if (!self.debug_shapes.ranges.empty()) {
    draw_debug_shapes(module, render_context, self.debug_shapes, camera_buffer, view.depth, target);
  }

  return view;
}

auto RendererInstance::draw_entity_ids(this RendererInstance& self, gir::Module& module, const RenderedView& view)
  -> gir::ValueId {
  ZoneScoped;

  auto& render_context = App::get_rendercontext();
  auto surfaces = ankerl::svector<VisBuffer, 3>{};
  if (view.opaque) {
    surfaces.push_back(*view.opaque);
  }
  if (view.refractors) {
    surfaces.push_back(*view.refractors);
  }
  if (view.blend_surfaces) {
    surfaces.push_back(*view.blend_surfaces);
  } else if (view.blend) {
    surfaces.push_back(draw_transparent_visbuffer(module, render_context, view.scene, *view.blend, *view.opaque));
  }

  const auto extent = module.image_info(view.scene_depth).extent;
  const auto entity_ids = resolve_entity_ids(module, render_context, surfaces, view.terrain_transform_index, extent);
  if (view.has_sprites) {
    draw_sprite_ids(
      module,
      render_context,
      self.sprites,
      view.camera,
      module.import_buffer(self.transforms_buffer, gir::Access::MemoryRead),
      module.import_buffer(App::mod<Renderer>().materials_buffer, gir::Access::MemoryRead),
      view.scene_depth,
      entity_ids
    );
  }

  return entity_ids;
}

auto RendererInstance::prepare_scene(this RendererInstance& self, gir::Module& module, gir::ValueId camera_buffer)
  -> SceneValues {
  ZoneScoped;

  const auto materials = module.import_buffer(App::mod<Renderer>().materials_buffer, gir::Access::MemoryRead);
  if (!self.has_geometry) {
    // who looks for a mesh behind a pixel binds these, even if there is only terrain
    const auto nothing = uploaded_buffer(module, std::span<const GPU::Mesh>(), "no meshes");
    return {
      .camera = camera_buffer,
      .meshes = nothing,
      .mesh_instances = nothing,
      .skinned_vertices = nothing,
      .transforms = nothing,
      .previous_transforms = nothing,
      .materials = materials,
    };
  }

  const auto mesh_instances = module.import_buffer(self.mesh_instances_buffer, gir::Access::MemoryRead);
  auto values = SceneValues{
    .camera = camera_buffer,
    .meshes = module.import_buffer(self.meshes_buffer, gir::Access::MemoryRead),
    .mesh_instances = copy_mesh_instances(module, mesh_instances, self.mesh_instance_count, "view mesh instances"),
    .transforms = module.import_buffer(self.transforms_buffer, gir::Access::MemoryRead),
    .previous_transforms = module.import_buffer(self.previous_transforms_buffer, gir::Access::MemoryRead),
    .materials = materials,
    .mesh_instance_count = self.mesh_instance_count,
    .max_meshlet_instance_count = self.max_meshlet_instance_count,
    .has_blend_materials = self.has_blend_materials,
    .has_refractor_materials = self.has_refractor_materials,
  };
  values.skinned_vertices = self.skinning.vertex_count != 0
                              ? skin_vertices(module, App::get_rendercontext(), self.skinning, values)
                              : values.meshes;

  return values;
}

auto RendererInstance::draw_scene(
  this RendererInstance& self,
  gir::Module& module,
  const GPU::Camera& camera,
  gir::ValueId camera_buffer,
  VisBuffer visbuffer,
  gir::ValueId target,
  RenderedView& view
) -> void {
  ZoneScoped;

  const auto is_shadow_view = self.debug_view == GPU::DebugView::RMVSM ||
                              self.debug_view == GPU::DebugView::RMVSMPointSpot;
  const auto is_refractor_view = self.debug_view == GPU::DebugView::Refractors ||
                                 self.debug_view == GPU::DebugView::RefractorDepth;
  const auto is_reflection_view = self.debug_view == GPU::DebugView::SSSRReflection ||
                                  self.debug_view == GPU::DebugView::SSSRConfidence ||
                                  self.debug_view == GPU::DebugView::SSSRVariance ||
                                  self.debug_view == GPU::DebugView::SSSRSampleCount;
  const auto is_lit = self.debug_view == GPU::DebugView::None || is_reflection_view ||
                      self.debug_view == GPU::DebugView::TransparencyCoverage ||
                      self.debug_view == GPU::DebugView::ReactiveMask;
  // without surfaces there is still a sky, but no debug view of it
  const auto has_surfaces = self.has_geometry || self.has_terrain;
  if (!has_surfaces && !is_lit) {
    return;
  }

  auto& render_context = App::get_rendercontext();
  const auto extent = module.image_info(visbuffer.depth).extent;
  const auto is_counting_overdraw = self.debug_view == GPU::DebugView::Overdraw;
  const auto has_volumetric_fog = camera.fog.volumetric_distance > 0.0f;
  const auto gbuffer = create_gbuffer(module, extent, self.lighting.has_reflections);

  const auto lights = upload_lights(module, render_context, self.lighting.lights, glm::vec3(camera.position));

  auto scene = SceneValues{.camera = camera_buffer};
  auto froxel_depths = gir::ValueId::Invalid;
  auto refractors = option<VisBuffer>();
  auto blend = option<VisibleGeometry>();
  auto shadows = option<ShadowValues>();
  auto ambient_occlusion = gir::ValueId::Invalid;
  if (has_surfaces) {
    scene = self.prepare_scene(module, camera_buffer);
    auto cull_camera = self.cull_camera;
    cull_camera.resolution = camera.resolution;
    cull_camera.mesh_instance_count = scene.mesh_instance_count;
    cull_camera.meshlet_instance_capacity = scene.max_meshlet_instance_count;

    auto terrain = option<TerrainValues>();
    if (self.has_terrain) {
      const auto* layer = self.scene.terrain_entity.try_get<LayerComponent>();
      const auto layer_mask = static_cast<u32>(layer != nullptr ? layer->layer : LayerComponent{}.layer);
      const auto visibility = self.patch_visibility.import(module);
      terrain = prepare_terrain(
        module,
        render_context,
        *self.scene.terrain,
        static_cast<f32>(get_time_step(self.scene)),
        layer_mask,
        visibility
      );
      if (const auto transform_id = self.scene.get_entity_transform_id(self.scene.terrain_entity)) {
        view.terrain_transform_index = SlotMap_decode_id(*transform_id).index;
      }
    }

    const auto is_testing_meshlets = self.is_culling_occlusion && self.has_geometry;
    const auto opaque = draw_opaque_geometry(
      module,
      render_context,
      scene,
      terrain,
      cull_camera,
      is_testing_meshlets ? self.meshlet_visibility.import(module) : gir::ValueId::Invalid,
      visbuffer,
      self.is_culling_occlusion,
      is_counting_overdraw
    );
    visbuffer.meshlet_instances = self.has_geometry ? opaque.meshes.meshes.meshlet_instances : scene.meshes;
    visbuffer.mesh_instances = scene.mesh_instances;
    view.scene = scene;
    view.opaque = visbuffer;

    const auto decals = cull_decals(module, render_context, self.decals, camera_buffer, visbuffer.depth);
    if (self.has_geometry) {
      decode_visbuffer(module, render_context, scene, visbuffer, decals, gbuffer);
    }
    if (terrain) {
      decode_terrain(module, render_context, *terrain, scene, visbuffer, decals, gbuffer);
    }
    const auto is_gbuffer_view = !is_lit && !is_shadow_view && !is_refractor_view;
    if (self.ambient_occlusion && (!is_gbuffer_view || self.debug_view == GPU::DebugView::GTAO)) {
      ambient_occlusion = generate_ambient_occlusion(
        module,
        render_context,
        camera,
        camera_buffer,
        visbuffer.depth,
        gbuffer.normal,
        *self.ambient_occlusion
      );
    }

    if (is_gbuffer_view) {
      draw_debug_view(module, render_context, scene, visbuffer, gbuffer, ambient_occlusion, target, self.debug_view);
      return;
    }

    // what blends is drawn again after lighting, so it is the last one to use the indices
    if (scene.has_refractor_materials) {
      const auto visible = cull_transparent_geometry(
        module,
        render_context,
        scene,
        cull_camera,
        opaque.hiz,
        opaque.meshes,
        GPU::MaterialClass::Refractor
      );
      refractors = draw_transparent_visbuffer(module, render_context, scene, visible, visbuffer);
      view.refractors = refractors;
    }
    if (is_refractor_view) {
      draw_transparency_view(
        module,
        render_context,
        scene,
        {},
        refractors,
        gir::ValueId::Invalid,
        target,
        self.debug_view
      );
      return;
    }
    if (scene.has_blend_materials) {
      blend = cull_transparent_geometry(
        module,
        render_context,
        scene,
        cull_camera,
        opaque.hiz,
        opaque.meshes,
        GPU::MaterialClass::Blend
      );
      view.blend = blend;
    }

    if (has_volumetric_fog) {
      froxel_depths = find_froxel_depths(module, render_context, camera_buffer, visbuffer.depth);
    }
    if (self.has_shadows) {
      auto transparent_surfaces = ankerl::svector<VisBuffer, 2>{};
      if (refractors) {
        transparent_surfaces.push_back(*refractors);
      }
      if (blend) {
        view.blend_surfaces = draw_transparent_visbuffer(module, render_context, scene, *blend, visbuffer);
        transparent_surfaces.push_back(*view.blend_surfaces);
      }
      auto shadow_scene = scene;
      shadow_scene.mesh_instances = copy_mesh_instances(
        module,
        module.import_buffer(self.mesh_instances_buffer, gir::Access::MemoryRead),
        self.mesh_instance_count,
        "shadow mesh instances"
      );
      shadows = draw_shadows(
        module,
        render_context,
        self.shadow_maps,
        self.lighting,
        lights,
        shadow_scene,
        visbuffer,
        transparent_surfaces,
        gbuffer,
        froxel_depths,
        glm::vec3(camera.position)
      );
    }

    // a light that casts no shadow has no pages to show, so that shows the lit scene
    if (
      shadows && ((self.debug_view == GPU::DebugView::RMVSM && shadows->has_sun) ||
                  (self.debug_view == GPU::DebugView::RMVSMPointSpot && shadows->has_pointspot))
    ) {
      draw_shadow_debug_view(
        module,
        render_context,
        *shadows,
        lights,
        camera_buffer,
        visbuffer,
        gbuffer,
        target,
        self.debug_view
      );
      return;
    }
  } else if (has_volumetric_fog) {
    froxel_depths = find_froxel_depths(module, render_context, camera_buffer, visbuffer.depth);
  }

  auto lighting = prepare_lighting(
    module,
    render_context,
    self.lighting,
    lights,
    shadows ? *shadows : create_empty_shadows(module),
    self.atmosphere_images,
    camera,
    camera_buffer
  );
  if (has_volumetric_fog) {
    lighting.froxels = draw_volumetric_fog(
      module,
      render_context,
      self.volumetric_fog,
      self.fog_history,
      lighting,
      camera_buffer,
      froxel_depths
    );
  }

  auto scene_color = SceneColor{.reactive = create_reactive_mask(module, extent)};
  scene_color.color = draw_lighting(
    module,
    render_context,
    self.lighting,
    lighting,
    camera,
    camera_buffer,
    visbuffer.depth,
    gbuffer,
    ambient_occlusion
  );
  // the one of the last frame, until this one is finished and gets its own
  auto exposure = gir::ValueId::Invalid;
  if (self.eye_adaptation) {
    exposure = module.import_buffer(self.exposure_buffer, gir::Access::FragmentUniformRead);
  } else {
    const auto fixed = GPU::HistogramLuminance{.exposure = self.post_process.exposure};
    exposure = filled_buffer(module, gir::BufferUsage::Uniform, fixed, "fixed exposure");
  }

  auto refractor_reflections = gir::ValueId::Invalid;
  if (self.lighting.has_reflections) {
    const auto inputs = ReflectionInputs{
      .color = scene_color.color,
      .depth = visbuffer.depth,
      .ambient_occlusion = ambient_occlusion,
      .exposure = exposure,
    };
    const auto reflections = trace_reflections(
      module,
      render_context,
      self.reflection_history,
      *self.reflections,
      App::mod<Renderer>().blue_noise_texture,
      camera_buffer,
      gbuffer,
      lighting.sky,
      self.lighting.atmosphere.has_value(),
      inputs
    );
    if (is_reflection_view) {
      draw_reflection_view(module, render_context, reflections, target, self.debug_view);
      return;
    }

    draw_reflections(module, render_context, reflections, camera_buffer, gbuffer, inputs);
    if (refractors) {
      refractor_reflections = trace_refractor_reflections(
        module,
        render_context,
        reflections,
        scene,
        *refractors,
        visbuffer.depth,
        gbuffer.normal,
        lighting.settings
      );
    }
  }
  if (has_volumetric_fog || camera.fog.density > 0.0f) {
    draw_fog(module, render_context, lighting, camera_buffer, visbuffer.depth, scene_color.color);
  }

  auto blended = BlendedLayers{};
  if (blend) {
    blended = accumulate_blended_surfaces(
      module,
      render_context,
      scene,
      lighting,
      *blend,
      visbuffer.depth,
      refractors ? refractors->depth : gir::ValueId::Invalid
    );
    if (self.debug_view == GPU::DebugView::TransparencyCoverage) {
      draw_transparency_view(
        module,
        render_context,
        scene,
        blended,
        refractors,
        gir::ValueId::Invalid,
        target,
        self.debug_view
      );
      return;
    }

    resolve_blended_surfaces(module, render_context, blended.back, scene_color);
  }
  if (refractors) {
    draw_refractors(
      module,
      render_context,
      scene,
      lighting,
      *refractors,
      refractor_reflections,
      visbuffer.depth,
      scene_color
    );
    if (blend) {
      resolve_blended_surfaces(module, render_context, blended.front, scene_color);
    }
  }

  if (!self.sprites.sprites.empty()) {
    const auto transforms = module.import_buffer(self.transforms_buffer, gir::Access::MemoryRead);
    const auto materials = module.import_buffer(App::mod<Renderer>().materials_buffer, gir::Access::MemoryRead);
    draw_sprites(
      module,
      render_context,
      self.sprites,
      camera_buffer,
      transforms,
      materials,
      visbuffer.depth,
      scene_color
    );
    view.has_sprites = true;
  }
  if (!self.particles.emitters.empty()) {
    const auto materials = module.import_buffer(App::mod<Renderer>().materials_buffer, gir::Access::MemoryRead);
    const auto values = simulate_particles(module, render_context, self.particles, camera_buffer, visbuffer.depth);
    draw_particles(
      module,
      render_context,
      self.particles,
      values,
      lighting,
      camera_buffer,
      materials,
      visbuffer.depth,
      scene_color
    );
  }
  if (self.debug_view == GPU::DebugView::ReactiveMask) {
    draw_transparency_view(module, render_context, scene, {}, nullopt, scene_color.reactive, target, self.debug_view);
    return;
  }

  if (self.eye_adaptation) {
    // a cut opens at the exposure it needs, easing over from the last shot would start it too dark or too bright
    const auto delta_time = static_cast<f32>(App::get_timestep().get_seconds());
    const auto adaptation = self.is_camera_cut ? 1.0f
                                               : 1.0f - std::exp(-self.eye_adaptation->adaptation_speed * delta_time);
    exposure =
      adapt_exposure(module, render_context, scene_color.color, self.exposure_buffer, *self.eye_adaptation, adaptation);
  }

  // what follows is about the finished picture
  auto color = scene_color.color;
  if (self.lighting.is_upscaled) {
    color = upscale(
      module,
      render_context,
      self.upscaler_history,
      *self.upscaler,
      camera,
      {.scene = scene_color, .depth = visbuffer.depth, .velocity = gbuffer.velocity, .exposure = exposure},
      static_cast<f32>(App::get_timestep().get_seconds())
    );
  }

  auto bloom = gir::ValueId::Invalid;
  if (self.post_process.bloom) {
    bloom = draw_bloom(module, render_context, color, exposure, *self.post_process.bloom);
  }

  // FXAA looks for edges the way the eye does, so it needs the colors that end up on the screen
  const auto tonemapped = self.post_process.has_fxaa
                            ? module.transient_image({
                                .extent = extent,
                                .format = gir::Format::RGBA16Float,
                                .usage = gir::ImageUsage::ColorAttachment | gir::ImageUsage::Sampled,
                                .name = "tonemapped",
                              })
                            : target;
  draw_tonemap(module, render_context, color, exposure, bloom, tonemapped, self.post_process, self.color_grading_lut);
  if (self.post_process.has_fxaa) {
    draw_fxaa(module, render_context, tonemapped, target, self.post_process);
  }
}
} // namespace ox
