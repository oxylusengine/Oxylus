#include "Asset/AssetFile.hpp"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fmt/format.h>
#include <glm/gtc/type_ptr.hpp>
#include <memory>
#include <mutex>
#include <system_error>
#include <zstd.h>

#include "Animation/AnimationClip.hpp"
#include "Animation/Skeleton.hpp"
#include "Core/Enum.hpp"
#include "OS/File.hpp"
#include "Utils/Log.hpp"

namespace ox {
// caps any single length-prefixed container in a pack; the largest thing we store is a mesh blob
constexpr static auto MAX_ENTRY_ELEMENTS = 1_u64 << 31;
// and on what a compressed pack may claim it expands to, before anything is allocated for it
constexpr static auto MAX_PAYLOAD_SIZE = 1_u64 << 32;
// zstd decompresses at the same speed whatever level wrote the frame, so this only trades cook time for size. Past 12
// the search gets much slower for a percent or two: a 22 MB BC7 pack takes 0.6s here and 2.6s at 15
constexpr static auto ZSTD_LEVEL = 12;
// Mesh chunks are nearly all of what a model cook compresses, and for them the search stops paying sooner: a mesh of
// 96M indices takes 12s at 9 and 37s at 12 for 0.3% more bytes, one of 10M indices 1.0s and 2.7s for 0.9%. Lower than
// this the bytes go up faster than the time comes down, 6 is 3% larger
constexpr static auto MESH_ZSTD_LEVEL = 9;

auto PackedUUID::pack(const UUID& uuid) -> PackedUUID {
  auto self = PackedUUID{};
  std::ranges::copy(uuid.bytes(), self.bytes.begin());
  return self;
}

auto PackedUUID::unpack(this const PackedUUID& self) -> UUID {
  auto bytes = self.bytes;
  return UUID::from_bytes(bytes).value_or(UUID(nullptr));
}

auto to_material(const ModelData::Material& src, std::span<const UUID> textures) -> Material {
  const auto resolve = [&](u32 index) -> UUID {
    return index < textures.size() ? textures[index] : UUID(nullptr);
  };

  return Material{
    .albedo_color = glm::make_vec4(src.albedo_color.data()),
    .uv_size = glm::make_vec2(src.uv_size.data()),
    .uv_offset = glm::make_vec2(src.uv_offset.data()),
    .emissive_color = glm::make_vec3(src.emissive_color.data()),
    .roughness_factor = src.roughness_factor,
    .metallic_factor = src.metallic_factor,
    .normal_scale = src.normal_scale,
    .occlusion_strength = src.occlusion_strength,
    .alpha_mode = src.alpha_mode,
    .alpha_cutoff = src.alpha_cutoff,
    .sampling_mode = src.sampling_mode,
    .flip_normal_y = src.flip_normal_y,
    .double_sided = src.double_sided,
    .transmission_factor = src.transmission_factor,
    .ior = src.ior,
    .thickness_factor = src.thickness_factor,
    .attenuation_color = glm::make_vec3(src.attenuation_color.data()),
    .attenuation_distance = src.attenuation_distance,
    .albedo_texture = resolve(src.albedo_texture_index),
    .normal_texture = resolve(src.normal_texture_index),
    .emissive_texture = resolve(src.emissive_texture_index),
    .metallic_roughness_texture = resolve(src.metallic_roughness_texture_index),
    .occlusion_texture = resolve(src.occlusion_texture_index),
    .transmission_texture = resolve(src.transmission_texture_index),
    .thickness_texture = resolve(src.thickness_texture_index),
  };
}

auto to_bone_transform(const ModelData::BoneTransform& src) -> BoneTransform {
  return BoneTransform{
    .rotation = glm::quat::wxyz(src.rotation[3], src.rotation[0], src.rotation[1], src.rotation[2]),
    .translation_scale = glm::make_vec4(src.translation_scale.data()),
  };
}

auto to_skeleton(const ModelData::Skeleton& src) -> Skeleton {
  ZoneScoped;

  auto skeleton = Skeleton{};
  skeleton.bone_names = src.bone_names;
  skeleton.parent_indices = src.parent_indices;

  skeleton.parent_space_reference_pose.reserve(src.parent_space_reference_pose.size());
  for (const auto& bone : src.parent_space_reference_pose) {
    skeleton.parent_space_reference_pose.push_back(to_bone_transform(bone));
  }

  skeleton.inverse_bind_pose.reserve(src.inverse_bind_pose.size());
  for (const auto& bone : src.inverse_bind_pose) {
    skeleton.inverse_bind_pose.push_back(to_bone_transform(bone));
  }

  if (!skeleton.finalize()) {
    return {};
  }

  return skeleton;
}

auto to_animation_clip(const ModelData::Animation& src, const UUID& skeleton_uuid) -> AnimationClip {
  ZoneScoped;

  auto clip = AnimationClip{};
  clip.name = src.name;
  clip.skeleton_uuid = skeleton_uuid;
  clip.frame_count = src.frame_count;
  clip.duration = src.duration;
  clip.compressed_pose_data = src.compressed_pose_data;
  clip.compressed_pose_offsets = src.compressed_pose_offsets;

  clip.track_defs.reserve(src.track_defs.size());
  for (const auto& track : src.track_defs) {
    clip.track_defs.push_back(
      TrackDefinition{
        .translation_range_x = {track.translation_range_x[0], track.translation_range_x[1]},
        .translation_range_y = {track.translation_range_y[0], track.translation_range_y[1]},
        .translation_range_z = {track.translation_range_z[0], track.translation_range_z[1]},
        .scale_range = {track.scale_range[0], track.scale_range[1]},
        .constant_rotation = {track.constant_rotation[0], track.constant_rotation[1], track.constant_rotation[2]},
        .track_read_offset = track.track_read_offset,
        .is_rotation_static = track.is_rotation_static,
        .is_translation_static = track.is_translation_static,
        .is_scale_static = track.is_scale_static,
      }
    );
  }

  return clip;
}

auto to_model_bone_transform(const BoneTransform& src) -> ModelData::BoneTransform {
  return ModelData::BoneTransform{
    .rotation = {src.rotation.x, src.rotation.y, src.rotation.z, src.rotation.w},
    .translation_scale =
      {src.translation_scale.x, src.translation_scale.y, src.translation_scale.z, src.translation_scale.w},
  };
}

auto to_model_skeleton(const Skeleton& src) -> ModelData::Skeleton {
  ZoneScoped;

  auto skeleton = ModelData::Skeleton{};
  skeleton.bone_names = src.bone_names;
  skeleton.parent_indices = src.parent_indices;

  skeleton.parent_space_reference_pose.reserve(src.parent_space_reference_pose.size());
  for (const auto& bone : src.parent_space_reference_pose) {
    skeleton.parent_space_reference_pose.push_back(to_model_bone_transform(bone));
  }

  skeleton.inverse_bind_pose.reserve(src.inverse_bind_pose.size());
  for (const auto& bone : src.inverse_bind_pose) {
    skeleton.inverse_bind_pose.push_back(to_model_bone_transform(bone));
  }

  return skeleton;
}

auto to_model_animation(const AnimationClip& src) -> ModelData::Animation {
  ZoneScoped;

  auto animation = ModelData::Animation{};
  animation.name = src.name;
  animation.frame_count = src.frame_count;
  animation.duration = src.duration;
  animation.compressed_pose_data = src.compressed_pose_data;
  animation.compressed_pose_offsets = src.compressed_pose_offsets;

  animation.track_defs.reserve(src.track_defs.size());
  for (const auto& track : src.track_defs) {
    animation.track_defs.push_back(
      ModelData::AnimationTrack{
        .translation_range_x = {track.translation_range_x.start, track.translation_range_x.length},
        .translation_range_y = {track.translation_range_y.start, track.translation_range_y.length},
        .translation_range_z = {track.translation_range_z.start, track.translation_range_z.length},
        .scale_range = {track.scale_range.start, track.scale_range.length},
        .constant_rotation =
          {track.constant_rotation.data0, track.constant_rotation.data1, track.constant_rotation.data2},
        .track_read_offset = track.track_read_offset,
        .is_rotation_static = track.is_rotation_static,
        .is_translation_static = track.is_translation_static,
        .is_scale_static = track.is_scale_static,
      }
    );
  }

  return animation;
}

// the open pack: its mapping and the header read out of it
struct AssetPackReader::Impl {
  File file = {};
  std::span<const u8> bytes = {};
  AssetFileHeader header = {};
};

// the way a chunk is read back, in one place so a whole chunk and a chunk filled in pieces can't disagree. A compressed
// chunk is a zstd stream that `fill` drains as far as the caller has room for, an uncompressed one is plain bytes
struct ChunkStream {
  std::span<const u8> input = {};
  usize position = 0;
  bool compressed = false;
  bool frame_done = false;
  std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> context = {nullptr, ZSTD_freeDCtx};

  static auto make(std::span<const u8> stored, bool is_compressed) -> ChunkStream {
    auto stream = ChunkStream{.input = stored, .compressed = is_compressed};
    if (is_compressed) {
      stream.context.reset(ZSTD_createDCtx());
    }

    return stream;
  }

  // produces exactly `dst.size()` more bytes, false when the chunk has fewer or fails to decode
  auto fill(this ChunkStream& self, std::span<u8> dst) -> bool {
    if (!self.compressed) {
      if (dst.size() > self.input.size() - self.position) {
        return false;
      }

      if (!dst.empty()) {
        std::memcpy(dst.data(), self.input.data() + self.position, dst.size());
      }

      self.position += dst.size();

      return true;
    }

    if (!self.context) {
      return false;
    }

    auto out = ZSTD_outBuffer{dst.data(), dst.size(), 0};
    auto in = ZSTD_inBuffer{self.input.data(), self.input.size(), self.position};
    while (out.pos < out.size) {
      const auto in_before = in.pos;
      const auto out_before = out.pos;
      const auto remaining = ZSTD_decompressStream(self.context.get(), &out, &in);
      if (ZSTD_isError(remaining)) {
        return false;
      }

      if (remaining == 0) {
        self.frame_done = true;
        // the frame ended before the room was filled
        if (out.pos < out.size) {
          return false;
        }
      }

      // no input left and nothing produced, the frame is cut short
      if (in.pos == in_before && out.pos == out_before) {
        return false;
      }
    }
    self.position = in.pos;

    return true;
  }

  // the chunk has to end exactly where the caller stopped asking
  auto finish(this ChunkStream& self) -> bool {
    if (!self.compressed) {
      return self.position == self.input.size();
    }

    // the frame can still owe its end marker or checksum after its last byte came out
    auto scratch = u8{};
    auto in = ZSTD_inBuffer{self.input.data(), self.input.size(), self.position};
    while (!self.frame_done) {
      auto out = ZSTD_outBuffer{&scratch, 1, 0};
      const auto in_before = in.pos;
      const auto remaining = ZSTD_decompressStream(self.context.get(), &out, &in);
      if (ZSTD_isError(remaining) || out.pos != 0) {
        return false;
      }

      self.frame_done = remaining == 0;
      if (!self.frame_done && in.pos == in_before) {
        return false;
      }
    }
    self.position = in.pos;

    return self.position == self.input.size();
  }
};

// compresses two pieces that are joined end to end into one zstd frame that records its size
static auto compress_frame(std::span<const u8> first, std::span<const u8> second, i32 level = ZSTD_LEVEL)
  -> std::expected<std::vector<u8>, std::string> {
  ZoneScoped;

  static thread_local auto context = std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>(nullptr, ZSTD_freeCCtx);
  if (!context) {
    context.reset(ZSTD_createCCtx());
  }

  const auto total = first.size() + second.size();
  ZSTD_CCtx_reset(context.get(), ZSTD_reset_session_only);
  ZSTD_CCtx_setParameter(context.get(), ZSTD_c_compressionLevel, level);
  ZSTD_CCtx_setPledgedSrcSize(context.get(), total);

  auto buffer = std::vector<u8>(ZSTD_compressBound(total));
  auto out = ZSTD_outBuffer{buffer.data(), buffer.size(), 0};
  const std::array<std::span<const u8>, 2> pieces = {first, second};
  for (auto i = 0_sz; i < pieces.size(); i++) {
    const auto is_last = i + 1 == pieces.size();
    auto in = ZSTD_inBuffer{pieces[i].data(), pieces[i].size(), 0};
    while (true) {
      if (out.pos == out.size) {
        buffer.resize(std::max<usize>(buffer.size() * 2, 64));
        out.dst = buffer.data();
        out.size = buffer.size();
      }

      const auto remaining = ZSTD_compressStream2(context.get(), &out, &in, is_last ? ZSTD_e_end : ZSTD_e_continue);
      if (ZSTD_isError(remaining)) {
        return std::unexpected(std::string(ZSTD_getErrorName(remaining)));
      }

      if (is_last ? remaining == 0 : in.pos == in.size) {
        break;
      }
    }
  }

  // the buffer was sized for input that doesn't compress at all, and a chunk can wait a long time for its turn in the
  // file. Kept at that size it would hold as much memory as what went into it
  buffer.resize(out.pos);
  buffer.shrink_to_fit();

  return buffer;
}

static auto serialize_header(const AssetFileHeader& header) -> std::expected<std::vector<u8>, std::string> {
  auto [data, ser] = zpp::bits::data_out();
  if (zpp::bits::failure(ser(header)) || ser.position() != AssetFileHeader::SERIALIZED_SIZE) {
    return std::unexpected(std::string("failed to serialize the pack header"));
  }

  return std::vector<u8>(
    reinterpret_cast<const u8*>(data.data()),
    reinterpret_cast<const u8*>(data.data()) + ser.position()
  );
}

AssetPackReader::AssetPackReader(std::unique_ptr<Impl> state) : impl(std::move(state)) {}

AssetPackReader::~AssetPackReader() = default;

auto AssetPackReader::open(const std::filesystem::path& path)
  -> std::expected<std::shared_ptr<AssetPackReader>, std::string> {
  ZoneScoped;

  auto state = std::make_unique<Impl>();
  state->file = File(path, FileAccess::Read);
  if (!state->file) {
    return std::unexpected(std::string("failed to open the file"));
  }

  const auto file_size = static_cast<u64>(state->file.size);
  if (file_size < AssetFileHeader::SERIALIZED_SIZE) {
    return std::unexpected(std::string("the file is too small to be a pack"));
  }

  auto* mapped_data = state->file.map();
  if (!mapped_data) {
    return std::unexpected(std::string("failed to map the file"));
  }

  state->bytes = std::span(static_cast<const u8*>(mapped_data), file_size);
  auto header_deser = zpp::bits::in(state->bytes.first(AssetFileHeader::SERIALIZED_SIZE));
  if (zpp::bits::failure(header_deser(state->header))) {
    return std::unexpected(std::string("failed to deserialize the header"));
  }

  const auto& header = state->header;
  if (header.magic != AssetFileHeader::SIGNATURE) {
    return std::unexpected(std::string("failed to deserialize the header, signatures don't match"));
  }

  if (header.version != AssetFileHeader::VERSION) {
    return std::unexpected(
      fmt::format("built with version {}, expected {}, recompile it", header.version, AssetFileHeader::VERSION)
    );
  }

  // the metadata closes the file, and every chunk sits between the header and it
  if (
    header.metadata_offset < AssetFileHeader::SERIALIZED_SIZE || header.metadata_offset > file_size ||
    header.metadata_size > file_size - header.metadata_offset
  ) {
    return std::unexpected(std::string("the metadata lies outside the file, it is probably truncated"));
  }

  return std::shared_ptr<AssetPackReader>(new AssetPackReader(std::move(state)));
}

auto AssetPackReader::metadata(this const AssetPackReader& self) -> std::span<const u8> {
  return self.impl->bytes.subspan(self.impl->header.metadata_offset, self.impl->header.metadata_size);
}

auto AssetPackReader::header(this const AssetPackReader& self) -> const AssetFileHeader& { return self.impl->header; }

auto AssetPackReader::file_size(this const AssetPackReader& self) -> u64 { return self.impl->bytes.size(); }

auto AssetPackReader::is_valid_chunk(this const AssetPackReader& self, const AssetChunk& chunk) -> bool {
  if (chunk.size == 0) {
    return chunk.stored_size == 0;
  }

  const auto region_end = self.impl->header.metadata_offset;
  if (
    chunk.stored_size == 0 || chunk.offset < AssetFileHeader::SERIALIZED_SIZE || chunk.offset > region_end ||
    chunk.stored_size > region_end - chunk.offset
  ) {
    return false;
  }

  const auto stored = self.impl->bytes.subspan(chunk.offset, chunk.stored_size);
  if (!(self.impl->header.flags & AssetFileFlags::Zstd)) {
    return chunk.stored_size == chunk.size;
  }

  // the frame names its own size, and a ref that disagrees is a corrupt one
  return ZSTD_getFrameContentSize(stored.data(), stored.size()) == chunk.size;
}

// a stream over one chunk, or what is wrong with the ref
static auto open_chunk_stream(const AssetPackReader& reader, const AssetChunk& chunk, std::span<const u8> bytes)
  -> std::expected<ChunkStream, std::string> {
  if (!reader.is_valid_chunk(chunk)) {
    return std::unexpected(
      fmt::format("chunk at {} (stored {}, size {}) is outside the file", chunk.offset, chunk.stored_size, chunk.size)
    );
  }

  const auto stored = chunk.size == 0 ? std::span<const u8>() : bytes.subspan(chunk.offset, chunk.stored_size);

  return ChunkStream::make(stored, static_cast<bool>(reader.header().flags & AssetFileFlags::Zstd) && chunk.size != 0);
}

auto AssetPackReader::read_chunk(this const AssetPackReader& self, const AssetChunk& chunk, std::span<u8> dst)
  -> std::expected<void, std::string> {
  ZoneScoped;

  if (dst.size() != chunk.size) {
    return std::unexpected(
      fmt::format("chunk expands to {} bytes but the destination holds {}", chunk.size, dst.size())
    );
  }

  auto stream = open_chunk_stream(self, chunk, self.impl->bytes);
  if (!stream) {
    return std::unexpected(std::move(stream.error()));
  }

  if (!stream->fill(dst) || !stream->finish()) {
    return std::unexpected(std::string("failed to decompress a chunk, it is corrupt or cut short"));
  }

  return {};
}

auto AssetPackReader::read_mesh_blob(this const AssetPackReader& self, const ModelData::Mesh& mesh, std::span<u8> dst)
  -> std::expected<void, std::string> {
  ZoneScoped;

  const auto layout = mesh.chunked_layout();
  if (!layout) {
    return std::unexpected(std::string("the mesh's chunks don't agree with its LOD0 index list"));
  }

  if (dst.size() != layout->blob_size()) {
    return std::unexpected(
      fmt::format("the blob is {} bytes but the destination holds {}", layout->blob_size(), dst.size())
    );
  }

  auto blob_stream = open_chunk_stream(self, mesh.blob_chunk, self.impl->bytes);
  if (!blob_stream) {
    return std::unexpected(std::move(blob_stream.error()));
  }

  const auto failure = std::string("failed to decompress a mesh blob, it is corrupt or cut short");
  if (!blob_stream->fill(dst.first(layout->head_size))) {
    return std::unexpected(failure);
  }

  if (
    auto indices = self.read_chunk(mesh.lod0_indices_chunk, dst.subspan(layout->head_size, layout->indices_size));
    !indices
  ) {
    return indices;
  }

  if (!blob_stream->fill(dst.last(layout->tail_size)) || !blob_stream->finish()) {
    return std::unexpected(failure);
  }

  return {};
}

auto AssetPackReader::read_mesh_collision_positions(this const AssetPackReader& self, const ModelData::Mesh& mesh)
  -> std::expected<std::vector<f32>, std::string> {
  ZoneScoped;

  if (mesh.collision_positions_chunk.size % sizeof(f32) != 0) {
    return std::unexpected(std::string("the collision positions aren't a whole number of floats"));
  }

  auto positions = std::vector<f32>(mesh.collision_positions_chunk.size / sizeof(f32));
  auto bytes = std::span(reinterpret_cast<u8*>(positions.data()), positions.size() * sizeof(f32));
  if (auto read = self.read_chunk(mesh.collision_positions_chunk, bytes); !read) {
    return std::unexpected(std::move(read.error()));
  }

  return positions;
}

// the entries out of the metadata frame
static auto read_entries(const AssetPackReader& reader) -> std::expected<std::vector<AssetFileEntry>, std::string> {
  ZoneScoped;

  const auto stored = reader.metadata();
  auto decompressed = std::vector<u8>{};
  auto payload = stored;
  if (reader.header().flags & AssetFileFlags::Zstd) {
    const auto payload_size = ZSTD_getFrameContentSize(stored.data(), stored.size());
    if (
      payload_size == ZSTD_CONTENTSIZE_ERROR || payload_size == ZSTD_CONTENTSIZE_UNKNOWN ||
      payload_size > MAX_PAYLOAD_SIZE
    ) {
      return std::unexpected(std::string("the metadata is a corrupt compressed frame"));
    }

    decompressed.resize(payload_size);
    const auto written = ZSTD_decompress(decompressed.data(), decompressed.size(), stored.data(), stored.size());
    if (ZSTD_isError(written) || written != payload_size) {
      return std::unexpected(
        fmt::format(
          "failed to decompress the metadata: {}",
          ZSTD_isError(written) ? ZSTD_getErrorName(written) : "truncated"
        )
      );
    }

    payload = decompressed;
  }

  // a pack is untrusted input: a corrupt length prefix must not turn into a huge allocation
  auto entries = std::vector<AssetFileEntry>();
  auto deser = zpp::bits::in(payload, zpp::bits::alloc_limit<MAX_ENTRY_ELEMENTS>{});
  if (zpp::bits::failure(deser(entries))) {
    return std::unexpected(std::string("failed to deserialize the entries"));
  }

  return entries;
}

// every chunk ref of every mesh has to land inside the file and agree with the mesh
static auto validate_mesh_chunks(const AssetPackReader& reader, std::span<const AssetFileEntry> entries)
  -> std::expected<void, std::string> {
  for (const auto& entry : entries) {
    const auto* model = std::get_if<ModelData>(&entry.data);
    if (!model) {
      continue;
    }

    for (const auto& mesh : model->meshes) {
      if (
        !reader.is_valid_chunk(mesh.blob_chunk) || !reader.is_valid_chunk(mesh.lod0_indices_chunk) ||
        !reader.is_valid_chunk(mesh.collision_positions_chunk)
      ) {
        return std::unexpected(fmt::format("mesh '{}' has a chunk outside the file", mesh.name));
      }

      if (!mesh.chunked_layout()) {
        return std::unexpected(
          fmt::format("mesh '{}' has chunks that don't agree with its LOD0 index list", mesh.name)
        );
      }

      if (mesh.collision_positions_chunk.size % sizeof(f32) != 0) {
        return std::unexpected(fmt::format("mesh '{}' has collision positions that aren't whole floats", mesh.name));
      }

      // a deferred load sizes a buffer from these before it reads anything
      if (
        mesh.blob_chunk.size + mesh.lod0_indices_chunk.size > MAX_PAYLOAD_SIZE ||
        mesh.collision_positions_chunk.size > MAX_PAYLOAD_SIZE
      ) {
        return std::unexpected(fmt::format("mesh '{}' is too large", mesh.name));
      }
    }
  }

  return {};
}

auto AssetFile::unpack(const std::filesystem::path& path) -> option<AssetFile> {
  ZoneScoped;

  auto reader = AssetPackReader::open(path);
  if (!reader) {
    OX_LOG_ERROR("Failed to read asset file '{}': {}", path, reader.error());
    return nullopt;
  }

  auto entries = read_entries(**reader);
  if (!entries) {
    OX_LOG_ERROR("Failed to read asset file '{}': {}", path, entries.error());
    return nullopt;
  }

  if (auto valid = validate_mesh_chunks(**reader, *entries); !valid) {
    OX_LOG_ERROR("Failed to read asset file '{}': {}", path, valid.error());
    return nullopt;
  }

  // bring every mesh's chunks back into its vectors, so a caller that never heard of chunks sees what was packed
  for (auto& entry : *entries) {
    auto* model = std::get_if<ModelData>(&entry.data);
    if (!model) {
      continue;
    }

    for (auto& mesh : model->meshes) {
      const auto total = mesh.blob_chunk.size + mesh.lod0_indices_chunk.size;
      if (total > MAX_PAYLOAD_SIZE || mesh.collision_positions_chunk.size > MAX_PAYLOAD_SIZE) {
        OX_LOG_ERROR("Failed to read asset file '{}': mesh '{}' is too large", path, mesh.name);
        return nullopt;
      }

      mesh.blob.resize(total);
      if (auto read = (*reader)->read_mesh_blob(mesh, mesh.blob); !read) {
        OX_LOG_ERROR("Failed to read asset file '{}': {}", path, read.error());
        return nullopt;
      }

      auto positions = (*reader)->read_mesh_collision_positions(mesh);
      if (!positions) {
        OX_LOG_ERROR("Failed to read asset file '{}': {}", path, positions.error());
        return nullopt;
      }

      mesh.collision_positions = std::move(*positions);
      mesh.blob_chunk = {};
      mesh.lod0_indices_chunk = {};
      mesh.collision_positions_chunk = {};
    }
  }

  return AssetFile{
    .flags = (*reader)->header().flags,
    .source_hash = (*reader)->header().source_hash,
    .entries = std::move(*entries),
  };
}

auto AssetFile::open_deferred(const std::filesystem::path& path) -> option<DeferredAssetFile> {
  ZoneScoped;

  auto reader = AssetPackReader::open(path);
  if (!reader) {
    OX_LOG_ERROR("Failed to open asset file '{}': {}", path, reader.error());
    return nullopt;
  }

  auto entries = read_entries(**reader);
  if (!entries) {
    OX_LOG_ERROR("Failed to open asset file '{}': {}", path, entries.error());
    return nullopt;
  }

  if (auto valid = validate_mesh_chunks(**reader, *entries); !valid) {
    OX_LOG_ERROR("Failed to open asset file '{}': {}", path, valid.error());
    return nullopt;
  }

  return DeferredAssetFile{
    .file =
      AssetFile{
        .flags = (*reader)->header().flags,
        .source_hash = (*reader)->header().source_hash,
        .entries = std::move(*entries),
      },
    .reader = std::move(*reader),
  };
}

auto AssetFile::read_source_hash(const std::filesystem::path& path) -> option<u64> {
  ZoneScoped;

  // a missing pack only means it isn't cooked yet, but `File` logs every failed open as an error
  auto exists_error = std::error_code{};
  if (!std::filesystem::exists(path, exists_error)) {
    return nullopt;
  }

  auto file = File(path, FileAccess::Read);
  if (!file) {
    return nullopt;
  }

  auto* mapped_data = file.map();
  if (!mapped_data) {
    return nullopt;
  }

  auto header_deser = zpp::bits::in(std::span(static_cast<u8*>(mapped_data), file.size));
  auto header = AssetFileHeader{};
  if (
    zpp::bits::failure(header_deser(header)) || header.magic != AssetFileHeader::SIGNATURE ||
    header.version != AssetFileHeader::VERSION
  ) {
    return nullopt;
  }

  return header.source_hash;
}

struct AssetFileWriter::Impl {
  std::mutex mutex = {};
  File file = {};
  std::filesystem::path target_path = {};
  std::filesystem::path temp_path = {};
  AssetFileFlags flags = AssetFileFlags::None;
  u64 cursor = 0;
  // the temp file exists and may still be written
  bool is_open = false;
  std::string failure = {};

  ~Impl() { discard(); }

  // closes and removes the temp file, the caller holds the lock or is the last one left
  auto discard(this Impl& self) -> void {
    if (!self.is_open) {
      return;
    }

    self.is_open = false;
    self.file.close();
    auto ignored = std::error_code{};
    std::filesystem::remove(self.temp_path, ignored);
  }

  auto fail(this Impl& self, std::string message) -> std::unexpected<std::string> {
    if (self.failure.empty()) {
      self.failure = message;
    }

    self.discard();

    return std::unexpected(std::move(message));
  }
};

AssetFileWriter::AssetFileWriter() : impl(std::make_unique<Impl>()) {}

AssetFileWriter::~AssetFileWriter() = default;

AssetFileWriter::AssetFileWriter(AssetFileWriter&& other) noexcept = default;

auto AssetFileWriter::operator=(AssetFileWriter&& other) noexcept -> AssetFileWriter& = default;

auto AssetFileWriter::begin(this AssetFileWriter& self, const std::filesystem::path& path, AssetFileFlags flags)
  -> std::expected<void, std::string> {
  ZoneScoped;

  auto lock = std::unique_lock(self.impl->mutex);
  if (self.impl->is_open) {
    return std::unexpected(std::string("the writer has begun already"));
  }

  // a pack cut short still carries a valid header and source hash, so the cook would take it as current. Writing beside
  // it and renaming over only once every byte is down leaves either the old pack or the whole new one
  auto temp_path = path;
  temp_path += ".tmp";
  auto file = File(temp_path, FileAccess::Write);
  if (!file) {
    return std::unexpected(fmt::format("failed to open '{}' for writing", temp_path.string()));
  }

  // the header is rewritten by `finish`, this only holds its place
  auto placeholder = serialize_header({.flags = flags});
  if (!placeholder) {
    return std::unexpected(std::move(placeholder.error()));
  }

  self.impl->file = std::move(file);
  self.impl->target_path = path;
  self.impl->temp_path = std::move(temp_path);
  self.impl->flags = flags;
  self.impl->cursor = 0;
  self.impl->failure.clear();
  self.impl->is_open = true;
  if (self.impl->file.write_data(placeholder->data(), placeholder->size()) != placeholder->size()) {
    return self.impl->fail(fmt::format("failed to write '{}'", self.impl->temp_path.string()));
  }

  self.impl->cursor = placeholder->size();

  return {};
}

auto AssetFileWriter::append_chunk(this AssetFileWriter& self, std::span<const u8> bytes)
  -> std::expected<AssetChunk, std::string> {
  return self.append_chunk(bytes, {});
}

// two pieces joined end to end as a chunk of a pack with `flags`, a zstd frame written at `level` when they ask for one
static auto compress_pieces(AssetFileFlags flags, std::span<const u8> first, std::span<const u8> second, i32 level)
  -> std::expected<CompressedChunk, std::string> {
  const auto total = first.size() + second.size();
  if (total == 0) {
    return CompressedChunk{};
  }

  if (flags & AssetFileFlags::Zstd) {
    auto frame = compress_frame(first, second, level);
    if (!frame) {
      return std::unexpected(fmt::format("failed to compress a chunk: {}", frame.error()));
    }

    return CompressedChunk{.stored = std::move(*frame), .size = total};
  }

  auto stored = std::vector<u8>();
  stored.reserve(total);
  stored.insert(stored.end(), first.begin(), first.end());
  stored.insert(stored.end(), second.begin(), second.end());

  return CompressedChunk{.stored = std::move(stored), .size = total};
}

auto AssetFileWriter::compress_chunk(
  this const AssetFileWriter& self, std::span<const u8> first, std::span<const u8> second
) -> std::expected<CompressedChunk, std::string> {
  ZoneScoped;

  // the flags are fixed by `begin`, which the caller finished before any thread got here
  return compress_pieces(self.impl->flags, first, second, ZSTD_LEVEL);
}

auto AssetFileWriter::append_compressed(this AssetFileWriter& self, const CompressedChunk& chunk)
  -> std::expected<AssetChunk, std::string> {
  ZoneScoped;

  if (chunk.size == 0) {
    return AssetChunk{};
  }

  auto lock = std::unique_lock(self.impl->mutex);
  if (!self.impl->is_open) {
    return std::unexpected(self.impl->failure.empty() ? std::string("the writer isn't open") : self.impl->failure);
  }

  const auto placed = AssetChunk{
    .offset = self.impl->cursor,
    .stored_size = chunk.stored.size(),
    .size = chunk.size,
  };
  if (self.impl->file.write_data(chunk.stored.data(), chunk.stored.size()) != chunk.stored.size()) {
    return self.impl->fail(fmt::format("failed to write '{}'", self.impl->temp_path.string()));
  }

  self.impl->cursor += placed.stored_size;

  return placed;
}

auto AssetFileWriter::append_chunk(this AssetFileWriter& self, std::span<const u8> first, std::span<const u8> second)
  -> std::expected<AssetChunk, std::string> {
  ZoneScoped;

  // compressing happens outside the lock, only the append holds it
  auto compressed = self.compress_chunk(first, second);
  if (!compressed) {
    return std::unexpected(std::move(compressed.error()));
  }

  return self.append_compressed(*compressed);
}

auto AssetFileWriter::compress_mesh(this const AssetFileWriter& self, ModelData::Mesh& mesh, bool release_memory)
  -> std::expected<CompressedMesh, std::string> {
  ZoneScoped;

  const auto layout = mesh.blob_layout(mesh.blob.size());
  if (!layout) {
    return std::unexpected(fmt::format("mesh '{}' has a LOD0 index list that lies outside its blob", mesh.name));
  }

  const auto blob = std::span<const u8>(mesh.blob);
  const auto indices = blob.subspan(layout->head_size, layout->indices_size);
  const auto collision = std::span(
    reinterpret_cast<const u8*>(mesh.collision_positions.data()),
    mesh.collision_positions.size() * sizeof(f32)
  );

  const auto flags = self.impl->flags;
  const auto head = blob.first(layout->head_size);
  const auto tail = blob.last(layout->tail_size);
  auto result = CompressedMesh{};
  auto blob_chunk = compress_pieces(flags, head, tail, MESH_ZSTD_LEVEL);
  if (!blob_chunk) {
    return std::unexpected(std::move(blob_chunk.error()));
  }

  result.blob = std::move(*blob_chunk);

  auto indices_chunk = compress_pieces(flags, indices, {}, MESH_ZSTD_LEVEL);
  if (!indices_chunk) {
    return std::unexpected(std::move(indices_chunk.error()));
  }

  result.lod0_indices = std::move(*indices_chunk);

  auto collision_chunk = compress_pieces(flags, collision, {}, MESH_ZSTD_LEVEL);
  if (!collision_chunk) {
    return std::unexpected(std::move(collision_chunk.error()));
  }

  result.collision_positions = std::move(*collision_chunk);

  if (release_memory) {
    std::vector<u8>().swap(mesh.blob);
    std::vector<f32>().swap(mesh.collision_positions);
  }

  return result;
}

auto AssetFileWriter::append_compressed_mesh(
  this AssetFileWriter& self, const CompressedMesh& compressed, ModelData::Mesh& mesh
) -> std::expected<void, std::string> {
  ZoneScoped;

  auto blob_chunk = self.append_compressed(compressed.blob);
  if (!blob_chunk) {
    return std::unexpected(std::move(blob_chunk.error()));
  }

  auto indices_chunk = self.append_compressed(compressed.lod0_indices);
  if (!indices_chunk) {
    return std::unexpected(std::move(indices_chunk.error()));
  }

  auto collision_chunk = self.append_compressed(compressed.collision_positions);
  if (!collision_chunk) {
    return std::unexpected(std::move(collision_chunk.error()));
  }

  mesh.blob_chunk = *blob_chunk;
  mesh.lod0_indices_chunk = *indices_chunk;
  mesh.collision_positions_chunk = *collision_chunk;

  return {};
}

auto AssetFileWriter::append_mesh(this AssetFileWriter& self, ModelData::Mesh& mesh, bool release_memory)
  -> std::expected<void, std::string> {
  ZoneScoped;

  auto compressed = self.compress_mesh(mesh, release_memory);
  if (!compressed) {
    return std::unexpected(std::move(compressed.error()));
  }

  return self.append_compressed_mesh(*compressed, mesh);
}

auto AssetFileWriter::finish(this AssetFileWriter& self, std::span<const AssetFileEntry> entries, u64 source_hash)
  -> std::expected<void, std::string> {
  ZoneScoped;

  auto lock = std::unique_lock(self.impl->mutex);
  if (!self.impl->is_open) {
    return std::unexpected(self.impl->failure.empty() ? std::string("the writer isn't open") : self.impl->failure);
  }

  auto [data, ser] = zpp::bits::data_out();
  if (zpp::bits::failure(ser(entries))) {
    return self.impl->fail("failed to serialize the asset entries");
  }

  const auto metadata = std::span(reinterpret_cast<const u8*>(data.data()), ser.position());
  auto compressed = std::vector<u8>{};
  auto stored = metadata;
  if (self.impl->flags & AssetFileFlags::Zstd) {
    auto frame = compress_frame(metadata, {});
    if (!frame) {
      return self.impl->fail(fmt::format("failed to compress the metadata: {}", frame.error()));
    }

    compressed = std::move(*frame);
    stored = compressed;
  }

  if (self.impl->file.write_data(stored.data(), stored.size()) != stored.size()) {
    return self.impl->fail(fmt::format("failed to write '{}'", self.impl->temp_path.string()));
  }

  const auto header = serialize_header({
    .flags = self.impl->flags,
    .source_hash = source_hash,
    .metadata_offset = self.impl->cursor,
    .metadata_size = stored.size(),
  });
  if (!header) {
    return self.impl->fail(header.error());
  }

  self.impl->file.seek(0);
  if (self.impl->file.write_data(header->data(), header->size()) != header->size()) {
    return self.impl->fail(fmt::format("failed to write '{}'", self.impl->temp_path.string()));
  }

  // the file has to be closed before it can be renamed over
  self.impl->file.close();
  auto error = std::error_code{};
  std::filesystem::rename(self.impl->temp_path, self.impl->target_path, error);
  if (error) {
    return self.impl->fail(fmt::format("failed to replace '{}': {}", self.impl->target_path.string(), error.message()));
  }

  self.impl->is_open = false;

  return {};
}

auto AssetFileWriter::abort(this AssetFileWriter& self) -> void {
  auto lock = std::unique_lock(self.impl->mutex);
  self.impl->discard();
}

auto AssetFile::pack(this AssetFile& self, const std::filesystem::path& path) -> bool {
  ZoneScoped;

  auto writer = AssetFileWriter();
  if (auto begun = writer.begin(path, self.flags); !begun) {
    OX_LOG_ERROR("Failed to write asset file '{}': {}", path, begun.error());
    return false;
  }

  // meshes go through in entry order on this one thread, which keeps the chunk order, and so the file, the same from
  // one run to the next
  for (auto& entry : self.entries) {
    auto* model = std::get_if<ModelData>(&entry.data);
    if (!model) {
      continue;
    }

    for (auto& mesh : model->meshes) {
      // chunk refs with no data behind them belong to a pack this one knows nothing about
      if (
        (mesh.blob.empty() && mesh.blob_chunk.size != 0) ||
        (mesh.collision_positions.empty() && mesh.collision_positions_chunk.size != 0)
      ) {
        OX_LOG_ERROR("Failed to write asset file '{}': mesh '{}' was opened deferred and has no data", path, mesh.name);
        return false;
      }

      if (auto appended = writer.append_mesh(mesh, false); !appended) {
        OX_LOG_ERROR("Failed to write asset file '{}': {}", path, appended.error());
        return false;
      }
    }
  }

  if (auto finished = writer.finish(self.entries, self.source_hash); !finished) {
    OX_LOG_ERROR("Failed to write asset file '{}': {}", path, finished.error());
    return false;
  }

  return true;
}

auto AssetFile::add_entry(this AssetFile& self, ShaderPipelineData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::Shader,
      .data = std::move(entry),
    }
  );
}

auto AssetFile::add_entry(this AssetFile& self, TextureData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::Texture,
      .data = std::move(entry),
    }
  );
}

auto AssetFile::add_entry(this AssetFile& self, ModelData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::Model,
      .data = std::move(entry),
    }
  );
}

auto AssetFile::add_entry(this AssetFile& self, SceneData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::Scene,
      .data = std::move(entry),
    }
  );
}

auto AssetFile::add_entry(this AssetFile& self, UIData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::UI,
      .data = std::move(entry),
    }
  );
}

auto AssetFile::add_entry(this AssetFile& self, FontData&& entry, const PackedUUID& uuid) -> void {
  ZoneScoped;

  self.entries.push_back(
    AssetFileEntry{
      .uuid = uuid,
      .type = AssetType::Font,
      .data = std::move(entry),
    }
  );
}

} // namespace ox
