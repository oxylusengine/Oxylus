#include "AssetImport.hpp"

#include <algorithm>
#include <ankerl/unordered_dense.h>
#include <array>
#include <charconv>
#include <condition_variable>
#include <cstring>
#include <fmt/format.h>
#include <fmt/std.h>
#include <memory>
#include <mutex>
#include <ranges>
#include <shared_mutex>
#include <simdjson.h>
#include <span>
#include <utility>

#include "Asset/AssetManifest.hpp"
#include "Core/VFS.hpp"
#include "GltfUri.hpp"
#include "Memory/Hasher.hpp"
#include "Memory/Stack.hpp"
#include "OS/File.hpp"
#include "SceneCompiler.hpp"
#include "SpecularGlossiness.hpp"
#include "Utils/JsonWriter.hpp"

namespace ox::rc {
// `doc` borrows `contents` and `parser`, so the declaration order is the destruction order
struct MetaFile {
  simdjson::padded_string contents;
  simdjson::ondemand::parser parser;
  simdjson::simdjson_result<simdjson::ondemand::document> doc;
};

// A parallel scan can reach one file from several threads at once: two models naming the same sibling texture, or a
// source and its own `.oxasset` sitting side by side in one directory. Whoever claims a path first does the work and
// the others wait, so nothing is compiled twice or handed two UUIDs. The waiter then takes the warm path, which is
// why no result needs caching here.
//
// Claims nest (a model claims itself, then its textures) but never cycle: a texture import cannot reach a model.
struct ImportGate {
  std::mutex mutex = {};
  std::condition_variable released = {};
  ankerl::unordered_dense::set<std::string> in_flight = {};
};

static ImportGate import_gate = {};

struct ImportClaim {
  std::string key = {};

  explicit ImportClaim(const std::filesystem::path& path) : key(path.lexically_normal().string()) {
    auto lock = std::unique_lock(import_gate.mutex);
    import_gate.released.wait(lock, [&] { return !import_gate.in_flight.contains(key); });
    import_gate.in_flight.emplace(key);
  }

  ~ImportClaim() {
    {
      auto lock = std::unique_lock(import_gate.mutex);
      import_gate.in_flight.erase(key);
    }

    import_gate.released.notify_all();
  }

  ImportClaim(const ImportClaim&) = delete;
  auto operator=(const ImportClaim&) -> ImportClaim& = delete;
};

// what one `import_asset` call threads through its recursion
struct Importer {
  Session& session;
  std::filesystem::path cooked_dir = {};
  ImportResult& result;
};

// What the sidecar records for one of a model's textures. Exactly one of the two paths is set: `external` for a
// sibling file that is an asset in its own right, `cache` for one the compiler produced and only this model refers
// to. `usage` is what the glTF's material graph asked of it, kept because a re-registration has to repeat the
// directive the compile made.
struct ImportedTexture {
  UUID uuid = UUID(nullptr);
  std::filesystem::path external = {};
  std::string cache = {};
  TextureUsage usage = TextureUsage::Color;
};

struct ImportedModelMeta {
  UUID uuid = UUID(nullptr);
  u64 source_hash = 0;
  std::vector<ImportedTexture> textures = {};
  std::vector<UUID> material_uuids = {};
  std::vector<Material> materials = {};
  // nullptr when the source carried no skin. The clips keep one slot per glTF animation, holes and
  // all, so a clip that stops resampling does not shift the UUID of every clip after it.
  UUID skeleton_uuid = UUID(nullptr);
  std::vector<UUID> animation_uuids = {};
};

static auto import_asset(Importer& importer, const std::filesystem::path& path, option<TextureUsage> usage_directive)
  -> UUID;

// how a usage reads in a sidecar
static auto usage_name(TextureUsage usage) -> std::string_view {
  switch (usage) {
    case TextureUsage::Color : return "color";
    case TextureUsage::Linear: return "linear";
    case TextureUsage::Normal: return "normal";
    case TextureUsage::Mask  : return "mask";
    case TextureUsage::Lut   : return "lut";
  }

  return "color";
}

// also takes the colour spaces sidecars recorded before usages existed
static auto parse_usage(std::string_view name) -> option<TextureUsage> {
  if (name == "color" || name == "srgb") {
    return TextureUsage::Color;
  }
  if (name == "linear") {
    return TextureUsage::Linear;
  }
  if (name == "normal") {
    return TextureUsage::Normal;
  }
  if (name == "mask") {
    return TextureUsage::Mask;
  }
  if (name == "lut") {
    return TextureUsage::Lut;
  }

  return nullopt;
}

// the first of `keys` the sidecar has, as a usage
static auto read_usage(MetaFile& meta, std::initializer_list<std::string_view> keys) -> option<TextureUsage> {
  for (const auto key : keys) {
    if (auto value = meta.doc[key].get_string(); !value.error()) {
      return parse_usage(value.value_unsafe());
    }
  }

  return nullopt;
}

static auto header_matches(std::span<const u8> header, std::span<const u8> magic, const usize offset = 0) -> bool {
  return header.size() >= offset + magic.size() && std::memcmp(header.data() + offset, magic.data(), magic.size()) == 0;
}

// What the file says it is, which a rename cannot change. Only formats that carry a signature are here: glTF,
// JSON and the sidecars are text, and the `ox` formats are ours to name.
static auto to_asset_file_signature(const std::filesystem::path& path) -> AssetFileType {
  ZoneScoped;

  auto error = std::error_code{};
  if (!std::filesystem::is_regular_file(path, error)) {
    return AssetFileType::None;
  }

  auto file = File(path, FileAccess::Read);
  if (!file) {
    return AssetFileType::None;
  }

  // as much as the longest signature checked below, KTX2's twelve bytes, plus the tag WAV carries past its RIFF
  // header
  auto bytes = std::array<u8, 16>{};
  const auto read = file.read(bytes.data(), bytes.size());
  const auto header = std::span(bytes).first(ox::min(static_cast<usize>(read), bytes.size()));

  constexpr u8 PNG[] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  constexpr u8 JPEG[] = {0xFF, 0xD8, 0xFF};
  constexpr u8 KTX2[] = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, 0x0D, 0x0A, 0x1A, 0x0A};
  constexpr u8 DDS[] = {'D', 'D', 'S', ' '};
  constexpr u8 GLB[] = {'g', 'l', 'T', 'F'};
  constexpr u8 OGG[] = {'O', 'g', 'g', 'S'};
  constexpr u8 FLAC[] = {'f', 'L', 'a', 'C'};
  constexpr u8 RIFF[] = {'R', 'I', 'F', 'F'};
  constexpr u8 WAVE[] = {'W', 'A', 'V', 'E'};
  constexpr u8 ID3[] = {'I', 'D', '3'};

  if (header_matches(header, PNG)) {
    return AssetFileType::PNG;
  }
  if (header_matches(header, JPEG)) {
    return AssetFileType::JPEG;
  }
  if (header_matches(header, KTX2)) {
    return AssetFileType::KTX2;
  }
  if (header_matches(header, DDS)) {
    return AssetFileType::DDS;
  }
  if (header_matches(header, GLB)) {
    return AssetFileType::GLB;
  }
  if (header_matches(header, OGG)) {
    return AssetFileType::OGG;
  }
  if (header_matches(header, FLAC)) {
    return AssetFileType::FLAC;
  }
  // RIFF is a container, so the form it holds is what decides
  if (header_matches(header, RIFF) && header_matches(header, WAVE, 8)) {
    return AssetFileType::WAV;
  }
  // MP3 is the one format with no real magic: an ID3 tag if it has one, otherwise the eleven set bits an mp3 frame
  // starts with. Checked last because that sync pattern is weak evidence next to everything above.
  if (header_matches(header, ID3) || (header.size() >= 2 && header[0] == 0xFF && (header[1] & 0xE0) == 0xE0)) {
    return AssetFileType::MP3;
  }

  return AssetFileType::None;
}

auto to_asset_file_type(const std::filesystem::path& path) -> AssetFileType {
  ZoneScoped;
  memory::ScopedStack stack;

  // The signature is the stronger evidence, so it settles the question whenever the file has one: a jpeg saved as
  // `.png` reaches a decoder that cannot read it otherwise. The extension answers for text formats, and for a path
  // that is not on disk yet -- a sidecar named for a file that is about to be written.
  if (const auto signature = to_asset_file_signature(path); signature != AssetFileType::None) {
    return signature;
  }

  if (!path.has_extension()) {
    return AssetFileType::None;
  }

  auto extension = stack.to_upper(path.extension().string());
  switch (fnv64_str(extension)) {
    case fnv64_c(".GLB")       : return AssetFileType::GLB;
    case fnv64_c(".GLTF")      : return AssetFileType::GLTF;
    case fnv64_c(".PNG")       : return AssetFileType::PNG;
    case fnv64_c(".JPG")       :
    case fnv64_c(".JPEG")      : return AssetFileType::JPEG;
    case fnv64_c(".DDS")       : return AssetFileType::DDS;
    case fnv64_c(".JSON")      : return AssetFileType::JSON;
    case fnv64_c(".OXASSET")   : return AssetFileType::Meta;
    case fnv64_c(".KTX2")      : return AssetFileType::KTX2;
    case fnv64_c(".CUBE")      : return AssetFileType::CUBE;
    case fnv64_c(".OXTERRAIN") : return AssetFileType::OXTERRAIN;
    case fnv64_c(".OXPARTICLE"): return AssetFileType::OXPARTICLE;
    case fnv64_c(".OXCINE")    : return AssetFileType::OXCINE;
    case fnv64_c(".OXSCENE")   : return AssetFileType::OXSCENE;
    case fnv64_c(".RML")       : return AssetFileType::RML;
    case fnv64_c(".RCSS")      : return AssetFileType::RCSS;
    case fnv64_c(".TTF")       : return AssetFileType::TTF;
    case fnv64_c(".OTF")       : return AssetFileType::OTF;
    case fnv64_c(".WAV")       : return AssetFileType::WAV;
    case fnv64_c(".MP3")       : return AssetFileType::MP3;
    case fnv64_c(".FLAC")      : return AssetFileType::FLAC;
    case fnv64_c(".OGG")       : return AssetFileType::OGG;
    default                    : return AssetFileType::None;
  }
}

auto to_asset_type(AssetFileType file_type) -> AssetType {
  switch (file_type) {
    case AssetFileType::GLB       :
    case AssetFileType::GLTF      : return AssetType::Model;
    case AssetFileType::PNG       :
    case AssetFileType::JPEG      :
    case AssetFileType::DDS       :
    case AssetFileType::KTX2      :
    case AssetFileType::CUBE      : return AssetType::Texture;
    case AssetFileType::OXTERRAIN : return AssetType::Terrain;
    case AssetFileType::OXPARTICLE: return AssetType::ParticleSystem;
    case AssetFileType::OXCINE    : return AssetType::Cinematic;
    case AssetFileType::OXSCENE   : return AssetType::Scene;
    case AssetFileType::RML       :
    case AssetFileType::RCSS      : return AssetType::UI;
    case AssetFileType::TTF       :
    case AssetFileType::OTF       : return AssetType::Font;
    case AssetFileType::WAV       :
    case AssetFileType::MP3       :
    case AssetFileType::FLAC      :
    case AssetFileType::OGG       : return AssetType::Audio;
    default                       : return AssetType::None;
  }
}

auto needs_compiling(AssetFileType file_type) -> bool {
  switch (file_type) {
    case AssetFileType::GLB    :
    case AssetFileType::GLTF   :
    case AssetFileType::KTX2   :
    case AssetFileType::CUBE   :
    case AssetFileType::DDS    :
    case AssetFileType::PNG    :
    case AssetFileType::JPEG   :
    case AssetFileType::OXSCENE:
    case AssetFileType::RML    :
    case AssetFileType::RCSS   :
    case AssetFileType::TTF    :
    case AssetFileType::OTF    : return true;
    default                    : return false;
  }
}

auto needs_compiling(const std::filesystem::path& path) -> bool { return needs_compiling(to_asset_file_type(path)); }

auto meta_file_path(const std::filesystem::path& path) -> std::filesystem::path {
  ZoneScoped;

  if (path.empty()) {
    return {};
  }

  if (to_asset_file_type(path) == AssetFileType::Meta) {
    return path;
  }

  auto meta_path = path;
  meta_path += ".oxasset";

  return meta_path;
}

auto owns_meta_file(const std::filesystem::path& path) -> bool {
  ZoneScoped;

  if (path.empty()) {
    return false;
  }

  const auto file_type = to_asset_file_type(path);

  return file_type == AssetFileType::None || file_type == AssetFileType::Meta;
}

struct ExternalFileKey {
  std::filesystem::path path = {};
  usize size = 0;
  i64 mtime = 0;

  auto operator==(const ExternalFileKey&) const -> bool = default;
};

struct ExternalFileKeyHash {
  using is_avalanching = void;

  auto operator()(const ExternalFileKey& key) const -> u64 {
    auto hash = std::hash<std::filesystem::path>{}(key.path);
    hash = ankerl::unordered_dense::detail::wyhash::mix(hash, key.size);

    return ankerl::unordered_dense::detail::wyhash::mix(hash, static_cast<u64>(key.mtime));
  }
};

static auto external_file_hashes = ankerl::unordered_dense::map<ExternalFileKey, u64, ExternalFileKeyHash>();
static auto external_file_mutex = std::shared_mutex();

// hashes one file a glTF points at. A file that is missing or can't be read hashes to a fixed value, so the model still
// cooks and reports the problem itself, and fixing the file changes the hash
static auto external_file_hash(const std::filesystem::path& path) -> u64 {
  auto error = std::error_code{};
  const auto size = std::filesystem::file_size(path, error);
  if (error) {
    return 0_u64;
  }

  const auto mtime = std::filesystem::last_write_time(path, error).time_since_epoch().count();
  if (error) {
    return 0_u64;
  }

  const auto key = ExternalFileKey{.path = path, .size = static_cast<usize>(size), .mtime = static_cast<i64>(mtime)};
  {
    auto lock = std::shared_lock(external_file_mutex);
    if (const auto it = external_file_hashes.find(key); it != external_file_hashes.end()) {
      return it->second;
    }
  }

  auto hash = 0_u64;
  if (auto file = File(path, FileAccess::Read); file && file.size != 0) {
    hash = ankerl::unordered_dense::detail::wyhash::hash(file.map(), file.size);
  }

  auto lock = std::unique_lock(external_file_mutex);
  external_file_hashes.insert_or_assign(key, hash);

  return hash;
}

// mixes the bytes of every external buffer a .gltf names, in buffer order, without loading any of them through fastgltf
static auto mix_external_buffers(u64 hash, const std::filesystem::path& path, std::string_view gltf_json) -> u64 {
  auto contents = simdjson::padded_string(gltf_json);
  auto parser = simdjson::ondemand::parser();
  auto doc = parser.iterate(contents);
  auto buffers = doc["buffers"].get_array();
  if (buffers.error()) {
    return hash;
  }

  for (auto buffer : buffers) {
    auto uri = buffer["uri"].get_string();
    if (uri.error() || uri.value_unsafe().starts_with("data:")) {
      continue;
    }

    const auto file_path = gltf_uri_path(path.parent_path(), uri.value_unsafe());
    // mixing a zero would zero the whole hash, so a missing or empty file stands in as a fixed odd value
    const auto buffer_hash = external_file_hash(file_path);
    hash = ankerl::unordered_dense::detail::wyhash::mix(hash, buffer_hash != 0 ? buffer_hash : 0x9E3779B97F4A7C15_u64);
  }

  return hash;
}

// the json a .gltf is, or the one a .glb starts with
static auto gltf_json_of(std::span<const u8> bytes) -> std::string_view {
  // magic, version and length, then the size and type of the first chunk, which has to be the json
  constexpr auto GLB_JSON_OFFSET = 20_sz;

  const auto text = std::string_view(reinterpret_cast<const c8*>(bytes.data()), bytes.size());
  if (!text.starts_with("glTF")) {
    return text;
  }

  if (bytes.size() < GLB_JSON_OFFSET) {
    return {};
  }

  auto json_size = 0_u32;
  std::memcpy(&json_size, bytes.data() + 12, sizeof(json_size));

  return text.substr(GLB_JSON_OFFSET, json_size);
}

// mixes the image files that specular/glossiness materials read. The cook turns them into textures that belong to the
// model, so unlike any other image they have no pack whose own hash would notice an edit. It also mixes the version of
// that conversion, and leaves the hash of a file without such materials as it is
static auto mix_specular_glossiness_images(u64 hash, const std::filesystem::path& path, std::string_view gltf_json)
  -> u64 {
  constexpr auto EXTENSION = std::string_view("KHR_materials_pbrSpecularGlossiness");
  if (!gltf_json.contains(EXTENSION)) {
    return hash;
  }

  ZoneScoped;

  const auto mix = [&hash](u64 value) {
    hash = ankerl::unordered_dense::detail::wyhash::mix(hash, value + 0x9E3779B97F4A7C15_u64);
  };
  mix(SPECULAR_GLOSSINESS_VERSION);

  auto parser = simdjson::dom::parser();
  auto doc = parser.parse(simdjson::padded_string(gltf_json));
  auto materials = doc["materials"].get_array();
  if (materials.error()) {
    return hash;
  }

  auto mixed_images = ankerl::unordered_dense::set<u64>();
  for (auto material : materials) {
    for (const auto slot : {"diffuseTexture", "specularGlossinessTexture"}) {
      const auto texture_index = material["extensions"][EXTENSION][slot]["index"].get_uint64();
      if (texture_index.error()) {
        continue;
      }

      // the same pick `open_gltf_image` makes
      const auto texture = doc["textures"].at(texture_index.value_unsafe());
      auto image_index = texture["source"].get_uint64();
      for (const auto extension : {"MSFT_texture_dds", "KHR_texture_basisu", "EXT_texture_webp"}) {
        if (image_index.error()) {
          image_index = texture["extensions"][extension]["source"].get_uint64();
        }
      }

      if (image_index.error() || !mixed_images.insert(image_index.value_unsafe()).second) {
        continue;
      }

      const auto uri = doc["images"].at(image_index.value_unsafe())["uri"].get_string();
      if (!uri.error() && !uri.value_unsafe().starts_with("data:")) {
        mix(external_file_hash(gltf_uri_path(path.parent_path(), uri.value_unsafe())));
      }
    }
  }

  return hash;
}

auto source_hash(const std::filesystem::path& path) -> u64 {
  ZoneScoped;

  auto file = File(path, FileAccess::Read);
  if (!file) {
    return 0;
  }

  auto hash = file.size == 0 ? 0_u64 : ankerl::unordered_dense::detail::wyhash::hash(file.map(), file.size);
  if (file.size != 0 && (path.extension() == ".gltf" || path.extension() == ".glb")) {
    const auto gltf_json = gltf_json_of(std::span(static_cast<const u8*>(file.map()), file.size));
    if (path.extension() == ".gltf") {
      hash = mix_external_buffers(hash, path, gltf_json);
    }

    hash = mix_specular_glossiness_images(hash, path, gltf_json);
  }

  hash = ankerl::unordered_dense::detail::wyhash::mix(hash, ASSET_COMPILER_VERSION);
  hash = ankerl::unordered_dense::detail::wyhash::mix(hash, AssetFileHeader::VERSION);

  return hash;
}

auto begin_asset_meta(JsonWriter& writer, const UUID& uuid, AssetType type) -> void {
  ZoneScoped;

  writer.begin_obj();
  writer["uuid"] = uuid.str();
  writer["type"] = std::to_underlying(type);
}

auto end_asset_meta(JsonWriter& writer, const std::filesystem::path& path) -> bool {
  ZoneScoped;

  writer.end_obj();

  // a rewrite that changes nothing would still bump the mtime, and a build that touches sources rebuilds forever
  const auto meta_path = meta_file_path(path);
  const auto contents = writer.stream.view();
  if (std::filesystem::exists(meta_path) && File::to_string(meta_path) == contents) {
    return true;
  }

  auto file = File(meta_path, FileAccess::Write);
  if (!file) {
    return false;
  }

  file.write(contents);
  file.close();
  return true;
}

auto write_material_asset_meta(JsonWriter& writer, const UUID& uuid, const Material& material) -> bool {
  ZoneScoped;

  writer.begin_obj();

  writer["uuid"] = uuid.str();
  writer["sampling_mode"] = static_cast<u32>(material.sampling_mode);
  writer["albedo_color"] = material.albedo_color;
  writer["uv_size"] = material.uv_size;
  writer["uv_offset"] = material.uv_offset;
  writer["emissive_color"] = material.emissive_color;
  writer["roughness_factor"] = material.roughness_factor;
  writer["metallic_factor"] = material.metallic_factor;
  writer["normal_scale"] = material.normal_scale;
  writer["occlusion_strength"] = material.occlusion_strength;
  writer["alpha_mode"] = std::to_underlying(material.alpha_mode);
  writer["alpha_cutoff"] = material.alpha_cutoff;
  writer["flip_normal_y"] = material.flip_normal_y;
  writer["double_sided"] = material.double_sided;
  writer["transmission_factor"] = material.transmission_factor;
  writer["ior"] = material.ior;
  writer["thickness_factor"] = material.thickness_factor;
  writer["attenuation_color"] = material.attenuation_color;
  writer["attenuation_distance"] = material.attenuation_distance;
  writer["shading_model"] = std::to_underlying(material.shading_model);
  writer["water_scatter_color"] = material.water_scatter_color;
  writer["water_flow"] = material.water_flow;
  writer["water_detail_scale"] = material.water_detail_scale;
  writer["water_shore_fade"] = material.water_shore_fade;
  writer["albedo_texture"] = material.albedo_texture.str().c_str();
  writer["normal_texture"] = material.normal_texture.str().c_str();
  writer["emissive_texture"] = material.emissive_texture.str().c_str();
  writer["metallic_roughness_texture"] = material.metallic_roughness_texture.str().c_str();
  writer["occlusion_texture"] = material.occlusion_texture.str().c_str();
  writer["transmission_texture"] = material.transmission_texture.str().c_str();
  writer["thickness_texture"] = material.thickness_texture.str().c_str();

  writer.end_obj();

  return true;
}

static auto read_material_asset_meta(Session& session, simdjson::ondemand::value json, Material& material) -> void {
  ZoneScoped;

  const auto read_f32 = [&json](std::string_view key, f32& value) {
    auto result = json[key].get_double();
    if (!result.error()) {
      value = static_cast<f32>(result.value_unsafe());
    }
  };

  const auto read_enum = [&json, &session]<typename T>(std::string_view key, T& value, u64 count) {
    auto result = json[key].get_uint64();
    if (result.error()) {
      return;
    }

    if (result.value_unsafe() >= count) {
      session.push_error(
        fmt::format("Material has an invalid `{}` of {}, using the default.", key, result.value_unsafe())
      );
      return;
    }

    value = static_cast<T>(result.value_unsafe());
  };

  const auto read_bool = [&json](std::string_view key, bool& value) {
    auto result = json[key].get_bool();
    if (!result.error()) {
      value = result.value_unsafe();
    }
  };

  const auto read_uuid = [&json](std::string_view key, UUID& value) {
    auto result = json[key].get_string();
    if (result.error()) {
      return;
    }

    if (auto uuid = UUID::from_string(result.value_unsafe()); uuid.has_value()) {
      value = uuid.value();
    }
  };

  const auto read_vec = [&json]<glm::length_t N>(std::string_view key, glm::vec<N, f32>& value) {
    constexpr static std::string_view components[] = {"x", "y", "z", "w"};
    auto field = json[key];
    if (field.error()) {
      return;
    }

    for (glm::length_t i = 0; i < N; i++) {
      auto result = field[components[i]].get_double();
      if (!result.error()) {
        value[i] = static_cast<f32>(result.value_unsafe());
      }
    }
  };

  read_enum("sampling_mode", material.sampling_mode, 5);
  read_enum("alpha_mode", material.alpha_mode, 3);
  read_enum("shading_model", material.shading_model, 2);
  read_vec("albedo_color", material.albedo_color);
  read_vec("uv_size", material.uv_size);
  read_vec("uv_offset", material.uv_offset);
  read_vec("emissive_color", material.emissive_color);
  read_f32("roughness_factor", material.roughness_factor);
  read_f32("metallic_factor", material.metallic_factor);
  read_f32("normal_scale", material.normal_scale);
  read_f32("occlusion_strength", material.occlusion_strength);
  read_f32("alpha_cutoff", material.alpha_cutoff);
  read_bool("flip_normal_y", material.flip_normal_y);
  read_bool("double_sided", material.double_sided);
  read_f32("transmission_factor", material.transmission_factor);
  read_f32("ior", material.ior);
  read_f32("thickness_factor", material.thickness_factor);
  read_vec("attenuation_color", material.attenuation_color);
  read_f32("attenuation_distance", material.attenuation_distance);
  read_vec("water_scatter_color", material.water_scatter_color);
  read_vec("water_flow", material.water_flow);
  read_f32("water_detail_scale", material.water_detail_scale);
  read_f32("water_shore_fade", material.water_shore_fade);
  read_uuid("albedo_texture", material.albedo_texture);
  read_uuid("normal_texture", material.normal_texture);
  read_uuid("emissive_texture", material.emissive_texture);
  read_uuid("metallic_roughness_texture", material.metallic_roughness_texture);
  read_uuid("occlusion_texture", material.occlusion_texture);
  read_uuid("transmission_texture", material.transmission_texture);
  read_uuid("thickness_texture", material.thickness_texture);
}

auto parse_material_asset_meta(Session& session, std::string_view json_text, Material& material) -> bool {
  ZoneScoped;

  auto contents = simdjson::padded_string(json_text);
  auto parser = simdjson::ondemand::parser();
  auto doc = parser.iterate(contents);
  if (doc.error()) {
    return false;
  }

  auto root = doc.get_value();
  if (root.error()) {
    return false;
  }

  read_material_asset_meta(session, root.value_unsafe(), material);
  return true;
}

static auto read_meta_file(Session& session, const std::filesystem::path& path) -> std::unique_ptr<MetaFile> {
  ZoneScoped;

  auto content = File::to_string(path);
  if (content.empty()) {
    session.push_error(fmt::format("Failed to read {}.", path));
    return nullptr;
  }

  auto meta_file = std::make_unique<MetaFile>();
  meta_file->contents = simdjson::padded_string(content);
  meta_file->doc = meta_file->parser.iterate(meta_file->contents);
  if (meta_file->doc.error()) {
    session.push_error(fmt::format("Failed to parse {}: {}", path, simdjson::error_message(meta_file->doc.error())));
    return nullptr;
  }

  return meta_file;
}

static auto hash_to_string(u64 hash) -> std::string { return fmt::format("{:016X}", hash); }

static auto string_to_hash(std::string_view text) -> u64 {
  auto value = 0_u64;
  const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 16);
  if (result.ec != std::errc{}) {
    return 0;
  }

  return value;
}

// what the sidecar of a file cooked on its own records: its UUID, and the hash of the source it was last cooked from
struct SimpleMeta {
  UUID uuid = UUID(nullptr);
  u64 source_hash = 0;
};

static auto read_simple_meta(Session& session, const std::filesystem::path& meta_path) -> SimpleMeta {
  ZoneScoped;

  auto meta = SimpleMeta{};
  if (auto meta_json = read_meta_file(session, meta_path)) {
    if (auto uuid_json = meta_json->doc["uuid"].get_string(); !uuid_json.error()) {
      meta.uuid = UUID::from_string(uuid_json.value_unsafe()).value_or(UUID(nullptr));
    }
    if (auto hash_json = meta_json->doc["source_hash"].get_string(); !hash_json.error()) {
      meta.source_hash = string_to_hash(hash_json.value_unsafe());
    }
  }

  return meta;
}

static auto mix_hash(u64 hash, u64 value) -> u64 { return (hash ^ value) * 0x100000001B3_u64; }

static auto cooked_path(const Importer& importer, const UUID& uuid) -> std::filesystem::path {
  return importer.cooked_dir / (uuid.str() + ".oxpack");
}

// whether this output's pack was cooked from `hash`. The sidecar's hash is shared by every output that cooks the asset,
// the editor's cache and each build of a game, so it only says that one of them is current
static auto is_cooked(const Importer& importer, const UUID& uuid, u64 hash) -> bool {
  const auto cooked_hash = AssetFile::read_source_hash(cooked_path(importer, uuid));
  return cooked_hash.has_value() && *cooked_hash == hash;
}

// a build that has to create one is writing into the source tree, so say so: the new UUID only stays put if the
// sidecar is committed
static auto note_new_sidecar(Importer& importer, const std::filesystem::path& path) -> void {
  importer.session.push_message(fmt::format("Created {}, commit it so its UUID stays stable.", meta_file_path(path)));
}

static auto write_texture_pack(const std::filesystem::path& path, TextureData&& data, const UUID& uuid, u64 source_hash)
  -> bool {
  auto file = AssetFile{.source_hash = source_hash};
  file.add_entry(std::move(data), PackedUUID::pack(uuid));

  return file.pack(path);
}

static auto read_model_meta(Session& session, const std::filesystem::path& meta_path) -> option<ImportedModelMeta> {
  ZoneScoped;

  auto meta_json = read_meta_file(session, meta_path);
  if (!meta_json) {
    return nullopt;
  }

  auto meta = ImportedModelMeta{};

  auto uuid_json = meta_json->doc["uuid"].get_string();
  if (uuid_json.error()) {
    return nullopt;
  }

  auto uuid = UUID::from_string(uuid_json.value_unsafe());
  if (!uuid.has_value()) {
    return nullopt;
  }
  meta.uuid = uuid.value();

  if (auto hash_json = meta_json->doc["source_hash"].get_string(); !hash_json.error()) {
    meta.source_hash = string_to_hash(hash_json.value_unsafe());
  }

  if (auto textures_json = meta_json->doc["textures"].get_array(); !textures_json.error()) {
    for (auto texture_json : textures_json.value_unsafe()) {
      auto& texture = meta.textures.emplace_back();

      if (auto tex_uuid = texture_json["uuid"].get_string(); !tex_uuid.error()) {
        texture.uuid = UUID::from_string(tex_uuid.value_unsafe()).value_or(UUID(nullptr));
      }
      if (auto external = texture_json["external"].get_string(); !external.error()) {
        texture.external = std::filesystem::path(std::string(external.value_unsafe()));
      }
      if (auto cache = texture_json["cache"].get_string(); !cache.error()) {
        texture.cache = std::string(cache.value_unsafe());
      }
      if (auto usage = texture_json["usage"].get_string(); !usage.error()) {
        texture.usage = parse_usage(usage.value_unsafe()).value_or(TextureUsage::Color);
      } else if (auto srgb = texture_json["srgb"].get_bool(); !srgb.error()) {
        texture.usage = srgb.value_unsafe() ? TextureUsage::Color : TextureUsage::Linear;
      }
    }
  }

  if (auto materials_json = meta_json->doc["materials"].get_array(); !materials_json.error()) {
    for (auto material_json : materials_json.value_unsafe()) {
      auto material_uuid = UUID(nullptr);
      if (auto mat_uuid = material_json["uuid"].get_string(); !mat_uuid.error()) {
        material_uuid = UUID::from_string(mat_uuid.value_unsafe()).value_or(UUID(nullptr));
      }

      auto material = Material{};
      read_material_asset_meta(session, material_json.value_unsafe(), material);

      meta.material_uuids.push_back(material_uuid);
      meta.materials.push_back(material);
    }
  }

  if (auto skeleton_json = meta_json->doc["skeleton"].get_string(); !skeleton_json.error()) {
    meta.skeleton_uuid = UUID::from_string(skeleton_json.value_unsafe()).value_or(UUID(nullptr));
  }

  if (auto animations_json = meta_json->doc["animations"].get_array(); !animations_json.error()) {
    for (auto animation_json : animations_json.value_unsafe()) {
      auto animation_uuid = UUID(nullptr);
      if (!animation_json.error() && animation_json.is_string()) {
        animation_uuid = UUID::from_string(animation_json.get_string()).value_or(UUID(nullptr));
      }

      meta.animation_uuids.push_back(animation_uuid);
    }
  }

  return meta;
}

static auto write_model_meta(const std::filesystem::path& source_path, const ImportedModelMeta& meta) -> bool {
  ZoneScoped;

  JsonWriter writer{};
  begin_asset_meta(writer, meta.uuid, AssetType::Model);
  writer["source_hash"] = hash_to_string(meta.source_hash);

  writer["textures"].begin_array();
  for (const auto& texture : meta.textures) {
    writer.begin_obj();
    writer["uuid"] = texture.uuid.str();
    writer["external"] = texture.external.generic_string();
    writer["cache"] = texture.cache;
    writer["usage"] = usage_name(texture.usage);
    writer.end_obj();
  }
  writer.end_array();

  writer["materials"].begin_array();
  for (const auto& [material_uuid, material] : std::views::zip(meta.material_uuids, meta.materials)) {
    write_material_asset_meta(writer, material_uuid, material);
  }
  writer.end_array();

  writer["skeleton"] = meta.skeleton_uuid.str();

  writer["animations"].begin_array();
  for (const auto& animation_uuid : meta.animation_uuids) {
    writer << animation_uuid.str();
  }
  writer.end_array();

  return end_asset_meta(writer, source_path);
}

static auto write_simple_meta(const std::filesystem::path& source_path, const UUID& uuid, AssetType type, u64 hash)
  -> bool {
  ZoneScoped;

  JsonWriter writer{};
  begin_asset_meta(writer, uuid, type);
  writer["source_hash"] = hash_to_string(hash);

  return end_asset_meta(writer, source_path);
}

static auto write_texture_meta(
  const std::filesystem::path& source_path,
  const UUID& uuid,
  u64 hash,
  option<TextureUsage> usage,
  option<TextureUsage> directive
) -> bool {
  ZoneScoped;

  JsonWriter writer{};
  begin_asset_meta(writer, uuid, AssetType::Texture);
  writer["source_hash"] = hash_to_string(hash);
  // Written only when someone set it by hand, so a file nobody overrode keeps tracking what is inferred from it.
  if (usage.has_value()) {
    writer["usage"] = usage_name(*usage);
  }
  // The last directive a model handed down, remembered so that an import with no opinion of its own does not reset
  // the file to what it would infer. See `import_compiled_texture`.
  if (directive.has_value()) {
    writer["model_usage"] = usage_name(*directive);
  }

  return end_asset_meta(writer, source_path);
}

// Recompiles the glTF and fills in every UUID the sidecar has to keep stable, reusing the ones already recorded so
// scenes that reference a material or texture survive a source edit.
static auto compile_model(Importer& importer, const std::filesystem::path& path, ImportedModelMeta& meta) -> bool {
  ZoneScoped;

  // opened before the compile, which hands every mesh to it as soon as it is built, so the model is never in memory
  // whole. Nothing reaches the pack at `pack_path` until `finish`: every way out of here before then, a failed compile
  // included, drops the writer, which removes its temp file and leaves the pack that was there
  const auto pack_path = cooked_path(importer, meta.uuid);
  auto writer = AssetFileWriter();
  if (auto begun = writer.begin(pack_path); !begun) {
    importer.session.push_error(fmt::format("Couldn't write the model pack for '{}': {}", path, begun.error()));
    return false;
  }

  auto compiled = importer.session.process(
    ModelCompileRequest{.path = path, .name = path.filename().string(), .mesh_writer = &writer}
  );
  if (!compiled.has_value()) {
    writer.abort();
    importer.session.push_error(fmt::format("Failed to compile model '{}'.", path));
    return false;
  }

  auto& model = compiled->model;
  const auto model_dir = path.parent_path();

  auto previous_textures = std::move(meta.textures);
  meta.textures.clear();
  meta.textures.resize(model.textures.size());

  // Two slots can ask different things of the same sibling file -- a glTF that uses one image as both a base colour
  // and a normal map. There is one pack per file, so the first slot to claim it settles the question for the rest;
  // letting each slot pass its own directive down leaves them fighting over one cache entry, and the file recompiles
  // on every import forever.
  auto external_usage = ankerl::unordered_dense::map<std::string, TextureUsage>{};

  for (auto texture_index = 0_sz; texture_index < model.textures.size(); texture_index++) {
    auto& entry = meta.textures[texture_index];
    auto& compiled_texture = compiled->textures[texture_index];

    entry.usage = compiled_texture.usage;

    if (compiled_texture.kind == CompiledTexture::Kind::External) {
      // an asset in its own right, so its own sidecar owns the UUID -- but the model still oversees how its own
      // resources are read, so the slot's usage goes down with it
      const auto texture_path = (model_dir / compiled_texture.external_path).lexically_normal();
      const auto [claim, claimed] = external_usage.try_emplace(texture_path.string(), entry.usage);
      if (!claimed && claim->second != entry.usage) {
        importer.session.push_message(
          fmt::format(
            "'{}' is used as both a {} and a {} texture by '{}'. Cooking it as {}.",
            texture_path,
            usage_name(claim->second),
            usage_name(entry.usage),
            path,
            usage_name(claim->second)
          )
        );
      }

      entry.usage = claim->second;
      // what the pack ends up holding, so the engine's load-time colour space check agrees with it
      model.textures[texture_index].is_srgb = entry.usage == TextureUsage::Color;
      entry.external = compiled_texture.external_path;
      entry.uuid = import_asset(importer, texture_path, entry.usage);
      model.textures[texture_index].uuid = PackedUUID::pack(entry.uuid);
      continue;
    }

    if (compiled_texture.kind == CompiledTexture::Kind::None) {
      continue;
    }

    // an external slot's UUID belongs to the sibling file's sidecar, reusing it would write over that file's pack
    const auto is_previous_embedded = texture_index < previous_textures.size() &&
                                      previous_textures[texture_index].uuid &&
                                      previous_textures[texture_index].external.empty();
    entry.uuid = is_previous_embedded ? previous_textures[texture_index].uuid : UUID::generate_random();

    entry.cache = entry.uuid.str() + ".oxpack";
    if (!write_texture_pack(
          importer.cooked_dir / entry.cache,
          std::move(compiled_texture.data),
          entry.uuid,
          meta.source_hash
        )) {
      importer.session.push_error(fmt::format("Couldn't write a texture pack for '{}'.", path));
      return false;
    }

    model.textures[texture_index].uuid = PackedUUID::pack(entry.uuid);
  }

  auto texture_uuids = std::vector<UUID>();
  texture_uuids.reserve(meta.textures.size());
  for (const auto& texture : meta.textures) {
    texture_uuids.push_back(texture.uuid);
  }

  auto previous_material_uuids = std::move(meta.material_uuids);
  meta.material_uuids.clear();
  meta.materials.clear();
  for (auto material_index = 0_sz; material_index < model.materials.size(); material_index++) {
    const auto material_uuid = material_index < previous_material_uuids.size() &&
                                   previous_material_uuids[material_index]
                                 ? previous_material_uuids[material_index]
                                 : UUID::generate_random();

    model.materials[material_index].uuid = PackedUUID::pack(material_uuid);
    meta.material_uuids.push_back(material_uuid);
    meta.materials.push_back(to_material(model.materials[material_index], texture_uuids));
  }

  // the skeleton and its clips have no file of their own, so nothing but this sidecar can keep
  // their UUIDs stable across a recompile, and a scene that names a clip depends on that
  if (!model.skeleton.bone_names.empty()) {
    if (!meta.skeleton_uuid) {
      meta.skeleton_uuid = UUID::generate_random();
    }

    model.skeleton.uuid = PackedUUID::pack(meta.skeleton_uuid);
  } else {
    meta.skeleton_uuid = UUID(nullptr);
  }

  auto previous_animation_uuids = std::move(meta.animation_uuids);
  meta.animation_uuids.clear();
  meta.animation_uuids.reserve(model.animations.size());
  for (auto animation_index = 0_sz; animation_index < model.animations.size(); animation_index++) {
    const auto animation_uuid = animation_index < previous_animation_uuids.size() &&
                                    previous_animation_uuids[animation_index]
                                  ? previous_animation_uuids[animation_index]
                                  : UUID::generate_random();

    model.animations[animation_index].uuid = PackedUUID::pack(animation_uuid);
    meta.animation_uuids.push_back(animation_uuid);
  }

  auto file = AssetFile{.source_hash = meta.source_hash};
  file.add_entry(std::move(model), PackedUUID::pack(meta.uuid));
  if (auto finished = writer.finish(file.entries, file.source_hash); !finished) {
    importer.session.push_error(fmt::format("Couldn't write the model pack for '{}': {}", path, finished.error()));
    return false;
  }

  return true;
}

// The model and everything it brings along. A sibling texture registered itself when `compile_model` imported it,
// but a warm model skips the compile, so it goes through the importer again here.
static auto add_model(Importer& importer, const std::filesystem::path& path, const ImportedModelMeta& meta) -> void {
  ZoneScoped;

  const auto source_name = path.filename().string();
  importer.result.assets.push_back(
    ImportedAsset{
      .uuid = meta.uuid,
      .type = AssetType::Model,
      .path = cooked_path(importer, meta.uuid),
      .source_path = path,
      .origin = path,
      .name = source_name,
    }
  );

  const auto model_dir = path.parent_path();
  for (const auto& [texture_index, texture] : std::views::enumerate(meta.textures)) {
    if (!texture.uuid) {
      continue;
    }

    if (!texture.external.empty()) {
      // the sibling file's own sidecar owns this UUID, but the directive has to be repeated: it is mixed into the
      // texture's staleness hash, so dropping it here recompiles the pack against what the file alone would infer and
      // undoes what the compile above resolved
      import_asset(importer, model_dir / texture.external, texture.usage);
      continue;
    }

    // an image that lives inside the glTF has no file of its own, so the slot it fills is all there is to tell it
    // apart from its siblings in a list
    importer.result.assets.push_back(
      ImportedAsset{
        .uuid = texture.uuid,
        .type = AssetType::Texture,
        .path = importer.cooked_dir / texture.cache,
        .origin = path,
        .name = fmt::format("{} (texture {})", source_name, texture_index),
      }
    );
  }

  for (auto material_index = 0_sz; material_index < meta.material_uuids.size(); material_index++) {
    const auto& material_uuid = meta.material_uuids[material_index];
    if (!material_uuid) {
      continue;
    }

    // The model's own load hands these over too, but a scene can name a material long before the model it came from
    // is touched, and then this is the only source.
    importer.result.assets.push_back(
      ImportedAsset{
        .uuid = material_uuid,
        .type = AssetType::Material,
        .path = path,
        .origin = path,
        .name = fmt::format("{} (material {})", source_name, material_index),
        .material = meta.materials[material_index],
      }
    );
  }

  // the payload only exists once the model pack is unpacked, so these point at the pack and loading
  // one of them goes through the model
  const auto pack_path = cooked_path(importer, meta.uuid);
  if (meta.skeleton_uuid) {
    importer.result.assets.push_back(
      ImportedAsset{
        .uuid = meta.skeleton_uuid,
        .type = AssetType::Skeleton,
        .path = pack_path,
        .origin = path,
        .name = fmt::format("{} (skeleton)", source_name),
      }
    );
  }

  for (const auto& [animation_index, animation_uuid] : std::views::enumerate(meta.animation_uuids)) {
    if (!animation_uuid) {
      continue;
    }

    importer.result.assets.push_back(
      ImportedAsset{
        .uuid = animation_uuid,
        .type = AssetType::Animation,
        .path = pack_path,
        .origin = path,
        .name = fmt::format("{} (animation {})", source_name, animation_index),
      }
    );
  }
}

static auto import_model(Importer& importer, const std::filesystem::path& path) -> UUID {
  ZoneScoped;

  const auto meta_path = meta_file_path(path);
  const auto had_meta = std::filesystem::exists(meta_path);
  auto meta = had_meta ? read_model_meta(importer.session, meta_path) : nullopt;
  if (!meta.has_value()) {
    meta = ImportedModelMeta{.uuid = UUID::generate_random()};
  }

  const auto hash = source_hash(path);
  const auto stale = meta->source_hash != hash || !is_cooked(importer, meta->uuid, hash);
  if (stale) {
    meta->source_hash = hash;
    if (!compile_model(importer, path, meta.value())) {
      return UUID(nullptr);
    }

    if (!write_model_meta(path, meta.value())) {
      importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
      return UUID(nullptr);
    }

    if (!had_meta) {
      note_new_sidecar(importer, path);
    }
  }

  add_model(importer, path, meta.value());

  return meta->uuid;
}

static auto import_compiled_texture(
  Importer& importer, const std::filesystem::path& path, option<TextureUsage> usage_directive
) -> UUID {
  ZoneScoped;

  const auto meta_path = meta_file_path(path);
  const auto had_meta = std::filesystem::exists(meta_path);
  auto uuid = UUID(nullptr);
  auto recorded_hash = 0_u64;
  // A file alone only hints at what it is for (a declared colour space, a grayscale header, a name), and a model
  // that reaches this file knows better. The sidecar carries a usage when the user overrides both, and editing it
  // there forces a recompile.
  auto usage = option<TextureUsage>(nullopt);
  auto recorded_directive = option<TextureUsage>(nullopt);
  if (auto meta_json = had_meta ? read_meta_file(importer.session, meta_path) : nullptr) {
    if (auto uuid_json = meta_json->doc["uuid"].get_string(); !uuid_json.error()) {
      uuid = UUID::from_string(uuid_json.value_unsafe()).value_or(UUID(nullptr));
    }
    if (auto hash_json = meta_json->doc["source_hash"].get_string(); !hash_json.error()) {
      recorded_hash = string_to_hash(hash_json.value_unsafe());
    }
    usage = read_usage(*meta_json, {"usage", "color_space"});
    recorded_directive = read_usage(*meta_json, {"model_usage", "model_color_space"});
  }

  if (!uuid) {
    uuid = UUID::generate_random();
  }

  // A caller with no opinion inherits the last directive rather than falling back to the source, so the order a
  // project scan happens to walk the directory in cannot flip an already-cooked pack. A model that names this file
  // still passes its own directive on every import, so moving a texture to another material slot takes effect
  // immediately.
  const auto directive = usage_directive.has_value() ? usage_directive : recorded_directive;
  const auto resolved = usage.has_value() ? usage : directive;
  const auto hash = mix_hash(source_hash(path), resolved.has_value() ? std::to_underlying(*resolved) + 1_u64 : 0_u64);
  const auto pack_path = cooked_path(importer, uuid);
  if (recorded_hash != hash || !is_cooked(importer, uuid, hash)) {
    auto data = importer.session.process(
      TextureCompileRequest{.path = path, .name = path.filename().string(), .usage = resolved}
    );
    if (!data.has_value()) {
      importer.session.push_error(fmt::format("Failed to compile texture '{}'.", path));
      return UUID(nullptr);
    }

    if (!write_texture_pack(pack_path, std::move(data.value()), uuid, hash)) {
      importer.session.push_error(fmt::format("Failed to write the texture pack for '{}'.", path));
      return UUID(nullptr);
    }

    if (!write_texture_meta(path, uuid, hash, usage, directive)) {
      importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
      return UUID(nullptr);
    }

    if (!had_meta) {
      note_new_sidecar(importer, path);
    }
  }

  importer.result.assets.push_back(
    ImportedAsset{
      .uuid = uuid,
      .type = AssetType::Texture,
      .path = pack_path,
      .source_path = path,
      .origin = path,
      .name = path.filename().string(),
    }
  );

  return uuid;
}

// A scene ships as its pack and its source stays behind, so the cook is where a broken one has to be caught rather
// than partway through loading it in the game. For now the pack holds the editor's JSON, checked and minified.
static auto import_scene(Importer& importer, const std::filesystem::path& path) -> UUID {
  ZoneScoped;

  const auto meta_path = meta_file_path(path);
  const auto had_meta = std::filesystem::exists(meta_path);
  const auto meta = had_meta ? read_simple_meta(importer.session, meta_path) : SimpleMeta{};
  const auto uuid = meta.uuid ? meta.uuid : UUID::generate_random();
  const auto recorded_hash = meta.source_hash;

  const auto hash = source_hash(path);
  const auto pack_path = cooked_path(importer, uuid);
  auto compiled = true;
  if (recorded_hash != hash || !is_cooked(importer, uuid, hash)) {
    auto warnings = std::vector<std::string>{};
    auto json = compile_scene(File::to_string(path), warnings);
    for (auto& warning : warnings) {
      importer.session.push_message(fmt::format("'{}': {}", path, std::move(warning)));
    }

    if (json.has_value()) {
      auto file = AssetFile{.source_hash = hash};
      file.add_entry(
        SceneData{.name = path.filename().string(), .json = std::move(json.value())},
        PackedUUID::pack(uuid)
      );
      if (!file.pack(pack_path)) {
        importer.session.push_error(fmt::format("Failed to write the scene pack for '{}'.", path));
        return UUID(nullptr);
      }

      if (!write_simple_meta(path, uuid, AssetType::Scene, hash)) {
        importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
        return UUID(nullptr);
      }

      if (!had_meta) {
        note_new_sidecar(importer, path);
      }
    } else {
      importer.session.push_error(fmt::format("Failed to cook scene '{}': {}", path, json.error()));
      compiled = false;

      // the recorded hash stays put so the next import tries again, and the sidecar has to exist for the UUID to hold
      if (!had_meta) {
        if (!write_simple_meta(path, uuid, AssetType::Scene, 0)) {
          importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
          return UUID(nullptr);
        }

        note_new_sidecar(importer, path);
      }
    }
  }

  // One that doesn't cook still registers against its source, which the loader reads as is and fails on with the real
  // error. The UUID still comes back null, a cook must not ship it.
  importer.result.assets.push_back(
    ImportedAsset{
      .uuid = uuid,
      .type = AssetType::Scene,
      .path = compiled ? pack_path : path,
      .source_path = path,
      .origin = path,
      .name = path.filename().string(),
    }
  );

  return compiled ? uuid : UUID(nullptr);
}

// Whether `bytes` start like a font FreeType will read: TrueType (its version tag, or Apple's), OpenType with CFF
// outlines, or a collection. A renamed file is the likely mistake, and it would otherwise only fail in the game,
// quietly falling back to another face.
static auto is_font_file(std::span<const u8> bytes) -> bool {
  constexpr u8 TRUETYPE[] = {0x00, 0x01, 0x00, 0x00};
  constexpr u8 APPLE_TRUETYPE[] = {'t', 'r', 'u', 'e'};
  constexpr u8 OPENTYPE[] = {'O', 'T', 'T', 'O'};
  constexpr u8 COLLECTION[] = {'t', 't', 'c', 'f'};

  return header_matches(bytes, TRUETYPE) || header_matches(bytes, APPLE_TRUETYPE) || header_matches(bytes, OPENTYPE) ||
         header_matches(bytes, COLLECTION);
}

// Files whatever loads them reads as is: RmlUi documents and stylesheets, which RmlUi parses when a document loads and
// can't run here to check, and fonts, which are rasterized at runtime. What the pack buys is that the source stays
// behind, and that it is compressed.
static auto import_as_written(Importer& importer, const std::filesystem::path& path, AssetType type) -> UUID {
  ZoneScoped;

  const auto meta_path = meta_file_path(path);
  const auto had_meta = std::filesystem::exists(meta_path);
  const auto meta = had_meta ? read_simple_meta(importer.session, meta_path) : SimpleMeta{};
  const auto uuid = meta.uuid ? meta.uuid : UUID::generate_random();

  const auto hash = source_hash(path);
  const auto pack_path = cooked_path(importer, uuid);
  if (meta.source_hash != hash || !is_cooked(importer, uuid, hash)) {
    auto contents = File::try_to_string(path);
    if (!contents.has_value()) {
      importer.session.push_error(fmt::format("Couldn't read '{}'.", path));
      return UUID(nullptr);
    }

    auto file = AssetFile{.source_hash = hash};
    const auto name = path.filename().string();
    if (type == AssetType::Font) {
      const auto bytes = std::span(reinterpret_cast<const u8*>(contents->data()), contents->size());
      if (!is_font_file(bytes)) {
        importer.session.push_error(fmt::format("'{}' isn't a TrueType or OpenType font.", path));
        return UUID(nullptr);
      }

      file.add_entry(FontData{.name = name, .bytes = {bytes.begin(), bytes.end()}}, PackedUUID::pack(uuid));
    } else {
      file.add_entry(UIData{.name = name, .text = std::move(contents.value())}, PackedUUID::pack(uuid));
    }

    if (!file.pack(pack_path)) {
      importer.session.push_error(fmt::format("Failed to write the pack for '{}'.", path));
      return UUID(nullptr);
    }

    if (!write_simple_meta(path, uuid, type, hash)) {
      importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
      return UUID(nullptr);
    }

    if (!had_meta) {
      note_new_sidecar(importer, path);
    }
  }

  importer.result.assets.push_back(
    ImportedAsset{
      .uuid = uuid,
      .type = type,
      .path = pack_path,
      .source_path = path,
      .origin = path,
      .name = path.filename().string(),
    }
  );

  return uuid;
}

// Everything that has no payload of its own to cook: a sidecar standing alone is the whole asset (a material), and a
// source the engine reads directly (audio, particles) is registered against itself.
static auto import_from_meta(Importer& importer, const std::filesystem::path& meta_path) -> UUID {
  ZoneScoped;

  auto meta_json = read_meta_file(importer.session, meta_path);
  if (!meta_json) {
    return UUID(nullptr);
  }

  // single pass, so these have to be read in the order `begin_asset_meta` wrote them: uuid, then type, then the
  // per-type payload
  auto uuid_json = meta_json->doc["uuid"].get_string();
  if (uuid_json.error()) {
    importer.session.push_error(fmt::format("{} has no `uuid`.", meta_path));
    return UUID(nullptr);
  }

  auto type_json = meta_json->doc["type"].get_number();
  if (type_json.error()) {
    importer.session.push_error(fmt::format("{} has no `type`.", meta_path));
    return UUID(nullptr);
  }

  auto asset_path = meta_path;
  asset_path.replace_extension("");
  const auto uuid = UUID::from_string(uuid_json.value_unsafe()).value_or(UUID(nullptr));
  if (!uuid) {
    importer.session.push_error(fmt::format("{} has a malformed `uuid`.", meta_path));
    return UUID(nullptr);
  }

  const auto asset_type = static_cast<AssetType>(type_json.value_unsafe().get_uint64());
  if (asset_type == AssetType::Script) {
    importer.session.push_message(
      fmt::format("Skipped '{}', Lua script assets are no longer supported. The sidecar can be deleted.", meta_path)
    );

    return UUID(nullptr);
  }

  auto asset = ImportedAsset{
    .uuid = uuid,
    .type = asset_type,
    .path = asset_path,
    .source_path = asset_path,
    .origin = asset_path,
    .name = asset_path.filename().string(),
  };

  // A material has no payload file: the sidecar is the whole asset.
  if (asset.type == AssetType::Material) {
    auto material = Material{};
    if (auto material_json = meta_json->doc["material"]; !material_json.error()) {
      read_material_asset_meta(importer.session, material_json.value_unsafe(), material);
    }

    asset.material = material;
  }

  importer.result.assets.push_back(std::move(asset));

  return uuid;
}

static auto import_asset(Importer& importer, const std::filesystem::path& path, option<TextureUsage> usage_directive)
  -> UUID {
  ZoneScoped;

  if (!std::filesystem::exists(path)) {
    importer.session.push_error(fmt::format("Trying to import '{}', which doesn't exist.", path));
    return UUID(nullptr);
  }

  const auto claim = ImportClaim(path);

  const auto file_type = to_asset_file_type(path);
  if (file_type == AssetFileType::Meta) {
    // A sidecar next to a file the importer understands is not the asset -- the source is, and only the source drives
    // the staleness check. Otherwise the sidecar is the whole asset.
    auto source_path = path;
    source_path.replace_extension("");
    if (std::filesystem::exists(source_path) && to_asset_type(to_asset_file_type(source_path)) != AssetType::None) {
      return import_asset(importer, source_path, usage_directive);
    }

    return import_from_meta(importer, path);
  }

  const auto asset_type = to_asset_type(file_type);
  if (asset_type == AssetType::None) {
    return UUID(nullptr);
  }

  if (needs_compiling(file_type)) {
    auto error = std::error_code{};
    std::filesystem::create_directories(importer.cooked_dir, error);
    if (error) {
      importer.session.push_error(fmt::format("Couldn't create {}: {}", importer.cooked_dir, error.message()));
      return UUID(nullptr);
    }

    if (asset_type == AssetType::Model) {
      return import_model(importer, path);
    }

    if (asset_type == AssetType::Scene) {
      return import_scene(importer, path);
    }

    if (asset_type == AssetType::UI || asset_type == AssetType::Font) {
      return import_as_written(importer, path, asset_type);
    }

    return import_compiled_texture(importer, path, usage_directive);
  }

  // Everything else the engine reads straight from its source file.
  const auto meta_path = meta_file_path(path);
  if (std::filesystem::exists(meta_path)) {
    return import_from_meta(importer, meta_path);
  }

  const auto uuid = UUID::generate_random();
  if (!write_simple_meta(path, uuid, asset_type, source_hash(path))) {
    importer.session.push_error(fmt::format("Couldn't write {}.", meta_path));
    return UUID(nullptr);
  }
  note_new_sidecar(importer, path);

  importer.result.assets.push_back(
    ImportedAsset{
      .uuid = uuid,
      .type = asset_type,
      .path = path,
      .source_path = path,
      .origin = path,
      .name = path.filename().string(),
    }
  );

  return uuid;
}

auto import_asset(
  Session& session,
  const std::filesystem::path& cooked_dir,
  const std::filesystem::path& path,
  option<TextureUsage> usage_directive
) -> ImportResult {
  ZoneScoped;

  auto result = ImportResult{};
  auto importer = Importer{.session = session, .cooked_dir = cooked_dir, .result = result};
  result.uuid = import_asset(importer, path, usage_directive);

  return result;
}

auto cook_assets(
  Session& session, const std::filesystem::path& assets_dir, const std::filesystem::path& output_dir, bool is_forced
) -> bool {
  ZoneScoped;

  auto error = std::error_code{};
  std::filesystem::create_directories(output_dir, error);
  if (error) {
    session.push_error(fmt::format("Couldn't create {}: {}", output_dir, error.message()));
    return false;
  }

  // gone rather than skipped per asset, so a texture several models name is still cooked only once
  if (is_forced) {
    auto packs = std::vector<std::filesystem::path>{};
    for (const auto& entry : std::filesystem::recursive_directory_iterator(output_dir, error)) {
      if (entry.is_regular_file() && entry.path().extension() == ".oxpack") {
        packs.push_back(entry.path());
      }
    }

    for (const auto& pack : packs) {
      std::filesystem::remove(pack, error);
    }

    session.push_message(fmt::format("Removed {} packs from {}, cooking everything again.", packs.size(), output_dir));
  }

  // sorted, so two cooks of the same tree produce the same manifest
  auto sources = std::vector<std::filesystem::path>{};
  const auto normalized_output_dir = std::filesystem::absolute(output_dir).lexically_normal();
  for (auto it = std::filesystem::recursive_directory_iterator(assets_dir, error);
       it != std::filesystem::recursive_directory_iterator();
       it.increment(error)) {
    const auto& path = it->path();
    if (it->is_directory()) {
      // this cook's own output, when it lives under the assets
      if (std::filesystem::absolute(path).lexically_normal() == normalized_output_dir) {
        it.disable_recursion_pending();
      }
      continue;
    }

    if (it->is_regular_file()) {
      sources.push_back(path);
    }
  }
  std::ranges::sort(sources);

  // the game's assets mount, so the manifest's source paths are the ones it resolves
  auto vfs = VFS{};
  vfs.mount_dir(VFS::ASSETS_DIR, assets_dir);

  // a file in the output is a pack this cook wrote. decided by where it is rather than by the VFS, which prefers the
  // assets mount when the output sits inside it (a test cook into the project's own Assets folder)
  const auto cooked_relative_path = [&normalized_output_dir](const std::filesystem::path& path) {
    auto relative_path = std::filesystem::absolute(path).lexically_normal().lexically_relative(normalized_output_dir);
    return relative_path.empty() || *relative_path.begin() == ".." ? option<std::filesystem::path>(nullopt)
                                                                   : option<std::filesystem::path>(relative_path);
  };

  auto manifest = AssetManifest{};
  auto seen = ankerl::unordered_dense::set<UUID>{};
  // what actually made it into the manifest, which is all the game will be able to resolve
  auto shipped = ankerl::unordered_dense::set<UUID>{};
  auto scene_sources = std::vector<std::filesystem::path>{};
  auto cooked_packs = ankerl::unordered_dense::set<std::string>{};
  auto succeeded = true;
  for (const auto& source : sources) {
    auto result = import_asset(session, output_dir, source);
    // a file the importer doesn't know is not an error, a known one that yields nothing is
    if (!result.uuid && to_asset_type(to_asset_file_type(source)) != AssetType::None) {
      succeeded = false;
    }

    for (auto& asset : result.assets) {
      if (!seen.emplace(asset.uuid).second) {
        continue;
      }

      auto virtual_path = std::filesystem::path{};
      if (const auto cooked_path = cooked_relative_path(asset.path)) {
        cooked_packs.emplace(cooked_path->generic_string());
        virtual_path = std::filesystem::path(VFS::COOKED_DIR) / *cooked_path;
      } else {
        virtual_path = vfs.to_virtual(asset.path);
        if (*virtual_path.begin() != VFS::ASSETS_DIR) {
          session.push_error(fmt::format("{} is outside {}, it can't ship.", asset.path, assets_dir));
          succeeded = false;
          continue;
        }
      }

      manifest.assets.push_back(
        AssetManifest::Entry{
          .uuid = PackedUUID::pack(asset.uuid),
          .type = asset.type,
          .path = virtual_path.generic_string(),
          .source_path = vfs.to_virtual(asset.source_path).generic_string(),
        }
      );
      shipped.emplace(asset.uuid);
      if (asset.type == AssetType::Scene && !asset.source_path.empty()) {
        scene_sources.push_back(asset.source_path);
      }

      if (asset.material.has_value()) {
        manifest.materials.push_back(AssetManifest::MaterialEntry::pack(asset.uuid, *asset.material));
      }
    }
  }

  // A scene names its assets by UUID and the loader only finds one missing when the game opens it, as a warning and a
  // component left without its asset. Checked once everything is cooked, against what this cook ships.
  for (const auto& scene_path : scene_sources) {
    // a scene that doesn't parse was already reported by its import
    const auto references = scene_references(File::to_string(scene_path));
    if (!references.has_value()) {
      continue;
    }

    for (const auto& reference : references.value()) {
      if (!shipped.contains(reference.uuid)) {
        session.push_error(
          fmt::format(
            "'{}' uses asset {} ({}), which isn't in this cook. Its source was removed or lives outside {}.",
            scene_path,
            reference.uuid.str(),
            reference.where,
            assets_dir
          )
        );
        succeeded = false;
      }
    }
  }

  // Only ever `.oxpack`s: the directory is ours, but nothing else in it was put there by a cook. Collected first,
  // removing entries mid-walk is unspecified.
  auto stale_packs = std::vector<std::filesystem::path>{};
  for (const auto& entry : std::filesystem::recursive_directory_iterator(output_dir, error)) {
    const auto& path = entry.path();
    if (
      entry.is_regular_file() && path.extension() == ".oxpack" &&
      !cooked_packs.contains(path.lexically_relative(output_dir).generic_string())
    ) {
      stale_packs.push_back(path);
    }
  }

  for (const auto& path : stale_packs) {
    std::filesystem::remove(path, error);
  }

  if (!manifest.write(output_dir / AssetManifest::FILE_NAME)) {
    session.push_error(fmt::format("Couldn't write the asset manifest into {}.", output_dir));
    return false;
  }

  session.push_message(
    fmt::format("Cooked {} assets ({} packs) into {}.", manifest.assets.size(), cooked_packs.size(), output_dir)
  );

  return succeeded;
}
} // namespace ox::rc
