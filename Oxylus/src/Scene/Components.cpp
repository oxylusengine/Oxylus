#include "Scene/Components.hpp"

#include "Asset/AssetFile.hpp"
#include "Components.gen.inl"
#include "Scene/ComponentRegistry.hpp"

namespace ox {
// an asset field reads and writes as its uuid, and assigning one takes the reference the field then
// holds. Every handle type carries `AssetRefTag`, which is how the inspector and the C# bindings find them
template <typename T>
static auto bind_asset_handle(flecs::world& world, const c8* name, const AssetType type) -> void {
  world.component<AssetHandle<T>>(name).template set<AssetRefTag>({.type = type});
  world.component<AssetHandle<T>>()
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const AssetHandle<T>* data) {
      auto str = data->uuid().str();
      auto* cstr = str.c_str();
      return s->value(flecs::String, &cstr);
    })
    .assign_string([](AssetHandle<T>* data, const char* value) {
      *data = AssetHandle<T>::acquire(UUID::from_string(std::string_view(value)).value_or(UUID(nullptr)));
    });
}

CoreComponentsModule::CoreComponentsModule(flecs::world& world) {
  ZoneScoped;

  world.module<CoreComponentsModule>("Core");

  auto registry = ComponentRegistry{world};

  // Math types
  registry.bind_value<&glm::vec2::x, &glm::vec2::y>("glm::vec2");
  registry.bind_value<&glm::ivec2::x, &glm::ivec2::y>("glm::ivec2");
  registry.bind_value<&glm::vec3::x, &glm::vec3::y, &glm::vec3::z>("glm::vec3");
  registry.bind_value<&glm::uvec3::x, &glm::uvec3::y, &glm::uvec3::z>("glm::uvec3");
  registry.bind_value<&glm::vec4::x, &glm::vec4::y, &glm::vec4::z, &glm::vec4::w>("glm::vec4");
  registry.bind_matrix<glm::mat3, glm::vec3, 3>("glm::mat3");
  registry.bind_matrix<glm::mat4, glm::vec4, 4>("glm::mat4");
  registry.bind_value<&glm::quat::x, &glm::quat::y, &glm::quat::z, &glm::quat::w>("glm::quat");
  registry.bind_value<
    &DensityProfileLayer::width,
    &DensityProfileLayer::exp_term,
    &DensityProfileLayer::exp_scale,
    &DensityProfileLayer::linear_term,
    &DensityProfileLayer::constant_term>("DensityProfileLayer");

  world.component<std::string>("std::string")
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const std::string* data) {
      const char* str = data->c_str();
      return s->value(flecs::String, &str);
    })
    .assign_string([](std::string* data, const char* value) { *data = value; });

  world.component<UUID>("ox::UUID")
    .opaque(flecs::String)
    .serialize([](const flecs::serializer* s, const UUID* data) {
      auto str = data->str();
      auto* cstr = str.c_str();
      return s->value(flecs::String, &cstr);
    })
    .assign_string([](UUID* data, const char* value) { *data = UUID::from_string(std::string_view(value)).value(); });

  world.component<AssetRefTag>("ox::AssetRefTag");
  bind_asset_handle<AudioSource>(world, "ox::AudioSourceHandle", AssetType::Audio);
  bind_asset_handle<Skeleton>(world, "ox::SkeletonHandle", AssetType::Skeleton);
  bind_asset_handle<AnimationClip>(world, "ox::AnimationClipHandle", AssetType::Animation);
  bind_asset_handle<Model>(world, "ox::ModelHandle", AssetType::Model);
  bind_asset_handle<Material>(world, "ox::MaterialHandle", AssetType::Material);
  bind_asset_handle<Texture>(world, "ox::TextureHandle", AssetType::Texture);
  bind_asset_handle<ParticleSystem>(world, "ox::ParticleSystemHandle", AssetType::ParticleSystem);
  bind_asset_handle<Cinematic>(world, "ox::CinematicHandle", AssetType::Cinematic);
  bind_asset_handle<TerrainEdits>(world, "ox::TerrainEditsHandle", AssetType::Terrain);

  // written by ecsgen from the OX_COMPONENT structs in Components.hpp
  bind_core_components(registry);
}
} // namespace ox
