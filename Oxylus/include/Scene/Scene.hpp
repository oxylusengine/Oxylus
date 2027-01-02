#pragma once

#include "Memory/SlotMap.hpp"

// clang-format off
#include <Jolt/Jolt.h>
#include <Jolt/Core/Core.h>
#include <Jolt/Physics/Body/Body.h>
#include <Jolt/Physics/Collision/ContactListener.h>
#include <Jolt/Physics/Collision/CollisionCollectorImpl.h>
#include <Jolt/Physics/PhysicsSystem.h>
// clang-format on

#include <expected>
#include <mutex>
#include <simdjson.h>
#include <span>
#include <vector>

#include "Animation/Pose.hpp"
#include "Animation/PoseTaskSystem.hpp"
#include "Asset/Model.hpp"
#include "Asset/ParticleSystem.hpp"
#include "Cinematic/Fwd.hpp"
#include "Core/UUID.hpp"
#include "Physics/PhysicsInterfaces.hpp"
#include "Render/DebugRenderer.hpp"
#include "Render/RendererCVar.hpp"
#include "Render/RendererInstance.hpp"
#include "Scene/Components.hpp"
#include "Scene/SceneGPU.hpp"
#include "Scene/Terrain.hpp"
#include "Scripting/SceneScript.hpp"
#include "Utils/Timestep.hpp"

namespace Rml {
class Context;
}

template <>
struct ankerl::unordered_dense::hash<flecs::id> {
  using is_avalanching = void;
  u64 operator()(const flecs::id& v) const noexcept {
    return ankerl::unordered_dense::detail::wyhash::hash(&v, sizeof(flecs::id));
  }
};

template <>
struct ankerl::unordered_dense::hash<flecs::entity> {
  using is_avalanching = void;
  u64 operator()(const flecs::entity& v) const noexcept {
    return ankerl::unordered_dense::detail::wyhash::hash(&v, sizeof(flecs::entity));
  }
};

namespace ox {
struct JsonWriter;
struct ComponentRegistry;
class RmlView;

constexpr static f32 MAX_RAY_DISTANCE = 100'000.0f;

struct RayHit {
  flecs::entity_t entity = 0;
  glm::vec3 point = {};
  glm::vec3 normal = {};
  f32 distance = 0.0f;
};

struct ComponentDB {
  std::vector<flecs::id> components = {};
  std::vector<flecs::entity> imported_modules = {};

  auto import_module(this ComponentDB&, flecs::entity module) -> void;
  auto is_component_known(this ComponentDB&, flecs::id component_id) -> bool;
  auto get_components(this ComponentDB&) -> std::span<flecs::id>;
};

enum class ComponentFieldType : u8 {
  F32,
  F64,
  I8,
  I16,
  I32,
  I64,
  U8,
  U16,
  U32,
  U64,
  Bool,
  String,
  Vec2,
  Vec3,
  Vec4,
  Quat,
};

struct ComponentField {
  std::string_view name = {};
  ComponentFieldType type = ComponentFieldType::F32;
};

// a component a script defines at runtime. Registering it in `component_db` is what makes serialization and the
// inspector see it, and defining one that already exists keeps its members, so data survives a script reload
auto define_component(
  flecs::world& world, ComponentDB* component_db, std::string_view name, std::span<const ComponentField> fields
) -> flecs::entity;

// an asset handle field the scene loader wrote by uuid alone. `load_requested_assets` loads every
// requested uuid in its own order, models before their skeletons and clips, and then each of these
// takes over the reference its load took. Entities and components by id, because storage moves
struct PendingAssetRef {
  flecs::entity_t entity = 0;
  flecs::entity_t component = 0;
  u32 offset = 0;
  UUID uuid = {};
};

// everything a pose is computed from, so an instance whose inputs did not change keeps last frame's pose
struct AnimationEvaluation {
  f32 current_time = 0.0f;
  f32 fade_from_time = 0.0f;
  f32 fade_weight = 0.0f;
  f32 influence_radius = 0.0f;
  u32 bone_offset = 0;
  bool has_clip = false;
  bool has_fade = false;

  auto operator==(const AnimationEvaluation&) const -> bool = default;
};

// kept out of AnimatorComponent so the component stays small, serializable and reflection-friendly
struct AnimationInstance {
  AssetHandle<Skeleton> skeleton = {};
  AssetHandle<AnimationClip> clip = {};
  // the outgoing clip of a crossfade, held so it stays loaded until the fade ends
  AssetHandle<AnimationClip> fade_from_clip = {};

  f32 current_time = 0.0f;
  f32 fade_from_time = 0.0f;
  f32 fade_elapsed = 0.0f;
  f32 fade_duration = 0.0f;

  Pose pose = {};
  PoseTaskSystem task_system = {};

  u32 bone_offset = 0;
  u32 bone_count = 0;
  // Model::max_bone_influence_radius of whatever skinned mesh linked to this animator
  f32 influence_radius = 0.0f;
  // model-space and conservative: bone positions inflated by the widest bone influence
  GPU::MeshBounds bounds = {};
  // of the pose its meshes were last drawn in, empty until they were in any but the one they were made in
  option<GPU::MeshBounds> drawn_bounds = nullopt;
  // its bones in `Scene::drawn_skinning_transforms`, none before the first time they were drawn
  u32 drawn_bone_offset = 0;
  u32 drawn_bone_count = 0;
  // advanced since the last prepare_render, so anything skinned from it has to be re-uploaded and
  // re-skinned
  bool advanced = false;
  // something other than the clock changed the pose, so it has to be pushed once more even though
  // the clip is not running
  bool pose_dirty = true;
  bool was_advancing = false;
  AnimationEvaluation evaluation = {};
  bool is_evaluated = false;
};

// one per property track, resolved once so a per-frame write is a memcpy at a known offset rather
// than another reflection walk
struct BoundProperty {
  flecs::entity target = {};
  flecs::entity_t component = 0;
  u32 offset = 0;
  CinematicValueKind kind = CinematicValueKind::Float;
  CinematicStorage storage = {};
  glm::vec4 restore_value = {};
  bool valid = false;
};

// what a camera track's entity looked like before anything was written to it
struct BoundCameraPose {
  glm::vec3 position = {};
  glm::quat rotation = glm::quat::wxyz(1.0f, 0.0f, 0.0f, 0.0f);
  f32 fov = 0.0f;
  bool has_transform = false;
  bool has_fov = false;
};

// kept off CinematicPlayerComponent for the same reason AnimationInstance is: variable length and
// nothing here is reflectable
struct CinematicInstance {
  UUID cinematic_uuid = {};
  // what `cinematic_uuid` resolves to, refreshed from the player's handle every tick, so a handle the
  // scene loader resolves late is picked up and nothing goes through the registry per frame
  CinematicID cinematic_id = CinematicID::Invalid;
  f32 current_time = 0.0f;
  bool bound = false;
  bool was_playing = false;
  // a scrub or a freshly bound asset has to be applied even though the clock did not move
  bool seek_pending = true;
  std::vector<BoundProperty> bound_properties = {};
  std::vector<flecs::entity> bound_cameras = {};
  // parallel to `bound_cameras`
  std::vector<BoundCameraPose> camera_restore_poses = {};
  // concatenated, Cinematic::ARC_LUT_SIZE entries per camera track
  std::vector<f32> arc_luts = {};
};

enum class SceneID : u64 { Invalid = std::numeric_limits<u64>::max() };
class Scene {
public:
  // where a unique mesh came from, so its BLAS address can be re-read without a full rebuild
  struct GPUMeshSource {
    ModelID model_id = ModelID::Invalid;
    u32 mesh_node_index = 0;
    // the length of the visibility range each of its instances reserved
    u32 lod0_meshlet_count = 0;
  };

  std::string scene_name = "Untitled";

  bool tearing_down = false;

  flecs::world world;
  ComponentDB component_db = {};

  // what the last runtime_update advanced gameplay by, 0 while the gameplay phases are disabled
  f32 last_step_delta = 0.0f;
  f32 physics_interval = 1.f / 60.f; // the tick source is built from it at init, changing it later desyncs the step

  std::vector<GPU::TransformID> dirty_transforms = {};
  // `previous_world` is only corrected after the renderer has already uploaded, so the corrected
  // value has to be re-uploaded the frame after a transform goes dirty. Without this a transform
  // that moves once and is never touched again keeps moving on the GPU forever.
  std::vector<GPU::TransformID> previously_dirty_transforms = {};
  std::vector<flecs::entity_t> pending_transform_entities = {};
  std::vector<MeshInstanceID> dirty_mesh_instances = {};
  // last world boxes of shadow casters removed since the previous render, their shadow pages have to
  // be invalidated since no instance buffer holds them anymore
  std::vector<GPU::MeshBounds> removed_mesh_bounds = {};
  SlotMap<GPU::Transforms, GPU::TransformID> transforms = {};
  ankerl::unordered_dense::map<flecs::entity, GPU::TransformID> entity_transforms_map = {};
  ankerl::unordered_dense::map<u32, flecs::entity> transform_index_entities_map = {};

  bool input_focused = true;

  RendererCVar renderer_cvar = {};
  DebugRenderer debug_renderer = {};

  SlotMap<MeshInstance, MeshInstanceID> mesh_instances = {};
  ankerl::unordered_dense::map<flecs::entity, MeshInstanceID> entity_to_mesh_instance_map = {};

  SlotMap<AnimationInstance, AnimationInstanceID> animation_instances = {};
  ankerl::unordered_dense::map<flecs::entity, AnimationInstanceID> entity_to_animation_instance_map = {};
  std::vector<GPU::SkinningTransform> skinning_transforms = {};
  // what they were in the last frame that was drawn, and where. Motion vectors start there
  std::vector<GPU::SkinningTransform> drawn_skinning_transforms = {};
  // the instances whose pose changes this frame, kept to reuse its storage
  std::vector<AnimationInstance*> animation_evaluation_queue = {};
  u32 skinned_vertex_total = 0;

  // rebuilt when `meshes_dirty`, otherwise static instances are appended and swap-removed in place.
  // Skinned entries are patched in place every frame
  std::vector<GPU::Mesh> gpu_meshes = {};
  std::vector<GPUMeshSource> gpu_mesh_sources = {};
  // parallel to `gpu_meshes`, and unlike the rest of these it is refreshed every frame
  std::vector<GPU::MeshInstance> gpu_mesh_instances = {};
  // `mesh_instances` slot index to its entry in `gpu_mesh_instances`, ~0 for a free slot
  std::vector<u32> gpu_mesh_instance_index_by_slot = {};
  // the reverse, parallel to `gpu_mesh_instances`
  std::vector<u32> gpu_mesh_instance_slot_by_index = {};
  // kept between rebuilds so an added instance finds its mesh's entry
  ankerl::unordered_dense::map<std::pair<UUID, usize>, u32> gpu_mesh_index_by_source = {};
  // instance changes since the tables were last brought up to date
  std::vector<u32> removed_mesh_instance_slots = {};
  std::vector<MeshInstanceID> added_mesh_instances = {};
  // entries changed in place that no submitted frame has uploaded yet
  std::vector<u32> changed_mesh_instance_indices = {};
  bool is_gpu_meshes_changed = false;
  // visibility ranges of removed instances, a rebuild packs them away
  u32 unused_meshlet_instance_count = 0;
  std::vector<SkinnedMeshInstance> skinned_mesh_instances = {};

  SlotMap<CinematicInstance, CinematicInstanceID> cinematic_instances = {};
  ankerl::unordered_dense::map<flecs::entity, CinematicInstanceID> entity_to_cinematic_instance_map = {};

  SlotMap<ParticleEmitterState, ParticleEmitterID> particle_emitters = {};
  ankerl::unordered_dense::map<flecs::entity, ParticleEmitterID> entity_particle_emitters_map = {};

  std::unique_ptr<Terrain> terrain = nullptr;
  flecs::entity terrain_entity = {};
  bool terrain_dirty = false;
  // what the terrain bakes its edits from. The TerrainComponent's handle holds the reference
  UUID terrain_edits_ref = {};
  // runtime state a script sets, never saved with the scene
  std::vector<TerrainWaypoint> terrain_track = {};
  f32 terrain_track_smoothing = 0.0f;
  std::vector<TerrainStampDesc> terrain_stamps = {};

  bool meshes_dirty = false;
  u32 gpu_mesh_instance_count = 0;
  u32 max_meshlet_instance_count = 0;

  explicit Scene(const std::string& name = "Untitled");

  ~Scene();

  auto init(this Scene& self, const std::string& name) -> void;

  auto physics_init(this Scene& self) -> void;
  auto physics_deinit(this Scene& self) -> void;

  auto runtime_start(this Scene& self) -> void;
  auto runtime_stop(this Scene& self) -> void;
  auto runtime_update(this Scene& self, const Timestep& delta_time) -> void;

  auto prepare_render(this Scene& self) -> void;

  auto defer_function(this Scene& self, const std::function<void(Scene* scene)>& func) -> void;

  auto disable_phases(const std::vector<flecs::entity_t>& phases) -> void;
  auto enable_all_phases() -> void;

  auto is_running() const -> bool { return running; }

  auto create_entity(const std::string& name = "", bool safe_naming = false) const -> flecs::entity;

  auto create_model_entity(this Scene& self, const UUID& asset_uuid, flecs::entity parent = {}) -> flecs::entity;

  auto create_model_entity_async(this Scene& self, const UUID& asset_uuid) -> void;

  auto create_particle_system_entity(this Scene& self, const UUID& asset_uuid) -> flecs::entity;

  auto attach_mesh(
    this Scene& self,
    flecs::entity entity,
    const UUID& model_uuid,
    usize mesh_index,
    const UUID& material_uuid = {},
    bool cast_shadows = true
  ) -> bool;
  auto detach_mesh(this Scene& self, flecs::entity entity) -> bool;

  auto attach_animator(this Scene& self, flecs::entity entity) -> bool;
  auto detach_animator(this Scene& self, flecs::entity entity) -> bool;
  static auto find_animator_entity(flecs::entity entity) -> flecs::entity;
  // needed because a mesh entity can be created before the animator it belongs to
  auto relink_skinned_meshes(this Scene& self, flecs::entity animator) -> void;
  // `node` walks the subtree while `animator` stays put, so a mesh nested several levels down is
  // still stamped with the animator rather than with its own parent
  auto relink_skinned_meshes_under(this Scene& self, flecs::entity animator, flecs::entity node) -> void;
  auto update_animations(this Scene& self, f32 delta_time) -> void;
  auto end_animation_fade(this Scene& self, AnimationInstance& instance) -> void;

  // --- Cinematics ---
  auto attach_cinematic(this Scene& self, flecs::entity entity) -> bool;
  auto detach_cinematic(this Scene& self, flecs::entity entity) -> bool;
  // re-resolves every track against the live world. Deferred to the first update after a load
  // because a track names its target by entity path, which only resolves once the hierarchy exists.
  auto rebind_cinematic(this Scene& self, flecs::entity entity) -> void;
  auto cinematic_instance(this Scene& self, flecs::entity entity) -> CinematicInstance*;
  auto update_cinematics(this Scene& self, f32 delta_time) -> void;
  auto play_cinematic(this Scene& self, flecs::entity entity) -> void;
  // honours `restore_on_stop`
  auto stop_cinematic(this Scene& self, flecs::entity entity) -> void;
  // puts every member a cinematic has written back to its authored value without stopping it. The
  // editor scrubs the live scene, so this runs before the scene is saved or copied for play
  auto restore_cinematics(this Scene& self) -> void;
  auto seek_cinematic(this Scene& self, flecs::entity entity, f32 time) -> void;
  auto cinematic_time(this Scene& self, flecs::entity entity) -> f32;
  auto cinematic_duration(this Scene& self, flecs::entity entity) -> f32;

  // --- Particles ---
  // Runtime control over an entity's emitter. Stopping only halts spawning; particles already alive
  // keep simulating until their lifetime runs out.
  auto particle_emitter_state(this Scene& self, flecs::entity entity) -> ParticleEmitterState*;
  auto play_particles(this Scene& self, flecs::entity entity) -> void;
  auto stop_particles(this Scene& self, flecs::entity entity) -> void;
  // Rewinds emitter time and clears trigger state, so Once nodes and the duration window fire again.
  // Live particles are untouched.
  auto restart_particles(this Scene& self, flecs::entity entity) -> void;
  auto is_particles_playing(this Scene& self, flecs::entity entity) -> bool;
  // Queues an extra spawn for the next frame. An emitter graph holding a Pulse node receives the
  // count and decides what it means; without one the particles are spawned directly, whether or not
  // the emitter is playing.
  auto emit_particle_burst(this Scene& self, flecs::entity entity, u32 count) -> void;
  auto set_particle_parameter(this Scene& self, flecs::entity entity, u32 index, const glm::vec4& value) -> void;
  // Resolves the name against the asset's parameter list. Returns false when no such parameter exists.
  auto set_particle_parameter(this Scene& self, flecs::entity entity, std::string_view name, const glm::vec4& value)
    -> bool;

  static auto copy(const std::shared_ptr<Scene>& src_scene) -> std::shared_ptr<Scene>;

  static auto get_world_position(flecs::entity entity) -> glm::vec3;
  static auto get_world_transform(flecs::entity entity) -> glm::mat4;
  static auto get_local_transform(flecs::entity entity) -> glm::mat4;

  auto get_entity_transform_id(flecs::entity entity) const -> option<GPU::TransformID>;
  // the transform a mesh entity is actually drawn with, which is not its own when the mesh is
  // skinned: `attach_mesh` binds those to the animator root, and that is the index the visbuffer
  // carries, so anything matching against rendered pixels has to ask for this one
  auto get_mesh_transform_id(this const Scene& self, flecs::entity entity) -> option<GPU::TransformID>;
  auto get_entity_transform(GPU::TransformID transform_id) const -> const GPU::Transforms*;

  // only queues the entity, `resolve_transforms` computes the world matrices of it and its subtree
  auto set_dirty(this Scene& self, flecs::entity entity) -> void;
  auto resolve_transforms(this Scene& self) -> void;
  // the matrix `resolve_transforms` last computed, which `prepare_render` brings up to date
  auto get_resolved_world_transform(this const Scene& self, flecs::entity entity) -> glm::mat4;

  auto safe_entity_name(this const Scene& self, std::string prefix, flecs::entity parent = {}) -> std::string;

  auto define_component(this Scene& self, std::string_view name, std::span<const ComponentField> fields)
    -> flecs::entity;
  auto undefine_component(this Scene& self, flecs::entity component) -> void;

  auto get_scripts(this const Scene& self)
    -> const ankerl::unordered_dense::map<ScriptKey, std::unique_ptr<SceneScript>>&;
  // a script the scene script host creates from its type name
  auto add_script_type(this Scene& self, std::string_view type_name) -> std::expected<void, std::string>;
  auto add_script(this Scene& self, ScriptKey key, std::unique_ptr<SceneScript> script) -> SceneScript*;
  auto remove_script(this Scene& self, const ScriptKey& key) -> void;

  // scenes created after this get the host's runtime, the ones already alive keep what they have
  static auto set_script_host(SceneScriptHost* host) -> void;

  // a C++ game's own components, `bind` is the function ecsgen writes for its OX_COMPONENT structs. Every scene created
  // after this has them, the ones loaded as assets and copied too, and saves them as "::<name>::<Component>". Call it
  // once per name at startup, before the first scene
  static auto add_component_module(std::string name, void (*bind)(ComponentRegistry& registry)) -> void;

  // Physics
  auto get_physics_system(this const Scene& self) -> JPH::PhysicsSystem*;
  // an unbounded or non-positive `max_distance` reaches MAX_RAY_DISTANCE
  auto raycast(
    this const Scene& self,
    glm::vec3 origin,
    glm::vec3 direction,
    f32 max_distance,
    u32 layer_mask = ~0_u32,
    flecs::entity_t ignore_entity = 0
  ) -> option<RayHit>;
  auto on_contact_added(const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold) -> void;
  auto on_contact_persisted(const JPH::Body& body1, const JPH::Body& body2, const JPH::ContactManifold& manifold)
    -> void;
  auto on_contact_removed(const JPH::SubShapeIDPair& sub_shape_pair) -> void;

  // jolt reports these from inside its own body locks, on any thread and from any BodyInterface call, so they are
  // queued and handed to scripts after the next physics step
  auto on_body_activated(this Scene& self, const JPH::BodyID& body_id, JPH::uint64 body_user_data) -> void;
  auto on_body_deactivated(this Scene& self, const JPH::BodyID& body_id, JPH::uint64 body_user_data) -> void;

  // Both read the entity's world transform, so neither takes a TransformComponent: a body on a child
  // entity has to be placed in world space, not at its local offset.
  auto create_rigidbody(this Scene& self, flecs::entity entity, RigidBodyComponent& component) -> void;
  auto create_character_controller(flecs::entity entity, CharacterControllerComponent& component) const -> void;

  auto create_terrain_collision(this Scene& self) -> void;
  auto destroy_terrain_collision(this Scene& self) -> void;
  auto sync_terrain_edits(this Scene& self) -> void;
  auto clear_terrain_edits(this Scene& self) -> void;
  // rebakes the terrain with the track pressed in, an empty track takes it back out
  auto set_terrain_track(this Scene& self, std::span<const TerrainWaypoint> waypoints, f32 smoothing) -> void;
  auto set_terrain_stamps(this Scene& self, std::span<const TerrainStampDesc> stamps) -> void;

  // Needs the chassis rigidbody to exist already, so it runs after create_rigidbody. Wheels are read
  // from child entities carrying VehicleWheelComponent, in hierarchy order.
  auto create_vehicle(this Scene& self, flecs::entity entity, VehicleComponent& component) -> void;
  auto destroy_vehicle(this Scene& self, VehicleComponent& component) -> void;

  // records the scene over the whole of `target`, without its UI. nullopt when there is no camera to look through
  auto render(
    this Scene& self,
    gir::Module& module,
    gir::ValueId target,
    glm::ivec2 viewport_origin,
    glm::ivec2 viewport_size,
    glm::ivec2 surface_size,
    bool keyboard_focused = true
  ) -> option<RenderedView>;
  // the UI over what `render` drew, and over whatever was drawn on top of that
  auto render_ui(this Scene& self, gir::Module& module, gir::ValueId target) -> void;
  auto get_renderer_instance() const -> RendererInstance* { return renderer_instance.get(); }
  auto get_rml_context(this const Scene& self) -> Rml::Context*;
  auto get_rml_context_name(this const Scene& self) -> std::string_view;
  auto set_rml_accepts_mouse(this const Scene& self, bool accepts_mouse) -> void;
  auto set_rml_accepts_keyboard(this const Scene& self, bool accepts_keyboard) -> void;
  auto set_rml_dpi_ratio(this const Scene& self, f32 ratio) -> void;
  auto clear_rml_dpi_ratio_override(this const Scene& self) -> void;

  static auto entity_to_json(JsonWriter& writer, flecs::entity e) -> void;
  static auto json_to_entity(
    Scene& self, //
    flecs::entity root,
    simdjson::ondemand::value& json,
    std::vector<UUID>& requested_assets,
    std::string_view name_override = {}
  ) -> flecs::entity;
  // acquires what json_to_entity collected, which is the ref every asset uuid field owns
  auto load_requested_assets(this Scene& self, std::span<const UUID> requested_assets) -> void;
  // one component's fields as a JSON object, read back by json_to_component
  static auto component_to_json(flecs::entity e, flecs::entity component) -> std::string;
  // adds `component` to `e` with the fields component_to_json wrote and acquires the assets they name
  auto json_to_component(this Scene& self, flecs::entity e, flecs::entity component, std::string_view json) -> bool;
  auto duplicate_entity(this Scene& self, flecs::entity entity) -> flecs::entity;

  auto to_json(this const Scene& self) -> JsonWriter;
  auto from_json(this Scene& self, const std::string& json) -> bool;
  auto save_to_file(this const Scene& self, const std::filesystem::path& path) -> bool;
  // the editor's `.oxscene` or a cooked `.oxpack`, the one place a cooked scene is read
  auto load_from_file(this Scene& self, const std::filesystem::path& path) -> bool;
  // A scene the importer registered, which is all a shipped game has once its sources are cooked: the asset says where
  // the scene's data is. Find the UUID with `AssetManager::find_asset`
  auto load_from_asset(this Scene& self, const UUID& uuid) -> bool;

  auto get_uuid(this const Scene& self) -> const UUID& { return self.uuid; }

private:
  UUID uuid = {};

  struct PendingModelSpawn {
    struct MeshEntity {
      usize mesh_index = 0;
      usize mesh_group_index = 0;
      flecs::entity parent = {};
    };

    UUID model_uuid = {};
    // used when the glTF root node is unnamed, so the entity holding the model's AnimatorComponent
    // is still findable in the hierarchy, and resolved by the caller because spawning runs under a
    // read guard on the model that the asset registry must not be locked from under
    std::string fallback_root_name = {};
    flecs::entity parent = {};
    std::vector<MeshEntity> mesh_entities = {};
    bool hierarchy_spawned = false;
  };

  std::vector<PendingModelSpawn> pending_model_spawns = {};

  bool running = false;
  bool deserializing_entity = false;
  // set by `from_json` for a scene saved before models shared one mesh among the nodes that use it, so
  // `load_requested_assets` maps each MeshComponent's index through its model's `legacy_mesh_indices`
  bool legacy_mesh_numbering = false;

  std::vector<PendingAssetRef> pending_asset_refs = {};

  // JsonValue is simdjson::ondemand::value
  template <typename JsonValue>
  static auto deserialize_component(
    Scene& self, flecs::entity e, flecs::entity component, JsonValue json, std::vector<UUID>& requested_assets
  ) -> void;

  std::vector<std::function<void(Scene* scene)>> deferred_functions_ = {};

  // owned per scene, not borrowed from the asset: a shared instance means two scenes share one environment
  ankerl::unordered_dense::map<ScriptKey, std::unique_ptr<SceneScript>> scripts = {};
  // the script host's, neither serialized nor removable, so it is kept out of `scripts`
  std::unique_ptr<SceneScript> script_runtime = nullptr;

  template <typename F>
  auto for_each_script(this Scene& self, F&& f) -> void {
    if (self.script_runtime) {
      f(*self.script_runtime);
    }

    for (auto& [_, script] : self.scripts) {
      f(*script);
    }
  }

  // Renderer
  std::unique_ptr<RendererInstance> renderer_instance = nullptr;
  std::unique_ptr<RmlView> rml_view;
  glm::ivec2 rml_surface_size = {};

  // Physics
  struct BodyActivation {
    JPH::BodyID body_id = {};
    u64 body_user_data = 0;
    bool is_activated = false;
  };

  std::mutex body_activations_mutex = {};
  std::vector<BodyActivation> pending_body_activations = {};
  std::mutex contacts_mutex = {};
  std::vector<PhysicsContact> pending_contacts = {};
  std::unique_ptr<JPH::PhysicsSystem> physics_system = nullptr;
  std::unique_ptr<Physics3DContactListener> contact_listener_3d = nullptr;
  std::unique_ptr<Physics3DBodyActivationListener> body_activation_listener_3d = nullptr;
  JPH::BodyID terrain_body_id = {};

  auto dispatch_body_activations(this Scene& self) -> void;
  auto dispatch_contacts(this Scene& self) -> void;

  auto add_transform(this Scene& self, flecs::entity entity) -> GPU::TransformID;
  auto remove_transform(this Scene& self, flecs::entity entity) -> void;

  struct MeshSpawnInfo {
    usize mesh_index = 0;
    flecs::entity parent = {};
    std::string name = {};

    UUID material_uuid = {};
    UUID skeleton_uuid = {};
  };

  auto spawn_model_hierarchy(this Scene& self, const Model& model, PendingModelSpawn& spawn) -> flecs::entity;
  auto resolve_mesh_spawn(this Scene& self, const Model& model, const PendingModelSpawn::MeshEntity& mesh_entity)
    -> MeshSpawnInfo;
  auto spawn_model_mesh_entity(this Scene& self, const UUID& model_uuid, const MeshSpawnInfo& info) -> void;
  auto update_pending_model_spawns(this Scene& self) -> void;

  auto bake_terrain(this Scene& self) -> void;

  auto run_deferred_functions(this Scene& self) -> void;
};
} // namespace ox
