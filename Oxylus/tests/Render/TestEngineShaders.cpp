#include <filesystem>
#include <gtest/gtest.h>
#include <map>
#include <utility>

#include "Asset/AssetFile.hpp"

namespace ox {
static auto shader_pack(std::string_view name) -> option<std::filesystem::path> {
  auto error = std::error_code{};
  for (auto directory :
       {std::filesystem::current_path(error), std::filesystem::canonical("/proc/self/exe", error).parent_path()}) {
    const auto path = directory / "Assets" / "Shaders" / name;
    if (std::filesystem::exists(path, error)) {
      return path;
    }
  }

  return nullopt;
}

// the stages of a pipeline share its descriptor sets, so they have to agree on what is in them
TEST(EngineShaders, EveryPipelineLayoutIsConsistentAcrossItsStages) {
  for (const auto* name : {"engine.oxpack", "editor.oxpack"}) {
    const auto path = shader_pack(name);
    ASSERT_TRUE(path.has_value()) << name << " was not built next to the test";

    const auto pack = AssetFile::unpack(*path);
    ASSERT_TRUE(pack.has_value()) << *path;
    for (const auto& entry : pack->entries) {
      const auto* pipeline = std::get_if<ShaderPipelineData>(&entry.data);
      if (!pipeline) {
        continue;
      }

      SCOPED_TRACE(pipeline->module_name);
      auto declared = std::map<std::pair<u32, u32>, DescriptorBinding>{};
      for (const auto& entry_point : pipeline->entry_points) {
        EXPECT_FALSE(entry_point.spirv.empty()) << entry_point.name;
        EXPECT_EQ(entry_point.layout.entry_point, entry_point.name);
        for (const auto& binding : entry_point.layout.bindings) {
          EXPECT_TRUE(
            binding.set == 0 || (binding.set == 1 && (pipeline->required_features & ShaderFeatureFlag::Bindless))
          ) << "unexpected descriptor set "
            << binding.set << " at binding " << binding.binding;

          const auto [other, is_new] = declared.try_emplace({binding.set, binding.binding}, binding);
          EXPECT_TRUE(
            is_new || (other->second.descriptor_type == binding.descriptor_type && other->second.count == binding.count)
          ) << "stages disagree on set "
            << binding.set << " binding " << binding.binding;
        }
      }
    }
  }
}
} // namespace ox
