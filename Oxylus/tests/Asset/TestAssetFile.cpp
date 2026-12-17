#include <atomic>
#include <fstream>
#include <gmock/gmock.h>
#include <gtest/gtest.h>
#include <thread>

#include "Animation/AnimationClip.hpp"
#include "Animation/Skeleton.hpp"
#include "Asset/AssetFile.hpp"
#include "Utils/Log.hpp"

using namespace ox;

class AssetFileTest : public ::testing::Test {
protected:
  void SetUp() override {
    loguru::g_stderr_verbosity = loguru::Verbosity_WARNING;

    directory = std::filesystem::temp_directory_path() / "ox_asset_file_test";
    std::filesystem::remove_all(directory);
    std::filesystem::create_directories(directory);
  }

  void TearDown() override { std::filesystem::remove_all(directory); }

  static auto make_model() -> ModelData {
    auto model = ModelData{};
    model.name = "tree";
    model.legacy_mesh_indices = {0, 0, 1};

    auto mesh = ModelData::Mesh{};
    mesh.name = "trunk";
    mesh.vertex_positions_offset = 64;
    mesh.blas_transform_offset = 48;
    mesh.vertex_count = 1234;
    mesh.lod_count = 3;
    mesh.lod_metadata_offset = 4096;
    mesh.has_texture_coords = true;
    mesh.has_skin = true;
    mesh.skin_joint_indices_offset = 8192;
    mesh.skin_weights_offset = 8256;
    mesh.max_bone_influence_radius = 1.5f;
    mesh.bounds_center[1] = 2.5f;
    mesh.bounds_extent[2] = 7.25f;
    mesh.lods[2].indices = 777;
    mesh.lods[2].meshlet_count = 42;
    mesh.lods[2].error = 0.125f;
    mesh.blob = {1, 2, 3, 4, 5};
    mesh.collision_positions = {1.0f, 2.0f, 3.0f};
    mesh.material_index = 0;
    model.meshes.push_back(std::move(mesh));

    auto material = ModelData::Material{};
    material.name = "bark";
    material.uuid.bytes = {9, 8, 7, 6, 5, 4, 3, 2, 1, 0, 1, 2, 3, 4, 5, 6};
    material.alpha_mode = AlphaMode::Mask;
    material.sampling_mode = SamplingMode::NearestClamped;
    material.albedo_texture_index = 0;
    material.double_sided = true;
    material.transmission_factor = 0.5f;
    material.ior = 1.33f;
    material.thickness_factor = 2.0f;
    material.attenuation_color = {0.25f, 0.5f, 0.75f};
    material.attenuation_distance = 6.0f;
    material.transmission_texture_index = 1;
    material.thickness_texture_index = 2;
    model.materials.push_back(std::move(material));

    model.textures.push_back({.name = "bark_albedo", .uuid = {.bytes = {4, 2}}, .is_srgb = true});
    model.lights.push_back(
      {.name = "sun", .type = ModelLightType::Spot, .intensity = 4.0f, .has_range = true, .range = 9.0f}
    );
    model.mesh_groups.push_back({.name = "root", .child_indices = {1, 2}, .mesh_indices = {0}});

    model.skeleton = make_skeleton();
    model.animations.push_back(make_animation());

    return model;
  }

  static auto make_skeleton() -> ModelData::Skeleton {
    auto skeleton = ModelData::Skeleton{};
    skeleton.uuid.bytes = {3, 1, 4, 1, 5, 9};
    skeleton.bone_names = {"root", "spine"};
    skeleton.parent_indices = {-1, 0};
    skeleton.parent_space_reference_pose = {
      {.rotation = {0.0f, 0.0f, 0.0f, 1.0f}, .translation_scale = {0.0f, 1.0f, 0.0f, 1.0f}},
      {.rotation = {0.0f, 0.0f, 0.0f, 1.0f}, .translation_scale = {0.0f, 2.0f, 0.0f, 1.0f}},
    };
    skeleton.inverse_bind_pose = {
      {.rotation = {0.0f, 0.0f, 0.0f, 1.0f}, .translation_scale = {0.0f, -1.0f, 0.0f, 1.0f}},
      {.rotation = {0.0f, 0.0f, 0.0f, 1.0f}, .translation_scale = {0.0f, -3.0f, 0.0f, 1.0f}},
    };
    skeleton.max_bone_influence_radius = 1.5f;

    return skeleton;
  }

  static auto make_animation() -> ModelData::Animation {
    auto animation = ModelData::Animation{};
    animation.name = "idle";
    animation.uuid.bytes = {2, 7, 1, 8, 2, 8};
    animation.frame_count = 2;
    animation.duration = 0.5f;
    animation.track_defs = {
      {
        .translation_range_x = {1.0f, 2.0f},
        .scale_range = {1.0f, 0.0f},
        .constant_rotation = {11, 22, 33},
        .track_read_offset = 0,
        .is_rotation_static = true,
        .is_translation_static = false,
        .is_scale_static = true,
      },
    };
    animation.compressed_pose_data = {1, 2, 3, 4, 5, 6};
    animation.compressed_pose_offsets = {0, 3};

    return animation;
  }

  static auto make_texture() -> TextureData {
    auto texture = TextureData{};
    texture.name = "bark_albedo";
    texture.vk_format = 145;
    texture.width = 256;
    texture.height = 128;
    texture.mips.push_back({.width = 256, .height = 128, .pixels = {0xAA, 0xBB}});
    texture.components = {3, 3, 3, 2};
    return texture;
  }

  std::filesystem::path directory = {};
};

// If this fails, zpp_bits ignored AssetFileEntry::serialize and fell back to reflecting members,
// which silently makes the variant index the wire format instead of the AssetType tag.
static_assert(zpp::bits::concepts::has_explicit_serialize<AssetFileEntry>);

TEST_F(AssetFileTest, PacksAndUnpacksEveryPayloadType) {
  auto file = AssetFile{};
  file.add_entry(make_model(), PackedUUID{.bytes = {1, 1, 2, 3, 5, 8}});
  file.add_entry(make_texture(), PackedUUID{.bytes = {7, 7, 7}});

  auto shader = ShaderPipelineData{.module_name = "sky_view"};
  shader.entry_points.push_back({.name = "cs_main", .shader_stage = ShaderStage::Compute, .spirv = {1, 2, 3}});
  file.add_entry(std::move(shader));

  const auto path = directory / "test.oxpack";
  ASSERT_TRUE(file.pack(path));

  auto read = AssetFile::unpack(path);
  ASSERT_TRUE(read.has_value());
  ASSERT_EQ(read->entries.size(), 3u);

  EXPECT_EQ(read->entries[0].type, AssetType::Model);
  EXPECT_EQ(read->entries[0].uuid.bytes[4], 5);
  const auto* model = std::get_if<ModelData>(&read->entries[0].data);
  ASSERT_NE(model, nullptr);
  EXPECT_EQ(model->name, "tree");
  EXPECT_THAT(model->legacy_mesh_indices, ::testing::ElementsAre(0u, 0u, 1u));
  ASSERT_EQ(model->meshes.size(), 1u);
  EXPECT_EQ(model->meshes[0].name, "trunk");
  EXPECT_EQ(model->meshes[0].vertex_count, 1234u);
  EXPECT_EQ(model->meshes[0].lod_metadata_offset, 4096u);
  EXPECT_TRUE(model->meshes[0].has_texture_coords);
  EXPECT_EQ(model->meshes[0].blas_transform_offset, 48_u64);
  EXPECT_FLOAT_EQ(model->meshes[0].bounds_center[1], 2.5f);
  EXPECT_FLOAT_EQ(model->meshes[0].bounds_extent[2], 7.25f);
  EXPECT_EQ(model->meshes[0].lods.size(), GPU::Mesh::MAX_LODS);
  EXPECT_EQ(model->meshes[0].lods[2].indices, 777u);
  EXPECT_EQ(model->meshes[0].lods[2].meshlet_count, 42u);
  EXPECT_FLOAT_EQ(model->meshes[0].lods[2].error, 0.125f);
  EXPECT_THAT(model->meshes[0].blob, ::testing::ElementsAre(1, 2, 3, 4, 5));
  EXPECT_THAT(model->meshes[0].collision_positions, ::testing::ElementsAre(1.0f, 2.0f, 3.0f));
  EXPECT_EQ(model->meshes[0].material_index, 0u);
  ASSERT_EQ(model->materials.size(), 1u);
  EXPECT_EQ(model->materials[0].name, "bark");
  EXPECT_EQ(model->materials[0].uuid.bytes[0], 9);
  EXPECT_EQ(model->materials[0].alpha_mode, AlphaMode::Mask);
  EXPECT_EQ(model->materials[0].sampling_mode, SamplingMode::NearestClamped);
  EXPECT_EQ(model->materials[0].albedo_texture_index, 0u);
  // an index that was never assigned must survive as the sentinel, not as 0
  EXPECT_EQ(model->materials[0].normal_texture_index, ModelData::INVALID_INDEX);
  EXPECT_TRUE(model->materials[0].double_sided);
  EXPECT_FLOAT_EQ(model->materials[0].transmission_factor, 0.5f);
  EXPECT_FLOAT_EQ(model->materials[0].ior, 1.33f);
  EXPECT_FLOAT_EQ(model->materials[0].thickness_factor, 2.0f);
  EXPECT_THAT(model->materials[0].attenuation_color, ::testing::ElementsAre(0.25f, 0.5f, 0.75f));
  EXPECT_FLOAT_EQ(model->materials[0].attenuation_distance, 6.0f);
  EXPECT_EQ(model->materials[0].transmission_texture_index, 1u);
  EXPECT_EQ(model->materials[0].thickness_texture_index, 2u);
  ASSERT_EQ(model->textures.size(), 1u);
  EXPECT_EQ(model->textures[0].uuid.bytes[0], 4);
  ASSERT_EQ(model->lights.size(), 1u);
  EXPECT_EQ(model->lights[0].type, ModelLightType::Spot);
  EXPECT_TRUE(model->lights[0].has_range);
  EXPECT_FLOAT_EQ(model->lights[0].range, 9.0f);
  ASSERT_EQ(model->mesh_groups.size(), 1u);
  EXPECT_THAT(model->mesh_groups[0].child_indices, ::testing::ElementsAre(1u, 2u));
  EXPECT_TRUE(model->meshes[0].has_skin);
  EXPECT_EQ(model->meshes[0].skin_joint_indices_offset, 8192u);
  EXPECT_EQ(model->meshes[0].skin_weights_offset, 8256u);
  EXPECT_EQ(model->skeleton.uuid.bytes[0], 3);
  EXPECT_THAT(model->skeleton.bone_names, ::testing::ElementsAre("root", "spine"));
  EXPECT_THAT(model->skeleton.parent_indices, ::testing::ElementsAre(-1, 0));
  ASSERT_EQ(model->skeleton.inverse_bind_pose.size(), 2u);
  EXPECT_FLOAT_EQ(model->skeleton.inverse_bind_pose[1].translation_scale[1], -3.0f);
  EXPECT_FLOAT_EQ(model->skeleton.max_bone_influence_radius, 1.5f);
  ASSERT_EQ(model->animations.size(), 1u);
  EXPECT_EQ(model->animations[0].name, "idle");
  EXPECT_EQ(model->animations[0].uuid.bytes[1], 7);
  EXPECT_EQ(model->animations[0].frame_count, 2u);
  EXPECT_FLOAT_EQ(model->animations[0].duration, 0.5f);
  ASSERT_EQ(model->animations[0].track_defs.size(), 1u);
  EXPECT_TRUE(model->animations[0].track_defs[0].is_rotation_static);
  EXPECT_THAT(model->animations[0].track_defs[0].constant_rotation, ::testing::ElementsAre(11, 22, 33));
  EXPECT_THAT(model->animations[0].compressed_pose_data, ::testing::ElementsAre(1, 2, 3, 4, 5, 6));
  EXPECT_THAT(model->animations[0].compressed_pose_offsets, ::testing::ElementsAre(0u, 3u));

  EXPECT_EQ(read->entries[1].type, AssetType::Texture);
  const auto* texture = std::get_if<TextureData>(&read->entries[1].data);
  ASSERT_NE(texture, nullptr);
  EXPECT_EQ(texture->name, "bark_albedo");
  EXPECT_EQ(texture->vk_format, 145u);
  EXPECT_EQ(texture->width, 256u);
  EXPECT_EQ(texture->height, 128u);
  EXPECT_EQ(texture->components, (std::array<u8, 4>{3, 3, 3, 2}));
  ASSERT_EQ(texture->mips.size(), 1u);
  EXPECT_THAT(texture->mips[0].pixels, ::testing::ElementsAre(0xAA, 0xBB));

  EXPECT_EQ(read->entries[2].type, AssetType::Shader);
  const auto* pipeline = std::get_if<ShaderPipelineData>(&read->entries[2].data);
  ASSERT_NE(pipeline, nullptr);
  EXPECT_EQ(pipeline->module_name, "sky_view");
  ASSERT_EQ(pipeline->entry_points.size(), 1u);
  EXPECT_EQ(pipeline->entry_points[0].shader_stage, ShaderStage::Compute);
  EXPECT_THAT(pipeline->entry_points[0].spirv, ::testing::ElementsAre(1u, 2u, 3u));
}

TEST_F(AssetFileTest, ConvertsPackedAnimationDataToTheRuntimeTypes) {
  const auto skeleton_uuid = UUID::generate_random();

  const auto skeleton = to_skeleton(make_skeleton());
  ASSERT_TRUE(skeleton.is_valid());
  EXPECT_EQ(skeleton.bone_count(), 2u);
  // finalize() derives these, and a skeleton that arrives without them cannot be posed
  auto spine = skeleton.find_bone("spine");
  ASSERT_TRUE(spine.has_value());
  EXPECT_EQ(*spine, 1u);
  EXPECT_FLOAT_EQ(skeleton.model_space_reference_pose[1].translation().y, 3.0f);
  EXPECT_FLOAT_EQ(skeleton.inverse_bind_pose[1].translation().y, -3.0f);

  const auto clip = to_animation_clip(make_animation(), skeleton_uuid);
  EXPECT_EQ(clip.name, "idle");
  EXPECT_EQ(clip.skeleton_uuid, skeleton_uuid);
  EXPECT_EQ(clip.frame_count, 2u);
  EXPECT_FLOAT_EQ(clip.duration, 0.5f);
  ASSERT_EQ(clip.track_defs.size(), 1u);
  EXPECT_FLOAT_EQ(clip.track_defs[0].translation_range_x.start, 1.0f);
  EXPECT_FLOAT_EQ(clip.track_defs[0].translation_range_x.length, 2.0f);
  EXPECT_EQ(clip.track_defs[0].constant_rotation.data1, 22u);
  EXPECT_TRUE(clip.track_defs[0].is_scale_static);
  EXPECT_THAT(clip.compressed_pose_offsets, ::testing::ElementsAre(0u, 3u));

  // and back, because the compiler builds a clip and then flattens it
  const auto packed = to_model_animation(clip);
  EXPECT_EQ(packed.name, "idle");
  EXPECT_EQ(packed.frame_count, 2u);
  ASSERT_EQ(packed.track_defs.size(), 1u);
  EXPECT_THAT(packed.track_defs[0].translation_range_x, ::testing::ElementsAre(1.0f, 2.0f));
  EXPECT_THAT(packed.track_defs[0].constant_rotation, ::testing::ElementsAre(11, 22, 33));

  const auto repacked = to_model_skeleton(skeleton);
  EXPECT_THAT(repacked.bone_names, ::testing::ElementsAre("root", "spine"));
  EXPECT_THAT(repacked.parent_indices, ::testing::ElementsAre(-1, 0));
  EXPECT_FLOAT_EQ(repacked.parent_space_reference_pose[1].translation_scale[1], 2.0f);
}

TEST_F(AssetFileTest, ConvertsAPackedMaterialToTheRuntimeType) {
  const auto albedo = UUID::generate_random();
  const auto transmission = UUID::generate_random();
  const auto thickness = UUID::generate_random();
  const auto textures = std::array{albedo, transmission, thickness};

  auto packed = make_model().materials[0];
  packed.albedo_texture_index = 0;
  packed.transmission_texture_index = 1;
  packed.thickness_texture_index = 2;

  const auto material = to_material(packed, textures);
  EXPECT_TRUE(material.double_sided);
  EXPECT_FLOAT_EQ(material.transmission_factor, 0.5f);
  EXPECT_FLOAT_EQ(material.ior, 1.33f);
  EXPECT_FLOAT_EQ(material.thickness_factor, 2.0f);
  EXPECT_EQ(material.attenuation_color, glm::vec3(0.25f, 0.5f, 0.75f));
  EXPECT_FLOAT_EQ(material.attenuation_distance, 6.0f);
  EXPECT_EQ(material.albedo_texture, albedo);
  EXPECT_EQ(material.transmission_texture, transmission);
  EXPECT_EQ(material.thickness_texture, thickness);
  EXPECT_FALSE(material.normal_texture);

  packed.thickness_texture_index = 99;
  EXPECT_FALSE(to_material(packed, textures).thickness_texture);
}

TEST_F(AssetFileTest, RejectsAPackFromAnOtherVersion) {
  auto file = AssetFile{};
  file.add_entry(make_texture());

  const auto path = directory / "stale.oxpack";
  ASSERT_TRUE(file.pack(path));
  ASSERT_TRUE(AssetFile::unpack(path).has_value());

  auto bytes = std::vector<u8>{};
  {
    auto in = std::ifstream(path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  ASSERT_GT(bytes.size(), sizeof(u32) + sizeof(u16));
  // the version follows the 4-byte magic
  bytes[sizeof(u32)] = static_cast<u8>(AssetFileHeader::VERSION + 1);
  {
    auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  EXPECT_FALSE(AssetFile::unpack(path).has_value());
}

// the pack is written beside its target and renamed over it, so a write that fails can't cost the pack already there
TEST_F(AssetFileTest, FailedWriteLeavesTheOldPackIntact) {
  auto good = AssetFile{.source_hash = 11};
  good.add_entry(make_texture());

  const auto path = directory / "keep.oxpack";
  ASSERT_TRUE(good.pack(path));
  const auto size_before = std::filesystem::file_size(path);

  // a directory where the temp file goes can't be opened for writing
  auto temp_path = path;
  temp_path += ".tmp";
  std::filesystem::create_directories(temp_path);

  auto replacement = AssetFile{.source_hash = 22};
  replacement.add_entry(make_texture());
  replacement.add_entry(make_texture());
  EXPECT_FALSE(replacement.pack(path));

  EXPECT_EQ(std::filesystem::file_size(path), size_before);
  EXPECT_EQ(AssetFile::read_source_hash(path).value_or(0), 11u);
  EXPECT_TRUE(AssetFile::unpack(path).has_value());

  std::filesystem::remove_all(temp_path);
  EXPECT_TRUE(replacement.pack(path));
  EXPECT_EQ(AssetFile::read_source_hash(path).value_or(0), 22u);
  EXPECT_FALSE(std::filesystem::exists(temp_path));
}

TEST_F(AssetFileTest, RejectsAPackWithABadSignature) {
  auto file = AssetFile{};
  file.add_entry(make_texture());

  const auto path = directory / "corrupt.oxpack";
  ASSERT_TRUE(file.pack(path));

  auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
  const auto garbage = std::array<u8, 32>{};
  out.write(reinterpret_cast<const c8*>(garbage.data()), garbage.size());
  out.close();

  EXPECT_FALSE(AssetFile::unpack(path).has_value());
}

// a flat image is what a fixed-rate block format can't shrink, and what the pack's compression is for
TEST_F(AssetFileTest, CompressesAPackByDefault) {
  auto texture = make_texture();
  texture.mips[0].pixels.assign(1_u64 << 20, 0x11);

  auto file = AssetFile{};
  file.add_entry(std::move(texture));

  const auto path = directory / "flat.oxpack";
  ASSERT_TRUE(file.pack(path));
  EXPECT_LT(std::filesystem::file_size(path), 1_u64 << 16);

  auto read = AssetFile::unpack(path);
  ASSERT_TRUE(read.has_value());
  EXPECT_TRUE(read->flags & AssetFileFlags::Zstd);

  const auto* read_texture = std::get_if<TextureData>(&read->entries[0].data);
  ASSERT_NE(read_texture, nullptr);
  ASSERT_EQ(read_texture->mips[0].pixels.size(), 1_u64 << 20);
  EXPECT_EQ(read_texture->mips[0].pixels.front(), 0x11);
  EXPECT_EQ(read_texture->mips[0].pixels.back(), 0x11);
}

TEST_F(AssetFileTest, ReadsAnUncompressedPack) {
  auto texture = make_texture();
  texture.mips[0].pixels.assign(1_u64 << 16, 0x22);

  auto file = AssetFile{.flags = AssetFileFlags::None};
  file.add_entry(std::move(texture));

  const auto path = directory / "raw.oxpack";
  ASSERT_TRUE(file.pack(path));
  EXPECT_GT(std::filesystem::file_size(path), 1_u64 << 16);

  auto read = AssetFile::unpack(path);
  ASSERT_TRUE(read.has_value());
  EXPECT_FALSE(read->flags & AssetFileFlags::Zstd);

  const auto* read_texture = std::get_if<TextureData>(&read->entries[0].data);
  ASSERT_NE(read_texture, nullptr);
  EXPECT_EQ(read_texture->mips[0].pixels.size(), 1_u64 << 16);
}

TEST_F(AssetFileTest, RejectsATruncatedCompressedPack) {
  auto file = AssetFile{};
  file.add_entry(make_model());

  const auto path = directory / "truncated.oxpack";
  ASSERT_TRUE(file.pack(path));
  const auto size = std::filesystem::file_size(path);
  std::filesystem::resize_file(path, size - 8);

  EXPECT_FALSE(AssetFile::unpack(path).has_value());
}

TEST_F(AssetFileTest, RejectsACorruptCompressedPayload) {
  auto file = AssetFile{};
  file.add_entry(make_model());

  const auto path = directory / "garbled.oxpack";
  ASSERT_TRUE(file.pack(path));

  auto bytes = std::vector<u8>{};
  {
    auto in = std::ifstream(path, std::ios::binary);
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  }
  // the header is the magic, the version, the flags, the source hash and where the metadata is, the first zstd frame
  // starts right after
  constexpr auto header_size = AssetFileHeader::SERIALIZED_SIZE;
  ASSERT_GT(bytes.size(), header_size + 4);
  for (auto i = header_size; i < header_size + 4; i++) {
    bytes[i] = 0xFF;
  }
  {
    auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  EXPECT_FALSE(AssetFile::unpack(path).has_value());
}

TEST_F(AssetFileTest, KeepsTheSourceHashInTheHeader) {
  auto file = AssetFile{.source_hash = 0x0123456789ABCDEF_u64};
  file.add_entry(make_model());

  const auto path = directory / "hashed.oxpack";
  ASSERT_TRUE(file.pack(path));
  const auto read_hash = AssetFile::read_source_hash(path);
  ASSERT_TRUE(read_hash.has_value());
  EXPECT_EQ(*read_hash, 0x0123456789ABCDEF_u64);

  const auto unpacked = AssetFile::unpack(path);
  ASSERT_TRUE(unpacked.has_value());
  EXPECT_EQ(unpacked->source_hash, 0x0123456789ABCDEF_u64);
  EXPECT_FALSE(AssetFile::read_source_hash(directory / "missing.oxpack").has_value());
}

TEST_F(AssetFileTest, PacksAndUnpacksAScene) {
  const auto uuid = PackedUUID{.bytes = {7, 7, 7}};
  auto file = AssetFile{};
  file.add_entry(SceneData{.name = "main_scene.oxscene", .json = R"({"name":"Main","entities":[]})"}, uuid);

  const auto path = directory / "scene.oxpack";
  ASSERT_TRUE(file.pack(path));

  const auto read = AssetFile::unpack(path);
  ASSERT_TRUE(read.has_value());
  ASSERT_EQ(read->entries.size(), 1);
  EXPECT_EQ(read->entries[0].type, AssetType::Scene);
  EXPECT_EQ(read->entries[0].uuid.bytes, uuid.bytes);

  const auto* scene = std::get_if<SceneData>(&read->entries[0].data);
  ASSERT_NE(scene, nullptr);
  EXPECT_EQ(scene->name, "main_scene.oxscene");
  EXPECT_EQ(scene->json, R"({"name":"Main","entities":[]})");
}

TEST_F(AssetFileTest, RoundTripsAPackedUUID) {
  const auto uuid = UUID::generate_random();
  EXPECT_EQ(PackedUUID::pack(uuid).unpack(), uuid);
}

// a mesh whose blob is [head | LOD0 indices | tail] with the indices where `lods[0]` says, filled with bytes that tell
// every position apart
static auto make_chunked_mesh(std::string name, u32 head, u32 index_count, u32 tail, u32 collision_floats, u8 seed)
  -> ModelData::Mesh {
  auto mesh = ModelData::Mesh{};
  mesh.name = std::move(name);
  mesh.vertex_count = 8;
  mesh.lod_count = 1;
  mesh.lods[0].indices = head;
  mesh.lods[0].indices_count = index_count;
  mesh.blob.resize(head + index_count * sizeof(u32) + tail);
  for (auto i = 0_sz; i < mesh.blob.size(); i++) {
    mesh.blob[i] = static_cast<u8>(seed + i * 7 + (i >> 8));
  }

  for (auto i = 0_u32; i < collision_floats; i++) {
    mesh.collision_positions.push_back(static_cast<f32>(seed) + static_cast<f32>(i) * 0.5f);
  }

  return mesh;
}

static auto make_chunked_model() -> ModelData {
  auto model = ModelData{};
  model.name = "chunked";
  // indices in the middle, at the very start, at the very end, none at all, and an empty mesh
  model.meshes.push_back(make_chunked_mesh("middle", 64, 300, 4096, 99, 1));
  model.meshes.push_back(make_chunked_mesh("front", 0, 12, 100, 3, 2));
  model.meshes.push_back(make_chunked_mesh("back", 256, 30, 0, 0, 3));
  model.meshes.push_back(make_chunked_mesh("no_indices", 40, 0, 5000, 12, 4));
  model.meshes.push_back(make_chunked_mesh("empty", 0, 0, 0, 0, 5));
  model.mesh_groups.push_back({.name = "root", .mesh_indices = {0, 1, 2, 3, 4}});

  return model;
}

static auto read_file_bytes(const std::filesystem::path& path) -> std::vector<u8> {
  auto in = std::ifstream(path, std::ios::binary);

  return std::vector<u8>(std::istreambuf_iterator<c8>(in), std::istreambuf_iterator<c8>());
}

static auto get_model(const AssetFile& file, usize index = 0) -> const ModelData* {
  return std::get_if<ModelData>(&file.entries[index].data);
}

TEST_F(AssetFileTest, ChunkedPackRoundTripsThroughUnpack) {
  for (const auto flags : {AssetFileFlags::Zstd, AssetFileFlags::None}) {
    const auto input = make_chunked_model();
    auto file = AssetFile{.flags = flags, .source_hash = 77};
    file.add_entry(make_chunked_model());
    file.add_entry(make_texture());

    const auto path = directory / "chunked.oxpack";
    ASSERT_TRUE(file.pack(path));

    const auto read = AssetFile::unpack(path);
    ASSERT_TRUE(read.has_value());
    EXPECT_EQ(read->source_hash, 77u);
    ASSERT_EQ(read->entries.size(), 2u);
    const auto* model = get_model(*read);
    ASSERT_NE(model, nullptr);
    ASSERT_EQ(model->meshes.size(), input.meshes.size());
    for (auto i = 0_sz; i < input.meshes.size(); i++) {
      EXPECT_EQ(model->meshes[i].name, input.meshes[i].name);
      EXPECT_EQ(model->meshes[i].blob, input.meshes[i].blob) << input.meshes[i].name;
      EXPECT_EQ(model->meshes[i].collision_positions, input.meshes[i].collision_positions) << input.meshes[i].name;
      EXPECT_EQ(model->meshes[i].lods[0].indices, input.meshes[i].lods[0].indices);
      EXPECT_EQ(model->meshes[i].lods[0].indices_count, input.meshes[i].lods[0].indices_count);
      EXPECT_EQ(model->meshes[i].blob_chunk, AssetChunk{});
      EXPECT_EQ(model->meshes[i].lod0_indices_chunk, AssetChunk{});
    }

    const auto* texture = std::get_if<TextureData>(&read->entries[1].data);
    ASSERT_NE(texture, nullptr);
    EXPECT_THAT(texture->mips[0].pixels, ::testing::ElementsAre(0xAA, 0xBB));
  }
}

TEST_F(AssetFileTest, ChunkedPackRoundTripsThroughOpenDeferred) {
  for (const auto flags : {AssetFileFlags::Zstd, AssetFileFlags::None}) {
    const auto input = make_chunked_model();
    auto file = AssetFile{.flags = flags, .source_hash = 5};
    file.add_entry(make_chunked_model());

    const auto path = directory / "deferred.oxpack";
    ASSERT_TRUE(file.pack(path));

    auto deferred = AssetFile::open_deferred(path);
    ASSERT_TRUE(deferred.has_value());
    ASSERT_NE(deferred->reader, nullptr);
    EXPECT_EQ(deferred->file.source_hash, 5u);
    EXPECT_EQ(deferred->reader->header().source_hash, 5u);
    const auto* model = get_model(deferred->file);
    ASSERT_NE(model, nullptr);
    ASSERT_EQ(model->meshes.size(), input.meshes.size());

    for (auto i = 0_sz; i < input.meshes.size(); i++) {
      const auto& expected = input.meshes[i];
      const auto& mesh = model->meshes[i];
      SCOPED_TRACE(expected.name);
      EXPECT_TRUE(mesh.blob.empty());
      EXPECT_TRUE(mesh.collision_positions.empty());

      const auto layout = mesh.chunked_layout();
      ASSERT_TRUE(layout.has_value());
      EXPECT_EQ(layout->blob_size(), expected.blob.size());
      EXPECT_EQ(
        layout->head_size,
        expected.lods[0].indices_count == 0 ? expected.blob.size() : expected.lods[0].indices
      );
      EXPECT_EQ(mesh.lod0_indices_chunk.size, expected.lods[0].indices_count * sizeof(u32));

      // the three chunks, each on its own
      const auto head = std::span<const u8>(expected.blob).first(layout->head_size);
      const auto indices = std::span<const u8>(expected.blob).subspan(layout->head_size, layout->indices_size);
      const auto tail = std::span<const u8>(expected.blob).last(layout->tail_size);
      auto indices_read = std::vector<u8>(mesh.lod0_indices_chunk.size);
      ASSERT_TRUE(deferred->reader->read_chunk(mesh.lod0_indices_chunk, indices_read).has_value());
      EXPECT_TRUE(std::ranges::equal(indices_read, indices));

      auto blob_part = std::vector<u8>(mesh.blob_chunk.size);
      ASSERT_TRUE(deferred->reader->read_chunk(mesh.blob_chunk, blob_part).has_value());
      auto head_and_tail = std::vector<u8>(head.begin(), head.end());
      head_and_tail.insert(head_and_tail.end(), tail.begin(), tail.end());
      EXPECT_EQ(blob_part, head_and_tail);

      // and the blob put back together
      auto blob = std::vector<u8>(layout->blob_size());
      ASSERT_TRUE(deferred->reader->read_mesh_blob(mesh, blob).has_value());
      EXPECT_EQ(blob, expected.blob);

      const auto collision = deferred->reader->read_mesh_collision_positions(mesh);
      ASSERT_TRUE(collision.has_value());
      EXPECT_EQ(*collision, expected.collision_positions);

      // a destination of the wrong size is refused rather than overrun
      auto small = std::vector<u8>(layout->blob_size() + 1);
      EXPECT_FALSE(deferred->reader->read_mesh_blob(mesh, small).has_value());
    }
  }
}

TEST_F(AssetFileTest, PackOutputIsDeterministic) {
  auto first = AssetFile{.source_hash = 1};
  first.add_entry(make_chunked_model());
  first.add_entry(make_model());
  first.add_entry(make_texture());
  auto second = AssetFile{.source_hash = 1};
  second.add_entry(make_chunked_model());
  second.add_entry(make_model());
  second.add_entry(make_texture());

  ASSERT_TRUE(first.pack(directory / "a.oxpack"));
  ASSERT_TRUE(second.pack(directory / "b.oxpack"));
  // and the same file packed again
  ASSERT_TRUE(first.pack(directory / "c.oxpack"));

  const auto a = read_file_bytes(directory / "a.oxpack");
  EXPECT_FALSE(a.empty());
  EXPECT_EQ(a, read_file_bytes(directory / "b.oxpack"));
  EXPECT_EQ(a, read_file_bytes(directory / "c.oxpack"));
}

TEST_F(AssetFileTest, WriterTakesChunksFromManyThreads) {
  constexpr auto thread_count = 8;
  constexpr auto chunks_per_thread = 12;

  const auto path = directory / "threads.oxpack";
  auto writer = AssetFileWriter();
  ASSERT_TRUE(writer.begin(path).has_value());

  struct Written {
    AssetChunk chunk = {};
    std::vector<u8> bytes = {};
  };
  auto written = std::vector<std::vector<Written>>(thread_count);
  auto meshes = std::vector<ModelData::Mesh>(thread_count);
  auto expected_meshes = std::vector<ModelData::Mesh>(thread_count);
  auto failures = std::atomic<u32>(0);

  auto threads = std::vector<std::thread>();
  for (auto t = 0_u32; t < thread_count; t++) {
    threads.emplace_back([&, t] {
      for (auto c = 0_u32; c < chunks_per_thread; c++) {
        auto bytes = std::vector<u8>(1000 + t * 331 + c * 977);
        for (auto i = 0_sz; i < bytes.size(); i++) {
          bytes[i] = static_cast<u8>(t * 31 + c * 17 + i / 3);
        }

        const auto chunk = writer.append_chunk(bytes);
        if (!chunk) {
          failures++;
          continue;
        }

        written[t].push_back({.chunk = *chunk, .bytes = std::move(bytes)});
      }

      expected_meshes[t] = make_chunked_mesh("mesh" + std::to_string(t), 32, 100 + t, 500, 30 + t, static_cast<u8>(t));
      meshes[t] = expected_meshes[t];
      if (!writer.append_mesh(meshes[t], true)) {
        failures++;
      }
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }
  ASSERT_EQ(failures.load(), 0u);

  auto model = ModelData{.name = "threaded"};
  model.meshes = meshes;
  for (const auto& mesh : model.meshes) {
    EXPECT_TRUE(mesh.blob.empty());
  }

  auto entries = std::vector<AssetFileEntry>();
  entries.push_back({.type = AssetType::Model, .data = std::move(model)});
  ASSERT_TRUE(writer.finish(entries, 9).has_value());
  EXPECT_FALSE(std::filesystem::exists(directory / "threads.oxpack.tmp"));

  const auto deferred = AssetFile::open_deferred(path);
  ASSERT_TRUE(deferred.has_value());
  EXPECT_EQ(deferred->file.source_hash, 9u);
  for (const auto& per_thread : written) {
    EXPECT_EQ(per_thread.size(), static_cast<usize>(chunks_per_thread));
    for (const auto& item : per_thread) {
      auto read = std::vector<u8>(item.chunk.size);
      ASSERT_TRUE(deferred->reader->read_chunk(item.chunk, read).has_value());
      EXPECT_EQ(read, item.bytes);
    }
  }

  const auto* read_model = get_model(deferred->file);
  ASSERT_NE(read_model, nullptr);
  ASSERT_EQ(read_model->meshes.size(), static_cast<usize>(thread_count));
  for (auto t = 0_sz; t < thread_count; t++) {
    auto blob = std::vector<u8>(expected_meshes[t].blob.size());
    ASSERT_TRUE(deferred->reader->read_mesh_blob(read_model->meshes[t], blob).has_value());
    EXPECT_EQ(blob, expected_meshes[t].blob);
    const auto collision = deferred->reader->read_mesh_collision_positions(read_model->meshes[t]);
    ASSERT_TRUE(collision.has_value());
    EXPECT_EQ(*collision, expected_meshes[t].collision_positions);
  }

  // the same pack read whole
  const auto unpacked = AssetFile::unpack(path);
  ASSERT_TRUE(unpacked.has_value());
  EXPECT_EQ(get_model(*unpacked)->meshes[3].blob, expected_meshes[3].blob);
}

TEST_F(AssetFileTest, MeshesCompressedOnThreadsAndAppendedInOrderMatchSequentialAppends) {
  constexpr auto mesh_count = 6_u32;
  const auto make_meshes = [] {
    auto meshes = std::vector<ModelData::Mesh>();
    for (auto i = 0_u32; i < mesh_count; i++) {
      meshes.push_back(make_chunked_mesh("mesh" + std::to_string(i), 32, 100 + i * 7, 500, 30 + i, static_cast<u8>(i)));
    }

    return meshes;
  };

  const auto finish =
    [&](AssetFileWriter& writer, std::vector<ModelData::Mesh> meshes, const std::filesystem::path& path) {
      auto entries = std::vector<AssetFileEntry>();
      entries.push_back({.type = AssetType::Model, .data = ModelData{.name = "ordered", .meshes = std::move(meshes)}});
      ASSERT_TRUE(writer.finish(entries, 3).has_value());
      ASSERT_TRUE(std::filesystem::exists(path));
    };

  const auto sequential_path = directory / "sequential.oxpack";
  {
    auto writer = AssetFileWriter();
    ASSERT_TRUE(writer.begin(sequential_path).has_value());
    auto meshes = make_meshes();
    for (auto& mesh : meshes) {
      ASSERT_TRUE(writer.append_mesh(mesh, false).has_value());
    }

    finish(writer, std::move(meshes), sequential_path);
  }

  const auto threaded_path = directory / "threaded.oxpack";
  {
    auto writer = AssetFileWriter();
    ASSERT_TRUE(writer.begin(threaded_path).has_value());
    auto meshes = make_meshes();
    auto compressed = std::vector<CompressedMesh>(mesh_count);
    auto failures = std::atomic<u32>(0);

    // compressed in the reverse of the order they are written in, each on its own thread
    auto threads = std::vector<std::thread>();
    for (auto i = mesh_count; i-- > 0;) {
      threads.emplace_back([&, i] {
        auto result = writer.compress_mesh(meshes[i], true);
        if (result) {
          compressed[i] = std::move(*result);
        } else {
          failures++;
        }
      });
    }

    for (auto& thread : threads) {
      thread.join();
    }

    ASSERT_EQ(failures.load(), 0u);
    for (auto i = 0_u32; i < mesh_count; i++) {
      EXPECT_TRUE(meshes[i].blob.empty());
      ASSERT_TRUE(writer.append_compressed_mesh(compressed[i], meshes[i]).has_value());
    }

    finish(writer, std::move(meshes), threaded_path);
  }

  EXPECT_EQ(read_file_bytes(sequential_path), read_file_bytes(threaded_path));
}

TEST_F(AssetFileTest, RejectsATruncatedChunkedPackThroughBothPaths) {
  auto file = AssetFile{};
  file.add_entry(make_chunked_model());
  const auto path = directory / "cut.oxpack";
  ASSERT_TRUE(file.pack(path));
  const auto size = std::filesystem::file_size(path);

  for (const auto cut : {size - 8, size / 2, 10_u64, 0_u64}) {
    std::filesystem::copy_file(path, directory / "copy.oxpack", std::filesystem::copy_options::overwrite_existing);
    std::filesystem::resize_file(directory / "copy.oxpack", cut);
    EXPECT_FALSE(AssetFile::unpack(directory / "copy.oxpack").has_value()) << cut;
    EXPECT_FALSE(AssetFile::open_deferred(directory / "copy.oxpack").has_value()) << cut;
  }
}

TEST_F(AssetFileTest, RejectsAChunkRefOutsideTheFileThroughBothPaths) {
  const auto bad_chunks = std::to_array<AssetChunk>({
    {.offset = 1_u64 << 40, .stored_size = 16, .size = 16},
    {.offset = 4, .stored_size = 16, .size = 16},
    {.offset = ~0_u64 - 4, .stored_size = 16, .size = 16},
    {.offset = AssetFileHeader::SERIALIZED_SIZE, .stored_size = ~0_u64, .size = 16},
  });

  for (const auto& bad : bad_chunks) {
    const auto path = directory / "outside.oxpack";
    auto writer = AssetFileWriter();
    ASSERT_TRUE(writer.begin(path).has_value());
    auto mesh = make_chunked_mesh("bad", 0, 0, 16, 0, 1);
    ASSERT_TRUE(writer.append_mesh(mesh, true).has_value());
    mesh.blob_chunk = bad;
    auto model = ModelData{};
    model.meshes.push_back(mesh);
    auto entries = std::vector<AssetFileEntry>();
    entries.push_back({.type = AssetType::Model, .data = std::move(model)});
    ASSERT_TRUE(writer.finish(entries).has_value());

    EXPECT_FALSE(AssetFile::unpack(path).has_value()) << bad.offset;
    EXPECT_FALSE(AssetFile::open_deferred(path).has_value()) << bad.offset;
  }

  // a reader that opened fine still refuses a bad ref handed to it afterwards
  auto file = AssetFile{};
  file.add_entry(make_chunked_model());
  const auto path = directory / "good.oxpack";
  ASSERT_TRUE(file.pack(path));
  const auto deferred = AssetFile::open_deferred(path);
  ASSERT_TRUE(deferred.has_value());
  auto out = std::vector<u8>(16);
  for (const auto& bad : bad_chunks) {
    EXPECT_FALSE(deferred->reader->read_chunk(bad, out).has_value());
  }
  EXPECT_FALSE(deferred->reader->read_chunk(AssetChunk{}, out).has_value());
}

TEST_F(AssetFileTest, FailsCleanlyOnACorruptChunk) {
  auto file = AssetFile{};
  file.add_entry(make_chunked_model());
  const auto path = directory / "garbled_chunk.oxpack";
  ASSERT_TRUE(file.pack(path));

  auto deferred = AssetFile::open_deferred(path);
  ASSERT_TRUE(deferred.has_value());
  const auto chunk = get_model(deferred->file)->meshes[0].blob_chunk;
  ASSERT_GT(chunk.stored_size, 16u);
  // the mapping has to go before the file can be rewritten
  deferred.reset();

  auto bytes = read_file_bytes(path);
  // the frame header is intact so the ref still validates, its blocks are what goes
  for (auto i = chunk.offset + 12; i < chunk.offset + chunk.stored_size; i++) {
    bytes[i] = 0xFF;
  }
  {
    auto out = std::ofstream(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const c8*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
  }

  EXPECT_FALSE(AssetFile::unpack(path).has_value());
  const auto garbled = AssetFile::open_deferred(path);
  ASSERT_TRUE(garbled.has_value());
  const auto& mesh = get_model(garbled->file)->meshes[0];
  auto blob = std::vector<u8>(mesh.blob_chunk.size + mesh.lod0_indices_chunk.size);
  EXPECT_FALSE(garbled->reader->read_mesh_blob(mesh, blob).has_value());
  auto part = std::vector<u8>(mesh.blob_chunk.size);
  EXPECT_FALSE(garbled->reader->read_chunk(mesh.blob_chunk, part).has_value());
}

TEST_F(AssetFileTest, UnfinishedWriterLeavesNoTempFileAndTheOldPack) {
  auto good = AssetFile{.source_hash = 11};
  good.add_entry(make_texture());
  const auto path = directory / "keep.oxpack";
  ASSERT_TRUE(good.pack(path));
  const auto size_before = std::filesystem::file_size(path);

  auto temp_path = path;
  temp_path += ".tmp";
  {
    auto writer = AssetFileWriter();
    ASSERT_TRUE(writer.begin(path).has_value());
    const auto bytes = std::vector<u8>(1000, 3);
    ASSERT_TRUE(writer.append_chunk(bytes).has_value());
    EXPECT_TRUE(std::filesystem::exists(temp_path));
  }

  EXPECT_FALSE(std::filesystem::exists(temp_path));
  EXPECT_EQ(std::filesystem::file_size(path), size_before);
  EXPECT_EQ(AssetFile::read_source_hash(path).value_or(0), 11u);

  // an explicit abort does the same, and a spent writer refuses more work
  auto writer = AssetFileWriter();
  ASSERT_TRUE(writer.begin(path).has_value());
  writer.abort();
  EXPECT_FALSE(std::filesystem::exists(temp_path));
  EXPECT_FALSE(writer.append_chunk(std::vector<u8>(8, 1)).has_value());
  EXPECT_FALSE(writer.finish({}).has_value());
  EXPECT_EQ(std::filesystem::file_size(path), size_before);
}

TEST_F(AssetFileTest, RefusesToPackADeferredMesh) {
  auto file = AssetFile{};
  file.add_entry(make_chunked_model());
  const auto path = directory / "source.oxpack";
  ASSERT_TRUE(file.pack(path));

  auto deferred = AssetFile::open_deferred(path);
  ASSERT_TRUE(deferred.has_value());
  const auto other = directory / "copy.oxpack";
  std::filesystem::copy_file(path, other);
  const auto size_before = std::filesystem::file_size(other);
  EXPECT_FALSE(deferred->file.pack(other));
  EXPECT_EQ(std::filesystem::file_size(other), size_before);
  EXPECT_FALSE(std::filesystem::exists(directory / "copy.oxpack.tmp"));
}
