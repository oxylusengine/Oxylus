#pragma once

#include <gir/generated.hpp>

namespace ox {
inline auto to_srgb_format(gir::Format format) -> gir::Format {
  switch (format) {
    case gir::Format::RGBA8Unorm  : return gir::Format::RGBA8Srgb;
    case gir::Format::BGRA8Unorm  : return gir::Format::BGRA8Srgb;
    case gir::Format::BC1RGBAUnorm: return gir::Format::BC1RGBASrgb;
    case gir::Format::BC2RGBAUnorm: return gir::Format::BC2RGBASrgb;
    case gir::Format::BC3RGBAUnorm: return gir::Format::BC3RGBASrgb;
    case gir::Format::BC7RGBAUnorm: return gir::Format::BC7RGBASrgb;
    default                       : return format;
  }
}

inline auto to_unorm_format(gir::Format format) -> gir::Format {
  switch (format) {
    case gir::Format::RGBA8Srgb  : return gir::Format::RGBA8Unorm;
    case gir::Format::BGRA8Srgb  : return gir::Format::BGRA8Unorm;
    case gir::Format::BC1RGBASrgb: return gir::Format::BC1RGBAUnorm;
    case gir::Format::BC2RGBASrgb: return gir::Format::BC2RGBAUnorm;
    case gir::Format::BC3RGBASrgb: return gir::Format::BC3RGBAUnorm;
    case gir::Format::BC7RGBASrgb: return gir::Format::BC7RGBAUnorm;
    default                      : return format;
  }
}

inline auto is_srgb_format(gir::Format format) -> bool { return to_unorm_format(format) != format; }
} // namespace ox
