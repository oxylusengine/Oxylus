import common;

#include <fullscreen.slang>

// from highlight_mask.slang
[[vk::binding(0)]] Texture2D<f32x2> mask;

struct PushConstants {
  f32x4 color;
  i32 outline_width;
};

// the mask looked along the rows, this looks along the columns
[[shader("fragment")]]
func fs_main(VertexOutput input, uniform PushConstants C) -> f32x4 {
  var size = u32x2(0);
  mask.GetDimensions(size.x, size.y);

  let pixel = min(i32x2(input.tex_coord * f32x2(size)), i32x2(size) - 1);
  if (mask.Load(i32x3(pixel, 0)).x > 0.0) {
    discard;
  }

  var is_near_selected = false;
  for (var offset = -C.outline_width; offset <= C.outline_width && !is_near_selected; offset++) {
    let y = clamp(pixel.y + offset, 0, i32(size.y) - 1);
    is_near_selected = mask.Load(i32x3(pixel.x, y, 0)).y > 0.0;
  }
  if (!is_near_selected) {
    discard;
  }

  return C.color;
}
