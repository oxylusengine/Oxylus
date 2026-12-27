import common;

#include <fullscreen.slang>

[[vk::binding(0)]] Texture2D<u32> entity_ids;
// a bit for every transform
[[vk::binding(1)]] StructuredBuffer<u32> selected_transforms;

struct PushConstants {
  u32 word_count;
  i32 outline_width;
};

func is_selected(u32 transform_index, u32 word_count) -> bool {
  // ~0 is past the end too
  let word = transform_index / 32;
  return word < word_count && ((selected_transforms[word] >> (transform_index % 32)) & 1) != 0;
}

// whether the pixel is selected, and whether anything next to it in its row is
[[shader("fragment")]]
func fs_main(VertexOutput input, uniform PushConstants C) -> f32x2 {
  var size = u32x2(0);
  entity_ids.GetDimensions(size.x, size.y);

  let pixel = i32x2(input.position.xy);
  var is_near_selected = false;
  for (var offset = -C.outline_width; offset <= C.outline_width && !is_near_selected; offset++) {
    let x = clamp(pixel.x + offset, 0, i32(size.x) - 1);
    is_near_selected = is_selected(entity_ids.Load(i32x3(x, pixel.y, 0)), C.word_count);
  }

  let is_inside = is_selected(entity_ids.Load(i32x3(pixel, 0)), C.word_count);
  return f32x2(is_inside ? 1.0 : 0.0, is_near_selected ? 1.0 : 0.0);
}
