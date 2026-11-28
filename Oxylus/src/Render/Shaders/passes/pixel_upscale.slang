import common;
import gpu;

#include <fullscreen.slang>

struct ShaderParameters {
    Texture2D<f32x4> src_image;
    Sampler sampler;
};
ParameterBlock<ShaderParameters> params;

[[shader("fragment")]]
func fs_main(VertexOutput input, uniform f32x2 uv_scale) -> f32x4 {
    return params.src_image.SampleLevel(params.sampler, input.tex_coord * uv_scale, 0.0);
}
