#pragma once

#include <filesystem>
#include <string_view>

namespace ox::rc {
// the file a glTF's buffer uri names: relative to the directory the glTF sits in, with reserved characters
// percent-encoded. The source hash and the cook both resolve buffers through this one function, so what is hashed is
// what is read
auto gltf_uri_path(const std::filesystem::path& gltf_directory, std::string_view uri) -> std::filesystem::path;
} // namespace ox::rc
