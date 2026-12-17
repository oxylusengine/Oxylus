#include <flecs.h>
#include <gtest/gtest.h>
#include <string>
#include <vector>

#include "../../../Tools/ecsgen/tests/Fixture.hpp"
// has to follow the header it was generated from
#include "../../../Tools/ecsgen/tests/Fixture.expected.inl"
#include "Asset/AssetFile.hpp"
#include "Scene/Components.hpp"

namespace ox {
static auto member_names(flecs::entity component) -> std::vector<std::string> {
  auto names = std::vector<std::string>{};
  if (const auto* type = component.try_get<flecs::Struct>()) {
    const auto* members = ecs_vec_first_t(&type->members, ecs_member_t);
    for (auto i = 0; i < type->members.count; i++) {
      names.emplace_back(members[i].name);
    }
  }

  return names;
}

TEST(ComponentRegistry, BindsWhatEcsgenWrites) {
  auto world = flecs::world{};
  auto registry = ComponentRegistry{world};
  // the fixture only cares about which members are bound, not about serializing these
  world.component<std::string>("std::string");
  bind_fixture_components(registry);

  const auto fields = world.component<FixtureFieldsComponent>();
  EXPECT_STREQ(fields.name().c_str(), "Renamed");
  EXPECT_TRUE(fields.has<Networked>());
  EXPECT_EQ(
    member_names(fields),
    (std::vector<std::string>{
      "plain",
      "braced",
      "uninitialized",
      "constant",
      "qualified",
      "sized",
      "nested_arguments",
      "aligned",
      "attributed",
      "text",
      "brace",
    })
  );

  const auto members = world.component<FixtureMembersComponent>();
  EXPECT_FALSE(members.has<Networked>());
  EXPECT_EQ(member_names(members), (std::vector<std::string>{"mode", "kind", "elaborated"}));

  EXPECT_STREQ(world.component<fixture::inner::FixtureGameComponent>().name().c_str(), "FixtureGameComponent");
}

TEST(ComponentRegistry, NamesEnums) {
  auto world = flecs::world{};
  auto registry = ComponentRegistry{world};
  world.component<std::string>("std::string");
  bind_fixture_components(registry);

  EXPECT_STREQ(world.component<FixtureMembersComponent::Mode>().name().c_str(), "FixtureMembersMode");
  EXPECT_STREQ(world.component<FixtureMembersComponent::Kind>().name().c_str(), "FixtureKind");
  EXPECT_FALSE(flecs::_::type<FixtureMembersComponent::Unused>::registered(world));
}

// C# mirrors and cinematic tracks name these
TEST(CoreComponents, KeepsEnumNames) {
  auto world = flecs::world{};
  const auto core = world.import<CoreComponentsModule>();

  for (const auto* name : {
         "CameraProjection",
         "LightType",
         "RigidBodyType",
         "VehicleDriveMode",
         "VehicleCollisionMode",
         "TonemapType",
       }) {
    const auto type = core.lookup(name);
    ASSERT_TRUE(type) << name;
    EXPECT_TRUE(type.has<flecs::Enum>()) << name;
  }
}

TEST(CoreComponents, HandleTypesKnowTheirAsset) {
  auto world = flecs::world{};
  world.import<CoreComponentsModule>();

  const auto asset_type = [&world]<typename T>(std::type_identity<T>) {
    return world.component<AssetHandle<T>>().template get<AssetRefTag>().type;
  };
  EXPECT_EQ(asset_type(std::type_identity<Material>{}), AssetType::Material);
  EXPECT_EQ(asset_type(std::type_identity<AnimationClip>{}), AssetType::Animation);
  EXPECT_EQ(asset_type(std::type_identity<TerrainEdits>{}), AssetType::Terrain);
}
} // namespace ox
