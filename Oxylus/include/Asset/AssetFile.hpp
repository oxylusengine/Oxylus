#pragma once

#include <array>
#include <expected>
#include <filesystem>
#include <memory>
#include <span>
#include <utility>
#include <string>
#include <vir/ShaderLayout.hpp>
#include <zpp_bits.h>

#include "Asset/Material.hpp"
#include "Asset/ShaderFeature.hpp"
#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "Core/UUID.hpp"
#include "Render/GPU/Shared.hpp"

namespace ox {
struct Skeleton;
struct AnimationClip;

// one independently compressed block of a pack, stored as its own zstd frame when the pack is compressed. `offset` is
// from the start of the file, `stored_size` is what sits on disk and `size` what it expands to. A zero `size` is an
// empty chunk and has nothing on disk
struct AssetChunk {
  u64 offset = 0;
  u64 stored_size = 0;
  u64 size = 0;

  auto operator==(const AssetChunk&) const -> bool = default;
};

// how a mesh blob falls apart into its pack chunks. The blob is [head | LOD0 indices | tail]: the indices are the u32
// list at `lods[0].indices`, `indices_count` long, and head and tail are everything before and after it. The blob chunk
// holds head then tail back to back, the indices have a chunk of their own, and putting them back between the two gives
// the original blob byte for byte, so every offset stored in the mesh stays valid
struct MeshBlobLayout {
  u64 head_size = 0;
  u64 indices_size = 0;
  u64 tail_size = 0;

  constexpr auto blob_size(this const MeshBlobLayout& self) -> u64 {
    return self.head_size + self.indices_size + self.tail_size;
  }
};

// a chunk that is compressed but not written yet. `stored` is the zstd frame (or the plain bytes when the writer
// doesn't compress), `size` is what it expands to, and a zero `size` is an empty chunk with nothing stored
struct CompressedChunk {
  std::vector<u8> stored = {};
  u64 size = 0;
};

// the three chunks of one mesh, compressed and waiting for their turn in the file
struct CompressedMesh {
  CompressedChunk blob = {};
  CompressedChunk lod0_indices = {};
  CompressedChunk collision_positions = {};

  // what the chunks hold in memory right now
  auto stored_bytes(this const CompressedMesh& self) -> u64 {
    return self.blob.stored.size() + self.lod0_indices.stored.size() + self.collision_positions.stored.size();
  }
};

struct PackedUUID {
  std::array<u8, 16> bytes = {};

  static auto pack(const UUID& uuid) -> PackedUUID;
  auto unpack(this const PackedUUID& self) -> UUID;
};

enum class AssetType : u32 {
  None = 0,
  Shader,
  Model,
  Texture,
  Material,
  Font,
  Scene,
  Audio,
  // retired with Lua scripting, kept so the values after it stay put
  Script,
  Terrain,
  ParticleSystem,
  Skeleton,
  Animation,
  Cinematic,
  UI,
};

constexpr static u32 ASSET_TYPE_COUNT = std::to_underlying(AssetType::UI) + 1;

constexpr auto is_exportable(const AssetType type) -> bool {
  return type == AssetType::Material || type == AssetType::ParticleSystem || type == AssetType::Cinematic ||
         type == AssetType::Scene || type == AssetType::Terrain;
}

struct NoneAsset {
  using serialize_id = zpp::bits::serialization_id<AssetType::None>;
};

enum class ShaderStage : u32 {
  None = 0,
  Vertex,
  Hull,
  Domain,
  Geometry,
  Fragment,
  Compute,
  RayGeneration,
  Intersection,
  AnyHit,
  ClosestHit,
  Miss,
  Callable,
  Mesh,
  Amplification,
};

struct ShaderEntryPointData {
  std::string name = {};
  ShaderStage shader_stage = ShaderStage::None;
  std::vector<u32> spirv = {};
  vir::ShaderLayout layout = {};
};

struct ShaderPipelineData {
  using serialize_id = zpp::bits::serialization_id<AssetType::Shader>;

  std::string module_name = "";
  std::vector<ShaderEntryPointData> entry_points = {};
  ShaderFeatureFlag required_features = ShaderFeatureFlag::None;
};

struct TextureMipData {
  u32 width = 0;
  u32 height = 0;
  std::vector<u8> pixels = {};
};

struct TextureData {
  using serialize_id = zpp::bits::serialization_id<AssetType::Texture>;

  std::string name = {};
  u32 vk_format = 0;
  u32 width = 0;
  u32 height = 0;
  u32 layer_count = 1;
  std::vector<TextureMipData> mips = {};
  // vir::ComponentSwizzle per channel for the view, all identity unless the pack stores fewer channels than it is
  // sampled with (a one-channel BC4 reads back as rrr1)
  std::array<u8, 4> components = {};
};

struct SceneData {
  using serialize_id = zpp::bits::serialization_id<AssetType::Scene>;

  std::string name = {};
  // the scene as the editor saved it, checked and minified by the cook. A binary form of its own would replace this,
  // and only the cooker and `Scene::load_from_file` read it
  std::string json = {};
};

struct UIData {
  using serialize_id = zpp::bits::serialization_id<AssetType::UI>;

  std::string name = {};
  // the file as written, RmlUi parses it when a document loads
  std::string text = {};
};

struct FontData {
  using serialize_id = zpp::bits::serialization_id<AssetType::Font>;

  std::string name = {};
  // the font file as written, rasterized at runtime by whoever loads it (RmlUi, ImGui)
  std::vector<u8> bytes = {};
};

enum class ModelLightType : u32 {
  Directional = 0,
  Spot,
  Point,
};

struct ModelData {
  using serialize_id = zpp::bits::serialization_id<AssetType::Model>;

  constexpr static auto INVALID_INDEX = ~0_u32;

  struct Mesh {
    std::string name = {};
    // static meshes store positions as snorm16 relative to `bounds_center` and half of `bounds_extent`, skinned ones
    // keep half floats. `blas_transform_offset` is the 3x4 row major affine that turns the snorm values back into
    // positions for the BLAS build, 16 byte aligned, zero on a skinned mesh
    u64 vertex_positions_offset = 0;
    u64 blas_transform_offset = 0;
    u64 vertex_normals_offset = 0;
    u64 texture_coords_offset = 0;
    u32 vertex_count = 0;
    u32 lod_count = 0;
    u64 lod_metadata_offset = 0;
    // both zero on a static mesh, and `has_skin` is what says which
    u64 skin_joint_indices_offset = 0;
    u64 skin_weights_offset = 0;
    bool has_skin = false;
    // widest bind-pose reach of any bone this mesh is weighted to, which is what inflates the
    // animated culling bounds
    f32 max_bone_influence_radius = 0.0f;
    bool has_texture_coords = false;
    std::array<f32, 3> bounds_center = {};
    std::array<f32, 3> bounds_extent = {};
    std::array<GPU::MeshLOD, GPU::Mesh::MAX_LODS> lods = {};
    std::vector<u8> blob = {};
    // LOD0 vertices, un-quantized, so physics can build a shape. Positions are xyz triples in the
    // order the LOD0 index list in the blob refers to, and only LOD0 stores an index list
    std::vector<f32> collision_positions = {};
    u32 material_index = INVALID_INDEX;
    // where the three big arrays sit in a pack, and all a mesh carries of them while it is only opened (`blob` and
    // `collision_positions` are empty then). They stay empty on a mesh built in memory until it is packed. See
    // `MeshBlobLayout` for what the blob chunk holds
    AssetChunk blob_chunk = {};
    AssetChunk lod0_indices_chunk = {};
    AssetChunk collision_positions_chunk = {};

    // the layout of a blob of `total_size` bytes, nullopt when the LOD0 index list doesn't fit inside it
    auto blob_layout(this const Mesh& self, u64 total_size) -> option<MeshBlobLayout> {
      const auto indices_size = static_cast<u64>(self.lods[0].indices_count) * sizeof(u32);
      if (indices_size == 0) {
        return MeshBlobLayout{.head_size = total_size};
      }

      const auto head_size = static_cast<u64>(self.lods[0].indices);
      if (head_size > total_size || indices_size > total_size - head_size) {
        return nullopt;
      }

      return MeshBlobLayout{
        .head_size = head_size,
        .indices_size = indices_size,
        .tail_size = total_size - head_size - indices_size,
      };
    }

    // the layout of a mesh that lives in a pack, nullopt when its chunk refs don't agree with its LOD0 indices
    auto chunked_layout(this const Mesh& self) -> option<MeshBlobLayout> {
      auto layout = self.blob_layout(self.blob_chunk.size + self.lod0_indices_chunk.size);
      if (!layout || layout->indices_size != self.lod0_indices_chunk.size) {
        return nullopt;
      }

      return layout;
    }

    constexpr static auto serialize(auto& archive, auto& self) -> zpp::bits::errc {
      return archive(
        self.name,
        self.vertex_positions_offset,
        self.blas_transform_offset,
        self.vertex_normals_offset,
        self.texture_coords_offset,
        self.vertex_count,
        self.lod_count,
        self.lod_metadata_offset,
        self.skin_joint_indices_offset,
        self.skin_weights_offset,
        self.has_skin,
        self.max_bone_influence_radius,
        self.has_texture_coords,
        self.bounds_center,
        self.bounds_extent,
        self.lods,
        self.material_index,
        self.blob_chunk,
        self.lod0_indices_chunk,
        self.collision_positions_chunk
      );
    }
  };

  struct Material {
    std::string name = {};
    PackedUUID uuid = {};
    std::array<f32, 4> albedo_color = {1.0f, 1.0f, 1.0f, 1.0f};
    std::array<f32, 3> emissive_color = {0.0f, 0.0f, 0.0f};
    std::array<f32, 2> uv_size = {1.0f, 1.0f};
    std::array<f32, 2> uv_offset = {0.0f, 0.0f};
    f32 roughness_factor = 1.0f;
    f32 metallic_factor = 0.0f;
    f32 alpha_cutoff = 0.1f;
    f32 normal_scale = 1.0f;
    f32 occlusion_strength = 1.0f;
    AlphaMode alpha_mode = AlphaMode::Opaque;
    SamplingMode sampling_mode = SamplingMode::LinearRepeated;
    bool flip_normal_y = false;
    bool double_sided = false;
    f32 transmission_factor = 0.0f;
    f32 ior = 1.5f;
    f32 thickness_factor = 0.0f;
    std::array<f32, 3> attenuation_color = {1.0f, 1.0f, 1.0f};
    f32 attenuation_distance = 0.0f;
    u32 albedo_texture_index = INVALID_INDEX;
    u32 normal_texture_index = INVALID_INDEX;
    u32 emissive_texture_index = INVALID_INDEX;
    u32 metallic_roughness_texture_index = INVALID_INDEX;
    u32 occlusion_texture_index = INVALID_INDEX;
    u32 transmission_texture_index = INVALID_INDEX;
    u32 thickness_texture_index = INVALID_INDEX;
  };

  // The compiler leaves `uuid` null; the editor stamps it before the pack is written, so the engine
  // never has to resolve a sub-asset by path or index.
  struct Texture {
    std::string name = {};
    PackedUUID uuid = {};
    bool is_srgb = true;
  };

  struct Light {
    std::string name = {};
    ModelLightType type = ModelLightType::Directional;
    std::array<f32, 3> color = {1.0f, 1.0f, 1.0f};
    f32 intensity = 1.0f;
    bool has_range = false;
    f32 range = 0.0f;
    bool has_inner_cone_angle = false;
    f32 inner_cone_angle = 0.0f;
    bool has_outer_cone_angle = false;
    f32 outer_cone_angle = 0.0f;
  };

  // rotation is xyzw, and scale is uniform in `translation_scale.w`, matching BoneTransform
  struct BoneTransform {
    std::array<f32, 4> rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    std::array<f32, 4> translation_scale = {0.0f, 0.0f, 0.0f, 1.0f};
  };

  struct Skeleton {
    PackedUUID uuid = {};
    std::vector<std::string> bone_names = {};
    std::vector<i32> parent_indices = {};
    std::vector<BoneTransform> parent_space_reference_pose = {};
    std::vector<BoneTransform> inverse_bind_pose = {};
    // widest bind-pose reach of any bone across the whole model, which is what inflates the
    // per-instance culling bounds enough to cover any pose
    f32 max_bone_influence_radius = 0.0f;
  };

  // a mirror of TrackDefinition with the glm types spelled out, so the disk format does not move
  // when the runtime struct does. Ranges are {start, length}.
  struct AnimationTrack {
    std::array<f32, 2> translation_range_x = {};
    std::array<f32, 2> translation_range_y = {};
    std::array<f32, 2> translation_range_z = {};
    std::array<f32, 2> scale_range = {};
    std::array<u16, 3> constant_rotation = {};
    u32 track_read_offset = 0;
    bool is_rotation_static = false;
    bool is_translation_static = false;
    bool is_scale_static = false;
  };

  struct Animation {
    std::string name = {};
    PackedUUID uuid = {};
    u32 frame_count = 0;
    f32 duration = 0.0f;
    std::vector<AnimationTrack> track_defs = {};
    std::vector<u16> compressed_pose_data = {};
    std::vector<u32> compressed_pose_offsets = {};
  };

  struct MeshGroup {
    std::string name = {};
    std::array<f32, 3> translation = {0.0f, 0.0f, 0.0f};
    std::array<f32, 4> rotation = {0.0f, 0.0f, 0.0f, 1.0f};
    std::array<f32, 3> scale = {1.0f, 1.0f, 1.0f};
    std::vector<u32> child_indices = {};
    std::vector<u32> mesh_indices = {};
    std::vector<u32> light_indices = {};
  };

  std::string name = {};
  std::vector<Mesh> meshes = {};
  std::vector<Material> materials = {};
  std::vector<Texture> textures = {};
  std::vector<Light> lights = {};
  std::vector<MeshGroup> mesh_groups = {};
  // `bone_names` empty means the source carried no skin, and then `animations` is empty too
  Skeleton skeleton = {};
  std::vector<Animation> animations = {};
  u32 default_scene_index = 0;
  // cooks before this field built one mesh per node primitive, so a glTF mesh shared by several nodes got a copy each.
  // Scenes saved then still name meshes by that numbering, and this maps each old index to the mesh it is now. Empty
  // when no primitive repeats, which leaves the numbering unchanged
  std::vector<u32> legacy_mesh_indices = {};
};

// Resolves a compiled material's texture indices against the model's texture table. Shared, so the
// engine's model load and the editor's sidecar writer cannot drift apart on what a material means.
auto to_material(const ModelData::Material& src, std::span<const UUID> textures) -> Material;
auto to_skeleton(const ModelData::Skeleton& src) -> Skeleton;
auto to_animation_clip(const ModelData::Animation& src, const UUID& skeleton_uuid) -> AnimationClip;
// the other direction, for the compiler: the pose compressor works on the runtime types, so a
// clip is built and then flattened rather than emitted in the packed layout directly
auto to_model_skeleton(const Skeleton& src) -> ModelData::Skeleton;
auto to_model_animation(const AnimationClip& src) -> ModelData::Animation;

static_assert(sizeof(GPU::Mesh) == 80);
static_assert(sizeof(GPU::MeshLOD) == 64);
static_assert(sizeof(GPU::Meshlet) == 16);
static_assert(sizeof(GPU::MeshletBounds) == 16);
static_assert(GPU::Mesh::MAX_LODS == 8);

struct AssetFileEntry {
  PackedUUID uuid = {};
  AssetType type = AssetType::None;
  std::variant<NoneAsset, ShaderPipelineData, TextureData, ModelData, SceneData, UIData, FontData> data;

  constexpr static auto serialize(auto& archive, auto& self) -> zpp::bits::errc {
    if constexpr (std::remove_cvref_t<decltype(archive)>::kind() == zpp::bits::kind::out) {
      if (auto err = archive(self.uuid, self.type); zpp::bits::failure(err))
        return err;
      return std::visit([&](auto& v) { return archive(v); }, self.data);
    } else {
      if (auto err = archive(self.uuid, self.type); zpp::bits::failure(err))
        return err;
      return archive(zpp::bits::known_id(self.type, self.data));
    }
  }
};

enum class AssetFileFlags : u32 {
  None = 0,
  // the metadata and every chunk are zstd frames. Block-compressed textures are fixed rate, so a mostly flat image is
  // many times its PNG until this squeezes it back down. Without it they are stored as they are
  Zstd = 1 << 0,
};
consteval void enable_bitmask(AssetFileFlags);

struct AssetFileHeader {
  static constexpr auto SIGNATURE = 0x4352584F_u32;
  static constexpr auto VERSION = 12_u16;
  // what the header takes on disk, which never changes: every field is fixed width
  static constexpr auto SERIALIZED_SIZE = sizeof(u32) + sizeof(u16) + sizeof(u32) + 3 * sizeof(u64);

  u32 magic = SIGNATURE; // "OXRC"
  u16 version = VERSION;
  AssetFileFlags flags = AssetFileFlags::None;
  // what the cook made the pack from, so each output can tell whether its own pack is current. The sidecar's hash is
  // shared by every output that cooks the asset. 0 for a pack no source file produced, like a shader pack
  u64 source_hash = 0;
  // the metadata frame, the entries, closes the file: [header | chunks | metadata]. Chunks sit in between with no
  // table of their own, the entries refer to them
  u64 metadata_offset = 0;
  u64 metadata_size = 0;
};

struct AssetFile;
struct DeferredAssetFile;

// an open pack, shared by whoever still has chunks to read from it. Every method may be called from several threads at
// once, a read touches nothing but the mapping and its own decompression state. Offsets and sizes come from the file,
// so they are checked and a bad one is an error, never a bad access
class AssetPackReader {
public:
  ~AssetPackReader();
  AssetPackReader(const AssetPackReader&) = delete;
  auto operator=(const AssetPackReader&) -> AssetPackReader& = delete;

  static auto open(const std::filesystem::path& path) -> std::expected<std::shared_ptr<AssetPackReader>, std::string>;

  // decompresses `chunk` into `dst`, which has to be exactly `chunk.size` bytes
  auto read_chunk(this const AssetPackReader& self, const AssetChunk& chunk, std::span<u8> dst)
    -> std::expected<void, std::string>;
  // rebuilds the whole blob of a chunked mesh into `dst`, `blob_layout.blob_size()` bytes. It is written front to
  // back with no gap, head, then LOD0 indices, then tail, so `dst` can be a staging allocation
  auto read_mesh_blob(this const AssetPackReader& self, const ModelData::Mesh& mesh, std::span<u8> dst)
    -> std::expected<void, std::string>;
  auto read_mesh_collision_positions(this const AssetPackReader& self, const ModelData::Mesh& mesh)
    -> std::expected<std::vector<f32>, std::string>;
  auto is_valid_chunk(this const AssetPackReader& self, const AssetChunk& chunk) -> bool;

  // the stored metadata frame, which is what `AssetFile::open_deferred` parses
  auto metadata(this const AssetPackReader& self) -> std::span<const u8>;
  auto header(this const AssetPackReader& self) -> const AssetFileHeader&;
  auto file_size(this const AssetPackReader& self) -> u64;

private:
  struct Impl;
  explicit AssetPackReader(std::unique_ptr<Impl> state);

  std::unique_ptr<Impl> impl;
};

struct AssetFile {
  AssetFileFlags flags = AssetFileFlags::Zstd;
  u64 source_hash = 0;
  std::vector<AssetFileEntry> entries = {};

  // reads the whole pack, chunks included: every mesh comes back with `blob` and `collision_positions` filled and its
  // chunk refs cleared
  static auto unpack(const std::filesystem::path& path) -> option<AssetFile>;
  // reads the metadata only. Meshes keep their chunk refs and their big vectors stay empty, `reader` fetches them.
  // Every ref is checked against the file here, nullopt when one is out of bounds
  static auto open_deferred(const std::filesystem::path& path) -> option<DeferredAssetFile>;
  // the header's source_hash without unpacking the rest, nullopt for a file that isn't a pack of this version
  static auto read_source_hash(const std::filesystem::path& path) -> option<u64>;
  // writes through an `AssetFileWriter`. Every mesh needs its vectors, and its chunk refs are rewritten
  auto pack(this AssetFile& self, const std::filesystem::path& path) -> bool;
  auto add_entry(this AssetFile& self, ShaderPipelineData&& entry, const PackedUUID& uuid = {}) -> void;
  auto add_entry(this AssetFile& self, TextureData&& entry, const PackedUUID& uuid = {}) -> void;
  auto add_entry(this AssetFile& self, ModelData&& entry, const PackedUUID& uuid = {}) -> void;
  auto add_entry(this AssetFile& self, SceneData&& entry, const PackedUUID& uuid = {}) -> void;
  auto add_entry(this AssetFile& self, UIData&& entry, const PackedUUID& uuid = {}) -> void;
  auto add_entry(this AssetFile& self, FontData&& entry, const PackedUUID& uuid = {}) -> void;
};

struct DeferredAssetFile {
  AssetFile file = {};
  std::shared_ptr<AssetPackReader> reader = {};
};

// writes a pack as it is made: `begin`, any number of `append_chunk` calls (from any number of threads at once), then
// `finish` with the entries that refer to them. Everything goes to `<path>.tmp` and is renamed over `path` by `finish`,
// so a failure anywhere, or a writer that is dropped before `finish`, removes the temp file and leaves the pack that
// was there alone. `append_chunk` lands chunks in whatever order the threads arrive in. A caller that needs the same
// file every run compresses on its threads (`compress_chunk`, `compress_mesh`) and then appends the results itself in
// an order of its own (`append_compressed`, `append_compressed_mesh`), which is what `AssetFile::pack` and the model
// cook do
class AssetFileWriter {
public:
  AssetFileWriter();
  ~AssetFileWriter();
  AssetFileWriter(const AssetFileWriter&) = delete;
  auto operator=(const AssetFileWriter&) -> AssetFileWriter& = delete;
  AssetFileWriter(AssetFileWriter&& other) noexcept;
  auto operator=(AssetFileWriter&& other) noexcept -> AssetFileWriter&;

  // `flags` decides whether chunks and the metadata are compressed
  auto begin(this AssetFileWriter& self, const std::filesystem::path& path, AssetFileFlags flags = AssetFileFlags::Zstd)
    -> std::expected<void, std::string>;
  // thread safe. Compresses outside the lock, only the append holds it. Empty input gives an empty chunk
  auto append_chunk(this AssetFileWriter& self, std::span<const u8> bytes) -> std::expected<AssetChunk, std::string>;
  // the same chunk from two pieces that are joined end to end, with no copy
  auto append_chunk(this AssetFileWriter& self, std::span<const u8> first, std::span<const u8> second)
    -> std::expected<AssetChunk, std::string>;
  // thread safe, and touches nothing the writer shares between threads. Compresses two pieces joined end to end the way
  // `append_chunk` does, without writing them. `begin` has to have run
  auto compress_chunk(this const AssetFileWriter& self, std::span<const u8> first, std::span<const u8> second = {})
    -> std::expected<CompressedChunk, std::string>;
  // thread safe. Appends a chunk made by `compress_chunk` of a writer with the same flags, and says where it landed
  auto append_compressed(this AssetFileWriter& self, const CompressedChunk& chunk)
    -> std::expected<AssetChunk, std::string>;
  // thread safe. Splits the mesh's `blob` and `collision_positions` into chunks (see `MeshBlobLayout`) and sets the
  // three chunk refs. `release_memory` frees the vectors once they are written, which is what a cook that is short on
  // memory wants
  auto append_mesh(this AssetFileWriter& self, ModelData::Mesh& mesh, bool release_memory)
    -> std::expected<void, std::string>;
  // thread safe, and writes nothing. The compression half of `append_mesh`, the mesh's refs are untouched.
  // `release_memory` frees `blob` and `collision_positions` once they are compressed
  auto compress_mesh(this const AssetFileWriter& self, ModelData::Mesh& mesh, bool release_memory)
    -> std::expected<CompressedMesh, std::string>;
  // thread safe. The writing half: appends the three chunks in the order `append_mesh` does (blob, LOD0 indices,
  // collision positions) and sets the mesh's refs to where they landed
  auto append_compressed_mesh(this AssetFileWriter& self, const CompressedMesh& compressed, ModelData::Mesh& mesh)
    -> std::expected<void, std::string>;
  // writes the metadata frame, patches the header and moves the file into place. Chunk refs inside `entries` have to
  // come from this writer. The writer is spent afterwards, whatever the result
  auto finish(this AssetFileWriter& self, std::span<const AssetFileEntry> entries, u64 source_hash = 0)
    -> std::expected<void, std::string>;
  // drops the temp file now, what the destructor does for a writer that was never finished
  auto abort(this AssetFileWriter& self) -> void;

private:
  struct Impl;

  std::unique_ptr<Impl> impl;
};
} // namespace ox
