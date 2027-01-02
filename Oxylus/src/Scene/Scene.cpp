#include "Scene/Scene.hpp"

#include "Render/RenderContext.hpp"
#include "Render/Renderer.hpp"

// clang-format off
#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/AllowedDOFs.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Character/Character.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/ConvexHullShape.h>
#include <Jolt/Physics/Collision/Shape/CylinderShape.h>
#include <Jolt/Physics/Collision/Shape/HeightFieldShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/MutableCompoundShape.h>
#include <Jolt/Physics/Collision/Shape/OffsetCenterOfMassShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>
#include <Jolt/Physics/Collision/Shape/SphereShape.h>
#include <Jolt/Physics/Collision/Shape/TaperedCapsuleShape.h>
#include <Jolt/Physics/Vehicle/VehicleCollisionTester.h>
#include <Jolt/Physics/Vehicle/VehicleConstraint.h>
#include <Jolt/Physics/Vehicle/WheeledVehicleController.h>
// clang-format on
#include <RmlUi/Core.h>
#include <algorithm>
#include <ankerl/svector.h>
#include <cmath>
#include <cstring>
#include <gir/module.hpp>
#include <glm/gtx/compatibility.hpp>
#include <glm/gtx/matrix_decompose.hpp>
#include <memory>
#include <ranges>
#include <simdjson.h>

#include "Asset/AssetFile.hpp"
#include "Asset/AssetManager.hpp"
#include "Audio/AudioEngine.hpp"
#include "Core/App.hpp"
#include "Core/JobManager.hpp"
#include "Core/Option.hpp"
#include "Core/VFS.hpp"
#include "Memory/Stack.hpp"
#include "OS/File.hpp"
#include "Physics/Physics.hpp"
#include "Physics/PhysicsInterfaces.hpp"
#include "Physics/PhysicsMaterial.hpp"
#include "Render/Camera.hpp"
#include "Render/DebugRenderer.hpp"
#include "Scene/ComponentRegistry.hpp"
#include "Scene/EntitySerializer.hpp"
#include "UI/RmlRenderer.hpp"
#include "UI/RmlUI.hpp"
#include "UI/RmlView.hpp"
#include "Utils/JsonWriter.hpp"
#include "Utils/Log.hpp"
#include "Utils/Timestep.hpp"

namespace ox {
static SceneScriptHost* scene_script_host = nullptr;

struct GameComponentModule {
  std::string name = {};
  void (*bind)(ComponentRegistry& registry) = nullptr;
};

static auto game_component_modules = std::vector<GameComponentModule>{};

static auto import_game_components(flecs::world& world, ComponentDB& component_db) -> void {
  ZoneScoped;

  for (const auto& [name, bind] : game_component_modules) {
    const auto module = world.entity(name.c_str()).add(flecs::Module);
    const auto previous_scope = world.set_scope(module);
    auto registry = ComponentRegistry{world};
    bind(registry);
    world.set_scope(previous_scope);

    component_db.import_module(module);
  }
}

// how a saved MeshComponent's mesh_index counts a model's meshes. 2 counts each glTF primitive once however many nodes
// use it, a scene without the field predates that and gets remapped through `Model::legacy_mesh_indices`
constexpr static auto SCENE_MESH_NUMBERING = 2_u32;

struct UnresolvedComponent {
  std::string name = {};
  std::string json = {};
};

// components a scene names that nothing defines yet, a C# one while the scripts don't load. Kept as written so
// saving the scene writes them back instead of dropping them
struct UnresolvedComponents {
  std::vector<UnresolvedComponent> components = {};
};

// a token's raw JSON runs on to the next token, whitespace included
static auto trim_token(std::string_view token) -> std::string_view {
  const auto end = token.find_last_not_of(" \t\r\n");
  return end == std::string_view::npos ? std::string_view{} : token.substr(0, end + 1);
}

// rewritten through the writer rather than pasted, so a kept component is formatted like the rest of the scene
static auto copy_json_value(JsonWriter& writer, simdjson::ondemand::value value) -> void {
  switch (value.type().value_unsafe()) {
    case simdjson::ondemand::json_type::object: {
      writer.begin_obj();
      for (auto field : value.get_object()) {
        writer.key(field.escaped_key().value_unsafe());
        copy_json_value(writer, field.value().value_unsafe());
      }
      writer.end_obj();
      break;
    }
    case simdjson::ondemand::json_type::array: {
      writer.begin_array();
      for (auto element : value.get_array()) {
        copy_json_value(writer, element.value_unsafe());
      }
      writer.end_array();
      break;
    }
    default: writer.new_value(trim_token(value.raw_json_token())); break;
  }
}

// a cooked scene is a pack holding its JSON, anything else is the JSON the editor saved
static auto read_scene_json(const std::filesystem::path& path) -> option<std::string> {
  ZoneScoped;

  if (path.extension() == ".oxpack") {
    auto pack = AssetFile::unpack(path);
    if (!pack) {
      return nullopt;
    }

    for (auto& entry : pack->entries) {
      if (auto* scene_data = std::get_if<SceneData>(&entry.data)) {
        return std::move(scene_data->json);
      }
    }

    OX_LOG_ERROR("Asset pack '{}' contains no scene.", path);
    return nullopt;
  }

  auto content = File::to_string(path);
  if (content.empty()) {
    OX_LOG_ERROR("Failed to read/open file {}!", path);
    return nullopt;
  }

  return content;
}

auto wrap_clip_time(const f32 time, const f32 duration, const bool loop) -> f32 {
  if (duration <= 0.0f) {
    return 0.0f;
  }

  if (!loop) {
    return glm::clamp(time, 0.0f, duration);
  }

  // two fmods so a negative playback speed wraps to the tail rather than to a negative time
  return std::fmod(std::fmod(time, duration) + duration, duration);
}

// samples, blends and skins one instance from the inputs `update_animations` settled on. Touches
// nothing but the instance and its own slice of `skinning_transforms`, so instances run in parallel
static auto evaluate_animation_instance(
  AnimationInstance& instance, std::span<GPU::SkinningTransform> skinning_transforms
) -> void {
  ZoneScoped;

  auto skeleton = instance.skeleton.get();
  if (!skeleton || !skeleton->is_valid()) {
    return;
  }

  instance.pose.skeleton = skeleton.value;
  auto& task_system = instance.task_system;
  task_system.reset();

  // lock-free reads stay valid until the next commit, which is after the sampling below, so both clips
  // of a crossfade can be read at once
  const auto& evaluation = instance.evaluation;
  auto is_sampled = false;
  const auto clip = evaluation.has_clip ? instance.clip.get() : AssetView<AnimationClip>{};
  if (clip && clip->skeleton_uuid == instance.skeleton.uuid()) {
    auto task = task_system.register_sample(clip.value, evaluation.current_time);
    const auto fade_from = evaluation.has_fade ? instance.fade_from_clip.get() : AssetView<AnimationClip>{};
    if (fade_from && fade_from->skeleton_uuid == instance.skeleton.uuid()) {
      const auto fade_task = task_system.register_sample(fade_from.value, evaluation.fade_from_time);
      // source is the outgoing clip, target the incoming one, so the weight runs 0 -> 1
      task = task_system.register_blend(fade_task, task, evaluation.fade_weight);
    }

    if (task != INVALID_POSE_TASK) {
      task_system.execute(*skeleton.value, instance.pose);
      is_sampled = true;
    }
  }

  if (!is_sampled) {
    // not playing, no clip yet, or it failed to load, so fall back to the reference pose because
    // leaving the skinning transforms untouched would collapse every vertex onto the origin
    instance.pose.parent_space_transforms = skeleton->parent_space_reference_pose;
    instance.pose.clear_model_space_transforms();
    instance.pose.state = Pose::State::ReferencePose;
  }

  instance.pose.calculate_model_space_transforms();

  // bone positions inflated by the model's widest bone influence: tight enough to cull with,
  // loose enough to cover every pose the clip can reach
  auto bounds_min = glm::vec3(std::numeric_limits<f32>::max());
  auto bounds_max = glm::vec3(std::numeric_limits<f32>::lowest());
  for (const auto& bone : instance.pose.model_space_transforms) {
    bounds_min = glm::min(bounds_min, bone.translation());
    bounds_max = glm::max(bounds_max, bone.translation());
  }

  // GPU::MeshBounds::aabb_extent is the full box size, not a half-extent (AABB::from_bounds
  // halves it), so the influence radius contributes twice, once on each side
  instance.bounds.aabb_center = (bounds_min + bounds_max) * 0.5f;
  instance.bounds.aabb_extent = (bounds_max - bounds_min) + glm::vec3(2.0f * instance.influence_radius);

  const auto writable = skinning_transforms.subspan(instance.bone_offset, instance.bone_count);
  for (auto i = 0_u32; i < instance.bone_count; ++i) {
    const auto skinning = instance.pose.model_space_transforms[i] * skeleton->inverse_bind_pose[i];
    writable[i].rotation = {skinning.rotation.x, skinning.rotation.y, skinning.rotation.z, skinning.rotation.w};
    writable[i].translation_scale = skinning.translation_scale;
  }

  instance.pose.skeleton = nullptr;
}

// shared by the main thread and the helper jobs. Held through an Arc, because a helper the pool
// starts late only finds the chunks gone and never touches `instances`, which may be gone by then
struct AnimationEvaluationBatch : ManagedObj {
  std::span<AnimationInstance* const> instances = {};
  std::span<GPU::SkinningTransform> skinning_transforms = {};
  u32 chunk_size = 1;
  u32 chunk_count = 0;
  std::atomic<u32> next_chunk = 0;
  std::atomic<u32> done_chunks = 0;
};

static auto run_animation_chunks(AnimationEvaluationBatch& batch) -> void {
  ZoneScoped;

  while (true) {
    // relaxed is enough to hand out indices, `done_chunks` is what publishes the results
    const auto chunk = batch.next_chunk.fetch_add(1, std::memory_order_relaxed);
    if (chunk >= batch.chunk_count) {
      return;
    }

    const auto first = static_cast<usize>(chunk) * batch.chunk_size;
    const auto count = std::min<usize>(batch.chunk_size, batch.instances.size() - first);
    for (auto* instance : batch.instances.subspan(first, count)) {
      evaluate_animation_instance(*instance, batch.skinning_transforms);
    }

    if (batch.done_chunks.fetch_add(1, std::memory_order_acq_rel) + 1 == batch.chunk_count) {
      batch.done_chunks.notify_all();
    }
  }
}

// the first skin under `node`, stopping at nested animators the same way relink_skinned_meshes_under
// does
static auto find_skin_skeleton(flecs::entity node) -> UUID {
  auto result = UUID(nullptr);
  node.children([&](flecs::entity child) {
    if (result || child.has<AnimatorComponent>()) {
      return;
    }

    if (const auto* skinned = child.try_get<SkinnedMeshComponent>(); skinned != nullptr && skinned->skeleton_uuid) {
      result = skinned->skeleton_uuid.uuid();
      return;
    }

    result = find_skin_skeleton(child);
  });

  return result;
}

// around both boxes
static auto merge_bounds(const GPU::MeshBounds& left, const GPU::MeshBounds& right) -> GPU::MeshBounds {
  auto merged = AABB::from_bounds(left.aabb_center, left.aabb_extent);
  merged.merge(AABB::from_bounds(right.aabb_center, right.aabb_extent));

  return {.aabb_center = merged.get_center(), .aabb_extent = merged.get_size()};
}

// a skinned mesh draws with its animator's transform, so once it has none it goes back to its own
static auto unlink_skinned_mesh(Scene& scene, flecs::entity entity) -> void {
  const auto instance_it = scene.entity_to_mesh_instance_map.find(entity);
  if (instance_it == scene.entity_to_mesh_instance_map.end()) {
    return;
  }

  auto* mesh_instance = scene.mesh_instances.slot(instance_it->second);
  if (mesh_instance == nullptr) {
    return;
  }

  mesh_instance->animator_entity = 0;
  if (
    const auto transform_it = scene.entity_transforms_map.find(entity);
    transform_it != scene.entity_transforms_map.end()
  ) {
    mesh_instance->transform_id = transform_it->second;
  }
  scene.dirty_mesh_instances.push_back(instance_it->second);
  scene.meshes_dirty = true;
}

class LayerMaskFilter final : public JPH::ObjectLayerFilter {
public:
  explicit LayerMaskFilter(u32 mask) : mask_(mask) {}

  auto ShouldCollide(JPH::ObjectLayer layer) const -> bool override {
    return layer < 32 && ((mask_ >> layer) & 1) != 0;
  }

private:
  u32 mask_ = 0;
};

class IgnoreBodyFilter final : public JPH::BodyFilter {
public:
  explicit IgnoreBodyFilter(JPH::BodyID ignored) : ignored_(ignored) {}

  auto ShouldCollide(const JPH::BodyID& body) const -> bool override { return body != ignored_; }

private:
  JPH::BodyID ignored_ = {};
};

static auto rigid_body_id(const flecs::world& world, const flecs::entity_t entity) -> JPH::BodyID {
  if (entity == 0 || !world.is_alive(entity)) {
    return {};
  }

  const auto* rigid_body = world.entity(entity).try_get<RigidBodyComponent>();
  if (!rigid_body || !rigid_body->runtime_body) {
    return {};
  }

  return static_cast<const JPH::Body*>(rigid_body->runtime_body)->GetID();
}

// a rebuild covers every change, and a scene that never renders never applies the queue, so neither queues
static auto is_queueing_mesh_instance_changes(Scene& scene) -> bool {
  if (scene.get_renderer_instance() == nullptr || scene.meshes_dirty) {
    return false;
  }

  // past this a rebuild is cheaper than replaying the changes one by one
  const auto queued = scene.removed_mesh_instance_slots.size() + scene.added_mesh_instances.size();
  if (queued > scene.gpu_mesh_instances.size() + 1024) {
    scene.meshes_dirty = true;
    scene.removed_mesh_instance_slots.clear();
    scene.added_mesh_instances.clear();
    return false;
  }

  return true;
}

static auto queue_mesh_instance_removal(Scene& scene, MeshInstanceID instance_id) -> void {
  if (is_queueing_mesh_instance_changes(scene)) {
    scene.removed_mesh_instance_slots.push_back(SlotMap_decode_id(instance_id).index);
  }
}

static auto queue_mesh_instance_addition(Scene& scene, MeshInstanceID instance_id) -> void {
  if (is_queueing_mesh_instance_changes(scene)) {
    scene.added_mesh_instances.push_back(instance_id);
  }
}

static auto get_mesh_aabb(const Model& model, usize mesh_index) -> AABB {
  if (mesh_index >= model.gpu_meshes.size()) {
    return {};
  }

  const auto& bounds = model.gpu_meshes[mesh_index].bounds;
  return AABB::from_bounds(bounds.aabb_center, bounds.aabb_extent);
}

// the pages the shadow of a mesh that is gone was drawn into are found by its box
static auto queue_removed_mesh_bounds(Scene& scene, const AABB& world_aabb) -> void {
  scene.removed_mesh_bounds.push_back({.aabb_center = world_aabb.get_center(), .aabb_extent = world_aabb.get_size()});
}

// the gpu transform is what the shadow was last drawn with, and it may still be at the previous position if the mesh
// moved this frame
static auto queue_removed_mesh_bounds(Scene& scene, const AABB& baked_aabb, const GPU::Transforms& transform) -> void {
  queue_removed_mesh_bounds(scene, baked_aabb.get_transformed(transform.world));
  if (transform.previous_world != transform.world) {
    queue_removed_mesh_bounds(scene, baked_aabb.get_transformed(transform.previous_world));
  }
}

// the same for everything a skeleton bends, whose shadows went where its last pose put them
static auto queue_removed_pose_bounds(Scene& scene, flecs::entity animator) -> void {
  const auto instance_it = scene.entity_to_animation_instance_map.find(animator);
  const auto transform_id = scene.get_entity_transform_id(animator);
  if (instance_it == scene.entity_to_animation_instance_map.end() || !transform_id) {
    return;
  }

  const auto* instance = scene.animation_instances.slot(instance_it->second);
  const auto* transform = scene.get_entity_transform(*transform_id);
  if (instance != nullptr && transform != nullptr && instance->drawn_bounds) {
    const auto& bounds = *instance->drawn_bounds;
    queue_removed_mesh_bounds(scene, AABB::from_bounds(bounds.aabb_center, bounds.aabb_extent), *transform);
  }
}

static auto is_skinned_gpu_mesh_instance(const Scene& scene, u32 gpu_index) -> bool {
  const auto skinned_index = scene.gpu_mesh_instances[gpu_index].skinned_instance_index;
  return skinned_index < scene.skinned_mesh_instances.size() &&
         scene.skinned_mesh_instances[skinned_index].gpu_instance_index == gpu_index;
}

// the last model and material resolved, because instances of one model usually come one after another.
// Lives for one `prepare_render`, as long as the view may be held
struct MeshInstanceLookup {
  UUID model_uuid = UUID(nullptr);
  AssetView<Model> model = {};
  ModelID model_id = ModelID::Invalid;
  UUID material_uuid = UUID(nullptr);
  MaterialID material_id = MaterialID::Invalid;
};

// appends one instance to the GPU tables, adding its mesh's entry on first use. Empty when the model is
// gone, or when the entry no longer matches it (a reloaded model, or a mesh that finished uploading since),
// which only a rebuild can fix because the entry's instances reserved their visibility ranges from it
static auto append_gpu_mesh_instance(
  Scene& scene, MeshInstanceLookup& lookup, u32 slot_index, const MeshInstance& mesh_instance
) -> option<u32> {
  auto& asset_man = App::mod<AssetManager>();
  if (!lookup.model || lookup.model_uuid != mesh_instance.model_uuid) {
    lookup.model.reset();
    lookup.model_id = ModelID::Invalid;
    {
      // scoped, because `get_model` re-enters `get_asset` and the registry lock is not recursive
      const auto model_asset = asset_man.get_asset(mesh_instance.model_uuid);
      lookup.model_id = model_asset ? model_asset->model_id : ModelID::Invalid;
    }

    lookup.model = asset_man.get_model(lookup.model_id);
    lookup.model_uuid = mesh_instance.model_uuid;
  }

  const auto& model = lookup.model;
  const auto model_id = lookup.model_id;
  if (!model) {
    return nullopt;
  }

  // a mesh's streamed fields are only written once its upload job sets its ready flag, so one still
  // uploading reads as empty. Spawning attaches only ready meshes, this is the fallback
  const auto is_mesh_ready = model->is_mesh_ready(mesh_instance.mesh_node_index);
  const auto lod0_meshlet_count = is_mesh_ready ? model->lod0_meshlet_counts[mesh_instance.mesh_node_index] : 0_u32;
  if (lookup.material_id == MaterialID::Invalid || lookup.material_uuid != mesh_instance.material_uuid) {
    {
      const auto material_asset = asset_man.get_asset(mesh_instance.material_uuid);
      lookup.material_id = material_asset ? material_asset->material_id : MaterialID::Invalid;
    }

    if (lookup.material_id == MaterialID::Invalid) {
      lookup.material_id = asset_man.get_null_material()->material_id;
    }

    lookup.material_uuid = mesh_instance.material_uuid;
  }

  const auto material_id = lookup.material_id;

  const auto source = std::pair(mesh_instance.model_uuid, mesh_instance.mesh_node_index);
  auto mesh_index = 0_u32;
  if (const auto it = scene.gpu_mesh_index_by_source.find(source); it != scene.gpu_mesh_index_by_source.end()) {
    mesh_index = it->second;
    const auto& mesh_source = scene.gpu_mesh_sources[mesh_index];
    if (mesh_source.model_id != model_id || mesh_source.lod0_meshlet_count != lod0_meshlet_count) {
      return nullopt;
    }
  } else {
    mesh_index = static_cast<u32>(scene.gpu_meshes.size());
    scene.gpu_meshes.emplace_back(is_mesh_ready ? model->gpu_meshes[mesh_instance.mesh_node_index] : GPU::Mesh{});
    scene.gpu_mesh_sources.emplace_back(
      Scene::GPUMeshSource{
        .model_id = model_id,
        .mesh_node_index = static_cast<u32>(mesh_instance.mesh_node_index),
        .lod0_meshlet_count = lod0_meshlet_count,
      }
    );
    scene.gpu_mesh_index_by_source.emplace(source, mesh_index);
    scene.is_gpu_meshes_changed = true;
  }

  // appended past every range in use, so its bits are still clear from the last reset
  scene.gpu_mesh_instances.emplace_back(
    GPU::MeshInstance{
      .mesh_index = mesh_index,
      .lod_index = 0,
      .material_index = SlotMap_decode_id(material_id).index,
      .transform_index = SlotMap_decode_id(mesh_instance.transform_id).index,
      .meshlet_instance_visibility_offset = scene.max_meshlet_instance_count,
      .flags = mesh_instance.cast_shadows ? GPU::MeshInstanceFlag::CastShadows : GPU::MeshInstanceFlag::None,
      .layer_mask = mesh_instance.layer_mask,
    }
  );
  scene.max_meshlet_instance_count += lod0_meshlet_count;

  const auto gpu_index = static_cast<u32>(scene.gpu_mesh_instances.size() - 1);
  auto& index_by_slot = scene.gpu_mesh_instance_index_by_slot;
  if (slot_index >= index_by_slot.size()) {
    index_by_slot.resize(slot_index + 1, ~0_u32);
  }

  index_by_slot[slot_index] = gpu_index;
  scene.gpu_mesh_instance_slot_by_index.push_back(slot_index);
  return gpu_index;
}

// swaps the last entry into the hole. False when only a rebuild can remove it: a skinned entry's index is
// also held by the skinned tables and its skinning job
static auto remove_gpu_mesh_instance(Scene& scene, u32 slot_index) -> bool {
  auto& index_by_slot = scene.gpu_mesh_instance_index_by_slot;
  if (slot_index >= index_by_slot.size() || index_by_slot[slot_index] == ~0_u32) {
    return true;
  }

  const auto hole = index_by_slot[slot_index];
  if (hole >= scene.gpu_mesh_instances.size()) {
    return false;
  }

  const auto last = static_cast<u32>(scene.gpu_mesh_instances.size() - 1);
  if (is_skinned_gpu_mesh_instance(scene, hole) || is_skinned_gpu_mesh_instance(scene, last)) {
    return false;
  }

  const auto mesh_index = scene.gpu_mesh_instances[hole].mesh_index;
  scene.unused_meshlet_instance_count += scene.gpu_mesh_sources[mesh_index].lod0_meshlet_count;
  if (hole != last) {
    // the moved entry keeps its visibility range, so what culling learned about it carries over
    scene.gpu_mesh_instances[hole] = scene.gpu_mesh_instances[last];
    const auto moved_slot = scene.gpu_mesh_instance_slot_by_index[last];
    scene.gpu_mesh_instance_slot_by_index[hole] = moved_slot;
    index_by_slot[moved_slot] = hole;
    scene.changed_mesh_instance_indices.push_back(hole);
  }

  scene.gpu_mesh_instances.pop_back();
  scene.gpu_mesh_instance_slot_by_index.pop_back();
  index_by_slot[slot_index] = ~0_u32;
  return true;
}

static auto physics_debug_draw_enabled(const Scene& scene) -> bool {
  return scene.renderer_cvar.cvar_enable_debug_renderer.as_bool() &&
         scene.renderer_cvar.cvar_enable_physics_debug_renderer.as_bool();
}

static auto apply_audio_source(ma_sound* sound, const AudioSourceComponent& c, flecs::entity entity) -> void {
  auto& audio_engine = App::mod<AudioEngine>();
  audio_engine.set_source_attenuation_model(sound, static_cast<AudioEngine::AttenuationModelType>(c.attenuation_model));
  audio_engine.set_source_volume(sound, c.volume);
  audio_engine.set_source_pitch(sound, c.pitch);
  audio_engine.set_source_looping(sound, c.looping);
  audio_engine.set_source_spatialization(sound, c.spatialization);
  if (c.spatialization) {
    // the cone points down local -z, the same way the listener faces
    const auto world = Scene::get_world_transform(entity);
    audio_engine.set_source_position(sound, glm::vec3(world[3]));
    audio_engine.set_source_direction(sound, -glm::normalize(glm::vec3(world[2])));
  }
  audio_engine.set_source_roll_off(sound, c.roll_off);
  audio_engine.set_source_min_gain(sound, c.min_gain);
  audio_engine.set_source_max_gain(sound, c.max_gain);
  audio_engine.set_source_min_distance(sound, c.min_distance);
  audio_engine.set_source_max_distance(sound, c.max_distance);
  audio_engine.set_source_cone(sound, c.cone_inner_angle, c.cone_outer_angle, c.cone_outer_gain);
  audio_engine.set_source_doppler_factor(sound, c.doppler_factor);
}

struct JsonEntityDeserializer : IEntitySerializer {
  simdjson::ondemand::value json_value;
  memory::ScopedStack stack;
  std::vector<UUID> requested_assets = {};
  // where the component being read lives, so a handle field can be found again once its asset loads
  flecs::entity_t entity_id = 0;
  flecs::entity_t component_id = 0;
  const u8* component_data = nullptr;
  std::vector<PendingAssetRef> pending_asset_refs = {};

  JsonEntityDeserializer(flecs::world& world_, simdjson::ondemand::value value_)
      : IEntitySerializer(world_),
        json_value(std::move(value_)) {}

  auto on_primitive(std::string_view name, Primitive primitive) -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error()) {
      return;
    }

    std::visit(
      ox::match{
        [](const auto&) {},
        [&](bool* v) {
          auto result = field_result.get_bool();
          if (!result.error()) {
            *v = result.value_unsafe();
          }
        },
        [&](c8* v) {
          auto result = field_result.get_string();
          if (!result.error() && !result.value_unsafe().empty()) {
            *v = result.value_unsafe()[0];
          }
        },
        [&](i8* v) {
          auto result = field_result.get_int64();
          if (!result.error()) {
            *v = static_cast<i8>(result.value_unsafe());
          }
        },
        [&](u8* v) {
          auto result = field_result.get_uint64();
          if (!result.error()) {
            *v = static_cast<u8>(result.value_unsafe());
          }
        },
        [&](i16* v) {
          auto result = field_result.get_int64();
          if (!result.error()) {
            *v = static_cast<i16>(result.value_unsafe());
          }
        },
        [&](u16* v) {
          auto result = field_result.get_uint64();
          if (!result.error()) {
            *v = static_cast<u16>(result.value_unsafe());
          }
        },
        [&](i32* v) {
          auto result = field_result.get_int64();
          if (!result.error()) {
            *v = static_cast<i32>(result.value_unsafe());
          }
        },
        [&](u32* v) {
          auto result = field_result.get_uint64();
          if (!result.error()) {
            *v = static_cast<u32>(result.value_unsafe());
          }
        },
        [&](i64* v) {
          auto result = field_result.get_int64();
          if (!result.error()) {
            *v = result.value_unsafe();
          }
        },
        [&](u64* v) {
          auto result = field_result.get_uint64();
          if (!result.error()) {
            *v = result.value_unsafe();
          }
        },
        [&](f32* v) {
          auto result = field_result.get_double();
          if (!result.error()) {
            *v = static_cast<f32>(result.value_unsafe());
          }
        },
        [&](f64* v) {
          auto result = field_result.get_double();
          if (!result.error()) {
            *v = result.value_unsafe();
          }
        },
      },
      primitive
    );
  }

  auto on_string(std::string_view name, const c8** str) -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error()) {
      return;
    }

    // the field owns its string and flecs frees it with the component, so it can't point into the scratch stack
    auto result = field_result.get_string();
    if (!result.error()) {
      ecs_os_free(const_cast<c8*>(*str));
      *str = ecs_os_strdup(stack.null_terminate_cstr(result.value_unsafe()));
    }
  }

  auto on_entity(std::string_view name, flecs::entity_t* entity) -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error()) {
      return;
    }

    auto result = field_result.get_string();
    if (!result.error()) {
      auto entity_name = result.value_unsafe();
      auto* entity_name_cstr = stack.null_terminate_cstr(entity_name);
      auto found_entity = world.lookup(entity_name_cstr);
      if (found_entity.is_valid()) {
        *entity = found_entity.id();
      }
    }
  }

  auto on_enum(std::string_view name, ecs_meta_op_kind_t underlying_kind, flecs::entity_t type, void* ptr)
    -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error() || !ptr) {
      return;
    }

    // Written at the enum's own width, the low bytes of the value: a wider write runs into whatever the component
    // holds next. Every platform the engine targets is little endian.
    auto width = 0_sz;
    switch (underlying_kind) {
      case EcsOpU8 :
      case EcsOpI8 : width = 1; break;
      case EcsOpU16:
      case EcsOpI16: width = 2; break;
      case EcsOpU32:
      case EcsOpI32: width = 4; break;
      case EcsOpU64:
      case EcsOpI64: width = 8; break;
      default      : return;
    }

    const auto is_signed = underlying_kind == EcsOpI8 || underlying_kind == EcsOpI16 || underlying_kind == EcsOpI32 ||
                           underlying_kind == EcsOpI64;
    auto value = 0_u64;
    if (is_signed) {
      auto result = field_result.get_int64();
      if (result.error()) {
        return;
      }
      value = static_cast<u64>(result.value_unsafe());
    } else {
      auto result = field_result.get_uint64();
      if (result.error()) {
        return;
      }
      value = result.value_unsafe();
    }

    std::memcpy(ptr, &value, width);
  }

  auto on_component(std::string_view name, flecs::id_t* component) -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error()) {
      return;
    }

    auto result = field_result.get_string();
    if (!result.error()) {
      auto comp_name = result.value_unsafe();
      auto* comp_name_cstr = stack.null_terminate_cstr(comp_name);
      auto comp_entity = world.lookup(comp_name_cstr);
      if (comp_entity.is_valid()) {
        *component = comp_entity.id();
      }
    }
  }

  auto on_struct(std::string_view name, flecs::meta::op_t* ops, i32 op_count, void* base) -> void override {
    ZoneScoped;

    if (!name.empty()) {
      auto field_result = json_value[name];
      if (field_result.error()) {
        return;
      }

      auto nested_value = field_result.get_object();
      if (nested_value.error()) {
        return;
      }

      auto nested_deserializer = JsonEntityDeserializer(world, field_result.value_unsafe());
      nested_deserializer.serialize_ops(ops + 1, op_count - 1, base);
    } else {
      serialize_ops(ops + 1, op_count - 1, base);
    }
  }

  auto on_opaque_value(
    std::string_view name, flecs::entity_t field_type, void* field_ptr, flecs::entity_t opaque_type, const void* value
  ) -> void override {
    ZoneScoped;

    auto field_result = json_value[name];
    if (field_result.error()) {
      return;
    }

    auto* opaque_info = ecs_get(world, field_type, EcsOpaque);
    if (!opaque_info) {
      return;
    }

    // loading here would ignore the scene's load order, so the field only names its asset for now
    if (flecs::entity(world, field_type).has<AssetRefTag>()) {
      auto result = field_result.get_string();
      if (result.error()) {
        return;
      }

      const auto uuid = UUID::from_string(result.value_unsafe()).value_or(UUID(nullptr));
      static_cast<AssetRef*>(field_ptr)->set_unresolved(uuid);
      if (uuid) {
        requested_assets.push_back(uuid);
        pending_asset_refs.push_back({
          .entity = entity_id,
          .component = component_id,
          .offset = static_cast<u32>(static_cast<const u8*>(field_ptr) - component_data),
          .uuid = uuid,
        });
      }

      return;
    }

    if (opaque_type == flecs::Bool) {
      auto result = field_result.get_bool();
      if (!result.error() && opaque_info->assign_bool) {
        opaque_info->assign_bool(field_ptr, result.value_unsafe());
      }
    } else if (opaque_type == flecs::Char) {
      auto result = field_result.get_string();
      if (!result.error() && !result.value_unsafe().empty() && opaque_info->assign_char) {
        opaque_info->assign_char(field_ptr, result.value_unsafe()[0]);
      }
    } else if (opaque_type == flecs::Byte || opaque_type == flecs::U8) {
      auto result = field_result.get_uint64();
      if (!result.error() && opaque_info->assign_uint) {
        opaque_info->assign_uint(field_ptr, static_cast<u64>(result.value_unsafe()));
      }
    } else if (
      opaque_type == flecs::U16 || opaque_type == flecs::U32 || opaque_type == flecs::U64 || opaque_type == flecs::Uptr
    ) {
      auto result = field_result.get_uint64();
      if (!result.error() && opaque_info->assign_uint) {
        opaque_info->assign_uint(field_ptr, result.value_unsafe());
      }
    } else if (
      opaque_type == flecs::I8 || opaque_type == flecs::I16 || opaque_type == flecs::I32 || opaque_type == flecs::I64 ||
      opaque_type == flecs::Iptr
    ) {
      auto result = field_result.get_int64();
      if (!result.error() && opaque_info->assign_int) {
        opaque_info->assign_int(field_ptr, result.value_unsafe());
      }
    } else if (opaque_type == flecs::F32 || opaque_type == flecs::F64) {
      auto result = field_result.get_double();
      if (!result.error() && opaque_info->assign_float) {
        opaque_info->assign_float(field_ptr, result.value_unsafe());
      }
    } else if (opaque_type == flecs::String) {
      auto result = field_result.get_string();
      if (!result.error() && opaque_info->assign_string) {
        auto* str_cstr = stack.null_terminate_cstr(result.value_unsafe());
        opaque_info->assign_string(field_ptr, str_cstr);

        // an empty uuid field is an unset slot, not an asset to load
        if (field_type == world.entity<UUID>() && *static_cast<UUID*>(field_ptr)) {
          requested_assets.push_back(*static_cast<UUID*>(field_ptr));
        }
      }
    }
  }
};

// Physics reports world space; TransformComponent is local to the parent. Bodies on child entities
// need the parent folded back out or the parent's transform is applied twice.
auto world_pose_to_local(flecs::entity entity, glm::vec3& position, glm::quat& rotation) -> void {
  const auto parent = entity.parent();
  if (parent == flecs::entity::null() || !parent.has<TransformComponent>()) {
    return;
  }

  const auto parent_world = Scene::get_world_transform(parent);
  const auto local = glm::inverse(parent_world) * glm::translate(glm::mat4(1.f), position) * glm::mat4_cast(rotation);

  auto scale = glm::vec3{};
  auto skew = glm::vec3{};
  auto perspective = glm::vec4{};
  glm::decompose(local, scale, rotation, position, skew, perspective);
}

// a body at rest blends between two equal poses, and mix/slerp of equal endpoints still drifts by an
// ulp as alpha changes, so it is taken as is or the transform is re-dirtied every frame
static auto blend_physics_pose(
  const glm::vec3& previous_position,
  const glm::quat& previous_rotation,
  const glm::vec3& position,
  const glm::quat& rotation,
  const f32 alpha
) -> std::pair<glm::vec3, glm::quat> {
  if (previous_position == position && previous_rotation == rotation) {
    return {position, rotation};
  }

  return {glm::mix(previous_position, position, alpha), glm::slerp(previous_rotation, rotation, alpha)};
}

// only an actual change is written, `modified` re-uploads the transform, re-dirties every child and
// invalidates the cached shadow pages of a caster
static auto write_physics_pose(flecs::entity entity, TransformComponent& tc, glm::vec3 position, glm::quat rotation)
  -> void {
  world_pose_to_local(entity, position, rotation);
  if (position == tc.position && rotation == tc.rotation) {
    return;
  }

  tc.position = position;
  tc.rotation = rotation;
  entity.modified<TransformComponent>();
}

auto Scene::safe_entity_name(this const Scene& self, std::string prefix, flecs::entity parent) -> std::string {
  ZoneScoped;

  // A name must be free BOTH at the world root (where `world.entity(name)` will
  // initially create it) AND under `parent`'s child scope (where it lands after
  // `child_of(parent)` reparents it). flecs keeps a per-scope name index, so a
  // name that's free at the root can still cause `flecs_reparent_name_index` to
  // abort when the parent already has a child by that name.
  auto name_exists = [&](const char* name) -> bool {
    if (parent.is_valid()) {
      if (parent.lookup(name) != 0) {
        return true;
      }
    }
    return self.world.lookup(name) > 0;
  };

  // Fast path: prefix itself is free.
  if (!name_exists(prefix.data())) {
    return prefix;
  }

  // Detect a Blender-style ".NNN" suffix (e.g. "leaf.001", "Cube.042"). If the
  // original name already exists, we increment the numeric portion so that
  // duplicated exports get sensible successors ("leaf.001" -> "leaf.002" ->
  // "leaf.003") instead of the uglier "leaf.001_1" / "leaf.001_2" the old
  // logic produced. Names without such a suffix fall back to "_1", "_2", ...
  auto try_parse_blender_suffix =
    [](const std::string& s, std::string& out_base, u32& out_num, usize& out_width) -> bool {
    const auto dot = s.rfind('.');
    if (dot == std::string::npos || dot == 0) {
      return false;
    }
    const auto suffix = std::string_view{s}.substr(dot + 1);
    if (suffix.empty() || suffix.size() > 9) {
      return false;
    }
    for (char c : suffix) {
      if (c < '0' || c > '9') {
        return false;
      }
    }
    out_base = s.substr(0, dot);
    out_num = static_cast<u32>(std::stoul(std::string{suffix}));
    out_width = suffix.size();
    return true;
  };

  auto new_entity_name = prefix;

  std::string base;
  u32 num = 0;
  usize width = 0;
  const bool is_blender_style = try_parse_blender_suffix(prefix, base, num, width);

  if (is_blender_style) {
    do {
      num += 1;
      new_entity_name = fmt::format("{}.{:0{}}", base, num, width);
    } while (name_exists(new_entity_name.data()));
  } else {
    u32 index = 0;
    do {
      index += 1;
      new_entity_name = fmt::format("{}_{}", prefix, index);
    } while (name_exists(new_entity_name.data()));
  }

  return new_entity_name;
}

auto ComponentDB::import_module(this ComponentDB& self, flecs::entity module) -> void {
  ZoneScoped;

  self.imported_modules.emplace_back(module);
  module.children([&](flecs::id id) { self.components.push_back(id); });
}

auto ComponentDB::is_component_known(this ComponentDB& self, flecs::id component_id) -> bool {
  ZoneScoped;

  return std::ranges::any_of(self.components, [&](const auto& id) { return id == component_id; });
}

auto ComponentDB::get_components(this ComponentDB& self) -> std::span<flecs::id> { return self.components; }

Scene::Scene(const std::string& name) { init(name); }

Scene::~Scene() {
  if (running)
    runtime_stop();

  tearing_down = true;

  {
    // the components' handles hold the particle systems' references and give them back with the world
    entity_particle_emitters_map.clear();
    particle_emitters.reset();

    // the AnimatorComponent observer skips the instance while tearing down, so the references its
    // handles hold go back with the reset
    entity_to_animation_instance_map.clear();
    animation_instances.reset();

    entity_to_cinematic_instance_map.clear();
    cinematic_instances.reset();

    auto& asset_man = App::mod<AssetManager>();
    for (const auto& spawn : pending_model_spawns) {
      if (spawn.hierarchy_spawned) {
        asset_man.unload_asset(spawn.model_uuid);
      }
    }
    pending_model_spawns.clear();
  }

  destroy_terrain_collision();
  terrain_edits_ref = UUID(nullptr);
  terrain.reset();

  for (auto& [_, script] : scripts) {
    script->on_remove(this);
  }

  scripts.clear();

  // last, the runtime is what the scripts above ran inside of
  if (script_runtime) {
    script_runtime->on_remove(this);
    script_runtime.reset();
  }

  rml_view.reset();

  // ecs_fini removes every entity still alive, and the observers that runs reach transforms, mesh_instances and the
  // rest, which are declared after the world and so would already be destroyed by the time its own destructor ran
  world.release();
}

auto Scene::init(this Scene& self, const std::string& name) -> void {
  ZoneScoped;

  self.uuid = UUID::generate_random();

  self.scene_name = name;

  self.component_db.import_module(self.world.import<CoreComponentsModule>());
  import_game_components(self.world, self.component_db);

  if (App::has_mod<Renderer>()) {
    auto& renderer = App::mod<Renderer>();
    self.renderer_instance = renderer.new_instance(self);
  }

  if (App::has_mod<RmlUI>()) {
    self.rml_view = std::make_unique<RmlView>(fmt::format("scene_{}", self.uuid.str()));
  }

  auto& physics = App::mod<Physics>();
  self.physics_system = physics.new_system();

  self.world.observer<TransformComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnAdd)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, TransformComponent&) {
      auto entity = it.entity(i);
      if (it.event() == flecs::OnSet) {
        self.set_dirty(entity);
      } else if (it.event() == flecs::OnAdd) {
        self.add_transform(entity);
        self.set_dirty(entity);
      } else if (it.event() == flecs::OnRemove) {
        self.remove_transform(entity);
      }
    });

  // a new parent changes the world matrix of the whole subtree, even under an entity with no
  // transform of its own, which `set_dirty` can't queue
  self.world.observer()
    .with(flecs::ChildOf, flecs::Wildcard)
    .event(flecs::OnAdd)
    .event(flecs::OnRemove)
    .each([&self](flecs::entity entity) {
      if (!self.tearing_down) {
        self.pending_transform_entities.push_back(entity.id());
      }
    });

  self.world.observer<AnimatorComponent>()
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, AnimatorComponent&) { self.attach_animator(it.entity(i)); });

  self.world.observer<AnimatorComponent>()
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, AnimatorComponent&) {
      // the instance maps are already destroyed when the world goes down, ~Scene released them
      if (!self.tearing_down) {
        self.detach_animator(it.entity(i));
      }
    });

  self.world.observer<CinematicPlayerComponent>()
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, CinematicPlayerComponent&) { self.attach_cinematic(it.entity(i)); });

  self.world.observer<CinematicPlayerComponent>()
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, CinematicPlayerComponent&) {
      if (!self.tearing_down) {
        self.detach_cinematic(it.entity(i));
      }
    });

  self.world.observer<SkinnedMeshComponent>()
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, SkinnedMeshComponent&) {
      self.relink_skinned_meshes(Scene::find_animator_entity(it.entity(i)));
    });

  // moving a skinned mesh in the hierarchy changes which animator poses it, or leaves it with none
  self.world.observer<SkinnedMeshComponent>()
    .with(flecs::ChildOf, flecs::Wildcard)
    .event(flecs::OnAdd)
    .each([&self](flecs::iter& it, usize i, SkinnedMeshComponent&) {
      if (self.tearing_down) {
        return;
      }

      const auto entity = it.entity(i);
      if (const auto animator = Scene::find_animator_entity(entity)) {
        self.relink_skinned_meshes(animator);
      } else {
        unlink_skinned_mesh(self, entity);
      }
    });

  self.world.observer<SkinnedMeshComponent>()
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, SkinnedMeshComponent&) {
      if (!self.tearing_down) {
        unlink_skinned_mesh(self, it.entity(i));
      }
    });

  // mesh edits attach or replace the render instance, with transform as a filter term so inherited
  // transform notifications do not repeatedly tear down and recreate the same mesh instance
  self.world.observer<MeshComponent, TransformComponent>()
    .term_at<TransformComponent>()
    .filter()
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, MeshComponent& mc, TransformComponent&) {
      auto entity = it.entity(i);

      if (mc.model_uuid)
        self.attach_mesh(entity, mc.model_uuid.uuid(), mc.mesh_index, mc.material_uuid.uuid(), mc.cast_shadows);

      if (auto id = self.get_entity_transform_id(entity)) {
        if (auto* transform = self.get_entity_transform(*id)) {
          mc.world_aabb = mc.baked_aabb.get_transformed(transform->world);
        }
      }
    });

  // the layer bits are copied into the mesh instance, so a layer edit reattaches the mesh
  self.world.observer<LayerComponent, MeshComponent>()
    .term_at<MeshComponent>()
    .filter()
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, LayerComponent&, MeshComponent& mc) {
      if (mc.model_uuid) {
        self.attach_mesh(it.entity(i), mc.model_uuid.uuid(), mc.mesh_index, mc.material_uuid.uuid(), mc.cast_shadows);
      }
    });

  self.world.observer<TransformComponent, MeshComponent>()
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, TransformComponent&, MeshComponent& mc) {
      if (!mc.model_uuid) {
        return;
      }

      const auto entity = it.entity(i);
      if (!self.detach_mesh(entity) || !mc.cast_shadows || self.tearing_down) {
        return;
      }

      if (const auto animator = find_animator_entity(entity)) {
        queue_removed_pose_bounds(self, animator);
      }

      const GPU::Transforms* transform = nullptr;
      if (auto transform_id = self.get_entity_transform_id(entity)) {
        transform = self.get_entity_transform(*transform_id);
      }

      if (transform) {
        queue_removed_mesh_bounds(self, mc.baked_aabb, *transform);
      } else {
        queue_removed_mesh_bounds(self, mc.world_aabb);
      }
    });

  // `resolve_transforms` refreshes the rect when the transform moves, so only sprite edits land here
  self.world.observer<TransformComponent, SpriteComponent>()
    .term_at<TransformComponent>()
    .filter()
    .event(flecs::OnSet)
    .event(flecs::OnAdd)
    .each([&self](flecs::iter& it, usize i, TransformComponent&, SpriteComponent& sprite) {
      auto entity = it.entity(i);
      if (auto id = self.get_entity_transform_id(entity)) {
        if (auto* transform = self.get_entity_transform(*id)) {
          sprite.rect = AABB(glm::vec3(-0.5, -0.5, -0.5), glm::vec3(0.5, 0.5, 0.5));
          sprite.rect = sprite.rect.get_transformed(transform->world);
        }
      }
    });

  self.world.observer<TerrainComponent>()
    .event(flecs::OnAdd)
    .event(flecs::OnSet)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, TerrainComponent& c) {
      const auto entity = it.entity(i);

      if (it.event() == flecs::OnRemove) {
        // ~Scene already did this, and the members it touches are gone by the time the world's own
        // teardown gets here.
        if (self.tearing_down) {
          return;
        }

        if (self.terrain_entity == entity) {
          self.destroy_terrain_collision();
          self.terrain.reset();
          self.terrain_entity = {};
          self.terrain_dirty = false;
          self.terrain_edits_ref = UUID(nullptr);
        }
        return;
      }

      if (it.event() == flecs::OnAdd && self.deserializing_entity) {
        return;
      }

      if (self.terrain_entity && self.terrain_entity != entity) {
        OX_LOG_WARN("Scene already has a terrain; ignoring the one on entity '{}'.", entity.name().c_str());
        return;
      }

      self.terrain_entity = entity;
      self.terrain_dirty = true;
      self.terrain_edits_ref = c.terrain_edits.uuid();
    });

  self.world.observer<SpriteComponent>()
    .event(flecs::OnAdd)
    .event(flecs::OnSet)
    .each([&self](flecs::iter& it, usize i, SpriteComponent& c) {
      // Deserialization adds the component first and writes its fields (including the material
      // UUID) right after, so creating a material on OnAdd would orphan it. Wait for the OnSet
      // that follows instead; it only gets here if the entity really came without a material.
      if (it.event() == flecs::OnAdd && self.deserializing_entity) {
        return;
      }

      if (c.material) {
        return;
      }

      c.material = AssetHandle<Material>::acquire(App::mod<AssetManager>().create_asset(AssetType::Material, {}));
    });

  self.world.observer<AudioListenerComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnAdd)
    .each([](flecs::iter& it, usize i, AudioListenerComponent& c) {
      auto& audio_engine = App::mod<AudioEngine>();
      audio_engine.set_listener_cone(c.listener_index, c.cone_inner_angle, c.cone_outer_angle, c.cone_outer_gain);
    });

  self.world.observer<AudioSourceComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnAdd)
    .each([](flecs::iter& it, usize i, AudioSourceComponent& c) {
      auto audio_asset = c.audio_source.get();
      if (!audio_asset || !audio_asset->get_source())
        return;

      apply_audio_source(audio_asset->get_source(), c, it.entity(i));
    });

  self.world.observer<SpriteAnimationComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnAdd)
    .each([](flecs::iter& it, usize i, SpriteAnimationComponent& c) { c.reset(); });

  self.world.observer<RigidBodyComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, RigidBodyComponent& rb) {
      ZoneScopedN("Rigidbody observer");

      if (!self.is_running())
        return;

      if (it.event() == flecs::OnSet) {
        self.create_rigidbody(it.entity(i), rb);
      } else if (it.event() == flecs::OnRemove) {
        auto& body_interface = self.physics_system->GetBodyInterface();
        if (rb.runtime_body) {
          auto body_id = static_cast<JPH::Body*>(rb.runtime_body)->GetID();
          body_interface.RemoveBody(body_id);
          body_interface.DestroyBody(body_id);
          rb.runtime_body = nullptr;
        }
      }
    });

  self.world.observer<CharacterControllerComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, CharacterControllerComponent& ch) {
      ZoneScopedN("CharacterController observer");

      if (!self.is_running())
        return;

      if (it.event() == flecs::OnSet) {
        self.create_character_controller(it.entity(i), ch);
      } else if (it.event() == flecs::OnRemove) {
        if (ch.character) {
          auto* character = reinterpret_cast<JPH::Character*>(ch.character);
          character->RemoveFromPhysicsSystem();
          character->Release();
          ch.character = nullptr;
        }
      }
    });

  self.world.observer<VehicleComponent>()
    .event(flecs::OnSet)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, VehicleComponent& vehicle) {
      ZoneScopedN("Vehicle observer");

      if (!self.is_running())
        return;

      if (it.event() == flecs::OnSet) {
        self.create_vehicle(it.entity(i), vehicle);
      } else if (it.event() == flecs::OnRemove) {
        self.destroy_vehicle(vehicle);
      }
    });

  self.world.observer<ParticleSystemComponent>()
    .event(flecs::OnAdd)
    .event(flecs::OnSet)
    .event(flecs::OnRemove)
    .each([&self](flecs::iter& it, usize i, ParticleSystemComponent& c) {
      ZoneScopedN("Particle system observer");

      const auto entity = it.entity(i);

      if (it.event() == flecs::OnRemove) {
        if (self.tearing_down) {
          return;
        }

        const auto emitter_it = self.entity_particle_emitters_map.find(entity);
        if (emitter_it == self.entity_particle_emitters_map.end()) {
          return;
        }

        self.particle_emitters.destroy_slot(emitter_it->second);
        self.entity_particle_emitters_map.erase(emitter_it);
        return;
      }

      auto [emitter_it, inserted] = self.entity_particle_emitters_map.try_emplace(entity, ParticleEmitterID::Invalid);
      if (inserted) {
        emitter_it->second = self.particle_emitters.create_slot(ParticleEmitterState{});
      }

      auto* state = self.particle_emitters.slot(emitter_it->second);
      if (!state) {
        return;
      }

      // the component's handle holds the reference, the emitter only names the asset. The id is taken on
      // every set, the scene loader resolves the handle after the emitter first sees it
      state->asset_id = static_cast<ParticleSystemID>(c.particle_system.payload_id());
      if (state->asset != c.particle_system.uuid()) {
        state->asset = c.particle_system.uuid();
        state->pool_valid = false;
        state->time = 0.0f;
        state->spawn_accumulator = 0.0f;
        state->program_state = {};
      }

      if (it.event() == flecs::OnAdd) {
        state->playing = c.play_on_awake;
      }
    });

  // Systems run order:
  // -- PreUpdate  -> Main Systems
  // -- OnUpdate   -> Physics Systems
  // -- PostUpdate -> Renderer Systems

  // --- Main Systems ---

  self.world.system<const TransformComponent, AudioListenerComponent>("audio_listener_update")
    .kind(flecs::PreUpdate)
    .each([&self](const flecs::entity& e, const TransformComponent&, AudioListenerComponent& ac) {
      if (ac.active) {
        auto& audio_engine = App::mod<AudioEngine>();
        const auto world = self.get_world_transform(e);
        // local +z in world space, the listener faces down -z like the camera
        const auto back = glm::normalize(glm::vec3(world[2]));
        audio_engine.set_listener_position(ac.listener_index, glm::vec3(world[3]));
        audio_engine.set_listener_direction(ac.listener_index, -back);
        audio_engine.set_listener_cone(ac.listener_index, ac.cone_inner_angle, ac.cone_outer_angle, ac.cone_outer_gain);
      }
    });

  self.world.system<const TransformComponent, AudioSourceComponent>("audio_source_update")
    .kind(flecs::PreUpdate)
    .each([](const flecs::entity& e, const TransformComponent&, const AudioSourceComponent& ac) {
      auto audio = ac.audio_source.get();
      if (audio && audio->get_source()) {
        apply_audio_source(audio->get_source(), ac, e);
      }
    });

  // --- Physics Systems ---

  const auto physics_tick_source = self.world.timer().interval(self.physics_interval);

  // Declared before physics_step so the controller sees this tick's input. Systems in a phase run in
  // declaration order.
  self.world.system<VehicleComponent>("vehicle_input")
    .kind(flecs::OnUpdate)
    .tick_source(physics_tick_source)
    .each([&self](flecs::entity entity, VehicleComponent& vehicle) {
      if (!vehicle.runtime_constraint)
        return;

      auto* constraint = static_cast<JPH::VehicleConstraint*>(vehicle.runtime_constraint);
      auto* controller = static_cast<JPH::WheeledVehicleController*>(constraint->GetController());
      controller
        ->SetDriverInput(vehicle.input_forward, vehicle.input_right, vehicle.input_brake, vehicle.input_hand_brake);

      if (auto* grip = reinterpret_cast<std::vector<f32>*>(constraint->GetUserData())) {
        entity.children([grip](flecs::entity child) {
          const auto* wheel = child.try_get<VehicleWheelComponent>();
          if (wheel && wheel->runtime_wheel_index < grip->size()) {
            (*grip)[wheel->runtime_wheel_index] = glm::max(0.0f, wheel->grip);
          }
        });
      }

      // jolt puts the body to sleep on its own and a sleeping chassis ignores driver input, braking
      // alone leaves it asleep so parked cars on the handbrake stay cheap
      const auto* body = constraint->GetVehicleBody();
      if ((vehicle.input_forward != 0.0f || vehicle.input_right != 0.0f) && !body->IsActive()) {
        self.physics_system->GetBodyInterface().ActivateBody(body->GetID());
      }
    });

  self.world.system("physics_step")
    .kind(flecs::OnUpdate)
    .tick_source(physics_tick_source)
    .run([&self](flecs::iter& it) {
      OX_CHECK_NULL(self.physics_system);
      auto& p = App::mod<Physics>();

      // an interval tick source fires at most once per frame, so below the tick rate one tick has to
      // cover several intervals or the simulation falls behind the clock
      const auto owed_steps = std::round(it.delta_system_time() / self.physics_interval);
      const auto steps = std::clamp(static_cast<i32>(owed_steps), 1, 4);

      // a step at a time rather than one Update with several collision steps, so scripts see every fixed step
      p.debug_renderer->begin_step(self.debug_renderer, physics_debug_draw_enabled(self));
      for (i32 step = 0; step < steps; step++) {
        self.for_each_script([&self](SceneScript& script) {
          script.on_scene_fixed_update(&self, self.physics_interval);
        });

        self.physics_system->Update(self.physics_interval, 1, p.get_temp_allocator(), p.get_job_system());

        self.dispatch_contacts();
        self.dispatch_body_activations();
      }

      p.debug_renderer->end_step();
    });

  // Drives the wheel child entities from the constraint so wheel meshes spin and steer.
  self.world.system<TransformComponent, const VehicleWheelComponent>("vehicle_wheel_update")
    .kind(flecs::OnUpdate)
    .tick_source(physics_tick_source)
    .each([](const flecs::entity& e, TransformComponent& tc, const VehicleWheelComponent& wheel) {
      auto parent = e.parent();
      if (!parent || !parent.has<VehicleComponent>())
        return;

      const auto& vehicle = parent.get<VehicleComponent>();
      if (!vehicle.runtime_constraint)
        return;

      auto* constraint = static_cast<JPH::VehicleConstraint*>(vehicle.runtime_constraint);
      if (wheel.runtime_wheel_index >= constraint->GetWheels().size())
        return;

      // Jolt reports the wheel in world space, but the child transform is relative to the chassis.
      const auto wheel_world = constraint->GetWheelWorldTransform(
        wheel.runtime_wheel_index,
        JPH::Vec3::sAxisX(),
        JPH::Vec3::sAxisY()
      );
      const auto chassis_world = constraint->GetVehicleBody()->GetWorldTransform();
      const auto local = chassis_world.InversedRotationTranslation() * wheel_world;

      const auto position = local.GetTranslation();
      const auto rotation = local.GetQuaternion().Normalized();
      tc.position = {position.GetX(), position.GetY(), position.GetZ()};
      tc.rotation = glm::quat::wxyz(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());

      e.modified<TransformComponent>();
    });

  self.world.system<TransformComponent, RigidBodyComponent>("rigidbody_update")
    .kind(flecs::OnUpdate)
    .tick_source(physics_tick_source)
    .each([&self](const flecs::entity& e, TransformComponent& tc, RigidBodyComponent& rb) {
      if (!rb.runtime_body)
        return;

      const auto* body = static_cast<const JPH::Body*>(rb.runtime_body);
      const auto& body_interface = self.physics_system->GetBodyInterface();

      // a sleeping body holds its last pose, so the interpolation settles on it instead of blending
      // between the last two active ticks forever
      if (!body_interface.IsActive(body->GetID())) {
        rb.previous_translation = rb.translation;
        rb.previous_rotation = rb.rotation;
        return;
      }

      const JPH::Vec3 position = body->GetPosition();
      const JPH::Quat rotation = body->GetRotation();

      rb.previous_translation = rb.translation;
      rb.previous_rotation = rb.rotation;
      rb.translation = {position.GetX(), position.GetY(), position.GetZ()};
      rb.rotation = glm::quat::wxyz(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());
    });

  const auto physics_alpha = [physics_tick_source] {
    const auto* timer = physics_tick_source.try_get<flecs::Timer>();
    return (timer && timer->timeout > 0.f) ? std::clamp(static_cast<f32>(timer->time / timer->timeout), 0.0f, 1.0f)
                                           : 1.0f;
  };

  self.world.system<TransformComponent, const RigidBodyComponent>("physics_interpolate")
    .kind(flecs::OnUpdate)
    .each([physics_alpha](const flecs::entity& e, TransformComponent& tc, const RigidBodyComponent& rb) {
      if (!rb.runtime_body)
        return;

      const auto [position, rotation] = blend_physics_pose(
        rb.previous_translation,
        rb.previous_rotation,
        rb.translation,
        rb.rotation,
        physics_alpha()
      );
      write_physics_pose(e, tc, position, rotation);
    });

  self.world.system<TransformComponent, CharacterControllerComponent>("character_controller_update")
    .kind(flecs::OnUpdate)
    .tick_source(physics_tick_source)
    .each([](const flecs::entity& e, TransformComponent& tc, CharacterControllerComponent& ch) {
      auto* character = reinterpret_cast<JPH::Character*>(ch.character);
      OX_CHECK_NULL(character);

      character->PostSimulation(ch.collision_tolerance);
      const JPH::Vec3 position = character->GetPosition();
      const JPH::Quat rotation = character->GetRotation();

      ch.previous_translation = ch.translation;
      ch.previous_rotation = ch.rotation;
      ch.translation = {position.GetX(), position.GetY(), position.GetZ()};
      ch.rotation = glm::quat::wxyz(rotation.GetW(), rotation.GetX(), rotation.GetY(), rotation.GetZ());

      if (ch.interpolation) {
        return;
      }

      write_physics_pose(e, tc, ch.translation, ch.rotation);
    });

  // declared after character_controller_update so a tick frame blends from the freshly recorded pair
  self.world.system<TransformComponent, const CharacterControllerComponent>("character_interpolate")
    .kind(flecs::OnUpdate)
    .each([physics_alpha](const flecs::entity& e, TransformComponent& tc, const CharacterControllerComponent& ch) {
      if (!ch.interpolation || !ch.character) {
        return;
      }

      const auto [position, rotation] = blend_physics_pose(
        ch.previous_translation,
        ch.previous_rotation,
        ch.translation,
        ch.rotation,
        physics_alpha()
      );
      write_physics_pose(e, tc, position, rotation);
    });

  // -- Renderer Systems ---

  self.world.system<const TransformComponent, CameraComponent>("camera_update")
    .kind(flecs::PostUpdate)
    .each([&self](const TransformComponent& tc, CameraComponent& cc) {
      auto ri = self.get_renderer_instance();
      if (ri)
        Camera::update(cc, tc, ri->viewport_size);
    });

  // the cvar is checked once per frame rather than per entity, and an iterator left unfinished has to
  // be finalized or its tables stay locked
  const auto draw_bounding_boxes = [&self](flecs::iter& it) {
    if (!self.renderer_cvar.cvar_draw_bounding_boxes.get()) {
      it.fini();
      return;
    }

    while (it.next()) {
      it.each();
    }
  };

  self.world.system<const SpriteComponent>("sprite_aabb")
    .kind(flecs::PostUpdate)
    .run(draw_bounding_boxes, [&self](const SpriteComponent& sprite) {
      self.debug_renderer.draw_aabb(sprite.rect, glm::vec4(1.0f, 1.0f, 1.0f, 1.0f));
    });

  self.world.system<const MeshComponent>("mesh_aabb")
    .kind(flecs::PostUpdate)
    .run(draw_bounding_boxes, [&self](const MeshComponent& mc) {
      self.debug_renderer.draw_aabb(mc.world_aabb, glm::vec4(0.0f, 1.0f, 0.0f, 1.0f));
    });

  self.world.system<SpriteComponent, SpriteAnimationComponent>("sprite_animation_update")
    .kind(flecs::PostUpdate)
    .each([](flecs::iter& it, size_t, SpriteComponent& sprite, SpriteAnimationComponent& sprite_animation) {
      auto& asset_manager = App::mod<AssetManager>();
      auto material = sprite.material.get();

      if (
        sprite_animation.num_frames < 1 || sprite_animation.fps < 1 || sprite_animation.columns < 1 || !material ||
        !material->albedo_texture
      )
        return;

      const auto dt = glm::clamp(static_cast<float>(it.delta_time()), 0.0f, 0.25f);
      const auto time = sprite_animation.current_time + dt;

      sprite_animation.current_time = time;

      const float duration = static_cast<float>(sprite_animation.num_frames) / sprite_animation.fps;
      u32 frame = math::flooru32(sprite_animation.num_frames * (time / duration));

      if (time > duration) {
        if (sprite_animation.inverted) {
          // Remove/add a frame depending on the direction
          const float frame_length = 1.0f / sprite_animation.fps;
          sprite_animation.current_time -= duration - frame_length;
        } else {
          sprite_animation.current_time -= duration;
        }
      }

      if (sprite_animation.loop)
        frame %= sprite_animation.num_frames;
      else
        frame = glm::min(frame, sprite_animation.num_frames - 1);

      frame = sprite_animation.inverted ? sprite_animation.num_frames - 1 - frame : frame;

      const u32 frame_x = frame % sprite_animation.columns;
      const u32 frame_y = frame / sprite_animation.columns;

      const auto albedo_texture = asset_manager.get_texture(material->albedo_texture);
      if (!albedo_texture) {
        return;
      }

      // the frame lives on the sprite, the material is shared and never edited from here
      const auto texture_size = glm::vec2(albedo_texture->image.extent.width, albedo_texture->image.extent.height);
      const auto frame_uv_size = sprite_animation.frame_size / texture_size;
      sprite_animation.frame_uv_size = frame_uv_size;
      sprite_animation.frame_uv_offset = frame_uv_size * glm::vec2(frame_x, frame_y);
    });

  // after every engine system, so systems the runtime registers run after the engine's within a phase
  if (scene_script_host) {
    self.script_runtime = scene_script_host->create_runtime(self);
    if (self.script_runtime) {
      self.script_runtime->on_add(&self);
    }
  }
}

auto Scene::physics_init(this Scene& self) -> void {
  ZoneScoped;

  // Remove old bodies and reset callbacks
  self.physics_deinit();

  self.body_activation_listener_3d = std::make_unique<Physics3DBodyActivationListener>(&self);
  self.contact_listener_3d = std::make_unique<Physics3DContactListener>(&self);
  self.physics_system->SetBodyActivationListener(self.body_activation_listener_3d.get());
  self.physics_system->SetContactListener(self.contact_listener_3d.get());

  // Rigidbodies
  self.world.query_builder<RigidBodyComponent>().build().each([&self](flecs::entity e, RigidBodyComponent& rb) {
    if (rb.runtime_body == nullptr) {
      self.create_rigidbody(e, rb);
    }
  });

  // Characters
  self.world.query_builder<CharacterControllerComponent>().build().each(
    [&self](flecs::entity e, CharacterControllerComponent& ch) {
      if (ch.character == nullptr) {
        self.create_character_controller(e, ch);
      }
    }
  );

  self.create_terrain_collision();

  // Vehicles last: the constraint attaches to the chassis body the rigidbody pass just created.
  self.world.query_builder<VehicleComponent>().build().each([&self](flecs::entity e, VehicleComponent& vehicle) {
    if (vehicle.runtime_constraint == nullptr) {
      self.create_vehicle(e, vehicle);
    }
  });

  self.physics_system->OptimizeBroadPhase();
}

auto Scene::physics_deinit(this Scene& self) -> void {
  ZoneScoped;

  self.destroy_terrain_collision();

  // Vehicles first: the constraint references the chassis body that the rigidbody pass destroys.
  self.world.query_builder<VehicleComponent>().build().each([&self](const flecs::entity& e, VehicleComponent& vehicle) {
    self.destroy_vehicle(vehicle);
  });

  self.world.query_builder<RigidBodyComponent>().build().each([&self](const flecs::entity& e, RigidBodyComponent& rb) {
    if (rb.runtime_body) {
      JPH::BodyInterface& body_interface = self.physics_system->GetBodyInterface();
      const auto* body = static_cast<const JPH::Body*>(rb.runtime_body);
      body_interface.RemoveBody(body->GetID());
      body_interface.DestroyBody(body->GetID());
      rb.runtime_body = nullptr;
    }
  });
  self.world.query_builder<CharacterControllerComponent>().build().each(
    [](const flecs::entity& e, CharacterControllerComponent& ch) {
      if (ch.character) {
        // Character is refcounted and owns its body. RemoveBody alone leaves the body registered
        // with the character and leaks the object, so go through its own teardown and release.
        auto* character = reinterpret_cast<JPH::Character*>(ch.character);
        character->RemoveFromPhysicsSystem();
        character->Release();
        ch.character = nullptr;
      }
    }
  );

  // jolt keeps the raw pointers, and removing the bodies above queued deactivations nothing should see
  self.physics_system->SetBodyActivationListener(nullptr);
  self.physics_system->SetContactListener(nullptr);
  self.body_activation_listener_3d.reset();
  self.contact_listener_3d.reset();

  {
    auto lock = std::unique_lock(self.body_activations_mutex);
    self.pending_body_activations.clear();
  }

  auto lock = std::unique_lock(self.contacts_mutex);
  self.pending_contacts.clear();
}

auto Scene::runtime_start(this Scene& self) -> void {
  ZoneScoped;

  self.running = true;

  self.run_deferred_functions();

  // Baked up front rather than on the first update: `physics_init` builds the terrain collider out
  // of the heightmap, and a scene that just came out of deserialization has not baked one yet.
  if (self.terrain_dirty) {
    self.terrain_dirty = false;
    self.bake_terrain();
  }

  self.physics_init();

  self.world.query_builder<CinematicPlayerComponent>().build().each(
    [&self](flecs::entity e, CinematicPlayerComponent& player) {
      if (player.play_on_awake) {
        self.play_cinematic(e);
      }
    }
  );

  if (App::has_mod<AudioEngine>()) {
    auto& audio_engine = App::mod<AudioEngine>();
    self.world.query_builder<const AudioSourceComponent>().build().each(
      [&](flecs::entity e, const AudioSourceComponent& ac) {
        if (!ac.play_on_awake) {
          return;
        }

        auto audio = ac.audio_source.get();
        if (!audio || !audio->get_source()) {
          return;
        }

        // settings first so a spatialized sound doesn't start at the origin
        apply_audio_source(audio->get_source(), ac, e);
        audio_engine.play_source(audio->get_source());
      }
    );
  }

  self.for_each_script([&self](SceneScript& script) { script.on_scene_start(&self); });
}

auto Scene::runtime_stop(this Scene& self) -> void {
  ZoneScoped;

  self.running = false;

  self.world.query_builder<CinematicPlayerComponent>().build().each(
    [&self](flecs::entity e, CinematicPlayerComponent&) { self.stop_cinematic(e); }
  );

  self.physics_deinit();

  // the play scene shares each asset's sound with the edit scene, so it would keep playing after stop
  if (App::has_mod<AudioEngine>()) {
    auto& audio_engine = App::mod<AudioEngine>();
    self.world.query_builder<const AudioSourceComponent>().build().each([&](const AudioSourceComponent& ac) {
      auto audio = ac.audio_source.get();
      if (audio && audio->get_source()) {
        audio_engine.stop_source(audio->get_source());
      }
    });
  }

  self.for_each_script([&self](SceneScript& script) { script.on_scene_stop(&self); });

  if (auto* rml_context = self.get_rml_context()) {
    auto doc_count = rml_context->GetNumDocuments();
    for (i32 i = 0; i < doc_count; i++) {
      auto doc = rml_context->GetDocument(i);
      if (doc) {
        doc->Hide();
      }
    }
  }
}

auto Scene::runtime_update(this Scene& self, const Timestep& delta_time) -> void {
  ZoneScoped;

  self.run_deferred_functions();
  self.update_pending_model_spawns();

  auto pre_update_phase_enabled = !self.world.entity(flecs::PreUpdate).has(flecs::Disabled);
  auto on_update_phase_enabled = !self.world.entity(flecs::OnUpdate).has(flecs::Disabled);
  const auto gameplay_enabled = pre_update_phase_enabled && on_update_phase_enabled;
  self.last_step_delta = gameplay_enabled ? static_cast<f32>(delta_time.get_seconds()) : 0.0f;
  if (gameplay_enabled) {
    self.for_each_script([&self, &delta_time](SceneScript& script) {
      script.on_scene_update(&self, static_cast<f32>(delta_time.get_seconds()));
    });
  }

  // before progress(), not after: camera_update runs in flecs::PostUpdate and has to see the pose a
  // camera track just wrote, otherwise the camera trails the path by a frame
  self.update_cinematics(static_cast<f32>(delta_time.get_seconds()));
  self.world.progress(static_cast<f32>(delta_time.get_seconds()));

  // outside the flecs phases on purpose: the editor disables gameplay phases while still
  // rendering, and a skinned mesh whose pose was never evaluated collapses to the origin, while
  // clips only play when the scene runs, which `update_animations` decides for itself
  self.update_animations(delta_time.get_seconds());

  // before the terrain bake below, which reads its entity's world matrix
  self.resolve_transforms();

  if (physics_debug_draw_enabled(self)) {
    App::mod<Physics>().debug_renderer->draw(*self.physics_system, self.debug_renderer);
  } else {
    // otherwise the last step's contacts would keep showing
    self.debug_renderer.clear_retained();
  }

  if (self.terrain_dirty) {
    self.terrain_dirty = false;
    self.bake_terrain();
  }

  // Only while running: outside play mode there is no body to keep in sync, and the readback the
  // rebuild needs is expensive enough that sculpting should not pay for it.
  if (self.running && self.terrain != nullptr && self.terrain->collision_dirty) {
    self.create_terrain_collision();
  }

  std::ranges::sort(self.dirty_transforms);
  self.dirty_transforms.erase(std::ranges::unique(self.dirty_transforms).begin(), self.dirty_transforms.end());
  std::ranges::sort(self.dirty_mesh_instances);
  self.dirty_mesh_instances.erase(
    std::ranges::unique(self.dirty_mesh_instances).begin(),
    self.dirty_mesh_instances.end()
  );

  if (self.rml_view) {
    self.rml_view->update(self.rml_surface_size);
  }
}

auto Scene::prepare_render(this Scene& self) -> void {
  ZoneScoped;

  // anything edited since the update, like the editor's inspector and gizmo, is still only queued
  self.resolve_transforms();

  if (self.renderer_instance) {
    // dies with this scope, and the renderer copies what it keeps out of `update_info`
    memory::ScopedStack stack;
    auto& asset_man = App::mod<AssetManager>();
    auto& gpu_meshes = self.gpu_meshes;
    auto& mesh_sources = self.gpu_mesh_sources;
    auto& gpu_mesh_instances = self.gpu_mesh_instances;
    auto& gpu_index_by_slot = self.gpu_mesh_instance_index_by_slot;

    // removals first, so an add that reuses a removed instance's slot finds it free
    if (!self.meshes_dirty) {
      for (const auto slot_index : self.removed_mesh_instance_slots) {
        if (!remove_gpu_mesh_instance(self, slot_index)) {
          self.meshes_dirty = true;
          break;
        }
      }

      // past half, a rebuild is cheaper than carrying a visibility mask that is mostly holes
      if (self.unused_meshlet_instance_count * 2 > self.max_meshlet_instance_count) {
        self.meshes_dirty = true;
      }

      auto lookup = MeshInstanceLookup();
      for (const auto instance_id : self.added_mesh_instances) {
        if (self.meshes_dirty) {
          break;
        }

        const auto* mesh_instance = self.mesh_instances.slotc(instance_id);
        if (mesh_instance == nullptr) {
          continue;
        }

        const auto slot_index = static_cast<u32>(SlotMap_decode_id(instance_id).index);
        if (slot_index < gpu_index_by_slot.size() && gpu_index_by_slot[slot_index] != ~0_u32) {
          continue;
        }

        const auto gpu_index = mesh_instance->animator_entity == 0
                                 ? append_gpu_mesh_instance(self, lookup, slot_index, *mesh_instance)
                                 : nullopt;
        if (!gpu_index.has_value()) {
          self.meshes_dirty = true;
          break;
        }

        self.changed_mesh_instance_indices.push_back(*gpu_index);
      }

      self.gpu_mesh_instance_count = static_cast<u32>(gpu_mesh_instances.size());
    }

    self.removed_mesh_instance_slots.clear();
    self.added_mesh_instances.clear();
    const auto meshes_were_dirty = self.meshes_dirty;

    if (self.meshes_dirty) {
      gpu_meshes.clear();
      mesh_sources.clear();
      gpu_mesh_instances.clear();
      self.gpu_mesh_index_by_source.clear();
      self.gpu_mesh_instance_slot_by_index.clear();
      self.changed_mesh_instance_indices.clear();
      self.skinned_mesh_instances.clear();
      self.skinned_vertex_total = 0;
      self.max_meshlet_instance_count = 0;
      self.unused_meshlet_instance_count = 0;
      gpu_index_by_slot.assign(self.mesh_instances.capacity(), ~0_u32);

      auto lookup = MeshInstanceLookup();
      self.mesh_instances.for_each_active([&](usize index, const MeshInstance& mesh_instance) {
        const auto gpu_index = append_gpu_mesh_instance(self, lookup, static_cast<u32>(index), mesh_instance);
        if (!gpu_index.has_value()) {
          return;
        }

        const auto animator = self.world.entity(mesh_instance.animator_entity);
        const auto animation_it = mesh_instance.animator_entity != 0
                                    ? self.entity_to_animation_instance_map.find(animator)
                                    : self.entity_to_animation_instance_map.end();

        auto& gpu_mesh_instance = gpu_mesh_instances[*gpu_index];
        const auto& mesh = gpu_meshes[gpu_mesh_instance.mesh_index];
        if (animation_it != self.entity_to_animation_instance_map.end() && mesh.skin_joint_indices != 0) {
          gpu_mesh_instance.skinned_instance_index = static_cast<u32>(self.skinned_mesh_instances.size());
          self.skinned_mesh_instances.emplace_back(
            SkinnedMeshInstance{
              .gpu_instance_index = *gpu_index,
              .vertex_count = mesh.vertex_count,
              .vertex_offset = self.skinned_vertex_total,
              .mesh_instance_slot = static_cast<u32>(index),
              .model_id = mesh_sources[gpu_mesh_instance.mesh_index].model_id,
              .mesh_node_index = static_cast<u32>(mesh_instance.mesh_node_index),
              .animation_instance_id = animation_it->second,
            }
          );
          self.skinned_vertex_total += mesh.vertex_count;
        }
      });

      self.gpu_mesh_instance_count = static_cast<u32>(gpu_mesh_instances.size());
    }

    // every dirty instance, plus at most one entry per skinned instance below
    auto dirty_mesh_instance_gpu_indices = stack.alloc<u32>(
      self.dirty_mesh_instances.size() + self.skinned_mesh_instances.size()
    );
    auto dirty_mesh_instance_count = 0_sz;
    for (const auto mesh_instance_id : self.dirty_mesh_instances) {
      const auto slot_index = SlotMap_decode_id(mesh_instance_id).index;
      if (slot_index < gpu_index_by_slot.size() && gpu_index_by_slot[slot_index] != ~0_u32) {
        dirty_mesh_instance_gpu_indices[dirty_mesh_instance_count++] = gpu_index_by_slot[slot_index];
      }
    }

    // refresh the culling bounds of every skinned instance and force the shadow cache to notice
    // them, because a character animating in place never moves its entity transform so nothing
    // else would invalidate its cached pages
    {
      auto cached_model_id = ModelID::Invalid;
      auto cached_model = AssetView<Model>();
      for (auto& skinned : self.skinned_mesh_instances) {
        const auto was_moving = skinned.previous_bone_offset != ~0_u32;
        skinned.previous_bone_offset = ~0_u32;
        skinned.pose_advanced = false;
        skinned.needs_skinning = false;

        const auto* animation_instance = self.animation_instances.slot(skinned.animation_instance_id);
        if (animation_instance == nullptr || skinned.gpu_instance_index >= gpu_mesh_instances.size()) {
          continue;
        }

        // cached shadows are cleared by these bounds, so they have to reach around the last pose as well
        auto& gpu_mesh_instance = gpu_mesh_instances[skinned.gpu_instance_index];
        gpu_mesh_instance.skinned_bounds = merge_bounds(
          animation_instance->drawn_bounds.value_or(gpu_meshes[gpu_mesh_instance.mesh_index].bounds),
          animation_instance->bounds
        );
        skinned.bone_offset = animation_instance->bone_offset;
        skinned.bone_count = animation_instance->bone_count;
        skinned.pose_advanced = animation_instance->advanced;
        if (skinned.pose_advanced && animation_instance->drawn_bone_count == skinned.bone_count) {
          skinned.previous_bone_offset = animation_instance->drawn_bone_offset;
        }

        // the model may have finished loading long after `meshes_dirty` last fired, so the range the
        // per-instance acceleration structure is built from is re-read rather than captured once
        if (skinned.model_id != cached_model_id) {
          cached_model.reset();
          cached_model = asset_man.get_model(skinned.model_id);
          cached_model_id = skinned.model_id;
        }

        const auto is_mesh_ready = cached_model && cached_model->is_mesh_ready(skinned.mesh_node_index);
        skinned.index_address = 0;
        skinned.index_count = 0;
        if (is_mesh_ready && skinned.mesh_node_index < cached_model->lod0_index_ranges.size()) {
          const auto& range = cached_model->lod0_index_ranges[skinned.mesh_node_index];
          skinned.index_address = range.device_address;
          skinned.index_count = range.count;
        }

        // a still pose keeps its skinned vertices, except that the first frame its mesh is ready
        // skins once more, because every earlier run may have read vertices still uploading, and so does
        // the first frame it stands still, because its previous positions are still those of a moving one
        skinned.needs_skinning = skinned.pose_advanced || was_moving || !skinned.is_skinned_from_ready_mesh;
        skinned.is_skinned_from_ready_mesh = is_mesh_ready;

        if (animation_instance->advanced) {
          if (gpu_mesh_instances[skinned.gpu_instance_index].flags & GPU::MeshInstanceFlag::CastShadows) {
            dirty_mesh_instance_gpu_indices[dirty_mesh_instance_count++] = skinned.gpu_instance_index;
          }
        }
      }

      // cleared here and not in update_animations, so a pose that changed on a tick nothing rendered
      // still reaches the GPU. One animator can drive several meshes, hence after the whole loop
      for (const auto& skinned : self.skinned_mesh_instances) {
        if (auto* animation_instance = self.animation_instances.slot(skinned.animation_instance_id)) {
          if (animation_instance->advanced) {
            animation_instance->advanced = false;
            animation_instance->drawn_bounds = animation_instance->bounds;
          }
        }
      }
    }

    // what is new wasn't anywhere before, and would seem to come from the middle of the world
    for (const auto transform_id : self.dirty_transforms) {
      if (auto* gpu_transform = self.transforms.slot(transform_id)) {
        if (gpu_transform->previous_world == glm::mat4{}) {
          gpu_transform->previous_world = gpu_transform->world;
        }
      }
    }

    // Upload this frame's dirty transforms plus last frame's: the `previous_world` fix-up below
    // runs after the upload, so a transform's corrected previous matrix only reaches the GPU on the
    // following frame. Duplicates are collapsed inside the uploader.
    auto transform_upload_ids = stack.alloc<GPU::TransformID>(
      self.dirty_transforms.size() + self.previously_dirty_transforms.size()
    );
    std::ranges::copy(
      self.previously_dirty_transforms,
      std::ranges::copy(self.dirty_transforms, transform_upload_ids.begin()).out
    );

    auto update_info = RendererInstanceUpdateInfo{
      .mesh_instance_count = self.gpu_mesh_instance_count,
      .max_meshlet_instance_count = self.max_meshlet_instance_count,
      .meshes_dirty = meshes_were_dirty,
      .dirty_transform_ids = transform_upload_ids,
      .gpu_transforms = self.transforms.slots_unsafe(),
      .gpu_meshes = gpu_meshes,
      .gpu_mesh_instances = gpu_mesh_instances,
      .dirty_mesh_instance_indices = dirty_mesh_instance_gpu_indices.first(dirty_mesh_instance_count),
      .changed_mesh_instance_indices = self.changed_mesh_instance_indices,
      .is_gpu_meshes_changed = self.is_gpu_meshes_changed,
      .skinned_mesh_instances = self.skinned_mesh_instances,
      .skinning_transforms = self.skinning_transforms,
      .previous_skinning_transforms = self.drawn_skinning_transforms,
      .skinned_vertex_total = self.skinned_vertex_total,
      .removed_mesh_bounds = self.removed_mesh_bounds,
    };
    self.renderer_instance->update(update_info, self.renderer_cvar);

    for (const auto transform_id : self.dirty_transforms) {
      if (auto* gpu_transform = self.transforms.slot(transform_id)) {
        gpu_transform->previous_world = gpu_transform->world;
      }
    }

    self.previously_dirty_transforms = self.dirty_transforms;

    // all of them at once, so what the instances remember always is about the same copy
    if (std::ranges::any_of(self.skinned_mesh_instances, &SkinnedMeshInstance::pose_advanced)) {
      self.drawn_skinning_transforms = self.skinning_transforms;
      self.animation_instances.for_each_active([](usize, AnimationInstance& instance) -> void {
        instance.drawn_bone_offset = instance.bone_offset;
        instance.drawn_bone_count = instance.bone_count;
      });
    }
  }
}

auto define_component(
  flecs::world& world, ComponentDB* component_db, std::string_view name, std::span<const ComponentField> fields
) -> flecs::entity {
  ZoneScoped;

  memory::ScopedStack stack;
  auto component = world.component(stack.null_terminate_cstr(name));
  if (component.has<flecs::Struct>()) {
    fields = {};
  }

  for (const auto& field : fields) {
    const auto* field_name = stack.null_terminate_cstr(field.name);
    switch (field.type) {
      case ComponentFieldType::F32   : component.member<f32>(field_name); break;
      case ComponentFieldType::F64   : component.member<f64>(field_name); break;
      case ComponentFieldType::I8    : component.member<i8>(field_name); break;
      case ComponentFieldType::I16   : component.member<i16>(field_name); break;
      case ComponentFieldType::I32   : component.member<i32>(field_name); break;
      case ComponentFieldType::I64   : component.member<i64>(field_name); break;
      case ComponentFieldType::U8    : component.member<u8>(field_name); break;
      case ComponentFieldType::U16   : component.member<u16>(field_name); break;
      case ComponentFieldType::U32   : component.member<u32>(field_name); break;
      case ComponentFieldType::U64   : component.member<u64>(field_name); break;
      case ComponentFieldType::Bool  : component.member<bool>(field_name); break;
      case ComponentFieldType::String: component.member<std::string>(field_name); break;
      case ComponentFieldType::Vec2  : component.member<glm::vec2>(field_name); break;
      case ComponentFieldType::Vec3  : component.member<glm::vec3>(field_name); break;
      case ComponentFieldType::Vec4  : component.member<glm::vec4>(field_name); break;
      case ComponentFieldType::Quat  : component.member<glm::quat>(field_name); break;
    }
  }

  if (component_db && !component_db->is_component_known(component)) {
    component_db->components.emplace_back(component);
  }

  return component;
}

auto Scene::define_component(this Scene& self, std::string_view name, std::span<const ComponentField> fields)
  -> flecs::entity {
  return ox::define_component(self.world, &self.component_db, name, fields);
}

auto Scene::undefine_component(this Scene& self, flecs::entity component) -> void {
  ZoneScoped;

  std::erase(self.component_db.components, flecs::id(component));
  component.destruct();
}

auto Scene::get_scripts(this const Scene& self)
  -> const ankerl::unordered_dense::map<ScriptKey, std::unique_ptr<SceneScript>>& {
  ZoneScoped;

  return self.scripts;
}

auto Scene::add_script_type(this Scene& self, std::string_view type_name) -> std::expected<void, std::string> {
  ZoneScoped;

  auto key = ScriptKey{.type_name = std::string(type_name)};
  if (self.scripts.contains(key)) {
    return {};
  }

  if (!scene_script_host) {
    return std::unexpected(fmt::format("Can't add script {}, no scripting module is loaded", type_name));
  }

  auto script = scene_script_host->create_script(self, type_name);
  if (!script) {
    return std::unexpected(std::move(script.error()));
  }

  self.add_script(std::move(key), std::move(*script));

  return {};
}

auto Scene::set_script_host(SceneScriptHost* host) -> void { scene_script_host = host; }

auto Scene::add_component_module(std::string name, void (*bind)(ComponentRegistry& registry)) -> void {
  ZoneScoped;

  game_component_modules.push_back({.name = std::move(name), .bind = bind});
}

auto Scene::add_script(this Scene& self, ScriptKey key, std::unique_ptr<SceneScript> script) -> SceneScript* {
  ZoneScoped;

  auto [it, is_inserted] = self.scripts.try_emplace(std::move(key), std::move(script));
  if (!is_inserted) {
    return nullptr;
  }

  // on_add can add or remove scripts, which would move the entry out from under the iterator
  auto* added = it->second.get();
  added->on_add(&self);

  return added;
}

auto Scene::remove_script(this Scene& self, const ScriptKey& key) -> void {
  ZoneScoped;

  const auto it = self.scripts.find(key);
  if (it == self.scripts.end()) {
    return;
  }

  // taken out before on_remove runs, which may add or remove other scripts
  auto script = std::move(it->second);
  self.scripts.erase(it);

  script->on_remove(&self);

  OX_LOG_TRACE("Removed script {} from the scene", script->display_name());

  script.reset();
}

auto Scene::get_physics_system(this const Scene& self) -> JPH::PhysicsSystem* {
  ZoneScoped;

  return self.physics_system.get();
}

auto Scene::raycast(
  this const Scene& self,
  const glm::vec3 origin,
  const glm::vec3 direction,
  const f32 max_distance,
  const u32 layer_mask,
  const flecs::entity_t ignore_entity
) -> option<RayHit> {
  ZoneScoped;

  const auto length = glm::length(direction);
  if (!self.physics_system || !(length > 1.0e-6f)) {
    return nullopt;
  }

  const auto distance = std::isfinite(max_distance) && max_distance > 0.0f ? ox::min(max_distance, MAX_RAY_DISTANCE)
                                                                           : MAX_RAY_DISTANCE;
  const auto ray = JPH::RRayCast(math::to_jolt(origin), math::to_jolt(direction / length * distance));
  const auto layer_filter = LayerMaskFilter(layer_mask);
  const auto body_filter = IgnoreBodyFilter(rigid_body_id(self.world, ignore_entity));
  auto result = JPH::RayCastResult();
  if (!self.physics_system->GetNarrowPhaseQuery().CastRay(ray, result, {}, layer_filter, body_filter)) {
    return nullopt;
  }

  const auto point = ray.GetPointOnRay(result.mFraction);
  const auto lock = JPH::BodyLockRead(self.physics_system->GetBodyLockInterface(), result.mBodyID);
  if (!lock.Succeeded()) {
    return nullopt;
  }

  const auto& body = lock.GetBody();
  return RayHit{
    .entity = body.GetUserData(),
    .point = math::from_jolt(JPH::Vec3(point)),
    .normal = math::from_jolt(body.GetWorldSpaceSurfaceNormal(result.mSubShapeID2, point)),
    .distance = result.mFraction * distance,
  };
}

auto Scene::defer_function(this Scene& self, const std::function<void(Scene* scene)>& func) -> void {
  ZoneScoped;

  self.deferred_functions_.emplace_back(func);
}

auto Scene::run_deferred_functions(this Scene& self) -> void {
  ZoneScoped;

  // swapped out first, a deferred function that defers another would otherwise grow the vector under the loop. What
  // it defers runs on the next call
  auto functions = decltype(self.deferred_functions_){};
  std::swap(functions, self.deferred_functions_);
  for (auto& func : functions) {
    func(&self);
  }
}

auto Scene::disable_phases(const std::vector<flecs::entity_t>& phases) -> void {
  ZoneScoped;
  for (auto& phase : phases) {
    if (!world.entity(phase).has(flecs::Disabled))
      world.entity(phase).disable();
  }
}

auto Scene::enable_all_phases() -> void {
  ZoneScoped;
  world.entity(flecs::PreUpdate).enable();
  world.entity(flecs::OnUpdate).enable();
  world.entity(flecs::PostUpdate).enable();
}

auto Scene::create_entity(const std::string& name, bool safe_naming) const -> flecs::entity {
  ZoneScoped;

  flecs::entity e = {};
  if (name.empty()) {
    e = safe_naming ? world.entity(safe_entity_name("entity").c_str()) : world.entity();
  } else {
    e = safe_naming ? world.entity(safe_entity_name(name).c_str()) : world.entity(name.c_str());
  }

  return e.add<TransformComponent>().add<LayerComponent>();
}

auto Scene::spawn_model_hierarchy(this Scene& self, const Model& model, PendingModelSpawn& spawn) -> flecs::entity {
  ZoneScoped;

  const auto& root_node = model.mesh_groups.front();
  const auto& root_name = root_node.name.empty() ? spawn.fallback_root_name : root_node.name;
  // named against the parent's scope too, or a second instance under the same parent aborts in child_of
  auto root_entity = root_name.empty() ? self.create_entity("", false)
                                       : self.create_entity(self.safe_entity_name(root_name, spawn.parent), false);
  if (spawn.parent) {
    root_entity.child_of(spawn.parent);
    root_entity.modified<TransformComponent>();
  }

  struct ProcessingNode {
    flecs::entity parent = {};
    usize mesh_group_index = 0;
  };

  // Used for the root group too: a model built in code has its mesh on the root and no children,
  // so walking only child_indices would drop it.
  auto emit_group_contents = [&](flecs::entity target, const Model::MeshGroup& mesh_group, usize mesh_group_index) {
    for (const auto mesh_index : mesh_group.mesh_indices) {
      spawn.mesh_entities.push_back({
        .mesh_index = mesh_index,
        .mesh_group_index = mesh_group_index,
        .parent = target,
      });
    }

    for (const auto light_index : mesh_group.light_indices) {
      auto& node_light = model.lights[light_index];

      auto lc = LightComponent{
        .type = static_cast<LightComponent::LightType>(node_light.type),
        .color = node_light.color,
        .intensity = node_light.intensity,
      };

      // glTF leaves range out for an infinite light, the renderer reads 0 as unbounded
      lc.radius = node_light.range.value_or(0.0f);
      if (node_light.inner_cone_angle.has_value()) {
        lc.inner_cone_angle = *node_light.inner_cone_angle;
      }
      if (node_light.outer_cone_angle.has_value()) {
        lc.outer_cone_angle = *node_light.outer_cone_angle;
      }

      target.set<LightComponent>(lc);
    }
  };

  if (model.skeleton_uuid) {
    const auto clip_uuid = model.animations.empty() ? UUID(nullptr) : model.animations.front();
    // from_loaded, not acquire: the clip was published by the model load this is spawning from, and
    // loading would re-enter load_model while the caller still holds a read guard on the model
    root_entity.set<AnimatorComponent>({.clip_uuid = AssetHandle<AnimationClip>::from_loaded(clip_uuid)});
  }

  emit_group_contents(root_entity, root_node, 0);

  auto processing_nodes = std::stack<ProcessingNode>();
  for (const auto child_index : root_node.child_indices) {
    processing_nodes.push({root_entity, child_index});
  }

  while (!processing_nodes.empty()) {
    const auto [parent_entity, mesh_group_index] = processing_nodes.top();
    const auto& mesh_group = model.mesh_groups[mesh_group_index];
    processing_nodes.pop();

    // Must be unique under `parent_entity` as well as at the root before the entity exists:
    // `create_entity` only deduplicates against the root, and `child_of` then aborts inside
    // `flecs_reparent_name_index` on a name already registered under the parent.
    const auto safe_node_name = self.safe_entity_name(std::string{mesh_group.name}, parent_entity);
    auto node_entity = self.create_entity(safe_node_name, false);
    node_entity.set<TransformComponent>({
      .position = mesh_group.translation,
      .rotation = mesh_group.rotation,
      .scale = mesh_group.scale,
    });
    node_entity.child_of(parent_entity);
    node_entity.modified<TransformComponent>();

    emit_group_contents(node_entity, mesh_group, mesh_group_index);

    for (const auto child_node_indices : mesh_group.child_indices) {
      processing_nodes.push({node_entity, child_node_indices});
    }
  }

  return root_entity;
}

auto Scene::resolve_mesh_spawn(this Scene& self, const Model& model, const PendingModelSpawn::MeshEntity& mesh_entity)
  -> MeshSpawnInfo {
  ZoneScoped;
  memory::ScopedStack stack;

  const auto& mesh_group = model.mesh_groups[mesh_entity.mesh_group_index];
  const auto mesh_index = mesh_entity.mesh_index;

  auto mesh_entity_name = !mesh_group.name.empty() ? stack.format("{} Mesh {}", mesh_group.name, mesh_index) : "";
  auto material_index = model.material_indices[mesh_index];
  const auto& gpu_mesh = model.gpu_meshes[mesh_index];

  return MeshSpawnInfo{
    .mesh_index = mesh_index,
    .parent = mesh_entity.parent,
    .name = std::string{mesh_entity_name},
    .material_uuid = material_index.has_value() ? model.materials[material_index.value()] : UUID(nullptr),
    .skeleton_uuid = gpu_mesh.skin_joint_indices != 0 ? model.skeleton_uuid : UUID(nullptr),
  };
}

auto Scene::spawn_model_mesh_entity(this Scene& self, const UUID& model_uuid, const MeshSpawnInfo& info) -> void {
  ZoneScoped;

  // every mesh entity holds its own references. The material is the model's own, but the component
  // names it and the inspector swaps it, so it holds one too. from_loaded, because both were loaded by
  // the model this spawns from
  auto entity = self.create_entity(self.safe_entity_name(info.name, info.parent), false);
  entity.set<TransformComponent>({});
  // before MeshComponent: attach_mesh reads it to decide which transform the instance follows
  if (info.skeleton_uuid) {
    entity.set<SkinnedMeshComponent>({.skeleton_uuid = AssetHandle<Skeleton>::from_loaded(info.skeleton_uuid)});
  }
  entity.child_of(info.parent);
  entity.set<MeshComponent>({
    .model_uuid = AssetHandle<Model>::from_loaded(model_uuid),
    .mesh_index = static_cast<u32>(info.mesh_index),
    .material_uuid = AssetHandle<Material>::from_loaded(info.material_uuid),
  });
  entity.modified<TransformComponent>();
}

auto Scene::create_model_entity(this Scene& self, const UUID& asset_uuid, flecs::entity parent) -> flecs::entity {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();

  // sanity check
  if (!asset_man.get_asset(asset_uuid)) {
    OX_LOG_ERROR("Cannot import an invalid model '{}' into the scene!", asset_uuid.str());
    return {};
  }

  // acquire model
  if (!asset_man.load_asset(asset_uuid)) {
    return {};
  }

  auto root_entity = flecs::entity();
  auto mesh_spawns = std::vector<MeshSpawnInfo>();
  auto spawn = PendingModelSpawn{.model_uuid = asset_uuid, .parent = parent};
  if (auto asset = asset_man.get_asset(asset_uuid)) {
    spawn.fallback_root_name = asset->path.stem().string();
  }

  {
    auto model = asset_man.get_model(asset_uuid);
    if (model) {
      root_entity = self.spawn_model_hierarchy(*model.value, spawn);
      for (const auto& mesh_entity : spawn.mesh_entities) {
        if (!model->is_mesh_ready(mesh_entity.mesh_index)) {
          continue;
        }
        mesh_spawns.emplace_back(self.resolve_mesh_spawn(*model.value, mesh_entity));
      }
    }
  }

  for (const auto& mesh_spawn : mesh_spawns) {
    self.spawn_model_mesh_entity(asset_uuid, mesh_spawn);
  }

  // the mesh entities hold their own refs now, so the one load_asset took goes back
  asset_man.unload_asset(asset_uuid);

  return root_entity;
}

auto Scene::create_model_entity_async(this Scene& self, const UUID& asset_uuid) -> void {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();
  auto fallback_root_name = std::string();
  if (auto asset = asset_man.get_asset(asset_uuid)) {
    fallback_root_name = asset->path.stem().string();
  } else {
    OX_LOG_ERROR("Cannot import an invalid model '{}' into the scene!", asset_uuid.str());
    return;
  }

  if (!asset_man.load_asset_async(asset_uuid)) {
    return;
  }

  self.pending_model_spawns.push_back(
    PendingModelSpawn{.model_uuid = asset_uuid, .fallback_root_name = std::move(fallback_root_name)}
  );
}

auto Scene::create_particle_system_entity(this Scene& self, const UUID& asset_uuid) -> flecs::entity {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();

  auto name = std::string("particle_system");
  {
    auto asset = asset_man.get_asset(asset_uuid);
    if (!asset || asset->type != AssetType::ParticleSystem) {
      OX_LOG_ERROR("Cannot create a particle system entity from invalid asset '{}'!", asset_uuid.str());
      return {};
    }

    if (!asset->path.stem().empty()) {
      name = asset->path.stem().string();
    }
  }

  auto particle_system = AssetHandle<ParticleSystem>::acquire(asset_uuid);
  if (!particle_system.is_loaded()) {
    return {};
  }

  auto entity = self.create_entity(name, true);
  entity.set<ParticleSystemComponent>(ParticleSystemComponent{
    .particle_system = std::move(particle_system),
  });

  return entity;
}

auto Scene::update_pending_model_spawns(this Scene& self) -> void {
  ZoneScoped;

  if (self.pending_model_spawns.empty()) {
    return;
  }

  auto& asset_man = App::mod<AssetManager>();

  for (auto it = self.pending_model_spawns.begin(); it != self.pending_model_spawns.end();) {
    auto& spawn = *it;
    auto mesh_spawns = std::vector<MeshSpawnInfo>();
    auto fully_loaded = false;
    auto hierarchy_just_spawned = false;

    {
      auto model = asset_man.get_model(spawn.model_uuid);
      if (!model) {
        if (asset_man.is_loading(spawn.model_uuid)) {
          ++it;
        } else {
          if (spawn.hierarchy_spawned) {
            asset_man.unload_asset(spawn.model_uuid);
          }
          it = self.pending_model_spawns.erase(it);
        }

        continue;
      }

      // Must be read before the ready flags below, never after.
      fully_loaded = model->is_fully_loaded();

      if (!spawn.hierarchy_spawned) {
        std::ignore = self.spawn_model_hierarchy(*model.value, spawn);
        spawn.hierarchy_spawned = true;
        hierarchy_just_spawned = true;
      }

      for (auto mesh_it = spawn.mesh_entities.begin(); mesh_it != spawn.mesh_entities.end();) {
        if (!model->is_mesh_ready(mesh_it->mesh_index)) {
          ++mesh_it;
          continue;
        }

        mesh_spawns.emplace_back(self.resolve_mesh_spawn(*model.value, *mesh_it));
        mesh_it = spawn.mesh_entities.erase(mesh_it);
      }
    }

    // held while the spawn is pending, so the model can't unload between two mesh batches
    if (hierarchy_just_spawned) {
      asset_man.acquire_ref(asset_man.get_asset(spawn.model_uuid));
    }

    for (const auto& mesh_spawn : mesh_spawns) {
      self.spawn_model_mesh_entity(spawn.model_uuid, mesh_spawn);
    }

    // Anything still listed once the model is done failed to build.
    if (fully_loaded) {
      asset_man.unload_asset(spawn.model_uuid);
      it = self.pending_model_spawns.erase(it);
    } else {
      ++it;
    }
  }
}

auto Scene::get_world_position(const flecs::entity entity) -> glm::vec3 {
  const auto& tc = entity.get<TransformComponent>();
  const auto parent = entity.parent();
  if (parent != flecs::entity::null()) {
    const glm::vec3 parent_position = get_world_position(parent);
    const auto& parent_tc = parent.get<TransformComponent>();
    const glm::quat parent_rotation = parent_tc.rotation;
    const glm::vec3 rotated_scaled_pos = parent_rotation * (parent_tc.scale * tc.position);
    return parent_position + rotated_scaled_pos;
  }
  return tc.position;
}

auto Scene::get_world_transform(const flecs::entity entity) -> glm::mat4 {
  const auto& tc = entity.get<TransformComponent>();
  const auto parent = entity.parent();
  const glm::mat4 parent_transform = parent != flecs::entity::null() ? get_world_transform(parent) : glm::mat4(1.0f);
  return parent_transform * glm::translate(glm::mat4(1.0f), tc.position) * glm::mat4_cast(tc.rotation) *
         glm::scale(glm::mat4(1.0f), tc.scale);
}

auto Scene::get_local_transform(flecs::entity entity) -> glm::mat4 {
  const auto& tc = entity.get<TransformComponent>();
  return glm::translate(glm::mat4(1.0f), tc.position) * glm::mat4_cast(tc.rotation) *
         glm::scale(glm::mat4(1.0f), tc.scale);
}

auto Scene::set_dirty(this Scene& self, flecs::entity entity) -> void {
  OX_ASSERT(entity.has<TransformComponent>());
  self.pending_transform_entities.push_back(entity.id());
}

auto Scene::resolve_transforms(this Scene& self) -> void {
  ZoneScoped;

  auto& pending = self.pending_transform_entities;
  if (pending.empty()) {
    return;
  }

  std::ranges::sort(pending);
  pending.erase(std::ranges::unique(pending).begin(), pending.end());

  // top-down, so every matrix is one multiply off its parent's instead of a walk to the root. An
  // entity without a transform passes its parent's matrix through, as if it had an identity one
  auto resolve_subtree = [&self](this auto& resolve, flecs::entity entity, const glm::mat4& parent_world) -> void {
    auto entity_world = parent_world;
    if (const auto it = self.entity_transforms_map.find(entity); it != self.entity_transforms_map.end()) {
      entity_world = parent_world * Scene::get_local_transform(entity);
      if (auto* gpu_transform = self.transforms.slot(it->second)) {
        gpu_transform->world = entity_world;
        self.dirty_transforms.push_back(it->second);
      }

      // a non-caster is in no shadow page, moving it has nothing to invalidate
      if (
        const auto mesh_it = self.entity_to_mesh_instance_map.find(entity);
        mesh_it != self.entity_to_mesh_instance_map.end()
      ) {
        if (
          const auto* mesh_instance = self.mesh_instances.slot(mesh_it->second);
          mesh_instance && mesh_instance->cast_shadows
        ) {
          self.dirty_mesh_instances.push_back(mesh_it->second);
        }
      }

      if (auto* mc = entity.try_get_mut<MeshComponent>()) {
        mc->world_aabb = mc->baked_aabb.get_transformed(entity_world);
      }

      if (auto* sprite = entity.try_get_mut<SpriteComponent>()) {
        sprite->rect = AABB(glm::vec3(-0.5f), glm::vec3(0.5f)).get_transformed(entity_world);
      }
    }

    entity.children([&resolve, &entity_world](flecs::entity child) { resolve(child, entity_world); });
  };

  for (const auto id : pending) {
    const auto entity = flecs::entity(self.world, id);
    if (!entity.is_alive()) {
      continue;
    }

    // a pending ancestor's subtree already covers this one, otherwise the nearest ancestor with a
    // transform is up to date, since a change to it would have queued it
    auto is_covered = false;
    auto is_parent_found = false;
    auto parent_world = glm::mat4(1.0f);
    for (auto ancestor = entity.parent(); ancestor; ancestor = ancestor.parent()) {
      if (std::ranges::binary_search(pending, ancestor.id())) {
        is_covered = true;
        break;
      }

      if (is_parent_found) {
        continue;
      }

      if (const auto it = self.entity_transforms_map.find(ancestor); it != self.entity_transforms_map.end()) {
        if (const auto* gpu_transform = self.transforms.slotc(it->second)) {
          parent_world = gpu_transform->world;
          is_parent_found = true;
        }
      }
    }

    if (!is_covered) {
      resolve_subtree(entity, parent_world);
    }
  }

  pending.clear();
}

auto Scene::get_resolved_world_transform(this const Scene& self, flecs::entity entity) -> glm::mat4 {
  if (const auto it = self.entity_transforms_map.find(entity); it != self.entity_transforms_map.end()) {
    if (const auto* gpu_transform = self.transforms.slotc(it->second)) {
      return gpu_transform->world;
    }
  }

  return Scene::get_world_transform(entity);
}

auto Scene::get_entity_transform_id(flecs::entity entity) const -> option<GPU::TransformID> {
  auto it = entity_transforms_map.find(entity);
  if (it == entity_transforms_map.end())
    return nullopt;
  return it->second;
}

auto Scene::get_mesh_transform_id(this const Scene& self, flecs::entity entity) -> option<GPU::TransformID> {
  const auto it = self.entity_to_mesh_instance_map.find(entity);
  if (it == self.entity_to_mesh_instance_map.end()) {
    return self.get_entity_transform_id(entity);
  }

  const auto* mesh_instance = self.mesh_instances.slotc(it->second);
  if (mesh_instance == nullptr || mesh_instance->transform_id == GPU::TransformID::Invalid) {
    return self.get_entity_transform_id(entity);
  }

  return mesh_instance->transform_id;
}

auto Scene::get_entity_transform(GPU::TransformID transform_id) const -> const GPU::Transforms* {
  return transforms.slotc(transform_id);
}

auto Scene::add_transform(this Scene& self, flecs::entity entity) -> GPU::TransformID {
  ZoneScoped;

  if (auto it = self.entity_transforms_map.find(entity); it != self.entity_transforms_map.end()) {
    return it->second;
  }

  auto id = self.transforms.create_slot();
  self.entity_transforms_map.emplace(entity, id);
  self.transform_index_entities_map.emplace(SlotMap_decode_id(id).index, entity);

  return id;
}

auto Scene::remove_transform(this Scene& self, flecs::entity entity) -> void {
  ZoneScoped;

  auto it = self.entity_transforms_map.find(entity);
  if (it == self.entity_transforms_map.end()) {
    return;
  }

  self.transform_index_entities_map.erase(SlotMap_decode_id(it->second).index);
  self.transforms.destroy_slot(it->second);
  self.entity_transforms_map.erase(it);
}

auto Scene::bake_terrain(this Scene& self) -> void {
  ZoneScoped;

  if (!self.terrain_entity || !self.terrain_entity.has<TerrainComponent>()) {
    self.terrain.reset();
    self.terrain_entity = {};
    return;
  }

  const auto& c = self.terrain_entity.get<TerrainComponent>();

  auto origin = glm::vec3(0.0f);
  if (auto id = self.get_entity_transform_id(self.terrain_entity)) {
    if (const auto* transform = self.get_entity_transform(*id)) {
      origin = glm::vec3(transform->world[3]);
    }
  }

  // Updated in place rather than rebuilt: `Terrain::create` carries the brush edit maps across a
  // re-bake, so tweaking a noise parameter reshapes the procedural base without erasing sculpting.
  if (self.terrain == nullptr) {
    self.terrain = std::make_unique<Terrain>();
  }

  auto* terrain = self.terrain.get();
  terrain->world_origin = origin;
  terrain->world_size = c.world_size;
  terrain->height_range = c.height_range;
  terrain->resolution = {c.resolution, c.resolution};
  terrain->patch_count = {c.patch_count, c.patch_count};
  terrain->target_edge_pixels = c.target_edge_pixels;
  terrain->max_tessellation = c.max_tessellation;
  terrain->layer_tiling = c.layer_tiling;
  terrain->triplanar_begin = c.triplanar_begin;
  terrain->collision_enabled = c.collision_enabled;
  terrain->collision_resolution = c.collision_resolution;
  terrain->collision_friction = c.collision_friction;
  terrain->collision_restitution = c.collision_restitution;

  const auto world_min = terrain->world_min();
  terrain->track_points.clear();
  for (const auto& waypoint : self.terrain_track) {
    terrain->track_points.push_back({
      .position = waypoint.position - world_min,
      .half_width = waypoint.width * 0.5f,
      .shoulder = waypoint.shoulder,
    });
  }
  terrain->track_smoothing = self.terrain_track_smoothing;

  const auto height_scale = terrain->height_scale();
  terrain->stamps.clear();
  for (const auto& stamp : self.terrain_stamps) {
    terrain->stamps.push_back({
      .start = stamp.start - world_min,
      .end = stamp.end - world_min,
      .radius = stamp.radius,
      .height = height_scale > 0.0f ? stamp.height / height_scale : 0.0f,
    });
  }

  const auto material_index = [](const AssetHandle<Material>& material) -> u32 {
    if (!material.is_loaded()) {
      return GPU::TERRAIN_INVALID_LAYER_MATERIAL;
    }

    return SlotMap_decode_id(static_cast<MaterialID>(material.payload_id())).index;
  };
  terrain->layer_material_indices = {
    material_index(c.layer_grass),
    material_index(c.layer_rock),
    material_index(c.layer_drainage),
    material_index(c.layer_snow),
  };

  terrain->generate_settings = GPU::TerrainGenerate{
    .erosion =
      {.scale = c.erosion_scale,
       .strength = c.erosion_strength,
       .gully_weight = c.gully_weight,
       .detail = c.detail,
       // `rounding.w` must track the lacunarity so rounding keeps a constant world-space size.
       .rounding = {c.ridge_rounding, c.crease_rounding, 0.1f, 2.0f},
       .octaves = c.erosion_octaves,
       .seed = c.seed},
    .domain_size = c.domain_size,
    .height_frequency = c.height_frequency,
    .height_amplitude = c.height_amplitude,
    .height_lacunarity = c.height_lacunarity,
    .height_gain = c.height_gain,
    .height_octaves = c.height_octaves,
  };

  terrain->derive_settings = GPU::TerrainDerive{
    .slope_rock_begin = c.slope_rock_begin,
    .slope_rock_end = c.slope_rock_end,
    .altitude_snow_begin = c.altitude_snow_begin,
    .altitude_snow_end = c.altitude_snow_end,
  };

  if (const auto result = terrain->create(); !result.has_value()) {
    OX_LOG_ERROR("Failed to create terrain: {}", result.error());
    self.destroy_terrain_collision();
    self.terrain.reset();
    return;
  }

  // `create` only leaves the maps uninitialized when it had to allocate new ones, which is exactly
  // when the strokes have to come back off the asset.
  self.terrain_edits_ref = c.terrain_edits.uuid();
  if (terrain->edits_uninitialized && self.terrain_edits_ref) {
    if (auto edits = App::mod<AssetManager>().get_terrain_edits(self.terrain_edits_ref)) {
      terrain->upload_edits(*edits.value);
    }
  }

  terrain->bake(App::get_rendercontext());
  terrain->collision_dirty = true;
}

auto Scene::find_animator_entity(flecs::entity entity) -> flecs::entity {
  ZoneScoped;

  for (auto current = entity; current; current = current.parent()) {
    if (current.has<AnimatorComponent>()) {
      return current;
    }
  }

  return {};
}

auto Scene::end_animation_fade(this Scene& self, AnimationInstance& instance) -> void {
  instance.fade_from_clip = {};
  instance.fade_duration = 0.0f;
  instance.fade_elapsed = 0.0f;
}

auto Scene::attach_animator(this Scene& self, flecs::entity entity) -> bool {
  ZoneScoped;

  const auto* animator = entity.try_get<AnimatorComponent>();
  if (animator == nullptr) {
    return false;
  }

  auto clip_skeleton_uuid = UUID(nullptr);
  if (const auto clip = animator->clip_uuid.get()) {
    clip_skeleton_uuid = clip->skeleton_uuid;
  }

  // the skin is what the joint indices were built against, so it decides the skeleton, and a clip
  // authored for another one is left unplayed rather than driving bones the mesh does not have
  const auto skin_skeleton_uuid = find_skin_skeleton(entity);
  if (skin_skeleton_uuid && clip_skeleton_uuid && skin_skeleton_uuid != clip_skeleton_uuid) {
    OX_LOG_WARN(
      "Animator '{}' plays clip {} whose skeleton does not match its skinned meshes; the clip is ignored.",
      entity.name().c_str(),
      animator->clip_uuid.uuid().str()
    );
  }
  const auto skeleton_uuid = skin_skeleton_uuid ? skin_skeleton_uuid : clip_skeleton_uuid;

  auto instance_it = self.entity_to_animation_instance_map.find(entity);
  if (instance_it == self.entity_to_animation_instance_map.end()) {
    const auto instance_id = self.animation_instances.create_slot(
      AnimationInstance{.skeleton = AssetHandle<Skeleton>::from_loaded(skeleton_uuid), .clip = animator->clip_uuid}
    );
    self.entity_to_animation_instance_map.emplace(entity, instance_id);
    self.relink_skinned_meshes(entity);

    return true;
  }

  auto* instance = self.animation_instances.slot(instance_it->second);
  if (instance == nullptr) {
    return false;
  }

  if (instance->clip.uuid() != animator->clip_uuid.uuid()) {
    // a second swap mid-fade supersedes the first, so that clip's reference goes back now
    self.end_animation_fade(*instance);

    // assigning a different clip is what starts a crossfade, and the outgoing clip keeps its own
    // clock so it carries on playing underneath. The instance's own handle is what keeps it loaded,
    // since by the time this runs the setter has already let go of the component's
    if (instance->clip.is_loaded() && animator->blend_time > 0.0f) {
      instance->fade_from_clip = std::move(instance->clip);
      instance->fade_from_time = instance->current_time;
      instance->fade_duration = animator->blend_time;
      instance->fade_elapsed = 0.0f;
    }

    instance->clip = animator->clip_uuid;
    instance->current_time = 0.0f;
    instance->pose_dirty = true;
  } else if (!instance->clip.is_loaded() && animator->clip_uuid.is_loaded()) {
    // the scene loader hands the component its reference after the instance already copied it empty
    instance->clip = animator->clip_uuid;
    instance->pose_dirty = true;
  }

  if (skeleton_uuid && (instance->skeleton.uuid() != skeleton_uuid || !instance->skeleton.is_loaded())) {
    instance->skeleton = AssetHandle<Skeleton>::from_loaded(skeleton_uuid);
    instance->pose_dirty = true;
    self.relink_skinned_meshes(entity);
  }

  return true;
}

auto Scene::detach_animator(this Scene& self, flecs::entity entity) -> bool {
  ZoneScoped;

  const auto instance_it = self.entity_to_animation_instance_map.find(entity);
  if (instance_it == self.entity_to_animation_instance_map.end()) {
    return false;
  }

  queue_removed_pose_bounds(self, entity);

  // a destroyed slot keeps its element until the slot is reused, handles and all, so they go back now
  if (auto* instance = self.animation_instances.slot(instance_it->second)) {
    *instance = AnimationInstance{};
  }

  self.animation_instances.destroy_slot(instance_it->second);
  self.entity_to_animation_instance_map.erase(instance_it);

  const auto entity_id = entity.id();
  for (const auto& [mesh_entity, mesh_instance_id] : self.entity_to_mesh_instance_map) {
    if (
      const auto* mesh_instance = self.mesh_instances.slotc(mesh_instance_id);
      mesh_instance != nullptr && mesh_instance->animator_entity == entity_id
    ) {
      unlink_skinned_mesh(self, mesh_entity);
    }
  }
  self.meshes_dirty = true;

  return true;
}

auto Scene::relink_skinned_meshes(this Scene& self, flecs::entity animator) -> void {
  ZoneScoped;

  if (!animator) {
    return;
  }

  self.relink_skinned_meshes_under(animator, animator);
}

auto Scene::relink_skinned_meshes_under(this Scene& self, flecs::entity animator, flecs::entity node) -> void {
  ZoneScoped;

  node.children([&](flecs::entity child) {
    // a nested animator owns its own subtree, the same way find_animator_entity stops at the
    // nearest ancestor
    if (child.has<AnimatorComponent>()) {
      return;
    }

    if (child.has<SkinnedMeshComponent>() && child.has<MeshComponent>()) {
      if (const auto it = self.entity_to_mesh_instance_map.find(child); it != self.entity_to_mesh_instance_map.end()) {
        if (auto* mesh_instance = self.mesh_instances.slot(it->second)) {
          mesh_instance->animator_entity = animator.id();
          self.meshes_dirty = true;

          // glTF ignores a skinned mesh node's own transform, so the instance follows the animator
          if (
            const auto transform_it = self.entity_transforms_map.find(animator);
            transform_it != self.entity_transforms_map.end()
          ) {
            mesh_instance->transform_id = transform_it->second;
          }

          if (const auto model = App::mod<AssetManager>().get_model(mesh_instance->model_uuid)) {
            if (
              const auto instance_it = self.entity_to_animation_instance_map.find(animator);
              instance_it != self.entity_to_animation_instance_map.end()
            ) {
              if (auto* instance = self.animation_instances.slot(instance_it->second)) {
                instance->influence_radius = glm::max(instance->influence_radius, model->max_bone_influence_radius);

                // the skin is what the joint indices index into, so its skeleton wins over the clip's
                if (
                  const auto* skinned = child.try_get<SkinnedMeshComponent>();
                  skinned != nullptr && skinned->skeleton_uuid &&
                  instance->skeleton.uuid() != skinned->skeleton_uuid.uuid()
                ) {
                  instance->skeleton = skinned->skeleton_uuid;
                  instance->pose_dirty = true;
                }
              }
            }
          }
        }
      }
    }

    self.relink_skinned_meshes_under(animator, child);
  });
}

auto Scene::update_animations(this Scene& self, const f32 delta_time) -> void {
  ZoneScoped;

  // below this many changed poses a helper job's wake-up costs more than it saves
  constexpr auto PARALLEL_MIN_INSTANCES = 8_sz;
  constexpr auto CHUNK_SIZE = 4_u32;

  if (self.animation_instances.size() == 0) {
    self.skinning_transforms.clear();
    return;
  }

  auto bone_offset = 0_u32;
  self.animation_instances.for_each_active([&](usize, AnimationInstance& instance) {
    auto skeleton = instance.skeleton.get();
    instance.bone_count = skeleton ? skeleton->bone_count() : 0_u32;
    instance.bone_offset = bone_offset;
    bone_offset += instance.bone_count;
  });

  // a resize wipes every slice, so every instance has to write its own again
  const auto is_skinning_reset = self.skinning_transforms.size() != bone_offset;
  if (is_skinning_reset) {
    self.skinning_transforms.assign(bone_offset, GPU::SkinningTransform{});
  }

  // the clocks, fades and asset lookups stay on this thread because they reach the flecs world and
  // release asset refs. Only the sampling and skinning, the expensive part, fans out
  auto& queue = self.animation_evaluation_queue;
  queue.clear();
  for (const auto& [entity, instance_id] : self.entity_to_animation_instance_map) {
    auto* instance_ptr = self.animation_instances.slot(instance_id);
    if (instance_ptr == nullptr) {
      continue;
    }

    auto& instance = *instance_ptr;
    const auto entity_id = entity.id();

    if (instance.bone_count == 0) {
      continue;
    }

    {
      auto skeleton = instance.skeleton.get();
      if (!skeleton || !skeleton->is_valid()) {
        continue;
      }

      // reset only on a real shape change
      if (instance.pose.bone_count() != instance.bone_count) {
        instance.pose.reset(skeleton.value, Pose::State::ReferencePose);
        instance.pose.skeleton = nullptr;
        instance.pose_dirty = true;
      }
    }

    const auto* animator = self.world.entity(entity_id).try_get<AnimatorComponent>();
    if (animator == nullptr) {
      continue;
    }

    // clips only play while the scene runs, so outside play mode an animated entity sits in its
    // bind pose rather than on the first frame of whatever clip it references, because editing a
    // character should not deform it
    const auto is_advancing = self.running && animator->playing;
    if (is_advancing != instance.was_advancing) {
      instance.was_advancing = is_advancing;
      instance.pose_dirty = true;
    }

    if (!self.running) {
      // rewind, so pressing play always starts the clip from the top
      if (instance.current_time != 0.0f) {
        instance.current_time = 0.0f;
        instance.pose_dirty = true;
      }

      instance.fade_from_time = 0.0f;
      self.end_animation_fade(instance);
    }

    auto evaluation = AnimationEvaluation{
      .influence_radius = instance.influence_radius,
      .bone_offset = instance.bone_offset,
    };

    // durations are copied out so no two animation read locks are held at once on this thread
    auto clip_duration = option<f32>();
    if (self.running) {
      if (const auto clip = instance.clip.get()) {
        if (clip->skeleton_uuid == instance.skeleton.uuid()) {
          clip_duration = clip->duration;
        }
      }
    }

    if (clip_duration.has_value()) {
      evaluation.has_clip = true;
      if (animator->playing) {
        instance.current_time = wrap_clip_time(
          instance.current_time + delta_time * animator->speed,
          *clip_duration,
          animator->loop
        );
      }

      if (instance.fade_from_clip && instance.fade_duration > 0.0f) {
        instance.fade_elapsed += delta_time;

        if (instance.fade_elapsed >= instance.fade_duration) {
          self.end_animation_fade(instance);
        } else {
          auto fade_duration = option<f32>();
          if (const auto fade_from = instance.fade_from_clip.get()) {
            if (fade_from->skeleton_uuid == instance.skeleton.uuid()) {
              fade_duration = fade_from->duration;
            }
          }

          if (fade_duration.has_value()) {
            // the outgoing clip keeps running underneath, so the blend does not freeze mid-stride
            if (animator->playing) {
              instance.fade_from_time = wrap_clip_time(
                instance.fade_from_time + delta_time * animator->speed,
                *fade_duration,
                animator->loop
              );
            }

            evaluation.has_fade = true;
            evaluation.fade_weight = glm::clamp(instance.fade_elapsed / instance.fade_duration, 0.0f, 1.0f);
          }
        }
      }
    }

    evaluation.current_time = instance.current_time;
    evaluation.fade_from_time = evaluation.has_fade ? instance.fade_from_time : 0.0f;

    // a pose whose inputs did not move keeps last frame's skinning, otherwise a character standing
    // still would be re-sampled, re-uploaded and would invalidate its cached shadow pages every frame
    const auto is_changed = !instance.is_evaluated || instance.pose_dirty || is_skinning_reset ||
                            evaluation != instance.evaluation;
    instance.pose_dirty = false;
    if (!is_changed) {
      continue;
    }

    instance.evaluation = evaluation;
    instance.is_evaluated = true;
    instance.advanced = true;
    queue.push_back(&instance);
  }

  const auto skinning_transforms = std::span(self.skinning_transforms);
  auto& job_man = App::get_job_manager();
  const auto worker_count = job_man.get_thread_count();
  if (queue.size() < PARALLEL_MIN_INSTANCES || worker_count == 0) {
    for (auto* instance : queue) {
      evaluate_animation_instance(*instance, skinning_transforms);
    }

    return;
  }

  auto batch = Arc<AnimationEvaluationBatch>::create();
  batch->instances = queue;
  batch->skinning_transforms = skinning_transforms;
  batch->chunk_size = CHUNK_SIZE;
  batch->chunk_count = static_cast<u32>((queue.size() + CHUNK_SIZE - 1) / CHUNK_SIZE);

  // this thread works through the chunks too, so a pool busy with long loads only costs the help it
  // would have given rather than stalling the frame behind them
  const auto helper_count = std::min(worker_count, batch->chunk_count - 1);
  for (auto i = 0_u32; i < helper_count; i++) {
    job_man.submit(Job::create([batch] { run_animation_chunks(*batch); }), true);
  }

  run_animation_chunks(*batch);
  auto done = batch->done_chunks.load(std::memory_order_acquire);
  while (done != batch->chunk_count) {
    batch->done_chunks.wait(done, std::memory_order_acquire);
    done = batch->done_chunks.load(std::memory_order_acquire);
  }
}

auto Scene::attach_mesh(
  this Scene& self,
  flecs::entity entity,
  const UUID& model_uuid,
  usize mesh_index,
  const UUID& material_uuid,
  bool cast_shadows
) -> bool {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();

  // glTF requires a skinned mesh node's own transform to be ignored because the joints are
  // absolute in skin space, so a skinned mesh follows the animator root instead of its own node
  auto animator_entity = entity.has<SkinnedMeshComponent>() ? Scene::find_animator_entity(entity) : flecs::entity{};
  const auto transform_entity = animator_entity ? animator_entity : entity;

  auto transforms_it = self.entity_transforms_map.find(transform_entity);
  if (transforms_it == self.entity_transforms_map.end()) {
    OX_LOG_FATAL("Target entity must have a transform component!");
    return false;
  }

  const auto transform_id = transforms_it->second;

  // Resolve everything that needs the model before touching scene state. Deserialization sets
  // components before it requests their assets, so the model can legitimately still be unloaded
  // here; from_json attaches those meshes once the assets are in. Rendering assumes every mesh
  // instance has a loaded model, so don't create one until it does.
  auto overriden_material = material_uuid;
  {
    auto model = asset_man.get_model(model_uuid);
    if (!model) {
      return false;
    }

    // not saved with the scene, so a loaded one has none until here
    if (auto* mesh = entity.try_get_mut<MeshComponent>()) {
      mesh->baked_aabb = get_mesh_aabb(*model.value, mesh_index);
    }

    if (!material_uuid && mesh_index < model->material_indices.size()) {
      // No material override, use original one
      auto material_index = model->material_indices[mesh_index];
      if (material_index.has_value() && material_index.value() < model->materials.size()) {
        overriden_material = model->materials[material_index.value()];
      }
    }
  }

  // Find the old model UUID and detach it from entity.
  auto mesh_instances_it = self.entity_to_mesh_instance_map.find(entity);
  if (mesh_instances_it != self.entity_to_mesh_instance_map.end()) {
    const auto old_mesh_instance_id = mesh_instances_it->second;
    const auto* old_instance = self.mesh_instances.slot(old_mesh_instance_id);
    // the new instance only covers the pages its own mesh is in
    if (
      old_instance && old_instance->cast_shadows &&
      (old_instance->model_uuid != model_uuid || old_instance->mesh_node_index != mesh_index)
    ) {
      const auto old_model = asset_man.get_model(old_instance->model_uuid);
      const auto* old_transform = self.transforms.slot(old_instance->transform_id);
      if (old_model && old_transform) {
        const auto old_aabb = get_mesh_aabb(*old_model.value, old_instance->mesh_node_index);
        queue_removed_mesh_bounds(self, old_aabb, *old_transform);
      }
      if (old_instance->animator_entity != 0) {
        queue_removed_pose_bounds(self, self.world.entity(old_instance->animator_entity));
      }
    }

    queue_mesh_instance_removal(self, old_mesh_instance_id);
    self.mesh_instances.destroy_slot(old_mesh_instance_id);
  }

  const auto* layer = entity.try_get<LayerComponent>();
  auto instance_id = self.mesh_instances.create_slot(
    MeshInstance{
      .model_uuid = model_uuid,
      .mesh_node_index = mesh_index,
      .material_uuid = overriden_material,
      .transform_id = transform_id,
      .animator_entity = animator_entity ? animator_entity.id() : 0,
      .cast_shadows = cast_shadows,
      .layer_mask = layer ? static_cast<u32>(layer->layer) : 1_u32,
    }
  );
  self.entity_to_mesh_instance_map.insert_or_assign(entity, instance_id);
  queue_mesh_instance_addition(self, instance_id);
  // attaching does not change a transform, so queue the exact GPU records that now reference it
  // without notifying descendants, because notifying from a skinned child would reach this observer
  // again through its animator ancestor and recursively reattach the mesh
  self.dirty_transforms.push_back(transform_id);
  // queued even for a non-caster, toggling `cast_shadows` off reattaches and the pages it was drawn
  // into still have to be cleared
  self.dirty_mesh_instances.push_back(instance_id);

  if (animator_entity) {
    if (
      const auto instance_it = self.entity_to_animation_instance_map.find(animator_entity);
      instance_it != self.entity_to_animation_instance_map.end()
    ) {
      if (auto* animation_instance = self.animation_instances.slot(instance_it->second)) {
        if (const auto model = asset_man.get_model(model_uuid)) {
          animation_instance->influence_radius = glm::max(
            animation_instance->influence_radius,
            model->max_bone_influence_radius
          );
        }
      }
    }
  }

  return true;
}

auto Scene::detach_mesh(this Scene& self, flecs::entity entity) -> bool {
  ZoneScoped;

  auto instances_it = self.entity_to_mesh_instance_map.find(entity);
  if (instances_it == self.entity_to_mesh_instance_map.end()) {
    return false;
  }

  const auto instance_id = instances_it->second;
  if (!self.mesh_instances.slot(instance_id)) {
    return false;
  }

  queue_mesh_instance_removal(self, instance_id);
  self.mesh_instances.destroy_slot(instance_id);

  self.entity_to_mesh_instance_map.erase(instances_it);

  return true;
}

auto Scene::particle_emitter_state(this Scene& self, const flecs::entity entity) -> ParticleEmitterState* {
  const auto it = self.entity_particle_emitters_map.find(entity);
  if (it == self.entity_particle_emitters_map.end()) {
    return nullptr;
  }

  return self.particle_emitters.slot(it->second);
}

auto Scene::play_particles(this Scene& self, const flecs::entity entity) -> void {
  if (auto* state = self.particle_emitter_state(entity)) {
    state->playing = true;
  }
}

auto Scene::stop_particles(this Scene& self, const flecs::entity entity) -> void {
  if (auto* state = self.particle_emitter_state(entity)) {
    state->playing = false;
  }
}

auto Scene::restart_particles(this Scene& self, const flecs::entity entity) -> void {
  auto* state = self.particle_emitter_state(entity);
  if (!state) {
    return;
  }

  state->playing = true;
  state->time = 0.0f;
  state->spawn_accumulator = 0.0f;
  // clearing the trigger state is what re-arms Once nodes and restarts Interval accumulators
  state->program_state = {};
}

auto Scene::is_particles_playing(this Scene& self, const flecs::entity entity) -> bool {
  const auto* state = self.particle_emitter_state(entity);
  return state != nullptr && state->playing;
}

auto Scene::emit_particle_burst(this Scene& self, const flecs::entity entity, const u32 count) -> void {
  if (auto* state = self.particle_emitter_state(entity)) {
    state->pending_burst += count;
  }
}

auto Scene::set_particle_parameter(
  this Scene& self, const flecs::entity entity, const u32 index, const glm::vec4& value
) -> void {
  if (index >= GPU::PARTICLE_USER_PARAM_COUNT || !entity.has<ParticleSystemComponent>()) {
    return;
  }

  auto& component = entity.get_mut<ParticleSystemComponent>();

  // the first write takes the instance off the asset's defaults, so seed the other slots from them
  // instead of dropping them to zero
  if (!component.override_parameters) {
    component.override_parameters = true;

    if (auto* state = self.particle_emitter_state(entity); state && state->asset) {
      if (auto system = App::mod<AssetManager>().get_particle_system(state->asset_id)) {
        for (auto i = 0_u32; i < GPU::PARTICLE_USER_PARAM_COUNT; i++) {
          component.parameter(i) = i < system->parameters.size() ? system->parameters[i].default_value
                                                                 : glm::vec4(0.0f);
        }
      }
    }
  }

  component.parameter(index) = value;
}

auto Scene::set_particle_parameter(
  this Scene& self, const flecs::entity entity, const std::string_view name, const glm::vec4& value
) -> bool {
  const auto* state = self.particle_emitter_state(entity);
  if (!state || !state->asset) {
    return false;
  }

  auto index = [&]() -> option<u32> {
    auto system = App::mod<AssetManager>().get_particle_system(state->asset_id);
    return system ? system->find_parameter(name) : nullopt;
  }();

  if (!index) {
    return false;
  }

  self.set_particle_parameter(entity, *index, value);

  return true;
}

auto Scene::on_contact_added(const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold)
  -> void {
  ZoneScoped;

  auto lock = std::unique_lock(contacts_mutex);
  pending_contacts.push_back(
    {.entity1 = body1.GetUserData(),
     .entity2 = body2.GetUserData(),
     .point = math::from_jolt(manifold.GetWorldSpaceContactPointOn1(0)),
     .penetration_depth = manifold.mPenetrationDepth,
     .normal = math::from_jolt(manifold.mWorldSpaceNormal),
     .event = ContactEvent::Added}
  );
}

auto Scene::on_contact_persisted(const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold)
  -> void {
  ZoneScoped;

  auto lock = std::unique_lock(contacts_mutex);
  pending_contacts.push_back(
    {.entity1 = body1.GetUserData(),
     .entity2 = body2.GetUserData(),
     .point = math::from_jolt(manifold.GetWorldSpaceContactPointOn1(0)),
     .penetration_depth = manifold.mPenetrationDepth,
     .normal = math::from_jolt(manifold.mWorldSpaceNormal),
     .event = ContactEvent::Persisted}
  );
}

auto Scene::on_contact_removed(const JPH::SubShapeIDPair& sub_shape_pair) -> void {
  ZoneScoped;

  // jolt gives no bodies here, so the body ids ride in the entity slots until dispatch_contacts resolves them
  auto lock = std::unique_lock(contacts_mutex);
  pending_contacts.push_back(
    {.entity1 = sub_shape_pair.GetBody1ID().GetIndexAndSequenceNumber(),
     .entity2 = sub_shape_pair.GetBody2ID().GetIndexAndSequenceNumber(),
     .event = ContactEvent::Removed}
  );
}

auto Scene::on_body_activated(this Scene& self, const JPH::BodyID& body_id, JPH::uint64 body_user_data) -> void {
  ZoneScoped;

  auto lock = std::unique_lock(self.body_activations_mutex);
  self.pending_body_activations.push_back({.body_id = body_id, .body_user_data = body_user_data, .is_activated = true});
}

auto Scene::on_body_deactivated(this Scene& self, const JPH::BodyID& body_id, JPH::uint64 body_user_data) -> void {
  ZoneScoped;

  auto lock = std::unique_lock(self.body_activations_mutex);
  self.pending_body_activations.push_back(
    {.body_id = body_id, .body_user_data = body_user_data, .is_activated = false}
  );
}

auto Scene::dispatch_body_activations(this Scene& self) -> void {
  ZoneScoped;

  // swapped out first, a script that wakes another body queues it for the next step instead of looping here
  auto activations = std::vector<BodyActivation>();
  {
    auto lock = std::unique_lock(self.body_activations_mutex);
    std::swap(activations, self.pending_body_activations);
  }

  for (const auto& activation : activations) {
    for (auto& [_, script] : self.scripts) {
      if (activation.is_activated) {
        script->on_body_activated(&self, activation.body_id, activation.body_user_data);
      } else {
        script->on_body_deactivated(&self, activation.body_id, activation.body_user_data);
      }
    }
  }

  // hand the capacity back so a steady stream of wakeups doesn't allocate every step
  activations.clear();
  auto lock = std::unique_lock(self.body_activations_mutex);
  if (self.pending_body_activations.empty()) {
    std::swap(activations, self.pending_body_activations);
  }
}

auto Scene::dispatch_contacts(this Scene& self) -> void {
  ZoneScoped;

  auto contacts = std::vector<PhysicsContact>();
  {
    auto lock = std::unique_lock(self.contacts_mutex);
    std::swap(contacts, self.pending_contacts);
  }

  if (!contacts.empty()) {
    // a body removed since has no user data left, and its side of the contact stays 0
    const auto& body_interface = self.physics_system->GetBodyInterface();
    for (auto& contact : contacts) {
      if (contact.event == ContactEvent::Removed) {
        contact.entity1 = body_interface.GetUserData(JPH::BodyID(static_cast<u32>(contact.entity1)));
        contact.entity2 = body_interface.GetUserData(JPH::BodyID(static_cast<u32>(contact.entity2)));
      }
    }

    self.for_each_script([&self, &contacts](SceneScript& script) { script.on_contacts(&self, contacts); });
  }

  contacts.clear();
  auto lock = std::unique_lock(self.contacts_mutex);
  if (self.pending_contacts.empty()) {
    std::swap(contacts, self.pending_contacts);
  }
}

auto build_mesh_collider_shape(
  flecs::entity entity,
  const glm::vec3& scale,
  const MeshColliderComponent& component,
  const JPH::PhysicsMaterial* material
) -> JPH::ShapeSettings::ShapeResult {
  ZoneScoped;

  // a spawned model's root has no mesh of its own, so it takes the triangles of every mesh entity right below it
  auto mesh_entities = ankerl::svector<flecs::entity, 4>();
  if (entity.has<MeshComponent>()) {
    mesh_entities.push_back(entity);
  } else {
    entity.children([&mesh_entities](flecs::entity child) {
      if (child.has<MeshComponent>()) {
        mesh_entities.push_back(child);
      }
    });
  }

  if (mesh_entities.empty()) {
    OX_LOG_ERROR(
      "MeshColliderComponent on '{}' needs a MeshComponent on it or on its children to take triangles from.",
      entity.name().c_str()
    );
    return {};
  }

  // Jolt cannot scale a mesh shape non-uniformly after the fact, so bake the world scale into the
  // vertices. A mirrored scale flips winding, which would leave every triangle facing inward.
  const auto flipped = scale.x * scale.y * scale.z < 0.f;

  auto& asset_man = App::mod<AssetManager>();
  auto vertices = JPH::Array<JPH::Float3>();
  auto triangles = JPH::IndexedTriangleList();
  for (const auto mesh_entity : mesh_entities) {
    const auto& mesh_component = mesh_entity.get<MeshComponent>();
    auto model = mesh_component.model_uuid.get();
    if (!model) {
      OX_LOG_ERROR("MeshColliderComponent on '{}' has no loaded model.", mesh_entity.name().c_str());
      return {};
    }

    if (mesh_component.mesh_index >= model->gpu_meshes.size()) {
      OX_LOG_ERROR(
        "MeshColliderComponent on '{}' points at mesh {}, which does not exist.",
        mesh_entity.name().c_str(),
        mesh_component.mesh_index
      );
      return {};
    }

    if (!model->is_mesh_ready(mesh_component.mesh_index)) {
      OX_LOG_ERROR("MeshColliderComponent on '{}' ran before its mesh finished loading.", mesh_entity.name().c_str());
      return {};
    }

    // the first request of a pack's mesh decodes it, which takes a while for a big one
    const auto collision_mesh = model->collision_mesh(mesh_component.mesh_index);
    if (!collision_mesh) {
      OX_LOG_ERROR(
        "MeshColliderComponent on '{}' couldn't load the triangles of its mesh.",
        mesh_entity.name().c_str()
      );
      return {};
    }

    const auto& collision = *collision_mesh;
    if (collision.positions.empty() || collision.indices.size() < 3) {
      OX_LOG_ERROR("MeshColliderComponent on '{}' has no triangles.", mesh_entity.name().c_str());
      return {};
    }

    const auto to_collider = mesh_entity == entity ? glm::mat4(1.0f) : Scene::get_local_transform(mesh_entity);
    const auto first_vertex = static_cast<u32>(vertices.size());
    vertices.reserve(vertices.size() + collision.positions.size());
    for (const auto& position : collision.positions) {
      const auto scaled = glm::vec3(to_collider * glm::vec4(position, 1.0f)) * scale;
      vertices.push_back(JPH::Float3(scaled.x, scaled.y, scaled.z));
    }

    if (component.convex) {
      continue;
    }

    for (auto i = 0_sz; i + 2 < collision.indices.size(); i += 3) {
      const auto i0 = collision.indices[i];
      const auto i1 = collision.indices[flipped ? i + 2 : i + 1];
      const auto i2 = collision.indices[flipped ? i + 1 : i + 2];
      // Jolt rejects the whole shape on a degenerate triangle, and simplification does produce them.
      if (i0 == i1 || i1 == i2 || i0 == i2) {
        continue;
      }
      triangles.push_back(JPH::IndexedTriangle(first_vertex + i0, first_vertex + i1, first_vertex + i2, 0));
    }
  }

  if (component.convex) {
    auto points = JPH::Array<JPH::Vec3>();
    points.reserve(vertices.size());
    for (const auto& vertex : vertices) {
      points.push_back(JPH::Vec3(vertex.x, vertex.y, vertex.z));
    }

    auto shape_settings = JPH::ConvexHullShapeSettings(points, JPH::cDefaultConvexRadius, material);
    shape_settings.SetDensity(glm::max(0.001f, component.density));
    return shape_settings.Create();
  }

  if (triangles.empty()) {
    OX_LOG_ERROR("MeshColliderComponent on '{}' has no non-degenerate triangles.", entity.name().c_str());
    return {};
  }

  auto materials = JPH::PhysicsMaterialList();
  materials.push_back(material);

  return JPH::MeshShapeSettings(std::move(vertices), std::move(triangles), std::move(materials)).Create();
}

auto build_collider_shape(
  flecs::entity entity, RigidBodyComponent::BodyType body_type, glm::vec3& offset, bool& needs_mass_override
) -> JPH::ShapeSettings::ShapeResult {
  ZoneScoped;

  // World scale, not local: a collider deep in a model hierarchy inherits every parent's scale.
  const auto world_matrix = Scene::get_world_transform(entity);
  const auto world_scale = glm::vec3(
    glm::length(glm::vec3(world_matrix[0])),
    glm::length(glm::vec3(world_matrix[1])),
    glm::length(glm::vec3(world_matrix[2]))
  );
  const auto max_scale_component = glm::max(glm::max(world_scale.x, world_scale.y), world_scale.z);
  const auto entity_name = std::string(entity.name());

  if (const auto* bc = entity.try_get<BoxColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), bc->friction, bc->restitution);

    const auto half_extents = glm::abs(bc->size * world_scale);
    JPH::BoxShapeSettings shape_settings({half_extents.x, half_extents.y, half_extents.z}, 0.05f, mat);
    shape_settings.SetDensity(glm::max(0.001f, bc->density));
    offset = bc->offset;
    return shape_settings.Create();
  }

  if (const auto* scc = entity.try_get<SphereColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), scc->friction, scc->restitution);

    float radius = scc->radius * max_scale_component;
    JPH::SphereShapeSettings shape_settings(glm::max(0.01f, radius), mat);
    shape_settings.SetDensity(glm::max(0.001f, scc->density));
    offset = scc->offset;
    return shape_settings.Create();
  }

  if (const auto* ccc = entity.try_get<CapsuleColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), ccc->friction, ccc->restitution);

    float radius = ccc->radius * max_scale_component;
    float height = ccc->height * world_scale.y;
    JPH::CapsuleShapeSettings shape_settings(glm::max(0.01f, height) * 0.5f, glm::max(0.01f, radius), mat);
    shape_settings.SetDensity(glm::max(0.001f, ccc->density));
    offset = ccc->offset;
    return shape_settings.Create();
  }

  if (const auto* tcc = entity.try_get<TaperedCapsuleColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), tcc->friction, tcc->restitution);

    float top_radius = tcc->top_radius * max_scale_component;
    float bottom_radius = tcc->bottom_radius * max_scale_component;
    float height = tcc->height * world_scale.y;
    JPH::TaperedCapsuleShapeSettings
      shape_settings(glm::max(0.01f, height) * 0.5f, glm::max(0.01f, top_radius), glm::max(0.01f, bottom_radius), mat);
    shape_settings.SetDensity(glm::max(0.001f, tcc->density));
    offset = tcc->offset;
    return shape_settings.Create();
  }

  if (const auto* cycc = entity.try_get<CylinderColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), cycc->friction, cycc->restitution);

    float radius = cycc->radius * max_scale_component;
    float height = cycc->height * world_scale.y;
    JPH::CylinderShapeSettings shape_settings(glm::max(0.01f, height) * 0.5f, glm::max(0.01f, radius), 0.05f, mat);
    shape_settings.SetDensity(glm::max(0.001f, cycc->density));
    offset = cycc->offset;
    return shape_settings.Create();
  }

  if (const auto* mcc = entity.try_get<MeshColliderComponent>()) {
    const JPH::Ref<PhysicsMaterial3D>
      mat = new PhysicsMaterial3D(entity_name, JPH::ColorArg(255, 0, 0), mcc->friction, mcc->restitution);

    // Jolt only registers triangle mesh collision against convex shapes, so a Dynamic mesh body never
    // finds the static world or the terrain and drops through it. Kinematic is fine: it is driven, and
    // whatever it hits is convex.
    if (!mcc->convex && body_type == RigidBodyComponent::BodyType::Dynamic) {
      OX_LOG_ERROR(
        "MeshColliderComponent on '{}' is a triangle mesh on a Dynamic body, which cannot collide with "
        "static meshes or terrain. Set `convex` on the collider, or make the body Static or Kinematic.",
        entity_name
      );
      return {};
    }

    offset = mcc->offset;
    // A triangle mesh has no computable volume, so Jolt hands back empty mass properties that cannot
    // be scaled to a mass. Kinematic bodies still need an invertible inertia tensor.
    needs_mass_override = !mcc->convex;
    return build_mesh_collider_shape(entity, world_scale, *mcc, mat);
  }

  return {};
}

auto Scene::create_rigidbody(this Scene& self, flecs::entity entity, RigidBodyComponent& component) -> void {
  ZoneScoped;

  auto& body_interface = self.physics_system->GetBodyInterface();
  if (component.runtime_body) {
    auto body_id = static_cast<JPH::Body*>(component.runtime_body)->GetID();
    body_interface.RemoveBody(body_id);
    body_interface.DestroyBody(body_id);
    component.runtime_body = nullptr;
  }

  // Jolt bodies live in world space, but TransformComponent is local to the parent. A rigidbody on a
  // child (which is where a model's MeshComponent ends up) would otherwise be created at its local
  // offset, typically the origin.
  auto body_world = Scene::get_world_transform(entity);
  auto body_position = glm::vec3{};
  auto body_rotation = glm::quat::wxyz(1.f, 0.f, 0.f, 0.f);
  auto body_scale = glm::vec3{1.f};
  {
    auto skew = glm::vec3{};
    auto perspective = glm::vec4{};
    glm::decompose(body_world, body_scale, body_rotation, body_position, skew, perspective);
  }

  // Shapes are placed relative to the body, so the body's own rotation and translation come back out.
  // Scale stays in: each collider bakes its own world scale into its shape.
  const auto world_to_body = glm::inverse(
    glm::translate(glm::mat4(1.f), body_position) * glm::mat4_cast(body_rotation)
  );

  JPH::MutableCompoundShapeSettings compound_shape_settings = {};
  bool needs_mass_override = false;
  auto shape_count = 0_u32;

  // Colliders on descendants fold into this body as long as they do not have a body of their own, so
  // a model root can carry the RigidBodyComponent while its mesh children carry the colliders.
  auto collect = [&](this auto& collect_ref, flecs::entity collider_entity) -> void {
    if (collider_entity != entity && collider_entity.has<RigidBodyComponent>()) {
      return; // Owned by another body, along with everything below it.
    }

    if (collider_entity.has<TransformComponent>()) {
      auto local_needs_mass_override = false;
      auto offset = glm::vec3{};
      auto shape_result = build_collider_shape(collider_entity, component.type, offset, local_needs_mass_override);

      if (shape_result.HasError()) {
        OX_LOG_ERROR("Jolt shape error: {}", shape_result.GetError().c_str());
      } else if (!shape_result.IsEmpty()) {
        const auto relative = world_to_body * Scene::get_world_transform(collider_entity);
        auto relative_position = glm::vec3{};
        auto relative_rotation = glm::quat::wxyz(1.f, 0.f, 0.f, 0.f);
        auto relative_scale = glm::vec3{};
        auto skew = glm::vec3{};
        auto perspective = glm::vec4{};
        glm::decompose(relative, relative_scale, relative_rotation, relative_position, skew, perspective);

        const auto placement = relative_position + relative_rotation * offset;
        compound_shape_settings.AddShape(
          {placement.x, placement.y, placement.z},
          {relative_rotation.x, relative_rotation.y, relative_rotation.z, relative_rotation.w},
          shape_result.Get()
        );

        needs_mass_override |= local_needs_mass_override;
        shape_count += 1;
      }
    }

    collider_entity.children([&collect_ref](flecs::entity child) { collect_ref(child); });
  };
  collect(entity);

  if (shape_count == 0) {
    return; // No Shape
  }

  const auto object_layer = component.type == RigidBodyComponent::BodyType::Static ? PhysicsLayers::NON_MOVING
                                                                                   : PhysicsLayers::MOVING;

  auto compound_shape = compound_shape_settings.Create();
  if (compound_shape.HasError()) {
    OX_LOG_ERROR("Jolt shape error: {}", compound_shape.GetError().c_str());
    return;
  }

  // static bodies never rotate, so their center of mass has nothing to affect
  auto body_shape = compound_shape.Get();
  const auto& com_offset = component.center_of_mass_offset;
  if (component.type != RigidBodyComponent::BodyType::Static && com_offset != glm::vec3(0.0f)) {
    auto offset_shape = JPH::OffsetCenterOfMassShapeSettings({com_offset.x, com_offset.y, com_offset.z}, body_shape)
                          .Create();
    if (offset_shape.HasError()) {
      OX_LOG_ERROR("Jolt shape error: {}", offset_shape.GetError().c_str());
    } else {
      body_shape = offset_shape.Get();
    }
  }

  JPH::BodyCreationSettings body_settings(
    body_shape,
    {body_position.x, body_position.y, body_position.z},
    {body_rotation.x, body_rotation.y, body_rotation.z, body_rotation.w},
    static_cast<JPH::EMotionType>(component.type),
    object_layer
  );

  JPH::MassProperties mass_properties;
  mass_properties.mMass = glm::max(0.01f, component.mass);
  if (needs_mass_override) {
    const auto extent = compound_shape.Get()->GetLocalBounds().GetSize();
    mass_properties.SetMassAndInertiaOfSolidBox(JPH::Vec3::sMax(extent, JPH::Vec3::sReplicate(0.01f)), 1.f);
    mass_properties.ScaleToMass(glm::max(0.01f, component.mass));
    body_settings.mOverrideMassProperties = JPH::EOverrideMassProperties::MassAndInertiaProvided;
  } else {
    body_settings.mOverrideMassProperties = JPH::EOverrideMassProperties::CalculateInertia;
  }
  body_settings.mMassPropertiesOverride = mass_properties;
  body_settings.mAllowSleeping = component.allow_sleep;
  body_settings.mLinearDamping = glm::max(0.0f, component.linear_drag);
  body_settings.mAngularDamping = glm::max(0.0f, component.angular_drag);
  body_settings.mMotionQuality = component.continuous ? JPH::EMotionQuality::LinearCast : JPH::EMotionQuality::Discrete;
  body_settings.mGravityFactor = component.gravity_factor;
  body_settings.mAllowedDOFs = static_cast<JPH::EAllowedDOFs>(component.allowed_dofs);
  body_settings.mFriction = component.friction;
  body_settings.mRestitution = component.restitution;

  body_settings.mIsSensor = component.is_sensor;

  JPH::Body* body = body_interface.CreateBody(body_settings);

  OX_CHECK_NULL(body, "Jolt is out of bodies!");

  JPH::EActivation activation = component.awake && component.type != RigidBodyComponent::BodyType::Static
                                  ? JPH::EActivation::Activate
                                  : JPH::EActivation::DontActivate;
  body_interface.AddBody(body->GetID(), activation);

  body->SetUserData(static_cast<u64>(entity.id()));

  // Seeded in world space so the first interpolated frame does not snap from the local transform.
  component.previous_translation = component.translation = body_position;
  component.previous_rotation = component.rotation = body_rotation;

  component.runtime_body = body;
}

auto Scene::create_terrain_collision(this Scene& self) -> void {
  ZoneScoped;

  self.destroy_terrain_collision();

  auto* terrain = self.terrain.get();
  if (terrain == nullptr) {
    return;
  }

  // Cleared even when no body comes out of it, so a terrain that cannot collide (disabled, not baked
  // yet, degenerate) does not retry the download every frame.
  terrain->collision_dirty = false;
  if (!terrain->collision_enabled || !terrain->is_baked()) {
    return;
  }

  terrain->download_collision_heights(App::get_rendercontext());

  const auto sample_count = terrain->collision_sample_count;
  if (
    sample_count < TERRAIN_COLLISION_MIN_SAMPLES ||
    terrain->collision_heights.size() != static_cast<usize>(sample_count) * sample_count
  ) {
    OX_LOG_ERROR("Terrain heightmap readback produced no samples; terrain will not collide.");
    return;
  }

  // Jolt spans `sample_count - 1` cells between the outer samples, which is exactly the world rect
  // the renderer maps the heightmap onto.
  const auto world_min = terrain->world_min();
  const auto cell_size = terrain->world_size / static_cast<f32>(sample_count - 1);

  auto shape_settings = JPH::HeightFieldShapeSettings(
    terrain->collision_heights.data(),
    JPH::Vec3(world_min.x, 0.0f, world_min.y),
    JPH::Vec3(cell_size.x, 1.0f, cell_size.y),
    sample_count
  );
  shape_settings.mBlockSize = TERRAIN_COLLISION_BLOCK_SIZE;
  // Quantization is relative to the terrain's own height range rather than to whatever the current
  // samples happen to span, so re-baking a flatter terrain does not change the encoding.
  shape_settings.mMinHeightValue = terrain->base_height();
  shape_settings.mMaxHeightValue = terrain->base_height() + terrain->height_scale();

  const auto shape_result = shape_settings.Create();
  if (shape_result.HasError()) {
    OX_LOG_ERROR("Jolt terrain shape error: {}", shape_result.GetError().c_str());
    return;
  }

  auto body_settings = JPH::BodyCreationSettings(
    shape_result.Get(),
    JPH::Vec3::sZero(),
    JPH::Quat::sIdentity(),
    JPH::EMotionType::Static,
    PhysicsLayers::NON_MOVING
  );
  body_settings.mFriction = terrain->collision_friction;
  body_settings.mRestitution = terrain->collision_restitution;

  auto& body_interface = self.physics_system->GetBodyInterface();
  auto* body = body_interface.CreateBody(body_settings);
  OX_CHECK_NULL(body, "Jolt is out of bodies!");

  body->SetUserData(static_cast<u64>(self.terrain_entity.id()));
  body_interface.AddBody(body->GetID(), JPH::EActivation::DontActivate);
  self.terrain_body_id = body->GetID();
}

auto Scene::destroy_terrain_collision(this Scene& self) -> void {
  ZoneScoped;

  if (self.terrain_body_id.IsInvalid()) {
    return;
  }

  auto& body_interface = self.physics_system->GetBodyInterface();
  body_interface.RemoveBody(self.terrain_body_id);
  body_interface.DestroyBody(self.terrain_body_id);
  self.terrain_body_id = JPH::BodyID();
}

auto Scene::sync_terrain_edits(this Scene& self) -> void {
  ZoneScoped;

  if (self.terrain == nullptr || !self.terrain->edits_dirty || !self.terrain_edits_ref) {
    return;
  }

  self.terrain->edits_dirty = false;
  App::mod<AssetManager>().set_terrain_edits(
    self.terrain_edits_ref,
    self.terrain->download_edits(App::get_rendercontext())
  );
}

auto Scene::clear_terrain_edits(this Scene& self) -> void {
  ZoneScoped;

  if (self.terrain == nullptr) {
    return;
  }

  self.terrain->clear_edits();
  self.terrain_dirty = true;

  if (self.terrain_edits_ref) {
    App::mod<AssetManager>().set_terrain_edits(self.terrain_edits_ref, {});
  }
}

auto Scene::set_terrain_track(this Scene& self, std::span<const TerrainWaypoint> waypoints, f32 smoothing) -> void {
  ZoneScoped;
  OX_CHECK_LE(waypoints.size(), static_cast<usize>(TERRAIN_TRACK_MAX_POINTS));

  self.terrain_track.assign(waypoints.begin(), waypoints.end());
  self.terrain_track_smoothing = smoothing;
  if (self.terrain_entity) {
    self.terrain_dirty = true;
  }
}

auto Scene::set_terrain_stamps(this Scene& self, std::span<const TerrainStampDesc> stamps) -> void {
  ZoneScoped;
  OX_CHECK_LE(stamps.size(), static_cast<usize>(TERRAIN_STAMP_MAX));

  self.terrain_stamps.assign(stamps.begin(), stamps.end());
  if (self.terrain_entity) {
    self.terrain_dirty = true;
  }
}

void Scene::create_character_controller(flecs::entity entity, CharacterControllerComponent& component) const {
  ZoneScoped;

  // World space, same as rigidbodies: a character parented to something would otherwise spawn at its
  // local offset.
  const auto world_position = get_world_position(entity);
  const auto position = JPH::Vec3(world_position.x, world_position.y, world_position.z);
  const auto capsule_shape =
    JPH::RotatedTranslatedShapeSettings(
      JPH::Vec3(0, 0.5f * component.character_height_standing + component.character_radius_standing, 0),
      JPH::Quat::sIdentity(),
      new JPH::CapsuleShape(0.5f * component.character_height_standing, component.character_radius_standing)
    )
      .Create()
      .Get();

  // Create character
  const std::shared_ptr<JPH::CharacterSettings> settings = std::make_shared<JPH::CharacterSettings>();
  settings->mMaxSlopeAngle = JPH::DegreesToRadians(45.0f);
  settings->mLayer = PhysicsLayers::MOVING;
  settings->mShape = capsule_shape;
  settings->mFriction = 0.0f; // For now this is not set.
  settings->mSupportingVolume = JPH::Plane(
    JPH::Vec3::sAxisY(),
    -component.character_radius_standing
  ); // Accept contacts that touch the
     // lower sphere of the capsule

  auto* character = new JPH::Character(settings.get(), position, JPH::Quat::sIdentity(), 0, physics_system.get());
  // Balances the Release in physics_deinit / the OnRemove observer.
  character->AddRef();
  component.character = character;
  component.previous_translation = component.translation = world_position;

  character->AddToPhysicsSystem(JPH::EActivation::Activate);

  auto ch_body = physics_system->GetBodyLockInterface().TryGetBody(character->GetBodyID());
  ch_body->SetUserData(static_cast<u64>(entity.id()));
}

auto Scene::create_vehicle(this Scene& self, flecs::entity entity, VehicleComponent& component) -> void {
  ZoneScoped;

  self.destroy_vehicle(component);

  const auto* rb = entity.try_get<RigidBodyComponent>();
  if (!rb || !rb->runtime_body) {
    OX_LOG_ERROR("Vehicle entity '{}' needs a RigidBodyComponent with a body.", entity.name().c_str());
    return;
  }
  if (rb->type != RigidBodyComponent::BodyType::Dynamic) {
    OX_LOG_ERROR("Vehicle entity '{}' needs a Dynamic rigidbody.", entity.name().c_str());
    return;
  }

  // Wheel order is hierarchy order, and the differentials below pair them up as (0,1), (2,3), ...
  // so author them left/right per axle, front to back.
  auto wheel_entities = std::vector<flecs::entity>();
  entity.children([&wheel_entities](flecs::entity child) {
    if (child.has<VehicleWheelComponent>()) {
      wheel_entities.emplace_back(child);
    }
  });

  if (wheel_entities.size() < 2 || wheel_entities.size() % 2 != 0) {
    OX_LOG_ERROR(
      "Vehicle entity '{}' has {} wheel children, needs an even count of at least 2.",
      entity.name().c_str(),
      wheel_entities.size()
    );
    return;
  }

  auto settings = JPH::VehicleConstraintSettings();
  settings.mUp = JPH::Vec3(component.up.x, component.up.y, component.up.z).NormalizedOr(JPH::Vec3::sAxisY());
  settings.mForward = JPH::Vec3(component.forward.x, component.forward.y, component.forward.z)
                        .NormalizedOr(JPH::Vec3::sAxisZ());
  settings.mMaxPitchRollAngle = JPH::DegreesToRadians(component.max_pitch_roll_angle);
  // sizes the debug text and markers, jolt's 1.0 default gives metre tall letters
  settings.mDrawConstraintSize = 0.1f;

  for (auto wheel_index = 0_u32; wheel_index < wheel_entities.size(); wheel_index++) {
    auto wheel_entity = wheel_entities[wheel_index];
    auto& wheel = wheel_entity.get_mut<VehicleWheelComponent>();

    if (wheel.attachment == glm::vec3(0.f)) {
      const auto& wheel_tc = wheel_entity.get<TransformComponent>();
      const auto up = glm::vec3(settings.mUp.GetX(), settings.mUp.GetY(), settings.mUp.GetZ());
      wheel.attachment = wheel_tc.position + up * glm::max(wheel.suspension_min_length, wheel.suspension_max_length);
      OX_LOG_INFO(
        "Vehicle wheel '{}' had no suspension attachment, derived ({}, {}, {}) from its transform.",
        wheel_entity.name().c_str(),
        wheel.attachment.x,
        wheel.attachment.y,
        wheel.attachment.z
      );
    }

    auto* wheel_settings = new JPH::WheelSettingsWV();
    wheel_settings->mPosition = JPH::Vec3(wheel.attachment.x, wheel.attachment.y, wheel.attachment.z);
    wheel_settings->mRadius = glm::max(0.01f, wheel.radius);
    wheel_settings->mWidth = glm::max(0.01f, wheel.width);
    wheel_settings->mSuspensionMinLength = wheel.suspension_min_length;
    wheel_settings->mSuspensionMaxLength = glm::max(wheel.suspension_min_length, wheel.suspension_max_length);
    wheel_settings->mSuspensionSpring.mFrequency = wheel.suspension_frequency;
    wheel_settings->mSuspensionSpring.mDamping = wheel.suspension_damping;
    wheel_settings->mMaxSteerAngle = JPH::DegreesToRadians(wheel.max_steer_angle);
    wheel_settings->mMaxBrakeTorque = wheel.max_brake_torque;
    wheel_settings->mMaxHandBrakeTorque = wheel.max_hand_brake_torque;

    settings.mWheels.push_back(wheel_settings);
    wheel.runtime_wheel_index = wheel_index;
  }

  auto* controller = new JPH::WheeledVehicleControllerSettings();
  controller->mEngine.mMaxTorque = component.max_engine_torque;
  controller->mEngine.mMinRPM = component.min_engine_rpm;
  controller->mEngine.mMaxRPM = glm::max(component.min_engine_rpm + 1.f, component.max_engine_rpm);
  controller->mEngine.mInertia = component.engine_inertia;
  controller->mTransmission.mMode = component.auto_transmission ? JPH::ETransmissionMode::Auto
                                                                : JPH::ETransmissionMode::Manual;
  controller->mTransmission.mClutchStrength = component.clutch_strength;
  controller->mDifferentialLimitedSlipRatio = component.limited_slip_ratio;

  // One differential per axle, front to back.
  const auto axle_count = static_cast<u32>(wheel_entities.size() / 2);
  for (auto axle = 0_u32; axle < axle_count; axle++) {
    auto differential = JPH::VehicleDifferentialSettings();
    differential.mLeftWheel = static_cast<int>(axle * 2);
    differential.mRightWheel = static_cast<int>(axle * 2 + 1);

    const auto is_front = axle == 0;
    const auto is_rear = axle == axle_count - 1;
    auto powered = true;
    switch (component.drive_mode) {
      case VehicleComponent::DriveMode::FrontWheelDrive: powered = is_front; break;
      case VehicleComponent::DriveMode::RearWheelDrive : powered = is_rear; break;
      case VehicleComponent::DriveMode::AllWheelDrive  : powered = true; break;
    }

    // A wheel opted out of drive still needs a differential slot, it just gets no torque.
    const auto& left = wheel_entities[axle * 2].get<VehicleWheelComponent>();
    const auto& right = wheel_entities[axle * 2 + 1].get<VehicleWheelComponent>();
    differential.mEngineTorqueRatio = (powered && (left.driven || right.driven)) ? 1.f : 0.f;

    controller->mDifferentials.push_back(differential);
  }

  // Normalize torque ratios so total engine torque stays constant regardless of axle count.
  auto total_ratio = 0.f;
  for (const auto& differential : controller->mDifferentials) {
    total_ratio += differential.mEngineTorqueRatio;
  }
  if (total_ratio > 0.f) {
    for (auto& differential : controller->mDifferentials) {
      differential.mEngineTorqueRatio /= total_ratio;
    }
  } else {
    OX_LOG_WARN("Vehicle entity '{}' has no driven axle, it will not accelerate.", entity.name().c_str());
  }

  settings.mController = controller;

  auto* body = static_cast<JPH::Body*>(rb->runtime_body);
  auto* constraint = new JPH::VehicleConstraint(*body, settings);

  // the controller reads this during the physics step and vehicle_input rewrites it on the main thread before each
  // step, the two never overlap. The callback owns it, so it lives exactly as long as the constraint
  auto grip = std::make_shared<std::vector<f32>>(wheel_entities.size(), 1.0f);
  for (auto wheel_index = 0_sz; wheel_index < wheel_entities.size(); wheel_index++) {
    (*grip)[wheel_index] = glm::max(0.0f, wheel_entities[wheel_index].get<VehicleWheelComponent>().grip);
  }

  constraint->SetUserData(reinterpret_cast<u64>(grip.get()));
  static_cast<JPH::WheeledVehicleController*>(constraint->GetController())
    ->SetTireMaxImpulseCallback([grip](
                                  u32 wheel_index,
                                  f32& longitudinal_impulse,
                                  f32& lateral_impulse,
                                  f32 suspension_impulse,
                                  f32 longitudinal_friction,
                                  f32 lateral_friction,
                                  f32,
                                  f32,
                                  f32
                                ) {
      const auto scale = wheel_index < grip->size() ? (*grip)[wheel_index] : 1.0f;
      longitudinal_impulse = longitudinal_friction * suspension_impulse * scale;
      lateral_impulse = lateral_friction * suspension_impulse * scale;
    });

  switch (component.collision_mode) {
    case VehicleComponent::CollisionMode::Ray:
      constraint->SetVehicleCollisionTester(new JPH::VehicleCollisionTesterRay(PhysicsLayers::MOVING));
      break;
    case VehicleComponent::CollisionMode::SphereCast:
      constraint->SetVehicleCollisionTester(
        new JPH::VehicleCollisionTesterCastSphere(PhysicsLayers::MOVING, 0.5f * settings.mWheels[0]->mWidth)
      );
      break;
    case VehicleComponent::CollisionMode::CylinderCast:
      constraint->SetVehicleCollisionTester(new JPH::VehicleCollisionTesterCastCylinder(PhysicsLayers::MOVING));
      break;
  }

  // The system takes ownership through its own reference, and the constraint doubles as the step
  // listener that runs the wheel simulation.
  self.physics_system->AddConstraint(constraint);
  self.physics_system->AddStepListener(constraint);

  component.runtime_constraint = constraint;
}

auto Scene::destroy_vehicle(this Scene& self, VehicleComponent& component) -> void {
  ZoneScoped;

  if (!component.runtime_constraint) {
    return;
  }

  auto* constraint = static_cast<JPH::VehicleConstraint*>(component.runtime_constraint);

  // Step listener first: it must not outlive its place in the constraint list.
  self.physics_system->RemoveStepListener(constraint);
  self.physics_system->RemoveConstraint(constraint);

  component.runtime_constraint = nullptr;
}

auto Scene::render(
  this Scene& self,
  gir::Module& module,
  gir::ValueId target,
  glm::ivec2 viewport_origin,
  glm::ivec2 viewport_size,
  glm::ivec2 surface_size,
  bool keyboard_focused
) -> option<RenderedView> {
  ZoneScoped;

  auto ri = self.get_renderer_instance();
  OX_CHECK_NULL(ri);

  if (self.rml_view) {
    OX_CHECK_GT(viewport_size.x, 0, "viewport_size.x is not set");
    OX_CHECK_GT(viewport_size.y, 0, "viewport_size.y is not set");
    OX_CHECK_GT(surface_size.x, 0, "surface_size.x is not set");
    OX_CHECK_GT(surface_size.y, 0, "surface_size.y is not set");

    // Picked up by the next runtime_update, which is where the geometry is actually collected.
    self.rml_surface_size = surface_size;
    self.rml_view->set_viewport(viewport_origin, viewport_size, keyboard_focused);
  }

  const auto target_extent = module.image_info(target).extent;
  self.for_each_script([&self, target_extent](SceneScript& script) { script.on_scene_render(&self, target_extent); });

  // built here rather than in `runtime_update`, so a scene that ticks without rendering prepares nothing
  self.prepare_render();
  auto view = ri->render(module, target, viewport_origin, viewport_size);

  self.dirty_transforms.clear();
  self.dirty_mesh_instances.clear();
  self.removed_mesh_bounds.clear();
  self.changed_mesh_instance_indices.clear();
  self.is_gpu_meshes_changed = false;
  self.meshes_dirty = false;

  return view;
}

auto Scene::render_ui(this Scene& self, gir::Module& module, gir::ValueId target) -> void {
  ZoneScoped;

  if (self.rml_view) {
    self.rml_view->render(module, target);
  }
}

auto Scene::get_rml_context(this const Scene& self) -> Rml::Context* {
  return self.rml_view ? self.rml_view->context() : nullptr;
}

auto Scene::get_rml_context_name(this const Scene& self) -> std::string_view {
  ZoneScoped;

  return self.rml_view ? self.rml_view->name() : std::string_view{};
}

auto Scene::set_rml_accepts_mouse(this const Scene& self, bool accepts_mouse) -> void {
  if (self.rml_view) {
    self.rml_view->accepts_mouse = accepts_mouse;
  }
}

auto Scene::set_rml_accepts_keyboard(this const Scene& self, bool accepts_keyboard) -> void {
  if (self.rml_view) {
    self.rml_view->accepts_keyboard = accepts_keyboard;
  }
}

auto Scene::set_rml_dpi_ratio(this const Scene& self, f32 ratio) -> void {
  ZoneScoped;

  if (self.rml_view) {
    self.rml_view->set_dpi_ratio(ratio);
  }
}

auto Scene::clear_rml_dpi_ratio_override(this const Scene& self) -> void {
  ZoneScoped;

  if (self.rml_view) {
    self.rml_view->clear_dpi_ratio_override();
  }
}

template <typename JsonValue>
auto Scene::deserialize_component(
  Scene& self, flecs::entity e, flecs::entity component, JsonValue json, std::vector<UUID>& requested_assets
) -> void {
  ZoneScoped;

  // Observers must not fill in defaults for fields this is about to write.
  const auto was_deserializing = std::exchange(self.deserializing_entity, true);
  e.add(component);
  auto* data = e.get_mut(component);
  auto deserializer = JsonEntityDeserializer(self.world, std::move(json));
  deserializer.entity_id = e.id();
  deserializer.component_id = component.id();
  deserializer.component_data = static_cast<const u8*>(data);
  deserializer.serialize(component, data);
  requested_assets.insert_range(requested_assets.end(), std::move(deserializer.requested_assets));
  self.pending_asset_refs.insert_range(self.pending_asset_refs.end(), std::move(deserializer.pending_asset_refs));
  self.deserializing_entity = was_deserializing;
  e.modified(component);
}

auto Scene::entity_to_json(JsonWriter& writer, flecs::entity e) -> void {
  ZoneScoped;

  auto world = e.world();
  writer.begin_obj();
  writer["name"] = e.name();
  writer["tags"].begin_array();
  auto components = std::vector<flecs::entity>{};
  e.each([&](flecs::id component_id) {
    if (!component_id.is_entity() || component_id == world.id<UnresolvedComponents>()) {
      return;
    }

    auto ty = component_id.entity();
    if (ty.has<flecs::Component>()) {
      components.push_back(ty);
    } else {
      writer << ty.path();
    }
  });
  writer.end_array();

  writer["components"].begin_array();
  for (auto& component : components) {
    auto* component_data = e.get_mut(component.id());

    writer.begin_obj();
    writer.key(component.path().c_str());
    writer.begin_obj();
    auto serializer = JsonEntitySerializer(world, writer);
    serializer.serialize(component, component_data);
    writer.end_obj();
    writer.end_obj();
  }

  if (const auto* unresolved = e.try_get<UnresolvedComponents>()) {
    for (const auto& component : unresolved->components) {
      // defined and set on the entity since, which is newer than what the file said
      if (const auto component_id = world.lookup(component.name.c_str()); component_id && e.has(component_id)) {
        continue;
      }

      auto content = simdjson::padded_string(component.json);
      auto parser = simdjson::ondemand::parser{};
      auto doc = parser.iterate(content);
      auto value = doc.get_value();
      if (value.error()) {
        continue;
      }

      writer.begin_obj();
      writer.key(component.name);
      copy_json_value(writer, value.value_unsafe());
      writer.end_obj();
    }
  }
  writer.end_array();

  writer["children"].begin_array();
  e.children([&writer](flecs::entity c) { entity_to_json(writer, c); });
  writer.end_array();

  writer.end_obj();
}

auto Scene::json_to_entity(
  Scene& self,
  flecs::entity root,
  simdjson::ondemand::value& json,
  std::vector<UUID>& requested_assets,
  std::string_view name_override
) -> flecs::entity {
  ZoneScoped;
  memory::ScopedStack stack;

  const auto& world = self.world;

  auto entity_name_json = json["name"];
  if (entity_name_json.error()) {
    OX_LOG_ERROR("Entities must have names!");
    return flecs::entity::null();
  }

  const auto entity_name = std::string(
    name_override.empty() ? entity_name_json.get_string().value_unsafe() : name_override
  );

  // named only once it sits in its final scope: `world.entity(name)` resolves at the root, so a child
  // sharing a root entity's name would get that entity back and reparent it
  auto e = self.create_entity();
  if (root != flecs::entity::null())
    e.child_of(root);

  if (!entity_name.empty()) {
    const auto name_taken = root != flecs::entity::null() ? root.lookup(entity_name.c_str()) != 0
                                                          : world.lookup(entity_name.c_str()) != 0;
    e.set_name(name_taken ? self.safe_entity_name(entity_name, root).c_str() : entity_name.c_str());
  }

  auto entity_tags_json = json["tags"];
  for (auto entity_tag : entity_tags_json.get_array()) {
    auto tag = world.component(stack.null_terminate(entity_tag.get_string().value_unsafe()).data());
    e.add(tag);
  }

  auto components_json = json["components"];
  for (auto component_json : components_json.get_array()) {
    auto component_obj_json = component_json.get_object();
    for (auto field_json : component_obj_json) {
      auto component_name_json = field_json.unescaped_key();
      if (component_name_json.error()) {
        OX_LOG_ERROR("Entity '{}' has corrupt components JSON array.", e.name().c_str());
        return flecs::entity::null();
      }

      const auto* component_name = stack.null_terminate_cstr(component_name_json.value_unsafe());
      auto component_id = world.lookup(component_name);
      if (!component_id || !self.component_db.is_component_known(component_id)) {
        auto raw_component = field_json.value().raw_json();
        if (raw_component.error()) {
          OX_LOG_ERROR("Entity '{}' has corrupt components JSON array.", e.name().c_str());
          return flecs::entity::null();
        }

        OX_LOG_WARN(
          "Entity '{}' has component '{}' that nothing defines, it's kept as written",
          e.name().c_str(),
          component_name
        );
        e.ensure<UnresolvedComponents>().components.push_back(
          {.name = std::string(component_name), .json = std::string(raw_component.value_unsafe())}
        );
        continue;
      }

      deserialize_component(self, e, component_id, field_json.value().value_unsafe(), requested_assets);
    }
  }

  // Components are notified one at a time in JSON order, so an observer keyed on a pair such as
  // (TransformComponent, MeshComponent) never sees both terms: the transform is notified before the
  // mesh exists, and notifying the mesh does not re-trigger it. Re-notify once the whole set is in
  // place, the same way create_model_entity does after setting its components.
  if (e.has<TransformComponent>()) {
    e.modified<TransformComponent>();
  }

  auto children_json = json["children"];
  for (auto children : children_json.get_array()) {
    if (children.error()) {
      continue;
    }

    if (json_to_entity(self, e, children.value_unsafe(), requested_assets) == flecs::entity::null()) {
      return flecs::entity::null();
    }
  }

  return e;
}

static auto is_data_component(flecs::entity component) -> bool {
  const auto* info = component.try_get<flecs::Component>();
  return info && info->size > 0;
}

auto Scene::component_to_json(flecs::entity e, flecs::entity component) -> std::string {
  ZoneScoped;

  auto world = e.world();
  auto writer = JsonWriter{};
  writer.begin_obj();
  if (is_data_component(component)) {
    if (auto* data = e.try_get_mut(component.id())) {
      auto serializer = JsonEntitySerializer(world, writer);
      serializer.serialize(component, data);
    }
  }

  writer.end_obj();
  return writer.stream.str();
}

auto Scene::json_to_component(this Scene& self, flecs::entity e, flecs::entity component, std::string_view json)
  -> bool {
  ZoneScoped;

  if (!is_data_component(component)) {
    e.add(component);
    return true;
  }

  auto content = simdjson::padded_string(json);
  auto parser = simdjson::ondemand::parser{};
  auto doc = parser.iterate(content);
  auto value = doc.get_value();
  if (value.error()) {
    OX_LOG_ERROR("Couldn't parse component '{}': {}", component.name().c_str(), simdjson::error_message(value.error()));
    return false;
  }

  auto requested_assets = std::vector<UUID>{};
  deserialize_component(self, e, component, value.value_unsafe(), requested_assets);

  // pair observers such as (TransformComponent, MeshComponent) only fire on the transform, see json_to_entity
  if (component.id() != self.world.id<TransformComponent>() && e.has<TransformComponent>()) {
    e.modified<TransformComponent>();
  }

  self.load_requested_assets(requested_assets);
  return true;
}

auto Scene::to_json(this const Scene& self) -> JsonWriter {
  JsonWriter writer{};

  writer.begin_obj();

  writer["name"] = self.scene_name;
  writer["mesh_numbering"] = SCENE_MESH_NUMBERING;

  self.renderer_cvar.to_json(writer);

  writer["scripts"].begin_array();
  for (const auto& [key, _] : self.scripts) {
    writer.begin_obj();
    writer["type"] = key.type_name;
    writer.end_obj();
  }
  writer.end_array();

  writer["entities"].begin_array();
  const auto q = self.world.query_builder().with<TransformComponent>().build();
  q.each([&writer](flecs::entity e) {
    if (e.parent() == flecs::entity::null() && !e.has<Hidden>()) {
      entity_to_json(writer, e);
    }
  });
  writer.end_array();

  writer.end_obj();

  return writer;
}

auto Scene::copy(const std::shared_ptr<Scene>& src_scene) -> std::shared_ptr<Scene> {
  ZoneScoped;

  // Copies the world but not the renderer instance.

  auto new_name = fmt::format("{}_copy", src_scene->scene_name);
  std::shared_ptr<Scene> new_scene = std::make_shared<Scene>(new_name);

  auto writer = src_scene->to_json();
  new_scene->from_json(writer.stream.str());
  new_scene->scene_name = new_name;
  new_scene->meshes_dirty = true;

  // Brush strokes live only in the terrain's GPU edit maps, which the scene JSON does not carry, so
  // the copy would otherwise come up as the freshly generated terrain. `bake_terrain` reuses this
  // instance and `Terrain::create` carries the edits across.
  if (src_scene->terrain != nullptr && !src_scene->terrain->edits_uninitialized) {
    new_scene->terrain = std::make_unique<Terrain>();
    new_scene->terrain->clone_edits_from(*src_scene->terrain, App::get_rendercontext());
  }

  OX_LOG_TRACE("Copied scene {} to {}", src_scene->scene_name, new_scene->scene_name);

  return new_scene;
}

auto Scene::from_json(this Scene& self, const std::string& json) -> bool {
  auto content = simdjson::padded_string(json);
  simdjson::ondemand::parser parser;
  auto doc = parser.iterate(content);
  if (doc.error()) {
    OX_LOG_ERROR("Failed to parse scene! {}", simdjson::error_message(doc.error()));
    return false;
  }

  auto name_json = doc["name"];
  if (name_json.error()) {
    OX_LOG_ERROR("Scenes must have names!");
    return false;
  }

  self.scene_name = name_json.get_string().value_unsafe();

  auto config_json = doc["config"];
  if (!config_json.error()) {
    self.renderer_cvar.from_json(config_json.value());
  }

  // only for this load: `load_requested_assets` also runs for duplicates and copies, whose JSON is current
  auto mesh_numbering = doc["mesh_numbering"].get_uint64();
  self.legacy_mesh_numbering = mesh_numbering.error() || mesh_numbering.value_unsafe() < SCENE_MESH_NUMBERING;
  OX_DEFER(&) { self.legacy_mesh_numbering = false; };

  auto& asset_man = App::mod<AssetManager>();

  std::vector<UUID> requested_assets = {};

  std::vector<ScriptKey> requested_scripts = {};
  auto scripts_array = doc["scripts"];
  if (!scripts_array.error()) {
    for (auto script_json : scripts_array.get_array()) {
      auto script_obj = script_json.value_unsafe();
      if (auto type_str = script_obj["type"].get_string(); !type_str.error()) {
        requested_scripts.push_back({.type_name = std::string(type_str.value_unsafe())});
      } else if (auto uuid_str = script_obj["uuid"].get_string(); !uuid_str.error()) {
        OX_LOG_WARN(
          "Skipping script {} in scene {}, Lua scene scripts were removed",
          uuid_str.value_unsafe(),
          self.scene_name
        );
      }
    }
  } else {
    OX_LOG_ERROR("No scripts field found in scene!");
  }

  // on_add callback of scripts should be called before entities are deserialized.
  for (const auto& script : requested_scripts) {
    auto result = self.add_script_type(script.type_name);
    if (!result) {
      OX_LOG_ERROR("{}", result.error());
    }
  }

  auto entities_array = doc["entities"];
  if (!entities_array.error()) {
    for (auto entity_json : entities_array.get_array()) {
      if (
        Scene::json_to_entity(self, flecs::entity::null(), entity_json.value_unsafe(), requested_assets) ==
        flecs::entity::null()
      ) {
        return false;
      }
    }
  } else {
    OX_LOG_ERROR("No entities field found in scene!");
    return false;
  }

  OX_LOG_INFO("Loading scene {} with {} assets...", self.scene_name, requested_assets.size());
  self.load_requested_assets(requested_assets);

  return true;
}

auto Scene::load_requested_assets(this Scene& self, std::span<const UUID> requested_assets) -> void {
  ZoneScoped;

  auto& asset_man = App::mod<AssetManager>();

  // skeletons and clips materialize by loading the model they were imported from, which a request
  // ahead of the model would do only to drop it again, so they wait until the models are in and
  // then just take a ref
  auto deferred = ankerl::svector<UUID, 8>();

  for (const auto& asset_uuid : requested_assets) {
    // Snapshot the type and release the read guard before load_asset(),
    // which re-lock the registry.
    auto type = option<AssetType>(nullopt);
    if (auto asset = asset_man.get_asset(asset_uuid)) {
      type = asset->type;
    }

    if (!type.has_value()) {
      // Not an imported/physical asset
      // Most likely was created on runtime and never written to a file, these should never exist.
      // Otherwise component will be left with an unloaded asset.
      OX_LOG_WARN("Ghost asset found! {}", asset_uuid.str());
    } else if (*type == AssetType::Skeleton || *type == AssetType::Animation) {
      deferred.emplace_back(asset_uuid);
    } else {
      asset_man.load_asset(asset_uuid);
    }
  }

  for (const auto& asset_uuid : deferred) {
    asset_man.load_asset(asset_uuid);
  }

  // each handle field the loader named takes over the reference its uuid's load took above, or the
  // reference goes back when the field is gone or was written again since
  const auto pending_asset_refs = std::exchange(self.pending_asset_refs, {});
  for (usize i = 0; i < pending_asset_refs.size(); i++) {
    const auto& pending = pending_asset_refs[i];
    auto entity = flecs::entity(self.world, pending.entity);
    const auto is_present = entity.is_alive() && entity.has(pending.component);
    auto* data = is_present ? static_cast<u8*>(entity.get_mut(pending.component)) : nullptr;
    auto* field = data != nullptr ? reinterpret_cast<AssetRef*>(data + pending.offset) : nullptr;
    if (field == nullptr || field->uuid() != pending.uuid || field->is_loaded()) {
      asset_man.unload_asset(pending.uuid);
    } else {
      field->take_over(pending.uuid);
    }

    // observers on the component saw its fields before their assets were in. A component's fields are
    // queued together, so it is notified once, after the last of them
    const auto is_last_of_component = i + 1 == pending_asset_refs.size() ||
                                      pending_asset_refs[i + 1].entity != pending.entity ||
                                      pending_asset_refs[i + 1].component != pending.component;
    if (is_present && is_last_of_component) {
      entity.modified(pending.component);
    }
  }

  // a scene saved before models shared one mesh among their nodes names meshes by the old per-node
  // numbering. Its models are in now, so map each index, reattaching any mesh that already went up
  if (self.legacy_mesh_numbering) {
    self.world.query_builder<MeshComponent>().build().each([&self, &asset_man](flecs::entity e, MeshComponent& mc) {
      if (!mc.model_uuid) {
        return;
      }

      auto mesh_index = mc.mesh_index;
      if (
        auto model = asset_man.get_model(mc.model_uuid.uuid()); model && mesh_index < model->legacy_mesh_indices.size()
      ) {
        mesh_index = model->legacy_mesh_indices[mesh_index];
      }

      if (mesh_index == mc.mesh_index) {
        return;
      }

      mc.mesh_index = mesh_index;
      if (self.entity_to_mesh_instance_map.contains(e)) {
        self.attach_mesh(e, mc.model_uuid.uuid(), mc.mesh_index, mc.material_uuid.uuid(), mc.cast_shadows);
      }
    });
  }

  // Assets are only requested after every entity exists, so meshes whose model was still unloaded
  // when their component was set could not be attached. Attach them now that the models are in.
  self.world.query_builder<MeshComponent>().build().each([&self](flecs::entity e, MeshComponent& mc) {
    if (mc.model_uuid && !self.entity_to_mesh_instance_map.contains(e)) {
      self.attach_mesh(e, mc.model_uuid.uuid(), mc.mesh_index, mc.material_uuid.uuid(), mc.cast_shadows);
    }
  });

  // For the same reason an animator resolves its skeleton by dereferencing the clip asset, which
  // was still unloaded when the component was set, so it came up skeleton-less and skinned nothing.
  // Runs after the meshes so `relink_skinned_meshes` has instances to stamp.
  self.world.query_builder<AnimatorComponent>().build().each([&self](flecs::entity e, AnimatorComponent&) {
    self.attach_animator(e);
    self.relink_skinned_meshes(e);
  });

  // a cinematic names its targets by entity path, so binding could not have resolved anything while
  // the hierarchy was still being built. Binding here also snapshots the authored values that
  // `restore_on_stop` puts back.
  self.world.query_builder<CinematicPlayerComponent>().build().each(
    [&self](flecs::entity e, CinematicPlayerComponent&) {
      self.attach_cinematic(e);
      self.rebind_cinematic(e);
    }
  );
}

auto Scene::duplicate_entity(this Scene& self, flecs::entity entity) -> flecs::entity {
  ZoneScoped;

  // a round trip through the scene format copies the whole subtree and reports every asset uuid in
  // it, which a raw flecs clone does neither of
  JsonWriter writer{};
  writer.begin_obj();
  writer["entities"].begin_array();
  Scene::entity_to_json(writer, entity);
  writer.end_array();
  writer.end_obj();

  const auto content = simdjson::padded_string(writer.stream.str());
  auto parser = simdjson::ondemand::parser{};
  auto doc = parser.iterate(content);

  const auto parent = entity.parent();
  const auto clone_name = self.safe_entity_name(fmt::format("{}_clone", entity.name().c_str()), parent);

  auto clone = flecs::entity::null();
  auto requested_assets = std::vector<UUID>{};
  for (auto entity_json : doc["entities"].get_array()) {
    clone = Scene::json_to_entity(self, parent, entity_json.value_unsafe(), requested_assets, clone_name);
  }

  self.load_requested_assets(requested_assets);

  return clone;
}

auto Scene::save_to_file(this const Scene& self, const std::filesystem::path& path) -> bool {
  ZoneScoped;

  auto writer = self.to_json();

  std::ofstream filestream(path);
  filestream << writer.stream.rdbuf();

  OX_LOG_INFO("Saved scene: {} to {}.", self.scene_name, path);

  return true;
}

auto Scene::load_from_file(this Scene& self, const std::filesystem::path& path) -> bool {
  ZoneScoped;

  const auto json = read_scene_json(path);
  if (!json.has_value()) {
    return false;
  }

  return self.from_json(json.value());
}

auto Scene::load_from_asset(this Scene& self, const UUID& uuid) -> bool {
  ZoneScoped;

  auto path = std::filesystem::path{};
  {
    // only the path is wanted, so no reference is taken: the scene owns refs on what it names, not on its own file
    auto asset = App::mod<AssetManager>().get_asset(uuid);
    if (!asset || asset->type != AssetType::Scene) {
      OX_LOG_ERROR("{} is not a scene asset.", uuid.str());
      return false;
    }

    path = App::get_vfs().to_physical(asset->path);
  }

  // its pack once cooked, or the editor's JSON when the cook failed on it
  return self.load_from_file(path);
}
} // namespace ox
