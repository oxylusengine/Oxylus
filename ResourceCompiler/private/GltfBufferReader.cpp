#include "GltfBufferReader.hpp"

#include <charconv>
#include <fmt/format.h>
#include <fmt/std.h>
#include <meshoptimizer.h>
#include <system_error>
#include <variant>

#include "Core/Option.hpp"
#include "GltfUri.hpp"

namespace ox::rc {
auto gltf_uri_path(const std::filesystem::path& gltf_directory, std::string_view uri) -> std::filesystem::path {
  auto decoded = std::string();
  decoded.reserve(uri.size());
  for (auto i = 0_sz; i < uri.size(); i++) {
    auto value = 0_u32;
    if (
      uri[i] == '%' && i + 2 < uri.size() &&
      std::from_chars(uri.data() + i + 1, uri.data() + i + 3, value, 16).ec == std::errc{}
    ) {
      decoded.push_back(static_cast<c8>(value));
      i += 2;
    } else {
      decoded.push_back(uri[i]);
    }
  }

  return gltf_directory / std::filesystem::path(std::u8string(decoded.begin(), decoded.end()));
}

auto GltfBufferFiles::build(Session& session, const fastgltf::Asset& asset, const std::filesystem::path& gltf_path)
  -> option<GltfBufferFiles> {
  ZoneScoped;

  auto table = GltfBufferFiles{};
  table.files.resize(asset.buffers.size());
  table.bytes.resize(asset.buffers.size());
  for (auto buffer_index = 0_sz; buffer_index < asset.buffers.size(); buffer_index++) {
    const auto& buffer = asset.buffers[buffer_index];
    const auto* uri = std::get_if<fastgltf::sources::URI>(&buffer.data);
    if (!uri) {
      continue;
    }

    if (!uri->uri.isLocalPath()) {
      session.push_error(
        fmt::format(
          "Buffer {} of '{}' names '{}', which isn't a local file.",
          buffer_index,
          gltf_path,
          uri->uri.string()
        )
      );
      return nullopt;
    }

    const auto file_path = gltf_uri_path(gltf_path.parent_path(), uri->uri.string());
    // checked first, `File` logs every failed open
    auto exists_error = std::error_code{};
    if (!std::filesystem::is_regular_file(file_path, exists_error)) {
      session.push_error(
        fmt::format("Buffer {} of '{}' names '{}', which doesn't exist.", buffer_index, gltf_path, file_path)
      );
      return nullopt;
    }

    auto file = File(file_path, FileAccess::Read);
    if (!file) {
      session.push_error(fmt::format("Failed to open the buffer file '{}'.", file_path));
      return nullopt;
    }

    // a buffer with no bytes has nothing to map, and nothing will read it
    if (buffer.byteLength == 0) {
      table.files[buffer_index] = std::move(file);
      continue;
    }

    // the file may carry more than the buffer (the uri names a range of it), but never less
    if (file.size < uri->fileByteOffset || file.size - uri->fileByteOffset < buffer.byteLength) {
      session.push_error(
        fmt::format(
          "Buffer {} of '{}' is {} bytes, but '{}' only holds {} from offset {}. Primitives reading it are skipped.",
          buffer_index,
          gltf_path,
          buffer.byteLength,
          file_path,
          file.size > uri->fileByteOffset ? file.size - uri->fileByteOffset : 0_sz,
          uri->fileByteOffset
        )
      );
      table.files[buffer_index] = std::move(file);
      continue;
    }

    const auto* mapped = static_cast<const std::byte*>(file.map());
    if (!mapped) {
      session.push_error(fmt::format("Failed to map the buffer file '{}'.", file_path));
      return nullopt;
    }

    table.bytes[buffer_index] = fastgltf::span<const std::byte>(mapped + uri->fileByteOffset, buffer.byteLength);
    table.files[buffer_index] = std::move(file);
  }

  return table;
}

auto gltf_buffer_bytes(const GltfBufferFiles& files, const fastgltf::Asset& asset, usize buffer_index)
  -> fastgltf::span<const std::byte> {
  if (buffer_index >= asset.buffers.size()) {
    return {};
  }

  return std::visit(
    ox::match{
      [](const auto&) { return fastgltf::span<const std::byte>{}; },
      [&](const fastgltf::sources::URI&) {
        return buffer_index < files.bytes.size() ? files.bytes[buffer_index] : fastgltf::span<const std::byte>{};
      },
      [](const fastgltf::sources::Array& array) {
        return fastgltf::span(reinterpret_cast<const std::byte*>(array.bytes.data()), array.bytes.size_bytes());
      },
      [](const fastgltf::sources::Vector& vector) {
        return fastgltf::span(reinterpret_cast<const std::byte*>(vector.bytes.data()), vector.bytes.size());
      },
      [](const fastgltf::sources::ByteView& view) { return view.bytes; },
    },
    asset.buffers[buffer_index].data
  );
}

static auto byte_range(fastgltf::span<const std::byte> bytes, usize offset, usize length)
  -> fastgltf::span<const std::byte> {
  if (offset > bytes.size() || length > bytes.size() - offset) {
    return {};
  }

  return bytes.subspan(offset, length);
}

auto gltf_image_bytes(const GltfBufferFiles& files, const fastgltf::Asset& asset, const fastgltf::Image& image)
  -> std::span<const u8> {
  const auto to_u8 = [](fastgltf::span<const std::byte> bytes) {
    return std::span<const u8>(reinterpret_cast<const u8*>(bytes.data()), bytes.size());
  };

  return std::visit(
    ox::match{
      [](const auto&) { return std::span<const u8>{}; },
      [&](const fastgltf::sources::BufferView& source) {
        if (source.bufferViewIndex >= asset.bufferViews.size()) {
          return std::span<const u8>{};
        }

        const auto& view = asset.bufferViews[source.bufferViewIndex];

        return to_u8(byte_range(gltf_buffer_bytes(files, asset, view.bufferIndex), view.byteOffset, view.byteLength));
      },
      [&](const fastgltf::sources::Array& array) {
        return to_u8(fastgltf::span(reinterpret_cast<const std::byte*>(array.bytes.data()), array.bytes.size_bytes()));
      },
      [&](const fastgltf::sources::Vector& vector) {
        return to_u8(fastgltf::span(reinterpret_cast<const std::byte*>(vector.bytes.data()), vector.bytes.size()));
      },
      [&](const fastgltf::sources::ByteView& view) { return to_u8(view.bytes); },
    },
    image.data
  );
}

static auto decode_meshopt_view(
  const GltfBufferFiles& files, const fastgltf::Asset& asset, const fastgltf::CompressedBufferView& compressed
) -> option<std::vector<std::byte>> {
  ZoneScoped;

  const auto source = byte_range(
    gltf_buffer_bytes(files, asset, compressed.bufferIndex),
    compressed.byteOffset,
    compressed.byteLength
  );
  if (source.empty()) {
    return nullopt;
  }

  auto decoded = std::vector<std::byte>(compressed.count * compressed.byteStride);
  const auto* source_bytes = reinterpret_cast<const unsigned char*>(source.data());
  auto status = -1;
  switch (compressed.mode) {
    case fastgltf::MeshoptCompressionMode::Attributes: {
      status = meshopt_decodeVertexBuffer(
        decoded.data(),
        compressed.count,
        compressed.byteStride,
        source_bytes,
        source.size()
      );
      break;
    }
    case fastgltf::MeshoptCompressionMode::Triangles: {
      status = meshopt_decodeIndexBuffer(
        decoded.data(),
        compressed.count,
        compressed.byteStride,
        source_bytes,
        source.size()
      );
      break;
    }
    case fastgltf::MeshoptCompressionMode::Indices: {
      status = meshopt_decodeIndexSequence(
        decoded.data(),
        compressed.count,
        compressed.byteStride,
        source_bytes,
        source.size()
      );
      break;
    }
  }

  if (status != 0) {
    return nullopt;
  }

  switch (compressed.filter) {
    case fastgltf::MeshoptCompressionFilter::None      : break;
    case fastgltf::MeshoptCompressionFilter::Octahedral: {
      meshopt_decodeFilterOct(decoded.data(), compressed.count, compressed.byteStride);
      break;
    }
    case fastgltf::MeshoptCompressionFilter::Quaternion: {
      meshopt_decodeFilterQuat(decoded.data(), compressed.count, compressed.byteStride);
      break;
    }
    case fastgltf::MeshoptCompressionFilter::Exponential: {
      meshopt_decodeFilterExp(decoded.data(), compressed.count, compressed.byteStride);
      break;
    }
  }

  return decoded;
}

auto GltfBufferReader::operator()(
  this const GltfBufferReader& self, const fastgltf::Asset& asset, usize buffer_view_index
) -> fastgltf::span<const std::byte> {
  if (buffer_view_index >= asset.bufferViews.size()) {
    return {};
  }

  static const auto no_files = GltfBufferFiles{};
  const auto& files = self.files ? *self.files : no_files;
  const auto& view = asset.bufferViews[buffer_view_index];
  if (!view.meshoptCompression) {
    return byte_range(gltf_buffer_bytes(files, asset, view.bufferIndex), view.byteOffset, view.byteLength);
  }

  if (const auto it = self.decoded.find(buffer_view_index); it != self.decoded.end()) {
    return fastgltf::span<const std::byte>(it->second.data(), it->second.size());
  }

  auto decoded = decode_meshopt_view(files, asset, *view.meshoptCompression);
  if (!decoded.has_value()) {
    return {};
  }

  // the map may move its values when it grows, but a moved vector keeps its heap block, so spans handed out stay valid
  const auto [it, inserted] = self.decoded.emplace(buffer_view_index, std::move(decoded.value()));

  return fastgltf::span<const std::byte>(it->second.data(), it->second.size());
}

auto GltfBufferReader::can_read(
  this const GltfBufferReader& self, const fastgltf::Asset& asset, const fastgltf::Accessor& accessor
) -> bool {
  ZoneScoped;

  const auto element_size = fastgltf::getElementByteSize(accessor.type, accessor.componentType);
  if (accessor.bufferViewIndex.has_value() && accessor.count > 0) {
    const auto view_index = accessor.bufferViewIndex.value();
    const auto bytes = self(asset, view_index);
    if (bytes.empty()) {
      return false;
    }

    const auto& view = asset.bufferViews[view_index];
    const auto stride = view.byteStride.has_value() ? view.byteStride.value() : element_size;
    const auto needed = accessor.byteOffset + (accessor.count - 1) * stride + element_size;
    if (bytes.size() < needed) {
      return false;
    }
  }

  if (accessor.sparse.has_value() && accessor.sparse->count > 0) {
    const auto& sparse = accessor.sparse.value();
    const auto index_size = fastgltf::getComponentByteSize(sparse.indexComponentType);
    if (self(asset, sparse.indicesBufferView).size() < sparse.indicesByteOffset + sparse.count * index_size) {
      return false;
    }

    if (self(asset, sparse.valuesBufferView).size() < sparse.valuesByteOffset + sparse.count * element_size) {
      return false;
    }
  }

  return true;
}
} // namespace ox::rc
