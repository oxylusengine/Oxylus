#pragma once

#include <glm/vec2.hpp>
#include <span>

#include "ResourceCompiler.hpp"

namespace basisu {
class image;
}

namespace ox::rc {
// `bytes` must outlive the call only; the returned mips own their pixels. An unset `usage` is inferred from the
// source, see `TextureCompileRequest::usage`.
auto compile_texture(Session& session, std::span<const u8> bytes, std::string_view name, option<TextureUsage> usage)
  -> option<TextureData>;
auto compile_texture(Session& session, const TextureCompileRequest& request) -> option<TextureData>;

// the two halves of `compile_texture`, for whoever changes the texels in between. Decoding takes the biggest mip of
// anything `compile_texture` reads but a .cube, block compressed or not
auto decode_texture(Session& session, std::span<const u8> bytes, std::string_view name) -> option<basisu::image>;
auto encode_texture(Session& session, basisu::image image, TextureUsage usage, std::string_view name)
  -> option<TextureData>;
// the size of an image out of its header alone, nullopt for one that `decode_texture` wouldn't take
auto texture_extent(std::span<const u8> bytes) -> option<glm::uvec2>;
} // namespace ox::rc
