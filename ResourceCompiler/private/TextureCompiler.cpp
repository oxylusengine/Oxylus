#include "TextureCompiler.hpp"

#include <algorithm>
#include <array>
#include <basisu/encoder/basisu_bc15_spmd.h>
#include <basisu/encoder/basisu_bc7e_scalar.h>
#include <basisu/encoder/basisu_enc.h>
#include <basisu/encoder/jpgd.h>
#include <basisu/encoder/pvpngreader.h>
#include <basisu/transcoder/basisu_transcoder.h>
#include <charconv>
#include <cmath>
#include <cstring>
#include <fmt/format.h>
#include <fmt/std.h>
#include <glm/gtc/packing.hpp>
#include <mutex>
#include <vulkan/vulkan_core.h>

#include "Memory/Stack.hpp"
#include "OS/File.hpp"
#include "Parallel.hpp"
#include "Session.hpp"

namespace ox::rc {
// VkComponentSwizzle per channel. a one-channel pack reads back the way the grayscale image it came from would, and
// a BC5 normal map gets a blue of one: the shader rebuilds z anyway, but previews look like a normal map again and
// anything sampling it without the rebuild still gets a normal facing outward
constexpr static auto GRAYSCALE_COMPONENTS = std::array<u8, 4>{3, 3, 3, 2};
constexpr static auto NORMAL_COMPONENTS = std::array<u8, 4>{3, 4, 2, 2};

static auto usage_components(TextureUsage usage) -> std::array<u8, 4> {
  switch (usage) {
    case TextureUsage::Mask  : return GRAYSCALE_COMPONENTS;
    case TextureUsage::Normal: return NORMAL_COMPONENTS;
    default                  : return {};
  }
}

// enough blocks per job that a small mip isn't split into jobs smaller than their dispatch
constexpr static auto BLOCKS_PER_JOB = 2048_u32;

constexpr static auto PNG_SIGNATURE = std::array<u8, 8>{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
constexpr static auto JPEG_SIGNATURE = std::array<u8, 3>{0xFF, 0xD8, 0xFF};
constexpr static auto DDS_SIGNATURE = std::array<u8, 4>{'D', 'D', 'S', ' '};
constexpr static auto KTX2_SIGNATURE = std::array<u8, 12>{
  0xAB, 'K', 'T', 'X', ' ', '2', '0', 0xBB, 0x0D, 0x0A, 0x1A, 0x0A
};

// bc7e builds its tables behind a plain static flag, so the first initialisation has to run alone
static std::once_flag codec_init_flag = {};

static auto init_codecs() -> void {
  std::call_once(codec_init_flag, [] {
    basisu::basisu_encoder_init();
    bc7e_scalar::bc7e_compress_block_init();
  });
}

template <usize N>
static auto starts_with(std::span<const u8> bytes, const std::array<u8, N>& signature) -> bool {
  return bytes.size() >= N && std::memcmp(bytes.data(), signature.data(), N) == 0;
}

static auto mip_extent(u32 base, u32 level) -> u32 { return ox::max(base >> level, 1_u32); }

static auto mip_count(u32 width, u32 height) -> u32 {
  auto count = 1_u32;
  for (auto extent = ox::max(width, height); extent > 1; extent >>= 1) {
    count += 1;
  }

  return count;
}

static auto to_srgb_block_format(VkFormat format) -> VkFormat {
  switch (format) {
    case VK_FORMAT_BC1_RGBA_UNORM_BLOCK: return VK_FORMAT_BC1_RGBA_SRGB_BLOCK;
    case VK_FORMAT_BC2_UNORM_BLOCK     : return VK_FORMAT_BC2_SRGB_BLOCK;
    case VK_FORMAT_BC3_UNORM_BLOCK     : return VK_FORMAT_BC3_SRGB_BLOCK;
    case VK_FORMAT_BC7_UNORM_BLOCK     : return VK_FORMAT_BC7_SRGB_BLOCK;
    default                            : return format;
  }
}

static auto block_bytes(TextureUsage usage) -> u32 { return usage == TextureUsage::Mask ? 8 : 16; }

static auto block_format(TextureUsage usage) -> VkFormat {
  switch (usage) {
    case TextureUsage::Color : return VK_FORMAT_BC7_SRGB_BLOCK;
    case TextureUsage::Linear: return VK_FORMAT_BC7_UNORM_BLOCK;
    case TextureUsage::Normal: return VK_FORMAT_BC5_UNORM_BLOCK;
    case TextureUsage::Mask  : return VK_FORMAT_BC4_UNORM_BLOCK;
    case TextureUsage::Lut   : return VK_FORMAT_R8G8B8A8_UNORM;
  }

  return VK_FORMAT_BC7_SRGB_BLOCK;
}

// the usual names for a normal map, since nothing in a plain image says it is one
static auto looks_like_normal_map(std::string_view name) -> bool {
  memory::ScopedStack stack;

  auto stem = std::string_view(stack.to_lower(name));
  if (const auto dot = stem.find_last_of('.'); dot != std::string_view::npos) {
    stem = stem.substr(0, dot);
  }

  return stem.contains("normal") || stem.ends_with("_n") || stem.ends_with("_nrm") || stem.ends_with("_nor");
}

// several single-channel maps packed into one image, named after the channels: ambient occlusion, roughness, metallic
static auto looks_like_packed_map(std::string_view name) -> bool {
  memory::ScopedStack stack;

  auto stem = std::string_view(stack.to_lower(name));
  if (const auto dot = stem.find_last_of('.'); dot != std::string_view::npos) {
    stem = stem.substr(0, dot);
  }

  constexpr auto SUFFIXES = std::array<std::string_view, 5>{"_arm", "_orm", "_rma", "_mra", "metallicroughness"};
  return std::ranges::any_of(SUFFIXES, [stem](const std::string_view suffix) { return stem.ends_with(suffix); });
}

// a grayscale PNG says so in its header; anything else counts when every texel is gray and opaque
static auto is_grayscale(std::span<const u8> bytes, const basisu::image& image) -> bool {
  if (auto info = pv_png::png_info{}; pv_png::get_png_info(bytes.data(), bytes.size(), info)) {
    return info.m_num_chans == 1;
  }

  return std::ranges::all_of(image.get_pixels(), [](const basisu::color_rgba& texel) {
    return texel.r == texel.g && texel.g == texel.b && texel.a == 255;
  });
}

constexpr static auto MIN_LUT_SIZE = 2_u32;
constexpr static auto MAX_LUT_SIZE = 64_u32;

static auto is_lut_strip(u32 width, u32 height) -> bool {
  return height >= MIN_LUT_SIZE && height <= MAX_LUT_SIZE && width == height * height;
}

static auto looks_like_lut(std::string_view name) -> bool {
  memory::ScopedStack stack;

  return std::string_view(stack.to_lower(name)).contains("lut");
}

static auto infer_usage(std::span<const u8> bytes, const basisu::image& image, std::string_view name) -> TextureUsage {
  if (looks_like_lut(name) && is_lut_strip(image.get_width(), image.get_height())) {
    return TextureUsage::Lut;
  }

  if (looks_like_normal_map(name)) {
    return TextureUsage::Normal;
  }

  if (is_grayscale(bytes, image)) {
    return TextureUsage::Mask;
  }

  if (looks_like_packed_map(name)) {
    return TextureUsage::Linear;
  }

  return TextureUsage::Color;
}

static auto decode_image(Session& session, std::span<const u8> bytes, std::string_view name) -> option<basisu::image> {
  ZoneScoped;

  auto image = basisu::image{};
  auto decoded = false;
  if (starts_with(bytes, PNG_SIGNATURE)) {
    decoded = basisu::load_png(bytes.data(), bytes.size(), image);
  } else if (starts_with(bytes, JPEG_SIGNATURE)) {
    decoded = basisu::load_jpg(bytes.data(), bytes.size(), image);
  } else {
    session.push_error(fmt::format("'{}' is not a PNG, JPEG, DDS or KTX2 image.", name));
    return nullopt;
  }

  if (!decoded) {
    session.push_error(fmt::format("Couldn't decode image '{}'.", name));
    return nullopt;
  }

  return image;
}

// resampling drifts normals off unit length, which the shader's z rebuild assumes
static auto renormalize(basisu::image& image) -> void {
  const auto to_unit = [](u8 value) {
    return static_cast<f32>(value) / 127.5f - 1.0f;
  };
  const auto to_byte = [](f32 value) {
    return static_cast<u8>(std::clamp((value + 1.0f) * 127.5f + 0.5f, 0.0f, 255.0f));
  };

  for (auto& texel : image.get_pixels()) {
    const auto x = to_unit(texel.r);
    const auto y = to_unit(texel.g);
    const auto z = to_unit(texel.b);
    const auto length = std::sqrt(x * x + y * y + z * z);
    if (length > 0.0f) {
      texel.r = to_byte(x / length);
      texel.g = to_byte(y / length);
      texel.b = to_byte(z / length);
    }
  }
}

static auto build_mips(Session& session, basisu::image base, TextureUsage usage, std::string_view name)
  -> option<std::vector<basisu::image>> {
  ZoneScoped;

  const auto level_count = mip_count(base.get_width(), base.get_height());
  auto mips = std::vector<basisu::image>();
  mips.reserve(level_count);
  mips.push_back(std::move(base));

  for (auto level = 1_u32; level < level_count; level++) {
    const auto& previous = mips.back();
    auto next = basisu::image(mip_extent(previous.get_width(), 1), mip_extent(previous.get_height(), 1));
    // filtering sRGB values directly darkens the result, so colour goes through linear and back
    if (!basisu::image_resample(previous, next, usage == TextureUsage::Color, "kaiser")) {
      session.push_error(fmt::format("Couldn't build mip {} of '{}'.", level, name));
      return nullopt;
    }

    if (usage == TextureUsage::Normal) {
      renormalize(next);
    }

    mips.push_back(std::move(next));
  }

  return mips;
}

// the 16 texels of one block, repeating the last row and column where the image doesn't fill it
static auto gather_block(const basisu::image& image, u32 block_x, u32 block_y, std::span<basisu::color_rgba> out)
  -> void {
  const auto max_x = image.get_width() - 1;
  const auto max_y = image.get_height() - 1;
  for (auto y = 0_u32; y < 4; y++) {
    for (auto x = 0_u32; x < 4; x++) {
      out[y * 4 + x] = image(ox::min(block_x * 4 + x, max_x), ox::min(block_y * 4 + y, max_y));
    }
  }
}

static auto encode_level(Session& session, const basisu::image& image, TextureUsage usage) -> std::vector<u8> {
  ZoneScoped;

  const auto blocks_x = (image.get_width() + 3) / 4;
  const auto blocks_y = (image.get_height() + 3) / 4;
  const auto row_bytes = static_cast<usize>(blocks_x) * block_bytes(usage);
  auto blocks = std::vector<u8>(row_bytes * blocks_y);

  auto bc7_params = bc7e_scalar::bc7e_compress_block_params{};
  bc7e_scalar::bc7e_compress_block_params_init_slow(&bc7_params, usage == TextureUsage::Color);

  const auto rows_per_job = ox::max(BLOCKS_PER_JOB / blocks_x, 1_u32);
  auto scope = ParallelScope(session->job_manager);
  for (auto first_row = 0_u32; first_row < blocks_y; first_row += rows_per_job) {
    scope.dispatch([&, first_row] {
      ZoneScopedN("Encode block rows");
      memory::ScopedStack stack;

      auto texels = stack.alloc<basisu::color_rgba>(static_cast<usize>(blocks_x) * 16);
      const auto last_row = ox::min(first_row + rows_per_job, blocks_y);
      for (auto row = first_row; row < last_row; row++) {
        for (auto block = 0_u32; block < blocks_x; block++) {
          gather_block(image, block, row, texels.subspan(static_cast<usize>(block) * 16, 16));
        }

        auto* out = blocks.data() + row * row_bytes;
        switch (usage) {
          case TextureUsage::Color :
          case TextureUsage::Linear: {
            // color_rgba is laid out r, g, b, a, which is the packed RGBA bc7e reads
            bc7e_scalar::bc7e_compress_blocks(
              blocks_x,
              reinterpret_cast<u64*>(out),
              reinterpret_cast<const u32*>(texels.data()),
              &bc7_params
            );
          } break;
          case TextureUsage::Normal: basisu::bc_spmd::encode_bc5(out, texels.data(), blocks_x, true, true); break;
          case TextureUsage::Mask  : basisu::bc_spmd::encode_bc4(out, texels.data(), blocks_x, true, true); break;
          case TextureUsage::Lut   : break;
        }
      }
    });
  }

  return blocks;
}

static auto encode_image(Session& session, basisu::image image, TextureUsage usage, std::string_view name)
  -> option<TextureData> {
  ZoneScoped;

  auto result = TextureData{
    .name = std::string(name),
    .vk_format = static_cast<u32>(block_format(usage)),
    .width = image.get_width(),
    .height = image.get_height(),
    .components = usage_components(usage),
  };

  auto mips = build_mips(session, std::move(image), usage, name);
  if (!mips.has_value()) {
    return nullopt;
  }

  result.mips.reserve(mips->size());
  for (const auto& mip : *mips) {
    result.mips.push_back(
      TextureMipData{.width = mip.get_width(), .height = mip.get_height(), .pixels = encode_level(session, mip, usage)}
    );
  }

  return result;
}

// one mip of a DDS or KTX2 as RGBA, whatever blocks it is stored in
static auto decode_level(Session& session, auto& transcoder, u32 level, const glm::uvec2& extent, std::string_view name)
  -> option<basisu::image> {
  ZoneScoped;

  auto image = basisu::image(extent.x, extent.y);
  if (!transcoder.transcode_image_level(
        level,
        0,
        0,
        image.get_ptr(),
        extent.x * extent.y,
        basist::transcoder_texture_format::cTFRGBA32
      )) {
    session.push_error(fmt::format("Couldn't decode mip {} of '{}'.", level, name));
    return nullopt;
  }

  return image;
}

static auto lut_from_image(Session& session, std::span<const u8> bytes, basisu::image image, std::string_view name)
  -> option<TextureData> {
  if (!is_lut_strip(image.get_width(), image.get_height())) {
    session.push_error(
      fmt::format(
        "LUT '{}' is {}x{}, a strip needs a width of height * height with a height from {} to {}.",
        name,
        image.get_width(),
        image.get_height(),
        MIN_LUT_SIZE,
        MAX_LUT_SIZE
      )
    );
    return nullopt;
  }

  if (starts_with(bytes, JPEG_SIGNATURE)) {
    session.push_message(fmt::format("LUT '{}' is a JPEG, its lossy compression will show in the grade.", name));
  }

  const auto texels = image.get_pixels();
  auto pixels = std::vector<u8>(texels.size() * 4);
  std::memcpy(pixels.data(), texels.data(), pixels.size());

  auto result = TextureData{
    .name = std::string(name),
    .vk_format = static_cast<u32>(VK_FORMAT_R8G8B8A8_UNORM),
    .width = image.get_width(),
    .height = image.get_height(),
  };
  result.mips.push_back(
    TextureMipData{.width = image.get_width(), .height = image.get_height(), .pixels = std::move(pixels)}
  );

  return result;
}

static auto compile_image(
  Session& session, std::span<const u8> bytes, std::string_view name, option<TextureUsage> usage
) -> option<TextureData> {
  ZoneScoped;

  auto image = decode_image(session, bytes, name);
  if (!image.has_value()) {
    return nullopt;
  }

  const auto resolved = usage.value_or(infer_usage(bytes, *image, name));
  if (resolved == TextureUsage::Lut) {
    return lut_from_image(session, bytes, std::move(*image), name);
  }

  return encode_image(session, std::move(*image), resolved, name);
}

// a DDS already in a block format ships as is, mips included; an uncompressed one is encoded like any image
static auto compile_dds(Session& session, std::span<const u8> bytes, std::string_view name, option<TextureUsage> usage)
  -> option<TextureData> {
  ZoneScoped;

  auto dds = basist::dds_transcoder{};
  if (!dds.init(bytes.data(), static_cast<u32>(bytes.size())) || !dds.start_transcoding()) {
    session.push_error(fmt::format("'{}' is not a DDS file basisu can read (BC1-5, BC7 or uncompressed).", name));
    return nullopt;
  }

  if (dds.get_layers() > 1 || dds.get_faces() > 1) {
    session.push_message(fmt::format("'{}' is an array or cubemap, only its first image is used.", name));
  }

  using Kind = basist::dds_transcoder::source_kind;
  const auto kind = dds.get_source_kind();
  if (kind == Kind::cUncompressed) {
    auto image = decode_level(session, dds, 0, {dds.get_width(), dds.get_height()}, name);
    if (!image.has_value()) {
      return nullopt;
    }

    // an explicit lut usage was refused before reaching here, a lut-like name alone doesn't make a DDS one
    const auto inferred = infer_usage(bytes, *image, name);
    const auto resolved = usage.value_or(inferred == TextureUsage::Lut ? TextureUsage::Color : inferred);
    return encode_image(session, std::move(*image), resolved, name);
  }

  auto format = VK_FORMAT_UNDEFINED;
  auto components = std::array<u8, 4>{};
  switch (kind) {
    case Kind::cBC1: format = VK_FORMAT_BC1_RGBA_UNORM_BLOCK; break;
    case Kind::cBC2: format = VK_FORMAT_BC2_UNORM_BLOCK; break;
    case Kind::cBC3: format = VK_FORMAT_BC3_UNORM_BLOCK; break;
    case Kind::cBC4: {
      format = VK_FORMAT_BC4_UNORM_BLOCK;
      components = GRAYSCALE_COMPONENTS;
    } break;
    case Kind::cBC5: {
      format = VK_FORMAT_BC5_UNORM_BLOCK;
      components = NORMAL_COMPONENTS;
    } break;
    case Kind::cBC7: format = VK_FORMAT_BC7_UNORM_BLOCK; break;
    default        : {
      session.push_error(fmt::format("'{}' holds a DDS format basisu can't read.", name));
      return nullopt;
    }
  }

  // the file's own colour space unless a material slot says otherwise; formats without an sRGB variant ignore it
  const auto is_srgb = usage.has_value() ? *usage == TextureUsage::Color : dds.is_srgb();
  auto result = TextureData{
    .name = std::string(name),
    .vk_format = static_cast<u32>(is_srgb ? to_srgb_block_format(format) : format),
    .width = dds.get_width(),
    .height = dds.get_height(),
    .components = components,
  };

  result.mips.reserve(dds.get_levels());
  for (auto level = 0_u32; level < dds.get_levels(); level++) {
    auto slice = basist::dds_transcoder::slice_desc{};
    if (!dds.get_slice_desc(slice, level, 0, 0)) {
      session.push_error(fmt::format("DDS '{}' is missing mip {}.", name, level));
      return nullopt;
    }

    const auto* data = dds.get_data() + slice.m_ofs;
    result.mips.push_back(
      TextureMipData{
        .width = slice.m_width,
        .height = slice.m_height,
        .pixels = std::vector<u8>(data, data + slice.m_size),
      }
    );
  }

  return result;
}

// Basis Universal payloads only: one with its own mips transcodes each level straight to the target block format,
// one without is decoded and encoded like any image so it gets a mip chain
static auto compile_ktx2(Session& session, std::span<const u8> bytes, std::string_view name, option<TextureUsage> usage)
  -> option<TextureData> {
  ZoneScoped;

  auto ktx2 = basist::ktx2_transcoder{};
  if (!ktx2.init(bytes.data(), static_cast<u32>(bytes.size())) || !ktx2.start_transcoding()) {
    session.push_error(
      fmt::format(
        "'{}' isn't a Basis Universal KTX2. KTX2 files holding a plain Vulkan format aren't supported, "
        "convert it to DDS or PNG.",
        name
      )
    );
    return nullopt;
  }

  if (ktx2.is_hdr()) {
    session.push_error(fmt::format("'{}' is an HDR KTX2, which isn't supported yet.", name));
    return nullopt;
  }

  if (ktx2.get_layers() > 1 || ktx2.get_faces() > 1) {
    session.push_message(fmt::format("'{}' is an array or cubemap, only its first image is used.", name));
  }

  const auto inferred = looks_like_normal_map(name) ? TextureUsage::Normal
                        : ktx2.is_srgb()            ? TextureUsage::Color
                                                    : TextureUsage::Linear;
  const auto resolved = usage.value_or(inferred);

  if (ktx2.get_levels() == 1) {
    auto image = decode_level(session, ktx2, 0, {ktx2.get_width(), ktx2.get_height()}, name);
    if (!image.has_value()) {
      return nullopt;
    }

    return encode_image(session, std::move(*image), resolved, name);
  }

  auto result = TextureData{
    .name = std::string(name),
    .vk_format = static_cast<u32>(block_format(resolved)),
    .width = ktx2.get_width(),
    .height = ktx2.get_height(),
    .components = usage_components(resolved),
  };

  result.mips.reserve(ktx2.get_levels());
  for (auto level = 0_u32; level < ktx2.get_levels(); level++) {
    auto info = basist::ktx2_image_level_info{};
    if (!ktx2.get_image_level_info(info, level, 0, 0)) {
      session.push_error(fmt::format("KTX2 '{}' is missing mip {}.", name, level));
      return nullopt;
    }

    auto mip = TextureMipData{.width = info.m_orig_width, .height = info.m_orig_height};
    if (resolved == TextureUsage::Color || resolved == TextureUsage::Linear) {
      const auto block_count = info.m_num_blocks_x * info.m_num_blocks_y;
      mip.pixels.resize(static_cast<usize>(block_count) * block_bytes(resolved));
      if (!ktx2.transcode_image_level(
            level,
            0,
            0,
            mip.pixels.data(),
            block_count,
            basist::transcoder_texture_format::cTFBC7_RGBA
          )) {
        session.push_error(fmt::format("Couldn't transcode mip {} of KTX2 '{}'.", level, name));
        return nullopt;
      }
    } else {
      // basisu's BC4/BC5 targets read alpha for the second channel whatever they are asked, so a normal map (x and y
      // in red and green) goes through RGBA and our own encoder
      const auto image = decode_level(session, ktx2, level, {info.m_orig_width, info.m_orig_height}, name);
      if (!image.has_value()) {
        return nullopt;
      }

      mip.pixels = encode_level(session, *image, resolved);
    }

    result.mips.push_back(std::move(mip));
  }

  return result;
}

static auto is_space(c8 c) -> bool { return c == ' ' || c == '\t' || c == '\r'; }

static auto split_tokens(std::string_view line, std::span<std::string_view> out) -> usize {
  auto count = 0_sz;
  auto pos = 0_sz;
  while (pos < line.size()) {
    while (pos < line.size() && is_space(line[pos])) {
      pos++;
    }

    if (pos == line.size()) {
      break;
    }

    const auto start = pos;
    while (pos < line.size() && !is_space(line[pos])) {
      pos++;
    }

    if (count < out.size()) {
      out[count] = line.substr(start, pos - start);
    }

    count++;
  }

  return count;
}

static auto parse_float3(std::span<const std::string_view> tokens) -> option<std::array<f32, 3>> {
  auto values = std::array<f32, 3>{};
  for (auto i = 0_sz; i < 3; i++) {
    const auto* end = tokens[i].data() + tokens[i].size();
    const auto result = std::from_chars(tokens[i].data(), end, values[i]);
    if (result.ec != std::errc{} || result.ptr != end) {
      return nullopt;
    }
  }

  return values;
}

static auto compile_cube(Session& session, std::span<const u8> bytes, std::string_view name) -> option<TextureData> {
  ZoneScoped;

  const auto text = std::string_view(reinterpret_cast<const c8*>(bytes.data()), bytes.size());
  auto size = 0_u32;
  auto is_size_set = false;
  auto halves = std::vector<u16>();
  auto filled = 0_sz;
  auto line_number = 0_u32;

  const auto fail = [&](std::string_view reason) -> option<TextureData> {
    session.push_error(fmt::format("LUT '{}' line {}: {}", name, line_number, reason));
    return nullopt;
  };

  auto rest = text;
  while (!rest.empty()) {
    const auto newline = rest.find('\n');
    auto line = rest.substr(0, newline);
    rest = newline == std::string_view::npos ? std::string_view{} : rest.substr(newline + 1);
    line_number++;

    if (const auto comment = line.find('#'); comment != std::string_view::npos) {
      line = line.substr(0, comment);
    }

    auto tokens = std::array<std::string_view, 4>{};
    const auto token_count = split_tokens(line, tokens);
    if (token_count == 0) {
      continue;
    }

    const auto keyword = tokens[0];
    if (keyword == "TITLE") {
      continue;
    }

    if (keyword == "LUT_1D_SIZE") {
      return fail("1D LUTs are not supported");
    }

    if (keyword == "LUT_3D_SIZE") {
      auto parsed = 0_u32;
      const auto is_valid_count = token_count == 2;
      const auto* end = tokens[1].data() + tokens[1].size();
      if (
        !is_valid_count || std::from_chars(tokens[1].data(), end, parsed).ptr != end || parsed < MIN_LUT_SIZE ||
        parsed > MAX_LUT_SIZE
      ) {
        return fail(fmt::format("LUT_3D_SIZE must be a single number from {} to {}", MIN_LUT_SIZE, MAX_LUT_SIZE));
      }

      if (is_size_set) {
        return fail("LUT_3D_SIZE appears twice");
      }

      size = parsed;
      is_size_set = true;
      halves.resize(static_cast<usize>(size) * size * size * 4);
      continue;
    }

    if (keyword == "LUT_3D_INPUT_RANGE") {
      auto range = std::array<f32, 2>{};
      auto is_valid_range = token_count == 3;
      for (auto i = 0_sz; is_valid_range && i < 2; i++) {
        const auto* end = tokens[i + 1].data() + tokens[i + 1].size();
        const auto parsed = std::from_chars(tokens[i + 1].data(), end, range[i]);
        is_valid_range = parsed.ec == std::errc{} && parsed.ptr == end;
      }

      if (!is_valid_range || range[0] != 0.0f || range[1] != 1.0f) {
        return fail("only an input range of 0 to 1 is supported");
      }

      continue;
    }

    if (keyword == "DOMAIN_MIN" || keyword == "DOMAIN_MAX") {
      const auto bound = keyword == "DOMAIN_MIN" ? 0.0f : 1.0f;
      auto values = option<std::array<f32, 3>>(nullopt);
      if (token_count == 4) {
        values = parse_float3(std::span<const std::string_view>(tokens).subspan(1));
      }

      if (!values.has_value()) {
        return fail(fmt::format("{} needs three numbers", keyword));
      }

      if ((*values)[0] != bound || (*values)[1] != bound || (*values)[2] != bound) {
        return fail(
          fmt::format("only a domain of 0 to 1 is supported, {} must be {} {} {}", keyword, bound, bound, bound)
        );
      }

      continue;
    }

    auto rgb = option<std::array<f32, 3>>(nullopt);
    if (token_count == 3) {
      rgb = parse_float3(tokens);
    }

    if (!rgb.has_value()) {
      return fail("expected three numbers or a known keyword");
    }

    if (!is_size_set) {
      return fail("data comes before LUT_3D_SIZE");
    }

    const auto count = static_cast<usize>(size) * size * size;
    if (filled == count) {
      return fail(fmt::format("more than the {} entries a size of {} holds", count, size));
    }

    const auto red = filled % size;
    const auto green = filled / size % size;
    const auto blue = filled / (static_cast<usize>(size) * size);
    const auto texel = (green * size * size + blue * size + red) * 4;
    halves[texel + 0] = glm::packHalf1x16((*rgb)[0]);
    halves[texel + 1] = glm::packHalf1x16((*rgb)[1]);
    halves[texel + 2] = glm::packHalf1x16((*rgb)[2]);
    halves[texel + 3] = glm::packHalf1x16(1.0f);
    filled++;
  }

  if (!is_size_set) {
    session.push_error(fmt::format("LUT '{}' has no LUT_3D_SIZE.", name));
    return nullopt;
  }

  const auto count = static_cast<usize>(size) * size * size;
  if (filled != count) {
    session.push_error(fmt::format("LUT '{}' has {} entries, a size of {} needs {}.", name, filled, size, count));
    return nullopt;
  }

  auto pixels = std::vector<u8>(halves.size() * sizeof(u16));
  std::memcpy(pixels.data(), halves.data(), pixels.size());

  auto result = TextureData{
    .name = std::string(name),
    .vk_format = static_cast<u32>(VK_FORMAT_R16G16B16A16_SFLOAT),
    .width = size * size,
    .height = size,
  };
  result.mips.push_back(TextureMipData{.width = size * size, .height = size, .pixels = std::move(pixels)});

  return result;
}

static auto is_cube_name(std::string_view name) -> bool {
  memory::ScopedStack stack;

  return std::string_view(stack.to_lower(name)).ends_with(".cube");
}

auto compile_texture(Session& session, std::span<const u8> bytes, std::string_view name, option<TextureUsage> usage)
  -> option<TextureData> {
  ZoneScoped;

  init_codecs();

  if (is_cube_name(name)) {
    return compile_cube(session, bytes, name);
  }

  const auto is_lut = usage.has_value() && *usage == TextureUsage::Lut;
  const auto is_block_source = starts_with(bytes, DDS_SIGNATURE) || starts_with(bytes, KTX2_SIGNATURE);
  if (is_lut && is_block_source) {
    session.push_error(fmt::format("LUT '{}' must be a PNG or JPEG, DDS and KTX2 are not supported.", name));
    return nullopt;
  }

  if (starts_with(bytes, DDS_SIGNATURE)) {
    return compile_dds(session, bytes, name, usage);
  }

  if (starts_with(bytes, KTX2_SIGNATURE)) {
    return compile_ktx2(session, bytes, name, usage);
  }

  return compile_image(session, bytes, name, usage);
}

auto compile_texture(Session& session, const TextureCompileRequest& request) -> option<TextureData> {
  ZoneScoped;

  auto name = request.name.empty() ? request.path.filename().string() : request.name;
  if (!request.source_bytes.empty()) {
    return compile_texture(session, request.source_bytes, name, request.usage);
  }

  if (!std::filesystem::exists(request.path)) {
    session.push_error(fmt::format("Texture '{}' does not exist.", request.path));
    return nullopt;
  }

  auto file = File(request.path, FileAccess::Read);
  const auto* mapped = file.map();
  if (!mapped) {
    session.push_error(fmt::format("Could not map texture '{}'.", request.path));
    return nullopt;
  }

  return compile_texture(session, std::span(static_cast<const u8*>(mapped), file.size), name, request.usage);
}

auto decode_texture(Session& session, std::span<const u8> bytes, std::string_view name) -> option<basisu::image> {
  ZoneScoped;

  init_codecs();

  const auto size = static_cast<u32>(bytes.size());
  if (starts_with(bytes, DDS_SIGNATURE)) {
    auto dds = basist::dds_transcoder{};
    if (dds.init(bytes.data(), size) && dds.start_transcoding()) {
      return decode_level(session, dds, 0, {dds.get_width(), dds.get_height()}, name);
    }

    session.push_error(fmt::format("'{}' is not a DDS file basisu can read (BC1-5, BC7 or uncompressed).", name));
    return nullopt;
  }

  if (starts_with(bytes, KTX2_SIGNATURE)) {
    auto ktx2 = basist::ktx2_transcoder{};
    if (ktx2.init(bytes.data(), size) && ktx2.start_transcoding() && !ktx2.is_hdr()) {
      return decode_level(session, ktx2, 0, {ktx2.get_width(), ktx2.get_height()}, name);
    }

    session.push_error(fmt::format("'{}' isn't a Basis Universal KTX2, or it is an HDR one.", name));
    return nullopt;
  }

  return decode_image(session, bytes, name);
}

auto encode_texture(Session& session, basisu::image image, TextureUsage usage, std::string_view name)
  -> option<TextureData> {
  init_codecs();

  return encode_image(session, std::move(image), usage, name);
}

auto texture_extent(std::span<const u8> bytes) -> option<glm::uvec2> {
  ZoneScoped;

  init_codecs();

  const auto size = static_cast<u32>(bytes.size());
  if (starts_with(bytes, PNG_SIGNATURE)) {
    auto info = pv_png::png_info{};
    return pv_png::get_png_info(bytes.data(), bytes.size(), info) ? option<glm::uvec2>({info.m_width, info.m_height})
                                                                  : nullopt;
  }

  if (starts_with(bytes, JPEG_SIGNATURE)) {
    // the constructor reads up to the first scan, nothing is decoded yet
    auto stream = jpgd::jpeg_decoder_mem_stream(bytes.data(), size);
    auto decoder = jpgd::jpeg_decoder(&stream);
    return decoder.get_error_code() == jpgd::JPGD_SUCCESS
             ? option<glm::uvec2>({decoder.get_width(), decoder.get_height()})
             : nullopt;
  }

  if (starts_with(bytes, DDS_SIGNATURE)) {
    auto dds = basist::dds_transcoder{};
    return dds.init(bytes.data(), size) ? option<glm::uvec2>({dds.get_width(), dds.get_height()}) : nullopt;
  }

  if (starts_with(bytes, KTX2_SIGNATURE)) {
    auto ktx2 = basist::ktx2_transcoder{};
    return ktx2.init(bytes.data(), size) ? option<glm::uvec2>({ktx2.get_width(), ktx2.get_height()}) : nullopt;
  }

  return nullopt;
}
} // namespace ox::rc
