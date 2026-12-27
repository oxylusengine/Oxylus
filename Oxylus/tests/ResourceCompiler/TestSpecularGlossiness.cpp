#include <algorithm>
#include <array>
#include <basisu/transcoder/basisu_transcoder.h>
#include <basisu/transcoder/basisu_transcoder_internal.h>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <fmt/ranges.h>
#include <fstream>
#include <gtest/gtest.h>
#include <ranges>
#include <string>
#include <string_view>
#include <variant>
#include <vector>
#include <vulkan/vulkan_core.h>

#include "../PngEncoder.hpp"
#include "Asset/AssetFile.hpp"
#include "AssetImport.hpp"
#include "ResourceCompiler.hpp"

using namespace ox;

using Rgba = std::array<u8, 4>;

static auto write_bytes(const std::filesystem::path& path, std::span<const u8> bytes) -> void {
  std::filesystem::create_directories(path.parent_path());
  auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
  out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
}

static auto write_text(const std::filesystem::path& path, std::string_view text) -> void {
  write_bytes(path, std::span(reinterpret_cast<const u8*>(text.data()), text.size()));
}

// a square image whose left half is one colour and right half another
static auto write_split_png(const std::filesystem::path& path, u32 size, const Rgba& left, const Rgba& right) -> void {
  auto texels = std::vector<u8>();
  for (auto y = 0_u32; y < size; y++) {
    for (auto x = 0_u32; x < size; x++) {
      const auto& color = x < size / 2 ? left : right;
      texels.insert(texels.end(), color.begin(), color.end());
    }
  }

  write_bytes(path, encode_png(size, size, texels));
}

static auto write_png(const std::filesystem::path& path, u32 size, const Rgba& color) -> void {
  write_split_png(path, size, color, color);
}

// a glTF with `materials` and nothing to draw. Texture 0 is `diffuse.png` and texture 1 `specular.png`
static auto gltf_text(std::string_view materials, std::string_view extensions) -> std::string {
  return fmt::format(
    R"({{"asset":{{"version":"2.0"}},"extensionsUsed":[{}],"scene":0,"scenes":[{{"nodes":[0]}}],"nodes":[{{"name":"node0"}}],)"
    R"("images":[{{"uri":"diffuse.png"}},{{"uri":"specular.png"}}],"textures":[{{"source":0}},{{"source":1}}],)"
    R"("materials":[{}]}})",
    extensions,
    materials
  );
}

constexpr static auto EXTENSION = std::string_view(R"("KHR_materials_pbrSpecularGlossiness")");

// one material, `properties` go into its extension
static auto material_text(std::string_view properties, std::string_view rest = {}) -> std::string {
  return fmt::format(R"({{{}"extensions":{{{}:{{{}}}}}}})", rest, EXTENSION, properties);
}

constexpr static auto BOTH_TEXTURES = std::string_view(
  R"("diffuseTexture":{"index":0},"specularGlossinessTexture":{"index":1})"
);

struct Imported {
  bool is_ok = false;
  ModelData model = {};
  std::vector<std::string> errors = {};
  std::vector<std::string> messages = {};
  usize asset_count = 0;
};

class SpecularGlossinessTest : public ::testing::Test {
protected:
  void SetUp() override {
    root = std::filesystem::temp_directory_path() / "ox_test_specular_glossiness";
    auto error = std::error_code{};
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root / "out");
    write_png(root / "diffuse.png", 8, {0, 0, 0, 255});
    write_png(root / "specular.png", 8, {0, 0, 0, 255});
  }

  void TearDown() override {
    auto error = std::error_code{};
    std::filesystem::remove_all(root, error);
  }

  auto import(
    this const SpecularGlossinessTest& self, std::string_view materials, std::string_view extensions = EXTENSION
  ) -> Imported {
    const auto path = self.root / "model.gltf";
    write_text(path, gltf_text(materials, extensions));

    auto result = Imported{};
    auto session = rc::Session::create();
    if (!session.has_value()) {
      return result;
    }

    const auto imported = rc::import_asset(*session, self.root / "out", path);
    auto diagnostics = session->take_diagnostics();
    session->destroy();

    result.errors = std::move(diagnostics.errors);
    result.messages = std::move(diagnostics.messages);
    result.asset_count = imported.assets.size();
    if (!imported.uuid) {
      return result;
    }

    const auto file = AssetFile::unpack(self.root / "out" / (imported.uuid.str() + ".oxpack"));
    if (file.has_value() && !file->entries.empty()) {
      if (const auto* model = std::get_if<ModelData>(&file->entries[0].data)) {
        result.model = *model;
        result.is_ok = true;
      }
    }

    return result;
  }

  auto texture_of(this const SpecularGlossinessTest& self, const ModelData& model, u32 texture_index) -> TextureData {
    if (texture_index >= model.textures.size()) {
      return {};
    }

    const auto uuid = model.textures[texture_index].uuid.unpack();
    const auto file = AssetFile::unpack(self.root / "out" / (uuid.str() + ".oxpack"));
    if (!file.has_value() || file->entries.empty()) {
      return {};
    }

    const auto* texture = std::get_if<TextureData>(&file->entries[0].data);
    return texture != nullptr ? *texture : TextureData{};
  }

  std::filesystem::path root = {};
};

// one texel of the biggest mip
static auto texel_of(const TextureData& texture, u32 x, u32 y) -> Rgba {
  const auto blocks_x = (texture.width + 3) / 4;
  const auto offset = (static_cast<usize>(y / 4) * blocks_x + x / 4) * 16;
  if (texture.mips.empty() || offset + 16 > texture.mips[0].pixels.size()) {
    return {};
  }

  auto texels = std::array<basist::color_rgba, 16>{};
  if (!basist::bc7u::unpack_bc7(texture.mips[0].pixels.data() + offset, texels.data())) {
    return {};
  }

  const auto& texel = texels[y % 4 * 4 + x % 4];
  return {texel.r, texel.g, texel.b, texel.a};
}

static auto expect_texel(const TextureData& texture, u32 x, u32 y, const Rgba& expected, std::string_view what)
  -> void {
  // BC7 and the way through eight bit sRGB both cost a little
  constexpr auto TOLERANCE = 3;

  const auto actual = texel_of(texture, x, y);
  for (auto channel = 0_sz; channel < 4; channel++) {
    EXPECT_NEAR(static_cast<i32>(actual[channel]), static_cast<i32>(expected[channel]), TOLERANCE)
      << what << ", channel " << channel;
  }
}

TEST_F(SpecularGlossinessTest, AMetalTakesItsColourFromTheSpecular) {
  write_png(root / "diffuse.png", 8, {0, 0, 0, 128});
  write_png(root / "specular.png", 8, {255, 195, 80, 204});

  const auto imported = import(material_text(BOTH_TEXTURES));
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));
  EXPECT_TRUE(imported.errors.empty());

  const auto& material = imported.model.materials[0];
  EXPECT_EQ(material.albedo_color, (std::array{1.0f, 1.0f, 1.0f, 1.0f}));
  EXPECT_EQ(material.metallic_factor, 1.0f);
  EXPECT_EQ(material.roughness_factor, 1.0f);

  const auto albedo = texture_of(imported.model, material.albedo_texture_index);
  EXPECT_EQ(albedo.vk_format, static_cast<u32>(VK_FORMAT_BC7_SRGB_BLOCK));
  EXPECT_EQ(albedo.mips.size(), 4u);
  expect_texel(albedo, 0, 0, {255, 195, 80, 128}, "albedo");

  const auto metallic_roughness = texture_of(imported.model, material.metallic_roughness_texture_index);
  EXPECT_EQ(metallic_roughness.vk_format, static_cast<u32>(VK_FORMAT_BC7_UNORM_BLOCK));
  expect_texel(metallic_roughness, 0, 0, {255, 51, 255, 255}, "metallic roughness");
}

TEST_F(SpecularGlossinessTest, MetalAndPaintInOneTextureStayApart) {
  // also of two sizes, the smaller one is scaled up to the bigger one
  write_split_png(root / "diffuse.png", 8, {0, 0, 0, 255}, {200, 30, 30, 255});
  write_split_png(root / "specular.png", 16, {188, 188, 188, 255}, {0, 0, 0, 0});

  const auto imported = import(material_text(BOTH_TEXTURES));
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));

  const auto& material = imported.model.materials[0];
  const auto albedo = texture_of(imported.model, material.albedo_texture_index);
  const auto metallic_roughness = texture_of(imported.model, material.metallic_roughness_texture_index);
  EXPECT_EQ(albedo.width, 16u);
  EXPECT_EQ(metallic_roughness.width, 16u);

  expect_texel(albedo, 1, 1, {188, 188, 188, 255}, "metal albedo");
  expect_texel(metallic_roughness, 1, 1, {255, 0, 255, 255}, "metal");
  // the diffuse over the 0.96 a dielectric doesn't reflect
  expect_texel(albedo, 14, 14, {204, 31, 31, 255}, "paint albedo");
  expect_texel(metallic_roughness, 14, 14, {255, 255, 0, 255}, "paint");
}

TEST_F(SpecularGlossinessTest, ADielectricKeepsItsDiffuseFile) {
  const auto imported = import(material_text(
    R"("diffuseTexture":{"index":0},"diffuseFactor":[0.48,0.96,0.96,0.25],"specularFactor":[0,0,0],"glossinessFactor":0.75)"
  ));
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));
  EXPECT_TRUE(imported.errors.empty());

  const auto& material = imported.model.materials[0];
  EXPECT_EQ(material.albedo_texture_index, 0u);
  EXPECT_EQ(material.metallic_roughness_texture_index, ModelData::INVALID_INDEX);
  EXPECT_NEAR(material.albedo_color[0], 0.5f, 1e-5f);
  EXPECT_NEAR(material.albedo_color[1], 1.0f, 1e-5f);
  EXPECT_NEAR(material.albedo_color[3], 0.25f, 1e-5f);
  EXPECT_EQ(material.metallic_factor, 0.0f);
  EXPECT_NEAR(material.roughness_factor, 0.25f, 1e-5f);

  // the sibling file, cooked as an asset of its own and nothing made out of it
  EXPECT_EQ(imported.model.textures.size(), 2u);
  EXPECT_TRUE(std::filesystem::exists(root / "diffuse.png.oxasset"));
}

TEST_F(SpecularGlossinessTest, FactorsAloneConvertWithoutTextures) {
  const auto imported = import(
    material_text(R"("diffuseFactor":[0,0,0,1],"specularFactor":[0.9,0.6,0.3],"glossinessFactor":0.9)")
  );
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));

  const auto& material = imported.model.materials[0];
  EXPECT_EQ(material.albedo_texture_index, ModelData::INVALID_INDEX);
  EXPECT_EQ(material.metallic_roughness_texture_index, ModelData::INVALID_INDEX);
  EXPECT_NEAR(material.metallic_factor, 1.0f, 1e-3f);
  EXPECT_NEAR(material.albedo_color[0], 0.9f, 1e-3f);
  EXPECT_NEAR(material.albedo_color[1], 0.6f, 1e-3f);
  EXPECT_NEAR(material.albedo_color[2], 0.3f, 1e-3f);
  EXPECT_NEAR(material.roughness_factor, 0.1f, 1e-5f);
}

TEST_F(SpecularGlossinessTest, MaterialsThatConvertTheSameShareTheirTextures) {
  const auto same = material_text(BOTH_TEXTURES, R"("emissiveFactor":[1,0,0],)");
  const auto other = material_text(fmt::format(R"({},"glossinessFactor":0.5)", BOTH_TEXTURES));
  const auto imported = import(fmt::format("{},{},{}", material_text(BOTH_TEXTURES), same, other));
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));

  const auto& materials = imported.model.materials;
  EXPECT_EQ(materials[0].albedo_texture_index, materials[1].albedo_texture_index);
  EXPECT_EQ(materials[0].metallic_roughness_texture_index, materials[1].metallic_roughness_texture_index);
  EXPECT_NE(materials[0].metallic_roughness_texture_index, materials[2].metallic_roughness_texture_index);

  // two slots of the glTF's, which only the conversions read and so stay empty, and two for each conversion
  const auto& textures = imported.model.textures;
  ASSERT_EQ(textures.size(), 6u);
  EXPECT_FALSE(textures[0].uuid.unpack());
  EXPECT_FALSE(textures[1].uuid.unpack());
  EXPECT_TRUE(std::ranges::all_of(textures | std::views::drop(2), [](const ModelData::Texture& texture) {
    return static_cast<bool>(texture.uuid.unpack());
  }));
  EXPECT_FALSE(std::filesystem::exists(root / "specular.png.oxasset"));
  // the model, its three materials and the four textures
  EXPECT_EQ(imported.asset_count, 8u);
}

TEST_F(SpecularGlossinessTest, AnAuthoredMetalRoughVersionWins) {
  const auto imported = import(material_text(
    BOTH_TEXTURES,
    R"("pbrMetallicRoughness":{"baseColorTexture":{"index":0},"metallicFactor":0.25,"roughnessFactor":0.5},)"
  ));
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));

  const auto& material = imported.model.materials[0];
  EXPECT_EQ(material.albedo_texture_index, 0u);
  EXPECT_EQ(material.metallic_roughness_texture_index, ModelData::INVALID_INDEX);
  EXPECT_EQ(material.metallic_factor, 0.25f);
  EXPECT_EQ(material.roughness_factor, 0.5f);
  EXPECT_EQ(imported.model.textures.size(), 2u);
}

TEST_F(SpecularGlossinessTest, ARecookKeepsTheTexturesUuids) {
  const auto first = import(material_text(BOTH_TEXTURES));
  // another roughness, so the model and both textures are made again
  const auto second = import(material_text(fmt::format(R"({},"glossinessFactor":0.5)", BOTH_TEXTURES)));
  ASSERT_TRUE(first.is_ok);
  ASSERT_TRUE(second.is_ok);
  ASSERT_EQ(first.model.textures.size(), 4u);
  ASSERT_EQ(second.model.textures.size(), 4u);
  EXPECT_EQ(first.model.textures[2].uuid.unpack(), second.model.textures[2].uuid.unpack());
  EXPECT_EQ(first.model.textures[3].uuid.unpack(), second.model.textures[3].uuid.unpack());
  expect_texel(texture_of(second.model, 3), 0, 0, {255, 128, 0, 255}, "metallic roughness");
}

TEST_F(SpecularGlossinessTest, AMissingImageIsNamedAndTheModelStillCooks) {
  std::filesystem::remove(root / "specular.png");

  const auto imported = import(material_text(BOTH_TEXTURES));
  EXPECT_TRUE(imported.is_ok);
  EXPECT_TRUE(std::ranges::any_of(imported.errors, [](const std::string& error) {
    return error.contains("specular.png") && error.contains("doesn't exist");
  }));
}

TEST_F(SpecularGlossinessTest, EditingAConvertedImageMakesTheModelStale) {
  const auto gltf = root / "hashed.gltf";
  const auto glb = root / "hashed.glb";
  const auto plain = root / "plain.gltf";
  const auto text = gltf_text(material_text(BOTH_TEXTURES), EXTENSION);
  write_text(gltf, text);
  write_text(plain, gltf_text(R"({"pbrMetallicRoughness":{"baseColorTexture":{"index":0}}})", ""));

  auto chunk = text;
  chunk.resize((chunk.size() + 3) / 4 * 4, ' ');
  const auto header = std::array<u32, 4>{
    2,
    static_cast<u32>(20 + chunk.size()),
    static_cast<u32>(chunk.size()),
    0x4E4F534A, // JSON
  };
  auto binary = std::string("glTF");
  binary.append(reinterpret_cast<const c8*>(header.data()), sizeof(header));
  binary += chunk;
  write_text(glb, binary);

  const auto hashes = [&] {
    return std::array{rc::source_hash(gltf), rc::source_hash(glb), rc::source_hash(plain)};
  };

  const auto before = hashes();
  EXPECT_EQ(hashes(), before);

  // the file system's clock may not have ticked, so the edit also moves the modification time
  const auto image = root / "specular.png";
  const auto written_at = std::filesystem::last_write_time(image);
  write_png(image, 8, {9, 9, 9, 9});
  std::filesystem::last_write_time(image, written_at + std::chrono::seconds(5));

  const auto after = hashes();
  EXPECT_NE(after[0], before[0]);
  EXPECT_NE(after[1], before[1]);
  // an image that isn't converted is an asset of its own, which notices the edit itself
  EXPECT_EQ(after[2], before[2]);
}

TEST_F(SpecularGlossinessTest, ExtensionsThatAreIgnoredAreNamed) {
  const auto imported = import(
    material_text(BOTH_TEXTURES),
    fmt::format(R"({},"KHR_materials_ior","KHR_materials_clearcoat","ACME_unheard_of")", EXTENSION)
  );
  ASSERT_TRUE(imported.is_ok) << fmt::format("{}", fmt::join(imported.errors, "\n"));

  const auto found = std::ranges::find_if(imported.messages, [](const std::string& message) {
    return message.contains("ignored");
  });
  ASSERT_NE(found, imported.messages.end());
  EXPECT_TRUE(found->contains("KHR_materials_clearcoat, ACME_unheard_of"));
  EXPECT_FALSE(found->contains("KHR_materials_ior"));
  EXPECT_FALSE(found->contains("KHR_materials_pbrSpecularGlossiness"));
}
