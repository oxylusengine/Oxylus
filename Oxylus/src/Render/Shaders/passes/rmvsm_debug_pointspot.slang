import common;
import gpu;
import scene;
import pbr;
import rmvsm;

#include <fullscreen.slang>
#include <rmvsm_pointspot.slang>

[[vk::binding(0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1)]] StructuredBuffer<VSMPointSpotView> views;
[[vk::binding(2)]] StructuredBuffer<LightGridCell> light_grid;
[[vk::binding(3)]] Texture2D<f32> depth_image;
[[vk::binding(4)]] Texture2DArray<u32> vsm_page_table;
[[vk::binding(5)]] Texture2D<f32x4> normal_image;
[[vk::binding(6)]] StructuredBuffer<Light> lights;

// only these two are errors, and nothing else is close to their colors. The editor outlines what is selected in orange
constexpr static f32x3 LEAKING_COLOR = f32x3(1.0, 0.0, 0.0);
constexpr static f32x3 COARSER_COLOR = f32x3(1.0, 1.0, 0.0);
constexpr static f32x3 NO_LIGHT_COLOR = f32x3(0.1);

func hsv_to_rgb(f32x3 hsv) -> f32x3 {
    let n = f32x3(5.0, 3.0, 1.0);
    let k = (n + hsv.x / 1.0471975512) % 6.0;
    return hsv.z - hsv.z * hsv.y * max(f32x3(0.0), min(k, min(4.0 - k, f32x3(1.0))));
}

// has to match what `lighting_point_spot` skips, or this shows errors that can't be seen
func is_lit_by(in Light light, f32x3 world_position, f32x3 normal) -> bool {
    let light_vector = light.position - world_position;
    let light_distance = length(light_vector);
    if (light_distance <= 0.0 || (light.range > 0.0 && light_distance >= light.range)) {
        return false;
    }

    let to_light = light_vector / light_distance;
    var attenuation = light.intensity * lights_attenuate_point(light_distance, light.range);
    if (light.kind == LightKind::Spot) {
        attenuation *= calculate_spot_light_attenuation(to_light, light.direction, light.inner_cone_angle, light.outer_cone_angle);
    }

    return attenuation > 0.0 && dot(normal, to_light) > 0.0;
}

// like the view of the sun, white if it was drawn in this frame and magenta if it was kept. The borders are green for the
// finest mip to blue for the coarsest
func page_color(i32 mip, bool is_dirty, bool is_border) -> f32x3 {
    if (is_border) {
        let hue = lerp(1.0 / 3.0, 2.0 / 3.0, f32(mip) / f32(VSM_POINT_SPOT_MIP_COUNT - 1)) * TAU;
        return hsv_to_rgb(f32x3(hue, 1.0, 0.5));
    }

    return f32x3(1.0, is_dirty ? 1.0 : 0.0, 1.0);
}

// shows the page of the first light that reaches a pixel, or of one that misses its page if there is any
[[shader("fragment")]]
func fs_main(
    VertexOutput input,
    uniform f32x3 light_grid_origin
) -> f32x4 {
    let pixel_pos = i32x3(i32x2(input.position.xy), 0);
    let depth = depth_image.Load(pixel_pos);
    if (depth == 0.0) {
        discard;
    }

    let world_position = camera.unproject_uv(input.tex_coord, depth);
    let normal = normalize(com::oct_to_vec3(normal_image.Load(pixel_pos).rg));

    // must match the marking and shading footprint
    let uv_offset = (1.0 / camera.resolution) * 0.5;
    let world_position_left = camera.unproject_uv(input.tex_coord + f32x2(-uv_offset.x, uv_offset.y), depth);
    let world_position_right = camera.unproject_uv(input.tex_coord + f32x2(uv_offset.x, uv_offset.y), depth);

    // the slots of the point lights, then the ones of the spot lights. Outside of the grid every light could reach
    var shadow_mask = u32x4(~0u);
    let grid_cell = light_grid_cell_coords(world_position, light_grid_origin);
    if (light_grid_cell_in_bounds(grid_cell)) {
        shadow_mask = light_grid[light_grid_cell_index(grid_cell)].shadow_mask;
    }

    var color = NO_LIGHT_COLOR;
    var is_shown = false;
    for (var word = 0; word < 4; word++) {
        var mask = shadow_mask[word];
        while (mask != 0u) {
            let slot = (word % 2) * 32 + i32(firstbitlow(mask));
            mask &= mask - 1u;

            let is_point = word < 2;
            var layer = is_point ? vsm_point_layer(slot, 0) : vsm_spot_layer(slot);
            if (views[layer].range <= 0.0) {
                continue;
            }

            if (is_point) {
                layer = vsm_point_layer(slot, vsm_point_face_index(world_position - views[layer].light_position));
            }

            let view = views[layer];
            let center = view.project(world_position);
            if (!center.valid || !is_lit_by(lights[view.light_index], world_position, normal)) {
                continue;
            }

            let mip = vsm_pointspot_mip(
                view.project(world_position_left).uv,
                view.project(world_position_right).uv,
                view.mip_bias,
                input.position.xy
            ).index;

            // lighting takes the first one that has memory
            var resolved_mip = mip;
            VSMPageMetadata page;
            for (; resolved_mip < VSM_POINT_SPOT_MIP_COUNT; resolved_mip++) {
                let page_coords = vsm_pointspot_page_coords(center.uv, resolved_mip);
                page = VSMPageMetadata(vsm_page_table.Load(i32x4(page_coords, layer, resolved_mip)));
                if (page.is_backed()) {
                    break;
                }
            }

            if (resolved_mip == VSM_POINT_SPOT_MIP_COUNT) {
                return f32x4(LEAKING_COLOR, 1.0);
            }

            if (resolved_mip != mip) {
                color = COARSER_COLOR;
                is_shown = true;
            } else if (!is_shown) {
                let virtual_texel = i32x2(clamp(center.uv, 0.0, 0.99999) * f32(VSM_POINT_SPOT_VIRTUAL_SIZE >> mip));
                let in_page_texel = virtual_texel % VSM_PAGE_SIZE;
                let is_border = any(in_page_texel < 2) || any(in_page_texel > VSM_PAGE_SIZE - 2);
                color = page_color(mip, page.is_dirty(), is_border);
                is_shown = true;
            }
        }
    }

    return f32x4(color, 1.0);
}
