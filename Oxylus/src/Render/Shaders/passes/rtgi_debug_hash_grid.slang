import common;
import gpu;
import scene;
import rtgi_common;

#include <fullscreen.slang>
#include <rtgi_hash_grid.slang>

[[vk::binding(0, 0)]] ConstantBuffer<Camera> camera;
[[vk::binding(1, 0)]] Texture2D<f32> depth_image;
[[vk::binding(2, 0)]] Texture2D<f32x4> normal_image;
[[vk::binding(3, 0)]] StructuredBuffer<RTGIHashGridCell> cells;
[[vk::binding(4, 0)]] Texture2D<f32> half_res_depth;

static const u32 RTGI_HASH_GRID_DEBUG_CELLS = 0u;

[[shader("fragment")]]
func fs_main(VertexOutput input, uniform RTGISettings settings, uniform u32 mode) -> f32x4 {
    u32 width;
    u32 height;
    depth_image.GetDimensions(width, height);
    let pixel = min(u32x2(input.tex_coord * f32x2(f32(width), f32(height))), u32x2(width - 1u, height - 1u));
    let depth = depth_image.Load(u32x3(pixel, 0u));
    if (depth == 0.0) {
        return f32x4(0.0, 0.0, 0.0, 1.0);
    }

    u32 normal_width;
    u32 normal_height;
    normal_image.GetDimensions(normal_width, normal_height);
    let normal_pixel = min(
        u32x2(input.tex_coord * f32x2(f32(normal_width), f32(normal_height))),
        u32x2(normal_width - 1u, normal_height - 1u)
    );
    let normals = normal_image.Load(u32x3(normal_pixel, 0u));
    let face_normal = normalize(com::oct_to_vec3(normals.ba));
    let detail_normal = normalize(com::oct_to_vec3(normals.rg));

    let uv = (f32x2(pixel) + 0.5) / f32x2(f32(width), f32(height));
    let position = camera.world_position_from_linear_depth(uv, camera.linear_depth(depth));
    let grid_params = rtgi_hash_grid_params(settings);
    let key = rtgi_hash_grid_make_key(position, face_normal, camera.position.xyz, grid_params);
    let cell_index = rtgi_hash_grid_find_nearest_level(cells, position, key, grid_params);
    if (cell_index == RTGI_HASH_GRID_INVALID_CELL) {
        // TODO: temporary diagnosis. rebuilds the key cs_query made for this half res pixel. yellow means that key has
        // a cell, so the query and this lookup disagree. white means its whole probe window is occupied, so the insert
        // could not find room. red means the window had room and the cell is still missing. blue means the rtgi half
        // res depth is sky here
        u32 half_width;
        u32 half_height;
        half_res_depth.GetDimensions(half_width, half_height);
        let half_pixel = min(u32x2(uv * f32x2(f32(half_width), f32(half_height))), u32x2(half_width - 1u, half_height - 1u));
        let query_depth = half_res_depth.Load(u32x3(half_pixel, 0u));
        let query_uv = f32x2(half_pixel * 2u + 1u) / camera.resolution;
        let query_position = camera.world_position_from_linear_depth(query_uv, query_depth);
        let query_key = rtgi_hash_grid_make_key(query_position, face_normal, camera.position.xyz, grid_params);
        let is_query_found = rtgi_hash_grid_find(cells, query_key) != RTGI_HASH_GRID_INVALID_CELL;
        let query_slot_hash = rtgi_hash_grid_slot_hash(query_key);
        var occupied = 0u;
        for (u32 probe = 0u; probe < RTGI_HASH_GRID_MAX_PROBES; probe++) {
            occupied += u32(cells[rtgi_hash_grid_probe_slot(query_slot_hash, probe)].key != 0u);
        }

        let is_window_full = occupied == RTGI_HASH_GRID_MAX_PROBES;

        // every failing pixel samples a different slot, so the share of grey dots is the table's fill
        let sample_slot = (pixel.y * width + pixel.x) & (RTGI_HASH_GRID_CAPACITY - 1u);
        let is_sample_occupied = cells[sample_slot].key != 0u;
        if (and(!is_query_found, query_depth != 0.0)) {
            return f32x4(select(is_sample_occupied, f32x3(0.6), f32x3(0.25, 0.0, 0.0)), 1.0);
        }

        let stripe = select(((pixel.x + pixel.y) / 4u) % 2u == 0u, 0.35, 0.05);
        let tint = select(
            query_depth == 0.0,
            f32x3(0.0, 0.3, 1.0),
            select(is_query_found, f32x3(1.0, 1.0, 0.0), select(is_window_full, f32x3(1.0), f32x3(1.0, 0.0, 0.0)))
        );
        return f32x4(tint * stripe, 1.0);
    }

    let cell = cells[cell_index];

    // random hue per cell, brightness alternates per level so level borders stay visible
    let level_shade = 1.0 - 0.5 * f32(key.level & 1u);
    let hue = f32(cell.key & 0xffffu) * (1.0 / 65536.0);
    let cell_color = com::hsv_to_rgb(f32x3(hue, 0.75, level_shade));

    // darkens within about one full res pixel of a cell face, ignoring the faces parallel to the surface
    let cell_size = rtgi_hash_grid_cell_size(key.level, grid_params);
    let pixel_width = length(position - camera.position.xyz) * settings.hash_grid_pixel_width_per_distance * 0.5;
    let cell_frac = frac(position / cell_size);
    let edge_distance = min(cell_frac, 1.0 - cell_frac) * cell_size;
    let normal_axis = key.normal_bucket / 2u;
    let min_edge = min(
        min(select(normal_axis == 0u, 1.0e30, edge_distance.x), select(normal_axis == 1u, 1.0e30, edge_distance.y)),
        select(normal_axis == 2u, 1.0e30, edge_distance.z)
    );
    let border_shade = select(min_edge < pixel_width, 0.25, 1.0);

    let radiance = rtgi_sh_resolve_diffuse(cell.sh_y, cell.co_cg, detail_normal) / RTGI_RADIANCE_SCALE;
    let radiance_color = radiance / (1.0 + radiance);

    return f32x4(select(mode == RTGI_HASH_GRID_DEBUG_CELLS, cell_color * border_shade, radiance_color), 1.0);
}
