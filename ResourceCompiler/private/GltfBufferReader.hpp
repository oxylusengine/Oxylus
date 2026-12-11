#pragma once

#include <ankerl/unordered_dense.h>
#include <fastgltf/types.hpp>
#include <filesystem>
#include <vector>

#include "Core/Option.hpp"
#include "Core/Types.hpp"
#include "OS/File.hpp"
#include "ResourceCompiler.hpp"

namespace ox::rc {
// the external files of one glTF's buffers, each mapped read-only once for the whole compile. fastgltf isn't asked to
// load them, a model's `.bin` can be tens of GB and every job only touches the views it needs. Built once before any
// job runs and never changed afterwards, so any number of threads read it at once. It has to outlive every job that
// reads through it
struct GltfBufferFiles {
  // one slot per glTF buffer, closed for a buffer that isn't a file
  std::vector<File> files = {};
  // what each buffer holds, empty for a buffer that isn't a file. The mapping starts at the buffer's file offset and is
  // exactly `byteLength` long, a file shorter than that never gets here
  std::vector<fastgltf::span<const std::byte>> bytes = {};

  // maps every `sources::URI` buffer. A file that is missing or can't be mapped is an error and nullopt, one shorter
  // than the buffer's `byteLength` is an error through the session too but leaves that buffer empty, so the primitives
  // reading it are skipped and the rest of the model still cooks
  static auto build(Session& session, const fastgltf::Asset& asset, const std::filesystem::path& gltf_path)
    -> option<GltfBufferFiles>;
};

// the bytes of a buffer, wherever it lives: a mapped file, or what fastgltf decoded out of a GLB or a data uri. Empty
// for a buffer with no bytes (a fallback, a file that was too short)
auto gltf_buffer_bytes(const GltfBufferFiles& files, const fastgltf::Asset& asset, usize buffer_index)
  -> fastgltf::span<const std::byte>;

// the encoded bytes of an image that lives in a buffer view or in memory. An image that is a file (`sources::URI`) is a
// sibling asset the importer cooks on its own, it is never read here, and so gives an empty span like any image with no
// bytes
auto gltf_image_bytes(const GltfBufferFiles& files, const fastgltf::Asset& asset, const fastgltf::Image& image)
  -> std::span<const u8>;

// hands fastgltf's accessor tools the bytes of a buffer view. a view under EXT_meshopt_compression lives in a
// fallback buffer that holds nothing, so fastgltf's default adapter reads through a null span there. this one
// decodes such a view from its compressed source on first use and keeps it for the reader's lifetime.
// one reader per job, it isn't thread safe
struct GltfBufferReader {
  // where URI buffers are read from, shared by every reader and never written through. Null reads only what fastgltf
  // decoded itself
  const GltfBufferFiles* files = nullptr;
  // fastgltf hands its adapter around by const reference, decoding still has to fill this
  mutable ankerl::unordered_dense::map<usize, std::vector<std::byte>> decoded = {};

  // empty when the view's bytes aren't loaded, are out of range or fail to decode
  auto operator()(this const GltfBufferReader& self, const fastgltf::Asset& asset, usize buffer_view_index)
    -> fastgltf::span<const std::byte>;

  // false when a view the accessor reads has fewer bytes than it needs, iterating it would read out of bounds
  auto can_read(this const GltfBufferReader& self, const fastgltf::Asset& asset, const fastgltf::Accessor& accessor)
    -> bool;
};
} // namespace ox::rc
