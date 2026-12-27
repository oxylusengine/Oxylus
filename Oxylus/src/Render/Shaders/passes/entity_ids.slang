import common;
import gpu;
import scene;
import visbuffer;

#include <fullscreen.slang>

[[vk::binding(0)]] Texture2D<u32> visbuffer;
[[vk::binding(1)]] Texture2D<f32> depth;
[[vk::binding(2)]] StructuredBuffer<MeshletInstance> meshlet_instances;
[[vk::binding(3)]] StructuredBuffer<MeshInstance> mesh_instances;

struct FragmentOutput {
    u32 transform_index : SV_Target0;
    f32 depth : SV_Depth;
};

[[shader("fragment")]]
func fs_main(VertexOutput input, uniform u32 terrain_transform_index) -> FragmentOutput {
    let pixel = i32x3(i32x2(input.position.xy), 0);
    let texel = visbuffer.Load(pixel);
    if (texel == ~0u) {
        discard;
    }

    FragmentOutput output;
    output.depth = depth.Load(pixel);
    if (is_terrain(texel)) {
        output.transform_index = terrain_transform_index;
    } else {
        let meshlet_instance = meshlet_instances[VisBufferData(texel).meshlet_instance_index];
        output.transform_index = mesh_instances[meshlet_instance.mesh_instance_index].transform_index;
    }

    return output;
}
