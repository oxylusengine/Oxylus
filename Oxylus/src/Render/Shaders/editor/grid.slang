import common;
import gpu;
import scene;

// how far apart the lines are and how wide they are, both in world units
static const f32 CELL_SIZE = 2.0;
static const f32 LINE_WIDTH = 0.02;

[[vk::binding(0)]] ConstantBuffer<Camera> camera;

struct VertexOutput {
  f32x4 position : SV_Position;
  f32x2 ground;
};

// https://bgolus.medium.com/the-best-darn-grid-shader-yet-727f9278b9d8
func pristine_grid(f32x2 uv, f32 line_width) -> f32 {
  let uv_derivative = f32x2(length(f32x2(ddx(uv.x), ddy(uv.x))), length(f32x2(ddx(uv.y), ddy(uv.y))));
  let draw_width = clamp(f32x2(line_width), uv_derivative, 0.5);
  let line_aa = max(uv_derivative, 0.000001) * 1.5;
  let grid_uv = 1.0 - abs(frac(uv) * 2.0 - 1.0);
  var grid = smoothstep(draw_width + line_aa, draw_width - line_aa, grid_uv);
  grid *= saturate(line_width / draw_width);
  // lines closer together than pixels become an even gray instead of a moire pattern
  grid = lerp(grid, line_width, saturate(uv_derivative * 2.0 - 1.0));

  return lerp(grid.x, 1.0, grid.y);
}

// two triangles that reach `distance` from the origin
[[shader("vertex")]]
func vs_main(u32 vertex_id : SV_VertexID, uniform f32 distance) -> VertexOutput {
  const f32x2 corners[6] = {
    f32x2(-1.0, -1.0), f32x2(1.0, -1.0), f32x2(1.0, 1.0), f32x2(1.0, 1.0), f32x2(-1.0, 1.0), f32x2(-1.0, -1.0)
  };

  VertexOutput output;
  output.ground = corners[vertex_id] * distance;
  output.position = mul(camera.projection_view, f32x4(output.ground.x, 0.0, output.ground.y, 1.0));

  return output;
}

[[shader("fragment")]]
func fs_main(VertexOutput input) -> f32x4 {
  let alpha = pristine_grid(input.ground / CELL_SIZE, LINE_WIDTH / CELL_SIZE);

  // at least a pixel wide, or the axes would come and go in the distance
  let axis_width = max(fwidth(input.ground), LINE_WIDTH);
  var color = f32x3(1.0);
  if (abs(input.ground.y) < axis_width.y) {
    color = f32x3(1.0, 0.0, 0.0);
  } else if (abs(input.ground.x) < axis_width.x) {
    color = f32x3(0.0, 0.0, 1.0);
  }

  return f32x4(color, alpha);
}
